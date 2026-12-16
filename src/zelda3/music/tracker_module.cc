#include "zelda3/music/tracker_module.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "absl/strings/str_format.h"

namespace yaze::zelda3::music {

namespace {

// Bounds-checked little/big-endian reads; out of range reads give 0.
struct Bytes {
  const std::vector<uint8_t>& d;
  uint8_t U8(size_t p) const { return p < d.size() ? d[p] : 0; }
  int8_t S8(size_t p) const { return static_cast<int8_t>(U8(p)); }
  uint16_t U16(size_t p) const { return U8(p) | (U8(p + 1) << 8); }
  uint16_t B16(size_t p) const { return (U8(p) << 8) | U8(p + 1); }
  uint32_t U32(size_t p) const {
    return U16(p) | (static_cast<uint32_t>(U16(p + 2)) << 16);
  }
  bool Has(size_t p, size_t n) const { return p <= d.size() && n <= d.size() - p; }
  std::string Str(size_t p, size_t n) const {
    std::string s;
    for (size_t i = 0; i < n; ++i) {
      const char c = static_cast<char>(U8(p + i));
      if (c == 0)
        break;
      s.push_back((c >= 32 && c < 127) ? c : ' ');
    }
    while (!s.empty() && s.back() == ' ')
      s.pop_back();
    return s;
  }
  bool Tag(size_t p, const char* tag) const {
    const size_t n = std::strlen(tag);
    return Has(p, n) && std::memcmp(d.data() + p, tag, n) == 0;
  }
};

void FixLoop(TrackerSample& s) {
  const uint32_t n = static_cast<uint32_t>(s.pcm.size());
  s.loop_end = std::min(s.loop_end, n);
  if (s.loop_start >= s.loop_end || s.loop_end - s.loop_start < 2) {
    s.loops = false;
    s.ping_pong = false;
  }
  if (!s.loops) {
    s.loop_start = s.loop_end = 0;
  }
}

// Sample data in the common layouts.
void ReadPcm8(const Bytes& b, size_t at, size_t count, bool is_signed,
              bool delta, std::vector<float>* out, size_t stride = 1) {
  out->resize(count);
  int8_t acc = 0;
  for (size_t i = 0; i < count; ++i) {
    uint8_t v = b.U8(at + i * stride);
    if (delta) {
      acc = static_cast<int8_t>(acc + static_cast<int8_t>(v));
      (*out)[i] = acc / 128.0f;
    } else if (is_signed) {
      (*out)[i] = static_cast<int8_t>(v) / 128.0f;
    } else {
      (*out)[i] = (static_cast<int>(v) - 128) / 128.0f;
    }
  }
}

void ReadPcm16(const Bytes& b, size_t at, size_t count, bool is_signed,
               bool delta, std::vector<float>* out, size_t stride = 2) {
  out->resize(count);
  int16_t acc = 0;
  for (size_t i = 0; i < count; ++i) {
    uint16_t v = b.U16(at + i * stride);
    if (delta) {
      acc = static_cast<int16_t>(acc + static_cast<int16_t>(v));
      (*out)[i] = acc / 32768.0f;
    } else if (is_signed) {
      (*out)[i] = static_cast<int16_t>(v) / 32768.0f;
    } else {
      (*out)[i] = (static_cast<int>(v) - 32768) / 32768.0f;
    }
  }
}

// ---------------------------------------------------------------------------
// MOD/XM effects in IT terms.

void SetFx(TrackerCell& c, uint8_t fx, uint8_t param) {
  c.effect = fx;
  c.param = param;
}

void ConvertModEffect(int fx, uint8_t param, bool xm, TrackerCell& c) {
  const int x = param >> 4, y = param & 15;
  switch (fx) {
    case 0x0:
      if (param)
        SetFx(c, kFxArpeggio, param);
      break;
    case 0x1: SetFx(c, kFxPortaUp, param); break;
    case 0x2: SetFx(c, kFxPortaDown, param); break;
    case 0x3: SetFx(c, kFxTonePorta, param); break;
    case 0x4: SetFx(c, kFxVibrato, param); break;
    case 0x5: SetFx(c, kFxPortaVolume, x ? (x << 4) : y); break;
    case 0x6: SetFx(c, kFxVibratoVolume, x ? (x << 4) : y); break;
    case 0x7: SetFx(c, kFxTremolo, param); break;
    case 0x8: SetFx(c, kFxPan, param); break;
    case 0x9: SetFx(c, kFxOffset, param); break;
    case 0xA:
      if (param)
        SetFx(c, kFxVolumeSlide, x ? (x << 4) : y);
      break;
    case 0xB: SetFx(c, kFxJump, param); break;
    case 0xC:
      c.volume = static_cast<int8_t>(std::min<int>(param, 64));
      break;
    case 0xD: SetFx(c, kFxBreak, static_cast<uint8_t>(x * 10 + y)); break;
    case 0xE:
      switch (x) {
        case 0x1:
          if (y) SetFx(c, kFxPortaUp, 0xF0 | y);
          break;
        case 0x2:
          if (y) SetFx(c, kFxPortaDown, 0xF0 | y);
          break;
        case 0x3: SetFx(c, kFxSpecial, 0x10 | y); break;
        case 0x4: SetFx(c, kFxSpecial, 0x30 | y); break;
        case 0x5: SetFx(c, kFxSpecial, 0x20 | y); break;
        case 0x6: SetFx(c, kFxSpecial, 0xB0 | y); break;
        case 0x7: SetFx(c, kFxSpecial, 0x40 | y); break;
        case 0x8: SetFx(c, kFxSpecial, 0x80 | y); break;
        case 0x9:
          if (y) SetFx(c, kFxRetrigger, y);
          break;
        case 0xA:
          if (y) SetFx(c, kFxVolumeSlide, (y << 4) | 0xF);
          break;
        case 0xB:
          if (y) SetFx(c, kFxVolumeSlide, 0xF0 | y);
          break;
        case 0xC: SetFx(c, kFxSpecial, 0xC0 | y); break;
        case 0xD: SetFx(c, kFxSpecial, 0xD0 | y); break;
        case 0xE: SetFx(c, kFxSpecial, 0xE0 | y); break;
        default: break;
      }
      break;
    case 0xF:
      if (param == 0)
        break;
      SetFx(c, param < 0x20 ? kFxSpeed : kFxTempo, param);
      break;
    default:
      if (!xm)
        break;
      switch (fx) {
        case 16:  // G: global volume 0-64
          SetFx(c, kFxGlobalVolume,
                static_cast<uint8_t>(std::min<int>(param, 64) * 2));
          break;
        case 17: SetFx(c, kFxGlobalVolumeSlide, x ? (x << 4) : y); break;
        case 20: SetFx(c, kFxKeyOff, param); break;
        case 25: SetFx(c, kFxPanSlide, param); break;
        case 27: SetFx(c, kFxRetrigger, param); break;
        case 29: SetFx(c, kFxTremor, param); break;
        case 33:
          if (x == 1 && y) SetFx(c, kFxPortaUp, 0xE0 | y);
          if (x == 2 && y) SetFx(c, kFxPortaDown, 0xE0 | y);
          break;
        default: break;
      }
  }
}

// ---------------------------------------------------------------------------
// MOD

int ModChannels(const Bytes& b) {
  const std::string sig = std::string(
      reinterpret_cast<const char*>(b.d.data() + 1080), 4);
  if (sig == "M.K." || sig == "M!K!" || sig == "FLT4" || sig == "4CHN" ||
      sig == "M&K!" || sig == "N.T." || sig == "FEST" || sig == "LARD" ||
      sig == "NSMS")
    return 4;
  if (sig == "FLT8" || sig == "OCTA" || sig == "CD81")
    return 8;
  if (sig[1] == 'C' && sig[2] == 'H' && sig[3] == 'N' && sig[0] >= '1' &&
      sig[0] <= '9')
    return sig[0] - '0';
  if (sig[0] >= '0' && sig[0] <= '9' && sig[1] >= '0' && sig[1] <= '9' &&
      (sig.substr(2) == "CH" || sig.substr(2) == "CN"))
    return (sig[0] - '0') * 10 + (sig[1] - '0');
  if (sig == "TDZ1" || sig == "TDZ2" || sig == "TDZ3")
    return sig[3] - '0';
  return 0;
}

// An old Soundtracker MOD has 15 samples and no signature: it is taken for
// one only if its header reads as one throughout.
bool LooksLike15SampleMod(const Bytes& b) {
  if (b.d.size() < 600 + 1024)
    return false;
  uint32_t sample_bytes = 0;
  for (int i = 0; i < 15; ++i) {
    const size_t h = 20 + i * 30;
    // Names may carry control bytes, and junk after their terminator.
    for (int k = 0; k < 22 && b.U8(h + k) != 0; ++k)
      if (b.U8(h + k) > 126)
        return false;
    if (b.U8(h + 25) > 64 || b.B16(h + 22) > 32768)
      return false;
    sample_bytes += b.B16(h + 22) * 2u;
  }
  const int song_length = b.U8(470);
  if (song_length < 1 || song_length > 128 || sample_bytes == 0)
    return false;
  int patterns = 0;
  for (int i = 0; i < song_length; ++i) {
    if (b.U8(472 + i) > 63)
      return false;
    patterns = std::max(patterns, b.U8(472 + i) + 1);
  }
  const size_t need = 600 + patterns * 1024u;
  return b.d.size() >= need && b.d.size() <= 2 * (need + sample_bytes) + 4096;
}

absl::StatusOr<TrackerModule> LoadMod(const std::vector<uint8_t>& data) {
  Bytes b{data};
  TrackerModule m;
  m.format = TrackerFormat::kMod;
  const bool old = ModChannels(b) == 0 && LooksLike15SampleMod(b);
  m.channels = old ? 4 : ModChannels(b);
  if (m.channels <= 0 || m.channels > 32)
    return absl::InvalidArgumentError("Not a MOD file");
  const int sample_count = old ? 15 : 31;
  const size_t orders_at = 20 + sample_count * 30;
  m.title = b.Str(0, 20);
  m.amiga_limits = true;
  m.samples.resize(sample_count);
  for (int i = 0; i < sample_count; ++i) {
    const size_t h = 20 + i * 30;
    auto& s = m.samples[i];
    s.name = b.Str(h, 22);
    const int ft = old ? 0 : b.U8(h + 24) & 15;
    const int finetune = ft < 8 ? ft : ft - 16;
    s.c5_rate = 8363.0 * std::pow(2.0, finetune / 96.0);
    s.volume = std::min<int>(b.U8(h + 25), 64);
    // Soundtracker kept the loop start in bytes, ProTracker in words.
    s.loop_start = b.B16(h + 26) * (old ? 1u : 2u);
    const uint32_t loop_len = b.B16(h + 28) * 2u;
    s.loops = loop_len > 2;
    s.loop_end = s.loop_start + loop_len;
    s.pcm.resize(b.B16(h + 22) * 2u);
  }
  const int song_length = std::clamp<int>(b.U8(orders_at), 1, 128);
  m.restart_order = !old && b.U8(orders_at + 1) < song_length
                        ? b.U8(orders_at + 1)
                        : 0;
  size_t at = old ? 600 : 1084;
  const size_t pattern_bytes = 64u * m.channels * 4;
  // Patterns are counted over all 128 order slots; a file that stops short
  // of that but holds every pattern the song plays is read too.
  int patterns = 0;
  for (int i = 0; i < 128; ++i)
    patterns = std::max(patterns, b.U8(orders_at + 2 + i) + 1);
  if (!b.Has(at, pattern_bytes * patterns)) {
    patterns = 0;
    for (int i = 0; i < song_length; ++i)
      patterns = std::max(patterns, b.U8(orders_at + 2 + i) + 1);
  }
  for (int i = 0; i < song_length; ++i)
    m.orders.push_back(b.U8(orders_at + 2 + i));
  if (!b.Has(at, pattern_bytes * patterns))
    return absl::InvalidArgumentError("MOD file is cut short");
  for (int p = 0; p < patterns; ++p) {
    TrackerPattern pat;
    pat.rows = 64;
    pat.cells.resize(64 * m.channels);
    for (int r = 0; r < 64; ++r) {
      for (int ch = 0; ch < m.channels; ++ch) {
        const size_t c = at + (r * m.channels + ch) * 4;
        TrackerCell& cell = pat.cells[r * m.channels + ch];
        const int period = ((b.U8(c) & 0x0F) << 8) | b.U8(c + 1);
        cell.instrument = (b.U8(c) & 0xF0) | (b.U8(c + 2) >> 4);
        if (period > 0) {
          cell.note = static_cast<uint8_t>(std::clamp<long>(
              60 + std::lround(12.0 * std::log2(428.0 / period)), 0, 119));
        }
        ConvertModEffect(b.U8(c + 2) & 0x0F, b.U8(c + 3), false, cell);
      }
    }
    m.patterns.push_back(std::move(pat));
    at += pattern_bytes;
  }
  for (auto& s : m.samples) {
    const size_t n = s.pcm.size();
    const size_t avail = at < data.size() ? data.size() - at : 0;
    ReadPcm8(b, at, std::min(n, avail), true, false, &s.pcm);
    at += n;
    FixLoop(s);
  }
  m.channel_pan.resize(m.channels);
  m.channel_volume.assign(m.channels, 64);
  m.channel_muted.assign(m.channels, false);
  for (int ch = 0; ch < m.channels; ++ch) {
    const int k = ch & 3;
    m.channel_pan[ch] = (k == 0 || k == 3) ? 0 : 64;
  }
  return m;
}

// ---------------------------------------------------------------------------
// S3M

absl::StatusOr<TrackerModule> LoadS3m(const std::vector<uint8_t>& data) {
  Bytes b{data};
  if (!b.Tag(44, "SCRM"))
    return absl::InvalidArgumentError("Not an S3M file");
  TrackerModule m;
  m.format = TrackerFormat::kS3m;
  m.title = b.Str(0, 28);
  const int ordnum = b.U16(32), insnum = b.U16(34), patnum = b.U16(36);
  const int flags = b.U16(38);
  const int ffi = b.U16(42);
  m.amiga_limits = (flags & 0x10) != 0;
  m.global_volume = std::min<int>(b.U8(48), 64) * 2;
  m.initial_speed = b.U8(49) ? b.U8(49) : 6;
  m.initial_tempo = b.U8(50) >= 32 ? b.U8(50) : 125;
  m.mix_volume = b.U8(51) & 0x7F;
  const bool default_pans = b.U8(53) == 252;

  // Channels: settings < 16 are in use (0-7 left, 8-15 right).
  std::vector<int> map(32, -1);
  std::vector<int> settings;
  for (int i = 0; i < 32; ++i) {
    const int s = b.U8(64 + i);
    if (s < 16) {
      map[i] = static_cast<int>(settings.size());
      settings.push_back(i);
    }
  }
  m.channels = std::max<int>(1, static_cast<int>(settings.size()));
  m.channel_pan.assign(m.channels, 32);
  m.channel_volume.assign(m.channels, 64);
  m.channel_muted.assign(m.channels, false);
  const size_t ptrs = 96 + ordnum;
  const size_t pans = ptrs + insnum * 2 + patnum * 2;
  for (size_t k = 0; k < settings.size(); ++k) {
    const int i = settings[k];
    const int s = b.U8(64 + i);
    int pan = s < 8 ? 16 : 48;
    if (default_pans && (b.U8(pans + i) & 0x20))
      pan = (b.U8(pans + i) & 15) * 64 / 15;
    if (!(b.U8(51) & 0x80))
      pan = 32;  // mono song
    m.channel_pan[k] = pan;
  }
  for (int i = 0; i < ordnum; ++i) {
    const int o = b.U8(96 + i);
    if (o == 255)
      break;
    m.orders.push_back(o == 254 ? -1 : o);
  }

  m.samples.resize(insnum);
  for (int i = 0; i < insnum; ++i) {
    const size_t h = b.U16(ptrs + i * 2) * 16u;
    auto& s = m.samples[i];
    s.name = b.Str(h + 48, 28);
    if (b.U8(h) != 1)
      continue;  // empty slot or AdLib instrument
    const size_t memseg =
        ((b.U8(h + 13) << 16) | b.U16(h + 14)) * 16u;
    const uint32_t length = b.U32(h + 16);
    s.loop_start = b.U32(h + 20);
    s.loop_end = b.U32(h + 24);
    s.volume = std::min<int>(b.U8(h + 28), 64);
    const int sflags = b.U8(h + 31);
    s.loops = (sflags & 1) != 0;
    s.c5_rate = b.U32(h + 32) ? b.U32(h + 32) : 8363;
    const bool sixteen = (sflags & 4) != 0;
    const bool is_signed = ffi == 1;
    if (sixteen)
      ReadPcm16(b, memseg, length, is_signed, false, &s.pcm);
    else
      ReadPcm8(b, memseg, length, is_signed, false, &s.pcm);
    FixLoop(s);
  }

  for (int p = 0; p < patnum; ++p) {
    TrackerPattern pat;
    pat.rows = 64;
    pat.cells.resize(64 * m.channels);
    size_t at = b.U16(ptrs + insnum * 2 + p * 2) * 16u;
    if (at == 0) {
      m.patterns.push_back(std::move(pat));
      continue;
    }
    const size_t end = at + b.U16(at);
    at += 2;
    int row = 0;
    while (row < 64 && at < end && at < data.size()) {
      const int what = b.U8(at++);
      if (what == 0) {
        ++row;
        continue;
      }
      const int ch = map[what & 31];
      TrackerCell dummy;
      TrackerCell& c = ch >= 0 ? pat.cells[row * m.channels + ch] : dummy;
      if (what & 32) {
        const int note = b.U8(at), ins = b.U8(at + 1);
        at += 2;
        if (note == 254)
          c.note = TrackerCell::kNoteCut;
        else if (note < 0xF0)
          c.note = static_cast<uint8_t>(
              std::min(119, (note >> 4) * 12 + (note & 15) + 12));
        c.instrument = static_cast<uint8_t>(ins);
      }
      if (what & 64) {
        const int v = b.U8(at++);
        if (v <= 64)
          c.volume = static_cast<int8_t>(v);
        else if (v >= 128 && v <= 192)
          c.pan = static_cast<int8_t>(v - 128);
      }
      if (what & 128) {
        const int cmd = b.U8(at), info = b.U8(at + 1);
        at += 2;
        if (cmd >= 1 && cmd <= 26) {
          c.effect = static_cast<uint8_t>('A' + cmd - 1);
          c.param = static_cast<uint8_t>(info);
          if (c.effect == kFxPan)  // S3M pans 0-$80
            c.param = static_cast<uint8_t>(std::min(255, info * 2));
        }
      }
    }
    m.patterns.push_back(std::move(pat));
  }
  return m;
}

// ---------------------------------------------------------------------------
// XM

absl::StatusOr<TrackerModule> LoadXm(const std::vector<uint8_t>& data) {
  Bytes b{data};
  if (!b.Tag(0, "Extended Module:"))
    return absl::InvalidArgumentError("Not an XM file");
  TrackerModule m;
  m.format = TrackerFormat::kXm;
  m.uses_instruments = true;
  m.title = b.Str(17, 20);
  const size_t header_size = b.U32(60);
  const int song_length = b.U16(64);
  m.restart_order = b.U16(66);
  m.channels = std::clamp<int>(b.U16(68), 1, 64);
  const int patterns = b.U16(70);
  const int instruments = b.U16(72);
  m.linear_slides = (b.U16(74) & 1) != 0;
  m.initial_speed = b.U16(76) ? b.U16(76) : 6;
  m.initial_tempo = b.U16(78) ? b.U16(78) : 125;
  for (int i = 0; i < std::min(song_length, 256); ++i)
    m.orders.push_back(b.U8(80 + i));
  if (m.restart_order >= song_length)
    m.restart_order = 0;
  m.channel_pan.assign(m.channels, 32);
  m.channel_volume.assign(m.channels, 64);
  m.channel_muted.assign(m.channels, false);

  size_t at = 60 + header_size;
  for (int p = 0; p < patterns; ++p) {
    if (!b.Has(at, 9))
      return absl::InvalidArgumentError("XM pattern header cut short");
    const size_t hlen = b.U32(at);
    TrackerPattern pat;
    pat.rows = std::clamp<int>(b.U16(at + 5), 1, 256);
    const size_t packed = b.U16(at + 7);
    pat.cells.resize(pat.rows * m.channels);
    size_t q = at + hlen;
    const size_t end = q + packed;
    if (packed > 0) {
      for (int r = 0; r < pat.rows && q < end; ++r) {
        for (int ch = 0; ch < m.channels && q < end; ++ch) {
          int note = 0, ins = 0, vol = 0, fx = 0, prm = 0;
          const int first = b.U8(q++);
          if (first & 0x80) {
            if (first & 1) note = b.U8(q++);
            if (first & 2) ins = b.U8(q++);
            if (first & 4) vol = b.U8(q++);
            if (first & 8) fx = b.U8(q++);
            if (first & 16) prm = b.U8(q++);
          } else {
            note = first;
            ins = b.U8(q);
            vol = b.U8(q + 1);
            fx = b.U8(q + 2);
            prm = b.U8(q + 3);
            q += 4;
          }
          TrackerCell& c = pat.cells[r * m.channels + ch];
          if (note == 97)
            c.note = TrackerCell::kNoteOff;
          else if (note >= 1 && note <= 96)
            c.note = static_cast<uint8_t>(std::min(119, note + 11));
          c.instrument = static_cast<uint8_t>(ins);
          const int y = vol & 15;
          if (vol >= 0x10 && vol <= 0x50) {
            c.volume = static_cast<int8_t>(vol - 0x10);
          } else if (vol >= 0x60 && vol < 0x70) {
            c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>(y);
          } else if (vol >= 0x70 && vol < 0x80) {
            c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>(y << 4);
          } else if (vol >= 0x80 && vol < 0x90) {
            if (y) { c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>(0xF0 | y); }
          } else if (vol >= 0x90 && vol < 0xA0) {
            if (y) { c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>((y << 4) | 0xF); }
          } else if (vol >= 0xA0 && vol < 0xB0) {
            c.vol_effect = kFxVibrato; c.vol_param = static_cast<uint8_t>(y << 4);
          } else if (vol >= 0xB0 && vol < 0xC0) {
            c.vol_effect = kFxVibrato; c.vol_param = static_cast<uint8_t>(y);
          } else if (vol >= 0xC0 && vol < 0xD0) {
            c.pan = static_cast<int8_t>(y * 64 / 15);
          } else if (vol >= 0xF0) {
            c.vol_effect = kFxTonePorta; c.vol_param = static_cast<uint8_t>(y << 4);
          }
          ConvertModEffect(fx, static_cast<uint8_t>(prm), true, c);
        }
      }
    }
    m.patterns.push_back(std::move(pat));
    at = end;
  }

  for (int i = 0; i < instruments; ++i) {
    if (!b.Has(at, 29))
      break;
    const size_t isize = b.U32(at);
    TrackerInstrument ins;
    ins.name = b.Str(at + 4, 22);
    const int nsamples = b.U16(at + 27);
    std::vector<int> sample_index;
    if (nsamples > 0) {
      const size_t shsize = b.U32(at + 29);
      for (int k = 0; k < 96; ++k) {
        const int s = b.U8(at + 33 + k);
        ins.sample_for_note[std::min(119, k + 12)] =
            static_cast<int16_t>(s < nsamples
                                     ? static_cast<int>(m.samples.size()) + s
                                     : -1);
      }
      for (int k = 0; k < 12; ++k)
        ins.sample_for_note[k] = ins.sample_for_note[12];
      const int npoints = std::min<int>(b.U8(at + 225), 12);
      const int vtype = b.U8(at + 233);
      ins.volume_envelope.enabled = (vtype & 1) && npoints > 0;
      for (int k = 0; k < npoints; ++k) {
        ins.volume_envelope.points.push_back(
            {b.U16(at + 129 + k * 4), std::min<int>(b.U16(at + 131 + k * 4), 64)});
      }
      if (vtype & 2)
        ins.volume_envelope.sustain_point = b.U8(at + 227);
      if (vtype & 4) {
        ins.volume_envelope.loop_start = b.U8(at + 228);
        ins.volume_envelope.loop_end = b.U8(at + 229);
      }
      ins.fadeout = b.U16(at + 239) * 2;

      size_t sh = at + isize;
      std::vector<std::pair<TrackerSample, std::pair<uint32_t, bool>>> heads;
      for (int k = 0; k < nsamples; ++k) {
        const size_t h = sh + k * shsize;
        TrackerSample s;
        const uint32_t length = b.U32(h);
        s.loop_start = b.U32(h + 4);
        s.loop_end = s.loop_start + b.U32(h + 8);
        s.volume = std::min<int>(b.U8(h + 12), 64);
        const int finetune = b.S8(h + 13);
        const int type = b.U8(h + 14);
        s.pan = b.U8(h + 15) * 64 / 255;
        const int relnote = b.S8(h + 16);
        s.name = b.Str(h + 18, 22);
        s.loops = (type & 3) != 0;
        s.ping_pong = (type & 3) == 2;
        s.c5_rate = 8363.0 * std::pow(2.0, (relnote + finetune / 128.0) / 12.0);
        const bool sixteen = (type & 16) != 0;
        if (sixteen) {
          s.loop_start /= 2;
          s.loop_end /= 2;
        }
        heads.push_back({s, {length, sixteen}});
      }
      size_t sd = sh + nsamples * shsize;
      for (auto& [s, info] : heads) {
        const auto [length, sixteen] = info;
        if (sixteen)
          ReadPcm16(b, sd, length / 2, true, true, &s.pcm);
        else
          ReadPcm8(b, sd, length, true, true, &s.pcm);
        sd += length;
        FixLoop(s);
        m.samples.push_back(std::move(s));
      }
      at = sd;
    } else {
      at += isize;
    }
    m.instruments.push_back(std::move(ins));
  }
  return m;
}

// ---------------------------------------------------------------------------
// IT

void ConvertItVolume(int v, TrackerCell& c) {
  static constexpr uint8_t kPortaTable[10] = {0,  1,  4,  8,   16,
                                              32, 64, 96, 128, 255};
  if (v <= 64) {
    c.volume = static_cast<int8_t>(v);
  } else if (v <= 74) {
    if (v > 65) { c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>(((v - 65) << 4) | 0xF); }
  } else if (v <= 84) {
    if (v > 75) { c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>(0xF0 | (v - 75)); }
  } else if (v <= 94) {
    c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>((v - 85) << 4);
  } else if (v <= 104) {
    c.vol_effect = kFxVolumeSlide; c.vol_param = static_cast<uint8_t>(v - 95);
  } else if (v <= 114) {
    c.vol_effect = kFxPortaDown; c.vol_param = static_cast<uint8_t>((v - 105) * 4);
  } else if (v <= 124) {
    c.vol_effect = kFxPortaUp; c.vol_param = static_cast<uint8_t>((v - 115) * 4);
  } else if (v >= 128 && v <= 192) {
    c.pan = static_cast<int8_t>(v - 128);
  } else if (v >= 193 && v <= 202) {
    c.vol_effect = kFxTonePorta; c.vol_param = kPortaTable[v - 193];
  } else if (v >= 203 && v <= 212) {
    c.vol_effect = kFxVibrato; c.vol_param = static_cast<uint8_t>(v - 203);
  }
}

absl::StatusOr<TrackerModule> LoadIt(const std::vector<uint8_t>& data) {
  Bytes b{data};
  if (!b.Tag(0, "IMPM"))
    return absl::InvalidArgumentError("Not an IT file");
  TrackerModule m;
  m.format = TrackerFormat::kIt;
  m.title = b.Str(4, 26);
  const int ordnum = b.U16(32), insnum = b.U16(34), smpnum = b.U16(36),
            patnum = b.U16(38);
  const int cmwt = b.U16(42);
  const int flags = b.U16(44);
  m.uses_instruments = (flags & 4) != 0;
  m.linear_slides = (flags & 8) != 0;
  m.old_effects = (flags & 16) != 0;
  m.compat_gxx = (flags & 32) != 0;
  m.global_volume = std::min<int>(b.U8(48), 128);
  m.mix_volume = b.U8(49);
  m.initial_speed = b.U8(50) ? b.U8(50) : 6;
  m.initial_tempo = b.U8(51) >= 31 ? b.U8(51) : 125;
  for (int i = 0; i < ordnum; ++i) {
    const int o = b.U8(192 + i);
    if (o == 255)
      break;
    m.orders.push_back(o == 254 ? -1 : o);
  }
  const size_t ins_ptr = 192 + ordnum;
  const size_t smp_ptr = ins_ptr + insnum * 4;
  const size_t pat_ptr = smp_ptr + smpnum * 4;

  // Channels: the highest one any pattern uses.
  int max_channel = 0;
  std::vector<std::vector<std::array<int, 6>>> raw(patnum);  // row,ch,...
  std::vector<int> rows(patnum, 64);
  for (int p = 0; p < patnum; ++p) {
    const size_t at = b.U32(pat_ptr + p * 4);
    if (at == 0 || !b.Has(at, 8))
      continue;
    const size_t len = b.U16(at);
    rows[p] = std::clamp<int>(b.U16(at + 2), 1, 200);
    size_t q = at + 8;
    const size_t end = std::min(data.size(), q + len);
    std::array<int, 64> mask{}, last_note{}, last_ins{}, last_vol{},
        last_fx{}, last_prm{};
    last_note.fill(-1);
    last_vol.fill(-1);
    int row = 0;
    while (row < rows[p] && q < end) {
      const int cv = b.U8(q++);
      if (cv == 0) {
        ++row;
        continue;
      }
      const int ch = (cv - 1) & 63;
      if (cv & 128)
        mask[ch] = b.U8(q++);
      int note = -1, ins = 0, vol = -1, fx = 0, prm = 0;
      if (mask[ch] & 1) { note = last_note[ch] = b.U8(q++); }
      if (mask[ch] & 2) { ins = last_ins[ch] = b.U8(q++); }
      if (mask[ch] & 4) { vol = last_vol[ch] = b.U8(q++); }
      if (mask[ch] & 8) {
        fx = last_fx[ch] = b.U8(q);
        prm = last_prm[ch] = b.U8(q + 1);
        q += 2;
      }
      if (mask[ch] & 16) note = last_note[ch];
      if (mask[ch] & 32) ins = last_ins[ch];
      if (mask[ch] & 64) vol = last_vol[ch];
      if (mask[ch] & 128) { fx = last_fx[ch]; prm = last_prm[ch]; }
      max_channel = std::max(max_channel, ch + 1);
      raw[p].push_back({row, ch, note, ins, vol, (fx << 8) | prm});
    }
  }
  m.channels = std::max(1, max_channel);
  m.channel_pan.resize(m.channels);
  m.channel_volume.resize(m.channels);
  m.channel_muted.resize(m.channels);
  for (int ch = 0; ch < m.channels; ++ch) {
    const int pan = b.U8(64 + ch);
    m.channel_muted[ch] = (pan & 128) != 0;
    m.channel_pan[ch] = (pan & 127) <= 64 ? (pan & 127) : 32;
    m.channel_volume[ch] = std::min<int>(b.U8(128 + ch), 64);
  }
  for (int p = 0; p < patnum; ++p) {
    TrackerPattern pat;
    pat.rows = rows[p];
    pat.cells.resize(pat.rows * m.channels);
    for (const auto& e : raw[p]) {
      TrackerCell& c = pat.cells[e[0] * m.channels + e[1]];
      const int note = e[2];
      if (note >= 0 && note <= 119)
        c.note = static_cast<uint8_t>(note);
      else if (note == 255)
        c.note = TrackerCell::kNoteOff;
      else if (note == 254)
        c.note = TrackerCell::kNoteCut;
      else if (note >= 120 && note < 254)
        c.note = TrackerCell::kNoteFade;
      c.instrument = static_cast<uint8_t>(e[3]);
      if (e[4] >= 0)
        ConvertItVolume(e[4], c);
      const int fx = e[5] >> 8;
      if (fx >= 1 && fx <= 26) {
        c.effect = static_cast<uint8_t>('A' + fx - 1);
        c.param = static_cast<uint8_t>(e[5] & 0xFF);
      }
    }
    m.patterns.push_back(std::move(pat));
  }

  m.samples.resize(smpnum);
  for (int i = 0; i < smpnum; ++i) {
    const size_t h = b.U32(smp_ptr + i * 4);
    if (!b.Tag(h, "IMPS"))
      continue;
    auto& s = m.samples[i];
    s.name = b.Str(h + 20, 26);
    s.global_volume = std::min<int>(b.U8(h + 17), 64);
    const int flg = b.U8(h + 18);
    s.volume = std::min<int>(b.U8(h + 19), 64);
    const int cvt = b.U8(h + 46);
    const int dfp = b.U8(h + 47);
    if (dfp & 128)
      s.pan = std::min(dfp & 127, 64);
    const uint32_t length = b.U32(h + 48);
    s.loop_start = b.U32(h + 52);
    s.loop_end = b.U32(h + 56);
    s.c5_rate = b.U32(h + 60) ? b.U32(h + 60) : 8363;
    const size_t ptr = b.U32(h + 72);
    s.loops = (flg & 16) != 0;
    s.ping_pong = (flg & 64) != 0;
    // The sustain loop stands in when there is no normal loop.
    if (!s.loops && (flg & 32)) {
      s.loops = true;
      s.loop_start = b.U32(h + 64);
      s.loop_end = b.U32(h + 68);
      s.ping_pong = (flg & 128) != 0;
    }
    if (!(flg & 1) || length == 0)
      continue;
    const bool sixteen = (flg & 2) != 0;
    const bool is_signed = (cvt & 1) != 0;
    if (flg & 8) {
      const bool it215 = (cvt & 4) != 0 || cmwt >= 0x215;
      if (ptr < data.size()) {
        auto pcm = DecompressItSample(data.data() + ptr, data.size() - ptr,
                                      length, sixteen, it215);
        s.pcm.resize(pcm.size());
        const float scale = sixteen ? 32768.0f : 128.0f;
        for (size_t k = 0; k < pcm.size(); ++k)
          s.pcm[k] = pcm[k] / scale;
      }
    } else if (sixteen) {
      ReadPcm16(b, ptr, length, is_signed, (cvt & 4) != 0, &s.pcm);
    } else {
      ReadPcm8(b, ptr, length, is_signed, (cvt & 4) != 0, &s.pcm);
    }
    FixLoop(s);
  }

  if (m.uses_instruments) {
    for (int i = 0; i < insnum; ++i) {
      const size_t h = b.U32(ins_ptr + i * 4);
      TrackerInstrument ins;
      if (b.Tag(h, "IMPI")) {
        ins.name = b.Str(h + 0x20, 26);
        for (int k = 0; k < 120; ++k) {
          const int note = b.U8(h + 0x40 + k * 2);
          const int smp = b.U8(h + 0x41 + k * 2);
          ins.note_for_note[k] = static_cast<uint8_t>(std::min(note, 119));
          ins.sample_for_note[k] =
              static_cast<int16_t>(smp >= 1 && smp <= smpnum ? smp - 1 : -1);
        }
        if (cmwt >= 0x200) {
          ins.fadeout = b.U16(h + 0x14) * 64;
          ins.global_volume = std::min<int>(b.U8(h + 0x18), 128);
          if (!(b.U8(h + 0x19) & 128))
            ins.default_pan = std::min<int>(b.U8(h + 0x19), 64);
          const size_t env = h + 0x130;
          const int eflg = b.U8(env);
          const int num = std::min<int>(b.U8(env + 1), 25);
          ins.volume_envelope.enabled = (eflg & 1) && num > 0;
          if (eflg & 2) {
            ins.volume_envelope.loop_start = b.U8(env + 2);
            ins.volume_envelope.loop_end = b.U8(env + 3);
          }
          if (eflg & 4)
            ins.volume_envelope.sustain_point = b.U8(env + 4);
          for (int k = 0; k < num; ++k) {
            ins.volume_envelope.points.push_back(
                {b.U16(env + 7 + k * 3), std::min<int>(b.U8(env + 6 + k * 3), 64)});
          }
        } else {
          ins.fadeout = b.U16(h + 0x14) * 128;
        }
      }
      m.instruments.push_back(std::move(ins));
    }
  }
  return m;
}

// LSB-first bit reader for IT compressed samples.
struct BitReader {
  const uint8_t* p;
  size_t size;
  size_t pos = 0;
  int bit = 0;
  uint32_t Read(int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) {
      if (pos >= size)
        return v;
      v |= static_cast<uint32_t>((p[pos] >> bit) & 1) << i;
      if (++bit == 8) {
        bit = 0;
        ++pos;
      }
    }
    return v;
  }
};

}  // namespace

