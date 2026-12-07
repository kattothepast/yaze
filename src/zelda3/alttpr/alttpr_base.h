#ifndef YAZE_ZELDA3_ALTTPR_ALTTPR_BASE_H
#define YAZE_ZELDA3_ALTTPR_ALTTPR_BASE_H

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "rom/futaba_patch.h"

/**
 * @file alttpr_base.h
 * @brief Support for the ALTTPR (randomizer) base ROM.
 *
 * The base ROM is a 2 MiB FastROM build of the Japanese 1.0 release. yaze's
 * editors use US addresses, so editing works on a "view": a copy of the base
 * whose fixed-address tables are moved to their US positions. Data that is
 * reached through pointers (terrain streams, graphics, music) stays where the
 * JP pointers say. Edits never go back through the view byte for byte;
 * exporters read the edited model and write JP-layout data, so the result
 * can be applied to the base as a patch.
 */
namespace yaze::zelda3::alttpr {

constexpr size_t kBaseRomSize = 0x200000;

struct Detection {
  bool is_base = false;
  // Why the ROM is or is not treated as an ALTTPR base.
  std::string detail;
};

/// Whether @p rom looks like an ALTTPR base: a 2 MiB FastROM LoROM image of
/// the JP 1.0 release whose overworld streams use FastROM pointers.
Detection DetectBaseRom(std::span<const uint8_t> rom);

/// One run of bytes the view moves: US PC <- JP PC.
struct ViewRun {
  uint32_t us_pc;
  uint32_t jp_pc;
  uint32_t length;
};
std::span<const ViewRun> ViewRuns();

/// The US-layout view of a JP 1.0 based ROM (same size). Bytes not covered
/// by ViewRuns() keep their position. The header's region byte is set to US
/// so the editors use their US constants. Data the editors would refuse and
/// that exports never write (sprite lists the base moved) is hidden in the
/// view; @p notes, if given, says what.
std::vector<uint8_t> BuildUsView(std::span<const uint8_t> jp_rom,
                                 std::vector<std::string>* notes = nullptr);

/// JP 1.0 overworld terrain layout (PC offsets).
namespace jp {
constexpr uint32_t kMap16Pc = 0x78000;
constexpr int kMap16Count = 3742;
// Free bytes after the table ($0F:F4F0, $290 bytes) hold more definitions.
constexpr int kMap16Capacity = (0x7F780 - 0x78000) / 8;
constexpr std::array<uint32_t, 4> kMap32Pc = {0x18000, 0x1B3C0, 0x20000,
                                              0x233C0};
constexpr int kMap32Count = 0x33C0 / 6 * 4;  // 8832
// ParseMap32Definition ($02:F3F5) reads each table with six LDA.l
// instructions (opcode $BF) at these offsets from the table's first one.
constexpr std::array<uint32_t, 4> kMap32LoadCode = {0x1740F, 0x1744F,
                                                    0x1748F, 0x174CF};
constexpr std::array<uint32_t, 6> kMap32LoadOffsets = {0, 7, 14, 21, 28, 46};
// Relocated tables: banks $3A and $3B, two tables of $3FFC bytes each.
constexpr std::array<uint32_t, 4> kExpandedMap32Pc = {0x1D0000, 0x1D4000,
                                                      0x1D8000, 0x1DC000};
constexpr int kExpandedMap32Count = 0x3FFC / 6 * 4;  // 10920
constexpr uint32_t kMapPointersHigh = 0x176B1;
constexpr uint32_t kMapPointersLow = 0x17891;
constexpr int kMapCount = 160;
}  // namespace jp

/// Bank $3A, which the base reserves "for downstream use"; the default home
/// for terrain streams that outgrow their old space.
constexpr uint32_t kDownstreamBankPc = 0x1D0000;
constexpr uint32_t kDownstreamBankEnd = 0x1D8000;

/// Bytes the base ROM writes inside the regions the exporters may change:
/// the FastROM bank bytes of the terrain pointers and map32 loads, the end of
/// bank $0B, and a few SPC bytes (song 15's table entry, SFX patches). A
/// patch must not change them, except RewritableLongAddresses() rewritten as
/// FastROM addresses.
const rom::PcRanges& BaseRomFootprint();

/// The pointer tables, whose bank bytes the base turns into FastROM banks.
const rom::PcRanges& TerrainPointerTables();

/// Long addresses an export may rewrite, provided they stay FastROM: the
/// terrain stream pointers and the operands of the map32 loads. Each entry
/// is the PC of the address's low byte.
const std::vector<uint32_t>& RewritableLongAddresses();

}  // namespace yaze::zelda3::alttpr

#endif  // YAZE_ZELDA3_ALTTPR_ALTTPR_BASE_H
