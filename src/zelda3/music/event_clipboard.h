#ifndef YAZE_ZELDA3_MUSIC_EVENT_CLIPBOARD_H
#define YAZE_ZELDA3_MUSIC_EVENT_CLIPBOARD_H

#include <cstdint>
#include <vector>

#include "absl/status/status.h"
#include "zelda3/music/song_data.h"

namespace yaze {
namespace zelda3 {
namespace music {

/**
 * @brief A rectangular block of track events: a tick range across one or
 * more adjacent channels.
 *
 * Event ticks are relative to the start of the copied range, so a clip can be
 * pasted at any tick and channel. End markers are not copied; each track keeps
 * its own.
 */
struct EventClip {
  uint16_t length_ticks = 0;
  std::vector<std::vector<TrackEvent>> channels;  // one entry per channel

  bool empty() const { return channels.empty(); }
};

/// Copy events with tick in [tick_begin, tick_end) from channels
/// first_channel..last_channel (inclusive, 0-7).
EventClip CopyEvents(const MusicSegment& segment, int first_channel,
                     int last_channel, uint16_t tick_begin, uint16_t tick_end);

/// Remove those events (End markers are kept).
void ClearEvents(MusicSegment& segment, int first_channel, int last_channel,
                 uint16_t tick_begin, uint16_t tick_end);

/**
 * @brief Paste a clip with its first channel at @p first_channel and its
 * start at @p tick, replacing events in the covered range. Channels that would
 * fall past channel 8 are dropped. An End marker that the pasted events would
 * pass is moved after them so the track still plays them.
 */
absl::Status PasteEvents(MusicSegment& segment, const EventClip& clip,
                         int first_channel, uint16_t tick);

}  // namespace music
}  // namespace zelda3
}  // namespace yaze

#endif  // YAZE_ZELDA3_MUSIC_EVENT_CLIPBOARD_H