const char* TrackerFormatName(TrackerFormat format) {
  switch (format) {
    case TrackerFormat::kMod: return "MOD";
    case TrackerFormat::kS3m: return "S3M";
    case TrackerFormat::kXm: return "XM";
    case TrackerFormat::kIt: return "IT";
  }
  return "?";
}

std::vector<int16_t> DecompressItSample(const uint8_t* data, size_t size,
                                        size_t samples, bool sixteen_bit,
                                        bool it215) {
  std::vector<int16_t> out;
  out.reserve(samples);
  size_t pos = 0;
  const int top = sixteen_bit ? 17 : 9;
  const size_t block_samples = sixteen_bit ? 0x4000 : 0x8000;
  while (out.size() < samples && pos + 2 <= size) {
    const size_t clen = data[pos] | (data[pos + 1] << 8);
    pos += 2;
    BitReader br{data + pos, std::min(clen, size - pos)};
    pos += clen;
    const size_t want = std::min(block_samples, samples - out.size());
    int width = top;
    int32_t d1 = 0, d2 = 0;
    size_t got = 0;
    while (got < want) {
      if (br.pos >= br.size)
        break;
      uint32_t v = br.Read(width);
      if (width < 7) {
        if (v == (1u << (width - 1))) {
          const int nw = static_cast<int>(br.Read(sixteen_bit ? 4 : 3)) + 1;
          width = nw < width ? nw : nw + 1;
          continue;
        }
      } else if (width < top) {
        const uint32_t border =
            ((sixteen_bit ? 0xFFFFu : 0xFFu) >> (top - width)) -
            (sixteen_bit ? 8 : 4);
        if (v > border && v <= border + (sixteen_bit ? 16 : 8)) {
          const int nw = static_cast<int>(v - border);
          width = nw < width ? nw : nw + 1;
          continue;
        }
      } else if (width == top) {
        if (v & (sixteen_bit ? 0x10000u : 0x100u)) {
          width = static_cast<int>((v + 1) & 0xFF);
          continue;
        }
      } else {
        break;  // corrupt
      }
      int32_t value;
      const int bits = sixteen_bit ? 16 : 8;
      if (width < bits) {
        const int shift = 32 - width;
        value = static_cast<int32_t>(v << shift) >> shift;
      } else {
        value = sixteen_bit ? static_cast<int16_t>(v) : static_cast<int8_t>(v);
      }
      d1 += value;
      d2 += d1;
      const int32_t sample = it215 ? d2 : d1;
      out.push_back(sixteen_bit ? static_cast<int16_t>(sample)
                                : static_cast<int16_t>(static_cast<int8_t>(sample)));
      ++got;
    }
    while (got < want) {
      out.push_back(0);
      ++got;
    }
  }
  out.resize(samples, 0);
  return out;
}

