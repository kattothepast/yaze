// ALTTPR base support: detection, the US view, and JP terrain export.
//
// The ROM tests need a built ALTTPR base ROM: set YAZE_ALTTPR_BASE_ROM to its
// path. YAZE_FUTABA may name a futaba binary to assemble the exported patch.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "absl/strings/str_format.h"
#include "gtest/gtest.h"
#include "rom/futaba_patch.h"
#include "rom/rom.h"
#include "zelda3/alttpr/alttpr_base.h"
#include "zelda3/alttpr/alttpr_export.h"
#include "zelda3/alttpr/alttpr_workflow.h"
#include "zelda3/game_data.h"
#include "zelda3/overworld/overworld.h"

namespace yaze::zelda3::alttpr {
namespace {

std::vector<uint8_t> ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

class AlttprBaseTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* path = std::getenv("YAZE_ALTTPR_BASE_ROM");
    if (!path)
      GTEST_SKIP() << "YAZE_ALTTPR_BASE_ROM is not set";
    base_ = ReadFile(path);
    ASSERT_EQ(base_.size(), kBaseRomSize);
  }

  std::vector<gfx::Tile16> Tile16Of(const JpTerrain& t) {
    std::vector<gfx::Tile16> out;
    for (const auto& w : t.map16) {
      out.emplace_back(gfx::WordToTileInfo(w[0]), gfx::WordToTileInfo(w[1]),
                       gfx::WordToTileInfo(w[2]), gfx::WordToTileInfo(w[3]));
    }
    return out;
  }

  std::vector<uint8_t> base_;
};

TEST(AlttprViewTest, RunsAreDisjointAndInsideTheFirstMegabyte) {
  uint32_t last_end = 0;
  for (const auto& run : ViewRuns()) {
    EXPECT_GE(run.us_pc, last_end);
    EXPECT_LE(run.us_pc + run.length, 0x100000u);
    EXPECT_LE(run.jp_pc + run.length, 0x100000u);
    last_end = run.us_pc + run.length;
  }
  EXPECT_GT(ViewRuns().size(), 100u);
}

TEST(AlttprViewTest, RejectsOtherRoms) {
  std::vector<uint8_t> small(0x100000, 0);
  EXPECT_FALSE(DetectBaseRom(small).is_base);
  std::vector<uint8_t> blank(kBaseRomSize, 0);
  EXPECT_FALSE(DetectBaseRom(blank).is_base);
}

TEST_F(AlttprBaseTest, DetectsTheBase) {
  const auto d = DetectBaseRom(base_);
  EXPECT_TRUE(d.is_base) << d.detail;
}

// yaze's overworld, loaded from the view, sees the same terrain as the JP
// decoder reads from the base.
TEST_F(AlttprBaseTest, ViewLoadsTheBaseTerrain) {
  auto terrain = ReadJpTerrain(base_);
  ASSERT_TRUE(terrain.ok()) << terrain.status();
  const auto expected = TerrainTiles(*terrain);

  Rom rom;
  ASSERT_TRUE(rom.LoadFromData(BuildUsView(base_)).ok());
  GameData data;
  ASSERT_TRUE(LoadGameData(rom, data).ok());
  Overworld ow(&rom, &data);
  auto status = ow.Load(&rom);
  ASSERT_TRUE(status.ok()) << status;

  const auto tiles = ow.map_tiles();
  for (int world = 0; world < 3; ++world) {
    const auto& a = world == 0 ? tiles.light_world
                               : (world == 1 ? tiles.dark_world
                                             : tiles.special_world);
    const auto& b = world == 0 ? expected.light_world
                               : (world == 1 ? expected.dark_world
                                             : expected.special_world);
    const int rows = world == 2 ? 128 : 512;
    int mismatches = 0;
    for (int x = 0; x < 512; ++x)
      for (int y = 0; y < rows; ++y)
        mismatches += a[x][y] != b[x][y];
    EXPECT_EQ(mismatches, 0) << "world " << world;
  }
  const auto& tile16 = ow.tiles16();
  ASSERT_GE(tile16.size(), static_cast<size_t>(jp::kMap16Count));
  for (int i = 0; i < jp::kMap16Count; ++i) {
    const std::array<uint16_t, 4> words = {
        gfx::TileInfoToShort(tile16[i].tile0_),
        gfx::TileInfoToShort(tile16[i].tile1_),
        gfx::TileInfoToShort(tile16[i].tile2_),
        gfx::TileInfoToShort(tile16[i].tile3_)};
    ASSERT_EQ(words, terrain->map16[i]) << "tile16 " << i;
  }
}

