// alttpr-view, alttpr-export and alttpr-music. Need YAZE_ALTTPR_BASE_ROM.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "cli/handlers/game/alttpr_commands.h"
#include "cli/handlers/game/alttpr_music_command.h"
#include "gtest/gtest.h"

namespace yaze::cli::handlers {
namespace {

namespace fs = std::filesystem;

std::vector<uint8_t> ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

TEST(AlttprCommandsTest, ViewThenExport) {
  const char* base = std::getenv("YAZE_ALTTPR_BASE_ROM");
  if (!base)
    GTEST_SKIP() << "YAZE_ALTTPR_BASE_ROM is not set";
  const fs::path dir = fs::temp_directory_path() / "yaze_alttpr_cli_test";
  fs::create_directories(dir);
  const auto view = (dir / "view.sfc").string();
  const auto patch = (dir / "edits.asm").string();
  const auto project = (dir / "edits.futaba").string();

  AlttprViewCommandHandler view_cmd;
  std::string output;
  ASSERT_TRUE(
      view_cmd.Run({"--base", base, "--out", view}, nullptr, &output).ok())
      << output;
  EXPECT_NE(output.find("sprite list"), std::string::npos) << output;

  // Change one music byte in the view.
  auto bytes = ReadFile(view);
  ASSERT_EQ(bytes.size(), 0x200000u);
  bytes[0xD1F40] ^= 0x01;
  std::ofstream(view, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()), bytes.size());

  AlttprExportCommandHandler export_cmd;
  output.clear();
  const auto status =
      export_cmd.Run({"--base", base, "--view", view, "--out", patch,
                      "--futaba-project"},
                     nullptr, &output);
  ASSERT_TRUE(status.ok()) << status << output;
  EXPECT_NE(output.find("\"music_bytes\": 1"), std::string::npos) << output;
  const auto asm_text = ReadFile(patch);
  EXPECT_NE(std::string(asm_text.begin(), asm_text.end()).find("org $"),
            std::string::npos);
  const auto project_bytes = ReadFile(project);
  const std::string project_text(project_bytes.begin(), project_bytes.end());
  EXPECT_NE(project_text.find("edits.asm"), std::string::npos) << project_text;
  EXPECT_NE(project_text.find("edits.sfc"), std::string::npos) << project_text;

  // The view is not accepted as a base: its header says US.
  output.clear();
  EXPECT_FALSE(export_cmd
                   .Run({"--base", view, "--view", view, "--out", patch},
                        nullptr, &output)
                   .ok())
      << "a view is not a base";
}


// A format 0 file: 120 BPM, a flute playing C5 D5 E5 F5 in quarters.
std::vector<uint8_t> TinyMidi() {
  std::vector<uint8_t> track = {0x00, 0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20,
                                0x00, 0xC0, 73};
  for (uint8_t key : {72, 74, 76, 77}) {
    track.insert(track.end(), {0x00, 0x90, key, 100, 0x60, 0x80, key, 0});
  }
  track.insert(track.end(), {0x00, 0xFF, 0x2F, 0x00});
  std::vector<uint8_t> out = {'M', 'T', 'h', 'd', 0, 0, 0, 6,
                              0,   0,   0,   1,   0, 96};
  out.insert(out.end(), {'M', 'T', 'r', 'k', 0, 0, 0,
                         static_cast<uint8_t>(track.size())});
  out.insert(out.end(), track.begin(), track.end());
  return out;
}

TEST(AlttprCommandsTest, MusicReplacesASongAndPreviewsIt) {
  const char* base = std::getenv("YAZE_ALTTPR_BASE_ROM");
  if (!base)
    GTEST_SKIP() << "YAZE_ALTTPR_BASE_ROM is not set";
  const fs::path dir = fs::temp_directory_path() / "yaze_alttpr_music_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto midi = (dir / "tune.mid").string();
  const auto bytes = TinyMidi();
  std::ofstream(midi, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  const auto patch = (dir / "music.asm").string();
  const auto previews = (dir / "previews").string();

  AlttprMusicCommandHandler cmd;
  std::string output;
  auto status = cmd.Run({"--base", base, "--out", patch, "--song",
                         "2=" + midi, "--preview-dir", previews,
                         "--preview-seconds", "2"},
                        nullptr, &output);
  ASSERT_TRUE(status.ok()) << status << output;
  EXPECT_NE(output.find("4 notes on 1 channels"), std::string::npos) << output;
  const auto asm_bytes = ReadFile(patch);
  EXPECT_NE(std::string(asm_bytes.begin(), asm_bytes.end()).find("org $"),
            std::string::npos);
  EXPECT_TRUE(fs::exists(fs::path(previews) / "song02_tune.wav"));

  // Songs 13 and 15 share data the randomizer repoints.
  output.clear();
  EXPECT_FALSE(cmd.Run({"--base", base, "--out", patch, "--song",
                        "15=" + midi},
                       nullptr, &output)
                   .ok());
}

}  // namespace
}  // namespace yaze::cli::handlers
