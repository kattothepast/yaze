// Tracker modules: reading MOD, S3M, XM and IT files, and turning them into
// ALTTP songs. The files are built here byte by byte.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "zelda3/music/midi_import.h"
#include "zelda3/music/phrase_compress.h"
#include "zelda3/music/spc_serializer.h"
#include "zelda3/music/tracker_import.h"
#include "zelda3/music/tracker_module.h"

namespace yaze::zelda3::music {
namespace {

void Put16(std::vector<uint8_t>& d, size_t at, int v) {
  d[at] = v & 0xFF;
  d[at + 1] = (v >> 8) & 0xFF;
}
void Put32(std::vector<uint8_t>& d, size_t at, uint32_t v) {
  for (int i = 0; i < 4; ++i) d[at + i] = (v >> (8 * i)) & 0xFF;
}
void PutStr(std::vector<uint8_t>& d, size_t at, const std::string& s) {
  std::memcpy(d.data() + at, s.data(), s.size());
}

std::vector<int8_t> Square(int period, int cycles) {
  std::vector<int8_t> out;
  for (int c = 0; c < cycles; ++c)
    for (int i = 0; i < period; ++i) out.push_back(i < period / 2 ? 100 : -100);
  return out;
}

// --- MOD ---------------------------------------------------------------

struct ModCell {
  int note = -1;  // MIDI-style (60 = period 428)
  int sample = 0;
  int effect = 0;
  int param = 0;
};

struct ModSpec {
  std::vector<std::vector<int8_t>> samples;  // looped whole
  std::vector<bool> loops;
  std::vector<int> orders;
  std::vector<std::vector<ModCell>> patterns;  // 64 rows * 4 channels
};

std::vector<uint8_t> BuildMod(const ModSpec& spec) {
  int npat = 0;
  for (int o : spec.orders) npat = std::max(npat, o + 1);
  std::vector<uint8_t> d(1084 + npat * 1024, 0);
  PutStr(d, 0, "test mod");
  for (size_t i = 0; i < spec.samples.size(); ++i) {
    const size_t h = 20 + i * 30;
    PutStr(d, h, "smp" + std::to_string(i));
    const int words = static_cast<int>(spec.samples[i].size() / 2);
    d[h + 22] = words >> 8;
    d[h + 23] = words & 0xFF;
    d[h + 25] = 64;
    if (i < spec.loops.size() && spec.loops[i]) {
      d[h + 28] = words >> 8;
      d[h + 29] = words & 0xFF;
    } else {
      d[h + 29] = 1;
    }
  }
  d[950] = static_cast<uint8_t>(spec.orders.size());
  d[951] = 0;
  for (size_t i = 0; i < spec.orders.size(); ++i) d[952 + i] = spec.orders[i];
  PutStr(d, 1080, "M.K.");
  for (int p = 0; p < npat; ++p) {
    if (p >= static_cast<int>(spec.patterns.size())) continue;
    for (int k = 0; k < 256 && k < static_cast<int>(spec.patterns[p].size()); ++k) {
      const ModCell& c = spec.patterns[p][k];
      const size_t at = 1084 + p * 1024 + k * 4;
      const int period =
          c.note < 0 ? 0
                     : static_cast<int>(std::lround(428.0 * std::pow(2.0, (60 - c.note) / 12.0)));
      d[at] = (c.sample & 0xF0) | ((period >> 8) & 0x0F);
      d[at + 1] = period & 0xFF;
      d[at + 2] = ((c.sample & 0x0F) << 4) | (c.effect & 0x0F);
      d[at + 3] = c.param;
    }
  }
  for (const auto& s : spec.samples)
    for (int8_t v : s) d.push_back(static_cast<uint8_t>(v));
  return d;
}

std::vector<ModCell> EmptyPattern() { return std::vector<ModCell>(256); }

TEST(TrackerModuleTest, ReadsMod) {
  ModSpec spec;
  spec.samples = {Square(32, 4)};
  spec.loops = {true};
  spec.orders = {0};
  spec.patterns = {EmptyPattern()};
  spec.patterns[0][0] = {60, 1, 0xF, 0x03};  // speed 3
  spec.patterns[0][4 * 2 + 1] = {72, 1, 0xC, 0x20};  // row 2, ch 1, volume 32
  auto m = LoadTrackerModule(BuildMod(spec));
  ASSERT_TRUE(m.ok()) << m.status();
  EXPECT_EQ(m->format, TrackerFormat::kMod);
  EXPECT_EQ(m->channels, 4);
  ASSERT_EQ(m->samples.size(), 31u);
  EXPECT_EQ(m->samples[0].pcm.size(), 128u);
  EXPECT_TRUE(m->samples[0].loops);
  EXPECT_EQ(m->samples[0].loop_end, 128u);
  EXPECT_NEAR(m->samples[0].pcm[0], 100 / 128.0, 1e-6);
  EXPECT_EQ(m->Cell(0, 0, 0).note, 60);
  EXPECT_EQ(m->Cell(0, 0, 0).instrument, 1);
  EXPECT_EQ(m->Cell(0, 0, 0).effect, kFxSpeed);
  EXPECT_EQ(m->Cell(0, 2, 1).note, 72);
  EXPECT_EQ(m->Cell(0, 2, 1).volume, 32);
}

TEST(TrackerModuleTest, Reads15SampleMod) {
  ModSpec spec;
  spec.samples = {Square(32, 4)};
  spec.loops = {true};
  spec.orders = {0};
  spec.patterns = {EmptyPattern()};
  spec.patterns[0][0] = {60, 1, 0, 0};
  const std::vector<uint8_t> mk = BuildMod(spec);
  // The same song in the old layout: 15 sample headers, no signature.
  std::vector<uint8_t> st(mk.begin(), mk.begin() + 20 + 15 * 30);
  st.push_back(mk[950]);
  st.push_back(0x78);  // Soundtracker's tempo byte
  st.insert(st.end(), mk.begin() + 952, mk.begin() + 1080);
  st.insert(st.end(), mk.begin() + 1084, mk.end());
  auto m = LoadTrackerModule(st);
  ASSERT_TRUE(m.ok()) << m.status();
  EXPECT_EQ(m->channels, 4);
  ASSERT_EQ(m->samples.size(), 15u);
  EXPECT_EQ(m->samples[0].pcm.size(), 128u);
  EXPECT_EQ(m->Cell(0, 0, 0).note, 60);
  EXPECT_EQ(m->Cell(0, 0, 0).instrument, 1);
}

// --- S3M ---------------------------------------------------------------

std::vector<uint8_t> BuildS3m() {
  // One sample, one pattern: C-4 (MIDI 60) with sample 1 on channel 0 and
  // set tempo T $96 there.
  std::vector<uint8_t> d(0x200, 0);
  PutStr(d, 0, "test s3m");
  d[28] = 0x1A;
  d[29] = 16;
  Put16(d, 32, 2);  // orders (one plus the end marker)
  Put16(d, 34, 1);
  Put16(d, 36, 1);
  Put16(d, 40, 0x1320);
  Put16(d, 42, 2);  // unsigned samples
  PutStr(d, 44, "SCRM");
  d[48] = 64;
  d[49] = 4;
  d[50] = 125;
  d[51] = 0x80 | 48;
  for (int i = 0; i < 32; ++i) d[64 + i] = i < 2 ? i * 8 : 255;
  d[96] = 0;
  d[97] = 255;
  // parapointers at 98: instrument at $100 (para 0x10), pattern at $180
  Put16(d, 98, 0x10);
  Put16(d, 100, 0x18);
  // instrument
  const size_t h = 0x100;
  d[h] = 1;
  const uint32_t data_at = 0x200;
  d[h + 13] = 0;
  Put16(d, h + 14, data_at / 16);
  Put32(d, h + 16, 64);
  Put32(d, h + 20, 0);
  Put32(d, h + 24, 64);
  d[h + 28] = 48;
  d[h + 31] = 1;  // loops
  Put32(d, h + 32, 16000);
  PutStr(d, h + 48, "square");
  PutStr(d, h + 76, "SCRS");
  // pattern
  std::vector<uint8_t> pat = {0, 0};
  pat.push_back(32 | 64 | 128 | 0);  // channel 0: note, volume, command
  pat.push_back(0x40);               // C-4
  pat.push_back(1);
  pat.push_back(40);
  pat.push_back('T' - 'A' + 1);
  pat.push_back(0x96);
  pat.push_back(0);  // end of row 0
  for (int r = 1; r < 64; ++r) pat.push_back(0);
  Put16(pat, 0, static_cast<int>(pat.size()));
  std::memcpy(d.data() + 0x180, pat.data(), pat.size());
  for (int i = 0; i < 64; ++i) d.push_back(i < 32 ? 0xE0 : 0x20);  // unsigned
  return d;
}

TEST(TrackerModuleTest, ReadsS3m) {
  auto m = LoadTrackerModule(BuildS3m());
  ASSERT_TRUE(m.ok()) << m.status();
  EXPECT_EQ(m->format, TrackerFormat::kS3m);
  EXPECT_EQ(m->channels, 2);
  EXPECT_EQ(m->initial_speed, 4);
  EXPECT_EQ(m->Cell(0, 0, 0).note, 60);
  EXPECT_EQ(m->Cell(0, 0, 0).volume, 40);
  EXPECT_EQ(m->Cell(0, 0, 0).effect, kFxTempo);
  EXPECT_EQ(m->Cell(0, 0, 0).param, 0x96);
  ASSERT_EQ(m->samples.size(), 1u);
  EXPECT_DOUBLE_EQ(m->samples[0].c5_rate, 16000);
  EXPECT_NEAR(m->samples[0].pcm[0], (0xE0 - 128) / 128.0, 1e-6);
  EXPECT_LT(m->channel_pan[0], 32);
  EXPECT_GT(m->channel_pan[1], 32);
}

// --- XM ----------------------------------------------------------------

std::vector<uint8_t> BuildXm() {
  std::vector<uint8_t> d(60 + 276, 0);
  PutStr(d, 0, "Extended Module: test xm");
  d[37] = 0x1A;
  Put16(d, 58, 0x0104);
  Put32(d, 60, 276);
  Put16(d, 64, 1);  // song length
  Put16(d, 68, 2);  // channels
  Put16(d, 70, 1);  // patterns
  Put16(d, 72, 1);  // instruments
  Put16(d, 74, 1);  // linear
  Put16(d, 76, 6);
  Put16(d, 78, 140);
  d[80] = 0;
  // pattern: 4 rows; row 0 ch0 = C-4 (note 49) ins 1 vol 0x30, rest empty
  std::vector<uint8_t> pdata = {49, 1, 0x10 + 0x30, 0, 0};
  for (int k = 0; k < 7; ++k) pdata.push_back(0x80);
  size_t at = d.size();
  d.resize(at + 9);
  Put32(d, at, 9);
  Put16(d, at + 5, 4);
  Put16(d, at + 7, static_cast<int>(pdata.size()));
  d.insert(d.end(), pdata.begin(), pdata.end());
  // instrument with one sample
  at = d.size();
  d.resize(at + 263, 0);
  Put32(d, at, 263);
  PutStr(d, at + 4, "lead");
  Put16(d, at + 27, 1);
  Put32(d, at + 29, 40);
  // sample header
  at = d.size();
  d.resize(at + 40, 0);
  Put32(d, at, 32);      // bytes
  Put32(d, at + 4, 0);
  Put32(d, at + 8, 32);  // loop length
  d[at + 12] = 50;
  d[at + 14] = 1;  // forward loop, 8-bit
  d[at + 15] = 128;
  d[at + 16] = 12;  // relative note: an octave up
  PutStr(d, at + 18, "lead");
  // delta-coded data: +10 each step
  for (int i = 0; i < 32; ++i) d.push_back(10);
  return d;
}

TEST(TrackerModuleTest, ReadsXm) {
  auto m = LoadTrackerModule(BuildXm());
  ASSERT_TRUE(m.ok()) << m.status();
  EXPECT_EQ(m->format, TrackerFormat::kXm);
  EXPECT_TRUE(m->linear_slides);
  EXPECT_EQ(m->initial_tempo, 140);
  EXPECT_EQ(m->Cell(0, 0, 0).note, 60);
  EXPECT_EQ(m->Cell(0, 0, 0).volume, 0x30);
  ASSERT_EQ(m->samples.size(), 1u);
  EXPECT_NEAR(m->samples[0].c5_rate, 8363 * 2.0, 0.01);
  EXPECT_NEAR(m->samples[0].pcm[2], 30 / 128.0, 1e-6);
  ASSERT_EQ(m->instruments.size(), 1u);
  EXPECT_EQ(m->instruments[0].sample_for_note[60], 0);
}

// --- IT ----------------------------------------------------------------

// Packs 8-bit deltas as IT compression at a fixed width of 9 bits.
std::vector<uint8_t> CompressIt8(const std::vector<int8_t>& pcm) {
  std::vector<uint8_t> bits;
  int bit = 0;
  uint8_t cur = 0;
  int8_t prev = 0;
  auto put = [&](uint32_t v, int n) {
    for (int i = 0; i < n; ++i) {
      cur |= ((v >> i) & 1) << bit;
      if (++bit == 8) {
        bits.push_back(cur);
        cur = 0;
        bit = 0;
      }
    }
  };
  for (int8_t s : pcm) {
    put(static_cast<uint8_t>(s - prev), 9);
    prev = s;
  }
  if (bit) bits.push_back(cur);
  std::vector<uint8_t> out = {static_cast<uint8_t>(bits.size() & 0xFF),
                              static_cast<uint8_t>(bits.size() >> 8)};
  out.insert(out.end(), bits.begin(), bits.end());
  return out;
}

TEST(TrackerModuleTest, DecompressesItSamples) {
  std::vector<int8_t> pcm;
  for (int i = 0; i < 300; ++i)
    pcm.push_back(static_cast<int8_t>(std::lround(100 * std::sin(i * 0.1))));
  const auto packed = CompressIt8(pcm);
  const auto out = DecompressItSample(packed.data(), packed.size(), pcm.size(),
                                      false, false);
  ASSERT_EQ(out.size(), pcm.size());
  for (size_t i = 0; i < pcm.size(); ++i) ASSERT_EQ(out[i], pcm[i]) << i;
}

std::vector<uint8_t> BuildIt() {
  // Header, 1 order, 1 sample (compressed), 1 pattern.
  std::vector<uint8_t> d(0xC0 + 1 + 4 + 4, 0);
  PutStr(d, 0, "IMPM");
  PutStr(d, 4, "test it");
  Put16(d, 32, 1);
  Put16(d, 34, 0);
  Put16(d, 36, 1);
  Put16(d, 38, 1);
  Put16(d, 40, 0x0214);
  Put16(d, 42, 0x0214);
  Put16(d, 44, 1 | 8);  // stereo, linear slides
  d[48] = 128;
  d[49] = 48;
  d[50] = 6;
  d[51] = 125;
  for (int i = 0; i < 64; ++i) {
    d[64 + i] = 32;
    d[128 + i] = 64;
  }
  d[0xC0] = 0;  // order
  const size_t smp_ptr = 0xC1, pat_ptr = 0xC5;
  // sample header
  const size_t sh = d.size();
  d.resize(sh + 80, 0);
  PutStr(d, sh, "IMPS");
  d[sh + 17] = 64;
  d[sh + 18] = 1 | 8 | 16;  // has data, compressed, loops
  d[sh + 19] = 64;
  PutStr(d, sh + 20, "sine");
  d[sh + 46] = 1;  // signed
  std::vector<int8_t> pcm;
  for (int i = 0; i < 64; ++i)
    pcm.push_back(static_cast<int8_t>(std::lround(90 * std::sin(i * M_PI / 32))));
  Put32(d, sh + 48, 64);
  Put32(d, sh + 52, 0);
  Put32(d, sh + 56, 64);
  Put32(d, sh + 60, 16000);
  Put32(d, smp_ptr, static_cast<uint32_t>(sh));
  // pattern: row 0 ch 0: note 60 sample 1; row 8 ch 0: note off
  std::vector<uint8_t> rows;
  rows.insert(rows.end(), {0x81, 0x03, 60, 1, 0});
  for (int r = 1; r < 8; ++r) rows.push_back(0);
  rows.insert(rows.end(), {0x81, 0x01, 255, 0});
  for (int r = 9; r < 16; ++r) rows.push_back(0);
  const size_t pt = d.size();
  d.resize(pt + 8, 0);
  Put16(d, pt, static_cast<int>(rows.size()));
  Put16(d, pt + 2, 16);
  d.insert(d.end(), rows.begin(), rows.end());
  Put32(d, pat_ptr, static_cast<uint32_t>(pt));
  const size_t data_at = d.size();
  const auto packed = CompressIt8(pcm);
  d.insert(d.end(), packed.begin(), packed.end());
  Put32(d, sh + 72, static_cast<uint32_t>(data_at));
  return d;
}

TEST(TrackerModuleTest, ReadsIt) {
  auto m = LoadTrackerModule(BuildIt());
  ASSERT_TRUE(m.ok()) << m.status();
  EXPECT_EQ(m->format, TrackerFormat::kIt);
  EXPECT_EQ(m->channels, 1);
  ASSERT_EQ(m->patterns.size(), 1u);
  EXPECT_EQ(m->patterns[0].rows, 16);
  EXPECT_EQ(m->Cell(0, 0, 0).note, 60);
  EXPECT_EQ(m->Cell(0, 8, 0).note, TrackerCell::kNoteOff);
  ASSERT_EQ(m->samples.size(), 1u);
  ASSERT_EQ(m->samples[0].pcm.size(), 64u);
  EXPECT_NEAR(m->samples[0].pcm[16], 90 / 128.0, 1e-6);
  EXPECT_TRUE(m->samples[0].loops);
}

TEST(TrackerModuleTest, RejectsOtherFiles) {
  std::vector<uint8_t> junk(2000, 0x41);
  EXPECT_FALSE(LoadTrackerModule(junk).ok());
}

// --- Import ------------------------------------------------------------

struct Found {
  int notes = 0;
  std::vector<int> pitches;
  std::vector<MusicCommand> commands;
};

Found Scan(const MusicSong& song) {
  // Calls are expanded: a subroutine's notes count each time it plays.
  Found f;
  auto visit = [&](const MusicTrack& t, int times, auto& self) -> void {
    for (const auto& e : t.events) {
      if (e.type == TrackEvent::Type::Note && e.note.IsNote()) {
        f.notes += times;
        for (int k = 0; k < times; ++k) f.pitches.push_back(e.note.pitch);
      }
      if (e.type != TrackEvent::Type::Command) continue;
      if (e.command.IsSubroutine()) {
        self(song.subroutines.at(e.command.GetSubroutineAddress()),
             times * e.command.GetSubroutineRepeatCount(), self);
      } else {
        f.commands.push_back(e.command);
      }
    }
  };
  for (const auto& seg : song.segments)
    for (const auto& t : seg.tracks) visit(t, 1, visit);
  return f;
}

bool Has(const Found& f, uint8_t op) {
  for (const auto& c : f.commands)
    if (c.opcode == op) return true;
  return false;
}

TEST(TrackerImportTest, NotesTempoAndInstruments) {
  ModSpec spec;
  spec.samples = {Square(32, 4), Square(16, 8)};
  spec.loops = {true, true};
  spec.orders = {0, 0};
  spec.patterns = {EmptyPattern()};
  auto& p = spec.patterns[0];
  for (int r = 0; r < 64; r += 8) p[r * 4] = {60 + (r / 8) % 3, 1, 0, 0};
  for (int r = 0; r < 64; r += 16) p[r * 4 + 1] = {48, 2, 0, 0};
  auto result = ImportTrackerFile(BuildMod(spec), TrackerImportOptions{});
  ASSERT_TRUE(result.ok()) << result.status();
  const auto& song = result->song;
  EXPECT_EQ(result->report.voices, 2);
  EXPECT_EQ(result->instruments.size(), 2u);
  // MOD default: speed 6 at 125 BPM, 2 song ticks per tracker tick
  // -> tempo 0.2048 * 125 * 2 = 51.
  EXPECT_EQ(result->report.ticks_per_tracker_tick, 2);
  EXPECT_EQ(result->report.tempo, 51);
  // The order list repeats pattern 0: two patterns, looping to the start.
  EXPECT_EQ(song.segments.size(), 2u);
  EXPECT_EQ(song.loop_point, 0);
  const Found f = Scan(song);
  EXPECT_EQ(f.notes, 2 * (8 + 4));
  // Note 60 written as C4 ($A4) with no octave shift.
  EXPECT_EQ(result->instruments[0].octave_shift, 0);
  EXPECT_EQ(f.pitches.front(), 0xA4);
  // Repeated patterns serialize to shared tracks.
  const int one = SpcSerializer::CalculateRequiredSpace(song);
  MusicSong single = song;
  single.segments.resize(1);
  EXPECT_LT(one - SpcSerializer::CalculateRequiredSpace(single), 30);
}

TEST(TrackerImportTest, SlidesBecomeFadesAndPitchSlides) {
  ModSpec spec;
  spec.samples = {Square(32, 4)};
  spec.loops = {true};
  spec.orders = {0};
  spec.patterns = {EmptyPattern()};
  auto& p = spec.patterns[0];
  p[0] = {60, 1, 0, 0};
  for (int r = 1; r < 8; ++r) p[r * 4] = {-1, 0, 0xA, 0x04};  // volume down
  p[16 * 4] = {60, 1, 0, 0};
  for (int r = 17; r < 24; ++r) p[r * 4] = {-1, 0, 0x1, 0x10};  // porta up
  auto result = ImportTrackerFile(BuildMod(spec), TrackerImportOptions{});
  ASSERT_TRUE(result.ok()) << result.status();
  const Found f = Scan(result->song);
  EXPECT_TRUE(Has(f, 0xEE)) << "volume slide as a fade";
  EXPECT_TRUE(Has(f, 0xF9)) << "portamento as a pitch slide";
}

TEST(TrackerImportTest, ExtraChannelsShareSongChannels) {
  // 8 channels of short notes that take turns fit in 2 song channels.
  ModSpec spec;
  spec.samples = {Square(32, 1)};
  spec.loops = {false};
  spec.orders = {0};
  spec.patterns = {EmptyPattern()};
  auto& p = spec.patterns[0];
  for (int r = 0; r < 64; r += 4) p[r * 4 + (r / 4) % 4] = {60, 1, 0, 0};
  TrackerImportOptions o;
  o.max_voices = 2;
  auto result = ImportTrackerFile(BuildMod(spec), o);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->report.dropped_notes, 0);
  EXPECT_LE(result->report.voices, 2);
  EXPECT_EQ(Scan(result->song).notes, 16);
}

TEST(TrackerImportTest, VanillaInstrumentsByName) {
  TrackerSample s;
  s.pcm.assign(1000, 0.0f);
  EXPECT_EQ(GuessVanillaInstrument("Grand Piano", s),
            static_cast<int>(AlttpInstrument::kPiano));
  EXPECT_EQ(GuessVanillaInstrument("snare 2", s),
            static_cast<int>(AlttpInstrument::kSnareA));
  EXPECT_EQ(GuessVanillaInstrument("Strings", s),
            static_cast<int>(AlttpInstrument::kStringsA));
}

// --- Phrase compression -------------------------------------------------

// (pitch, length) of every unit a track plays, calls expanded.
std::vector<std::pair<int, int>> Played(const MusicSong& song,
                                        const MusicTrack& track) {
  std::vector<std::pair<int, int>> out;
  for (size_t i = 0; i < track.events.size(); ++i) {
    const auto& e = track.events[i];
    if (e.type == TrackEvent::Type::Command && e.command.IsSubroutine()) {
      const auto& sub = song.subroutines.at(e.command.GetSubroutineAddress());
      for (int r = 0; r < e.command.GetSubroutineRepeatCount(); ++r)
        for (const auto& se : sub.events)
          if (se.type == TrackEvent::Type::Note)
            out.push_back({se.note.pitch, se.note.duration});
    } else if (e.type == TrackEvent::Type::Note) {
      uint32_t next = e.tick + e.note.duration;
      if (i + 1 < track.events.size())
        next = std::min<uint32_t>(next, track.events[i + 1].tick);
      out.push_back({e.note.pitch, static_cast<int>(next - e.tick)});
    }
  }
  return out;
}

TEST(PhraseCompressTest, RepeatsBecomeCallsAndPlayTheSame) {
  MusicSong song;
  MusicSegment seg;
  auto& ev = seg.tracks[0].events;
  uint16_t t = 0;
  ev.push_back(TrackEvent::MakeCommand(t, 0xE0, 3));
  const uint8_t riff[] = {0xA4, 0xA7, 0xAB, 0xA7, 0xA4, 0xA0};
  for (int bar = 0; bar < 8; ++bar) {
    for (uint8_t p : riff) {
      ev.push_back(TrackEvent::MakeNote(t, p, 12, 0x7D));
      t += 12;
    }
    ev.push_back(TrackEvent::MakeNote(t, bar % 2 ? 0x98 : 0x9C, 24, 0x7D));
    t += 24;
  }
  ev.push_back(TrackEvent::MakeEnd(t));
  seg.tracks[0].is_empty = false;
  song.segments.push_back(seg);
  const MusicSong before = song;
  auto plain = SpcSerializer::BuildSongImage(before);
  ASSERT_TRUE(plain.ok());

  const auto report = CompressRepeatedPhrases(song);
  EXPECT_GE(report.subroutines, 1);
  EXPECT_FALSE(song.subroutines.empty());
  auto packed = SpcSerializer::BuildSongImage(song);
  ASSERT_TRUE(packed.ok()) << packed.status();
  EXPECT_LT(packed->TotalSize(), plain->TotalSize() * 2 / 3);
  EXPECT_EQ(Played(song, song.segments[0].tracks[0]),
            Played(before, before.segments[0].tracks[0]));
  // A riff right before a tie is not cut there.
  for (const auto& [addr, sub] : song.subroutines)
    EXPECT_NE(sub.events.front().note.pitch, kNoteTie);
}

}  // namespace
}  // namespace yaze::zelda3::music
