#include "zelda3/music/event_clipboard.h"

#include <algorithm>

#include "absl/strings/str_format.h"

namespace yaze {
namespace zelda3 {
namespace music {

namespace {

constexpr int kChannels = 8;

bool InRange(const TrackEvent& e, uint16_t begin, uint16_t end) {
  return e.tick >= begin && e.tick < end;
}

}  // namespace

EventClip CopyEvents(const MusicSegment& segment, int first_channel,
                     int last_channel, uint16_t tick_begin,
                     uint16_t tick_end) {
  EventClip clip;
  first_channel = std::clamp(first_channel, 0, kChannels - 1);
  last_channel = std::clamp(last_channel, first_channel, kChannels - 1);
  if (tick_end <= tick_begin)
    return clip;
  clip.length_ticks = static_cast<uint16_t>(tick_end - tick_begin);
  for (int ch = first_channel; ch <= last_channel; ++ch) {
    std::vector<TrackEvent> events;
    for (const auto& e : segment.tracks[ch].events) {
      if (e.type == TrackEvent::Type::End || !InRange(e, tick_begin, tick_end))
        continue;
      TrackEvent copy = e;
      copy.tick = static_cast<uint16_t>(e.tick - tick_begin);
      copy.rom_offset = 0;  // no longer the ROM's bytes
      events.push_back(copy);
    }
    clip.channels.push_back(std::move(events));
  }
  return clip;
}

void ClearEvents(MusicSegment& segment, int first_channel, int last_channel,
                 uint16_t tick_begin, uint16_t tick_end) {
  first_channel = std::clamp(first_channel, 0, kChannels - 1);
  last_channel = std::clamp(last_channel, first_channel, kChannels - 1);
  for (int ch = first_channel; ch <= last_channel; ++ch) {
    auto& track = segment.tracks[ch];
    track.events.erase(
        std::remove_if(track.events.begin(), track.events.end(),
                       [&](const TrackEvent& e) {
                         return e.type != TrackEvent::Type::End &&
                                InRange(e, tick_begin, tick_end);
                       }),
        track.events.end());
    track.CalculateDuration();
  }
}

absl::Status PasteEvents(MusicSegment& segment, const EventClip& clip,
                         int first_channel, uint16_t tick) {
  if (clip.empty())
    return absl::FailedPreconditionError("Clipboard is empty");
  if (first_channel < 0 || first_channel >= kChannels) {
    return absl::OutOfRangeError(
        absl::StrFormat("Channel %d is not 0-7", first_channel));
  }
  if (static_cast<uint32_t>(tick) + clip.length_ticks > 0xFFFF) {
    return absl::OutOfRangeError("Paste would run past the 16-bit tick range");
  }
  const int count =
      std::min<int>(static_cast<int>(clip.channels.size()),
                    kChannels - first_channel);
  const uint16_t end = static_cast<uint16_t>(tick + clip.length_ticks);
  ClearEvents(segment, first_channel, first_channel + count - 1, tick, end);
  for (int i = 0; i < count; ++i) {
    auto& track = segment.tracks[first_channel + i];
    // Pull the End marker out so pasted events land before it.
    std::vector<TrackEvent> ends;
    track.events.erase(std::remove_if(track.events.begin(), track.events.end(),
                                      [&](const TrackEvent& e) {
                                        if (e.type != TrackEvent::Type::End)
                                          return false;
                                        ends.push_back(e);
                                        return true;
                                      }),
                       track.events.end());
    for (const auto& e : clip.channels[i]) {
      TrackEvent placed = e;
      placed.tick = static_cast<uint16_t>(tick + e.tick);
      track.InsertEvent(placed);
    }
    track.CalculateDuration();
    for (auto& e : ends) {
      e.tick = std::max<uint16_t>(e.tick, track.duration_ticks);
      track.events.push_back(e);
    }
    track.CalculateDuration();
  }
  return absl::OkStatus();
}

}  // namespace music
}  // namespace zelda3
}  // namespace yaze
