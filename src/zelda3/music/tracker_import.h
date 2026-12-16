#ifndef YAZE_ZELDA3_MUSIC_TRACKER_IMPORT_H
#define YAZE_ZELDA3_MUSIC_TRACKER_IMPORT_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "zelda3/music/song_data.h"
#include "zelda3/music/tracker_module.h"

namespace yaze::zelda3::music {

struct TrackerImportOptions {
  // Song channels to use. Module channels beyond this share channels when
  // their notes do not overlap; notes left over are dropped.
  int max_voices = 8;
  // Module sample (0-based) -> vanilla ALTTP instrument to play it with
  // instead of the module's own sample.
  std::map<int, int> vanilla_for_sample;
  // Play every sample with the vanilla instrument its name suggests (the
  // song then needs no sample space of its own).
  bool vanilla_instruments = false;
  int transpose = 0;
  // Scales note volumes (1 keeps the module's mix).
  double volume = 1.0;
  // 0 plays everything in the middle, 1 keeps the module's panning.
  double stereo_separation = 0.6;
  // Notes that sound across a pattern boundary: false joins the two
  // patterns into one song pattern (exact, larger); true restarts the note
  // at the boundary (smaller: repeated patterns share their data).
  bool restrike_at_boundaries = false;
  bool arpeggio = true;
  // Stop reading a module that never loops after this long.
  double max_seconds = 600;
  uint8_t master_volume = 0xD0;
  // Loop back to the module's restart point (or its start) at the end.
  bool loop = true;
  // Store repeated runs of notes once, as subroutines.
  bool compress_phrases = true;
};

/// One instrument the imported song plays (E0 n selects instruments[n]).
struct ImportedInstrument {
  std::string name;
  int module_sample = -1;
  // >= 0: a vanilla instrument; the song's notes are written for it.
  int vanilla = -1;
  // Custom sample: PCM (ping-pong loops unrolled) and its loop, in samples.
  std::vector<float> pcm;
  double rate = 8363;  // note 60 plays the PCM at this rate
  bool loops = false;
  uint32_t loop_start = 0;
  // The song writes this sample's notes `octave_shift` octaves lower than
  // the module (to keep them in N-SPC's C1-B6); the tuning makes up for it.
  int octave_shift = 0;
  uint32_t played_frames = 0;  // one-shots: sample frames ever heard
  int lowest_note = 127;  // module notes played (MIDI-style, before shift)
  int highest_note = 0;
  uint8_t adsr1 = 0xFF;
  uint8_t adsr2 = 0xE0;
  int notes = 0;
};

struct TrackerImportReport {
  std::string format;
  std::string title;
  int module_channels = 0;
  int voices = 0;
  int notes = 0;
  int dropped_notes = 0;
  int ticks_per_tracker_tick = 0;
  int tempo = 0;
  double seconds = 0;
  int segments = 0;
  bool loops = false;
  int subroutines = 0;
  std::vector<std::string> notes_text;
};

struct TrackerImportResult {
  MusicSong song;
  std::vector<ImportedInstrument> instruments;
  TrackerImportReport report;
};

/// The vanilla instrument a sample's name suggests (Stage 1 mapping).
int GuessVanillaInstrument(const std::string& name, const TrackerSample& s);

absl::StatusOr<TrackerImportResult> ImportTrackerModule(
    const TrackerModule& module, const TrackerImportOptions& options);

absl::StatusOr<TrackerImportResult> ImportTrackerFile(
    const std::vector<uint8_t>& data, const TrackerImportOptions& options);

}  // namespace yaze::zelda3::music

#endif  // YAZE_ZELDA3_MUSIC_TRACKER_IMPORT_H