TEST_F(AlttprBaseTest, UneditedExportChangesNothing) {
  auto terrain = ReadJpTerrain(base_);
  ASSERT_TRUE(terrain.ok()) << terrain.status();
  TerrainExportReport report;
  auto out = ExportTerrain(base_, TerrainTiles(*terrain), Tile16Of(*terrain),
                           {}, &report);
  ASSERT_TRUE(out.ok()) << out.status();
  EXPECT_TRUE(*out == base_);
  EXPECT_TRUE(report.changed_screens.empty());
}

// Paints a few blocks of Kakariko (screen $18) with new tile combinations
// and a changed tile16, then reads the result back.
TEST_F(AlttprBaseTest, SmallEditRoundTripsAndPatches) {
  auto terrain = ReadJpTerrain(base_);
  ASSERT_TRUE(terrain.ok());
  auto tiles = TerrainTiles(*terrain);
  auto tile16 = Tile16Of(*terrain);
  // Screen $18 is at (0, 3) in the light world: grid origin (0, 96).
  for (int x = 4; x < 12; ++x)
    for (int y = 100; y < 104; ++y)
      tiles.light_world[x][y] = static_cast<uint16_t>(0x100 + x * 7 + y);
  tile16[0x123].tile0_ = gfx::WordToTileInfo(0x1C2A);

  TerrainExportReport report;
  auto out = ExportTerrain(base_, tiles, tile16, {}, &report);
  ASSERT_TRUE(out.ok()) << out.status();
  EXPECT_EQ(report.changed_screens, std::vector<int>{0x18});
  EXPECT_EQ(report.changed_tile16, 1);
  EXPECT_GT(report.changed_map32, 0);

  auto back = ReadJpTerrain(*out);
  ASSERT_TRUE(back.ok()) << back.status();
  const auto read = TerrainTiles(*back);
  EXPECT_TRUE(read.light_world == tiles.light_world);
  EXPECT_TRUE(read.dark_world == tiles.dark_world);
  EXPECT_EQ(back->map16[0x123][0], 0x1C2A);

  auto patch = MakeBasePatch(base_, *out, {"test patch"});
  ASSERT_TRUE(patch.ok()) << patch.status();
  // The runs rebuild the edited ROM.
  std::vector<uint8_t> applied = base_;
  for (const auto& run : patch->runs)
    std::copy(run.bytes.begin(), run.bytes.end(), applied.begin() + run.pc);
  EXPECT_TRUE(applied == *out);
  EXPECT_NE(patch->futaba.find("org $"), std::string::npos);

  // Optionally assemble it with Futaba onto the base.
  const char* futaba = std::getenv("YAZE_FUTABA");
  if (!futaba)
    return;
  const auto dir = std::filesystem::temp_directory_path() / "yaze_alttpr_test";
  std::filesystem::create_directories(dir);
  const auto base_path = (dir / "base.sfc").string();
  const auto asm_path = (dir / "terrain.asm").string();
  const auto out_path = (dir / "out.sfc").string();
  const auto project = (dir / "terrain.futaba").string();
  std::ofstream(base_path, std::ios::binary)
      .write(reinterpret_cast<const char*>(base_.data()), base_.size());
  std::ofstream(asm_path) << patch->futaba;
  std::ofstream(project) << rom::WriteFutabaProject(asm_path, base_path,
                                                     out_path);
  const std::string cmd = absl::StrFormat(
      "cd '%s' && script -qec \"'%s' build -1 '%s'\" /dev/null > build.log "
      "2>&1",
      dir.string(), futaba, project);
  ASSERT_EQ(std::system(cmd.c_str()), 0) << "futaba failed; see "
                                         << (dir / "build.log").string();
  const auto built = ReadFile(out_path);
  ASSERT_EQ(built.size(), out->size());
  size_t differences = 0;
  for (size_t i = 0; i < built.size(); ++i) {
    if (i >= 0x7FDC && i < 0x7FE0)
      continue;  // checksum
    differences += built[i] != (*out)[i];
  }
  EXPECT_EQ(differences, 0u);
}

