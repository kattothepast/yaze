// Offline song rendering. Needs YAZE_ALTTPR_BASE_ROM (any ALTTP ROM works:
// the SPC chains sit at the same place in the US and JP releases).
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "app/emu/audio/spc_song_render.h"
#include "gtest/gtest.h"

namespace yaze::emu {
namespace {

TEST(SpcSongRenderTest, LightWorldThemeIsAudible) {
  const char* path = std::getenv("YAZE_ALTTPR_BASE_ROM");
  if (!path)
    GTEST_SKIP() << "YAZE_ALTTPR_BASE_ROM is not set";
  std::ifstream in(path, std::ios::binary);
  const std::vector<uint8_t> rom{std::istreambuf_iterator<char>(in), {}};
  auto audio = RenderRomSong(rom, 0xD1EF5, 2, 4.0);
  ASSERT_TRUE(audio.ok()) << audio.status();
  EXPECT_GT(audio->stereo.size(), 32000u * 2 * 3);
  EXPECT_GT(PeakLevel(*audio), 2000);
  if (const char* out = std::getenv("YAZE_RENDER_OUT")) {
    std::ofstream f(out, std::ios::binary);
    f.write(reinterpret_cast<const char*>(audio->stereo.data()),
            audio->stereo.size() * 2);
  }
}

}  // namespace
}  // namespace yaze::emu
