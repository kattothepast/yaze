#include "zelda3/music/song_bank_layout.h"

#include <algorithm>
#include <array>
#include <set>

#include "absl/strings/str_format.h"
#include "rom/rom.h"
#include "zelda3/music/song_data.h"
#include "zelda3/music/spc_parser.h"

namespace yaze {
namespace zelda3 {
namespace music {

// =============================================================================
// AramRanges
// =============================================================================

void AramRanges::Add(uint32_t begin, uint32_t end) {
  if (begin >= end)
    return;
  std::vector<std::pair<uint32_t, uint32_t>> merged;
  merged.reserve(ranges_.size() + 1);
  bool placed = false;
  for (const auto& r : ranges_) {
    if (r.second < begin) {
      merged.push_back(r);
    } else if (end < r.first) {
      if (!placed) {
        merged.emplace_back(begin, end);
        placed = true;
      }
      merged.push_back(r);
    } else {
      begin = std::min(begin, r.first);
      end = std::max(end, r.second);
    }
  }
  if (!placed)
    merged.emplace_back(begin, end);
  ranges_ = std::move(merged);
}

void AramRanges::Add(const AramRanges& other) {
  for (const auto& r : other.ranges_)
    Add(r.first, r.second);
}

void AramRanges::Subtract(const AramRanges& other) {
  std::vector<std::pair<uint32_t, uint32_t>> out;
  for (auto r : ranges_) {
    for (const auto& cut : other.ranges_) {
      if (cut.second <= r.first || cut.first >= r.second)
        continue;
      if (cut.first > r.first)
        out.emplace_back(r.first, cut.first);
      r.first = std::max(r.first, cut.second);
      if (r.first >= r.second)
        break;
    }
    if (r.first < r.second)
      out.push_back(r);
  }
  ranges_ = std::move(out);
}

bool AramRanges::Contains(uint32_t address) const {
  for (const auto& r : ranges_) {
    if (address >= r.first && address < r.second)
      return true;
  }
  return false;
}

uint32_t AramRanges::Total() const {
  uint32_t total = 0;
  for (const auto& r : ranges_)
    total += r.second - r.first;
  return total;
}

// =============================================================================
// SongBankLayout
// =============================================================================

namespace {

constexpr int kMaxBlocks = 64;
constexpr int kMaxTableEntries = 64;

absl::StatusOr<std::vector<SongBankLayout::Block>> ReadChain(const Rom& rom,
                                                             uint32_t pc) {
  std::vector<SongBankLayout::Block> blocks;
  for (int i = 0; i < kMaxBlocks; ++i) {
    if (pc + 4 > rom.size())
      return absl::OutOfRangeError("SPC upload chain runs past the ROM end");
    const uint8_t* p = rom.data() + pc;
    const uint16_t length = static_cast<uint16_t>(p[0] | (p[1] << 8));
    const uint16_t aram = static_cast<uint16_t>(p[2] | (p[3] << 8));
    if (length == 0)
      return blocks;
    if (pc + 4 + length > rom.size())
      return absl::OutOfRangeError("SPC upload block runs past the ROM end");
    blocks.push_back({aram, length, pc + 4});
    pc += 4 + length;
  }
  return absl::DataLossError("SPC upload chain has no terminator");
}

// Every byte the song uses: its pattern list, patterns, tracks and
// subroutines, as far as the driver reads them.
AramRanges Footprint(const MusicSong& song, uint16_t address) {
  AramRanges used;
  used.Add(address, address + 2u * song.segments.size() +
                        (song.HasLoop() ? 4u : 2u));
  for (const auto& segment : song.segments) {
    used.Add(segment.rom_address, segment.rom_address + 16u);
    for (const auto& track : segment.tracks) {
      if (track.rom_address != 0)
        used.Add(track.rom_address,
                 std::max(track.rom_end, track.rom_address));
    }
  }
  for (const auto& [sub_address, sub] : song.subroutines)
    used.Add(sub_address, std::max(sub.rom_end, sub_address));
  return used;
}

}  // namespace

absl::StatusOr<SongBankLayout> SongBankLayout::Read(Rom& rom,
                                                    uint32_t chain_pc,
                                                    uint32_t common_chain_pc,
                                                    uint16_t table_aram,
                                                    uint8_t spc_bank,
                                                    int table_entries) {
  SongBankLayout layout;
  layout.chain_pc = chain_pc;
  layout.table_aram = table_aram;
  auto bank = ReadChain(rom, chain_pc);
  if (!bank.ok())
    return bank.status();
  auto common = ReadChain(rom, common_chain_pc);
  if (!common.ok())
    return common.status();
  layout.blocks = *bank;
  // The overworld bank is the tail of the common chain; keep only the blocks
  // that come before it.
  for (const auto& b : *common) {
    if (b.data_pc >= chain_pc + 4)
      break;
    layout.common_blocks.push_back(b);
  }
  if (layout.blocks.empty() || layout.blocks.front().aram != table_aram) {
    return absl::DataLossError(absl::StrFormat(
        "Song bank at PC $%06X does not start with the $%04X song table",
        chain_pc, table_aram));
  }

  // The driver indexes the table by song id; its size is fixed per bank.
  const auto& main = layout.blocks.front();
  if (table_entries <= 0 || table_entries > kMaxTableEntries ||
      table_aram < main.aram ||
      table_aram + 2u * table_entries > main.aram + main.length) {
    return absl::DataLossError(absl::StrFormat(
        "Song table at $%04X (%d entries) is not inside the bank's first "
        "block",
        table_aram, table_entries));
  }
  const uint8_t* bytes = rom.data() + main.data_pc;
  for (int i = 0; i < table_entries; ++i) {
    const uint32_t at = table_aram + 2u * i - main.aram;
    layout.table.push_back(
        static_cast<uint16_t>(bytes[at] | (bytes[at + 1] << 8)));
  }
  const uint32_t table_end = table_aram + 2u * table_entries;
  for (uint16_t entry : layout.table) {
    if (entry >= table_aram && entry < table_end) {
      return absl::DataLossError(absl::StrFormat(
          "Song table entry $%04X points into the table itself", entry));
    }
  }

  AramRanges outside;
  outside.Add(0, 0x10000);
  for (const auto& b : layout.blocks) {
    AramRanges block;
    block.Add(b.aram, b.aram + static_cast<uint32_t>(b.length));
    outside.Subtract(block);
  }

  AramRanges referenced;
  referenced.Add(table_aram, table_aram + 2u * layout.table.size());
  for (uint16_t entry : layout.table) {
    if (entry == 0 || !layout.InBank(entry) || layout.footprints.count(entry))
      continue;
    auto song = SpcParser::ParseSong(rom, entry, spc_bank);
    if (!song.ok()) {
      return absl::DataLossError(absl::StrFormat(
          "Song at $%04X: %s", entry, song.status().message()));
    }
    // Only this bank's bytes are ours to rewrite.
    AramRanges used = Footprint(*song, entry);
    used.Subtract(outside);
    referenced.Add(used);
    layout.footprints.emplace(entry, std::move(used));
  }

  for (const auto& b : layout.blocks)
    layout.unreferenced.Add(b.aram, b.aram + static_cast<uint32_t>(b.length));
  layout.unreferenced.Subtract(referenced);
  return layout;
}

bool SongBankLayout::InBank(uint32_t aram) const {
  for (const auto& b : blocks) {
    if (aram >= b.aram && aram < b.aram + static_cast<uint32_t>(b.length))
      return true;
  }
  return false;
}

std::optional<SongBankLayout::Block> SongBankLayout::CommonBlockFor(
    uint16_t aram) const {
  for (const auto& b : common_blocks) {
    if (aram >= b.aram && aram < b.aram + static_cast<uint32_t>(b.length))
      return b;
  }
  return std::nullopt;
}

std::optional<uint32_t> SongBankLayout::PcFor(uint16_t aram) const {
  for (const auto& b : blocks) {
    if (aram >= b.aram && aram < b.aram + static_cast<uint32_t>(b.length))
      return b.data_pc + (aram - b.aram);
  }
  return std::nullopt;
}

uint32_t SongBankLayout::Capacity() const {
  uint32_t total = 0;
  for (const auto& b : blocks)
    total += b.length;
  return total;
}

// =============================================================================
// Planning a save
// =============================================================================

namespace {

struct PoolBlob {
  std::vector<uint8_t> bytes;
  std::vector<SongBlob::Ref> refs;  // targets are pool indices
  int64_t address = -1;
};

}  // namespace

BankWritePlan PlanBankWrite(const SongBankLayout& layout,
                            const BankSaveRequest& request) {
  BankWritePlan plan;
  plan.capacity_bytes = layout.Capacity();
  plan.table = layout.table;
  const int entries = static_cast<int>(layout.table.size());

  // Which entries get new data, and which aliases follow them.
  std::map<int, const SongImage*> saved;
  for (const auto& [index, image] : request.songs) {
    if (index < 0 || index >= entries) {
      plan.error = absl::StrFormat(
          "Song table has %d entries; there is no slot for song %d", entries,
          index + 1);
      return plan;
    }
    const uint16_t old = layout.table[index];
    if (old != 0 && !layout.InBank(old)) {
      plan.error = absl::StrFormat(
          "Song %d lives outside this bank ($%04X) and is saved separately",
          index + 1, old);
      return plan;
    }
    saved[index] = image;
  }
  const std::set<int> editor(request.editor_indices.begin(),
                             request.editor_indices.end());
  std::map<int, int> follows;  // alias index -> saved index
  for (int k = 0; k < entries; ++k) {
    if (saved.count(k) || editor.count(k) || layout.table[k] == 0)
      continue;
    for (const auto& [index, image] : saved) {
      if (layout.table[index] == layout.table[k]) {
        follows[k] = index;
        break;
      }
    }
  }

  // Bytes that stay: every song still pointed at.
  AramRanges pinned;
  AramRanges freed;
  for (int k = 0; k < entries; ++k) {
    auto it = layout.footprints.find(layout.table[k]);
    if (it == layout.footprints.end())
      continue;
    if (saved.count(k) || follows.count(k))
      freed.Add(it->second);
    else
      pinned.Add(it->second);
  }
  AramRanges free = freed;
  if (request.reclaim_unreferenced)
    free.Add(layout.unreferenced);
  free.Subtract(pinned);
  plan.available_bytes = free.Total();

  // Pool every saved song's blobs, sharing identical ones.
  std::vector<PoolBlob> pool;
  std::map<std::pair<std::vector<uint8_t>, std::vector<int64_t>>, int> shared;
  std::map<int, int> song_root;  // table index -> pool index
  for (const auto& [index, image] : saved) {
    const size_t n = image->blobs.size();
    std::vector<int> local(n, -1);
    std::vector<bool> created(n, false);
    for (size_t i = 0; i < n; ++i) {
      const auto& blob = image->blobs[i];
      std::vector<int64_t> key_refs;
      bool canonical = true;
      for (const auto& ref : blob.refs) {
        int64_t target;
        if (ref.target == static_cast<int>(i)) {
          target = -2;  // itself
        } else if (local[ref.target] >= 0) {
          target = local[ref.target];
        } else {
          canonical = false;  // refers ahead: keep it unshared
          break;
        }
        key_refs.insert(key_refs.end(), {ref.offset, target, ref.target_offset});
      }
      auto key = std::make_pair(blob.bytes, key_refs);
      if (canonical) {
        auto it = shared.find(key);
        if (it != shared.end()) {
          local[i] = it->second;
          continue;
        }
      }
      local[i] = static_cast<int>(pool.size());
      created[i] = true;
      pool.push_back({blob.bytes, blob.refs, -1});  // refs still local
      if (canonical)
        shared.emplace(std::move(key), local[i]);
    }
    for (size_t i = 0; i < n; ++i) {
      if (!created[i])
        continue;
      for (auto& ref : pool[local[i]].refs)
        ref.target = local[ref.target];
    }
    song_root[index] = local[image->root];
  }
  for (const auto& blob : pool)
    plan.needed_bytes += static_cast<uint32_t>(blob.bytes.size());

  // Place the largest pieces first, each in the first gap that holds it.
  // Gaps never cross from one upload block into another.
  std::vector<std::pair<uint32_t, uint32_t>> gaps;
  for (const auto& b : layout.blocks) {
    AramRanges block;
    block.Add(b.aram, b.aram + static_cast<uint32_t>(b.length));
    AramRanges in_block = free;
    AramRanges outside;
    outside.Add(0, 0x10000);
    outside.Subtract(block);
    in_block.Subtract(outside);
    for (const auto& g : in_block.ranges())
      gaps.push_back(g);
  }
  std::vector<int> order(pool.size());
  for (size_t i = 0; i < pool.size(); ++i)
    order[i] = static_cast<int>(i);
  std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
    return pool[a].bytes.size() > pool[b].bytes.size();
  });
  uint32_t placed_bytes = 0;
  for (int index : order) {
    const uint32_t size = static_cast<uint32_t>(pool[index].bytes.size());
    for (auto& gap : gaps) {
      if (gap.second - gap.first >= size) {
        pool[index].address = gap.first;
        gap.first += size;
        placed_bytes += size;
        break;
      }
    }
  }
  plan.used_bytes = 2u * static_cast<uint32_t>(entries) + pinned.Total() +
                    placed_bytes;
  for (const auto& blob : pool) {
    if (blob.address < 0) {
      plan.error = absl::StrFormat(
          "The edited songs need %u bytes but only %u are free in this bank%s",
          plan.needed_bytes, plan.available_bytes,
          plan.needed_bytes <= plan.available_bytes
              ? " (the free space is split into pieces too small to use)"
              : "");
      return plan;
    }
  }

