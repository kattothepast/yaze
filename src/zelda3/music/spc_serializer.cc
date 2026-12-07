#include "zelda3/music/spc_serializer.h"

#include <algorithm>
#include <map>
#include <optional>
#include <utility>

#include "absl/strings/str_format.h"

namespace yaze {
namespace zelda3 {
namespace music {

namespace {

constexpr uint8_t kCallOpcode = 0xEF;
constexpr int kMaxStep = 0x7F;  // largest duration byte

struct EncodedTrack {
  std::vector<uint8_t> bytes;
  // Offset of each subroutine call's address field and the address stored.
  std::vector<std::pair<uint16_t, uint16_t>> calls;
};

void AppendCommand(EncodedTrack& out, const MusicCommand& command) {
  out.bytes.push_back(command.opcode);
  const int params = command.GetParamCount();
  if (command.opcode == kCallOpcode) {
    out.calls.emplace_back(static_cast<uint16_t>(out.bytes.size()),
                           command.GetSubroutineAddress());
  }
  for (int i = 0; i < params; ++i)
    out.bytes.push_back(command.params[i]);
}

// Subroutines: stored order, stored prefixes.
EncodedTrack EncodeRaw(const MusicTrack& track) {
  EncodedTrack out;
  for (const auto& event : track.events) {
    switch (event.type) {
      case TrackEvent::Type::Note:
        if (event.note.has_duration_prefix) {
          out.bytes.push_back(event.note.duration & 0x7F);
          if (event.note.has_velocity_byte)
            out.bytes.push_back(event.note.velocity & 0x7F);
        }
        out.bytes.push_back(event.note.pitch);
        break;
      case TrackEvent::Type::Command:
        AppendCommand(out, event.command);
        break;
      case TrackEvent::Type::End:
        out.bytes.push_back(kTrackEnd);
        return out;
      default:
        break;
    }
  }
  out.bytes.push_back(kTrackEnd);
  return out;
}

// Pattern tracks: timing comes from event ticks.
class TimedEncoder {
 public:
  // @p pattern_end: when set, the tick where channel 0 ends the pattern. The
  // driver stops reading the other channels there, so a track that lasts at
  // least that long needs no end marker (Nintendo's tracks often have none).
  EncodedTrack Encode(const MusicTrack& track,
                      std::optional<uint32_t> pattern_end) {
    const auto& events = track.events;
    size_t end_index = events.size();
    for (size_t i = 0; i < events.size(); ++i) {
      if (events[i].type == TrackEvent::Type::End) {
        end_index = i;
        break;
      }
    }

    uint32_t cursor = 0;
    bool after_call = false;
    for (size_t i = 0; i < end_index; ++i) {
      const auto& event = events[i];
      if (event.tick > cursor) {
        // A call's length is not tracked here, so the time after one belongs
        // to the subroutine.
        if (!after_call)
          FillRest(event.tick - cursor);
        cursor = event.tick;
      }
      after_call = false;

      if (event.type == TrackEvent::Type::Command) {
        AppendCommand(out_, event.command);
        if (event.command.opcode == kCallOpcode) {
          after_call = true;
          // The subroutine may change the duration and velocity.
          cur_duration_ = cur_velocity_ = -1;
        }
        continue;
      }
      if (event.type != TrackEvent::Type::Note)
        continue;

      const bool from_rom = event.rom_offset != 0;
      // A ROM note whose length the parser could not know (it inherits the
      // channel state from before the song) is written as it was.
      const bool unknown_length = from_rom && event.note.duration == 0;

      // When does the next event start? The End marker does not cut notes
      // short; it only pads the track to its tick.
      bool replaced = false;
      uint32_t next_tick = UINT32_MAX;
      for (size_t j = i + 1; j < end_index && !unknown_length; ++j) {
        if (events[j].tick == event.tick) {
          if (events[j].type == TrackEvent::Type::Note)
            replaced = true;  // a channel plays one note at a time
          continue;
        }
        if (events[j].tick > event.tick) {
          next_tick = events[j].tick;
          break;
        }
      }
      if (replaced)
        continue;

      uint32_t length = event.note.duration;
      if (next_tick != UINT32_MAX)
        length = std::min<uint32_t>(length, next_tick - event.tick);
      if (length == 0 && !unknown_length)
        continue;
      const bool trusted = from_rom && length == event.note.duration &&
                           event.note.duration == event.note.source_duration &&
                           event.note.velocity == event.note.source_velocity;

      EmitNote(event.note, length, trusted);
      cursor = event.tick + length;
    }

    // Pad to the End marker's tick so the track keeps its length.
    if (end_index < events.size() && events[end_index].tick > cursor &&
        !after_call) {
      FillRest(events[end_index].tick - cursor);
    }
    bool runs_to_pattern_end = false;
    if (pattern_end.has_value()) {
      if (!after_call) {
        runs_to_pattern_end = cursor >= *pattern_end;
      } else {
        // A trailing call's length is only known from the ROM: a track the
        // parser cut off at the pattern end (no End event) reached it.
        runs_to_pattern_end = end_index == events.size();
      }
    }
    if (!runs_to_pattern_end)
      out_.bytes.push_back(kTrackEnd);
    return std::move(out_);
  }

