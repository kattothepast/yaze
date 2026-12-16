#ifndef YAZE_APP_EMU_AUDIO_SPC_SONG_RENDER_H
#define YAZE_APP_EMU_AUDIO_SPC_SONG_RENDER_H

#include <cstdint>
#include <span>
#include <vector>

#include "absl/status/statusor.h"

namespace yaze::emu {

/// Interleaved 16-bit stereo at the S-DSP's rate.
struct RenderedAudio {
  std::vector<int16_t> stereo;
  int sample_rate = 32040;
};

/**
 * @brief Plays an ALTTP song offline and records it.
 *
 * Uploads the ROM's common SPC chain (engine, samples, instruments) and the
 * song bank's chain at @p bank_chain_pc, starts the driver, requests
 * @p song_id (the game's 1-based song number) and records @p seconds.
 */
absl::StatusOr<RenderedAudio> RenderRomSong(std::span<const uint8_t> rom,
                                            uint32_t bank_chain_pc,
                                            uint8_t song_id, double seconds);

/// Peak absolute sample value, to tell silence from sound.
int PeakLevel(const RenderedAudio& audio);

}  // namespace yaze::emu

#endif  // YAZE_APP_EMU_AUDIO_SPC_SONG_RENDER_H
