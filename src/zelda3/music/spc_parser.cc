#include "zelda3/music/spc_parser.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "absl/strings/str_format.h"

namespace yaze {
namespace zelda3 {
namespace music {

// =============================================================================
// SpcParser Implementation
// =============================================================================

absl::StatusOr<MusicSong> SpcParser::ParseSong(Rom& rom, uint16_t address,
                                               uint8_t bank) {
  if (!rom.is_loaded()) {
    return absl::FailedPreconditionError("ROM is not loaded");
  }

  if (address == 0) {
    return absl::InvalidArgumentError("Invalid song address");
  }

  // Get pointer to song data
  int data_length = 0;
  const uint8_t* song_data = GetSpcData(rom, address, bank, &data_length);
  if (!song_data) {
    return absl::NotFoundError(absl::StrFormat(
        "Song data not found at address $%04X bank %d", address, bank));
  }

  MusicSong song;
  song.rom_address = address;
  song.bank = bank;

  // Parse segment table
  // Song format: list of 16-bit segment pointers, terminated by value < 256
  size_t offset = 0;
  std::vector<uint16_t> segment_addresses;

  while (offset + 1 < static_cast<size_t>(data_length)) {
    uint16_t segment_ptr = song_data[offset] | (song_data[offset + 1] << 8);

    // Check for end marker (value < 256 indicates end or loop)
    if (segment_ptr < 256) {
      if (segment_ptr > 0) {
        // Jump: the next word is an address inside this pattern list.
        // $80-$FF jumps always; $01-$7F is a counted jump, which no vanilla
        // song uses and the editor cannot represent.
        if (segment_ptr < 0x80) {
          return absl::UnimplementedError(absl::StrFormat(
              "Song at $%04X uses a counted pattern jump, which is not "
              "supported",
              address));
        }
        if (offset + 3 < static_cast<size_t>(data_length)) {
          uint16_t loop_target =
              song_data[offset + 2] | (song_data[offset + 3] << 8);
          const int index = (static_cast<int>(loop_target) - address) / 2;
          if (loop_target >= address && (loop_target - address) % 2 == 0 &&
              index < static_cast<int>(segment_addresses.size())) {
            song.loop_point = index;
          } else {
            return absl::UnimplementedError(absl::StrFormat(
                "Song at $%04X jumps to $%04X, outside its pattern list",
                address, loop_target));
          }
        }
      }
      break;
    }

    segment_addresses.push_back(segment_ptr);
    offset += 2;
  }

  // Note state carried per channel from one pattern to the next.
  std::array<uint8_t, 8> channel_duration{};
  std::array<uint8_t, 8> channel_velocity{};

  // Parse each segment
  for (uint16_t seg_addr : segment_addresses) {
    MusicSegment segment;
    segment.rom_address = seg_addr;

    const uint8_t* seg_data = GetSpcData(rom, seg_addr, bank, nullptr);
    if (!seg_data) {
      // Skip invalid segments
      song.segments.push_back(std::move(segment));
      continue;
    }

    // Each segment has 8 track pointers (16 bytes). The pattern ends when
    // channel 0 reaches its end marker; the other channels just stop being
    // read, so their tracks often have no marker of their own and run on
    // into whatever follows. Read them only up to channel 0's length.
    int pattern_ticks = kMaxPatternTicks;
    for (int ch = 0; ch < 8; ++ch) {
      uint16_t track_addr = seg_data[ch * 2] | (seg_data[ch * 2 + 1] << 8);

      if (track_addr == 0) {
        segment.tracks[ch].is_empty = true;
        continue;
      }

      auto track_result =
          ParseTrackWithState(rom, track_addr, bank, &channel_duration[ch],
                              &channel_velocity[ch],
                              ch == 0 ? kMaxPatternTicks : pattern_ticks);
      if (ch == 0 && track_result.ok())
        pattern_ticks = track_result->duration_ticks;
      if (!track_result.ok()) {
        return absl::DataLossError(absl::StrFormat(
            "Song at $%04X: track $%04X: %s", address, track_addr,
            track_result.status().message()));
      }
      segment.tracks[ch] = std::move(*track_result);
    }

    song.segments.push_back(std::move(segment));
  }

  // Keep every subroutine the song calls so it can be written back with the
  // song. N-SPC subroutines do not nest, but follow calls inside them anyway.
  std::vector<uint16_t> pending;
  auto collect_calls = [&](const MusicTrack& track) {
    for (const auto& event : track.events) {
      if (event.type == TrackEvent::Type::Command &&
          event.command.opcode == 0xEF) {
        const uint16_t target = event.command.GetSubroutineAddress();
        if (!song.subroutines.count(target))
          pending.push_back(target);
      }
    }
  };
  for (const auto& segment : song.segments) {
    for (const auto& track : segment.tracks)
      collect_calls(track);
  }
  while (!pending.empty()) {
    const uint16_t target = pending.back();
    pending.pop_back();
    if (song.subroutines.count(target))
      continue;
    auto sub = ParseTrack(rom, target, bank);
    if (!sub.ok()) {
      return absl::DataLossError(
          absl::StrFormat("Song at $%04X: subroutine $%04X: %s", address,
                          target, sub.status().message()));
    }
    collect_calls(*sub);
    song.subroutines.emplace(target, std::move(*sub));
  }

  return song;
}

absl::StatusOr<std::vector<uint16_t>> SpcParser::ReadSongPointerTable(
    Rom& rom, uint16_t table_address, uint8_t bank, int max_entries) {
  if (!rom.is_loaded()) {
    return absl::FailedPreconditionError("ROM is not loaded");
  }

  int data_length = 0;
  const uint8_t* table_data =
      GetSpcData(rom, table_address, bank, &data_length);
  if (!table_data) {
    return absl::NotFoundError(
        absl::StrFormat("Song pointer table not found at $%04X for bank %d",
                        table_address, bank));
  }

  if (data_length < 2) {
    return absl::InvalidArgumentError(
        "Song pointer table is too small to contain entries");
  }

  std::vector<uint16_t> pointers;
  pointers.reserve(static_cast<size_t>(max_entries));

  // Each entry is a little-endian SPC address.
  // Note: Null entries ($0000) are valid - they indicate "no song at this slot"
  // for that bank. Different banks share the same song table address space but
  // have different songs at each slot.
  int entries_read = 0;
  for (int offset = 0; offset + 1 < data_length && entries_read < max_entries;
       offset += 2) {
    uint16_t entry = table_data[offset] | (table_data[offset + 1] << 8);
    pointers.push_back(entry);
    ++entries_read;
  }

  return pointers;
}

absl::StatusOr<MusicTrack> SpcParser::ParseTrack(Rom& rom, uint16_t address,
                                                 uint8_t bank, int max_ticks) {
  ParseContext ctx;
  ctx.rom = &rom;
  ctx.current_bank = bank;
  ctx.bank_offset = kSoundBankOffsets[bank % 4];
  ctx.max_parse_depth = 100;
  ctx.current_depth = 0;

  return ParseTrackInternal(ctx, address, max_ticks);
}

absl::StatusOr<MusicTrack> SpcParser::ParseTrackWithState(
    Rom& rom, uint16_t address, uint8_t bank, uint8_t* duration,
    uint8_t* velocity, int max_ticks) {
  ParseContext ctx;
  ctx.rom = &rom;
  ctx.current_bank = bank;
  ctx.bank_offset = kSoundBankOffsets[bank % 4];
  ctx.duration = duration ? *duration : 0;
  ctx.velocity = velocity ? *velocity : 0;
  auto result = ParseTrackInternal(ctx, address, max_ticks);
  if (result.ok()) {
    if (duration)
      *duration = ctx.duration;
    if (velocity)
      *velocity = ctx.velocity;
  }
  return result;
}

absl::StatusOr<MusicTrack> SpcParser::ParseTrackInternal(ParseContext& ctx,
                                                         uint16_t address,
                                                         int max_ticks) {
  if (!ctx.rom || !ctx.rom->is_loaded()) {
    return absl::FailedPreconditionError("ROM is not loaded");
  }

  if (address == 0) {
    MusicTrack empty_track;
    empty_track.is_empty = true;
    return empty_track;
  }

  // Check for infinite loop
  if (std::find(ctx.visited_addresses.begin(), ctx.visited_addresses.end(),
                address) != ctx.visited_addresses.end()) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Circular reference detected at $%04X", address));
  }
  ctx.visited_addresses.push_back(address);

