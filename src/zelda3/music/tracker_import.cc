#include "zelda3/music/tracker_import.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_format.h"
#include "zelda3/music/phrase_compress.h"
#include "zelda3/music/midi_import.h"

namespace yaze::zelda3::music {

namespace {

using I = AlttpInstrument;

constexpr uint8_t kSetInstrument = 0xE0;
constexpr uint8_t kSetPan = 0xE1;
constexpr uint8_t kVibratoOn = 0xE3;
constexpr uint8_t kVibratoOff = 0xE4;
constexpr uint8_t kSetMasterVolume = 0xE5;
constexpr uint8_t kSetTempo = 0xE7;
constexpr uint8_t kSetChannelVolume = 0xED;
constexpr uint8_t kChannelVolumeFade = 0xEE;
constexpr uint8_t kPitchSlide = 0xF9;
// Gate 7 (the note sounds for nearly all of its length), full velocity.
constexpr uint8_t kArticulation = 0x7F;

// ---------------------------------------------------------------------------
// Playback: the module played tick by tick into per-channel state.

struct ChanTick {
  uint8_t event = 0;  // 1: a note starts, 2: the note stops
  bool on = false;
  bool sliding = false;
  int16_t sample = -1;
  int16_t instrument = -1;  // 0-based module instrument (XM/IT)
  float pitch = 60;
  float volume = 0;  // 0-1
  float pan = 0.5f;  // 0 left, 1 right
  uint8_t vib_speed = 0;
  uint8_t vib_depth = 0;  // in 1/16 semitone
};

struct Timeline {
  std::vector<std::vector<ChanTick>> ch;
  std::vector<float> tick_seconds;
  std::set<uint32_t> boundaries;  // ticks where an order entry starts
  int64_t loop_tick = -1;
  std::map<std::string, int> ignored;
  uint32_t Ticks() const { return static_cast<uint32_t>(tick_seconds.size()); }
};

class Player {
 public:
  Player(const TrackerModule& m, const TrackerImportOptions& o)
      : m_(m), o_(o), chans_(m.channels) {
    for (int c = 0; c < m.channels; ++c) {
      chans_[c].pan = c < static_cast<int>(m.channel_pan.size())
                          ? m.channel_pan[c]
                          : 32;
      chans_[c].cvol = c < static_cast<int>(m.channel_volume.size())
                           ? m.channel_volume[c]
                           : 64;
    }
  }

  Timeline Run() {
    tl_.ch.assign(m_.channels, {});
    int speed = std::max(1, m_.initial_speed);
    tempo_ = std::clamp(m_.initial_tempo, 32, 255);
    gvol_ = m_.global_volume;
    const auto& orders = m_.orders;
    size_t oi = 0;
    int row = 0;
    bool new_order = true;
    std::map<std::pair<size_t, int>, uint32_t> visited;
    double seconds = 0;
    while (true) {
      if (oi >= orders.size()) {
        if (!o_.loop)
          break;
        oi = static_cast<size_t>(m_.restart_order);
        row = 0;
        new_order = true;
      }
      const int pat = orders[oi];
      if (pat < 0) {
        ++oi;
        row = 0;
        new_order = true;
        continue;
      }
      const TrackerPattern& p = m_.patterns[pat];
      if (row >= p.rows) {
        ++oi;
        row = 0;
        new_order = true;
        continue;
      }
      const uint32_t now = tl_.Ticks();
      bool in_loop = false;
      for (const auto& c : chans_)
        in_loop |= c.loop_count > 0;
      if (!in_loop) {
        auto key = std::make_pair(oi, row);
        auto it = visited.find(key);
        if (it != visited.end()) {
          tl_.loop_tick = it->second;
          tl_.boundaries.insert(it->second);
          break;
        }
        visited[key] = now;
      }
      if (new_order)
        tl_.boundaries.insert(now);
      // Past the length cap the song ends at the next pattern, so it loops
      // back from a musical boundary (or 30 s later at most).
      if (seconds > o_.max_seconds && (new_order || seconds > o_.max_seconds + 30))
        break;
      new_order = false;

      // Row-level flow effects.
      int break_row = -1, jump_order = -1, delay = 0, loop_to = -1;
      for (int c = 0; c < m_.channels; ++c) {
        const TrackerCell& cell = m_.Cell(pat, row, c);
        const int x = cell.param >> 4, y = cell.param & 15;
        switch (cell.effect) {
          case kFxSpeed:
            if (cell.param) speed = cell.param;
            break;
          case kFxTempo:
            if (cell.param >= 0x20) tempo_ = cell.param;
            else Ignore("tempo slide (T0x/T1x)");
            break;
          case kFxJump:
            jump_order = cell.param;
            break;
          case kFxBreak:
            break_row = cell.param;
            break;
          case kFxSpecial:
            if (x == 0xE && delay == 0) delay = y;
            if (x == 0xB) {
              Chan& ch = chans_[c];
              if (y == 0) {
                ch.loop_row = row;
              } else if (ch.loop_count == 0) {
                ch.loop_count = y;
                loop_to = ch.loop_row;
              } else if (--ch.loop_count > 0) {
                loop_to = ch.loop_row;
              } else {
                ch.loop_row = row + 1;
              }
            }
            break;
          default:
            break;
        }
      }

      const int ticks = speed * (1 + delay);
      for (int t = 0; t < ticks; ++t) {
        for (int c = 0; c < m_.channels; ++c)
          Tick(c, m_.Cell(pat, row, c), t, t % speed, speed);
        tl_.tick_seconds.push_back(2.5f / tempo_);
        seconds += 2.5 / tempo_;
      }

      if (loop_to >= 0) {
        row = loop_to;
      } else if (jump_order >= 0 || break_row >= 0) {
        if (jump_order >= 0) {
          oi = static_cast<size_t>(jump_order);
        } else {
          ++oi;
        }
        row = std::max(0, break_row);
        new_order = true;
        for (auto& ch : chans_) ch.loop_row = 0;
      } else if (++row >= p.rows) {
        row = 0;
        ++oi;
        new_order = true;
        for (auto& ch : chans_) ch.loop_row = 0;
      }
    }
    return std::move(tl_);
  }

