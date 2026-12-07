#ifndef YAZE_ZELDA3_MUSIC_SPC_PARSER_H
#define YAZE_ZELDA3_MUSIC_SPC_PARSER_H

#include <cstdint>
#include <vector>

#include "absl/status/statusor.h"
#include "rom/rom.h"
#include "zelda3/music/brr_codec.h"
#include "zelda3/music/song_data.h"
#include "zelda3/music/spc_serializer.h"

namespace yaze {
namespace zelda3 {
namespace music {

// ROM offsets for sound bank block headers (from usdasm disassembly)
// Each bank has a block header: [size:2][aram_addr:2][data:size]
//
// Banks 0, 1, 3 are contiguous starting at $19:8000 (PC 0xC8000)
// Bank 2 (dungeon) is separate at $1B:8000 (PC 0xD8000)
//
// Song table blocks (loading to ARAM $D000):
// - Overworld: $1A:9EF5 (PC 0xD1EF5)
// - Dungeon:   $1B:8000 (PC 0xD8000)
// - Credits:   $1A:D380 (PC 0xD5380)
constexpr uint32_t kSoundBankOffsets[] = {
    0xC8000,  // Bank 0 (common) - start of contiguous region
    0xD1EF5,  // Bank 1 (overworld) - song table block
    0xD8000,  // Bank 2 (dungeon) - separate region
    0xD5380   // Bank 3 (credits) - song table block
};

/**
 * @brief Parser for N-SPC music data from ROM.
 *
 * This class provides a clean interface for parsing the game's music format,
 * which consists of:
 * - Song tables with pointers to segment data
 * - Segments with 8 track pointers
 * - Tracks with note/command sequences
 *
 * The implementation is a modernized version of Hyrule Magic's tracker logic.
 */
class SpcParser {
 public:
  static constexpr int kMaxPatternTicks = 50000;

  /**
   * @brief Context for parsing operations.
   */
  struct ParseContext {
    Rom* rom = nullptr;
    uint8_t current_bank = 0;
    uint32_t bank_offset = 0;

    // Parsing state
    std::vector<uint16_t> visited_addresses;  // Prevent infinite loops
    int max_parse_depth = 100;
    int current_depth = 0;

    // Channel note state. N-SPC keeps the duration and velocity set by the
    // last prefix across subroutine calls and returns, so it carries over.
    uint8_t duration = 0;
    uint8_t velocity = 0;
  };

  // =========================================================================
  // Song Parsing
  // =========================================================================

  /**
   * @brief Parse a complete song from ROM.
   * @param rom The ROM to parse from.
   * @param address The song table address (SPC address space).
   * @param bank The sound bank (0-3).
   * @return The parsed song, or error status.
   */
  static absl::StatusOr<MusicSong> ParseSong(Rom& rom, uint16_t address,
                                             uint8_t bank);

  /**
   * @brief Read the song pointer table for a given SPC bank.
   * @param rom The ROM to read from.
   * @param table_address Address of the pointer table (typically $D000).
   * @param bank The SPC bank identifier.
   * @param max_entries Maximum number of entries to read (default 40).
   * @return Vector of song pointer addresses (including null entries).
   */
  static absl::StatusOr<std::vector<uint16_t>> ReadSongPointerTable(
      Rom& rom, uint16_t table_address, uint8_t bank, int max_entries = 40);

  /**
   * @brief Parse a single track from ROM.
   * @param rom The ROM to parse from.
   * @param address The track start address (SPC address space).
   * @param bank The sound bank (0-3).
   * @param max_ticks Maximum ticks to parse (prevents infinite loops).
   * @return The parsed track, or error status.
   */
  static absl::StatusOr<MusicTrack> ParseTrack(Rom& rom, uint16_t address,
                                               uint8_t bank,
                                               int max_ticks = 50000);

  /**
   * @brief Parse a track that starts with the channel's note state from an
   * earlier pattern. N-SPC keeps the last duration/velocity per channel, and
   * many vanilla tracks rely on it. @p duration and @p velocity are updated to
   * the state the track leaves behind.
   */
  static absl::StatusOr<MusicTrack> ParseTrackWithState(Rom& rom,
                                                        uint16_t address,
                                                        uint8_t bank,
                                                        uint8_t* duration,
                                                        uint8_t* velocity,
                                                        int max_ticks = 50000);

  // =========================================================================
  // Address Resolution
  // =========================================================================

  /**
   * @brief Convert an SPC address to a ROM offset.
   * @param rom The ROM (for reading bank pointers).
   * @param spc_address The address in SPC RAM space.
   * @param bank The sound bank.
   * @return The ROM file offset, or 0 if not found.
   */
  static uint32_t SpcAddressToRomOffset(Rom& rom, uint16_t spc_address,
                                        uint8_t bank);

  /**
   * @brief Get a pointer to ROM data at an SPC address.
   * @param rom The ROM.
   * @param spc_address The address in SPC RAM space.
   * @param bank The sound bank.
   * @param out_length Receives the length of the data block.
   * @return Pointer to ROM data, or nullptr if not found.
   */
  static const uint8_t* GetSpcData(Rom& rom, uint16_t spc_address, uint8_t bank,
                                   int* out_length = nullptr);

  // =========================================================================
  // Command Utilities
  // =========================================================================

  /**
   * @brief Get the parameter count for an N-SPC command.
   * @param opcode The command opcode (0xE0-0xFF).
   * @return Number of parameter bytes, or 0 for notes.
   */
  static int GetCommandParamCount(uint8_t opcode) {
    if (opcode < 0xE0)
      return 0;
    return kCommandParamCount[opcode - 0xE0];
  }

  /**
   * @brief Check if a byte is a note pitch.
   */
  static bool IsNotePitch(uint8_t byte) {
    // $80-$C7 notes, $C8 tie, $C9 rest, $CA-$DF percussion notes: all of
    // them play for the current duration.
    return byte >= kNoteMinPitch && byte < 0xE0;
  }

  /**
   * @brief Check if a byte is a duration value (< 128).
   */
  static bool IsDuration(uint8_t byte) { return byte < 0x80; }

  /**
   * @brief Check if a byte is a command opcode.
   */
  static bool IsCommand(uint8_t byte) { return byte >= 0xE0; }

 private:
  // Internal parsing with context
  static absl::StatusOr<MusicTrack> ParseTrackInternal(ParseContext& ctx,
                                                       uint16_t address,
                                                       int max_ticks);

  // Parse subroutine call
  static absl::StatusOr<int> ParseSubroutine(ParseContext& ctx,
                                             uint16_t address, int repeat_count,
                                             int remaining_ticks);
};

}  // namespace music
}  // namespace zelda3
}  // namespace yaze

#endif  // YAZE_ZELDA3_MUSIC_SPC_PARSER_H
