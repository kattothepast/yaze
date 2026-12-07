#ifndef YAZE_ROM_FUTABA_PATCH_H
#define YAZE_ROM_FUTABA_PATCH_H

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/statusor.h"

namespace yaze::rom {

/// A run of bytes to write at a PC (headerless LoROM) offset.
struct PatchRun {
  uint32_t pc = 0;
  std::vector<uint8_t> bytes;
};

/// Half-open PC ranges, e.g. bytes another patch owns.
using PcRanges = std::vector<std::pair<uint32_t, uint32_t>>;

/**
 * @brief Changed bytes between two ROM images of the same size, as runs.
 *
 * Runs separated by at most @p merge_gap unchanged bytes are joined (the
 * unchanged bytes are written with their current value), except across a byte
 * in @p keep_out, so a patch never touches bytes it does not need to.
 */
absl::StatusOr<std::vector<PatchRun>> DiffToRuns(
    const std::vector<uint8_t>& base, const std::vector<uint8_t>& edited,
    const PcRanges& keep_out = {}, uint32_t merge_gap = 3);

/// One write that lands on protected bytes.
struct PatchConflict {
  uint32_t pc_begin = 0;
  uint32_t pc_end = 0;
};

/// Writes in @p runs that overlap @p protected_ranges, merged per range.
std::vector<PatchConflict> FindConflicts(const std::vector<PatchRun>& runs,
                                         const PcRanges& protected_ranges);

struct FutabaPatchOptions {
  // Bank style for addresses: FastROM ($80-$FF) like the ALTTPR baserom, or
  // SlowROM ($00-$7F).
  bool fastrom = true;
  int bytes_per_line = 16;
  // Comment lines written at the top (without the leading ';').
  std::vector<std::string> header;
  // Optional description per run, written above its org (same order).
  std::vector<std::string> run_comments;
};

/// LoROM SNES address of a PC offset.
uint32_t LoRomAddress(uint32_t pc, bool fastrom);

/**
 * @brief Futaba source that writes @p runs: `org $BBAAAA` then `db` lines,
 * wrapped in pushpc/pullpc so it can be incsrc'd anywhere.
 */
std::string WriteFutabaPatch(const std::vector<PatchRun>& runs,
                             const FutabaPatchOptions& options);

/**
 * @brief A Futaba project file that applies @p asm_file to @p base_rom and
 * writes @p output_rom (`futaba build -1 <file>`).
 */
std::string WriteFutabaProject(const std::string& asm_file,
                               const std::string& base_rom,
                               const std::string& output_rom);

}  // namespace yaze::rom

#endif  // YAZE_ROM_FUTABA_PATCH_H