 private:
  struct Chan {
    int sample = -1;
    int ins = -1;     // 0-based module instrument
    int ins_number = 0;
    bool on = false;
    float pitch = 60;
    float porta_target = -1;
    int vol = 64;
    int cvol = 64;
    int pan = 32;
    uint8_t mem_d = 0, mem_ef = 0, mem_g = 0, mem_j = 0, mem_q = 0,
            mem_n = 0, mem_w = 0;
    uint8_t vib_speed = 0, vib_depth = 0;
    int loop_row = 0;
    int loop_count = 0;
  };

  void Ignore(const std::string& what) { ++tl_.ignored[what]; }

  const TrackerSample* Sample(int s) const {
    return s >= 0 && s < static_cast<int>(m_.samples.size()) ? &m_.samples[s]
                                                              : nullptr;
  }

  // Which sample (and note) an instrument number and note play.
  std::pair<int, int> Resolve(int ins_number, int note) const {
    if (!m_.uses_instruments)
      return {ins_number - 1, note};
    const int i = ins_number - 1;
    if (i < 0 || i >= static_cast<int>(m_.instruments.size()))
      return {-1, note};
    const auto& ins = m_.instruments[i];
    return {ins.sample_for_note[note], ins.note_for_note[note]};
  }

  // Pitch slide by `amount` slide units (up when positive).
  void Slide(Chan& c, double amount, bool fine) {
    (void)fine;
    if (m_.linear_slides) {
      c.pitch += static_cast<float>(amount / 16.0);
    } else {
      // Amiga periods (ProTracker scale: period 428 plays note 60).
      double period = 428.0 * std::pow(2.0, (60.0 - c.pitch) / 12.0);
      period = std::max(1.0, period - amount);
      c.pitch = static_cast<float>(60.0 + 12.0 * std::log2(428.0 / period));
    }
    c.pitch = std::clamp(c.pitch, 0.0f, 127.0f);
  }

  void PortaToward(Chan& c, uint8_t speed) {
    if (c.porta_target < 0)
      return;
    const float before = c.pitch;
    if (c.pitch < c.porta_target) {
      Slide(c, speed, false);
      if (c.pitch > c.porta_target) c.pitch = c.porta_target;
    } else if (c.pitch > c.porta_target) {
      Slide(c, -static_cast<double>(speed), false);
      if (c.pitch < c.porta_target) c.pitch = c.porta_target;
    }
    sliding_ |= c.pitch != before;
  }

  void VolumeSlide(Chan& c, uint8_t param, int subtick, int* vol, int max) {
    const int x = param >> 4, y = param & 15;
    if (y == 0xF && x) {
      if (subtick == 0) *vol += x;
    } else if (x == 0xF && y) {
      if (subtick == 0) *vol -= y;
    } else if (subtick > 0) {
      if (y == 0) *vol += x;
      else if (x == 0) *vol -= y;
      else *vol -= y;
    }
    *vol = std::clamp(*vol, 0, max);
    (void)c;
  }

  void Strike(Chan& c, int note_number, ChanTick& out) {
    auto [s, played] = Resolve(c.ins_number, note_number);
    const TrackerSample* sp = Sample(s);
    if (!sp || sp->pcm.empty()) {
      c.on = false;
      out.event = 2;
      return;
    }
    c.sample = s;
    c.ins = m_.uses_instruments ? c.ins_number - 1 : -1;
    c.pitch = static_cast<float>(played);
    c.porta_target = -1;
    c.on = true;
    out.event = 1;
  }

  void NoteColumn(int ci, const TrackerCell& cell, ChanTick& out) {
    Chan& c = chans_[ci];
    const bool porta = (cell.effect == kFxTonePorta ||
                        cell.effect == kFxPortaVolume ||
                        cell.vol_effect == kFxTonePorta) &&
                       c.on;
    if (cell.instrument) {
      c.ins_number = cell.instrument;
      const int note = cell.note < 120 ? cell.note
                                       : static_cast<int>(std::lround(c.pitch));
      auto [s, played] = Resolve(c.ins_number, std::clamp(note, 0, 119));
      (void)played;
      if (const TrackerSample* sp = Sample(s)) {
        c.vol = sp->volume;
        if (sp->pan >= 0) c.pan = sp->pan;
      }
      if (m_.uses_instruments) {
        const int i = c.ins_number - 1;
        if (i >= 0 && i < static_cast<int>(m_.instruments.size()) &&
            m_.instruments[i].default_pan >= 0)
          c.pan = m_.instruments[i].default_pan;
      }
    }
    if (cell.note < 120) {
      if (porta) {
        auto [s, played] = Resolve(c.ins_number, cell.note);
        (void)s;
        c.porta_target = static_cast<float>(played);
      } else {
        Strike(c, cell.note, out);
      }
    } else if (cell.note == TrackerCell::kNoteOff ||
               cell.note == TrackerCell::kNoteCut ||
               cell.note == TrackerCell::kNoteFade) {
      if (c.on) out.event = 2;
      c.on = false;
    }
    if (cell.volume >= 0)
      c.vol = cell.volume;
    if (cell.pan >= 0)
      c.pan = cell.pan;
  }

