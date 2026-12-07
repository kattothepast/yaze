#ifndef YAZE_ZELDA3_MUSIC_SPC_SERIALIZER_H
#define YAZE_ZELDA3_MUSIC_SPC_SERIALIZER_H

#include <cstdint>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "zelda3/music/song_data.h"

namespace yaze {
namespace zelda3 {
namespace music {

/**
 * @brief One relocatable piece of song data: a pattern list, a pattern (8
 * track pointers), a track or a subroutine.
 *
 * Pointers inside it are listed in @ref refs and filled in once every blob has
 * an ARAM address.
 */
struct SongBlob {
  struct Ref {
    uint16_t offset = 0;         // where the 16-bit pointer goes in bytes
    int target = 0;              // index of the blob it points to
    uint16_t target_offset = 0;  // byte offset inside the target
  };
  enum class Kind { PatternList, Pattern, Track, Subroutine };

  Kind kind = Kind::Track;
  std::vector<uint8_t> bytes;  // pointer fields hold zero until resolved
  std::vector<Ref> refs;
};

/// A song broken into blobs. Identical tracks and patterns are shared.
struct SongImage {
  std::vector<SongBlob> blobs;
  int root = 0;  // the pattern list; the song table points here

  size_t TotalSize() const;
};

/**
 * @brief Serializes MusicSong to N-SPC byte format for direct ARAM upload.
 *
 * Pattern tracks are written from their event ticks: gaps become rests,
 * overlapping notes are cut short, and a duration/velocity prefix is written
 * whenever the channel's current values differ. Events read from the ROM keep
 * the prefixes they had, so an unedited song serializes to its original
 * bytes. Subroutines are written exactly as stored.
 */
class SpcSerializer {
 public:
  /**
   * @brief Serialization result.
   */
  struct SerializeResult {
    std::vector<uint8_t> data;
    uint16_t base_address;
    std::vector<uint16_t> relocations;  // offsets of every pointer in data
  };

  SpcSerializer() = default;
  ~SpcSerializer() = default;

  /// Split a song into blobs (see SongImage).
  static absl::StatusOr<SongImage> BuildSongImage(const MusicSong& song);

  /// Lay a song out contiguously from @p base_address, pattern list first.
  static absl::StatusOr<SerializeResult> SerializeSong(const MusicSong& song,
                                                       uint16_t base_address);

  /**
   * @brief Serialize a song starting from a specific segment (for seeking).
   *
   * Creates song data starting from segment_index, allowing playback to
   * resume from a specific point in the song.
   */
  static absl::StatusOr<SerializeResult> SerializeSongFromSegment(
      const MusicSong& song, int start_segment, uint16_t base_address);

  static void ApplyBaseAddress(SerializeResult* result,
                               uint16_t new_base_address);

  static int CalculateRequiredSpace(const MusicSong& song);

  /// A pattern track's bytes. Subroutine calls keep their stored address.
  static std::vector<uint8_t> SerializeTrack(const MusicTrack& track);

  /// A subroutine's bytes, in stored order with stored prefixes.
  static std::vector<uint8_t> SerializeRawTrack(const MusicTrack& track);

  static std::vector<uint8_t> SerializeCommand(const MusicCommand& command);
};

}  // namespace music
}  // namespace zelda3
}  // namespace yaze

#endif  // YAZE_ZELDA3_MUSIC_SPC_SERIALIZER_H
