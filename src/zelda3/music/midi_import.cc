#include "zelda3/music/midi_import.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>

#include "absl/strings/str_format.h"
#include "zelda3/music/spc_serializer.h"

namespace yaze::zelda3::music {

namespace {

using I = AlttpInstrument;

constexpr int kTicksPerQuarter = 72;  // N-SPC
constexpr int kDrumChannel = 9;
constexpr uint8_t kSetInstrument = 0xE0;
constexpr uint8_t kSetPan = 0xE1;
constexpr uint8_t kSetMasterVolume = 0xE5;
constexpr uint8_t kSetTempo = 0xE7;
constexpr uint8_t kSetChannelVolume = 0xED;

// ---------------------------------------------------------------------------
// Standard MIDI File reading

struct RawNote {
  int channel = 0;
  int key = 0;
  int velocity = 0;
  uint32_t start = 0;  // file ticks
  uint32_t end = 0;
};

struct MidiFile {
  int division = 480;  // ticks per quarter
  std::optional<uint32_t> first_tempo;  // microseconds per quarter
  int beats_per_bar = 4;
  int beat_unit = 4;
  std::array<int, 16> program{};
  std::array<bool, 16> has_program{};
  std::array<int, 16> volume;      // CC7
  std::array<int, 16> expression;  // CC11
  std::array<int, 16> pan;         // CC10
  std::vector<RawNote> notes;

  MidiFile() {
    volume.fill(100);
    expression.fill(127);
    pan.fill(64);
  }
};

class Reader {
 public:
  Reader(const std::vector<uint8_t>& data, size_t begin, size_t end)
      : data_(data), pos_(begin), end_(end) {}
  bool AtEnd() const { return pos_ >= end_; }
  size_t pos() const { return pos_; }
  absl::StatusOr<uint8_t> Byte() {
    if (pos_ >= end_)
      return absl::DataLossError("MIDI data ends early");
    return data_[pos_++];
  }
  absl::StatusOr<uint32_t> VarLen() {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
      auto b = Byte();
      if (!b.ok())
        return b.status();
      value = (value << 7) | (*b & 0x7F);
      if (!(*b & 0x80))
        return value;
    }
    return absl::DataLossError("MIDI variable-length number too long");
  }
  absl::Status Skip(size_t n) {
    if (pos_ + n > end_)
      return absl::DataLossError("MIDI data ends early");
    pos_ += n;
    return absl::OkStatus();
  }
  const uint8_t* here() const { return data_.data() + pos_; }

