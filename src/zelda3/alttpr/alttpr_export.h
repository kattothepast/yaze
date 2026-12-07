#ifndef YAZE_ZELDA3_ALTTPR_ALTTPR_EXPORT_H
#define YAZE_ZELDA3_ALTTPR_ALTTPR_EXPORT_H

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "app/gfx/types/snes_tile.h"
#include "rom/futaba_patch.h"
#include "rom/write_fence.h"
#include "zelda3/overworld/overworld_map.h"

namespace yaze::zelda3::alttpr {

/// One overworld screen as the JP base stores it: 16x16 map32 ids.
using Map32Page = std::array<uint16_t, 256>;

/// The terrain of a JP 1.0 based ROM.
struct JpTerrain {
  // Where ParseMap32Definition reads the four map32 tables, and how many
  // definitions they hold (the vanilla tables, or relocated ones).
  std::array<uint32_t, 4> map32_pc{};
  bool map32_expanded = false;
  // Map32 definitions: tile16 ids for top-left, top-right, bottom-left and
  // bottom-right.
  std::vector<std::array<uint16_t, 4>> map32;
  std::vector<Map32Page> pages;  // jp::kMapCount screens
  // Tile16 definitions as stored (four tile words each), up to the free
  // space after the table (jp::kMap16Capacity).
  std::vector<std::array<uint16_t, 4>> map16;
};

absl::StatusOr<JpTerrain> ReadJpTerrain(std::span<const uint8_t> rom);

/// The tile16 grid of every screen (light, dark and special world), as the
/// overworld editor holds it: [x][y], 512 tiles a side per world.
OverworldMapTiles TerrainTiles(const JpTerrain& terrain);

enum class Map32Expansion {
  kWhenNeeded,  // relocate the tables only if new blocks do not fit
  kNever,
  kAlways,
};

struct TerrainExportOptions {
  // The vanilla map32 tables are full (6 free definitions). Relocating them
  // to banks $3A/$3B (jp::kExpandedMap32Pc) makes room for 2088 more and
  // frees their old space in banks $03/$04 for streams.
  Map32Expansion map32_expansion = Map32Expansion::kWhenNeeded;
  // Where streams that no longer fit their old space may go, after the
  // base's free bytes in banks $0B/$0C. They must be blank ($00 or $FF) in
  // the base. Regions the relocated map32 tables need are skipped.
  std::vector<rom::WriteRange> extra_stream_regions = {
      {0x1D0000, 0x1D8000, "bank $3A (reserved for downstream use)"}};
};

struct TerrainExportReport {
  std::vector<int> changed_screens;
  int changed_tile16 = 0;
  int changed_map32 = 0;    // definitions rewritten
  int moved_streams = 0;    // streams placed somewhere new
  bool map32_expanded = false;  // the tables were relocated by this export
};

/**
 * @brief Writes edited terrain into a copy of the JP base @p base.
 *
 * @p tiles is the edited tile16 grid; @p tile16 the edited tile16
 * definitions (only the first jp::kMap16Capacity are used). Map32 ids that
 * still describe a screen's 2x2 blocks are kept; new blocks reuse ids no
 * screen uses any more. Unchanged screens keep their streams and pointers;
 * a changed stream is written in place when nothing else uses its bytes,
 * otherwise into free space (see TerrainExportOptions).
 */
absl::StatusOr<std::vector<uint8_t>> ExportTerrain(
    std::span<const uint8_t> base, const OverworldMapTiles& tiles,
    std::span<const gfx::Tile16> tile16, const TerrainExportOptions& options,
    TerrainExportReport* report = nullptr);

/// The SPC upload chains: music edits are written there unchanged, since
/// they sit at the same place in the view and in the base.
const rom::PcRanges& MusicRegions();

/// Copies @p view's bytes inside MusicRegions() into @p out where they
/// differ from @p view_before (the view as loaded). Returns the bytes copied.
size_t ExportMusic(std::span<const uint8_t> view_before,
                   std::span<const uint8_t> view, std::vector<uint8_t>& out);

struct PatchExport {
  std::vector<rom::PatchRun> runs;
  std::string futaba;  // the patch source
  size_t changed_bytes = 0;
};

/**
 * @brief The Futaba patch that turns @p base into @p edited.
 *
 * Fails, listing the addresses, when a change would touch bytes the base
 * itself writes (BaseRomFootprint()), other than terrain pointers rewritten
 * as FastROM addresses.
 */
absl::StatusOr<PatchExport> MakeBasePatch(std::span<const uint8_t> base,
                                          std::span<const uint8_t> edited,
                                          const std::vector<std::string>& header);

}  // namespace yaze::zelda3::alttpr

#endif  // YAZE_ZELDA3_ALTTPR_ALTTPR_EXPORT_H