  void Tick(int ci, const TrackerCell& cell, int t, int subtick, int speed) {
    Chan& c = chans_[ci];
    ChanTick out;
    sliding_ = false;
    float arp = 0;
    const uint8_t fx = cell.effect;
    const int x = cell.param >> 4, y = cell.param & 15;
    const int note_delay =
        (fx == kFxSpecial && x == 0xD) ? std::max(1, y) : 0;

    if (t == 0) {
      // Row start: effects that read memory or set state once.
      if (fx == kFxVibrato || fx == kFxFineVibrato) {
        if (x) c.vib_speed = static_cast<uint8_t>(x);
        if (y) c.vib_depth = static_cast<uint8_t>(fx == kFxFineVibrato ? std::max(1, y / 4) : y);
      }
      if (cell.vol_effect == kFxVibrato) {
        if (cell.vol_param >> 4) c.vib_speed = cell.vol_param >> 4;
        if (cell.vol_param & 15) c.vib_depth = cell.vol_param & 15;
      }
      vib_row_ = fx == kFxVibrato || fx == kFxFineVibrato ||
                 fx == kFxVibratoVolume || cell.vol_effect == kFxVibrato;
      vib_rows_[ci] = vib_row_;
      if (note_delay == 0)
        NoteColumn(ci, cell, out);
      switch (fx) {
        case kFxChannelVolume:
          c.cvol = std::min<int>(cell.param, 64);
          break;
        case kFxGlobalVolume:
          gvol_ = std::min<int>(cell.param, 128);
          break;
        case kFxPan:
          c.pan = cell.param * 64 / 255;
          break;
        case kFxSpecial:
          if (x == 0x8) c.pan = y * 64 / 15;
          else if (x != 0xB && x != 0xE && x != 0xC && x != 0xD && x != 0x0)
            Ignore(absl::StrFormat("S%X", x));
          break;
        case kFxOffset:
          Ignore("sample offset (O)");
          break;
        case kFxTremolo:
          Ignore("tremolo (R)");
          break;
        case kFxTremor:
          Ignore("tremor (I)");
          break;
        case kFxPanSlide:
          Ignore("pan slide (P)");
          break;
        case kFxPanbrello:
          Ignore("panbrello (Y)");
          break;
        default:
          break;
      }
      if (fx == kFxTonePorta || fx == kFxPortaVolume) {
        if (fx == kFxTonePorta && cell.param) c.mem_g = cell.param;
      }
      if (cell.vol_effect == kFxTonePorta && cell.vol_param)
        c.mem_g = cell.vol_param;
      if (fx == kFxArpeggio && cell.param) c.mem_j = cell.param;
      if (fx == kFxRetrigger && cell.param) c.mem_q = cell.param;
      if ((fx == kFxPortaUp || fx == kFxPortaDown) && cell.param)
        c.mem_ef = cell.param;
      if ((fx == kFxVolumeSlide || fx == kFxVibratoVolume ||
           fx == kFxPortaVolume) && cell.param)
        c.mem_d = cell.param;
      if (fx == kFxChannelVolumeSlide && cell.param) c.mem_n = cell.param;
      if (fx == kFxGlobalVolumeSlide && cell.param) c.mem_w = cell.param;
    } else if (note_delay && subtick == note_delay && t < speed) {
      NoteColumn(ci, cell, out);
    }

    // Slides and the like.
    if (fx == kFxVolumeSlide || fx == kFxVibratoVolume ||
        fx == kFxPortaVolume)
      VolumeSlide(c, c.mem_d, subtick, &c.vol, 64);
    if (cell.vol_effect == kFxVolumeSlide)
      VolumeSlide(c, cell.vol_param, subtick, &c.vol, 64);
    if (fx == kFxChannelVolumeSlide)
      VolumeSlide(c, c.mem_n, subtick, &c.cvol, 64);
    if (fx == kFxGlobalVolumeSlide)
      VolumeSlide(c, c.mem_w, subtick, &gvol_, 128);
    if (fx == kFxPortaUp || fx == kFxPortaDown ||
        cell.vol_effect == kFxPortaUp || cell.vol_effect == kFxPortaDown) {
      const bool vol_col = cell.vol_effect == kFxPortaUp ||
                           cell.vol_effect == kFxPortaDown;
      const uint8_t p = vol_col ? cell.vol_param : c.mem_ef;
      const int sign =
          ((vol_col ? cell.vol_effect : fx) == kFxPortaUp) ? 1 : -1;
      const float before = c.pitch;
      if (p >= 0xF0) {
        if (subtick == 0) Slide(c, sign * 1.0 * (p & 15), true);
      } else if (p >= 0xE0) {
        if (subtick == 0) Slide(c, sign * 0.25 * (p & 15), true);
      } else if (subtick > 0) {
        Slide(c, sign * 1.0 * p, false);
      }
      sliding_ |= c.pitch != before;
    }
    if ((fx == kFxTonePorta || fx == kFxPortaVolume ||
         cell.vol_effect == kFxTonePorta) &&
        subtick > 0)
      PortaToward(c, c.mem_g);
    if (fx == kFxArpeggio && o_.arpeggio && c.on) {
      const int step = subtick % 3;
      arp = step == 1 ? (c.mem_j >> 4) : step == 2 ? (c.mem_j & 15) : 0;
    }
    if (fx == kFxRetrigger && c.on && subtick > 0) {
      const int every = std::max(1, c.mem_q & 15);
      if (subtick % every == 0) {
        out.event = 1;
        static constexpr int kAdd[16] = {0, -1, -2, -4, -8, -16, 0, 0,
                                         0, 1,  2,  4,  8,  16,  0, 0};
        const int k = c.mem_q >> 4;
        c.vol += kAdd[k];
        if (k == 6) c.vol = c.vol * 2 / 3;
        if (k == 7) c.vol /= 2;
        if (k == 14) c.vol = c.vol * 3 / 2;
        if (k == 15) c.vol *= 2;
        c.vol = std::clamp(c.vol, 0, 64);
      }
    }
    if (fx == kFxSpecial && x == 0xC && subtick == std::max(1, y) && c.on) {
      c.on = false;
      out.event = 2;
    }
    if (fx == kFxKeyOff && subtick == cell.param && c.on) {
      c.on = false;
      out.event = 2;
    }

    out.on = c.on;
    out.sliding = sliding_;
    out.sample = static_cast<int16_t>(c.sample);
    out.instrument = static_cast<int16_t>(c.ins);
    out.pitch = c.pitch + arp;
    double v = c.vol / 64.0 * c.cvol / 64.0 * gvol_ / 128.0;
    if (const TrackerSample* sp = Sample(c.sample))
      v *= sp->global_volume / 64.0;
    if (c.ins >= 0 && c.ins < static_cast<int>(m_.instruments.size()))
      v *= m_.instruments[c.ins].global_volume / 128.0;
    out.volume = c.on ? static_cast<float>(v) : 0.0f;
    out.pan = c.pan / 64.0f;
    if (vib_rows_.size() > static_cast<size_t>(ci) && vib_rows_[ci] &&
        c.vib_depth) {
      out.vib_speed = c.vib_speed;
      // MOD/XM depth y swings about y/8 semitone; IT's new effects are 4x
      // finer.
      const int depth16 =
          (m_.format == TrackerFormat::kIt && !m_.old_effects) ? c.vib_depth / 2
                                                               : c.vib_depth * 2;
      out.vib_depth = static_cast<uint8_t>(std::clamp(depth16, 1, 255));
    }
    tl_.ch[ci].push_back(out);
  }

