// Tests for building ALTTP songs from Standard MIDI Files.

#include "zelda3/music/midi_import.h"

#include <algorithm>
#include <cstdint>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "zelda3/music/song_data.h"
#include "zelda3/music/spc_serializer.h"

namespace yaze {
namespace zelda3 {
namespace music {
namespace {

constexpr int kPpq = 96;

// A format 1 file: a tempo/meter track and one track per part. A note is
// (start, length) in quarters, key and velocity.
using MidiNote = std::tuple<double, double, int, int>;
struct Part {
  int channel;
  int program;
  std::vector<MidiNote> notes;
};

void PutVarLen(std::vector<uint8_t>& out, uint32_t v) {
  uint8_t buf[4];
  int n = 0;
  buf[n++] = v & 0x7F;
  while (v >>= 7)
    buf[n++] = static_cast<uint8_t>(0x80 | (v & 0x7F));
  while (n--)
    out.push_back(buf[n]);
}

void PutTrack(std::vector<uint8_t>& out, const std::vector<uint8_t>& body) {
  out.insert(out.end(), {'M', 'T', 'r', 'k'});
  const uint32_t n = static_cast<uint32_t>(body.size());
  out.insert(out.end(), {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8),
                         uint8_t(n)});
  out.insert(out.end(), body.begin(), body.end());
}

std::vector<uint8_t> MakeMidi(double bpm, int beats_per_bar,
                              const std::vector<Part>& parts) {
  std::vector<uint8_t> out = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1};
  const uint16_t tracks = static_cast<uint16_t>(parts.size() + 1);
  out.insert(out.end(), {uint8_t(tracks >> 8), uint8_t(tracks), 0, kPpq});

  std::vector<uint8_t> meta;
  const uint32_t uspq = static_cast<uint32_t>(60e6 / bpm);
  meta.insert(meta.end(), {0, 0xFF, 0x51, 3, uint8_t(uspq >> 16),
                           uint8_t(uspq >> 8), uint8_t(uspq)});
  meta.insert(meta.end(),
              {0, 0xFF, 0x58, 4, uint8_t(beats_per_bar), 2, 24, 8});
  meta.insert(meta.end(), {0, 0xFF, 0x2F, 0});
  PutTrack(out, meta);

