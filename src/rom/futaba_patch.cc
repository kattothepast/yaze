#include "rom/futaba_patch.h"

#include <algorithm>

#include "absl/strings/str_format.h"

namespace yaze::rom {

namespace {

bool InRanges(const PcRanges& ranges, uint32_t pc) {
  for (const auto& [begin, end] : ranges) {
    if (pc >= begin && pc < end)
      return true;
  }
  return false;
}

}  // namespace

absl::StatusOr<std::vector<PatchRun>> DiffToRuns(
    const std::vector<uint8_t>& base, const std::vector<uint8_t>& edited,
    const PcRanges& keep_out, uint32_t merge_gap) {
  if (base.size() != edited.size()) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "ROM sizes differ (%zu vs %zu); a patch cannot change the ROM size",
        base.size(), edited.size()));
  }
  std::vector<PatchRun> runs;
  const size_t n = base.size();
  size_t last = 0;  // last changed byte of the open run
  bool open = false;
  for (size_t i = 0; i < n; ++i) {
    if (base[i] == edited[i])
      continue;
    bool join = false;
    if (open && i - last - 1 <= merge_gap) {
      join = true;
      for (size_t k = last + 1; k < i; ++k) {
        if (InRanges(keep_out, static_cast<uint32_t>(k))) {
          join = false;
          break;
        }
      }
    }
    if (join) {
      auto& run = runs.back();
      run.bytes.insert(run.bytes.end(), edited.begin() + last + 1,
                       edited.begin() + i + 1);
    } else {
      runs.push_back({static_cast<uint32_t>(i), {edited[i]}});
    }
    last = i;
    open = true;
  }
  return runs;
}

std::vector<PatchConflict> FindConflicts(const std::vector<PatchRun>& runs,
                                         const PcRanges& protected_ranges) {
  std::vector<PatchConflict> out;
  for (const auto& run : runs) {
    const uint32_t begin = run.pc;
    const uint32_t end = run.pc + static_cast<uint32_t>(run.bytes.size());
    for (const auto& [pb, pe] : protected_ranges) {
      const uint32_t b = std::max(begin, pb);
      const uint32_t e = std::min(end, pe);
      if (b < e)
        out.push_back({b, e});
    }
  }
  std::sort(out.begin(), out.end(),
            [](const PatchConflict& a, const PatchConflict& b) {
              return a.pc_begin < b.pc_begin;
            });
  return out;
}

uint32_t LoRomAddress(uint32_t pc, bool fastrom) {
  const uint32_t bank = (pc >> 15) & 0x7F;
  const uint32_t address = (pc & 0x7FFF) | 0x8000;
  return ((bank | (fastrom ? 0x80 : 0x00)) << 16) | address;
}

std::string WriteFutabaPatch(const std::vector<PatchRun>& runs,
                             const FutabaPatchOptions& options) {
  std::string out;
  for (const auto& line : options.header)
    out += "; " + line + "\n";
  if (!options.header.empty())
    out += "\n";
  out += "pushpc\n";
  const int per_line = std::max(1, options.bytes_per_line);
  for (size_t r = 0; r < runs.size(); ++r) {
    const auto& run = runs[r];
    // A LoROM bank holds $8000 bytes; split runs that cross a bank boundary.
    size_t offset = 0;
    while (offset < run.bytes.size()) {
      const uint32_t pc = run.pc + static_cast<uint32_t>(offset);
      const size_t room = 0x8000 - (pc & 0x7FFF);
      const size_t chunk = std::min(room, run.bytes.size() - offset);
      out += "\n";
      if (offset == 0 && r < options.run_comments.size() &&
          !options.run_comments[r].empty())
        out += "; " + options.run_comments[r] + "\n";
      out += absl::StrFormat("org $%06X ; PC $%06X, %zu bytes\n",
                             LoRomAddress(pc, options.fastrom), pc, chunk);
      for (size_t i = 0; i < chunk; i += per_line) {
        out += "\tdb ";
        const size_t line_end = std::min(chunk, i + per_line);
        for (size_t k = i; k < line_end; ++k) {
          out += absl::StrFormat("$%02X", run.bytes[offset + k]);
          if (k + 1 < line_end)
            out += ",";
        }
        out += "\n";
      }
      offset += chunk;
    }
  }
  out += "\npullpc\n";
  return out;
}

std::string WriteFutabaProject(const std::string& asm_file,
                               const std::string& base_rom,
                               const std::string& output_rom) {
  return absl::StrFormat(
      "[FUTABA:assemble]\n"
      "\n"
      "assembly:\n"
      "\tentry              = %s\n"
      "\ttype               = hack\n"
      "\toutput             = %s\n"
      "\tbase               = %s\n"
      "\n"
      "header:\n"
      "\tmapmode            = lorom\n"
      "\tchecksum           = true\n"
      "\tfastrom            = true\n"
      "\tromsize            = 2mb\n"
      "\tramsize            = 32kb\n"
      "\n"
      "debug:\n"
      "\toverflow           = error\n",
      asm_file, output_rom, base_rom);
}

}  // namespace yaze::rom