  const TrackerModule& m_;
  const TrackerImportOptions& o_;
  std::vector<Chan> chans_;
  std::vector<bool> vib_rows_ = std::vector<bool>(64, false);
  Timeline tl_;
  int tempo_ = 125;
  int gvol_ = 128;
  bool sliding_ = false;
  bool vib_row_ = false;
};

// ---------------------------------------------------------------------------
// Notes per module channel, then song channels.

struct TNote {
  int channel;
  uint32_t start;  // tracker ticks
  uint32_t end;
  int sample;
  int instrument;
  bool restrike = false;  // continues a note cut at a pattern boundary
  int voice = -1;
};

std::vector<TNote> CollectNotes(const TrackerModule& m, const Timeline& tl) {
  std::vector<TNote> notes;
  const uint32_t total = tl.Ticks();
  for (int c = 0; c < m.channels; ++c) {
    if (c < static_cast<int>(m.channel_muted.size()) && m.channel_muted[c])
      continue;
    const auto& ticks = tl.ch[c];
    std::optional<TNote> open;
    double elapsed = 0, natural = 0;
    for (uint32_t k = 0; k < total; ++k) {
      const ChanTick& ct = ticks[k];
      if (open && (ct.event != 0 || !ct.on)) {
        open->end = k;
        notes.push_back(*open);
        open.reset();
      }
      if (open && natural > 0 && elapsed >= natural) {
        open->end = k;
        notes.push_back(*open);
        open.reset();
      }
      if (!open && ct.event == 1 && ct.on && ct.sample >= 0) {
        open = TNote{c, k, k, ct.sample, ct.instrument};
        elapsed = 0;
        const TrackerSample& s = m.samples[ct.sample];
        natural = 0;
        if (!s.loops) {
          const double rate =
              s.c5_rate * std::pow(2.0, (ct.pitch - 60.0) / 12.0);
          natural = s.pcm.size() / std::max(1.0, rate);
        }
      }
      if (open)
        elapsed += tl.tick_seconds[k];
    }
    if (open) {
      open->end = total;
      notes.push_back(*open);
    }
  }
  // Drop notes too short to hear.
  notes.erase(std::remove_if(notes.begin(), notes.end(),
                             [](const TNote& n) { return n.end <= n.start; }),
              notes.end());
  std::sort(notes.begin(), notes.end(), [](const TNote& a, const TNote& b) {
    return a.start != b.start ? a.start < b.start : a.channel < b.channel;
  });
  return notes;
}

// Gives each note a song channel: module channels keep a channel of their
// own while there are enough, the rest fill gaps.
int AssignVoices(std::vector<TNote>& notes, int channels, int max_voices) {
  std::vector<int> count(channels, 0);
  for (const auto& n : notes) ++count[n.channel];
  std::vector<int> order;
  for (int c = 0; c < channels; ++c)
    if (count[c] > 0) order.push_back(c);
  std::stable_sort(order.begin(), order.end(),
                   [&](int a, int b) { return count[a] > count[b]; });
  std::vector<int> home(channels, -1);
  const int homes = std::min<int>(max_voices, static_cast<int>(order.size()));
  // Keep the module's channel order among the home voices.
  std::vector<int> chosen(order.begin(), order.begin() + homes);
  std::sort(chosen.begin(), chosen.end());
  for (int i = 0; i < homes; ++i) home[chosen[i]] = i;
  std::vector<uint32_t> busy_until(max_voices, 0);
  std::vector<int> last_channel(max_voices, -1);
  int dropped = 0;
  for (auto& n : notes) {
    int v = home[n.channel];
    if (v < 0 || busy_until[v] > n.start) {
      v = -1;
      for (int k = 0; k < max_voices; ++k) {
        if (busy_until[k] <= n.start &&
            (v < 0 || last_channel[k] == n.channel))
          v = k;
      }
    }
    if (v < 0) {
      ++dropped;
      continue;
    }
    n.voice = v;
    busy_until[v] = n.end;
    last_channel[v] = n.channel;
  }
  notes.erase(std::remove_if(notes.begin(), notes.end(),
                             [](const TNote& n) { return n.voice < 0; }),
              notes.end());
  return dropped;
}

// ---------------------------------------------------------------------------
// Envelopes as ADSR.

int NearestIndex(const std::vector<double>& table, double value) {
  int best = 0;
  for (int i = 1; i < static_cast<int>(table.size()); ++i) {
    if (std::abs(std::log(table[i] + 1e-4) - std::log(value + 1e-4)) <
        std::abs(std::log(table[best] + 1e-4) - std::log(value + 1e-4)))
      best = i;
  }
  return best;
}

std::pair<uint8_t, uint8_t> EnvelopeToAdsr(const TrackerEnvelope& env,
                                           double tick_seconds) {
  if (!env.enabled || env.points.size() < 2)
    return {0xFF, 0xE0};
  // DSP envelope times in seconds (full scale), from the hardware tables.
  static const std::vector<double> kAttack = {4.1,   2.6,   1.5,   1.0,
                                              0.64,  0.38,  0.26,  0.16,
                                              0.096, 0.064, 0.040, 0.024,
                                              0.016, 0.010, 0.006, 0.0};
  static const std::vector<double> kDecay = {1.2,  0.74, 0.44, 0.29,
                                             0.18, 0.11, 0.074, 0.037};
  static const std::vector<double> kSustain = {
      1e9,  38,   28,   24,   19,   14,   12,   9.4,  7.1,  5.9,  4.7,
      3.5,  2.9,  2.4,  1.8,  1.5,  1.2,  0.88, 0.74, 0.59, 0.44, 0.37,
      0.29, 0.22, 0.18, 0.15, 0.11, 0.092, 0.074, 0.055, 0.037, 0.018};
  const auto& pts = env.points;
  size_t peak = 0;
  for (size_t i = 1; i < pts.size(); ++i)
    if (pts[i].value > pts[peak].value) peak = i;
  const double peak_value = std::max(1, pts[peak].value);
  const int a = NearestIndex(kAttack, pts[peak].tick * tick_seconds);
  int d = 7, sl = 7, sr = 0;
  const bool sustains = env.sustain_point >= 0 &&
                        env.sustain_point < static_cast<int>(pts.size());
  if (sustains && static_cast<size_t>(env.sustain_point) > peak) {
    const auto& s = pts[env.sustain_point];
    const double level = s.value / peak_value;
    sl = std::clamp(static_cast<int>(std::lround(level * 8)) - 1, 0, 7);
    d = NearestIndex(kDecay, (s.tick - pts[peak].tick) * tick_seconds);
  } else if (!sustains && env.loop_start < 0) {
    // Decays: time from the peak to (nearly) silence or the last point.
    const auto& last = pts.back();
    const double fall = std::max(1, last.tick - pts[peak].tick) * tick_seconds;
    const double end_level = last.value / peak_value;
    if (end_level < 0.9)
      sr = std::max(1, NearestIndex(kSustain, fall / std::max(0.05, 1.0 - end_level)));
  }
  return {static_cast<uint8_t>(0x80 | (d << 4) | a),
          static_cast<uint8_t>((sl << 5) | sr)};
}

// ---------------------------------------------------------------------------
// Song events.

struct Item {
  uint32_t tick;  // N-SPC ticks from the segment start
  enum Kind { kCommand, kStrike, kStop } kind;
  MusicCommand command;
  uint8_t pitch = 0;
  std::optional<MusicCommand> slide;  // F9 after the strike
  int order = 0;  // commands before strikes at one tick
};

MusicCommand Cmd(uint8_t op, int a = 0, int b = 0, int c = 0) {
  MusicCommand m;
  m.opcode = op;
  m.params = {static_cast<uint8_t>(a), static_cast<uint8_t>(b),
              static_cast<uint8_t>(c)};
  return m;
}

void ItemsToTrack(std::vector<Item> items, uint32_t length, MusicTrack& track) {
  std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
    return a.tick != b.tick ? a.tick < b.tick : a.order < b.order;
  });
  auto& ev = track.events;
  bool sounding = false;
  bool first_piece = false;
  uint8_t pitch = 0;
  std::optional<MusicCommand> slide;
  uint32_t cur = 0;
  auto fill = [&](uint32_t until) {
    while (sounding && cur < until) {
      const uint32_t step = std::min<uint32_t>(until - cur, 0x7F);
      ev.push_back(TrackEvent::MakeNote(static_cast<uint16_t>(cur),
                                        first_piece ? pitch : kNoteTie,
                                        static_cast<uint8_t>(step),
                                        kArticulation));
      if (first_piece && slide) {
        TrackEvent e;
        e.type = TrackEvent::Type::Command;
        e.tick = static_cast<uint16_t>(cur);
        e.command = *slide;
        ev.push_back(e);
      }
      first_piece = false;
      cur += step;
    }
    cur = std::max(cur, until);
  };
  for (const Item& it : items) {
    if (it.tick >= length)
      break;
    fill(it.tick);
    switch (it.kind) {
      case Item::kCommand: {
        TrackEvent e;
        e.type = TrackEvent::Type::Command;
        e.tick = static_cast<uint16_t>(it.tick);
        e.command = it.command;
        ev.push_back(e);
        break;
      }
      case Item::kStrike:
        sounding = true;
        first_piece = true;
        pitch = it.pitch;
        slide = it.slide;
        break;
      case Item::kStop:
        sounding = false;
        break;
    }
  }
  fill(length);
  ev.push_back(TrackEvent::MakeEnd(static_cast<uint16_t>(length)));
  track.is_empty = false;
  track.CalculateDuration();
}

