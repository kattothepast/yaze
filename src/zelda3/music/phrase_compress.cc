#include "zelda3/music/phrase_compress.h"

#include <algorithm>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

namespace yaze::zelda3::music {

namespace {

constexpr uint8_t kCallOpcode = 0xEF;
constexpr uint8_t kSlideOpcode = 0xF9;
constexpr uint32_t kMaxStep = 0x7F;
constexpr int kMaxCount = 255;

// One unit of a track as the driver reads it: a note (or tie, or rest) with
// its exact length, a command, or a call.
struct Tok {
  enum Kind : uint8_t { kNote, kCmd, kCall } kind = kNote;
  uint8_t pitch = 0;
  uint8_t len = 0;
  uint8_t vel = 0;
  MusicCommand cmd;
  int sub = -1;
  int count = 1;

  uint64_t Code() const {
    switch (kind) {
      case kNote:
        return (1ull << 60) | (uint64_t(pitch) << 16) | (uint64_t(len) << 8) |
               vel;
      case kCmd: {
        uint64_t c = (2ull << 60) | (uint64_t(cmd.opcode) << 24);
        const int n = cmd.GetParamCount();
        for (int i = 0; i < n && i < 3; ++i)
          c |= uint64_t(cmd.params[i]) << (16 - 8 * i);
        return c;
      }
      case kCall:
        return (3ull << 60) | (uint64_t(sub) << 8) | uint64_t(count);
    }
    return 0;
  }
  bool IsTie() const { return kind == kNote && pitch == kNoteTie; }
  bool IsSlide() const { return kind == kCmd && cmd.opcode == kSlideOpcode; }
};

struct TokTrack {
  std::vector<Tok> toks;
  bool has_end = false;
};

// The track as the serializer would write it, one unit per token (see
// TimedEncoder in spc_serializer.cc, which this mirrors).
std::optional<TokTrack> Tokenize(const MusicTrack& track) {
  TokTrack out;
  const auto& events = track.events;
  size_t end_index = events.size();
  for (size_t i = 0; i < events.size(); ++i) {
    if (events[i].type == TrackEvent::Type::End) {
      end_index = i;
      break;
    }
  }
  out.has_end = end_index < events.size();
  uint32_t cursor = 0;
  auto rest = [&](uint32_t n) {
    while (n > 0) {
      Tok t;
      t.pitch = kNoteRest;
      t.len = static_cast<uint8_t>(std::min(n, kMaxStep));
      n -= t.len;
      out.toks.push_back(t);
    }
  };
  for (size_t i = 0; i < end_index; ++i) {
    const TrackEvent& e = events[i];
    if (e.tick > cursor) {
      rest(e.tick - cursor);
      cursor = e.tick;
    }
    if (e.type == TrackEvent::Type::Command) {
      if (e.command.opcode == kCallOpcode)
        return std::nullopt;
      Tok t;
      t.kind = Tok::kCmd;
      t.cmd = e.command;
      out.toks.push_back(t);
      continue;
    }
    if (e.type != TrackEvent::Type::Note)
      continue;
    bool replaced = false;
    uint32_t next_tick = UINT32_MAX;
    for (size_t j = i + 1; j < end_index; ++j) {
      if (events[j].tick == e.tick) {
        if (events[j].type == TrackEvent::Type::Note)
          replaced = true;
        continue;
      }
      if (events[j].tick > e.tick) {
        next_tick = events[j].tick;
        break;
      }
    }
    if (replaced)
      continue;
    uint32_t length = e.note.duration;
    if (next_tick != UINT32_MAX)
      length = std::min<uint32_t>(length, next_tick - e.tick);
    if (length == 0)
      continue;
    const uint8_t continuation = e.note.IsRest() ? kNoteRest : kNoteTie;
    bool first = true;
    for (uint32_t left = length; left > 0; first = false) {
      Tok t;
      t.pitch = first ? e.note.pitch : continuation;
      t.len = static_cast<uint8_t>(std::min(left, kMaxStep));
      t.vel = first ? e.note.velocity : 0;
      left -= t.len;
      out.toks.push_back(t);
    }
    cursor = e.tick + length;
  }
  if (out.has_end && events[end_index].tick > cursor)
    rest(events[end_index].tick - cursor);
  return out;
}

uint32_t Ticks(const Tok& t, const std::vector<uint32_t>& span) {
  if (t.kind == Tok::kNote) return t.len;
  if (t.kind == Tok::kCall) return span[t.sub] * t.count;
  return 0;
}

MusicTrack Detokenize(const TokTrack& tt, const std::vector<uint32_t>& span,
                      uint16_t first_key) {
  MusicTrack track;
  uint32_t cursor = 0;
  for (const Tok& t : tt.toks) {
    const uint16_t tick = static_cast<uint16_t>(cursor);
    if (t.kind == Tok::kNote) {
      track.events.push_back(TrackEvent::MakeNote(tick, t.pitch, t.len, t.vel));
    } else if (t.kind == Tok::kCmd) {
      TrackEvent e;
      e.type = TrackEvent::Type::Command;
      e.tick = tick;
      e.command = t.cmd;
      track.events.push_back(e);
    } else {
      const uint16_t key = static_cast<uint16_t>(first_key + t.sub);
      track.events.push_back(TrackEvent::MakeCommand(
          tick, kCallOpcode, key & 0xFF, key >> 8,
          static_cast<uint8_t>(t.count)));
    }
    cursor += Ticks(t, span);
  }
  if (tt.has_end)
    track.events.push_back(TrackEvent::MakeEnd(static_cast<uint16_t>(cursor)));
  track.is_empty = false;
  track.CalculateDuration();
  return track;
}

// A subroutine, written in stored order: a prefix wherever the length (or
// articulation) changes, and always on its first unit since the caller's
// state is not known there.
MusicTrack SubroutineTrack(const std::vector<Tok>& toks) {
  MusicTrack track;
  int cur_len = -1, cur_vel = -1;
  uint32_t cursor = 0;
  for (const Tok& t : toks) {
    if (t.kind == Tok::kCmd) {
      TrackEvent e;
      e.type = TrackEvent::Type::Command;
      e.tick = static_cast<uint16_t>(cursor);
      e.command = t.cmd;
      track.events.push_back(e);
      continue;
    }
    TrackEvent e = TrackEvent::MakeNote(static_cast<uint16_t>(cursor), t.pitch,
                                        t.len, t.vel);
    const bool want_vel = t.vel != 0 && cur_vel != t.vel;
    const bool want_prefix = want_vel || cur_len != t.len;
    e.note.has_duration_prefix = want_prefix;
    e.note.has_velocity_byte = want_vel;
    cur_len = t.len;
    if (t.vel != 0) cur_vel = t.vel;
    track.events.push_back(e);
    cursor += t.len;
  }
  track.events.push_back(TrackEvent::MakeEnd(static_cast<uint16_t>(cursor)));
  track.is_empty = false;
  track.CalculateDuration();
  return track;
}

// Bytes of a run written as a subroutine body (without its end byte), and in
// *first_prefix the bytes of its first prefix, which a copy left in place
// usually shares with the note before it.
int RawCost(const Tok* toks, int n, int* first_prefix = nullptr) {
  int bytes = 0;
  bool first = true;
  int cur_len = -1, cur_vel = -1;
  for (int i = 0; i < n; ++i) {
    const Tok& t = toks[i];
    if (t.kind == Tok::kCmd) {
      bytes += 1 + t.cmd.GetParamCount();
      continue;
    }
    const bool want_vel = t.vel != 0 && cur_vel != t.vel;
    const bool want_prefix = want_vel || cur_len != t.len;
    const int prefix = (want_prefix ? 1 : 0) + (want_vel ? 1 : 0);
    if (first && first_prefix) *first_prefix = prefix;
    first = false;
    bytes += 1 + prefix;
    cur_len = t.len;
    if (t.vel != 0) cur_vel = t.vel;
  }
  return bytes;
}

class Compressor {
 public:
  explicit Compressor(std::vector<TokTrack>& tracks) : tracks_(tracks) {}

