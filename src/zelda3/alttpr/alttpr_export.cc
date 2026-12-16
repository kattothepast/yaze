#include "zelda3/alttpr/alttpr_export.h"

#include <algorithm>
#include <map>
#include <set>

#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "rom/rom.h"
#include "zelda3/alttpr/alttpr_base.h"
#include "zelda3/overworld/overworld_allocation.h"
#include "zelda3/overworld/overworld_terrain_io.h"

namespace yaze::zelda3::alttpr {

namespace {

using Quad = std::array<uint16_t, 4>;

uint16_t Word(std::span<const uint8_t> rom, uint32_t pc) {
  return static_cast<uint16_t>(rom[pc] | (rom[pc + 1] << 8));
}

uint32_t StreamPc(std::span<const uint8_t> rom, uint32_t slot) {
  const uint32_t pointer = rom[slot] | (rom[slot + 1] << 8) |
                           (rom[slot + 2] << 16);
  return ((pointer >> 16) & 0x7F) * 0x8000 + (pointer & 0x7FFF);
}

// The terrain stream regions of the JP base: the streams themselves, then
// the free bytes after them in each bank.
std::vector<rom::WriteRange> BaseStreamRegions() {
  return {{0x58000, 0x5FE49, "bank $0B streams"},
          {0x5FE49, 0x5FE70, "bank $0B free"},
          {0x60000, 0x640AB, "bank $0C streams"},
          {0x640AB, 0x64100, "bank $0C free"}};
}

// Where in a world grid screen @p map starts, and which grid holds it.
struct ScreenOrigin {
  int world;
  int x;
  int y;
};
ScreenOrigin OriginOf(int map) {
  const int local = map % 64;
  return {map / 64, (local % 8) * 32, (local / 8) * 32};
}

OverworldBlockset& Grid(OverworldMapTiles& tiles, int world) {
  return world == 0 ? tiles.light_world
                    : (world == 1 ? tiles.dark_world : tiles.special_world);
}
const OverworldBlockset& Grid(const OverworldMapTiles& tiles, int world) {
  return world == 0 ? tiles.light_world
                    : (world == 1 ? tiles.dark_world : tiles.special_world);
}

absl::StatusOr<Quad> QuadAt(const OverworldMapTiles& tiles, int map, int x,
                            int y) {
  const auto o = OriginOf(map);
  const auto& grid = Grid(tiles, o.world);
  const int gx = o.x + 2 * x;
  const int gy = o.y + 2 * y;
  if (static_cast<int>(grid.size()) <= gx + 1 ||
      static_cast<int>(grid[gx].size()) <= gy + 1 ||
      static_cast<int>(grid[gx + 1].size()) <= gy + 1) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Screen $%02X is missing from the tile grid", map));
  }
  return Quad{grid[gx][gy], grid[gx + 1][gy], grid[gx][gy + 1],
              grid[gx + 1][gy + 1]};
}

void PutWords(std::vector<uint8_t>& out, uint32_t pc,
              std::initializer_list<uint16_t> words) {
  for (uint16_t w : words) {
    out[pc++] = static_cast<uint8_t>(w);
    out[pc++] = static_cast<uint8_t>(w >> 8);
  }
}

// A changed byte of a terrain pointer or map32 load operand is fine while
// the address keeps a FastROM bank, as the base made them.
bool AddressStaysFastRom(std::span<const uint8_t> edited, uint32_t pc) {
  const auto& addresses = RewritableLongAddresses();
  auto it = std::upper_bound(addresses.begin(), addresses.end(), pc);
  if (it == addresses.begin())
    return false;
  const uint32_t start = *(it - 1);
  return pc < start + 3 && (edited[start + 2] & 0x80) != 0;
}

// The SPC upload loaders' immediate operands (low, high and bank bytes of
// each chain's address, see music::kSpcLoaders): a relocated music pack
// repoints them, keeping FastROM banks.
bool SpcLoaderOperandStaysFastRom(std::span<const uint8_t> edited,
                                  uint32_t pc) {
  static constexpr uint32_t kLoaders[4] = {0x0902, 0x0914, 0x0926, 0x0932};
  for (uint32_t lo : kLoaders) {
    if (pc == lo || pc == lo + 4 || pc == lo + 8)
      return edited.size() > lo + 8 && (edited[lo + 8] & 0x80) != 0;
  }
  return false;
}

}  // namespace

