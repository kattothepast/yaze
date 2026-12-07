#include "zelda3/alttpr/alttpr_workflow.h"

#include <map>

#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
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
    auto terrain = ExportTerrain(base, tiles, tile16, settings.terrain_options,
                                 &result.terrain);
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

absl::StatusOr<BaseExportResult> ExportBasePatchFromView(
    std::span<const uint8_t> base, std::span<const uint8_t> view,
    const BaseExportSettings& settings) {
  OverworldMapTiles tiles;
  std::vector<gfx::Tile16> tile16;
  if (settings.terrain) {
    Rom rom;
    Rom::LoadOptions options;
    options.strip_header = false;
    options.load_resource_labels = false;
    auto status = rom.LoadFromData(
        std::vector<uint8_t>(view.begin(), view.end()), options);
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
    tiles = overworld.map_tiles();
    tile16 = overworld.tiles16();
  }
  return ExportBasePatch(base, tiles, tile16, view, settings);
}

}  // namespace yaze::zelda3::alttpr