  // Check depth limit
  if (ctx.current_depth >= ctx.max_parse_depth) {
    return absl::ResourceExhaustedError("Maximum parse depth exceeded");
  }
  ++ctx.current_depth;

  int data_length = 0;
  const uint8_t* track_data =
      GetSpcData(*ctx.rom, address, ctx.current_bank, &data_length);
  if (!track_data) {
    --ctx.current_depth;
    return absl::NotFoundError(
        absl::StrFormat("Track data not found at $%04X", address));
  }

  MusicTrack track;
  track.rom_address = address;
  track.is_empty = false;

  uint16_t current_tick = 0;
  uint8_t current_duration = ctx.duration;
  uint8_t current_velocity = ctx.velocity;
  bool pending_prefix = false;
  bool pending_velocity = false;
  size_t pos = 0;

  while (pos < static_cast<size_t>(data_length) && current_tick < max_ticks) {
    uint8_t byte = track_data[pos];

    // End of track
    if (byte == kTrackEnd) {
      track.events.push_back(TrackEvent::MakeEnd(current_tick));
      ++pos;  // the end marker is part of the track
      break;
    }

    // Duration byte (< 0x80)
    if (IsDuration(byte)) {
      current_duration = byte;
      pending_prefix = true;
      pending_velocity = false;
      ++pos;

      // Check for velocity byte
      if (pos < static_cast<size_t>(data_length)) {
        uint8_t next = track_data[pos];
        if (IsDuration(next) && next != kTrackEnd) {
          current_velocity = next;
          pending_velocity = true;
          ++pos;
        }
      }
      continue;
    }

    // Note/Rest/Tie (0x80-0xC9)
    if (IsNotePitch(byte)) {
      TrackEvent event;
      event.type = TrackEvent::Type::Note;
      event.tick = current_tick;
      event.rom_offset = address + static_cast<uint16_t>(pos);
      event.note.pitch = byte;
      event.note.duration = current_duration;
      event.note.velocity = current_velocity;
      event.note.has_duration_prefix = pending_prefix;
      event.note.has_velocity_byte = pending_velocity;
      event.note.source_duration = current_duration;
      event.note.source_velocity = current_velocity;
      pending_prefix = pending_velocity = false;

      track.events.push_back(event);

      // Notes, rests and ties each wait one duration (a tie holds the
      // previous note for that long).
      current_tick += current_duration;

      ++pos;
      continue;
    }

    // Command (0xE0-0xFF)
    if (IsCommand(byte)) {
      uint8_t opcode = byte;
      int param_count = GetCommandParamCount(opcode);

      TrackEvent event;
      event.type = TrackEvent::Type::Command;
      event.tick = current_tick;
      event.rom_offset = address + static_cast<uint16_t>(pos);
      event.command.opcode = opcode;

      ++pos;

      // Read parameters
      for (int i = 0; i < param_count && pos < static_cast<size_t>(data_length);
           ++i) {
        event.command.params[i] = track_data[pos];
        ++pos;
      }

      // Handle subroutine calls specially
      if (opcode == 0xEF) {
        uint16_t sub_addr = event.command.GetSubroutineAddress();
        uint8_t repeat = event.command.GetSubroutineRepeatCount();

        // Parse subroutine to calculate duration. It runs with this
        // channel's note state and leaves its own behind.
        ctx.duration = current_duration;
        ctx.velocity = current_velocity;
        auto sub_result =
            ParseSubroutine(ctx, sub_addr, repeat, max_ticks - current_tick);
        if (sub_result.ok()) {
          current_tick += *sub_result;
          current_duration = ctx.duration;
          current_velocity = ctx.velocity;
        }
      }

      track.events.push_back(event);
      continue;
    }

    // Unknown byte, skip
    ++pos;
  }