absl::StatusOr<TrackerFormat> DetectTrackerFormat(
    const std::vector<uint8_t>& data) {
  Bytes b{data};
  if (b.Tag(0, "IMPM"))
    return TrackerFormat::kIt;
  if (b.Tag(0, "Extended Module:"))
    return TrackerFormat::kXm;
  if (b.Tag(44, "SCRM"))
    return TrackerFormat::kS3m;
  if (data.size() >= 1084 && ModChannels(b) > 0)
    return TrackerFormat::kMod;
  if (LooksLike15SampleMod(b))
    return TrackerFormat::kMod;
  return absl::InvalidArgumentError("Not a MOD, S3M, XM or IT module");
}

absl::StatusOr<TrackerModule> LoadTrackerModule(
    const std::vector<uint8_t>& data) {
  auto format = DetectTrackerFormat(data);
  if (!format.ok())
    return format.status();
  absl::StatusOr<TrackerModule> m;
  switch (*format) {
    case TrackerFormat::kMod: m = LoadMod(data); break;
    case TrackerFormat::kS3m: m = LoadS3m(data); break;
    case TrackerFormat::kXm: m = LoadXm(data); break;
    case TrackerFormat::kIt: m = LoadIt(data); break;
  }
  if (!m.ok())
    return m;
  // Orders that name a missing pattern are dropped.
  std::vector<int> orders;
  for (int o : m->orders) {
    if (o < 0 || o < static_cast<int>(m->patterns.size()))
      orders.push_back(o);
  }
  m->orders = std::move(orders);
  if (m->orders.empty())
    return absl::InvalidArgumentError("The module has no patterns to play");
  if (m->restart_order >= static_cast<int>(m->orders.size()))
    m->restart_order = 0;
  return m;
}

}  // namespace yaze::zelda3::music
