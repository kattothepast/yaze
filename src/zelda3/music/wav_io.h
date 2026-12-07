#ifndef YAZE_ZELDA3_MUSIC_WAV_IO_H
#define YAZE_ZELDA3_MUSIC_WAV_IO_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/statusor.h"

namespace yaze {
namespace zelda3 {
namespace music {

/// Decoded RIFF/WAVE audio, mixed down to mono.
struct WavAudio {
  int sample_rate = 0;
  int channels = 0;           // channel count in the file (before mixdown)
  std::vector<float> samples;  // mono, nominally in [-1, 1]
  // First loop of a `smpl` chunk, in sample frames: [start, end] inclusive.
  std::optional<std::pair<uint32_t, uint32_t>> loop;
};

/**
 * @brief Parse a WAV file image.
 *
 * Supports integer PCM (8/16/24/32-bit), IEEE float (32/64-bit) and
 * WAVE_FORMAT_EXTENSIBLE wrapping either. Compressed formats are rejected.
 */
absl::StatusOr<WavAudio> ParseWav(const std::vector<uint8_t>& bytes);
absl::StatusOr<WavAudio> ReadWavFile(const std::string& path);

/// Encode mono 16-bit PCM as a WAV file image.
std::vector<uint8_t> EncodeWav16(const std::vector<int16_t>& samples,
                                 int sample_rate);

/**
 * @brief Band-limited resampling (windowed sinc).
 *
 * Produces round(input.size() * ratio) samples where ratio = output rate /
 * input rate. When downsampling the filter cutoff follows the output rate.
 */
std::vector<float> Resample(const std::vector<float>& input, double ratio);

/// Convert [-1, 1] floats to 16-bit PCM with clamping.
std::vector<int16_t> FloatToPcm16(const std::vector<float>& samples,
                                  float gain = 1.0f);

}  // namespace music
}  // namespace zelda3
}  // namespace yaze

#endif  // YAZE_ZELDA3_MUSIC_WAV_IO_H