  PhraseCompressReport Run() {
    PhraseCompressReport report;
    for (int iter = 0; iter < 400; ++iter) {
      Prepare();
      Best best = FindBest();
      if (best.savings <= 0)
        break;
      Apply(best);
      report.saved_bytes += best.savings;
    }
    report.subroutines = static_cast<int>(subs.size());
    for (const auto& tt : tracks_)
      for (const Tok& t : tt.toks) report.calls += t.kind == Tok::kCall;
    return report;
  }

  std::vector<std::vector<Tok>> subs;
  std::vector<uint32_t> span;

 private:
  struct Best {
    int savings = 0;
    int track = -1, start = 0, length = 0;
  };

  static constexpr uint64_t kBase = 0x100000001B3ull;

  void Prepare() {
    size_t longest = 0;
    hash_.resize(tracks_.size());
    calls_before_.resize(tracks_.size());
    for (size_t t = 0; t < tracks_.size(); ++t) {
      const auto& toks = tracks_[t].toks;
      longest = std::max(longest, toks.size());
      auto& h = hash_[t];
      auto& c = calls_before_[t];
      h.assign(toks.size() + 1, 0);
      c.assign(toks.size() + 1, 0);
      for (size_t i = 0; i < toks.size(); ++i) {
        h[i + 1] = h[i] * kBase + toks[i].Code() + 0x9E3779B97F4A7C15ull;
        c[i + 1] = c[i] + (toks[i].kind == Tok::kCall);
      }
    }
    if (pow_.size() < longest + 1) {
      pow_.assign(longest + 1, 1);
      for (size_t i = 1; i <= longest; ++i) pow_[i] = pow_[i - 1] * kBase;
    }
  }

