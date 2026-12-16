#ifndef YAZE_ZELDA3_MUSIC_TRACKER_MODULE_H
#define YAZE_ZELDA3_MUSIC_TRACKER_MODULE_H

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "absl/status/statusor.h"

namespace yaze::zelda3::music {

/**
 * @file
 * Tracker modules (ProTracker MOD, Scream Tracker 3 S3M, FastTracker 2 XM,
 * Impulse Tracker IT) read into one format-neutral form.
 *
 * Pitch: every note is a MIDI-style number where 60 plays a sample at its
 * @ref TrackerSample::c5_rate (whatever the tracker called that note: C-2 in
 * ProTracker, C-4 in Scream Tracker and FastTracker, C-5 in Impulse Tracker).
 *
 * Effects use Impulse Tracker's letters and meanings; MOD and XM effects are
 * translated on load (see @ref TrackerEffect).
 */

enum class TrackerFormat { kMod, kS3m, kXm, kIt };

const char* TrackerFormatName(TrackerFormat format);

struct TrackerSample {
  std::string name;
  std::vector<float> pcm;  // mono, -1..1
  double c5_rate = 8363;   // rate at which note 60 plays the sample
  bool loops = false;
  bool ping_pong = false;
  uint32_t loop_start = 0;  // in samples
  uint32_t loop_end = 0;    // exclusive
  int volume = 64;          // default note volume, 0-64
  int global_volume = 64;   // IT sample global volume, 0-64
  int pan = -1;             // default pan 0-64, or -1 for none
};

/// A volume envelope (XM, IT). Ticks are tracker ticks.
struct TrackerEnvelope {
  bool enabled = false;
  struct Point {
    int tick = 0;
    int value = 0;  // 0-64
  };
  std::vector<Point> points;
  int sustain_point = -1;  // index, or -1
  int loop_start = -1;     // index, or -1
  int loop_end = -1;
};

/// XM and IT instruments: which sample each note plays, and its envelope.
struct TrackerInstrument {
  std::string name;
  // sample index (0-based into TrackerModule::samples, -1 none) per note
  // 0-119 (MIDI-style numbering as for cells), and the note it plays as.
  std::array<int16_t, 120> sample_for_note;
  std::array<uint8_t, 120> note_for_note;
  TrackerEnvelope volume_envelope;
  int fadeout = 0;           // per tick, out of 65536 (0: none)
  int global_volume = 128;   // 0-128
  int default_pan = -1;      // 0-64, or -1
  TrackerInstrument() {
    sample_for_note.fill(-1);
    for (int i = 0; i < 120; ++i)
      note_for_note[i] = static_cast<uint8_t>(i);
  }
};

/// Effect letters, Impulse Tracker style ('A' = set speed, ...).
enum TrackerEffect : uint8_t {
  kFxNone = 0,
  kFxSpeed = 'A',
  kFxJump = 'B',
  kFxBreak = 'C',
  kFxVolumeSlide = 'D',
  kFxPortaDown = 'E',
  kFxPortaUp = 'F',
  kFxTonePorta = 'G',
  kFxVibrato = 'H',
  kFxTremor = 'I',
  kFxArpeggio = 'J',
  kFxVibratoVolume = 'K',
  kFxPortaVolume = 'L',
  kFxChannelVolume = 'M',
  kFxChannelVolumeSlide = 'N',
  kFxOffset = 'O',
  kFxPanSlide = 'P',
  kFxRetrigger = 'Q',
  kFxTremolo = 'R',
  kFxSpecial = 'S',
  kFxTempo = 'T',
  kFxFineVibrato = 'U',
  kFxGlobalVolume = 'V',
  kFxGlobalVolumeSlide = 'W',
  kFxPan = 'X',
  kFxPanbrello = 'Y',
  // Not in IT: XM's key off at a tick (param = tick).
  kFxKeyOff = 'k',
};

struct TrackerCell {
  static constexpr uint8_t kNoNote = 0xFF;
  static constexpr uint8_t kNoteOff = 0xFE;  // release (XM key off, IT ===)
  static constexpr uint8_t kNoteCut = 0xFD;  // stop at once (IT ^^^)
  static constexpr uint8_t kNoteFade = 0xFC;

  uint8_t note = kNoNote;   // 0-119, or one of the above
  uint8_t instrument = 0;   // 1-based, 0 for none
  int8_t volume = -1;       // 0-64 from the volume column, -1 none
  int8_t pan = -1;          // 0-64 from the volume column, -1 none
  // Volume column effects other than set volume/pan, as an effect (IT
  // letters; for example 'D' for a slide). 0 for none.
  uint8_t vol_effect = 0;
  uint8_t vol_param = 0;
  uint8_t effect = kFxNone;
  uint8_t param = 0;
};

struct TrackerPattern {
  int rows = 64;
  std::vector<TrackerCell> cells;  // rows * channels, row-major
};

struct TrackerModule {
  TrackerFormat format = TrackerFormat::kMod;
  std::string title;
  int channels = 4;
  int initial_speed = 6;    // ticks per row
  int initial_tempo = 125;  // BPM (a row lasts speed * 2.5 / tempo seconds)
  int global_volume = 128;  // 0-128
  int mix_volume = 48;      // IT/S3M master volume, informational
  bool linear_slides = false;
  bool uses_instruments = false;  // XM, IT in instrument mode
  bool amiga_limits = false;
  bool old_effects = false;       // IT "old effects" flag
  bool compat_gxx = false;
  int restart_order = 0;
  std::vector<int> orders;        // pattern per order (-1 skip marker)
  std::vector<TrackerPattern> patterns;
  std::vector<TrackerSample> samples;
  std::vector<TrackerInstrument> instruments;
  std::vector<int> channel_pan;     // per channel, 0-64 (32 center)
  std::vector<int> channel_volume;  // per channel, 0-64
  std::vector<bool> channel_muted;

  const TrackerCell& Cell(int pattern, int row, int channel) const {
    return patterns[pattern].cells[row * channels + channel];
  }
};

/// Recognizes the format from the file's contents (not its name).
absl::StatusOr<TrackerFormat> DetectTrackerFormat(
    const std::vector<uint8_t>& data);

absl::StatusOr<TrackerModule> LoadTrackerModule(
    const std::vector<uint8_t>& data);

/// IT 2.14/2.15 sample decompression (exposed for tests).
std::vector<int16_t> DecompressItSample(const uint8_t* data, size_t size,
                                        size_t samples, bool sixteen_bit,
                                        bool it215);

}  // namespace yaze::zelda3::music

#endif  // YAZE_ZELDA3_MUSIC_TRACKER_MODULE_H
