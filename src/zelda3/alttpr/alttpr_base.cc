#include "zelda3/alttpr/alttpr_base.h"

#include <algorithm>
#include <cstring>

#include "absl/strings/str_format.h"

namespace yaze::zelda3::alttpr {

namespace {

constexpr ViewRun kViewRuns[] = {
#include "zelda3/alttpr/alttpr_us_view_table.inc"
};

constexpr uint32_t kHeader = 0x7FC0;
constexpr char kJpTitle[] = "ZELDANODENSETSU";

// Overworld sprite lists: three tables of bank $09 pointers, which the
// editor requires to point into $09:CB41-$09:D62E.
constexpr struct {
  uint32_t table;
  int count;
  const char* phase;
} kSpriteTables[] = {{0x4C881, 64, "first phase"},
                     {0x4C901, 144, "second phase"},
                     {0x4CA21, 144, "third phase"}};
constexpr uint32_t kSpriteListsBegin = 0x4CB41;
constexpr uint32_t kSpriteListsEnd = 0x4D62E;

void HideMovedSpriteLists(std::vector<uint8_t>& view,
                          std::vector<std::string>* notes) {
  if (view.size() < kSpriteListsEnd)
    return;
  auto list_pc = [&](uint32_t slot) {
    return 0x40000u + (view[slot] | (view[slot + 1] << 8));
  };
  auto inside = [](uint32_t pc) {
    return pc >= kSpriteListsBegin && pc < kSpriteListsEnd;
  };
  // An empty list ($FF) already in the region.
  uint32_t empty = 0;
  for (const auto& t : kSpriteTables) {
    for (int i = 0; i < t.count && !empty; ++i) {
      const uint32_t pc = list_pc(t.table + 2 * i);
      if (inside(pc) && view[pc] == 0xFF)
        empty = pc;
    }
  }
  if (!empty)
    return;
  for (const auto& t : kSpriteTables) {
    for (int i = 0; i < t.count; ++i) {
      const uint32_t slot = t.table + 2 * i;
      const uint32_t pc = list_pc(slot);
      if (inside(pc))
        continue;
      view[slot] = static_cast<uint8_t>(empty);
      view[slot + 1] = static_cast<uint8_t>((empty - 0x40000) >> 8);
      if (notes) {
        notes->push_back(absl::StrFormat(
            "Screen $%02X (%s): the randomizer moved its sprite list to "
            "$%06X; the editor shows no sprites there",
            i, t.phase, pc));
      }
    }
  }
}

}  // namespace

Detection DetectBaseRom(std::span<const uint8_t> rom) {
  Detection d;
  if (rom.size() != kBaseRomSize) {
    d.detail = absl::StrFormat("size is %zu bytes, not 2 MiB", rom.size());
    return d;
  }
  const uint8_t* h = rom.data() + kHeader;
  if (std::memcmp(h, kJpTitle, sizeof(kJpTitle) - 1) != 0) {
    d.detail = "the header title is not the JP release's";
    return d;
  }
  if (h[0x15] != 0x30) {
    d.detail = absl::StrFormat("map mode is $%02X, not FastROM LoROM ($30)",
                               h[0x15]);
    return d;
  }
  if (h[0x19] != 0x00 || h[0x1B] != 0x00) {
    d.detail = "the header is not JP 1.0 (region 0, version 0)";
    return d;
  }
  // The base turns every terrain stream pointer into a FastROM address.
  for (uint32_t table : {jp::kMapPointersHigh, jp::kMapPointersLow}) {
    const uint8_t bank = rom[table + 2];
    if (bank != 0x8B && bank != 0x8C) {
      d.detail = absl::StrFormat(
          "terrain pointer bank at $%06X is $%02X, not FastROM $8B/$8C",
          table + 2, bank);
      return d;
    }
  }
  d.is_base = true;
  d.detail = "JP 1.0 FastROM base (2 MiB)";
  return d;
}

std::span<const ViewRun> ViewRuns() {
  return kViewRuns;
}

std::vector<uint8_t> BuildUsView(std::span<const uint8_t> jp_rom,
                                 std::vector<std::string>* notes) {
  std::vector<uint8_t> view(jp_rom.begin(), jp_rom.end());
  for (const auto& run : kViewRuns) {
    if (run.us_pc + run.length > view.size() ||
        run.jp_pc + run.length > jp_rom.size())
      continue;
    std::memcpy(view.data() + run.us_pc, jp_rom.data() + run.jp_pc,
                run.length);
  }
  if (view.size() > kHeader + 0x19)
    view[kHeader + 0x19] = 0x01;  // region: US
  HideMovedSpriteLists(view, notes);
  return view;
}

const rom::PcRanges& TerrainPointerTables() {
  static const rom::PcRanges kTables = {
      {jp::kMapPointersHigh, jp::kMapPointersHigh + 3 * jp::kMapCount},
      {jp::kMapPointersLow, jp::kMapPointersLow + 3 * jp::kMapCount},
  };
  return kTables;
}

const std::vector<uint32_t>& RewritableLongAddresses() {
  static const std::vector<uint32_t> kAddresses = [] {
    std::vector<uint32_t> out;
    for (uint32_t table : {jp::kMapPointersHigh, jp::kMapPointersLow}) {
      for (int map = 0; map < jp::kMapCount; ++map)
        out.push_back(table + 3 * map);
    }
    for (uint32_t code : jp::kMap32LoadCode) {
      for (uint32_t offset : jp::kMap32LoadOffsets)
        out.push_back(code + offset + 1);
    }
    std::sort(out.begin(), out.end());
    return out;
  }();
  return kAddresses;
}

const rom::PcRanges& BaseRomFootprint() {
  // From a build of the base with the vanilla image filled with $00 and with
  // $FF: bytes that came out the same are written by the base. Only ranges
  // inside regions an exporter can write are listed.
  static const rom::PcRanges kFootprint = {
      {0x17412, 0x1742F},  // map32 loads (FastROM banks)
      {0x17440, 0x17441},
      {0x17452, 0x1746F},
      {0x17480, 0x17481},
      {0x17492, 0x174AF},
      {0x174C0, 0x174C1},
      {0x174D2, 0x174EF},
      {0x17500, 0x17501},
      {0x176B3, 0x17891},  // terrain pointers (FastROM banks)
      {0x17891, 0x17A71},
      {0x5FFAB, 0x5FFB4},  // end of bank $0B
      {0x5FFF1, 0x5FFF6},
      {0xCFE41, 0xCFE44},  // SPC: engine patch
      {0xD1B2E, 0xD1B87},  // SPC: sound effects
      {0xD1F15, 0xD1F17},  // SPC: song 15 plays song 13's data
      {0xD75B3, 0xD8000},  // code after the credits bank
      {0xDB1E0, 0xDB260},  // code after the dungeon bank
  };
  return kFootprint;
}

}  // namespace yaze::zelda3::alttpr