  uint64_t WindowHash(int t, int s, int len) const {
    return hash_[t][s + len] - hash_[t][s] * pow_[len];
  }

  // A run may hold no calls (subroutines do not nest), and may not start or
  // end where the driver looks ahead from a note: at a tie or a pitch slide.
  bool Valid(int t, int s, int len) const {
    const auto& toks = tracks_[t].toks;
    if (calls_before_[t][s + len] != calls_before_[t][s])
      return false;
    if (toks[s].IsTie() || toks[s].IsSlide())
      return false;
    if (s + len < static_cast<int>(toks.size()) &&
        (toks[s + len].IsTie() || toks[s + len].IsSlide()))
      return false;
    bool has_time = false;
    for (int i = s; i < s + len && !has_time; ++i)
      has_time = toks[i].kind == Tok::kNote;
    return has_time;
  }

  Best FindBest() const {
    static const int kLengths[] = {3,  4,  5,  6,  7,  8,   9,   10,  11,
                                   12, 13, 14, 15, 16, 18,  20,  22,  24,
                                   28, 32, 36, 40, 48, 56,  64,  80,  96,
                                   112, 128, 160, 192, 256, 320, 384, 512};
    Best best;
    std::vector<std::tuple<uint64_t, int, int>> windows;
    for (int len : kLengths) {
      windows.clear();
      for (size_t t = 0; t < tracks_.size(); ++t) {
        const int n = static_cast<int>(tracks_[t].toks.size());
        for (int s = 0; s + len <= n; ++s)
          if (Valid(static_cast<int>(t), s, len))
            windows.emplace_back(WindowHash(static_cast<int>(t), s, len),
                                 static_cast<int>(t), s);
      }
      if (windows.size() < 2)
        continue;
      std::sort(windows.begin(), windows.end());
      for (size_t g = 0; g < windows.size();) {
        size_t e = g + 1;
        while (e < windows.size() &&
               std::get<0>(windows[e]) == std::get<0>(windows[g]))
          ++e;
        if (e - g >= 2) {
          int k = 0, sites = 0;
          int last_t = -1, last_s = 0;
          for (size_t w = g; w < e; ++w) {
            const auto [h, t, s] = windows[w];
            if (t == last_t && s < last_s + len)
              continue;  // overlaps the previous occurrence
            const bool joins = t == last_t && s == last_s + len;
            ++k;
            if (!joins) ++sites;
            last_t = t;
            last_s = s;
          }
          if (k >= 2) {
            const auto [h, t, s] = windows[g];
            int first_prefix = 0;
            const int cost =
                RawCost(tracks_[t].toks.data() + s, len, &first_prefix);
            // Each copy left in place costs the body without its first
            // prefix; the subroutine costs the body and its end byte, and
            // each call 4 bytes plus the prefix the caller writes again
            // after it.
            const int savings =
                k * (cost - first_prefix) - (cost + 1) - sites * 6;
            if (savings > best.savings) {
              best.savings = savings;
              best.track = t;
              best.start = s;
              best.length = len;
            }
          }
        }
        g = e;
      }
    }
    return best;
  }