 private:
  // Writes a duration (and velocity) prefix when the channel needs one.
  // Trusted notes come unedited from the ROM: they keep the prefixes they had
  // and, when the channel state is unknown (start of a track, after a call),
  // the parser's record of it is taken as correct.
  void Prefix(int duration, int velocity, bool trusted, bool had_prefix,
              bool had_velocity) {
    bool want_prefix = trusted && had_prefix;
    if (cur_duration_ >= 0)
      want_prefix |= cur_duration_ != duration;
    else
      want_prefix |= !trusted;
    bool want_velocity = trusted && had_velocity;
    if (velocity != 0) {
      if (cur_velocity_ >= 0)
        want_velocity |= cur_velocity_ != velocity;
      else
        want_velocity |= !trusted;
    }
    if (want_velocity && velocity == 0)
      want_velocity = false;
    if (want_velocity)
      want_prefix = true;
    if (want_prefix) {
      out_.bytes.push_back(static_cast<uint8_t>(duration & 0x7F));
      if (want_velocity)
        out_.bytes.push_back(static_cast<uint8_t>(velocity & 0x7F));
    }
    cur_duration_ = duration;
    if (velocity != 0)
      cur_velocity_ = velocity;
  }

  void EmitNote(const Note& note, uint32_t length, bool trusted) {
    if (trusted) {
      Prefix(note.duration, note.velocity, true, note.has_duration_prefix,
             note.has_velocity_byte);
      out_.bytes.push_back(note.pitch);
      return;
    }
    // Longer than one step: continue the note with ties (or more rests).
    const uint8_t continuation = note.IsRest() ? kNoteRest : kNoteTie;
    bool first = true;
    while (length > 0) {
      const int step = static_cast<int>(std::min<uint32_t>(length, kMaxStep));
      Prefix(step, first ? note.velocity : 0, false, false, false);
      out_.bytes.push_back(first ? note.pitch : continuation);
      length -= static_cast<uint32_t>(step);
      first = false;
    }
  }

  void FillRest(uint32_t length) {
    while (length > 0) {
      const int step = static_cast<int>(std::min<uint32_t>(length, kMaxStep));
      Prefix(step, 0, false, false, false);
      out_.bytes.push_back(kNoteRest);
      length -= static_cast<uint32_t>(step);
    }
  }

