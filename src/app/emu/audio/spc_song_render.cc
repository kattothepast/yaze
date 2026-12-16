#include "app/emu/audio/spc_song_render.h"

#include <cmath>
#include <cstdlib>

#include "absl/strings/str_format.h"
#include "app/emu/audio/apu.h"
#include "app/emu/memory/memory.h"

namespace yaze::emu {

namespace {

constexpr uint32_t kCommonChainPc = 0xC8000;
constexpr uint16_t kDriverEntry = 0x0800;
constexpr int kResetCycles = 32000;
constexpr int kSongStartCycles = 16000;
constexpr double kFrameRate = 60.0988;
constexpr int kSamplesPerFrame = 533;

absl::Status UploadChain(Apu& apu, std::span<const uint8_t> rom,
                         uint32_t pc) {
  int blocks = 0;
  while (pc + 4 <= rom.size()) {
    const uint16_t size = rom[pc] | (rom[pc + 1] << 8);
    const uint16_t aram = rom[pc + 2] | (rom[pc + 3] << 8);
    if (size == 0)
      return absl::OkStatus();
    if (pc + 4 + size > rom.size())
      return absl::OutOfRangeError(
          absl::StrFormat("SPC block at $%06X runs past the ROM", pc));
    apu.WriteDma(aram, rom.data() + pc + 4, size);
    pc += 4 + size;
    if (++blocks > 256)
      break;
  }
  return absl::DataLossError(
      absl::StrFormat("SPC chain at $%06X has no end", pc));
}

// The boot chain the game uploads first: the operands of its loader at PC
// $0902 (LDA #lo ... LDA #hi ... LDA #bank), so a ROM whose music was moved
// renders too.
uint32_t BootChainPc(std::span<const uint8_t> rom) {
  constexpr uint32_t lo = 0x0902;
  if (rom.size() > lo + 8 && rom[lo - 1] == 0xA9 && rom[lo + 3] == 0xA9 &&
      rom[lo + 7] == 0xA9) {
    const uint32_t bank = rom[lo + 8] & 0x7F;
    const uint32_t addr = rom[lo] | (rom[lo + 4] << 8);
    if (addr >= 0x8000)
      return bank * 0x8000 + (addr & 0x7FFF);
  }
  return kCommonChainPc;
}

}  // namespace

absl::StatusOr<RenderedAudio> RenderRomSong(std::span<const uint8_t> rom,
                                            uint32_t bank_chain_pc,
                                            uint8_t song_id, double seconds) {
  MemoryImpl memory;
  memory.Initialize(std::vector<uint8_t>(0x8000, 0));
  Apu apu(memory);
  apu.Init();
  apu.Reset();
  const uint32_t boot = BootChainPc(rom);
  if (auto s = UploadChain(apu, rom, boot); !s.ok())
    return s;
  apu.BootstrapDirect(kDriverEntry);
  apu.RunApuCycles(kResetCycles);
  if (bank_chain_pc != boot) {
    if (auto s = UploadChain(apu, rom, bank_chain_pc); !s.ok())
      return s;
  }
  // Port 0 picks the song. Port 1 is the ambient sound (1 is rain), so it
  // stays 0.
  apu.in_ports_[0] = song_id;
  apu.in_ports_[1] = 0x00;
  apu.RunApuCycles(kSongStartCycles);
  apu.dsp().ResetSampleBuffer();

  RenderedAudio out;
  const uint64_t cycles_per_frame =
      static_cast<uint64_t>(std::llround(32040.0 * 32.0 / kFrameRate));
  const int frames = static_cast<int>(seconds * kFrameRate);
  std::vector<int16_t> frame(kSamplesPerFrame * 2);
  out.stereo.reserve(static_cast<size_t>(frames) * frame.size());
  for (int f = 0; f < frames; ++f) {
    apu.RunApuCycles(cycles_per_frame);
    apu.dsp().NewFrame();
    apu.dsp().GetSamples(frame.data(), kSamplesPerFrame, false);
    out.stereo.insert(out.stereo.end(), frame.begin(), frame.end());
  }
  return out;
}

int PeakLevel(const RenderedAudio& audio) {
  int peak = 0;
  for (int16_t s : audio.stereo)
    peak = std::max(peak, std::abs(static_cast<int>(s)));
  return peak;
}

}  // namespace yaze::emu
