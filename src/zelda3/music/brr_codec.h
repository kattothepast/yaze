#ifndef YAZE_ZELDA3_MUSIC_BRR_CODEC_H
#define YAZE_ZELDA3_MUSIC_BRR_CODEC_H

#include <cstdint>
#include <vector>

#include "absl/status/statusor.h"

namespace yaze {
namespace zelda3 {
namespace music {

/**
 * @brief SNES BRR (bit rate reduction) sample codec.
 *
 * Decoding is bit-exact with the S-DSP (and with yaze's emulator in
 * app/emu/audio/dsp.cc): each 9-byte block holds a header (range, filter,
 * loop, end) and sixteen 4-bit residuals; the predictor works on the
 * halved 15-bit history, results are clamped to 16 bits and stored doubled.
 *
 * The encoder predicts with the same model, so the samples it produces
 * decode on hardware exactly as they decode here.
 */
class BrrCodec {
 public:
  static constexpr int kBlockBytes = 9;
  static constexpr int kSamplesPerBlock = 16;

  struct EncodeOptions {
    // Sample index the loop restarts at, or -1 for a one-shot sample. Must
    // be a multiple of kSamplesPerBlock; the block that starts there uses
    // filter 0 so it decodes the same after a loop jump as on the first pass.
    int loop_start = -1;
  };

  /**
   * @brief Decode BRR data to 16-bit PCM, stopping after the END block.
   * @param loop_start Set to -1: the loop point lives in the sample
   *        directory, not in the BRR stream.
   */
  static std::vector<int16_t> Decode(const std::vector<uint8_t>& brr_data,
                                     int* loop_start = nullptr);

  /**
   * @brief Encode PCM to BRR. The input is padded with silence to a whole
   * number of blocks. A loop_start that is not block aligned is rejected.
   */
  static absl::StatusOr<std::vector<uint8_t>> EncodeChecked(
      const std::vector<int16_t>& pcm_data, const EncodeOptions& options);

  /// Legacy wrapper: returns an empty vector when EncodeChecked fails.
  static std::vector<uint8_t> Encode(const std::vector<int16_t>& pcm_data,
                                     int loop_start = -1);

  /// Number of BRR bytes needed for @p sample_count samples.
  static size_t EncodedSize(size_t sample_count) {
    return ((sample_count + kSamplesPerBlock - 1) / kSamplesPerBlock) *
           kBlockBytes;
  }
};

}  // namespace music
}  // namespace zelda3
}  // namespace yaze

#endif  // YAZE_ZELDA3_MUSIC_BRR_CODEC_H