 private:
  const std::vector<uint8_t>& data_;
  size_t pos_;
  size_t end_;
};

uint32_t Be32(const std::vector<uint8_t>& d, size_t p) {
  return (uint32_t{d[p]} << 24) | (uint32_t{d[p + 1]} << 16) |
         (uint32_t{d[p + 2]} << 8) | d[p + 3];
}
uint16_t Be16(const std::vector<uint8_t>& d, size_t p) {
  return static_cast<uint16_t>((d[p] << 8) | d[p + 1]);
}

#define MIDI_ASSIGN(var, expr)    \
  auto var##_or = (expr);         \
  if (!var##_or.ok())             \
    return var##_or.status();     \
  auto var = *var##_or

absl::Status ReadTrack(const std::vector<uint8_t>& data, size_t begin,
                       size_t end, MidiFile& file) {
  Reader r(data, begin, end);
  uint32_t tick = 0;
  uint8_t running = 0;
  std::map<std::pair<int, int>, std::vector<size_t>> open;  // (ch, key)
  std::array<bool, 16> seen_volume{}, seen_pan{}, seen_expression{};
  while (!r.AtEnd()) {
    MIDI_ASSIGN(delta, r.VarLen());
    tick += delta;
    MIDI_ASSIGN(status, r.Byte());
    if (status == 0xFF) {
      MIDI_ASSIGN(type, r.Byte());
      MIDI_ASSIGN(len, r.VarLen());
      const uint8_t* p = r.here();
      if (auto s = r.Skip(len); !s.ok())
        return s;
      if (type == 0x51 && len == 3 && !file.first_tempo)
        file.first_tempo = (uint32_t{p[0]} << 16) | (p[1] << 8) | p[2];
      if (type == 0x58 && len >= 2 && tick == 0) {
        file.beats_per_bar = std::max<int>(1, p[0]);
        file.beat_unit = 1 << std::min<int>(p[1], 5);
      }
      if (type == 0x2F)
        break;
      continue;
    }
    if (status == 0xF0 || status == 0xF7) {
      MIDI_ASSIGN(len, r.VarLen());
      if (auto s = r.Skip(len); !s.ok())
        return s;
      continue;
    }
    uint8_t first;
    if (status & 0x80) {
      running = status;
      MIDI_ASSIGN(b, r.Byte());
      first = b;
    } else {
      if (!running)
        return absl::DataLossError("MIDI running status without a status");
      first = status;
      status = running;
    }
    const int kind = status & 0xF0;
    const int ch = status & 0x0F;
    uint8_t second = 0;
    if (kind != 0xC0 && kind != 0xD0) {
      MIDI_ASSIGN(b, r.Byte());
      second = b;
    }
    if (kind == 0x90 && second > 0) {
      file.notes.push_back({ch, first, second, tick, tick});
      open[{ch, first}].push_back(file.notes.size() - 1);
    } else if (kind == 0x80 || kind == 0x90) {
      auto it = open.find({ch, first});
      if (it != open.end() && !it->second.empty()) {
        file.notes[it->second.front()].end = tick;
        it->second.erase(it->second.begin());
      }
    } else if (kind == 0xC0 && !file.has_program[ch]) {
      file.program[ch] = first;
      file.has_program[ch] = true;
    } else if (kind == 0xB0) {
      if (first == 7 && !seen_volume[ch]) {
        file.volume[ch] = second;
        seen_volume[ch] = true;
      } else if (first == 10 && !seen_pan[ch]) {
        file.pan[ch] = second;
        seen_pan[ch] = true;
      } else if (first == 11 && !seen_expression[ch]) {
        file.expression[ch] = second;
        seen_expression[ch] = true;
      }
    }
  }
  // Notes never released end with the track.
  for (auto& [key, indices] : open) {
    for (size_t i : indices)
      file.notes[i].end = std::max(file.notes[i].start + 1, tick);
  }
  return absl::OkStatus();
}

absl::StatusOr<MidiFile> ParseMidi(const std::vector<uint8_t>& data) {
  if (data.size() < 14 || Be32(data, 0) != 0x4D546864)  // "MThd"
    return absl::InvalidArgumentError("Not a Standard MIDI File");
  const uint32_t header_len = Be32(data, 4);
  if (header_len < 6 || 8 + header_len > data.size())
    return absl::DataLossError("MIDI header is cut short");
  MidiFile file;
  const int division = static_cast<int16_t>(Be16(data, 12));
  if (division <= 0)
    return absl::UnimplementedError("SMPTE-timed MIDI files are not supported");
  file.division = division;
  size_t pos = 8 + header_len;
  while (pos + 8 <= data.size()) {
    const uint32_t id = Be32(data, pos);
    const uint32_t len = Be32(data, pos + 4);
    const size_t begin = pos + 8;
    const size_t end = std::min<size_t>(begin + len, data.size());
    if (id == 0x4D54726B) {  // "MTrk"
      if (auto s = ReadTrack(data, begin, end, file); !s.ok())
        return s;
    }
    pos = begin + len;
  }
  if (file.notes.empty())
    return absl::InvalidArgumentError("The MIDI file has no notes");
  return file;
}

// ---------------------------------------------------------------------------
// Instruments

struct Drum {
  int instrument;
  int key;   // MIDI key the drum plays at
  int gate;  // 0-7: share of the step the note sounds
};

Drum DrumFor(int key) {
  switch (key) {
    case 35:
    case 36:
      return {int(I::kTimpani), 38, 3};  // kick
    case 38:
    case 40:
      return {int(I::kSnareA), 60, 3};
    case 37:
    case 39:
      return {int(I::kSnareB), 60, 2};
    case 41:
    case 43:
      return {int(I::kTimpani), 43, 4};
    case 45:
    case 47:
      return {int(I::kTimpani), 48, 4};
    case 48:
    case 50:
      return {int(I::kTimpani), 52, 4};
    case 42:
    case 44:
      return {int(I::kCymbal), 72, 1};  // closed hi-hat
    case 46:
      return {int(I::kCymbal), 72, 3};
    case 49:
    case 52:
    case 55:
    case 57:
      return {int(I::kCymbal), 60, 7};  // crash
    case 51:
    case 53:
    case 59:
      return {int(I::kCymbal), 76, 2};  // ride
    case 54:  // tambourine
    case 56:  // cowbell
    case 80:  // triangles
    case 81:
      // A soft cymbal tick: the chimes sample this high is a piercing beep.
      return {int(I::kCymbal), 72, 1};
    default:
      return {int(I::kSnareB), 64, 2};
  }
}

int ChannelVolume(const MidiFile& file, int ch) {
  const double v = file.volume[ch] / 127.0 * file.expression[ch] / 127.0;
  return std::clamp(static_cast<int>(std::lround(40 + v * 215)), 1, 255);
}

int Pan(const MidiFile& file, int ch) {
  // N-SPC pan runs 0-20 with 10 in the middle; MIDI 0 is hard left.
  return std::clamp(20 - static_cast<int>(std::lround(file.pan[ch] * 20.0 / 127)),
                    0, 20);
}

// Semitones a vanilla instrument sounds above the note written for it
// (measured from the samples' fundamentals): the importer writes notes this
// much lower so a MIDI note sounds at its own pitch.
int SoundingShift(int instrument) {
  switch (static_cast<I>(instrument)) {
    case I::kChimes:
      return 24;
    case I::kFlute:
    case I::kHarp:
    case I::kChoir:
      return 12;
    case I::kTrombone:
      return -12;
    default:
      return 0;
  }
}

uint8_t PitchByte(int key) {
  // N-SPC $80 is C1 (MIDI 24); fold notes outside C1-B6 by octaves.
  while (key < 24)
    key += 12;
  while (key > 24 + 71)
    key -= 12;
  return static_cast<uint8_t>(kNoteMinPitch + (key - 24));
}

uint8_t Articulation(int gate, int midi_velocity) {
  const int v = std::clamp(
      static_cast<int>(std::lround(midi_velocity * 15.0 / 127)), 1, 15);
  return static_cast<uint8_t>(((gate & 7) << 4) | v);
}

// ---------------------------------------------------------------------------
// Voices

struct Placed {
  uint32_t start;  // N-SPC ticks
  uint32_t end;
  int key;
  int velocity;
  int instrument;  // for drums: per note
  int gate;
};

struct Voice {
  int midi_channel;
  std::vector<Placed> notes;
};


struct SongSetup {
  int master_volume = 0xC0;
  int tempo = 0;
  bool loop = true;
  std::vector<int> channel_volume;  // per voice
  std::vector<int> pan;
};

// Song boundaries: multiples of @p segment_ticks where no note of any voice
// is sounding across the line (a note cannot carry over into the next
// pattern), plus the song's end.
std::vector<uint32_t> SegmentEnds(const std::vector<Voice>& voices,
                                  uint32_t length, uint32_t segment_ticks) {
  std::vector<uint32_t> ends;
  for (uint32_t at = segment_ticks; at < length; at += segment_ticks) {
    bool crossed = false;
    for (const auto& v : voices) {
      for (const auto& n : v.notes) {
        if (n.start < at && std::min(n.end, length) > at) {
          crossed = true;
          break;
        }
      }
      if (crossed)
        break;
    }
    if (!crossed)
      ends.push_back(at);
  }
  ends.push_back(length);
  return ends;
}

MusicSong BuildSong(const std::vector<Voice>& voices, const SongSetup& setup,
                    uint32_t length, uint32_t segment_ticks) {
  MusicSong song;
  song.name = "Imported MIDI";
  song.loop_point = setup.loop ? 0 : -1;
  const auto ends = SegmentEnds(voices, length, segment_ticks);

  // Per voice: does it change instrument (drums)? Then each pattern sets the
  // instrument before its first note, so repeated phrases stay identical.
  std::vector<bool> many_instruments(voices.size(), false);
  for (size_t vi = 0; vi < voices.size(); ++vi) {
    for (const auto& n : voices[vi].notes) {
      if (n.instrument != voices[vi].notes.front().instrument)
        many_instruments[vi] = true;
    }
  }

  std::vector<size_t> next_note(voices.size(), 0);
  uint32_t seg_start = 0;
  for (size_t si = 0; si < ends.size(); ++si) {
    const uint32_t seg_end = ends[si];
    const auto rel = [&](uint32_t t) {
      return static_cast<uint16_t>(t - seg_start);
    };
    MusicSegment segment;
    for (size_t vi = 0; vi < voices.size(); ++vi) {
      const Voice& v = voices[vi];
      MusicTrack& track = segment.tracks[vi];
      auto& ev = track.events;
      if (si == 0) {
        if (vi == 0) {
          ev.push_back(TrackEvent::MakeCommand(
              0, kSetMasterVolume, static_cast<uint8_t>(setup.master_volume)));
          ev.push_back(TrackEvent::MakeCommand(
              0, kSetTempo, static_cast<uint8_t>(setup.tempo)));
        }
        ev.push_back(TrackEvent::MakeCommand(
            0, kSetInstrument,
            static_cast<uint8_t>(v.notes.front().instrument)));
        ev.push_back(TrackEvent::MakeCommand(
            0, kSetChannelVolume,
            static_cast<uint8_t>(setup.channel_volume[vi])));
        ev.push_back(TrackEvent::MakeCommand(
            0, kSetPan, static_cast<uint8_t>(setup.pan[vi])));
      }
      int current_instrument = si == 0 ? v.notes.front().instrument : -1;
      bool any = false;
      size_t& i = next_note[vi];
      while (i < v.notes.size() && v.notes[i].start < seg_end) {
        const Placed& n = v.notes[i++];
        if (n.start >= length)
          break;
        if (many_instruments[vi] && n.instrument != current_instrument) {
          current_instrument = n.instrument;
          ev.push_back(TrackEvent::MakeCommand(
              rel(n.start), kSetInstrument,
              static_cast<uint8_t>(current_instrument)));
        }
        uint32_t at = n.start;
        uint32_t remaining = std::min(n.end, seg_end) - n.start;
        bool first = true;
        while (remaining > 0) {
          const uint32_t step = std::min<uint32_t>(remaining, 0x7F);
          ev.push_back(TrackEvent::MakeNote(
              rel(at), first ? PitchByte(n.key) : kNoteTie,
              static_cast<uint8_t>(step),
              first ? Articulation(n.gate, n.velocity) : 0));
          at += step;
          remaining -= step;
          first = false;
        }
        any = true;
      }
      // Channel 0 sets the pattern's length, so it is always written.
      if (any || vi == 0 || si == 0) {
        track.is_empty = false;
        ev.push_back(TrackEvent::MakeEnd(rel(seg_end)));
        track.CalculateDuration();
      }
    }
    song.segments.push_back(std::move(segment));
    seg_start = seg_end;
  }
  return song;
}
}  // namespace

int VanillaSoundingShift(int instrument) { return SoundingShift(instrument); }

int InstrumentForGmProgram(int program) {
  program = std::clamp(program, 0, 127);
  if (program < 8)
    return int(I::kPiano);
  if (program < 16)
    return int(I::kChimes);  // celesta, glockenspiel, bells
  if (program < 24)
    return int(I::kOcarina);  // organs
  if (program < 32)
    return int(I::kHarp);  // guitars
  if (program < 40)
    return int(I::kStringsB);  // basses
  if (program == 45 || program == 46)
    return int(I::kHarp);  // pizzicato, harp
  if (program == 47)
    return int(I::kTimpani);
  if (program < 52)
    return int(I::kStringsA);
  if (program < 56)
    return int(I::kChoir);
  if (program == 57)
    return int(I::kTrombone);
  if (program == 60)
    return int(I::kHorn);
  if (program < 64)
    return int(I::kTrumpet);
  if (program < 72)
    return int(I::kOcarina);  // reeds
  if (program < 80)
    return int(I::kFlute);
  if (program < 88)
    return int(I::kSquare);  // synth leads
  if (program < 96)
    return int(I::kStringsB);  // pads
  if (program == 112)
    return int(I::kChimes);  // tinkle bell
  return int(I::kChimes);
}

double BpmForTempo(int tempo) {
  // The driver adds the tempo to a counter 500 times a second; each carry is
  // one tick.
  return tempo * 500.0 / 256.0 * 60.0 / kTicksPerQuarter;
}

int TempoForBpm(double bpm) {
  return std::clamp(
      static_cast<int>(std::lround(bpm * 256.0 * kTicksPerQuarter /
                                   (500.0 * 60.0))),
      1, 255);
}

absl::StatusOr<MusicSong> ImportMidi(const std::vector<uint8_t>& smf,
                                     const MidiImportOptions& options,
                                     MidiImportReport* report) {
  auto file_or = ParseMidi(smf);
  if (!file_or.ok())
    return file_or.status();
  const MidiFile& file = *file_or;
  MidiImportReport local;
  MidiImportReport& rep = report ? *report : local;
  rep = {};

  const int grid = std::max(1, options.grid);
  auto to_ticks = [&](uint32_t t) {
    const double exact = double(t) * kTicksPerQuarter / file.division;
    return static_cast<uint32_t>(std::lround(exact / grid)) * grid;
  };

  // Instruments per MIDI channel.
  std::array<int, 16> instrument{};
  for (int ch = 0; ch < 16; ++ch) {
    instrument[ch] = options.instrument[ch] >= 0
                         ? options.instrument[ch]
                         : InstrumentForGmProgram(
                               file.has_program[ch] ? file.program[ch] : 0);
  }

  const uint32_t bar =
      static_cast<uint32_t>(kTicksPerQuarter * 4 / file.beat_unit *
                            file.beats_per_bar);

  // Notes per MIDI channel, on the N-SPC grid.
  std::map<int, std::vector<Placed>> by_channel;
  for (const auto& n : file.notes) {
    Placed p;
    p.start = to_ticks(n.start);
    p.end = std::max(to_ticks(n.end), p.start + grid);
    p.velocity = n.velocity;
    if (n.channel == kDrumChannel && options.instrument[kDrumChannel] < 0) {
      const Drum d = DrumFor(n.key);
      p.key = d.key;
      p.instrument = d.instrument;
      p.gate = d.gate;
      // Drums are short hits.
      p.end = std::min(p.end, p.start + kTicksPerQuarter / 2);
    } else {
      p.instrument = instrument[n.channel];
      p.key = n.key + options.transpose - SoundingShift(p.instrument);
      p.gate = 6;
    }
    // A note that spills a little over a bar line (a plucked off-beat chord)
    // stops at the line: patterns start on bar lines, and a note cannot
    // carry over into the next pattern.
    const uint32_t line = (p.start / bar + 1) * bar;
    if (p.end > line && (p.end - line) * 2 < p.end - p.start)
      p.end = line;
    by_channel[n.channel].push_back(p);
  }

  // Split each MIDI channel into monophonic voices. The highest note of a
  // chord goes to the first free voice, so a melody stays on one channel. A
  // note that overlaps its successor by a little is shortened instead of
  // taking another channel.
  std::vector<Voice> voices;
  for (auto& [ch, notes] : by_channel) {
    std::sort(notes.begin(), notes.end(), [](const Placed& a, const Placed& b) {
      return a.start != b.start ? a.start < b.start : a.key > b.key;
    });
    std::vector<Voice> mine;
    for (const auto& n : notes) {
      Voice* target = nullptr;
      for (auto& v : mine) {
        if (v.notes.back().end <= n.start) {
          target = &v;
          break;
        }
      }
      if (!target) {
        const uint32_t tolerance =
            std::max<uint32_t>(grid, (n.end - n.start) / 4);
        for (auto& v : mine) {
          auto& last = v.notes.back();
          if (last.start < n.start && last.end - n.start <= tolerance) {
            last.end = n.start;
            target = &v;
            break;
          }
        }
      }
      if (!target) {
        mine.push_back({ch, {}});
        target = &mine.back();
      }
      target->notes.push_back(n);
    }
    for (auto& v : mine)
      voices.push_back(std::move(v));
  }

  // Keep the voices that carry the most notes, in MIDI channel order.
  const int max_voices = std::clamp(options.max_voices, 1, 8);
  if (static_cast<int>(voices.size()) > max_voices) {
    std::vector<size_t> order(voices.size());
    for (size_t i = 0; i < order.size(); ++i)
      order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
      return voices[a].notes.size() > voices[b].notes.size();
    });
    std::vector<bool> keep(voices.size(), false);
    for (int i = 0; i < max_voices; ++i)
      keep[order[i]] = true;
    std::vector<Voice> kept;
    for (size_t i = 0; i < voices.size(); ++i) {
      if (keep[i]) {
        kept.push_back(std::move(voices[i]));
      } else {
        rep.dropped_notes += static_cast<int>(voices[i].notes.size());
        rep.notes_text.push_back(absl::StrFormat(
            "Dropped a part of MIDI channel %d (%zu notes): no channel left",
            voices[i].midi_channel + 1, voices[i].notes.size()));
      }
    }
    voices = std::move(kept);
  }

  // A short gap after a note is written as a shorter articulation (the
  // 0qqq bits) rather than as a rest: one byte per note instead of three.
  // The driver holds a note for this fraction of its duration, per q.
  static constexpr double kGateFraction[8] = {0.195, 0.395, 0.496, 0.594,
                                              0.695, 0.793, 0.895, 0.984};
  for (auto& v : voices) {
    for (size_t i = 0; i + 1 < v.notes.size(); ++i) {
      Placed& n = v.notes[i];
      const Placed& next = v.notes[i + 1];
      // Not past a bar line: patterns start on bar lines, and a note cannot
      // carry over into the next pattern.
      const uint32_t bar_line = (n.end + bar - 1) / bar * bar;
      const uint32_t new_end = std::min(next.start, bar_line);
      if (n.end >= new_end)
        continue;
      const uint32_t ioi = new_end - n.start;
      if (ioi > 0x7F)
        continue;  // a tied note keys off by its last step's gate
      const double ratio = double(n.end - n.start) / ioi;
      int gate = 0;
      for (int q = 1; q < 8; ++q) {
        if (std::abs(kGateFraction[q] - ratio) <
            std::abs(kGateFraction[gate] - ratio))
          gate = q;
      }
      n.gate = std::min(n.gate, gate);
      n.end = new_end;
    }
  }

  // Song length: the last note's end, rounded up to a whole bar.
  uint32_t last = 0;
  for (const auto& v : voices)
    for (const auto& n : v.notes)
      last = std::max(last, n.end);
  const uint32_t length = std::max<uint32_t>(bar, (last + bar - 1) / bar * bar);
  if (length > 0xFFF0) {
    return absl::OutOfRangeError(absl::StrFormat(
        "The song lasts %u ticks; at most 65520 fit (about 227 bars of 4/4)",
        length));
  }

  // Tempo.
  int tempo = options.tempo;
  if (tempo <= 0) {
    const double bpm =
        60e6 / file.first_tempo.value_or(500000) * options.tempo_scale;
    tempo = TempoForBpm(bpm);
  }
  rep.tempo = tempo;
  rep.voices = static_cast<int>(voices.size());
  rep.length_ticks = length;

  SongSetup setup;
  setup.master_volume = options.master_volume;
  setup.tempo = tempo;
  setup.loop = options.loop;
  for (const auto& v : voices) {
    setup.channel_volume.push_back(ChannelVolume(file, v.midi_channel));
    setup.pan.push_back(Pan(file, v.midi_channel));
  }
  for (const auto& v : voices)
    for (const auto& n : v.notes)
      rep.notes += n.start < length ? 1 : 0;

  // Patterns of a few bars each: the serializer stores an identical track or
  // pattern once, so a phrase that comes back costs only a pointer. Try a few
  // phrase lengths and keep the smallest song.
  MusicSong song;
  int best_size = -1;
  for (uint32_t bars : {1u, 2u, 4u, 8u, 0u}) {
    MusicSong candidate =
        BuildSong(voices, setup, length, bars == 0 ? length : bar * bars);
    const int size = SpcSerializer::CalculateRequiredSpace(candidate);
    if (size > 0 && (best_size < 0 || size < best_size)) {
      best_size = size;
      song = std::move(candidate);
    }
  }
  rep.size_bytes = best_size;
  song.modified = true;
  rep.notes_text.push_back(absl::StrFormat(
      "%d notes on %d channels, tempo %d (%.0f BPM), %u ticks, %d bytes in "
      "%zu patterns",
      rep.notes, rep.voices, tempo, BpmForTempo(tempo), length, rep.size_bytes,
      song.segments.size()));
  return song;
}

}  // namespace yaze::zelda3::music