absl::StatusOr<JpTerrain> ReadJpTerrain(std::span<const uint8_t> rom) {
  if (rom.size() < 0x80000) {
    return absl::InvalidArgumentError("ROM is too small for JP terrain");
  }
  JpTerrain t;
  // Follow the loads in ParseMap32Definition to the tables.
  for (int table = 0; table < 4; ++table) {
    uint32_t first = 0;
    for (int k = 0; k < 6; ++k) {
      const uint32_t pc = jp::kMap32LoadCode[table] + jp::kMap32LoadOffsets[k];
      const uint32_t snes = rom[pc + 1] | (rom[pc + 2] << 8) |
                            (rom[pc + 3] << 16);
      if (rom[pc] != 0xBF || (k == 0 ? false : snes != first + k)) {
        return absl::DataLossError(absl::StrFormat(
            "The map32 load at $%06X is not the expected LDA.l", pc));
      }
      if (k == 0)
        first = snes;
    }
    t.map32_pc[table] = ((first >> 16) & 0x7F) * 0x8000 + (first & 0x7FFF);
  }
  int count = 0;
  if (t.map32_pc == jp::kMap32Pc) {
    count = jp::kMap32Count;
  } else if (t.map32_pc == jp::kExpandedMap32Pc) {
    count = jp::kExpandedMap32Count;
    t.map32_expanded = true;
  } else {
    return absl::DataLossError(
        "The map32 tables are somewhere this exporter does not know");
  }
  t.map32.resize(count);
  for (int table = 0; table < 4; ++table) {
    for (int group = 0; group < count / 4; ++group) {
      const uint8_t* b = rom.data() + t.map32_pc[table] + group * 6;
      const uint8_t high[4] = {static_cast<uint8_t>(b[4] >> 4),
                               static_cast<uint8_t>(b[4] & 0x0F),
                               static_cast<uint8_t>(b[5] >> 4),
                               static_cast<uint8_t>(b[5] & 0x0F)};
      for (int k = 0; k < 4; ++k)
        t.map32[group * 4 + k][table] =
            static_cast<uint16_t>(b[k] | (high[k] << 8));
    }
  }
  t.pages.resize(jp::kMapCount);
  for (int map = 0; map < jp::kMapCount; ++map) {
    std::array<std::vector<uint8_t>, 2> planes;
    for (int plane = 0; plane < 2; ++plane) {
      const uint32_t slot =
          (plane == 0 ? jp::kMapPointersHigh : jp::kMapPointersLow) + 3 * map;
      const uint32_t pc = StreamPc(rom, slot);
      const size_t limit =
          std::min<size_t>(rom.size(), (pc / 0x8000 + 1) * 0x8000);
      auto scan = ScanMapStream(rom.data(), limit, pc, 256);
      if (!scan.error.empty() || !scan.terminated ||
          scan.decoded_bytes != 256) {
        return absl::DataLossError(absl::StrFormat(
            "Screen $%02X: terrain stream at $%06X does not decode (%s)", map,
            pc, scan.error));
      }
      planes[plane] = std::move(scan.decoded);
    }
    for (int i = 0; i < 256; ++i) {
      const uint16_t id =
          static_cast<uint16_t>((planes[0][i] << 8) | planes[1][i]);
      if (id >= t.map32.size()) {
        return absl::DataLossError(absl::StrFormat(
            "Screen $%02X uses map32 id %d, past the table", map, id));
      }
      t.pages[map][i] = id;
    }
  }
  t.map16.resize(jp::kMap16Capacity);
  for (int i = 0; i < jp::kMap16Capacity; ++i) {
    const uint32_t pc = jp::kMap16Pc + i * 8;
    t.map16[i] = {Word(rom, pc), Word(rom, pc + 2), Word(rom, pc + 4),
                  Word(rom, pc + 6)};
  }
  return t;
}

