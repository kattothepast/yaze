#ifndef YAZE_ZELDA3_MUSIC_SONG_BANK_LAYOUT_H
#define YAZE_ZELDA3_MUSIC_SONG_BANK_LAYOUT_H

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/statusor.h"
#include "zelda3/music/spc_serializer.h"

namespace yaze {
class Rom;

namespace zelda3 {
namespace music {

/// Sorted, non-overlapping half-open ARAM ranges.
class AramRanges {
 public:
  void Add(uint32_t begin, uint32_t end);
  void Add(const AramRanges& other);
  void Subtract(const AramRanges& other);
  bool Contains(uint32_t address) const;
  uint32_t Total() const;
  const std::vector<std::pair<uint32_t, uint32_t>>& ranges() const {
    return ranges_;
  }

 private:
  std::vector<std::pair<uint32_t, uint32_t>> ranges_;
};

/**
 * @brief Where one song bank's data sits: its SPC upload blocks, its song
 * table, and the bytes each song uses.
 *
 * The bank is the chain of [length][ARAM address][data] blocks the game
 * uploads after the common blocks at $19:8000. Its first block loads to $D000
 * and starts with the song table.
 */
struct SongBankLayout {
  struct Block {
    uint16_t aram = 0;
    uint16_t length = 0;
    uint32_t data_pc = 0;  // ROM offset of the first data byte
  };

  uint32_t chain_pc = 0;
  std::vector<Block> blocks;         // this bank's blocks
  std::vector<Block> common_blocks;  // resident blocks loaded before it
  uint16_t table_aram = 0;
  std::vector<uint16_t> table;  // song table entries (song id - 1)

  // Bytes inside this bank's blocks used by the song at each table address.
  std::map<uint16_t, AramRanges> footprints;
  // Bytes inside the blocks that neither the table nor any song uses.
  AramRanges unreferenced;

  /// Read the layout of the bank whose chain starts at @p chain_pc. Its song
  /// table at @p table_aram has @p table_entries entries.
  static absl::StatusOr<SongBankLayout> Read(Rom& rom, uint32_t chain_pc,
                                             uint32_t common_chain_pc,
                                             uint16_t table_aram,
                                             uint8_t spc_bank,
                                             int table_entries);

  bool InBank(uint32_t aram) const;
  /// The resident (common) block holding @p aram, if any.
  std::optional<Block> CommonBlockFor(uint16_t aram) const;
  std::optional<uint32_t> PcFor(uint16_t aram) const;
  uint32_t Capacity() const;
};

/// What a bank save needs to place.
struct BankSaveRequest {
  // Song table index (song id - 1) and the song's new data.
  std::vector<std::pair<int, const SongImage*>> songs;
  // Table indices the editor loads as songs of their own. Any other entry
  // that pointed at a saved song's old address is an alias and follows it.
  std::vector<int> editor_indices;
  // Also use bytes that no song in the table points at. Off by default: a
  // patch may still use that data.
  bool reclaim_unreferenced = false;
};

/**
 * @brief Where a bank save's bytes go.
 *
 * Songs that are not being saved keep their bytes and addresses. New song
 * data goes into the bytes the replaced songs used (and that no remaining
 * song shares), so the upload blocks keep their size and place.
 */
struct BankWritePlan {
  bool fits = false;
  std::string error;
  std::vector<std::pair<uint32_t, std::vector<uint8_t>>> writes;  // ROM pc
  std::vector<uint16_t> table;           // new song table
  std::map<int, uint16_t> song_address;  // table index -> new address
  uint32_t capacity_bytes = 0;   // all bytes of the bank's blocks
  uint32_t used_bytes = 0;       // table + kept songs + new data
  uint32_t needed_bytes = 0;     // new data, after sharing identical pieces
  uint32_t available_bytes = 0;  // bytes the new data may use
};

BankWritePlan PlanBankWrite(const SongBankLayout& layout,
                            const BankSaveRequest& request);

}  // namespace music
}  // namespace zelda3
}  // namespace yaze

#endif  // YAZE_ZELDA3_MUSIC_SONG_BANK_LAYOUT_H
