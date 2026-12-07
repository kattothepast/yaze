// alttpr-view and alttpr-export. Needs YAZE_ALTTPR_BASE_ROM.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "cli/handlers/game/alttpr_commands.h"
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
                      "--futaba-project", project},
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

}  // namespace
}  // namespace yaze::cli::handlers