// A screen full of new blocks outgrows its stream and moves to bank $3A.
TEST_F(AlttprBaseTest, LargeEditMovesTheStream) {
  auto terrain = ReadJpTerrain(base_);
  ASSERT_TRUE(terrain.ok());
  auto tiles = TerrainTiles(*terrain);
  // Screen $00: the top-left of the light world.
  for (int x = 0; x < 32; ++x)
    for (int y = 0; y < 32; ++y)
      tiles.light_world[x][y] = static_cast<uint16_t>((x * 37 + y * 11) % 900);
  TerrainExportReport report;
  auto out = ExportTerrain(base_, tiles, Tile16Of(*terrain), {}, &report);
  ASSERT_TRUE(out.ok()) << out.status();
  EXPECT_EQ(report.changed_screens, std::vector<int>{0x00});
  EXPECT_GT(report.moved_streams, 0);
  const uint8_t* slot = out->data() + jp::kMapPointersLow;
  EXPECT_EQ(slot[2] & 0x80, 0x80) << "pointers stay FastROM";
  auto back = ReadJpTerrain(*out);
  ASSERT_TRUE(back.ok()) << back.status();
  EXPECT_TRUE(TerrainTiles(*back).light_world == tiles.light_world);
  EXPECT_TRUE(MakeBasePatch(base_, *out, {}).ok());
}

// The editor's own loop: edit the view's overworld, save it with yaze's
// saver, then export from the saved bytes.
TEST_F(AlttprBaseTest, SavedViewExportsItsEdits) {
  const auto view = BuildUsView(base_);
  Rom rom;
  ASSERT_TRUE(rom.LoadFromData(view).ok());
  GameData data;
  ASSERT_TRUE(LoadGameData(rom, data).ok());
  Overworld ow(&rom, &data);
  ASSERT_TRUE(ow.Load(&rom).ok());
  auto& lw = ow.mutable_map_tiles()->light_world;
  // Kakariko ($18): copy a strip of tiles from Hyrule Castle ($1B).
  for (int x = 2; x < 10; ++x)
    lw[x][98] = lw[96 + x][110];
  const auto edited_tiles = ow.map_tiles();
  auto saved = ow.Save(&rom);
  ASSERT_TRUE(saved.ok()) << saved;

  // The same edit, from the saved file and from the live model.
  auto from_file = ExportBasePatchFromView(base_, rom.vector(), {});
  ASSERT_TRUE(from_file.ok()) << from_file.status();
  EXPECT_EQ(from_file->terrain.changed_screens, std::vector<int>{0x18});
  EXPECT_EQ(from_file->music_bytes, 0u);
  auto from_model =
      ExportBasePatch(base_, edited_tiles, ow.tiles16(), rom.vector(), {});
  ASSERT_TRUE(from_model.ok()) << from_model.status();
  EXPECT_EQ(from_file->patch.futaba, from_model->patch.futaba);

  std::vector<uint8_t> applied = base_;
  for (const auto& run : from_file->patch.runs)
    std::copy(run.bytes.begin(), run.bytes.end(), applied.begin() + run.pc);
  auto back = ReadJpTerrain(applied);
  ASSERT_TRUE(back.ok()) << back.status();
  EXPECT_TRUE(TerrainTiles(*back).light_world == edited_tiles.light_world);
}

// A fresh view exports nothing: tile16 slots past the base's own (its free
// space) read differently in the view and must not count as edits.
TEST_F(AlttprBaseTest, UneditedViewExportsNothing) {
  auto result = ExportBasePatchFromView(base_, BuildUsView(base_), {});
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->terrain.changed_tile16, 0);
  EXPECT_EQ(result->patch.changed_bytes, 0u);
}

