#ifndef YAZE_ZELDA3_MUSIC_MUSIC_PACK_H
#define YAZE_ZELDA3_MUSIC_MUSIC_PACK_H

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/statusor.h"
#include "zelda3/music/song_data.h"
#include "zelda3/music/tracker_import.h"

namespace yaze::zelda3::music {

/**
 * @file
 * A music pack rebuilds all of ALTTP's SPC upload data: the sound effects
 * stay as the ROM has them and the engine gets two small patches (the
 * instrument table moved, echo off), while every song bank (overworld,
 * dungeon, credits) gets its own songs, instruments and samples. The new
 * chains go into free ROM banks and the game's four loaders are repointed,
 * so the original music data is left as it was (a randomizer that writes
 * into it at fixed addresses does no harm, but has no effect either).
 */

/// The game's SPC chain loaders: immediate operands of LDA #lo / #hi /
/// #bank, 4 bytes apart (PC offsets of the low byte).
struct SpcLoader {
  const char* name;
  uint32_t lo_pc;
};
inline constexpr std::array<SpcLoader, 4> kSpcLoaders = {{
    {"boot", 0x0902},
    {"overworld", 0x0914},
    {"dungeon", 0x0926},
    {"credits", 0x0932},
}};

/// PC offsets of the four chains the loaders point at (boot, overworld,
/// dungeon, credits), read from the ROM. Fails on an unrecognized ROM.
absl::StatusOr<std::array<uint32_t, 4>> ReadSpcLoaderChains(
    std::span<const uint8_t> rom);

/// One instrument of a pack song. Either a vanilla instrument (by number) or
/// a sample of its own.
struct PackInstrument {
  int vanilla = -1;
  std::string name;
  std::vector<float> pcm;  // -1..1
  double rate = 8363;      // note 60 plays the PCM at this rate
  bool loops = false;
  uint32_t loop_start = 0;
  int octave_shift = 0;    // the song's notes are written this many octaves low
  uint32_t played_frames = 0;  // one-shots: frames ever heard (0: all)
  int lowest_note = 60;    // highest and lowest notes played (module pitch)
  int highest_note = 60;
  uint8_t adsr1 = 0xFF;
  uint8_t adsr2 = 0xE0;
};

PackInstrument ToPackInstrument(const ImportedInstrument& in);

struct PackSong {
  int id = 0;  // the game's song number, 1-34
  std::string label;
  MusicSong song;
  // E0 n selects instruments[n]. Empty: E0 n is vanilla instrument n (MIDI
  // imports, the vanilla songs themselves).
  std::vector<PackInstrument> instruments;
  // Songs with the same non-empty key are the same music (one file given for
  // several song numbers): a bank stores it once.
  std::string source_key;
};

struct MusicPackOptions {
  // Songs not replaced keep their vanilla music (their instruments and
  // samples come along); otherwise they are silent.
  bool keep_unreplaced = true;
  // Keep the echo effect. Off frees the 4 KB the echo buffer takes and
  // patches the engine so no song turns it on.
  bool echo = false;
  // Free ROM banks the chains may use, as runs of consecutive banks
  // (LoROM bank numbers, without the FastROM $80).
  std::vector<std::pair<int, int>> rom_banks = {
      {0x3C, 0x3E}, {0x34, 0x35}, {0x38, 0x38}};
  // Highest sample rate a custom sample keeps.
  int max_sample_rate = 32000;
  // Lowest rate samples are brought down to when a bank is short of space.
  int min_sample_rate = 2000;
};

struct MusicPackReport {
  struct Bank {
    std::string name;
    int songs = 0;
    int instruments = 0;
    int custom_samples = 0;
    int song_bytes = 0;
    int sample_bytes = 0;
    int free_bytes = 0;
    double sample_rate_scale = 1.0;  // < 1: samples were brought down to fit
  };
  std::vector<Bank> banks;
  std::array<uint32_t, 4> chain_pc{};  // boot, overworld, dungeon, credits
  std::array<uint32_t, 4> chain_size{};
  std::vector<std::string> notes_text;
};

/**
 * @brief Rebuilds the music of @p rom (an ALTTP / ALTTPR JP ROM image) in
 * place.
 *
 * @p songs replace those song numbers; the rest follow
 * MusicPackOptions::keep_unreplaced.
 */
absl::StatusOr<MusicPackReport> BuildMusicPack(
    std::vector<uint8_t>& rom, const std::vector<PackSong>& songs,
    const MusicPackOptions& options);

/// The bank (0 overworld, 1 dungeon, 2 credits) the game plays a song from.
int PackBankForSong(int id);

/// A change to the SPC engine, at an ARAM address in its block ($0800).
struct EnginePatch {
  uint16_t aram;
  std::vector<uint8_t> before;
  std::vector<uint8_t> after;
};
/// Echo off: the engine's echo setup always writes a zero delay and moves
/// the (now 4-byte) buffer to $FF00.
const std::vector<EnginePatch>& EchoOffPatch();
/// The instrument table moved from $3D00 to $3EE2 (64 slots), so the sample
/// directory at $3C00 can hold 101 entries. Every pack applies it.
const std::vector<EnginePatch>& InstrumentTablePatch();

}  // namespace yaze::zelda3::music

#endif  // YAZE_ZELDA3_MUSIC_MUSIC_PACK_H