  // Bytes for each placed blob, pointers filled in.
  for (auto& blob : pool) {
    std::vector<uint8_t> bytes = blob.bytes;
    for (const auto& ref : blob.refs) {
      const uint16_t value = static_cast<uint16_t>(
          pool[ref.target].address + ref.target_offset);
      bytes[ref.offset] = value & 0xFF;
      bytes[ref.offset + 1] = value >> 8;
    }
    const auto pc = layout.PcFor(static_cast<uint16_t>(blob.address));
    plan.writes.emplace_back(*pc, std::move(bytes));
  }

  // Song table: saved songs and their aliases point at the new data.
  for (const auto& [index, root] : song_root) {
    const uint16_t address = static_cast<uint16_t>(pool[root].address);
    plan.song_address[index] = address;
    plan.table[index] = address;
  }
  for (const auto& [alias, index] : follows)
    plan.table[alias] = plan.song_address[index];
  const auto table_pc = layout.PcFor(layout.table_aram);
  for (int k = 0; k < entries; ++k) {
    if (plan.table[k] == layout.table[k])
      continue;
    plan.writes.emplace_back(
        *table_pc + 2u * k,
        std::vector<uint8_t>{static_cast<uint8_t>(plan.table[k] & 0xFF),
                             static_cast<uint8_t>(plan.table[k] >> 8)});
  }
  std::sort(plan.writes.begin(), plan.writes.end());
  plan.fits = true;
  return plan;
}

}  // namespace music
}  // namespace zelda3
}  // namespace yaze