uint8_t NoteByte(int midi) {
  while (midi < 24) midi += 12;
  while (midi > 95) midi -= 12;
  return static_cast<uint8_t>(kNoteMinPitch + (midi - 24));
}

std::string Lower(std::string s) {
  return absl::AsciiStrToLower(s);
}

void UnrollPingPong(ImportedInstrument& ins, const TrackerSample& s) {
  ins.pcm = s.pcm;
  ins.loops = s.loops;
  ins.loop_start = s.loop_start;
  if (!s.loops)
    return;
  ins.pcm.resize(s.loop_end);
  if (s.ping_pong && s.loop_end > s.loop_start + 2) {
    for (uint32_t k = s.loop_end - 2; k > s.loop_start; --k)
      ins.pcm.push_back(s.pcm[k]);
  }
}

}  // namespace

int GuessVanillaInstrument(const std::string& raw_name,
                           const TrackerSample& s) {
  const std::string n = Lower(raw_name);
  auto has = [&](std::initializer_list<const char*> words) {
    for (const char* w : words)
      if (absl::StrContains(n, w)) return true;
    return false;
  };
  if (has({"kick", "bass drum", "bassdrum", "bd ", "bd.", "tom", "timp"}))
    return static_cast<int>(I::kTimpani);
  if (has({"snare", "sn ", "sd ", "clap", "rim"}))
    return static_cast<int>(I::kSnareA);
  if (has({"hat", "hh", "cymb", "crash", "ride", "shaker", "tamb", "noise"}))
    return static_cast<int>(I::kCymbal);
  if (has({"piano", "pno", "keys", "rhodes", "ep "}))
    return static_cast<int>(I::kPiano);
  if (has({"string", "violin", "cello", "viola", "orch", "pad"}))
    return static_cast<int>(I::kStringsA);
  if (has({"choir", "aah", "ooh", "voice", "vox"}))
    return static_cast<int>(I::kChoir);
  if (has({"flute", "pipe", "recorder", "pan "}))
    return static_cast<int>(I::kFlute);
  if (has({"ocarina", "whistle"}))
    return static_cast<int>(I::kOcarina);
  if (has({"trumpet", "brass", "tpt"}))
    return static_cast<int>(I::kTrumpet);
  if (has({"horn"}))
    return static_cast<int>(I::kHorn);
  if (has({"trombone", "tuba"}))
    return static_cast<int>(I::kTrombone);
  if (has({"harp", "pluck", "guitar", "gtr", "pizz", "koto"}))
    return static_cast<int>(I::kHarp);
  if (has({"bell", "chime", "glock", "celest", "vibe", "marimba"}))
    return static_cast<int>(I::kChimes);
  if (has({"saw"}))
    return static_cast<int>(I::kSaw);
  if (has({"square", "pulse", "chip", "sqr"}))
    return static_cast<int>(I::kSquare);
  if (has({"bass"}))
    return static_cast<int>(I::kTrombone);
  if (has({"lead", "synth"}))
    return static_cast<int>(I::kCompoundSaw);
  // Unnamed: short one-shots are percussion, held sounds strings.
  const double seconds = s.pcm.size() / std::max(1.0, s.c5_rate);
  if (!s.loops && seconds < 0.25)
    return static_cast<int>(I::kSnareB);
  return s.loops ? static_cast<int>(I::kStringsA) : static_cast<int>(I::kHarp);
}

