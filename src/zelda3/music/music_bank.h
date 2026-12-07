#ifndef YAZE_ZELDA3_MUSIC_MUSIC_BANK_H
#define YAZE_ZELDA3_MUSIC_MUSIC_BANK_H

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "rom/rom.h"
#include "nlohmann/json.hpp"
#include "zelda3/music/song_bank_layout.h"
#include "zelda3/music/song_data.h"

namespace yaze {
namespace zelda3 {
namespace music {

/**
 * @brief Manages the collection of songs, instruments, and samples from a ROM.
 *
 * The MusicBank handles:
 * - Loading all music data from ROM
 * - Saving modified music data back to ROM
 * - Managing instrument and sample definitions
 * - Tracking space usage within ROM banks
 */
class MusicBank {
 public:
  // Bank identifiers
  enum class Bank : uint8_t {
    Overworld = 0,
    Dungeon = 1,
    Credits = 2,
    OverworldExpanded = 3,  // Oracle of Secrets expanded dark world bank
    Auxiliary = 4           // SONG_POINTERS_AUX bank at $2B00
  };

  // Space usage information
  struct SpaceInfo {
    int used_bytes;
    int free_bytes;
    int total_bytes;
    float usage_percent;
    bool is_warning = false;   // >75% usage
    bool is_critical = false;  // >90% usage
    std::string recommendation;
  };

  // Expanded bank detection info (Oracle of Secrets format)
  struct ExpandedBankInfo {
    uint32_t main_rom_offset = 0;      // SongBank_OverworldExpanded_Main
    uint32_t aux_rom_offset = 0;       // SongBank_Overworld_Auxiliary
    uint16_t aux_aram_address = 0;     // SONG_POINTERS_AUX ($2B00)
    uint32_t hook_address = 0;         // LoadOverworldSongsExpanded location
    bool detected = false;
  };

  MusicBank() = default;
  ~MusicBank() = default;

  // Non-copyable, moveable
  MusicBank(const MusicBank&) = delete;
  MusicBank& operator=(const MusicBank&) = delete;
  MusicBank(MusicBank&&) = default;
  MusicBank& operator=(MusicBank&&) = default;

  // =========================================================================
  // ROM Loading/Saving
  // =========================================================================

  /**
   * @brief Load all music data from a ROM.
   * @param rom The ROM to load from.
   * @return Status indicating success or failure.
   */
  absl::Status LoadFromRom(Rom& rom);

  /**
   * @brief Save all modified music data back to ROM.
   * @param rom The ROM to save to.
   * @return Status indicating success or failure.
   */
  absl::Status SaveToRom(Rom& rom);

  /**
   * @brief Check if music data has been loaded.
   */
  bool IsLoaded() const { return loaded_; }

  // =========================================================================
  // Song Access
  // =========================================================================

  /**
   * @brief Get the number of songs loaded.
   */
  size_t GetSongCount() const { return songs_.size(); }

  /**
   * @brief Get a song by index.
   * @param index The song index (0-based).
   * @return Pointer to the song, or nullptr if index is invalid.
   */
  MusicSong* GetSong(int index);
  const MusicSong* GetSong(int index) const;

  /**
   * @brief Get a song by vanilla ID (1-based).
   * @param song_id The vanilla song ID (1-34).
   * @return Pointer to the song, or nullptr if not found.
   */
  MusicSong* GetSongById(int song_id);

  /**
   * @brief Create a new empty song.
   * @param name The name of the new song.
   * @param bank The bank to place the song in.
   * @return Index of the new song, or -1 on failure.
   */
  int CreateNewSong(const std::string& name, Bank bank);

  /**
   * @brief Delete a song by index.
   * @param index The song index to delete.
   * @return Status indicating success or failure.
   */
  absl::Status DeleteSong(int index);

  /**
   * @brief Duplicate a song.
   * @param index The song index to duplicate.
   * @return Index of the new song, or -1 on failure.
   */
  int DuplicateSong(int index);

  /**
   * @brief Check if a song is a vanilla (original) song.
   * @param index The song index to check.
   * @return True if vanilla, false if custom.
   */
  bool IsVanilla(int index) const;

  /**
   * @brief Check if the ROM has the Oracle of Secrets expanded music patch.
   * @return True if expanded music is detected.
   */
  bool HasExpandedMusicPatch() const { return expanded_bank_info_.detected; }

  /**
   * @brief Check if a song is from an expanded bank.
   * @param index The song index to check.
   * @return True if the song is in OverworldExpanded or Auxiliary bank.
   */
  bool IsExpandedSong(int index) const;

  /**
   * @brief Get information about the expanded bank configuration.
   * @return ExpandedBankInfo with detection details.
   */
  const ExpandedBankInfo& GetExpandedBankInfo() const {
    return expanded_bank_info_;
  }

  /**
   * @brief Get all songs in a specific bank.
   */
  std::vector<MusicSong*> GetSongsInBank(Bank bank);

