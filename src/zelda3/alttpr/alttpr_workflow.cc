#include "zelda3/alttpr/alttpr_workflow.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "rom/futaba_patch.h"
#include "rom/rom.h"
#include "zelda3/alttpr/alttpr_base.h"
#include "zelda3/game_data.h"
#include "zelda3/overworld/overworld.h"

namespace yaze::zelda3::alttpr {

namespace {

constexpr RuntimeStamp kStamps[] = {
#include "zelda3/alttpr/alttpr_stamps.inc"
};

const OverworldBlockset& Grid(const OverworldMapTiles& tiles, int world) {
  return world == 0 ? tiles.light_world
                    : (world == 1 ? tiles.dark_world : tiles.special_world);
}

namespace fs = std::filesystem;

constexpr char kViewSuffix[] = ".view";

std::optional<std::vector<uint8_t>> ReadIfBaseSized(const fs::path& path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec) ||
      fs::file_size(path, ec) != kBaseRomSize || ec)
    return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
  if (bytes.size() != kBaseRomSize)
    return std::nullopt;
  return bytes;
}

absl::Status WriteBytes(const fs::path& path, const void* data, size_t size) {
  std::ofstream out(path, std::ios::binary);
  if (!out)
    return absl::PermissionDeniedError(
        absl::StrCat("Cannot write ", path.string()));
  out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
  if (!out)
    return absl::DataLossError(
        absl::StrCat("Writing ", path.string(), " failed"));
  return absl::OkStatus();
}

struct ViewModel {
  OverworldMapTiles tiles;
  std::vector<gfx::Tile16> tile16;
};

absl::StatusOr<ViewModel> LoadViewModel(std::span<const uint8_t> view) {
  Rom rom;
  Rom::LoadOptions options;
  options.strip_header = false;
  options.load_resource_labels = false;
  auto status =
      rom.LoadFromData(std::vector<uint8_t>(view.begin(), view.end()), options);
  if (!status.ok())
    return status;
  GameData data;
  status = LoadGameData(rom, data);
  if (!status.ok())
    return status;
  Overworld overworld(&rom, &data);
  status = overworld.Load(&rom);
  if (!status.ok())
    return status;
  return ViewModel{overworld.map_tiles(), overworld.tiles16()};
}

bool SameTile16(const gfx::Tile16& a, const gfx::Tile16& b) {
  return gfx::TileInfoToShort(a.tile0_) == gfx::TileInfoToShort(b.tile0_) &&
         gfx::TileInfoToShort(a.tile1_) == gfx::TileInfoToShort(b.tile1_) &&
         gfx::TileInfoToShort(a.tile2_) == gfx::TileInfoToShort(b.tile2_) &&
         gfx::TileInfoToShort(a.tile3_) == gfx::TileInfoToShort(b.tile3_);
}

uint16_t TileAt(const OverworldBlockset& grid, int x, int y) {
  if (x >= static_cast<int>(grid.size()) ||
      y >= static_cast<int>(grid[x].size()))
    return 0;
  return grid[x][y];
}

}  // namespace

std::span<const RuntimeStamp> RuntimeStamps() {
  return kStamps;
}

std::vector<std::string> StampWarnings(const OverworldMapTiles& before,
                                       const OverworldMapTiles& after) {
  struct Count {
    int tiles = 0;
    uint8_t modes = 0;
  };
  std::map<int, Count> screens;
  for (const auto& s : kStamps) {
    const int local = s.screen % 64;
    const int world = s.screen / 64;
    const int x = (local % 8) * 32 + s.x;
    const int y = (local / 8) * 32 + s.y;
    if (TileAt(Grid(before, world), x, y) == TileAt(Grid(after, world), x, y))
      continue;
    auto& c = screens[s.screen];
    ++c.tiles;
    c.modes |= s.modes;
  }
  std::vector<std::string> out;
  for (const auto& [screen, c] : screens) {
    std::vector<std::string> modes;
    if (c.modes & kBonkTrees)
      modes.push_back("with bonk drops");
    if (c.modes & kInverted)
      modes.push_back("in inverted mode");
    if (c.modes & kAnyMode)
      modes.push_back("in any mode, depending on progress");
    out.push_back(absl::StrFormat(
        "Screen $%02X: %d edited tile%s the randomizer overwrites %s",
        screen, c.tiles, c.tiles == 1 ? "" : "s",
        absl::StrJoin(modes, " or ")));
  }
  return out;
}