absl::StatusOr<TrackerImportResult> ImportTrackerModule(
    const TrackerModule& module, const TrackerImportOptions& options) {
  if (options.max_voices < 1 || options.max_voices > 8)
    return absl::InvalidArgumentError("max_voices must be 1-8");
  TrackerImportResult result;
  auto& report = result.report;
  report.format = TrackerFormatName(module.format);
  report.title = module.title;
  report.module_channels = module.channels;

  Player player(module, options);
  Timeline tl = player.Run();
  const uint32_t total = tl.Ticks();
  if (total == 0)
    return absl::InvalidArgumentError("The module plays nothing");
  for (float s : tl.tick_seconds) report.seconds += s;
  report.loops = options.loop && tl.loop_tick >= 0;

  std::vector<TNote> notes = CollectNotes(module, tl);
  if (notes.empty())
    return absl::InvalidArgumentError("The module has no notes to play");
  report.dropped_notes = AssignVoices(notes, module.channels, options.max_voices);
  int voices = 0;
  for (const auto& n : notes) voices = std::max(voices, n.voice + 1);
  report.voices = voices;

  // N-SPC ticks per tracker tick: 2 unless another multiple fits the tempo
  // clearly better (more ticks make longer notes cost more bytes).
  const double bpm0 = 2.5 / tl.tick_seconds[0];
  int ticks_per = 2;
  double best_err = 1e9;
  for (int t : {2, 3, 4, 1, 5, 6}) {
    const double tempo = 0.2048 * bpm0 * t;
    if (tempo > 255 || tempo < 12)
      continue;
    const double err = std::abs(std::lround(tempo) - tempo) / tempo;
    if (err + 0.004 < best_err) {
      best_err = err;
      ticks_per = t;
    }
  }
  report.ticks_per_tracker_tick = ticks_per;
  auto tempo_at = [&](uint32_t k) {
    const double bpm = 2.5 / tl.tick_seconds[k];
    return std::clamp<int>(static_cast<int>(std::lround(0.2048 * bpm * ticks_per)),
                           1, 255);
  };
  report.tempo = tempo_at(0);

  // Instruments: one per sample played.
  std::map<int, int> inst_for_sample;
  for (const auto& n : notes) {
    if (inst_for_sample.count(n.sample))
      continue;
    ImportedInstrument ins;
    const TrackerSample& s = module.samples[n.sample];
    ins.module_sample = n.sample;
    ins.name = s.name.empty() ? absl::StrFormat("sample %d", n.sample + 1)
                              : s.name;
    auto mapped = options.vanilla_for_sample.find(n.sample);
    if (mapped != options.vanilla_for_sample.end())
      ins.vanilla = mapped->second;
    else if (options.vanilla_instruments)
      ins.vanilla = GuessVanillaInstrument(s.name, s);
    if (ins.vanilla < 0) {
      UnrollPingPong(ins, s);
      ins.rate = s.c5_rate;
      if (n.instrument >= 0 &&
          n.instrument < static_cast<int>(module.instruments.size())) {
        auto [a1, a2] = EnvelopeToAdsr(
            module.instruments[n.instrument].volume_envelope,
            2.5 / std::max(32, module.initial_tempo));
        ins.adsr1 = a1;
        ins.adsr2 = a2;
      }
    }
    inst_for_sample[n.sample] = static_cast<int>(result.instruments.size());
    result.instruments.push_back(std::move(ins));
  }
  // Note ranges, then the octave each custom sample is written in.
  for (const auto& n : notes) {
    auto& ins = result.instruments[inst_for_sample[n.sample]];
    ++ins.notes;
    const TrackerSample& smp = module.samples[n.sample];
    double frames = 0;
    for (uint32_t k = n.start; k < n.end; ++k)
      frames += tl.tick_seconds[k] * smp.c5_rate *
                std::pow(2.0, (tl.ch[n.channel][k].pitch - 60.0) / 12.0);
    ins.played_frames = std::max(ins.played_frames,
                                 static_cast<uint32_t>(frames) + 1);
    for (uint32_t k = n.start; k < n.end; ++k) {
      const int p = static_cast<int>(std::lround(tl.ch[n.channel][k].pitch)) +
                    options.transpose;
      ins.lowest_note = std::min(ins.lowest_note, p);
      ins.highest_note = std::max(ins.highest_note, p);
    }
  }
  for (auto& ins : result.instruments) {
    if (ins.vanilla >= 0)
      continue;
    int best = 0, best_cost = INT32_MAX;
    for (int k = -4; k <= 4; ++k) {
      const int lo = ins.lowest_note - 12 * k, hi = ins.highest_note - 12 * k;
      const int cost = std::max(0, 24 - lo) + std::max(0, hi - 95);
      if (cost < best_cost || (cost == best_cost && std::abs(k) < std::abs(best))) {
        best = k;
        best_cost = cost;
      }
    }
    ins.octave_shift = best;
  }
  auto written = [&](int sample, float pitch) {
    const auto& ins = result.instruments[inst_for_sample[sample]];
    int m = static_cast<int>(std::lround(pitch)) + options.transpose;
    if (ins.vanilla >= 0)
      m -= VanillaSoundingShift(ins.vanilla);
    else
      m -= 12 * ins.octave_shift;
    return NoteByte(m);
  };

  // Pattern boundaries: order starts and the loop point, unless a note
  // sounds across them.
  std::set<uint32_t> cuts;
  for (uint32_t b : tl.boundaries)
    if (b > 0 && b < total) cuts.insert(b);
  if (tl.loop_tick > 0)
    cuts.insert(static_cast<uint32_t>(tl.loop_tick));
  const uint32_t max_segment = 60000 / ticks_per;
  {
    std::vector<TNote> split;
    for (auto& n : notes) {
      TNote cur = n;
      for (auto it = cuts.upper_bound(cur.start); it != cuts.end() && *it < cur.end;) {
        const uint32_t b = *it;
        const bool loops = module.samples[cur.sample].loops;
        const bool is_loop_point = static_cast<int64_t>(b) == tl.loop_tick;
        if (options.restrike_at_boundaries && loops && !is_loop_point) {
          TNote head = cur;
          head.end = b;
          split.push_back(head);
          cur.start = b;
          cur.restrike = true;
          ++it;
        } else if (is_loop_point) {
          // The loop jumps here, so the note is cut at the loop point.
          TNote head = cur;
          head.end = b;
          split.push_back(head);
          cur.start = b;
          cur.restrike = true;
          ++it;
        } else {
          // Not a boundary after all: the patterns are joined.
          it = cuts.erase(it);
        }
      }
      split.push_back(cur);
    }
    notes = std::move(split);
    std::sort(notes.begin(), notes.end(), [](const TNote& a, const TNote& b) {
      return a.start != b.start ? a.start < b.start : a.voice < b.voice;
    });
  }
  std::vector<uint32_t> ends(cuts.begin(), cuts.end());
  ends.push_back(total);
  // Very long joined stretches are cut anyway (a pattern is at most 64K
  // ticks).
  {
    std::vector<uint32_t> fixed;
    uint32_t prev = 0;
    for (uint32_t e : ends) {
      while (e - prev > max_segment) {
        prev += max_segment;
        fixed.push_back(prev);
      }
      fixed.push_back(e);
      prev = e;
    }
    ends = std::move(fixed);
    std::vector<TNote> split;
    for (auto& n : notes) {
      TNote cur = n;
      for (uint32_t e : ends) {
        if (e > cur.start && e < cur.end) {
          TNote head = cur;
          head.end = e;
          split.push_back(head);
          cur.start = e;
          cur.restrike = true;
        }
      }
      split.push_back(cur);
    }
    notes = std::move(split);
  }

  // Emit each pattern.
  MusicSong& song = result.song;
  song.name = module.title.empty() ? "Imported module" : module.title;
  song.loop_point = -1;
  const double sep = std::clamp(options.stereo_separation, 0.0, 1.0);
  auto ed = [&](float v) {
    return std::clamp<int>(
        static_cast<int>(std::lround(255.0 * v * options.volume)), 0, 255);
  };
  auto pan_byte = [&](float pan) {
    return std::clamp<int>(
        static_cast<int>(std::lround(10.0 - (pan - 0.5) * 20.0 * sep)), 0, 20);
  };
  std::vector<std::vector<const TNote*>> by_voice(voices);
  for (const auto& n : notes) by_voice[n.voice].push_back(&n);
  std::vector<size_t> next(voices, 0);
  uint32_t seg_start = 0;
  int seg_index = 0;
  for (uint32_t seg_end : ends) {
    if (seg_end <= seg_start)
      continue;
    if (tl.loop_tick >= 0 && seg_start == static_cast<uint32_t>(tl.loop_tick))
      song.loop_point = seg_index;
    MusicSegment segment;
    const auto rel = [&](uint32_t k) { return (k - seg_start) * ticks_per; };
    const uint32_t length = rel(seg_end);
    for (int v = 0; v < voices; ++v) {
      std::vector<Item> items;
      int order = 0;
      auto cmd = [&](uint32_t k, MusicCommand c) {
        Item it{rel(k), Item::kCommand, c};
        it.order = order++;
        items.push_back(it);
      };
      if (v == 0) {
        if (seg_index == 0)
          cmd(seg_start, Cmd(kSetMasterVolume, options.master_volume));
        int tempo = tempo_at(seg_start);
        cmd(seg_start, Cmd(kSetTempo, tempo));
        for (uint32_t k = seg_start + 1; k < seg_end; ++k) {
          const int t = tempo_at(k);
          if (t != tempo) {
            cmd(k, Cmd(kSetTempo, t));
            tempo = t;
          }
        }
      }
      int cur_ins = -1, cur_vol = -1, cur_pan = -1;
      int cur_vib = -1;  // (speed << 8) | depth, 0 off
      auto& list = by_voice[v];
      size_t& i = next[v];
      bool any = false;
      while (i < list.size() && list[i]->start < seg_end) {
        const TNote& n = *list[i++];
        any = true;
        const auto& ticks = tl.ch[n.channel];
        const int ins = inst_for_sample[n.sample];
        auto vib_of = [&](const ChanTick& ct) {
          return ct.vib_depth ? (ct.vib_speed << 8) | ct.vib_depth : 0;
        };
        auto set_state = [&](uint32_t k, const ChanTick& ct) {
          const int vol = ed(ct.volume);
          if (std::abs(vol - cur_vol) > 1 || cur_vol < 0) {
            cmd(k, Cmd(kSetChannelVolume, vol));
            cur_vol = vol;
          }
          const int pan = pan_byte(ct.pan);
          if (pan != cur_pan) {
            cmd(k, Cmd(kSetPan, pan));
            cur_pan = pan;
          }
          const int vib = vib_of(ct);
          if (vib != cur_vib) {
            if (vib == 0) {
              cmd(k, Cmd(kVibratoOff));
            } else {
              // Tracker vibrato: speed x steps a 64-step cycle per tick;
              // N-SPC steps a 256-step cycle by `rate` per tick.
              const int rate = std::clamp(
                  static_cast<int>(std::lround(ct.vib_speed * 4.0 / ticks_per)),
                  1, 255);
              // N-SPC depth: about 1/32 semitone per unit (calibrated).
              const int depth = std::clamp(ct.vib_depth * 2, 1, 255);
              cmd(k, Cmd(kVibratoOn, 0, rate, depth));
            }
            cur_vib = vib;
          }
        };
        if (ins != cur_ins) {
          cmd(n.start, Cmd(kSetInstrument, ins));
          cur_ins = ins;
        }
        const ChanTick& first = ticks[n.start];
        set_state(n.start, first);
        int pitch_now = written(n.sample, first.pitch);
        Item strike{rel(n.start), Item::kStrike};
        strike.pitch = static_cast<uint8_t>(pitch_now);
        strike.order = order++;
        size_t strike_index = items.size();
        uint32_t strike_tick = n.start;
        items.push_back(strike);
        for (uint32_t k = n.start + 1; k < n.end; ++k) {
          const ChanTick& ct = ticks[k];
          if (ct.sliding) {
            // A slide runs over consecutive sliding ticks; a tick without
            // movement (a row's first tick) does not end it.
            uint32_t b = k;
            while (b + 1 < n.end &&
                   (ticks[b + 1].sliding ||
                    (b + 2 < n.end && ticks[b + 2].sliding)))
              ++b;
            const int target = written(n.sample, ticks[b].pitch);
            if (target != pitch_now) {
              const uint32_t delay = rel(k) - rel(strike_tick);
              if (items[strike_index].slide.has_value() || delay > 255) {
                set_state(k, ct);
                Item again{rel(k), Item::kStrike};
                again.pitch = static_cast<uint8_t>(pitch_now);
                again.order = order++;
                strike_index = items.size();
                strike_tick = k;
                items.push_back(again);
              }
              const uint32_t d = rel(k) - rel(strike_tick);
              const uint32_t len = std::clamp<uint32_t>(rel(b + 1) - rel(k), 1, 255);
              items[strike_index].slide =
                  Cmd(kPitchSlide, static_cast<int>(d), static_cast<int>(len), target);
              pitch_now = target;
            }
            // Volume and the rest still follow inside the slide.
            for (uint32_t j = k; j <= b; ++j) {
              const int vol = ed(ticks[j].volume);
              if (std::abs(vol - cur_vol) > 6) set_state(j, ticks[j]);
            }
            k = b;
            continue;
          }
          const int p = written(n.sample, ct.pitch);
          if (p != pitch_now || ct.event == 1) {
            // A new pitch without a slide (arpeggio, retrigger).
            set_state(k, ct);
            Item again{rel(k), Item::kStrike};
            again.pitch = static_cast<uint8_t>(p);
            again.order = order++;
            strike_index = items.size();
            strike_tick = k;
            items.push_back(again);
            pitch_now = p;
            continue;
          }
          // Volume: a run of steps one way becomes a fade.
          const int vol = ed(ct.volume);
          if (std::abs(vol - cur_vol) > 1) {
            const int dir = vol > cur_vol ? 1 : -1;
            uint32_t b = k;
            auto moving = [&](uint32_t j) {
              return (ed(ticks[j].volume) - ed(ticks[j - 1].volume)) * dir > 0;
            };
            while (b + 1 < n.end &&
                   (moving(b + 1) || (b + 2 < n.end && moving(b + 2))))
              ++b;
            if (b >= k + 2) {
              const int target = ed(ticks[b].volume);
              const uint32_t len = std::clamp<uint32_t>(rel(b + 1) - rel(k), 1, 255);
              cmd(k, Cmd(kChannelVolumeFade, static_cast<int>(len), target));
              cur_vol = target;
              k = b;
              continue;
            }
          }
          set_state(k, ct);
        }
        Item stop{rel(n.end), Item::kStop};
        stop.order = order++;
        items.push_back(stop);
      }
      if (any || v == 0) {
        ItemsToTrack(std::move(items), length, segment.tracks[v]);
      }
    }
    song.segments.push_back(std::move(segment));
    seg_start = seg_end;
    ++seg_index;
  }
  if (options.loop && song.loop_point < 0)
    song.loop_point = 0;
  if (options.compress_phrases)
    report.subroutines = CompressRepeatedPhrases(song).subroutines;
  report.segments = static_cast<int>(song.segments.size());
  report.notes = static_cast<int>(notes.size());

  report.notes_text.push_back(absl::StrFormat(
      "%s \"%s\": %d channels -> %d song channels, %.1f s, %d patterns, "
      "%d repeated phrases%s",
      report.format, report.title, module.channels, voices, report.seconds,
      report.segments, report.subroutines, report.loops ? ", loops" : ""));
  if (report.dropped_notes)
    report.notes_text.push_back(absl::StrFormat(
        "%d notes dropped (more than %d at once)", report.dropped_notes,
        options.max_voices));
  for (const auto& [what, count] : tl.ignored)
    report.notes_text.push_back(
        absl::StrFormat("not converted: %s (%d)", what, count));
  for (size_t k = 0; k < result.instruments.size(); ++k) {
    const auto& ins = result.instruments[k];
    if (ins.vanilla >= 0)
      report.notes_text.push_back(absl::StrFormat(
          "instrument %d \"%s\": vanilla instrument %d", k, ins.name, ins.vanilla));
  }
  return result;
}

absl::StatusOr<TrackerImportResult> ImportTrackerFile(
    const std::vector<uint8_t>& data, const TrackerImportOptions& options) {
  auto module = LoadTrackerModule(data);
  if (!module.ok())
    return module.status();
  return ImportTrackerModule(*module, options);
}

}  // namespace yaze::zelda3::music
