#include "zelda3/music/wav_io.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>

#include "absl/status/status.h"
#include "absl/strings/str_format.h"

namespace yaze {
namespace zelda3 {
namespace music {

namespace {

constexpr uint16_t kFormatPcm = 0x0001;
constexpr uint16_t kFormatFloat = 0x0003;
constexpr uint16_t kFormatExtensible = 0xFFFE;
constexpr double kPi = 3.14159265358979323846;

uint16_t Le16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
uint32_t Le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

void Put16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(v & 0xFF);
  out.push_back(v >> 8);
}
void Put32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i)
    out.push_back((v >> (8 * i)) & 0xFF);
}

double Sinc(double x) {
  if (std::abs(x) < 1e-9)
    return 1.0;
  return std::sin(kPi * x) / (kPi * x);
}

// Kaiser window via the zeroth-order modified Bessel function.
double BesselI0(double x) {
  double sum = 1.0, term = 1.0;
  for (int k = 1; k < 32; ++k) {
    term *= (x / (2.0 * k)) * (x / (2.0 * k));
    sum += term;
  }
  return sum;
}

}  // namespace

absl::StatusOr<WavAudio> ParseWav(const std::vector<uint8_t>& bytes) {
  if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) != 0 ||
      std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) {
    return absl::InvalidArgumentError("Not a RIFF/WAVE file");
  }

  uint16_t format = 0, channels = 0, bits = 0, block_align = 0;
  uint32_t rate = 0;
  const uint8_t* data = nullptr;
  size_t data_size = 0;
  std::optional<std::pair<uint32_t, uint32_t>> loop;

  size_t pos = 12;
  while (pos + 8 <= bytes.size()) {
    const uint8_t* chunk = bytes.data() + pos;
    const uint32_t size = Le32(chunk + 4);
    const size_t body = pos + 8;
    const size_t avail = std::min<size_t>(size, bytes.size() - body);
    if (std::memcmp(chunk, "fmt ", 4) == 0) {
      if (avail < 16)
        return absl::InvalidArgumentError("WAV fmt chunk is truncated");
      const uint8_t* f = bytes.data() + body;
      format = Le16(f);
      channels = Le16(f + 2);
      rate = Le32(f + 4);
      block_align = Le16(f + 12);
      bits = Le16(f + 14);
      if (format == kFormatExtensible) {
        if (avail < 26)
          return absl::InvalidArgumentError(
              "WAV extensible fmt chunk is truncated");
        format = Le16(f + 24);  // first two bytes of the subformat GUID
      }
    } else if (std::memcmp(chunk, "data", 4) == 0) {
      data = bytes.data() + body;
      data_size = avail;
    } else if (std::memcmp(chunk, "smpl", 4) == 0 && avail >= 36) {
      const uint8_t* s = bytes.data() + body;
      const uint32_t loops = Le32(s + 28);
      if (loops > 0 && avail >= 36 + 24) {
        // Loop record: id, type, start, end, fraction, play count.
        loop = std::make_pair(Le32(s + 36 + 8), Le32(s + 36 + 12));
      }
    }
    pos = body + size + (size & 1);  // chunks are word aligned
  }

  if (format == 0)
    return absl::InvalidArgumentError("WAV file has no fmt chunk");
  if (data == nullptr)
    return absl::InvalidArgumentError("WAV file has no data chunk");
  if (channels == 0 || rate == 0)
    return absl::InvalidArgumentError("WAV file has no channels or rate");
  const bool is_float = format == kFormatFloat;
  if (format != kFormatPcm && !is_float) {
    return absl::UnimplementedError(absl::StrFormat(
        "WAV format 0x%04X is compressed; export as PCM or float", format));
  }
  if ((is_float && bits != 32 && bits != 64) ||
      (!is_float && bits != 8 && bits != 16 && bits != 24 && bits != 32)) {
    return absl::UnimplementedError(
        absl::StrFormat("Unsupported WAV sample size: %d bits", bits));
  }
  const int bytes_per_sample = bits / 8;
  if (block_align < channels * bytes_per_sample) {
    return absl::InvalidArgumentError("WAV block alignment is invalid");
  }

  WavAudio out;
  out.sample_rate = static_cast<int>(rate);
  out.channels = channels;
  const size_t frames = data_size / block_align;
  out.samples.reserve(frames);
  for (size_t i = 0; i < frames; ++i) {
    double mix = 0.0;
    for (int c = 0; c < channels; ++c) {
      const uint8_t* p = data + i * block_align + c * bytes_per_sample;
      double v = 0.0;
      if (is_float) {
        if (bits == 32) {
          float f;
          std::memcpy(&f, p, 4);
          v = f;
        } else {
          double d;
          std::memcpy(&d, p, 8);
          v = d;
        }
      } else {
        switch (bits) {
          case 8:
            v = (static_cast<int>(p[0]) - 128) / 128.0;
            break;
          case 16:
            v = static_cast<int16_t>(Le16(p)) / 32768.0;
            break;
          case 24: {
            int32_t s = p[0] | (p[1] << 8) | (p[2] << 16);
            if (s & 0x800000)
              s -= 0x1000000;
            v = s / 8388608.0;
            break;
          }
          case 32:
            v = static_cast<int32_t>(Le32(p)) / 2147483648.0;
            break;
        }
      }
      mix += v;
    }
    out.samples.push_back(static_cast<float>(mix / channels));
  }
  if (out.samples.empty())
    return absl::InvalidArgumentError("WAV file contains no samples");
  if (loop && (loop->first > loop->second || loop->second >= frames)) {
    loop.reset();  // ignore loop markers that do not fit the audio
  }
  out.loop = loop;
  return out;
}

