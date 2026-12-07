// Tests for music editing: BRR/WAV codecs, the event clipboard, tick-driven
// serialization and saving song banks without moving unedited songs.
//
// The ROM tests read every path in YAZE_MUSIC_TEST_ROMS (separated by ':')
// and are skipped when it is unset.

#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "rom/rom.h"
#include "zelda3/music/brr_codec.h"
#include "zelda3/music/event_clipboard.h"
#include "zelda3/music/music_bank.h"
#include "zelda3/music/song_bank_layout.h"
#include "zelda3/music/spc_parser.h"
#include "zelda3/music/spc_serializer.h"
#include "zelda3/music/wav_io.h"

namespace yaze {
namespace zelda3 {
namespace music {
namespace {

// ---------------------------------------------------------------------------
// BRR
// ---------------------------------------------------------------------------

std::vector<int16_t> Sine(int n, double period, double amp) {
  std::vector<int16_t> out(n);
  for (int i = 0; i < n; ++i)
    out[i] = static_cast<int16_t>(std::lround(
        amp * std::sin(2.0 * 3.14159265358979 * i / period)));
  return out;
}

TEST(MusicBrrTest, EncodeDecodeIsClose) {
  const auto pcm = Sine(256, 32.0, 12000.0);
  const auto brr = BrrCodec::Encode(pcm);
  ASSERT_EQ(brr.size(), 16u * BrrCodec::kBlockBytes);
  const auto back = BrrCodec::Decode(brr);
  ASSERT_EQ(back.size(), pcm.size());
  double err = 0, sig = 0;
  for (size_t i = 0; i < pcm.size(); ++i) {
    err += std::pow(back[i] - pcm[i], 2);
    sig += std::pow(pcm[i], 2);
  }
  EXPECT_GT(10 * std::log10(sig / err), 30.0) << "SNR too low";
  // The last block carries END, nothing else does.
  for (size_t b = 0; b + BrrCodec::kBlockBytes < brr.size();
       b += BrrCodec::kBlockBytes)
    EXPECT_EQ(brr[b] & 1, 0);
  EXPECT_EQ(brr[brr.size() - BrrCodec::kBlockBytes] & 1, 1);
}

TEST(MusicBrrTest, LoopBlockUsesFilterZero) {
  const auto pcm = Sine(320, 40.0, 9000.0);
  BrrCodec::EncodeOptions options;
  options.loop_start = 160;
  auto brr = BrrCodec::EncodeChecked(pcm, options);
  ASSERT_TRUE(brr.ok()) << brr.status();
  const size_t loop_block = 160 / 16 * BrrCodec::kBlockBytes;
  EXPECT_EQ(((*brr)[0] >> 2) & 3, 0);
  EXPECT_EQ(((*brr)[loop_block] >> 2) & 3, 0);
  EXPECT_EQ((*brr)[brr->size() - BrrCodec::kBlockBytes] & 3, 3);
  int loop = 0;
  BrrCodec::Decode(*brr, &loop);
  EXPECT_EQ(loop, -1);  // the stream itself has no loop address

  options.loop_start = 100;  // not a block boundary
  EXPECT_FALSE(BrrCodec::EncodeChecked(pcm, options).ok());
}

// ---------------------------------------------------------------------------
// WAV
// ---------------------------------------------------------------------------

TEST(MusicWavTest, RoundTrip16Bit) {
  const auto pcm = Sine(1000, 50.0, 20000.0);
  auto wav = ParseWav(EncodeWav16(pcm, 22050));
  ASSERT_TRUE(wav.ok()) << wav.status();
  EXPECT_EQ(wav->sample_rate, 22050);
  EXPECT_EQ(wav->channels, 1);
  ASSERT_EQ(wav->samples.size(), pcm.size());
  const auto back = FloatToPcm16(wav->samples, 32768.0f / 32767.0f);
  for (size_t i = 0; i < pcm.size(); ++i)
    EXPECT_NEAR(back[i], pcm[i], 1);
}

TEST(MusicWavTest, RejectsGarbage) {
  EXPECT_FALSE(ParseWav({'R', 'I', 'F', 'F', 0, 0, 0, 0}).ok());
}

TEST(MusicWavTest, ResampleKeepsDcAndLength) {
  std::vector<float> dc(1000, 0.5f);
  const auto out = Resample(dc, 0.5);
  ASSERT_EQ(out.size(), 500u);
  for (size_t i = 0; i < out.size(); ++i)
    EXPECT_NEAR(out[i], 0.5f, 1e-3) << i;
}

// ---------------------------------------------------------------------------
// Event clipboard
// ---------------------------------------------------------------------------

MusicSegment TwoNoteSegment() {
  MusicSegment segment;
  auto& t = segment.tracks[0];
  t.InsertEvent(TrackEvent::MakeCommand(0, 0xE0, 0x05));
  t.InsertEvent(TrackEvent::MakeNote(0, 0xA0, 24));
  t.InsertEvent(TrackEvent::MakeNote(24, 0xA2, 24));
  t.events.push_back(TrackEvent::MakeEnd(48));
  t.CalculateDuration();
  return segment;
}

TEST(MusicClipboardTest, CopyIsRelativeAndSkipsEnd) {
  auto segment = TwoNoteSegment();
  auto clip = CopyEvents(segment, 0, 1, 24, 60);
  ASSERT_EQ(clip.channels.size(), 2u);
  EXPECT_EQ(clip.length_ticks, 36);
  ASSERT_EQ(clip.channels[0].size(), 1u);
  EXPECT_EQ(clip.channels[0][0].tick, 0);
  EXPECT_EQ(clip.channels[0][0].note.pitch, 0xA2);
  EXPECT_TRUE(clip.channels[1].empty());
}

TEST(MusicClipboardTest, PasteReplacesRangeAndMovesEnd) {
  auto segment = TwoNoteSegment();
  auto clip = CopyEvents(segment, 0, 0, 0, 48);
  ASSERT_TRUE(PasteEvents(segment, clip, 0, 48).ok());
  const auto& events = segment.tracks[0].events;
  ASSERT_EQ(events.back().type, TrackEvent::Type::End);
  EXPECT_EQ(events.back().tick, 96);
  int notes = 0;
  for (const auto& e : events)
    notes += e.type == TrackEvent::Type::Note;
  EXPECT_EQ(notes, 4);

  // Pasting over the first half replaces what was there.
  auto one = CopyEvents(segment, 0, 0, 24, 48);
  ASSERT_TRUE(PasteEvents(segment, one, 0, 0).ok());
  EXPECT_EQ(segment.tracks[0].events[0].note.pitch, 0xA2);
}

TEST(MusicClipboardTest, PasteClipsChannelsPastEight) {
  MusicSegment segment;
  EventClip clip;
  clip.length_ticks = 10;
  clip.channels.resize(3);
  clip.channels[2].push_back(TrackEvent::MakeNote(0, 0x90, 10));
  ASSERT_TRUE(PasteEvents(segment, clip, 6, 0).ok());
  EXPECT_TRUE(segment.tracks[7].events.empty());
  EXPECT_FALSE(PasteEvents(segment, EventClip{}, 0, 0).ok());
}

// ---------------------------------------------------------------------------
// Timed serialization
// ---------------------------------------------------------------------------

TEST(MusicSerializerTest, GapsBecomeRestsAndOverlapsAreCut) {
  MusicTrack track;
  track.InsertEvent(TrackEvent::MakeNote(0, 0xA0, 48));  // cut to 24
  track.InsertEvent(TrackEvent::MakeNote(24, 0xA2, 12));
  // 12-tick gap, then a note
  track.InsertEvent(TrackEvent::MakeNote(48, 0xA4, 12));
  track.events.push_back(TrackEvent::MakeEnd(72));
  const auto bytes = SpcSerializer::SerializeTrack(track);
  const std::vector<uint8_t> expected = {
      24, 0xA0,              // first note, cut short
      12, 0xA2,              // second note
      0xC9,                  // 12-tick rest (same duration)
      0xA4,                  // third note
      0xC9,                  // pad to the End tick
      0x00};
  EXPECT_EQ(bytes, expected);
}

TEST(MusicSerializerTest, LongNotesContinueWithTies) {
  MusicTrack track;
  track.InsertEvent(TrackEvent::MakeNote(0, 0xA0, 200));
  track.events.push_back(TrackEvent::MakeEnd(200));
  const auto bytes = SpcSerializer::SerializeTrack(track);
  const std::vector<uint8_t> expected = {0x7F, 0xA0, 73, 0xC8, 0x00};
  EXPECT_EQ(bytes, expected);
}

TEST(MusicSerializerTest, SubroutinesAreKeptAndRepointed) {
  MusicSong song;
  MusicSegment segment;
  segment.tracks[0].InsertEvent(TrackEvent::MakeCommand(0, 0xEF, 0x34, 0x12, 2));
  segment.tracks[0].events.push_back(TrackEvent::MakeEnd(0));
  segment.tracks[0].is_empty = false;
  song.segments.push_back(segment);
  MusicTrack sub;
  sub.events.push_back(TrackEvent::MakeNote(0, 0xA0, 24));
  sub.events[0].note.has_duration_prefix = true;
  sub.events.push_back(TrackEvent::MakeEnd(24));
  song.subroutines[0x1234] = sub;

  auto result = SpcSerializer::SerializeSong(song, 0x5000);
  ASSERT_TRUE(result.ok()) << result.status();
  const auto& d = result->data;
  // list(4) pattern(16) ...; find the call and check it points at "18 A0 00".
  bool found = false;
  for (size_t i = 0; i + 3 < d.size(); ++i) {
    if (d[i] == 0xEF && d[i + 3] == 2) {
      const uint16_t target = d[i + 1] | (d[i + 2] << 8);
      ASSERT_GE(target, 0x5000);
      const size_t at = target - 0x5000;
      ASSERT_LT(at + 2, d.size());
      EXPECT_EQ(d[at], 24);
      EXPECT_EQ(d[at + 1], 0xA0);
      EXPECT_EQ(d[at + 2], 0x00);
      found = true;
    }
  }
  EXPECT_TRUE(found);

  song.subroutines.clear();
  EXPECT_FALSE(SpcSerializer::SerializeSong(song, 0x5000).ok());
}

TEST(MusicSerializerTest, LoopPointsIntoPatternList) {
  MusicSong song;
  for (int i = 0; i < 3; ++i) {
    MusicSegment segment;
    segment.tracks[0].InsertEvent(TrackEvent::MakeNote(0, 0xA0 + i, 24));
    segment.tracks[0].events.push_back(TrackEvent::MakeEnd(24));
    song.segments.push_back(segment);
  }
  song.loop_point = 1;
  auto result = SpcSerializer::SerializeSong(song, 0xD100);
  ASSERT_TRUE(result.ok());
  const auto& d = result->data;
  // Three pattern pointers, then $00FF and the address of entry 1.
  EXPECT_EQ(d[6], 0xFF);
  EXPECT_EQ(d[7], 0x00);
  EXPECT_EQ(d[8] | (d[9] << 8), 0xD102);
}

// ---------------------------------------------------------------------------
// ROM round trips
// ---------------------------------------------------------------------------

std::vector<std::string> TestRoms() {
  const char* env = std::getenv("YAZE_MUSIC_TEST_ROMS");
  if (!env || !*env)
    return {};
  return absl::StrSplit(env, ':', absl::SkipEmpty());
}

#define FOR_EACH_TEST_ROM(rom_var)                                   \
  const auto paths = TestRoms();                                     \
  if (paths.empty())                                                 \
    GTEST_SKIP() << "Set YAZE_MUSIC_TEST_ROMS to run";               \
  for (const auto& path : paths)                                     \
    if (Rom rom_var; !rom_var.LoadFromFile(path).ok()) {             \
      ADD_FAILURE() << "Could not load " << path;                    \
    } else

// Where two byte strings first differ, for readable failures.
std::string FirstDifference(const std::vector<uint8_t>& a,
                            const std::vector<uint8_t>& b) {
  size_t i = 0;
  while (i < a.size() && i < b.size() && a[i] == b[i])
    ++i;
  std::string out = absl::StrFormat("sizes %zu vs %zu, first difference at %zu:",
                                    a.size(), b.size(), i);
  const size_t from = i > 4 ? i - 4 : 0;
  out += " got";
  for (size_t k = from; k < std::min(a.size(), i + 6); ++k)
    out += absl::StrFormat(" %02X", a[k]);
  out += " / rom";
  for (size_t k = from; k < std::min(b.size(), i + 6); ++k)
    out += absl::StrFormat(" %02X", b[k]);
  return out;
}


// Unedited songs re-serialize to exactly the bytes in the ROM.
TEST(MusicRomTest, UneditedSongsSerializeToOriginalBytes) {
  FOR_EACH_TEST_ROM(rom) {
    SCOPED_TRACE(rom.filename());
    MusicBank bank;
    ASSERT_TRUE(bank.LoadFromRom(rom).ok());
    for (MusicBank::Bank b : {MusicBank::Bank::Overworld,
                              MusicBank::Bank::Dungeon,
                              MusicBank::Bank::Credits}) {
      auto layout = SongBankLayout::Read(rom, MusicBank::GetBankRomAddress(b),
                                         0xC8000, 0xD000,
                                         static_cast<uint8_t>(b) + 1,
                                         MusicBank::GetSongTableEntries(
                                             static_cast<MusicBank::Bank>(b)));
      ASSERT_TRUE(layout.ok()) << layout.status();
      for (int id = 1; id <= 34; ++id) {
        const MusicSong* song = bank.GetSong(id - 1);
        ASSERT_NE(song, nullptr);
        if (static_cast<MusicBank::Bank>(song->bank) != b ||
            song->rom_address == 0 || !layout->InBank(song->rom_address))
          continue;
        SCOPED_TRACE(absl::StrFormat("song %d at $%04X", id,
                                     song->rom_address));
        EXPECT_TRUE(song->load_error.empty()) << song->load_error;
        // Each track's bytes, compared with the ROM.
        for (const auto& segment : song->segments) {
          for (const auto& track : segment.tracks) {
            if (track.is_empty || track.events.empty())
              continue;
            const auto bytes = SpcSerializer::SerializeTrack(track);
            const auto pc = layout->PcFor(track.rom_address);
            ASSERT_TRUE(pc.has_value());
            std::vector<uint8_t> original(
                rom.data() + *pc,
                rom.data() + *pc + (track.rom_end - track.rom_address));
            // A track cut off at the pattern end gains an end marker.
            if (track.events.empty() ||
                track.events.back().type != TrackEvent::Type::End)
              original.push_back(0x00);
            EXPECT_TRUE(bytes == original)
                << absl::StrFormat("track $%04X: ", track.rom_address)
                << FirstDifference(bytes, original);
          }
        }
        for (const auto& [address, sub] : song->subroutines) {
          const auto bytes = SpcSerializer::SerializeRawTrack(sub);
          const auto pc = layout->PcFor(address);
          ASSERT_TRUE(pc.has_value());
          std::vector<uint8_t> original(
              rom.data() + *pc, rom.data() + *pc + (sub.rom_end - address));
          if (sub.events.empty() ||
              sub.events.back().type != TrackEvent::Type::End)
            original.push_back(0x00);
          EXPECT_TRUE(bytes == original)
              << absl::StrFormat("sub $%04X: ", address)
              << FirstDifference(bytes, original);
        }
      }
    }
  }
}

// Saving with nothing edited changes no byte; saving every song rewritten
// still fits, plays the same events, and leaves everything outside the song
// banks alone.
TEST(MusicRomTest, SaveKeepsBytesAndFits) {
  FOR_EACH_TEST_ROM(rom) {
    SCOPED_TRACE(rom.filename());
    const std::vector<uint8_t> before(rom.data(), rom.data() + rom.size());
    MusicBank bank;
    ASSERT_TRUE(bank.LoadFromRom(rom).ok());
    ASSERT_TRUE(bank.SaveToRom(rom).ok());
    EXPECT_TRUE(std::equal(before.begin(), before.end(), rom.data()))
        << "an unedited save changed the ROM";

    for (int i = 0; i < 34; ++i) {
      bank.GetSong(i)->modified = true;
    }
    auto status = bank.SaveToRom(rom);
    ASSERT_TRUE(status.ok()) << status;

    MusicBank reloaded;
    ASSERT_TRUE(reloaded.LoadFromRom(rom).ok());
    for (int i = 0; i < 34; ++i) {
      const auto* a = bank.GetSong(i);
      const auto* b = reloaded.GetSong(i);
      SCOPED_TRACE(absl::StrFormat("song %d", i + 1));
      ASSERT_EQ(a->segments.size(), b->segments.size());
      EXPECT_EQ(a->loop_point, b->loop_point);
      EXPECT_EQ(a->subroutines.size(), b->subroutines.size());
      for (size_t s = 0; s < a->segments.size(); ++s) {
        for (int ch = 0; ch < 8; ++ch) {
          const auto& ea = a->segments[s].tracks[ch].events;
          const auto& eb = b->segments[s].tracks[ch].events;
          ASSERT_EQ(ea.size(), eb.size()) << "pattern " << s << " ch " << ch;
          for (size_t e = 0; e < ea.size(); ++e) {
            EXPECT_EQ(ea[e].tick, eb[e].tick);
            EXPECT_EQ(ea[e].type, eb[e].type);
            if (ea[e].type == TrackEvent::Type::Note) {
              EXPECT_EQ(ea[e].note.pitch, eb[e].note.pitch);
              EXPECT_EQ(ea[e].note.duration, eb[e].note.duration);
              EXPECT_EQ(ea[e].note.velocity, eb[e].note.velocity);
            } else if (ea[e].type == TrackEvent::Type::Command &&
                       ea[e].command.opcode != 0xEF) {
              EXPECT_EQ(ea[e].command.opcode, eb[e].command.opcode);
              EXPECT_EQ(ea[e].command.params, eb[e].command.params);
            }
          }
        }
      }
    }

    // Only bytes inside the three bank chains, and song 11's resident block
    // ($2880, File Select), may differ.
    auto in_banks = [](size_t pc) {
      return (pc >= 0xD1CE9 && pc < 0xD1CE9 + 0x20C) ||
             (pc >= 0xD1EF5 && pc < 0xD5337) ||
             (pc >= 0xD5380 && pc < 0xD7424) ||
             (pc >= 0xD8000 && pc < 0xDB1D7);
    };
    for (size_t pc = 0; pc < before.size(); ++pc) {
      if (!in_banks(pc) && before[pc] != rom.data()[pc]) {
        ADD_FAILURE() << absl::StrFormat("byte $%06X changed outside banks",
                                         pc);
        break;
      }
    }
  }
}

// An edited song that grows fails cleanly when no room is left.
TEST(MusicRomTest, OversizedEditIsRefusedWithoutWriting) {
  FOR_EACH_TEST_ROM(rom) {
    SCOPED_TRACE(rom.filename());
    MusicBank bank;
    ASSERT_TRUE(bank.LoadFromRom(rom).ok());
    MusicSong* song = bank.GetSong(1);  // Light World
    for (int i = 0; i < 40; ++i)
      song->segments.push_back(song->segments.front());
    // Make the copies distinct so they cannot be shared.
    for (size_t s = 1; s < song->segments.size(); ++s) {
      auto& t = song->segments[s].tracks[0];
      t.InsertEvent(TrackEvent::MakeCommand(0, 0xE9, static_cast<uint8_t>(s)));
    }
    song->modified = true;
    const std::vector<uint8_t> before(rom.data(), rom.data() + rom.size());
    EXPECT_FALSE(bank.SaveToRom(rom).ok());
    EXPECT_TRUE(std::equal(before.begin(), before.end(), rom.data()));
  }
}

}  // namespace
}  // namespace music
}  // namespace zelda3
}  // namespace yaze