  for (const auto& part : parts) {
    struct Ev {
      uint32_t tick;
      int order;
      std::vector<uint8_t> msg;
    };
    std::vector<Ev> evs;
    const uint8_t ch = static_cast<uint8_t>(part.channel);
    evs.push_back({0, 0, {uint8_t(0xC0 | ch), uint8_t(part.program)}});
    for (const auto& [start, length, key, vel] : part.notes) {
      const auto a = static_cast<uint32_t>(start * kPpq + 0.5);
      const auto b = static_cast<uint32_t>((start + length) * kPpq + 0.5);
      evs.push_back({a, 2, {uint8_t(0x90 | ch), uint8_t(key), uint8_t(vel)}});
      evs.push_back({b, 1, {uint8_t(0x80 | ch), uint8_t(key), 0}});
    }
    std::stable_sort(evs.begin(), evs.end(), [](const Ev& x, const Ev& y) {
      return x.tick != y.tick ? x.tick < y.tick : x.order < y.order;
    });
    std::vector<uint8_t> body;
    uint32_t now = 0;
    for (const auto& e : evs) {
      PutVarLen(body, e.tick - now);
      body.insert(body.end(), e.msg.begin(), e.msg.end());
      now = e.tick;
    }
    body.insert(body.end(), {0, 0xFF, 0x2F, 0});
    PutTrack(out, body);
  }
  return out;
}

std::vector<const TrackEvent*> NotesOf(const MusicSong& song, int channel) {
  std::vector<const TrackEvent*> out;
  for (const auto& segment : song.segments)
    for (const auto& ev : segment.tracks[channel].events)
      if (ev.type == TrackEvent::Type::Note)
        out.push_back(&ev);
  return out;
}

constexpr int kPiano = 0;   // GM acoustic grand -> ALTTP piano
constexpr int kFlute = 73;  // GM flute -> ALTTP flute

TEST(MidiImportTest, MelodyKeepsPitchTempoAndLength) {
  std::vector<MidiNote> notes;
  const int keys[] = {60, 62, 64, 65, 67, 69, 71, 72};
  for (int i = 0; i < 8; ++i)
    notes.emplace_back(i, 1.0, keys[i], 100);
  MidiImportReport report;
  auto song = ImportMidi(MakeMidi(120, 4, {{0, kPiano, notes}}), {}, &report);
  ASSERT_TRUE(song.ok()) << song.status();

  EXPECT_EQ(report.voices, 1);
  EXPECT_EQ(report.notes, 8);
  EXPECT_EQ(report.dropped_notes, 0);
  EXPECT_EQ(report.length_ticks, 2u * 4 * 72);
  EXPECT_NEAR(BpmForTempo(report.tempo), 120, 1.0);
  EXPECT_EQ(song->loop_point, 0);

  const auto played = NotesOf(*song, 0);
  ASSERT_EQ(played.size(), 8u);
  for (int i = 0; i < 8; ++i) {
    // N-SPC $80 is C1 (MIDI 24); the piano sounds as written.
    EXPECT_EQ(played[i]->note.pitch, kNoteMinPitch + (keys[i] - 24)) << i;
    EXPECT_EQ(played[i]->note.duration, 72) << i;
    EXPECT_EQ(played[i]->tick % (8 * 72), static_cast<uint32_t>(i * 72) %
                                              (8 * 72));
  }
}

TEST(MidiImportTest, InstrumentsThatSoundHigherAreWrittenLower) {
  // The flute sample sounds an octave above the note written for it.
  auto song =
      ImportMidi(MakeMidi(120, 4, {{0, kFlute, {{0, 4, 72, 100}}}}), {});
  ASSERT_TRUE(song.ok()) << song.status();
  const auto played = NotesOf(*song, 0);
  ASSERT_FALSE(played.empty());
  EXPECT_EQ(played[0]->note.pitch, kNoteMinPitch + (72 - 12 - 24));
}

TEST(MidiImportTest, ShortGapsBecomeArticulationNotRests) {
  // Staccato quarters: each sounds for half its beat.
  std::vector<MidiNote> notes;
  for (int i = 0; i < 8; ++i)
    notes.emplace_back(i, 0.5, 60 + (i % 3), 100);
  auto song = ImportMidi(MakeMidi(120, 4, {{0, kPiano, notes}}), {});
  ASSERT_TRUE(song.ok()) << song.status();
  const auto played = NotesOf(*song, 0);
  ASSERT_EQ(played.size(), 8u);
  // The last note has no next one to reach; the others fill their beat.
  for (size_t i = 0; i + 1 < played.size(); ++i) {
    const auto* ev = played[i];
    EXPECT_TRUE(ev->note.IsNote());
    EXPECT_EQ(ev->note.duration, 72);
    // 0qqqvvvv: a gate near one half.
    EXPECT_EQ((ev->note.velocity >> 4) & 7, 2);
  }
}

TEST(MidiImportTest, ChordsSpreadOverChannels) {
  std::vector<MidiNote> notes;
  for (int bar = 0; bar < 2; ++bar)
    for (int key : {60, 64, 67})
      notes.emplace_back(bar * 4, 4, key, 90);
  MidiImportReport report;
  auto song = ImportMidi(MakeMidi(100, 4, {{0, kPiano, notes}}), {}, &report);
  ASSERT_TRUE(song.ok()) << song.status();
  EXPECT_EQ(report.voices, 3);
  // The top note stays on the first channel.
  EXPECT_EQ(NotesOf(*song, 0)[0]->note.pitch, kNoteMinPitch + (67 - 24));
  EXPECT_EQ(NotesOf(*song, 2)[0]->note.pitch, kNoteMinPitch + (60 - 24));
}

TEST(MidiImportTest, ExtraVoicesAreDroppedAndReported) {
  std::vector<MidiNote> notes;
  for (int key = 60; key < 70; ++key)
    notes.emplace_back(0, 4, key, 90);
  MidiImportOptions options;
  options.max_voices = 4;
  MidiImportReport report;
  auto song =
      ImportMidi(MakeMidi(100, 4, {{0, kPiano, notes}}), options, &report);
  ASSERT_TRUE(song.ok()) << song.status();
  EXPECT_EQ(report.voices, 4);
  EXPECT_EQ(report.dropped_notes, 6);
}

TEST(MidiImportTest, RepeatedPhrasesAreStoredOnce) {
  const std::vector<MidiNote> phrase = {
      {0, 1, 67, 100}, {1, 1, 64, 100}, {2, 0.5, 65, 100},
      {2.5, 0.5, 67, 100}, {3, 1, 69, 100}};
  std::vector<MidiNote> repeated, varied;
  for (int bar = 0; bar < 8; ++bar) {
    for (auto [t, l, k, v] : phrase) {
      repeated.emplace_back(bar * 4 + t, l, k, v);
      varied.emplace_back(bar * 4 + t, l, k + bar, v);
    }
  }
  MidiImportReport a, b;
  ASSERT_TRUE(ImportMidi(MakeMidi(120, 4, {{0, kPiano, repeated}}), {}, &a)
                  .ok());
  ASSERT_TRUE(
      ImportMidi(MakeMidi(120, 4, {{0, kPiano, varied}}), {}, &b).ok());
  EXPECT_GT(a.size_bytes, 0);
  EXPECT_LT(a.size_bytes, b.size_bytes);
}

TEST(MidiImportTest, SongsSerializeWithinTheirReportedSize) {
  std::vector<MidiNote> melody, bass;
  for (int i = 0; i < 32; ++i) {
    melody.emplace_back(i, 0.9, 60 + (i * 5) % 12, 100);
    if (i % 2 == 0)
      bass.emplace_back(i, 1.8, 36 + (i % 8), 90);
  }
  MidiImportReport report;
  auto song = ImportMidi(
      MakeMidi(140, 4, {{0, kFlute, melody}, {1, 33, bass}}), {}, &report);
  ASSERT_TRUE(song.ok()) << song.status();
  auto bytes = SpcSerializer::SerializeSong(*song, 0xD000);
  ASSERT_TRUE(bytes.ok()) << bytes.status();
  EXPECT_EQ(static_cast<int>(bytes->data.size()), report.size_bytes);
}

TEST(MidiImportTest, RejectsDataThatIsNotMidi) {
  EXPECT_FALSE(ImportMidi({'R', 'I', 'F', 'F', 0, 0, 0, 0}, {}).ok());
  EXPECT_FALSE(ImportMidi({}, {}).ok());
}

}  // namespace
}  // namespace music
}  // namespace zelda3
}  // namespace yaze