absl::StatusOr<WavAudio> ReadWavFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return absl::NotFoundError("Could not open WAV file: " + path);
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
  return ParseWav(bytes);
}

std::vector<uint8_t> EncodeWav16(const std::vector<int16_t>& samples,
                                 int sample_rate) {
  std::vector<uint8_t> out;
  const uint32_t data_bytes = static_cast<uint32_t>(samples.size() * 2);
  out.insert(out.end(), {'R', 'I', 'F', 'F'});
  Put32(out, 36 + data_bytes);
  out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  Put32(out, 16);
  Put16(out, kFormatPcm);
  Put16(out, 1);
  Put32(out, static_cast<uint32_t>(sample_rate));
  Put32(out, static_cast<uint32_t>(sample_rate) * 2);
  Put16(out, 2);
  Put16(out, 16);
  out.insert(out.end(), {'d', 'a', 't', 'a'});
  Put32(out, data_bytes);
  for (int16_t s : samples)
    Put16(out, static_cast<uint16_t>(s));
  return out;
}

std::vector<float> Resample(const std::vector<float>& input, double ratio) {
  if (input.empty() || ratio <= 0.0)
    return {};
  if (std::abs(ratio - 1.0) < 1e-12)
    return input;
  const size_t out_len =
      std::max<size_t>(1, static_cast<size_t>(std::llround(input.size() *
                                                           ratio)));
  // Cutoff relative to the input Nyquist; lower it when downsampling.
  const double cutoff = std::min(1.0, ratio) * 0.95;
  constexpr int kHalfTaps = 24;
  constexpr double kBeta = 8.0;
  const double half_width = kHalfTaps / cutoff;
  const double i0_beta = BesselI0(kBeta);
  std::vector<float> out(out_len);
  for (size_t n = 0; n < out_len; ++n) {
    const double center = n / ratio;
    const long first = static_cast<long>(std::ceil(center - half_width));
    const long last = static_cast<long>(std::floor(center + half_width));
    double acc = 0.0, weight = 0.0;
    for (long k = first; k <= last; ++k) {
      const double x = k - center;
      const double r = x / half_width;
      if (r <= -1.0 || r >= 1.0)
        continue;
      const double w = cutoff * Sinc(cutoff * x) *
                       BesselI0(kBeta * std::sqrt(1.0 - r * r)) / i0_beta;
      if (k < 0 || k >= static_cast<long>(input.size()))
        continue;
      weight += w;
      acc += w * input[k];
    }
    // Normalize by the in-range tap sum so DC passes at unity gain, also
    // near the edges.
    out[n] = static_cast<float>(weight != 0.0 ? acc / weight : 0.0);
  }
  return out;
}

std::vector<int16_t> FloatToPcm16(const std::vector<float>& samples,
                                  float gain) {
  std::vector<int16_t> out;
  out.reserve(samples.size());
  for (float s : samples) {
    const long v = std::lround(static_cast<double>(s) * gain * 32767.0);
    out.push_back(static_cast<int16_t>(std::clamp(v, -32768L, 32767L)));
  }
  return out;
}

}  // namespace music
}  // namespace zelda3
}  // namespace yaze
