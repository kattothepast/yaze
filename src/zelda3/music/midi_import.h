#ifndef YAZE_ZELDA3_MUSIC_MIDI_IMPORT_H
#define YAZE_ZELDA3_MUSIC_MIDI_IMPORT_H

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "zelda3/music/song_data.h"

namespace yaze::zelda3::music {

/// ALTTP's 25 vanilla instruments, by index in the instrument table.
enum class AlttpInstrument : int {
  kNoise = 0,
  kRain = 1,
  kTimpani = 2,
  kSquare = 3,
  kSaw = 4,
  kClink = 5,
  kWobblyLead = 6,
  kCompoundSaw = 7,
  kTweet = 8,
  kStringsA = 9,
  kStringsB = 10,
  kTrombone = 11,
  kCymbal = 12,
  kOcarina = 13,
  kChimes = 14,
  kHarp = 15,
  kSplash = 16,
  kTrumpet = 17,
  kHorn = 18,
  kSnareA = 19,
  kSnareB = 20,
  kChoir = 21,
  kFlute = 22,
  kOof = 23,
  kPiano = 24,
};

/// Semitones a vanilla instrument sounds above the note written for it.
int VanillaSoundingShift(int instrument);

/// The vanilla instrument a General MIDI program sounds closest to.
int InstrumentForGmProgram(int program);

struct MidiImportOptions {
  // ALTTP instrument for each MIDI channel; -1 picks one from the channel's
  // first program change (General MIDI), channel 10 is drums.
  std::array<int, 16> instrument = {-1, -1, -1, -1, -1, -1, -1, -1,
                                    -1, -1, -1, -1, -1, -1, -1, -1};
  // Semitones added to every pitched note.
  int transpose = 0;
  // N-SPC tempo; 0 takes the file's first tempo.
  int tempo = 0;
  // Speeds the file's tempo up or down (1.0 keeps it).
  double tempo_scale = 1.0;
  // Song channels to use (the game plays sound effects on 6 and 7 too).
  int max_voices = 8;
  // Notes start and end on this grid, in N-SPC ticks (72 per quarter).
  int grid = 3;
  uint8_t master_volume = 0xC0;
  // Loop the whole song (otherwise it plays once and stops).
  bool loop = true;
};

struct MidiImportReport {
  int voices = 0;           // song channels used
  int notes = 0;            // notes written
  int dropped_notes = 0;    // notes with no free channel
  int tempo = 0;            // N-SPC tempo used
  uint32_t length_ticks = 0;
  int size_bytes = 0;       // the song's size in ARAM
  std::vector<std::string> notes_text;  // what went where, and why
};

/// Beats per minute for an N-SPC tempo value, and back.
double BpmForTempo(int tempo);
int TempoForBpm(double bpm);

/**
 * @brief Builds an ALTTP song from a Standard MIDI File.
 *
 * Every MIDI channel's notes are spread over as many song channels as its
 * chords need (each N-SPC channel plays one note at a time). Channels are
 * filled in order of the notes they carry until @p options.max_voices; notes
 * left over are dropped and counted. The song is one pattern that loops.
 */
absl::StatusOr<MusicSong> ImportMidi(const std::vector<uint8_t>& smf,
                                     const MidiImportOptions& options,
                                     MidiImportReport* report = nullptr);

}  // namespace yaze::zelda3::music

#endif  // YAZE_ZELDA3_MUSIC_MIDI_IMPORT_H