absl::StatusOr<BaseExportResult> ExportBasePatch(
    std::span<const uint8_t> base, const OverworldMapTiles& tiles,
    std::span<const gfx::Tile16> tile16, std::span<const uint8_t> view,
    const BaseExportSettings& settings) {
  const auto detection = DetectBaseRom(base);
  if (!detection.is_base) {
    return absl::InvalidArgumentError(
        absl::StrCat("Not an ALTTPR base ROM: ", detection.detail));
  }
  BaseExportResult result;
  std::vector<uint8_t> edited(base.begin(), base.end());
  if (settings.terrain) {
    // Past the base's own definitions the view holds other bytes than the
    // base's free space: only tile16 the editors changed are edits.
    auto unedited = LoadViewModel(BuildUsView(base));
    if (!unedited.ok())
      return unedited.status();
    auto original_terrain = ReadJpTerrain(base);
    if (!original_terrain.ok())
      return original_terrain.status();
    std::vector<gfx::Tile16> edited_tile16(tile16.begin(), tile16.end());
    const size_t limit = std::min(
        {edited_tile16.size(), unedited->tile16.size(),
         original_terrain->map16.size()});
    for (size_t i = 0; i < limit; ++i) {
      if (!SameTile16(edited_tile16[i], unedited->tile16[i]))
        continue;
      const auto& w = original_terrain->map16[i];
      edited_tile16[i] = gfx::Tile16(
          gfx::WordToTileInfo(w[0]), gfx::WordToTileInfo(w[1]),
          gfx::WordToTileInfo(w[2]), gfx::WordToTileInfo(w[3]));
    }
    auto terrain = ExportTerrain(base, tiles, edited_tile16,
                                 settings.terrain_options, &result.terrain);
    if (!terrain.ok())
      return terrain.status();
    edited = std::move(*terrain);
    auto original = ReadJpTerrain(base);
    if (!original.ok())
      return original.status();
    result.warnings = StampWarnings(TerrainTiles(*original), tiles);
  }
  if (settings.music) {
    if (view.size() != base.size()) {
      return absl::InvalidArgumentError(
          "The edited view and the base differ in size");
    }
    result.music_bytes = ExportMusic(BuildUsView(base), view, edited);
  }
  auto patch = MakeBasePatch(base, edited, settings.header);
  if (!patch.ok())
    return patch.status();
  result.patch = std::move(*patch);
  return result;
}

absl::StatusOr<std::optional<ViewFile>> PrepareViewFile(
    const std::string& path) {
  const auto base = ReadIfBaseSized(path);
  if (!base || !DetectBaseRom(*base).is_base)
    return std::optional<ViewFile>();
  const fs::path base_path(path);
  ViewFile view;
  view.path = (base_path.parent_path() /
               (base_path.stem().string() + kViewSuffix +
                base_path.extension().string()))
                  .string();
  const auto bytes = BuildUsView(*base, &view.notes);
  std::error_code ec;
  if (!fs::exists(view.path, ec)) {
    auto status = WriteBytes(view.path, bytes.data(), bytes.size());
    if (!status.ok())
      return status;
    view.created = true;
  }
  return std::optional<ViewFile>(std::move(view));
}

std::optional<std::string> BaseForViewFile(const std::string& view_path) {
  const fs::path view(view_path);
  const std::string stem = view.stem().string();
  const std::string suffix = kViewSuffix;
  if (stem.size() <= suffix.size() ||
      stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) != 0)
    return std::nullopt;
  const fs::path base =
      view.parent_path() /
      (stem.substr(0, stem.size() - suffix.size()) + view.extension().string());
  const auto bytes = ReadIfBaseSized(base);
  if (!bytes || !DetectBaseRom(*bytes).is_base)
    return std::nullopt;
  return base.string();
}

absl::StatusOr<std::string> WriteFutabaProjectFor(
    const std::string& patch_path, const std::string& base_path) {
  const fs::path patch = fs::absolute(patch_path);
  const fs::path dir = patch.parent_path();
  fs::path project = patch;
  project.replace_extension(".futaba");
  fs::path built = patch;
  built.replace_extension(".sfc");
  if (fs::exists(built) && fs::exists(base_path) &&
      fs::equivalent(built, base_path)) {
    return absl::InvalidArgumentError(
        "The patch would build over the base ROM; name it differently");
  }
  auto relative = [&](const fs::path& p) {
    return fs::absolute(p).lexically_relative(dir).generic_string();
  };
  const std::string text = rom::WriteFutabaProject(
      relative(patch), relative(base_path), relative(built));
  auto status = WriteBytes(project, text.data(), text.size());
  if (!status.ok())
    return status;
  return project.string();
}

absl::StatusOr<BaseExportResult> ExportBasePatchFromView(
    std::span<const uint8_t> base, std::span<const uint8_t> view,
    const BaseExportSettings& settings) {
  ViewModel model;
  if (settings.terrain) {
    auto loaded = LoadViewModel(view);
    if (!loaded.ok())
      return loaded.status();
    model = std::move(*loaded);
  }
  return ExportBasePatch(base, model.tiles, model.tile16, view, settings);
}

}  // namespace yaze::zelda3::alttpr