  void Apply(const Best& best) {
    const auto& src = tracks_[best.track].toks;
    std::vector<Tok> run(src.begin() + best.start,
                         src.begin() + best.start + best.length);
    const int sub = static_cast<int>(subs.size());
    uint32_t ticks = 0;
    for (const Tok& t : run) ticks += Ticks(t, span);
    subs.push_back(run);
    span.push_back(ticks);
    auto same = [&](const std::vector<Tok>& toks, int s) {
      for (int i = 0; i < best.length; ++i)
        if (toks[s + i].Code() != run[i].Code()) return false;
      return true;
    };
    for (size_t t = 0; t < tracks_.size(); ++t) {
      const auto& toks = tracks_[t].toks;
      const int n = static_cast<int>(toks.size());
      std::vector<Tok> out;
      out.reserve(toks.size());
      for (int i = 0; i < n;) {
        if (i + best.length <= n && Valid(static_cast<int>(t), i, best.length) &&
            same(toks, i)) {
          if (!out.empty() && out.back().kind == Tok::kCall &&
              out.back().sub == sub && out.back().count < kMaxCount) {
            ++out.back().count;
          } else {
            Tok call;
            call.kind = Tok::kCall;
            call.sub = sub;
            out.push_back(call);
          }
          i += best.length;
          continue;
        }
        out.push_back(toks[i]);
        ++i;
      }
      tracks_[t].toks = std::move(out);
    }
  }

  std::vector<TokTrack>& tracks_;
  std::vector<std::vector<uint64_t>> hash_;
  std::vector<std::vector<int>> calls_before_;
  std::vector<uint64_t> pow_;
};

}  // namespace

PhraseCompressReport CompressRepeatedPhrases(MusicSong& song,
                                             uint16_t first_key) {
  PhraseCompressReport report;
  if (!song.subroutines.empty())
    return report;
  // Identical tracks are shared when the song is written, so each counts
  // once here.
  std::vector<TokTrack> unique;
  std::map<std::vector<uint64_t>, int> index_of;
  std::vector<std::tuple<size_t, int, int>> uses;  // segment, channel, unique
  for (size_t sg = 0; sg < song.segments.size(); ++sg) {
    for (int ch = 0; ch < 8; ++ch) {
      const MusicTrack& track = song.segments[sg].tracks[ch];
      if (track.is_empty || track.events.empty())
        continue;
      auto tt = Tokenize(track);
      if (!tt)
        return report;  // already has calls
      std::vector<uint64_t> key;
      key.reserve(tt->toks.size() + 1);
      for (const Tok& t : tt->toks) key.push_back(t.Code());
      key.push_back(tt->has_end);
      auto [it, added] = index_of.emplace(std::move(key),
                                          static_cast<int>(unique.size()));
      if (added)
        unique.push_back(std::move(*tt));
      uses.emplace_back(sg, ch, it->second);
    }
  }
  Compressor c(unique);
  report = c.Run();
  if (c.subs.empty())
    return report;
  for (auto [sg, ch, u] : uses)
    song.segments[sg].tracks[ch] = Detokenize(unique[u], c.span, first_key);
  for (size_t i = 0; i < c.subs.size(); ++i)
    song.subroutines[static_cast<uint16_t>(first_key + i)] =
        SubroutineTrack(c.subs[i]);
  return report;
}

}  // namespace yaze::zelda3::music