  EncodedTrack out_;
  int cur_duration_ = -1;  // -1: unknown
  int cur_velocity_ = -1;
};

EncodedTrack EncodeTimed(const MusicTrack& track,
                         std::optional<uint32_t> pattern_end = std::nullopt) {
  return TimedEncoder().Encode(track, pattern_end);
}

bool HasData(const MusicTrack& track) {
  return !track.is_empty && !track.events.empty();
}

// Places blobs back to back from base_address with the root first.
absl::StatusOr<SpcSerializer::SerializeResult> Layout(const SongImage& image,
                                                      uint16_t base_address) {
  // Pattern list, then patterns, tracks and subroutines.
  std::vector<int> order;
  order.push_back(image.root);
  for (auto kind : {SongBlob::Kind::PatternList, SongBlob::Kind::Pattern,
                    SongBlob::Kind::Track, SongBlob::Kind::Subroutine}) {
    for (int i = 0; i < static_cast<int>(image.blobs.size()); ++i) {
      if (i != image.root && image.blobs[i].kind == kind)
        order.push_back(i);
    }
  }
  std::vector<uint32_t> offset(image.blobs.size());
  uint32_t total = 0;
  for (int index : order) {
    offset[index] = total;
    total += static_cast<uint32_t>(image.blobs[index].bytes.size());
  }
  if (base_address + total > 0x10000) {
    return absl::ResourceExhaustedError(absl::StrFormat(
        "Song needs %u bytes from $%04X, past the end of ARAM", total,
        base_address));
  }

  SpcSerializer::SerializeResult result;
  result.base_address = base_address;
  result.data.reserve(total);
  for (int index : order) {
    const auto& blob = image.blobs[index];
    const size_t start = result.data.size();
    result.data.insert(result.data.end(), blob.bytes.begin(), blob.bytes.end());
    for (const auto& ref : blob.refs) {
      const uint16_t value = static_cast<uint16_t>(
          base_address + offset[ref.target] + ref.target_offset);
      result.data[start + ref.offset] = value & 0xFF;
      result.data[start + ref.offset + 1] = value >> 8;
      result.relocations.push_back(static_cast<uint16_t>(start + ref.offset));
    }
  }
  std::sort(result.relocations.begin(), result.relocations.end());
  return result;
}

// Nintendo's data sometimes starts one track inside another, so both end with
// the same bytes. A track that is the tail of a longer one is dropped and its
// users point into the longer track instead.
void ShareTrackTails(SongImage& image) {
  auto& blobs = image.blobs;
  auto refs_in = [](const SongBlob& blob, size_t from) {
    std::vector<SongBlob::Ref> out;
    for (const auto& ref : blob.refs) {
      if (ref.offset >= from) {
        out.push_back(ref);
        out.back().offset = static_cast<uint16_t>(ref.offset - from);
      }
    }
    return out;
  };
  auto same_refs = [](const std::vector<SongBlob::Ref>& a,
                      const std::vector<SongBlob::Ref>& b) {
    if (a.size() != b.size())
      return false;
    for (size_t i = 0; i < a.size(); ++i) {
      if (a[i].offset != b[i].offset || a[i].target != b[i].target ||
          a[i].target_offset != b[i].target_offset)
        return false;
    }
    return true;
  };

  // replaced[i] = (blob, offset) that now holds blob i's bytes.
  std::vector<std::pair<int, uint16_t>> replaced(blobs.size(), {-1, 0});
  for (size_t x = 0; x < blobs.size(); ++x) {
    if (blobs[x].kind != SongBlob::Kind::Track)
      continue;
    const auto& tail = blobs[x].bytes;
    for (size_t y = 0; y < blobs.size(); ++y) {
      if (y == x || blobs[y].kind != SongBlob::Kind::Track)
        continue;
      const auto& whole = blobs[y].bytes;
      if (whole.size() <= tail.size() ||
          !std::equal(tail.begin(), tail.end(), whole.end() - tail.size()))
        continue;
      const size_t from = whole.size() - tail.size();
      // A call operand must not straddle the start of the tail.
      bool straddles = false;
      for (const auto& ref : blobs[y].refs)
        straddles |= ref.offset < from && ref.offset + 2 > from;
      if (straddles || !same_refs(refs_in(blobs[y], from), blobs[x].refs))
        continue;
      replaced[x] = {static_cast<int>(y), static_cast<uint16_t>(from)};
      break;
    }
  }

  std::vector<int> new_index(blobs.size(), -1);
  int next = 0;
  for (size_t i = 0; i < blobs.size(); ++i) {
    if (replaced[i].first < 0)
      new_index[i] = next++;
  }
  if (next == static_cast<int>(blobs.size()))
    return;
  std::vector<SongBlob> kept;
  kept.reserve(next);
  for (size_t i = 0; i < blobs.size(); ++i) {
    if (replaced[i].first >= 0)
      continue;
    SongBlob blob = std::move(blobs[i]);
    for (auto& ref : blob.refs) {
      int target = ref.target;
      uint16_t extra = 0;
      // Follow chains of tails; each step goes to a longer track.
      while (replaced[target].first >= 0) {
        extra = static_cast<uint16_t>(extra + replaced[target].second);
        target = replaced[target].first;
      }
      ref.target = new_index[target];
      ref.target_offset = static_cast<uint16_t>(ref.target_offset + extra);
    }
    kept.push_back(std::move(blob));
  }
  image.root = new_index[image.root];
  blobs = std::move(kept);
}

}  // namespace

size_t SongImage::TotalSize() const {
  size_t total = 0;
  for (const auto& blob : blobs)
    total += blob.bytes.size();
  return total;
}

absl::StatusOr<SongImage> SpcSerializer::BuildSongImage(const MusicSong& song) {
  if (song.segments.empty()) {
    return absl::InvalidArgumentError("Song has no segments");
  }
  if (song.HasLoop() &&
      song.loop_point >= static_cast<int>(song.segments.size())) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Loop point %d is past the last pattern (%zu)",
                        song.loop_point, song.segments.size()));
  }

