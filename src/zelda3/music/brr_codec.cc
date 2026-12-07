#include "zelda3/music/brr_codec.h"

#include <algorithm>
#include <cstdint>
#include <limits>

#include "absl/status/status.h"
#include "absl/strings/str_format.h"

namespace yaze {
namespace zelda3 {
namespace music {

namespace {

int Clamp16(int v) {
  return std::clamp(v, -0x8000, 0x7FFF);
}

// Decodes one residual exactly like the S-DSP. `old` and `older` are the
// previous two stored samples halved (15-bit history). Returns the stored
// (doubled, wrapped to int16) output sample.
int16_t DecodeSample(int nibble, int shift, int filter, int old, int older) {
  int s = nibble;
  if (shift <= 12) {
    s = (s << shift) >> 1;
  } else {
    s = (s >> 3) << 12;  // -2048 for negative residuals, 0 otherwise
  }
  switch (filter) {
    case 1:
      s += old + (-old >> 4);
      break;
    case 2:
      s += 2 * old + ((3 * -old) >> 5) - older + (older >> 4);
      break;
    case 3:
      s += 2 * old + ((13 * -old) >> 6) - older + ((3 * older) >> 4);
      break;
    default:
      break;
  }
  return static_cast<int16_t>(static_cast<uint16_t>(Clamp16(s)) << 1);
}

struct BlockChoice {
  int64_t error = std::numeric_limits<int64_t>::max();
  int shift = 0;
  int filter = 0;
  uint8_t nibbles[BrrCodec::kSamplesPerBlock] = {};
  int16_t last = 0;
  int16_t second_last = 0;
};

// Greedy per-sample search for one (shift, filter) pair: each residual is
// the nibble whose decoded output is closest to the source sample, given the
// history the decoder will actually have.
BlockChoice TryBlock(const int16_t* src, int shift, int filter, int16_t prev1,
                     int16_t prev2) {
  BlockChoice choice;
  choice.error = 0;
  choice.shift = shift;
  choice.filter = filter;
  int16_t p1 = prev1;
  int16_t p2 = prev2;
  for (int i = 0; i < BrrCodec::kSamplesPerBlock; ++i) {
    int best_nibble = 0;
    int16_t best_out = 0;
    int64_t best_err = std::numeric_limits<int64_t>::max();
    for (int n = -8; n <= 7; ++n) {
      const int16_t out = DecodeSample(n, shift, filter, p1 >> 1, p2 >> 1);
      const int64_t d = static_cast<int64_t>(out) - src[i];
      const int64_t err = d * d;
      if (err < best_err) {
        best_err = err;
        best_nibble = n;
        best_out = out;
      }
    }
    choice.error += best_err;
    choice.nibbles[i] = static_cast<uint8_t>(best_nibble & 0x0F);
    p2 = p1;
    p1 = best_out;
  }
  choice.last = p1;
  choice.second_last = p2;
  return choice;
}

}  // namespace

std::vector<int16_t> BrrCodec::Decode(const std::vector<uint8_t>& brr_data,
                                      int* loop_start) {
  if (loop_start)
    *loop_start = -1;
  std::vector<int16_t> pcm;
  int16_t p1 = 0;
  int16_t p2 = 0;
  for (size_t block = 0; block + kBlockBytes <= brr_data.size();
       block += kBlockBytes) {
    const uint8_t header = brr_data[block];
    const int shift = header >> 4;
    const int filter = (header >> 2) & 0x03;
    for (int i = 0; i < 8; ++i) {
      const uint8_t byte = brr_data[block + 1 + i];
      for (int half = 0; half < 2; ++half) {
        int nibble = half == 0 ? (byte >> 4) : (byte & 0x0F);
        if (nibble >= 8)
          nibble -= 16;
        const int16_t out = DecodeSample(nibble, shift, filter, p1 >> 1,
                                         p2 >> 1);
        pcm.push_back(out);
        p2 = p1;
        p1 = out;
      }
    }
    if (header & 0x01)
      break;  // END flag
  }
  return pcm;
}

absl::StatusOr<std::vector<uint8_t>> BrrCodec::EncodeChecked(
    const std::vector<int16_t>& pcm_data, const EncodeOptions& options) {
  if (pcm_data.empty()) {
    return absl::InvalidArgumentError("Cannot encode an empty sample");
  }
  if (options.loop_start >= 0) {
    if (options.loop_start % kSamplesPerBlock != 0) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Loop start %d is not a multiple of %d samples",
          options.loop_start, kSamplesPerBlock));
    }
    if (static_cast<size_t>(options.loop_start) >= pcm_data.size()) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Loop start %d is past the end of the sample (%zu samples)",
          options.loop_start, pcm_data.size()));
    }
  }

  std::vector<int16_t> padded = pcm_data;
  padded.resize(EncodedSize(pcm_data.size()) / kBlockBytes * kSamplesPerBlock,
                0);
  const size_t block_count = padded.size() / kSamplesPerBlock;
  const size_t loop_block =
      options.loop_start >= 0
          ? static_cast<size_t>(options.loop_start / kSamplesPerBlock)
          : block_count;

  std::vector<uint8_t> brr;
  brr.reserve(block_count * kBlockBytes);
  int16_t p1 = 0;
  int16_t p2 = 0;
  for (size_t b = 0; b < block_count; ++b) {
    const int16_t* src = padded.data() + b * kSamplesPerBlock;
    // The first block and the loop target start from history the encoder
    // cannot rely on, so they must not predict from it.
    const int max_filter = (b == 0 || b == loop_block) ? 0 : 3;
    BlockChoice best;
    for (int filter = 0; filter <= max_filter; ++filter) {
      for (int shift = 0; shift <= 12; ++shift) {
        BlockChoice c = TryBlock(src, shift, filter, p1, p2);
        if (c.error < best.error)
          best = c;
      }
    }
    uint8_t header = static_cast<uint8_t>((best.shift << 4) |
                                          (best.filter << 2));
    if (b + 1 == block_count) {
      header |= 0x01;  // END
      if (options.loop_start >= 0)
        header |= 0x02;  // LOOP
    }
    brr.push_back(header);
    for (int i = 0; i < kSamplesPerBlock; i += 2) {
      brr.push_back(static_cast<uint8_t>((best.nibbles[i] << 4) |
                                         best.nibbles[i + 1]));
    }
    p1 = best.last;
    p2 = best.second_last;
  }
  return brr;
}

std::vector<uint8_t> BrrCodec::Encode(const std::vector<int16_t>& pcm_data,
                                      int loop_start) {
  EncodeOptions options;
  options.loop_start = loop_start;
  auto result = EncodeChecked(pcm_data, options);
  return result.ok() ? std::move(*result) : std::vector<uint8_t>{};
}

}  // namespace music
}  // namespace zelda3
}  // namespace yaze