  track.CalculateDuration();
  track.rom_end = static_cast<uint16_t>(address + pos);
  ctx.duration = current_duration;
  ctx.velocity = current_velocity;
  --ctx.current_depth;
  return track;
}

absl::StatusOr<int> SpcParser::ParseSubroutine(ParseContext& ctx,
                                               uint16_t address,
                                               int repeat_count,
                                               int remaining_ticks) {
  if (repeat_count == 0)
    return 0;

  // Only the call chain counts as circular: the same subroutine may be called
  // any number of times from one track.
  const auto visited = ctx.visited_addresses;
  int total = 0;
  for (int i = 0; i < repeat_count && total < remaining_ticks; ++i) {
    // Each pass starts from the note state the last one left.
    auto track_result =
        ParseTrackInternal(ctx, address, remaining_ticks - total);
    ctx.visited_addresses = visited;
    if (!track_result.ok()) {
      return track_result.status();
    }
    if (track_result->duration_ticks == 0)
      break;  // nothing more will change
    total += track_result->duration_ticks;
  }
  return total;
}

uint32_t SpcParser::SpcAddressToRomOffset(Rom& rom, uint16_t spc_address,
                                          uint8_t bank) {
  // The game's sound data is stored in blocks with headers:
  // [size:2][spc_addr:2][data:size]
  // We search through the blocks to find where the SPC address maps to ROM.
  //
  // ROM Layout (from usdasm disassembly):
  // - Banks 0, 1, 3 (Common, Overworld, Credits) are all contiguous starting
  //   at $19:8000 (PC 0xC8000). The game uploads different portions to ARAM.
  // - Bank 2 (Dungeon) is separate at $1B:8000 (PC 0xD8000).
  //
  // Song table blocks that load to ARAM $D000:
  // - Overworld: PC 0xD1EF5 (within the 0xC8000 region)
  // - Credits:   PC 0xD5380 (within the 0xC8000 region)
  // - Dungeon:   PC 0xD8000 (start of dungeon region)

  // Detect SMC header (ROM size % 0x8000 == 0x200 means header present)
  size_t rom_size = rom.size();
  uint32_t header_offset = (rom_size % 0x8000 == 0x200) ? 0x200 : 0;

  uint32_t bank_offset = 0;

  // Get bank base offset for block search
  // Note: Banks 1 and 3 both have blocks that load to $D000, so we need to
  // start searching from the correct block for each bank.
  switch (bank) {
    case 0:
      // Bank 0 (common/SPC program): Search from start of common region
      bank_offset = 0xC8000 + header_offset;
      break;
    case 1:
      // Bank 1 (Overworld): Song table block starts at 0xD1EF5
      // (from usdasm: $1A:9EF5 -> PC 0xD1EF5)
      bank_offset = 0xD1EF5 + header_offset;
      break;
    case 2:
      // Bank 2 (Dungeon): Separate region at 0xD8000
      // (from usdasm: $1B:8000 -> PC 0xD8000)
      bank_offset = 0xD8000 + header_offset;
      break;
    case 3:
      // Bank 3 (Credits): Song table block starts at 0xD5380
      // (from usdasm: $1A:D380 -> PC 0xD5380)
      bank_offset = 0xD5380 + header_offset;
      break;
    default:
      bank_offset = 0xC8000 + header_offset;
      break;
  }

  // Validate bank offset
  if (bank_offset >= rom_size) {
    return 0;
  }

  // Search through the bank's block table
  uint32_t rom_ptr = bank_offset;
  const uint8_t* rom_data = rom.data();

  for (int iterations = 0; iterations < 1000; ++iterations) {  // Safety limit
    if (rom_ptr + 4 >= rom_size)
      break;

    uint16_t block_size = rom_data[rom_ptr] | (rom_data[rom_ptr + 1] << 8);
    uint16_t block_addr = rom_data[rom_ptr + 2] | (rom_data[rom_ptr + 3] << 8);

    // End of table (size 0 or invalid)
    if (block_size == 0 || block_size > 0x10000)
      break;

    rom_ptr += 4;

    // Check if address falls within this block
    if (spc_address >= block_addr && spc_address < block_addr + block_size) {
      return rom_ptr + (spc_address - block_addr);
    }

    rom_ptr += block_size;
  }

  // Not found in specified bank, try bank 0 (common data)
  if (bank != 0) {
    return SpcAddressToRomOffset(rom, spc_address, 0);
  }

  return 0;  // Not found
}

const uint8_t* SpcParser::GetSpcData(Rom& rom, uint16_t spc_address,
                                     uint8_t bank, int* out_length) {
  uint32_t rom_offset = SpcAddressToRomOffset(rom, spc_address, bank);
  if (rom_offset == 0 || rom_offset >= rom.size()) {
    if (out_length)
      *out_length = 0;
    return nullptr;
  }

  // Calculate remaining length (rough estimate)
  if (out_length) {
    // Return a safe default length
    const auto remaining =
        static_cast<size_t>(rom.size()) - static_cast<size_t>(rom_offset);
    *out_length = static_cast<int>(
        (std::min)(static_cast<size_t>(0x1000), remaining));
  }

  return rom.data() + rom_offset;
}

}  // namespace music
}  // namespace zelda3
}  // namespace yaze