  SongImage image;
  auto& blobs = image.blobs;

  // Subroutines first: every call needs its target's index.
  std::map<uint16_t, int> sub_index;
  for (const auto& [address, track] : song.subroutines) {
    sub_index[address] = static_cast<int>(blobs.size());
    blobs.push_back({SongBlob::Kind::Subroutine, {}, {}});
  }
  auto attach = [&](SongBlob& blob,
                    const EncodedTrack& encoded) -> absl::Status {
    blob.bytes = encoded.bytes;
    for (const auto& [at, address] : encoded.calls) {
      auto it = sub_index.find(address);
      if (it == sub_index.end()) {
        return absl::FailedPreconditionError(absl::StrFormat(
            "Song '%s' calls subroutine $%04X, which is not part of the song",
            song.name, address));
      }
      blob.bytes[at] = 0;
      blob.bytes[at + 1] = 0;
      blob.refs.push_back({at, it->second, 0});
    }
    return absl::OkStatus();
  };
  for (const auto& [address, track] : song.subroutines) {
    auto status = attach(blobs[sub_index[address]], EncodeRaw(track));
    if (!status.ok())
      return status;
  }

  // Tracks and patterns, sharing identical ones.
  using Key = std::pair<std::vector<uint8_t>, std::vector<int>>;
  auto key_of = [](const SongBlob& blob) {
    std::vector<int> refs;
    for (const auto& ref : blob.refs) {
      refs.insert(refs.end(), {ref.offset, ref.target, ref.target_offset});
    }
    return Key(blob.bytes, refs);
  };
  std::map<Key, int> shared;
  auto add_shared = [&](SongBlob blob) {
    Key key = key_of(blob);
    auto it = shared.find(key);
    if (it != shared.end())
      return it->second;
    const int index = static_cast<int>(blobs.size());
    blobs.push_back(std::move(blob));
    shared.emplace(std::move(key), index);
    return index;
  };

  std::vector<int> pattern_index;
  for (const auto& segment : song.segments) {
    SongBlob pattern{SongBlob::Kind::Pattern,
                     std::vector<uint8_t>(16, 0),
                     {}};
    // Channel 0's end marker ends the pattern for every channel.
    std::optional<uint32_t> pattern_end;
    for (const auto& event : segment.tracks[0].events) {
      if (event.type == TrackEvent::Type::End) {
        pattern_end = event.tick;
        break;
      }
    }
    for (int ch = 0; ch < 8; ++ch) {
      const auto& track = segment.tracks[ch];
      if (!HasData(track))
        continue;
      SongBlob blob{SongBlob::Kind::Track, {}, {}};
      auto status = attach(
          blob, EncodeTimed(track, ch == 0 ? std::nullopt : pattern_end));
      if (!status.ok())
        return status;
      pattern.refs.push_back(
          {static_cast<uint16_t>(ch * 2), add_shared(std::move(blob)), 0});
    }
    pattern_index.push_back(add_shared(std::move(pattern)));
  }