  // =========================================================================
  // Instrument Access
  // =========================================================================

  /**
   * @brief Get the number of instruments.
   */
  size_t GetInstrumentCount() const { return instruments_.size(); }

  /**
   * @brief Get an instrument by index.
   */
  MusicInstrument* GetInstrument(int index);
  const MusicInstrument* GetInstrument(int index) const;

  /**
   * @brief Create a new instrument.
   * @param name The name of the new instrument.
   * @return Index of the new instrument, or -1 on failure.
   */
  int CreateNewInstrument(const std::string& name);

  // =========================================================================
  // Sample Access
  // =========================================================================

  /**
   * @brief Get the number of samples.
   */
  size_t GetSampleCount() const { return samples_.size(); }

  /**
   * @brief Get a sample by index.
   */
  MusicSample* GetSample(int index);
  const MusicSample* GetSample(int index) const;

  /// How an imported sound becomes a BRR sample.
  struct SampleImportOptions {
    // Output rate in Hz. 0 keeps the source rate, capped at 32000 (the DSP's
    // output rate; higher rates only cost ARAM).
    int target_rate = 0;
    // Use the first loop of the WAV `smpl` chunk when present.
    bool use_file_loop = true;
    // Explicit loop, in source sample frames (inclusive end). loop_start >= 0
    // overrides the file loop; loop_end < 0 means the last frame.
    int loop_start = -1;
    int loop_end = -1;
    // Scale so the loudest sample sits just below full scale.
    bool normalize = false;
    float gain = 1.0f;
    // Replace this sample slot instead of appending a new one.
    int replace_index = -1;
  };

  /**
   * @brief Import a WAV file as a sample (BRR encoded on import).
   *
   * A loop is made seamless by resampling so the loop spans a whole number of
   * BRR blocks and by padding the start so the loop begins on a block; the
   * resulting rate is stored in MusicSample::sample_rate.
   * @return Index of the new or replaced sample.
   */
  absl::StatusOr<int> ImportSampleFromWav(const std::string& filepath,
                                          const std::string& name);
  absl::StatusOr<int> ImportSampleFromWav(const std::string& filepath,
                                          const std::string& name,
                                          const SampleImportOptions& options);
  /// Same as ImportSampleFromWav, from audio already decoded in memory.
  absl::StatusOr<int> ImportSampleFromPcm(const std::vector<float>& samples,
                                          int sample_rate,
                                          const std::string& name,
                                          const SampleImportOptions& options);

  /**
   * @brief Import a .brr file: raw blocks, or blocks preceded by a 2-byte
   * little-endian loop offset (the common AddmusicK layout).
   */
  absl::StatusOr<int> ImportSampleFromBrr(const std::string& filepath,
                                          const std::string& name,
                                          int replace_index = -1);
  absl::StatusOr<int> ImportSampleFromBrrBytes(const std::vector<uint8_t>& bytes,
                                               const std::string& name,
                                               int replace_index = -1);

  /// Write a sample as a 16-bit mono WAV (decoded exactly as the DSP would).
  absl::Status ExportSampleToWav(int index, const std::string& filepath,
                                 int sample_rate = 0) const;

  /// Space for samples in the ROM's sample upload block.
  struct SampleSpaceInfo {
    int used_bytes = 0;         // after sharing identical sample data
    int capacity_bytes = 0;     // size of the ARAM $4000 upload block
    int directory_entries = 0;  // samples in use
    int directory_capacity = 0;
  };
  SampleSpaceInfo GetSampleSpace() const;

  /// Instrument records the ROM's instrument block can hold.
  int GetInstrumentCapacity() const { return instrument_capacity_; }

  /// Call after editing a sample or instrument in place through the
  /// pointers returned by GetSample / GetInstrument.
  void MarkSamplesModified() { samples_modified_ = true; }
  void MarkInstrumentsModified() { instruments_modified_ = true; }

  // =========================================================================
  // Space Management
  // =========================================================================

  /**
   * @brief Calculate space usage for a bank.
   * @param bank The bank to check.
   * @return SpaceInfo with usage statistics.
   */
  SpaceInfo CalculateSpaceUsage(Bank bank) const;

  /**
   * @brief Work out where a save would put a bank's edited songs.
   *
   * Songs that are not modified keep their bytes and addresses; edited songs
   * go into the space their old data used. Fails if the bank's layout could
   * not be read from the ROM.
   */
  absl::StatusOr<BankWritePlan> PlanSongBank(Bank bank) const;
  /// Entries in a bank's song table (the overworld bank's song data starts
  /// right after entry 27; the others hold 35).
  static constexpr int GetSongTableEntries(Bank bank) {
    return bank == Bank::Overworld ? 27 : 35;
  }

  /**
   * @brief Let saves reuse bank bytes no song in the table points at.
   *
   * Off by default: on a patched ROM (such as a randomizer base) that data may
   * still be used by the patch.
   */
  void set_reclaim_unreferenced(bool reclaim) { reclaim_unreferenced_ = reclaim; }
  bool reclaim_unreferenced() const { return reclaim_unreferenced_; }