OverworldMapTiles TerrainTiles(const JpTerrain& terrain) {
  OverworldMapTiles tiles;
  for (int world = 0; world < 3; ++world)
    Grid(tiles, world).assign(512, std::vector<uint16_t>(512, 0));
  for (int map = 0; map < static_cast<int>(terrain.pages.size()); ++map) {
    const auto o = OriginOf(map);
    auto& grid = Grid(tiles, o.world);
    for (int y = 0; y < 16; ++y) {
      for (int x = 0; x < 16; ++x) {
        const auto& d = terrain.map32[terrain.pages[map][y * 16 + x]];
        const int gx = o.x + 2 * x;
        const int gy = o.y + 2 * y;
        grid[gx][gy] = d[0];
        grid[gx + 1][gy] = d[1];
        grid[gx][gy + 1] = d[2];
        grid[gx + 1][gy + 1] = d[3];
      }
    }
  }
  return tiles;
}

absl::StatusOr<std::vector<uint8_t>> ExportTerrain(
    std::span<const uint8_t> base, const OverworldMapTiles& tiles,
    std::span<const gfx::Tile16> tile16, const TerrainExportOptions& options,
    TerrainExportReport* report) {
  auto terrain_or = ReadJpTerrain(base);
  if (!terrain_or.ok())
    return terrain_or.status();
  JpTerrain& terrain = *terrain_or;
  TerrainExportReport local_report;
  TerrainExportReport& rep = report ? *report : local_report;
  rep = {};
  std::vector<uint8_t> out(base.begin(), base.end());

  // Tile16 definitions, in place.
  const int tile16_limit =
      std::min<int>(jp::kMap16Capacity, static_cast<int>(tile16.size()));
  for (int i = 0; i < tile16_limit; ++i) {
    const auto& t = tile16[i];
    const Quad words = {gfx::TileInfoToShort(t.tile0_),
                        gfx::TileInfoToShort(t.tile1_),
                        gfx::TileInfoToShort(t.tile2_),
                        gfx::TileInfoToShort(t.tile3_)};
    if (words == terrain.map16[i])
      continue;
    PutWords(out, jp::kMap16Pc + i * 8,
             {words[0], words[1], words[2], words[3]});
    ++rep.changed_tile16;
  }

  // Map32 ids: keep each screen's id where it still fits, else reuse one
  // that describes the block, else claim one no screen uses any more.
  const int base_count = static_cast<int>(terrain.map32.size());
  std::multimap<Quad, uint16_t> by_quad;
  for (int id = 0; id < base_count; ++id)
    by_quad.emplace(terrain.map32[id], static_cast<uint16_t>(id));
  std::vector<Map32Page> pages = terrain.pages;
  std::map<Quad, std::vector<std::pair<int, int>>> pending;
  for (int map = 0; map < jp::kMapCount; ++map) {
    for (int y = 0; y < 16; ++y) {
      for (int x = 0; x < 16; ++x) {
        auto quad = QuadAt(tiles, map, x, y);
        if (!quad.ok())
          return quad.status();
        for (uint16_t t : *quad) {
          if (t >= tile16_limit) {
            return absl::OutOfRangeError(absl::StrFormat(
                "Screen $%02X uses tile16 $%03X; the base holds %d", map, t,
                tile16_limit));
          }
        }
        const int at = y * 16 + x;
        if (terrain.map32[pages[map][at]] == *quad)
          continue;
        auto found = by_quad.find(*quad);
        if (found != by_quad.end()) {
          pages[map][at] = found->second;
        } else {
          pending[*quad].push_back({map, at});
        }
      }
    }
  }
  std::vector<bool> waiting(jp::kMapCount * 256, false);
  for (const auto& [quad, uses] : pending) {
    for (const auto& [map, at] : uses)
      waiting[map * 256 + at] = true;
  }
  std::vector<bool> used(base_count, false);
  for (int map = 0; map < jp::kMapCount; ++map) {
    for (int at = 0; at < 256; ++at) {
      if (!waiting[map * 256 + at])
        used[pages[map][at]] = true;
    }
  }
  const int free_ids =
      static_cast<int>(std::count(used.begin(), used.end(), false));
  const bool expand =
      !terrain.map32_expanded &&
      (options.map32_expansion == Map32Expansion::kAlways ||
       (options.map32_expansion == Map32Expansion::kWhenNeeded &&
        static_cast<int>(pending.size()) > free_ids));
  if (expand) {
    terrain.map32.resize(jp::kExpandedMap32Count, Quad{0, 0, 0, 0});
    used.resize(jp::kExpandedMap32Count, false);
    rep.map32_expanded = true;
  }
  const int capacity = static_cast<int>(terrain.map32.size());
  int next = 0;
  for (const auto& [quad, uses] : pending) {
    while (next < capacity && used[next])
      ++next;
    if (next >= capacity) {
      return absl::ResourceExhaustedError(absl::StrFormat(
          "The edits need %zu new map32 blocks but only %d are free in the "
          "table of %d%s",
          pending.size(), free_ids, capacity,
          terrain.map32_expanded || expand
              ? ""
              : " (allow relocating the tables for 2088 more)"));
    }
    terrain.map32[next] = quad;
    used[next] = true;
    for (const auto& [map, at] : uses)
      pages[map][at] = static_cast<uint16_t>(next);
  }

  // Map32 definitions, rewritten per packed group of four. Relocated tables
  // are written whole, and the loads pointed at them.
  auto original = ReadJpTerrain(base);
  if (!original.ok())
    return original.status();
  std::set<int> groups;
  for (int id = 0; id < capacity; ++id) {
    const bool changed = id < static_cast<int>(original->map32.size())
                             ? terrain.map32[id] != original->map32[id]
                             : used[id];
    if (changed) {
      groups.insert(id / 4);
      ++rep.changed_map32;
    }
  }
  const auto& table_pc = expand ? jp::kExpandedMap32Pc : terrain.map32_pc;
  if (expand) {
    for (int group = 0; group < capacity / 4; ++group)
      groups.insert(group);
    for (int table = 0; table < 4; ++table) {
      const uint32_t pc = table_pc[table];
      const uint32_t snes =
          0x800000 | ((pc / 0x8000) << 16) | 0x8000 | (pc & 0x7FFF);
      for (int k = 0; k < 6; ++k) {
        const uint32_t at =
            jp::kMap32LoadCode[table] + jp::kMap32LoadOffsets[k] + 1;
        const uint32_t value = snes + k;
        out[at] = static_cast<uint8_t>(value);
        out[at + 1] = static_cast<uint8_t>(value >> 8);
        out[at + 2] = static_cast<uint8_t>(value >> 16);
      }
    }
  }
  for (int group : groups) {
    for (int table = 0; table < 4; ++table) {
      uint8_t* b = out.data() + table_pc[table] + group * 6;
      uint16_t v[4];
      for (int k = 0; k < 4; ++k)
        v[k] = terrain.map32[group * 4 + k][table];
      for (int k = 0; k < 4; ++k)
        b[k] = static_cast<uint8_t>(v[k]);
      b[4] = static_cast<uint8_t>(((v[0] >> 8) << 4) | ((v[1] >> 8) & 0x0F));
      b[5] = static_cast<uint8_t>(((v[2] >> 8) << 4) | ((v[3] >> 8) & 0x0F));
    }
  }

  // Streams and pointers.
  for (int map = 0; map < jp::kMapCount; ++map) {
    if (pages[map] != terrain.pages[map])
      rep.changed_screens.push_back(map);
  }
  if (rep.changed_screens.empty())
    return out;
  OverworldTerrainStorage storage;
  storage.high_table_pc = jp::kMapPointersHigh;
  storage.low_table_pc = jp::kMapPointersLow;
  storage.map_count = jp::kMapCount;
  storage.stream_regions = BaseStreamRegions();
  if (terrain.map32_expanded || expand) {
    // Nothing reads the vanilla tables once the loads point elsewhere.
    storage.stream_regions.push_back(
        {jp::kMap32Pc[0], jp::kMap32Pc[1] + 0x33C0, "old map32 tables ($03)"});
    storage.stream_regions.push_back(
        {jp::kMap32Pc[2], jp::kMap32Pc[3] + 0x33C0, "old map32 tables ($04)"});
  }
  const uint32_t tables_begin = jp::kExpandedMap32Pc[0];
  const uint32_t tables_end = jp::kExpandedMap32Pc[3] + 0x4000;
  for (const auto& region : options.extra_stream_regions) {
    if ((terrain.map32_expanded || expand) && region.start < tables_end &&
        region.end > tables_begin)
      continue;
    if (region.end > base.size() || region.start >= region.end) {
      return absl::InvalidArgumentError(
          absl::StrFormat("Stream region %s is not in the ROM", region.label));
    }
    for (uint32_t pc = region.start; pc < region.end; ++pc) {
      if (base[pc] != 0x00 && base[pc] != 0xFF) {
        return absl::FailedPreconditionError(absl::StrFormat(
            "Stream region %s holds data at $%06X", region.label, pc));
      }
    }
    storage.stream_regions.push_back(region);
  }
  // Every region holds only terrain streams or blank bytes, so whatever no
  // surviving pointer covers can be reused.
  storage.stream_regions_exclusive = true;
  Rom scratch;
  Rom::LoadOptions load;
  load.strip_header = false;
  load.load_resource_labels = false;
  auto status = scratch.LoadFromData(out, load);
  if (!status.ok())
    return status;
  std::vector<OverworldTerrainPage> wanted(pages.begin(), pages.end());
  auto plan = PlanOverworldTerrainSave(scratch, storage, wanted);
  if (!plan.ok()) {
    if (absl::IsResourceExhausted(plan.status())) {
      return absl::ResourceExhaustedError(
          "The edited screens do not fit the base's terrain space or the "
          "extra regions given for it");
    }
    return plan.status();
  }
  const rom::PcRanges& pointer_tables = TerrainPointerTables();
  for (const auto& write : plan->writes) {
    std::copy(write.after.begin(), write.after.end(), out.begin() + write.pc);
    const bool pointer = std::any_of(
        pointer_tables.begin(), pointer_tables.end(), [&](const auto& r) {
          return write.pc >= r.first && write.pc < r.second;
        });
    if (!pointer)
      ++rep.moved_streams;
  }
  return out;
}