TEST_F(AlttprBaseTest, MusicEditsReachThePatch) {
  auto view = BuildUsView(base_);
  // A note byte of the first overworld song's data.
  view[0xD1F40] ^= 0x01;
  BaseExportSettings settings;
  settings.terrain = false;
  auto result = ExportBasePatchFromView(base_, view, settings);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->music_bytes, 1u);
  EXPECT_EQ(result->patch.changed_bytes, 1u);
  // The same with terrain on.
  auto both = ExportBasePatchFromView(base_, view, {});
  ASSERT_TRUE(both.ok()) << both.status();
  EXPECT_EQ(both->patch.changed_bytes, 1u);
}

TEST_F(AlttprBaseTest, WarnsAboutStampedTiles) {
  auto terrain = ReadJpTerrain(base_);
  ASSERT_TRUE(terrain.ok());
  const auto before = TerrainTiles(*terrain);
  auto after = before;
  // The bonk tree in the Lost Woods: screen $09, tile (8, 3).
  after.light_world[32 + 8][32 + 3] ^= 1;
  const auto warnings = StampWarnings(before, after);
  ASSERT_EQ(warnings.size(), 1u);
  EXPECT_NE(warnings[0].find("$09"), std::string::npos) << warnings[0];
  EXPECT_NE(warnings[0].find("bonk"), std::string::npos) << warnings[0];
  EXPECT_TRUE(StampWarnings(before, before).empty());
}

// Opening a base opens its view file; the view leads back to the base.
TEST_F(AlttprBaseTest, ViewFileSitsBesideTheBase) {
  const auto dir =
      std::filesystem::temp_directory_path() / "yaze_alttpr_view_file";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto base_path = (dir / "rando.sfc").string();
  std::ofstream(base_path, std::ios::binary)
      .write(reinterpret_cast<const char*>(base_.data()), base_.size());

  auto first = PrepareViewFile(base_path);
  ASSERT_TRUE(first.ok()) << first.status();
  ASSERT_TRUE(first->has_value());
  EXPECT_EQ((*first)->path, (dir / "rando.view.sfc").string());
  EXPECT_TRUE((*first)->created);
  EXPECT_TRUE(ReadFile((*first)->path) == BuildUsView(base_));

  // Earlier work is kept.
  auto view = ReadFile((*first)->path);
  view[0xD1F40] ^= 1;
  std::ofstream((*first)->path, std::ios::binary)
      .write(reinterpret_cast<const char*>(view.data()), view.size());
  auto second = PrepareViewFile(base_path);
  ASSERT_TRUE(second.ok() && second->has_value());
  EXPECT_FALSE((*second)->created);
  EXPECT_TRUE(ReadFile((*second)->path) == view);

  // A view is not a base; it leads back to its base.
  auto of_view = PrepareViewFile((*first)->path);
  ASSERT_TRUE(of_view.ok());
  EXPECT_FALSE(of_view->has_value());
  EXPECT_EQ(BaseForViewFile((*first)->path), base_path);
  EXPECT_EQ(BaseForViewFile(base_path), std::nullopt);

  auto project = WriteFutabaProjectFor((dir / "event.asm").string(), base_path);
  ASSERT_TRUE(project.ok()) << project.status();
  EXPECT_EQ(*project, (dir / "event.futaba").string());
  const auto text = ReadFile(*project);
  const std::string project_text(text.begin(), text.end());
  EXPECT_NE(project_text.find("rando.sfc"), std::string::npos) << project_text;
  EXPECT_FALSE(WriteFutabaProjectFor((dir / "rando.asm").string(), base_path)
                   .ok())
      << "would build over the base";
}

TEST_F(AlttprBaseTest, PatchRefusesBytesTheBaseOwns) {
  auto edited = base_;
  edited[0xD1F15] ^= 0xFF;  // song 15's table entry
  auto patch = MakeBasePatch(base_, edited, {});
  EXPECT_FALSE(patch.ok());
}

}  // namespace
}  // namespace yaze::zelda3::alttpr