  // Pattern list: pointers, then 0000 or a $00FF jump back to the loop.
  SongBlob list{SongBlob::Kind::PatternList, {}, {}};
  for (int index : pattern_index) {
    list.refs.push_back({static_cast<uint16_t>(list.bytes.size()), index, 0});
    list.bytes.insert(list.bytes.end(), {0, 0});
  }
  image.root = static_cast<int>(blobs.size());
  if (song.HasLoop()) {
    list.bytes.insert(list.bytes.end(), {0xFF, 0x00});
    list.refs.push_back({static_cast<uint16_t>(list.bytes.size()), image.root,
                         static_cast<uint16_t>(song.loop_point * 2)});
    list.bytes.insert(list.bytes.end(), {0, 0});
  } else {
    list.bytes.insert(list.bytes.end(), {0, 0});
  }
  blobs.push_back(std::move(list));
  ShareTrackTails(image);
  return image;
}

absl::StatusOr<SpcSerializer::SerializeResult> SpcSerializer::SerializeSong(
    const MusicSong& song, uint16_t base_address) {
  auto image = BuildSongImage(song);
  if (!image.ok())
    return image.status();
  return Layout(*image, base_address);
}

absl::StatusOr<SpcSerializer::SerializeResult>
SpcSerializer::SerializeSongFromSegment(const MusicSong& song,
                                        int start_segment,
                                        uint16_t base_address) {
  // Validate start segment
  if (start_segment < 0 ||
      start_segment >= static_cast<int>(song.segments.size())) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Invalid start segment: %d (song has %zu segments)",
                        start_segment, song.segments.size()));
  }

  // If starting from segment 0, use the normal serialization
  if (start_segment == 0) {
    return SerializeSong(song, base_address);
  }

  // Create a temporary song with segments from start_segment onwards
  MusicSong partial_song;
  partial_song.name = song.name;
  partial_song.bank = song.bank;
  partial_song.subroutines = song.subroutines;

  // Copy segments from start_segment to end
  for (size_t i = start_segment; i < song.segments.size(); ++i) {
    partial_song.segments.push_back(song.segments[i]);
  }

  // Adjust loop point if song has one
  if (song.HasLoop() && song.loop_point >= start_segment) {
    partial_song.loop_point = song.loop_point - start_segment;
  } else {
    partial_song.loop_point = -1;  // No loop or loop before start
  }

  // Serialize the partial song
  return SerializeSong(partial_song, base_address);
}

std::vector<uint8_t> SpcSerializer::SerializeTrack(const MusicTrack& track) {
  return EncodeTimed(track).bytes;
}

std::vector<uint8_t> SpcSerializer::SerializeRawTrack(const MusicTrack& track) {
  return EncodeRaw(track).bytes;
}

int SpcSerializer::CalculateRequiredSpace(const MusicSong& song) {
  auto image = BuildSongImage(song);
  if (!image.ok())
    return 0;
  return static_cast<int>(image->TotalSize());
}

std::vector<uint8_t> SpcSerializer::SerializeCommand(
    const MusicCommand& command) {
  EncodedTrack out;
  AppendCommand(out, command);
  return out.bytes;
}

void SpcSerializer::ApplyBaseAddress(SerializeResult* result,
                                     uint16_t new_base_address) {
  if (!result)
    return;
  const int32_t delta = static_cast<int32_t>(new_base_address) -
                        static_cast<int32_t>(result->base_address);
  if (delta == 0) {
    return;
  }

  for (uint16_t offset : result->relocations) {
    if (offset + 1 >= result->data.size())
      continue;
    uint16_t value = static_cast<uint16_t>(result->data[offset] |
                                           (result->data[offset + 1] << 8));
    value = static_cast<uint16_t>(value + delta);
    result->data[offset] = value & 0xFF;
    result->data[offset + 1] = (value >> 8) & 0xFF;
  }

  result->base_address = new_base_address;
}

}  // namespace music
}  // namespace zelda3
}  // namespace yaze
