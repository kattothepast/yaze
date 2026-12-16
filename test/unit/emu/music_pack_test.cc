// Music packs: all song banks rebuilt in free banks. Needs
// YAZE_ALTTPR_BASE_ROM (a built ALTTPR base).
#include "zelda3/music/music_pack.h"

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "app/emu/audio/spc_song_render.h"
#include "gtest/gtest.h"
#include "zelda3/music/song_data.h"

namespace yaze::zelda3::music {
namespace {

std::vector<uint8_t> LoadBase() {
  const char* path = std::getenv("YAZE_ALTTPR_BASE_ROM");
  if (!path)
    return {};
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

// A song of whole notes on one custom sine instrument.
PackSong SineSong(int id, double rate) {
  PackSong s;
  s.id = id;
  PackInstrument ins;
  ins.name = "sine";
  ins.rate = rate;
  ins.loops = true;
  ins.loop_start = 0;
  const int period = 64;
  for (int i = 0; i < period * 4; ++i)
    ins.pcm.push_back(0.6f * std::sin(2 * M_PI * i / period));
  ins.lowest_note = ins.highest_note = 69;
  s.instruments.push_back(ins);
  MusicSegment seg;
  auto& ev = seg.tracks[0].events;
  ev.push_back(TrackEvent::MakeCommand(0, 0xE5, 0xC0));
  ev.push_back(TrackEvent::MakeCommand(0, 0xE7, 0x40));
  ev.push_back(TrackEvent::MakeCommand(0, 0xE0, 0));
  ev.push_back(TrackEvent::MakeCommand(0, 0xED, 0xC0));
  ev.push_back(TrackEvent::MakeCommand(0, 0xE1, 10));
  ev.push_back(TrackEvent::MakeNote(0, 0xA4 + 9, 0x60, 0x7F));  // A4 = 69
  ev.push_back(TrackEvent::MakeEnd(0x60));
  seg.tracks[0].is_empty = false;
  seg.tracks[0].CalculateDuration();
  s.song.segments.push_back(seg);
  s.song.loop_point = 0;
  return s;
}

// Dominant frequency by zero crossings of the left channel.
double Frequency(const emu::RenderedAudio& a, double from_s, double to_s) {
  const size_t from = static_cast<size_t>(from_s * a.sample_rate);
  const size_t to = std::min(a.stereo.size() / 2,
                             static_cast<size_t>(to_s * a.sample_rate));
  int crossings = 0;
  for (size_t i = from + 1; i < to; ++i) {
    if (a.stereo[2 * (i - 1)] < 0 && a.stereo[2 * i] >= 0) ++crossings;
  }
  return crossings / ((to - from) / static_cast<double>(a.sample_rate));
}

TEST(MusicPackTest, CustomSampleSongPlaysAtPitchFromTheNewChain) {
  auto rom = LoadBase();
  if (rom.empty())
    GTEST_SKIP() << "YAZE_ALTTPR_BASE_ROM is not set";
  std::vector<PackSong> songs = {SineSong(2, 64 * 440.0 / std::pow(2.0, 0.75)),
                                 SineSong(17, 64 * 440.0 / std::pow(2.0, 0.75))};
  MusicPackOptions options;
  auto report = BuildMusicPack(rom, songs, options);
  ASSERT_TRUE(report.ok()) << report.status();
  auto chains = ReadSpcLoaderChains(rom);
  ASSERT_TRUE(chains.ok());
  EXPECT_EQ((*chains)[0], report->chain_pc[0]);
  EXPECT_GE((*chains)[0], 0x34u * 0x8000);
  for (int id : {2, 17}) {
    auto audio = emu::RenderRomSong(rom, (*chains)[PackBankForSong(id) + 1],
                                    static_cast<uint8_t>(id), 1.5);
    ASSERT_TRUE(audio.ok()) << audio.status();
    EXPECT_GT(emu::PeakLevel(*audio), 2000) << id;
    EXPECT_NEAR(Frequency(*audio, 0.3, 1.2), 440.0, 8.0) << id;
  }
  // The rest of the songs keep their vanilla music.
  auto other = emu::RenderRomSong(rom, (*chains)[2], 18, 2.0);
  ASSERT_TRUE(other.ok());
  EXPECT_GT(emu::PeakLevel(*other), 1000);
}

TEST(MusicPackTest, UnreplacedSongsSoundAsBeforeWithEcho) {
  auto base = LoadBase();
  if (base.empty())
    GTEST_SKIP() << "YAZE_ALTTPR_BASE_ROM is not set";
  auto rom = base;
  MusicPackOptions options;
  options.echo = true;
  auto report = BuildMusicPack(rom, {}, options);
  ASSERT_TRUE(report.ok()) << report.status();
  auto chains = ReadSpcLoaderChains(rom);
  ASSERT_TRUE(chains.ok());
  for (int id : {2, 7, 11, 16, 24, 32}) {
    const int bank = PackBankForSong(id) + 1;
    const uint32_t vanilla[4] = {0xC8000, 0xD1EF5, 0xD8000, 0xD5380};
    auto before = emu::RenderRomSong(base, vanilla[bank], id, 3.0);
    auto after = emu::RenderRomSong(rom, (*chains)[bank], id, 3.0);
    ASSERT_TRUE(before.ok() && after.ok());
    ASSERT_EQ(before->stereo.size(), after->stereo.size());
    // Re-encoded tracks run a few driver cycles apart, which moves key-ons
    // by a sample or two; the loudness of every tenth of a second matches.
    const size_t window = 6400;
    for (size_t w = 0; w + window <= before->stereo.size(); w += window) {
      double e0 = 0, e1 = 0;
      for (size_t i = w; i < w + window; ++i) {
        e0 += double(before->stereo[i]) * before->stereo[i];
        e1 += double(after->stereo[i]) * after->stereo[i];
      }
      const double db = 10 * std::log10((e1 + window) / (e0 + window));
      EXPECT_NEAR(db, 0.0, 1.0) << "song " << id << " at " << w / 64000.0
                                << " s";
    }
  }
}

TEST(MusicPackTest, SilenceAndRefusals) {
  auto rom = LoadBase();
  if (rom.empty())
    GTEST_SKIP() << "YAZE_ALTTPR_BASE_ROM is not set";
  MusicPackOptions options;
  options.keep_unreplaced = false;
  auto packed = rom;
  ASSERT_TRUE(BuildMusicPack(packed, {}, options).ok());
  auto chains = ReadSpcLoaderChains(packed);
  ASSERT_TRUE(chains.ok());
  auto audio = emu::RenderRomSong(packed, (*chains)[1], 2, 1.5);
  ASSERT_TRUE(audio.ok());
  EXPECT_LT(emu::PeakLevel(*audio), 64);
  // A packed ROM is not packed again; banks in use are refused.
  EXPECT_FALSE(BuildMusicPack(packed, {}, options).ok());
  options.rom_banks = {{0x30, 0x30}};
  auto again = rom;
  EXPECT_FALSE(BuildMusicPack(again, {}, options).ok());
}

}  // namespace
}  // namespace yaze::zelda3::music