  /**
   * @brief Copy one song's music over another (for example a custom song over
   * a vanilla slot the game plays). Keeps the destination's name and bank.
   */
  absl::Status ReplaceSongContents(int dest_index, int source_index);

  /**
   * @brief Check if all songs fit in their banks.
   * @return True if all songs fit, false if any bank overflows.
   */
  bool AllSongsFit() const;

  /**
   * @brief Get the maximum size for a bank.
   */
  static int GetBankMaxSize(Bank bank);

  /**
   * @brief Get the ROM address for a bank.
   */
  static uint32_t GetBankRomAddress(Bank bank);

  // =========================================================================
  // Modification Tracking
  // =========================================================================

  /**
   * @brief Check if any music data has been modified.
   */
  bool HasModifications() const;

  /**
   * @brief Mark all data as unmodified (after save).
   */
  void ClearModifications();

  // Serialization helpers for persistence (e.g., WASM storage)
  nlohmann::json ToJson() const;
  absl::Status LoadFromJson(const nlohmann::json& j);

 private:
  // Internal loading methods
  absl::Status LoadSongTable(Rom& rom, Bank bank,
                             std::vector<MusicSong>* custom_songs);
  absl::Status LoadInstruments(Rom& rom);
  absl::Status LoadSamples(Rom& rom);

  // Expanded bank detection and loading
  absl::Status DetectExpandedMusicPatch(Rom& rom);
  absl::Status LoadExpandedSongTable(Rom& rom,
                                     std::vector<MusicSong>* custom_songs);

  // Internal saving methods
  absl::Status SaveSongTable(Rom& rom, Bank bank);
  absl::Status SaveInstruments(Rom& rom);
  absl::Status SaveSamples(Rom& rom);

  // Calculate size of serialized song
  int CalculateSongSize(const MusicSong& song) const;

  // Song id 11 lives in the common blocks, not in a bank: saved in place.
  absl::Status SaveResidentSongs(Rom& rom);
  // Index into bank_layouts_ for a vanilla bank, or -1.
  static int LayoutSlot(Bank bank);

  // Layout of each vanilla song bank as read from the ROM.
  std::array<std::optional<SongBankLayout>, 3> bank_layouts_;
  bool reclaim_unreferenced_ = false;

  // Packs samples the way the vanilla ROM does (directory order, identical
  // data shared, a one-shot sample's loop address pointing at its end).
  struct PackedSamples {
    std::vector<uint8_t> data;       // relative to the data block start
    std::vector<uint8_t> directory;  // 4 bytes per entry
  };
  absl::StatusOr<PackedSamples> PackSamples() const;

  // Where sample and instrument data live in the bank-0 upload chain.
  struct SampleStorage {
    uint32_t directory_pc = 0;
    int directory_capacity = 0;  // entries
    uint32_t data_pc = 0;
    uint16_t data_aram = 0;
    int data_capacity = 0;  // bytes
    int data_used_end = 0;  // bytes of the block used when loaded
  };
  SampleStorage sample_storage_;
  uint32_t instrument_table_pc_ = 0;
  int instrument_capacity_ = 0;

  // Data storage
  std::vector<MusicSong> songs_;
  std::vector<MusicInstrument> instruments_;
  std::vector<MusicSample> samples_;

  // State
  bool loaded_ = false;
  bool instruments_modified_ = false;
  bool samples_modified_ = false;

  // Song counts per bank (from original ROM)
  int overworld_song_count_ = 0;
  int dungeon_song_count_ = 0;
  int credits_song_count_ = 0;
  int expanded_song_count_ = 0;
  int auxiliary_song_count_ = 0;

  // Expanded bank info (Oracle of Secrets format)
  ExpandedBankInfo expanded_bank_info_;

  // Helper metadata for ROM banks
  struct BankSongRange {
    int start_id = 0;
    int end_id = -1;

    int Count() const {
      return (end_id >= start_id) ? (end_id - start_id + 1) : 0;
    }
  };

  static BankSongRange GetBankSongRange(Bank bank);
  static uint8_t GetSpcBankId(Bank bank);
  static constexpr uint16_t GetSongTableAddress() { return kSongTableAram; }
};

// =============================================================================
// Vanilla Song Names
// =============================================================================

/**
 * @brief Get the vanilla name for a song ID.
 * @param song_id The song ID (1-34).
 * @return The song name, or "Unknown" if invalid.
 */
const char* GetVanillaSongName(int song_id);

/**
 * @brief Get the bank for a vanilla song ID.
 * @param song_id The song ID (1-34).
 * @return The bank the song belongs to.
 */
MusicBank::Bank GetVanillaSongBank(int song_id);

}  // namespace music
}  // namespace zelda3
}  // namespace yaze

#endif  // YAZE_ZELDA3_MUSIC_MUSIC_BANK_H