const rom::PcRanges& MusicRegions() {
  static const rom::PcRanges kRegions = {
      {0xC8000, 0xD5337},  // common and overworld chains
      {0xD5380, 0xD7424},  // credits chain
      {0xD8000, 0xDB1D7},  // dungeon chain
  };
  return kRegions;
}

size_t ExportMusic(std::span<const uint8_t> view_before,
                   std::span<const uint8_t> view, std::vector<uint8_t>& out) {
  size_t copied = 0;
  for (const auto& [begin, end] : MusicRegions()) {
    for (uint32_t pc = begin; pc < end && pc < view.size() &&
                              pc < view_before.size() && pc < out.size();
         ++pc) {
      if (view[pc] != view_before[pc] && out[pc] != view[pc]) {
        out[pc] = view[pc];
        ++copied;
      }
    }
  }
  return copied;
}

absl::StatusOr<PatchExport> MakeBasePatch(
    std::span<const uint8_t> base, std::span<const uint8_t> edited,
    const std::vector<std::string>& header) {
  if (base.size() != edited.size()) {
    return absl::InvalidArgumentError("The edited ROM changed size");
  }
  // Bytes the base owns; its long addresses may change if they stay FastROM.
  auto in = [](const rom::PcRanges& ranges, uint32_t pc) {
    return std::any_of(ranges.begin(), ranges.end(), [pc](const auto& r) {
      return pc >= r.first && pc < r.second;
    });
  };
  std::vector<std::string> conflicts;
  size_t changed = 0;
  for (uint32_t pc = 0; pc < base.size(); ++pc) {
    if (base[pc] == edited[pc])
      continue;
    ++changed;
    if (!in(BaseRomFootprint(), pc))
      continue;
    if (AddressStaysFastRom(edited, pc))
      continue;
    if (SpcLoaderOperandStaysFastRom(edited, pc))
      continue;
    if (conflicts.size() < 16)
      conflicts.push_back(absl::StrFormat("$%06X", pc));
  }
  if (!conflicts.empty()) {
    return absl::FailedPreconditionError(absl::StrFormat(
        "The edits change bytes the randomizer base owns (%s); they would "
        "break randomizer features",
        absl::StrJoin(conflicts, ", ")));
  }
  // Join nearby changes, but never across bytes the base owns, so the patch
  // rewrites none of them with their current values.
  const rom::PcRanges& keep_out = BaseRomFootprint();
  std::vector<uint8_t> a(base.begin(), base.end());
  std::vector<uint8_t> b(edited.begin(), edited.end());
  auto runs = rom::DiffToRuns(a, b, keep_out);
  if (!runs.ok())
    return runs.status();
  PatchExport result;
  result.runs = std::move(*runs);
  result.changed_bytes = changed;
  rom::FutabaPatchOptions options;
  options.fastrom = true;
  options.header = header;
  result.futaba = rom::WriteFutabaPatch(result.runs, options);
  return result;
}

}  // namespace yaze::zelda3::alttpr
