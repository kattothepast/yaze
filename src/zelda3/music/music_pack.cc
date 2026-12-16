#include "zelda3/music/music_pack.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>

#include "absl/strings/str_format.h"
#include "rom/rom.h"
#include "zelda3/music/brr_codec.h"
#include "zelda3/music/spc_parser.h"
#include "zelda3/music/spc_serializer.h"
#include "zelda3/music/wav_io.h"

namespace yaze::zelda3::music {

namespace {

// The vanilla JP / ALTTPR layout this builder starts from.
constexpr std::array<uint32_t, 4> kVanillaChains = {0xC8000, 0xD1EF5, 0xD8000,
                                                    0xD5380};
constexpr uint16_t kDriver = 0x0800;
constexpr uint16_t kSfxData = 0x17C0;
constexpr uint16_t kSampleDir = 0x3C00;
constexpr uint16_t kInstruments = 0x3D00;  // the vanilla table
constexpr uint16_t kSfxInstruments = 0x3E00;
constexpr uint16_t kSongTable = 0xD000;
constexpr int kTableEntries = 35;  // ids 1-35
constexpr int kVanillaInstruments = 25;
// The driver's note-length and velocity tables follow the vanilla
// instruments at fixed addresses.
constexpr uint16_t kDriverTables = 0x3D96;
constexpr int kDriverTablesSize = 24;
// The pack's layout: the sample directory grows over the old instrument
// table up to the driver's tables, and the instruments move past the sound
// effect instruments (the engine is patched to read them there).
constexpr int kDirEntries = (kDriverTables - kSampleDir) / 4;  // 101
constexpr uint16_t kInstrumentTable = 0x3EE2;
constexpr int kInstrumentSlots = 64;
constexpr uint16_t kSampleData = kInstrumentTable + kInstrumentSlots * 6;
constexpr int kSilent = -1;

constexpr uint8_t kSetInstrument = 0xE0;
constexpr uint8_t kPercussionBase = 0xFA;

struct Block {
  uint16_t aram = 0;
  std::vector<uint8_t> data;
};

absl::StatusOr<std::vector<Block>> ReadChain(std::span<const uint8_t> rom,
                                             uint32_t pc) {
  std::vector<Block> out;
  for (int guard = 0; guard < 512; ++guard) {
    if (pc + 4 > rom.size())
      break;
    const uint16_t size = rom[pc] | (rom[pc + 1] << 8);
    const uint16_t aram = rom[pc + 2] | (rom[pc + 3] << 8);
    pc += 4;
    if (size == 0)
      return out;
    if (pc + size > rom.size() || aram + size > 0x10000)
      break;
    out.push_back({aram, {rom.begin() + pc, rom.begin() + pc + size}});
    pc += size;
  }
  return absl::DataLossError(
      absl::StrFormat("The SPC chain at $%06X is damaged", pc));
}

using Aram = std::vector<uint8_t>;

void Apply(Aram& aram, const std::vector<Block>& blocks) {
  for (const auto& b : blocks)
    std::copy(b.data.begin(), b.data.end(), aram.begin() + b.aram);
}

const Block* FindBlock(const std::vector<Block>& blocks, uint16_t aram) {
  for (const auto& b : blocks)
    if (b.aram == aram) return &b;
  return nullptr;
}

uint16_t Le16(const Aram& a, int at) { return a[at] | (a[at + 1] << 8); }

struct Brr {
  std::vector<uint8_t> data;
  uint16_t loop_offset = 0;  // bytes from the start
  bool loops = false;
};

// A sample as the engine has it in ARAM (directory entry `index`).
Brr ReadAramSample(const Aram& aram, int index) {
  Brr s;
  const uint16_t start = Le16(aram, kSampleDir + index * 4);
  const uint16_t loop = Le16(aram, kSampleDir + index * 4 + 2);
  uint32_t at = start;
  while (at + 9 <= 0x10000) {
    const uint8_t header = aram[at];
    s.data.insert(s.data.end(), aram.begin() + at, aram.begin() + at + 9);
    at += 9;
    if (header & 1) {
      s.loops = (header & 2) != 0;
      break;
    }
  }
  s.loop_offset = loop >= start ? static_cast<uint16_t>(loop - start) : 0;
  return s;
}

// Note 60's DSP pitch from the engine's table: $085F >> 2.
constexpr double kBase60 = 535.0;

uint16_t TuningFor(double rate, int octave_shift) {
  const double t = rate * std::pow(2.0, octave_shift) * 4096.0 / 32000.0 *
                   256.0 / kBase60;
  return static_cast<uint16_t>(std::clamp<long>(std::lround(t), 1, 0xFFFF));
}

// Encodes a custom sample at about `target_rate`; returns the rate it got.
Brr EncodeCustom(const PackInstrument& in, double target_rate,
                 double* actual_rate) {
  constexpr int kBlock = BrrCodec::kSamplesPerBlock;
  std::vector<float> source = in.pcm;
  bool loops = in.loops && in.loop_start + 1 < source.size();
  if (!loops && in.played_frames > 0 && in.played_frames + 64 < source.size()) {
    // Never heard past this point: keep a short fade.
    source.resize(in.played_frames + 64);
    for (int k = 0; k < 64; ++k)
      source[in.played_frames + k] *= (63 - k) / 64.0f;
  }
  double ratio = std::min(1.0, target_rate / in.rate);
  size_t loop_start = in.loop_start;
  if (loops) {
    // Repeat a very short loop so it spans at least one block.
    size_t loop_frames = source.size() - loop_start;
    const std::vector<float> body(source.begin() + loop_start, source.end());
    while (loop_frames * ratio < kBlock * 2) {
      source.insert(source.end(), body.begin(), body.end());
      loop_frames += body.size();
    }
    const int blocks = std::max(
        1, static_cast<int>(std::lround(loop_frames * ratio / kBlock)));
    ratio = static_cast<double>(blocks) * kBlock / loop_frames;
    auto resampled = Resample(source, ratio);
    size_t out_loop = static_cast<size_t>(std::lround(loop_start * ratio));
    resampled.resize(out_loop + blocks * kBlock,
                     resampled.empty() ? 0.0f : resampled.back());
    const size_t pad = (kBlock - out_loop % kBlock) % kBlock;
    resampled.insert(resampled.begin(), pad, 0.0f);
    out_loop += pad;
    source = std::move(resampled);
    loop_start = out_loop;
  } else {
    source = Resample(source, ratio);
    if (source.empty())
      source.assign(kBlock, 0.0f);
  }
  *actual_rate = in.rate * ratio;
  const auto pcm = FloatToPcm16(source, 1.0f);
  Brr out;
  out.data = BrrCodec::Encode(pcm, loops ? static_cast<int>(loop_start) : -1);
  out.loops = loops;
  out.loop_offset = static_cast<uint16_t>(
      loops ? loop_start / kBlock * BrrCodec::kBlockBytes : 0);
  return out;
}

// Free ARAM: [begin, end) runs, taken best fit.
class Allocator {
 public:
  void Add(uint32_t begin, uint32_t end) {
    if (end > begin) free_.push_back({begin, end});
  }
  std::optional<uint16_t> Take(uint32_t size) {
    int best = -1;
    for (int i = 0; i < static_cast<int>(free_.size()); ++i) {
      const uint32_t room = free_[i].second - free_[i].first;
      if (room >= size &&
          (best < 0 || room < free_[best].second - free_[best].first))
        best = i;
    }
    if (best < 0)
      return std::nullopt;
    const uint32_t at = free_[best].first;
    free_[best].first += size;
    return static_cast<uint16_t>(at);
  }
  uint32_t Free() const {
    uint32_t n = 0;
    for (const auto& r : free_) n += r.second - r.first;
    return n;
  }

 private:
  std::vector<std::pair<uint32_t, uint32_t>> free_;
};

void ForEachEvent(MusicSong& song, const std::function<void(TrackEvent&)>& f) {
  for (auto& seg : song.segments)
    for (auto& track : seg.tracks)
      for (auto& e : track.events) f(e);
  for (auto& [addr, track] : song.subroutines)
    for (auto& e : track.events) f(e);
}

// Vanilla instrument numbers a song selects (E0, and FA percussion).
std::set<int> VanillaInstrumentsUsed(MusicSong& song) {
  // The percussion base is driver state that any track may set and any later
  // tick may use, so every base counts with every percussion note.
  std::set<int> used;
  std::set<int> perc_bases;
  int perc_max = -1;
  ForEachEvent(song, [&](TrackEvent& e) {
    if (e.type == TrackEvent::Type::Command) {
      if (e.command.opcode == kSetInstrument && e.command.params[0] < 0x80)
        used.insert(e.command.params[0]);
      if (e.command.opcode == kPercussionBase)
        perc_bases.insert(e.command.params[0]);
    } else if (e.type == TrackEvent::Type::Note && e.note.pitch >= 0xCA &&
               e.note.pitch < 0xE0) {
      perc_max = std::max(perc_max, e.note.pitch - 0xCA);
    }
  });
  for (int base : perc_bases)
    for (int k = 0; k <= perc_max; ++k)
      if (base + k < kVanillaInstruments) used.insert(base + k);
  return used;
}

MusicSong SilentSong() {
  MusicSong song;
  song.name = "Silence";
  MusicSegment seg;
  seg.tracks[0].events.push_back(TrackEvent::MakeEnd(96));
  seg.tracks[0].is_empty = false;
  seg.tracks[0].CalculateDuration();
  song.segments.push_back(std::move(seg));
  song.loop_point = -1;
  return song;
}

uint32_t PcToFastRom(uint32_t pc) {
  return 0x800000 | ((pc / 0x8000) << 16) | (0x8000 | (pc % 0x8000));
}

void AppendBlock(std::vector<uint8_t>& out, uint16_t aram,
                 const uint8_t* data, size_t size) {
  out.push_back(size & 0xFF);
  out.push_back(size >> 8);
  out.push_back(aram & 0xFF);
  out.push_back(aram >> 8);
  out.insert(out.end(), data, data + size);
}

// Emits the bytes of `aram` marked in `used` as upload blocks.
void AppendUsed(std::vector<uint8_t>& out, const Aram& aram,
                const std::vector<bool>& used) {
  uint32_t at = 0;
  while (at < 0x10000) {
    if (!used[at]) {
      ++at;
      continue;
    }
    uint32_t end = at;
    while (end < 0x10000 && used[end] && end - at < 0x8000) ++end;
    AppendBlock(out, static_cast<uint16_t>(at), aram.data() + at, end - at);
    at = end;
  }
}

struct InstrumentRef {
  int vanilla = -1;                 // vanilla instrument number
  const PackInstrument* custom = nullptr;
};

}  // namespace

int PackBankForSong(int id) {
  if (id >= 1 && id <= 15) return 0;
  if (id >= 16 && id <= 31) return 1;
  if (id >= 32 && id <= 34) return 2;
  return -1;
}

const std::vector<EnginePatch>& InstrumentTablePatch() {
  // SetInstrument: clrc; adc $14,#<table; adc $15,#>table
  static const std::vector<EnginePatch> kPatch = {
      {0x0C78,
       {0x98, 0x00, 0x14, 0x98, 0x3D, 0x15},
       {0x98, static_cast<uint8_t>(kInstrumentTable & 0xFF), 0x14, 0x98,
        static_cast<uint8_t>(kInstrumentTable >> 8), 0x15}},
  };
  return kPatch;
}

const std::vector<EnginePatch>& EchoOffPatch() {
  static const std::vector<EnginePatch> kPatch = {
      // mov a,$4d (echo delay) -> mov a,#0
      {0x0E54, {0xE4, 0x4D}, {0xE8, 0x00}},
      // asl a x3; eor a,#$ff; setc; adc a,#$d0 (buffer below $D000)
      // -> mov a,#$ff; nop x6 (buffer at $FF00, 4 bytes with no delay)
      {0x0E5B,
       {0x1C, 0x1C, 0x1C, 0x48, 0xFF, 0x80, 0x88, 0xD0},
       {0xE8, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
  };
  return kPatch;
}

absl::StatusOr<std::array<uint32_t, 4>> ReadSpcLoaderChains(
    std::span<const uint8_t> rom) {
  std::array<uint32_t, 4> out{};
  for (size_t i = 0; i < kSpcLoaders.size(); ++i) {
    const uint32_t lo = kSpcLoaders[i].lo_pc;
    if (rom.size() < lo + 9 || rom[lo - 1] != 0xA9 || rom[lo + 3] != 0xA9 ||
        rom[lo + 7] != 0xA9) {
      return absl::FailedPreconditionError(absl::StrFormat(
          "The %s SPC loader at $%06X is not the expected code",
          kSpcLoaders[i].name, lo));
    }
    const uint32_t snes = rom[lo] | (rom[lo + 4] << 8) | (rom[lo + 8] << 16);
    out[i] = ((snes >> 16) & 0x7F) * 0x8000 + (snes & 0x7FFF);
  }
  return out;
}

PackInstrument ToPackInstrument(const ImportedInstrument& in) {
  PackInstrument p;
  p.vanilla = in.vanilla;
  p.name = in.name;
  p.pcm = in.pcm;
  p.rate = in.rate;
  p.loops = in.loops;
  p.loop_start = in.loop_start;
  p.octave_shift = in.octave_shift;
  p.lowest_note = in.lowest_note;
  p.highest_note = in.highest_note;
  p.adsr1 = in.adsr1;
  p.adsr2 = in.adsr2;
  p.played_frames = in.played_frames;
  return p;
}

absl::StatusOr<MusicPackReport> BuildMusicPack(
    std::vector<uint8_t>& rom, const std::vector<PackSong>& songs,
    const MusicPackOptions& options) {
  MusicPackReport report;
  auto chains = ReadSpcLoaderChains(rom);
  if (!chains.ok())
    return chains.status();
  if (*chains != kVanillaChains) {
    return absl::FailedPreconditionError(
        "The ROM's music has already been moved (its SPC loaders do not "
        "point at the original data): build the pack from the original base");
  }
  for (const auto& s : songs) {
    if (PackBankForSong(s.id) < 0)
      return absl::InvalidArgumentError(
          absl::StrFormat("Song %d is not a game song (1-34)", s.id));
  }

  // The original data, as each bank sees ARAM.
  std::array<std::vector<Block>, 4> base_chains;
  for (int i = 0; i < 4; ++i) {
    auto c = ReadChain(rom, kVanillaChains[i]);
    if (!c.ok())
      return c.status();
    base_chains[i] = std::move(*c);
  }
  Aram common(0x10000, 0);
  Apply(common, base_chains[0]);
  const Block* driver = FindBlock(base_chains[0], kDriver);
  const Block* sfx = FindBlock(base_chains[0], kSfxData);
  const Block* sfx_ins = FindBlock(base_chains[0], kSfxInstruments);
  if (!driver || !sfx || !sfx_ins)
    return absl::DataLossError("The engine blocks are not where expected");

  if (kSfxInstruments + sfx_ins->data.size() > kInstrumentTable)
    return absl::DataLossError("The sound effect instruments run long");

  // Engine: the instrument table moved, and echo off unless kept.
  Block engine = *driver;
  std::vector<EnginePatch> patches = InstrumentTablePatch();
  if (!options.echo)
    for (const auto& p : EchoOffPatch()) patches.push_back(p);
  for (const auto& p : patches) {
    const size_t at = p.aram - kDriver;
    if (at + p.before.size() > engine.data.size() ||
        !std::equal(p.before.begin(), p.before.end(),
                    engine.data.begin() + at)) {
      return absl::FailedPreconditionError(absl::StrFormat(
          "The engine code at $%04X is not the expected code", p.aram));
    }
    std::copy(p.after.begin(), p.after.end(), engine.data.begin() + at);
  }

  // Sound effect samples: kept, packed from $4000.
  std::set<int> sfx_samples;
  for (size_t k = 0; k + 9 <= sfx_ins->data.size(); k += 9)
    sfx_samples.insert(sfx_ins->data[k + 4]);
  Aram sfx_aram(0x10000, 0);
  std::vector<bool> sfx_used(0x10000, false);
  std::array<std::pair<uint16_t, uint16_t>, kDirEntries> sfx_dir{};
  uint32_t sfx_end = kSampleData;
  {
    std::map<uint16_t, std::pair<uint16_t, uint16_t>> placed;  // by old start
    for (int index : sfx_samples) {
      const uint16_t old = Le16(common, kSampleDir + index * 4);
      auto it = placed.find(old);
      if (it == placed.end()) {
        Brr s = ReadAramSample(common, index);
        const uint16_t at = static_cast<uint16_t>(sfx_end);
        std::copy(s.data.begin(), s.data.end(), sfx_aram.begin() + at);
        std::fill(sfx_used.begin() + at, sfx_used.begin() + at + s.data.size(),
                  true);
        sfx_end += static_cast<uint32_t>(s.data.size());
        it = placed.emplace(old, std::make_pair(at, static_cast<uint16_t>(
                                                         at + s.loop_offset)))
                 .first;
      }
      sfx_dir[index] = it->second;
    }
  }

  Rom parse_rom;
  {
    Rom::LoadOptions lo;
    lo.strip_header = false;
    lo.load_resource_labels = false;
    if (auto s = parse_rom.LoadFromData(rom, lo); !s.ok())
      return s;
  }

  const std::array<const char*, 3> kBankNames = {"overworld", "dungeon",
                                                 "credits"};
  std::array<std::vector<uint8_t>, 3> bank_blocks;
  for (int b = 0; b < 3; ++b) {
    MusicPackReport::Bank info;
    info.name = kBankNames[b];
    Aram base(common);
    Apply(base, base_chains[b + 1]);
    std::array<uint16_t, kTableEntries + 1> base_table{};
    for (int id = 1; id <= kTableEntries; ++id)
      base_table[id] = Le16(base, kSongTable + (id - 1) * 2);

    // Songs of this bank: replaced ones, vanilla ones by address, aliases.
    std::vector<MusicSong> built;
    std::vector<const PackSong*> built_source;  // custom instruments
    std::array<int, kTableEntries + 1> table;
    table.fill(kSilent);
    auto owned = [&](int id) {
      return PackBankForSong(id) == b || (id == 11 && b < 2);
    };
    std::map<int, const PackSong*> replaced;
    for (const auto& s : songs)
      if (owned(s.id)) replaced[s.id] = &s;
    std::map<uint16_t, int> vanilla_by_address;
    std::map<std::string, int> built_by_key;
    // Replaced songs first; then the rest, where a song that shares its data
    // with a replaced one in the base (the randomizer plays song 13's music
    // as song 15; vanilla plays song 18's as 24) follows it.
    // base address -> (replaced song, built index)
    std::map<uint16_t, std::pair<int, int>> replaced_at;
    for (int id = 1; id <= kTableEntries; ++id) {
      auto it = replaced.find(id);
      if (!owned(id) || it == replaced.end())
        continue;
      const std::string& key = it->second->source_key;
      if (auto same = built_by_key.find(key);
          !key.empty() && same != built_by_key.end()) {
        table[id] = same->second;
      } else {
        table[id] = static_cast<int>(built.size());
        if (!key.empty()) built_by_key[key] = table[id];
        built.push_back(it->second->song);
        built_source.push_back(it->second);
      }
      if (base_table[id] != 0)
        replaced_at.emplace(base_table[id], std::make_pair(id, table[id]));
    }
    for (int id = 1; id <= kTableEntries; ++id) {
      if (!owned(id) || replaced.count(id))
        continue;
      const uint16_t addr = base_table[id];
      if (auto r = replaced_at.find(addr); addr != 0 && r != replaced_at.end()) {
        table[id] = r->second.second;
        report.notes_text.push_back(absl::StrFormat(
            "song %d plays new song %d, whose data it shares in the base", id,
            r->second.first));
        continue;
      }
      if (!options.keep_unreplaced || addr == 0)
        continue;
      auto v = vanilla_by_address.find(addr);
      if (v == vanilla_by_address.end()) {
        auto parsed = SpcParser::ParseSong(parse_rom, addr,
                                           static_cast<uint8_t>(b + 1));
        if (!parsed.ok()) {
          report.notes_text.push_back(absl::StrFormat(
              "%s song %d could not be read (%s): silent", info.name, id,
              parsed.status().message()));
          continue;
        }
        v = vanilla_by_address.emplace(addr, static_cast<int>(built.size()))
                .first;
        built.push_back(std::move(*parsed));
        built_source.push_back(nullptr);
      }
      table[id] = v->second;
    }
    // Entries the bank does not own follow the owned entry the base shares
    // their address with (the dungeon table repeats songs 29-31 as 33-35).
    for (int id = 1; id <= kTableEntries; ++id) {
      if (owned(id) || base_table[id] == 0)
        continue;
      for (int o = 1; o <= kTableEntries; ++o) {
        if (owned(o) && base_table[o] == base_table[id]) {
          table[id] = table[o];
          break;
        }
      }
    }
    const int silent_index = static_cast<int>(built.size());
    built.push_back(SilentSong());
    built_source.push_back(nullptr);
    for (auto& t : table)
      if (t == kSilent) t = silent_index;

    // Instrument slots. Vanilla numbers keep their slot (vanilla songs use
    // percussion runs); custom instruments take the rest.
    std::array<InstrumentRef, kInstrumentSlots> slots{};
    std::vector<bool> taken(kInstrumentSlots, false);
    for (size_t i = 0; i < built.size(); ++i) {
      std::set<int> vanilla;
      if (!built_source[i] || built_source[i]->instruments.empty()) {
        vanilla = VanillaInstrumentsUsed(built[i]);
      } else {
        for (const auto& ins : built_source[i]->instruments)
          if (ins.vanilla >= 0) vanilla.insert(ins.vanilla);
      }
      for (int v : vanilla) {
        if (v >= kVanillaInstruments)
          return absl::InvalidArgumentError(absl::StrFormat(
              "%s song uses instrument %d, past the table", info.name, v));
        taken[v] = true;
        slots[v].vanilla = v;
      }
    }
    std::map<const PackInstrument*, int> custom_slot;
    std::vector<std::pair<std::string, int>> dedupe;  // content key -> slot
    for (size_t i = 0; i < built.size(); ++i) {
      const PackSong* src = built_source[i];
      if (!src || src->instruments.empty())
        continue;
      std::vector<int> remap(src->instruments.size(), 0);
      for (size_t j = 0; j < src->instruments.size(); ++j) {
        const PackInstrument& ins = src->instruments[j];
        if (ins.vanilla >= 0) {
          remap[j] = ins.vanilla;
          continue;
        }
        std::string key(reinterpret_cast<const char*>(ins.pcm.data()),
                        ins.pcm.size() * sizeof(float));
        key += absl::StrFormat("|%f|%d|%u|%d|%d|%d|%d|%d", ins.rate, ins.loops,
                               ins.loop_start, ins.octave_shift, ins.adsr1,
                               ins.adsr2, ins.lowest_note, ins.highest_note);
        int slot = -1;
        for (const auto& [k, s] : dedupe)
          if (k == key) slot = s;
        if (slot < 0) {
          for (int s = 0; s < kInstrumentSlots && slot < 0; ++s)
            if (!taken[s]) slot = s;
          if (slot < 0)
            return absl::ResourceExhaustedError(absl::StrFormat(
                "The %s bank needs more than %d instruments", info.name,
                kInstrumentSlots));
          taken[slot] = true;
          slots[slot].custom = &ins;
          dedupe.push_back({key, slot});
          ++info.custom_samples;
        }
        remap[j] = slot;
      }
      ForEachEvent(built[i], [&](TrackEvent& e) {
        if (e.type == TrackEvent::Type::Command &&
            e.command.opcode == kSetInstrument &&
            e.command.params[0] < remap.size())
          e.command.params[0] = static_cast<uint8_t>(remap[e.command.params[0]]);
      });
    }
    info.instruments = 0;
    for (bool t : taken) info.instruments += t;

    // Sample directory: sound effects as packed; vanilla music samples at
    // their own index; custom samples in the indices left.
    std::set<int> dir_taken(sfx_samples.begin(), sfx_samples.end());
    std::map<int, int> vanilla_music_samples;  // dir index -> vanilla index
    std::map<int, int> sample_alias;  // dir index -> index with the same data
    for (int s = 0; s < kInstrumentSlots; ++s) {
      if (slots[s].vanilla < 0)
        continue;
      const int index = common[kInstruments + slots[s].vanilla * 6];
      if (sfx_samples.count(index) || vanilla_music_samples.count(index) ||
          sample_alias.count(index))
        continue;
      // Vanilla shares some data between samples (9 is 10's, 19 is 20's).
      const uint16_t start = Le16(common, kSampleDir + index * 4);
      for (int other : sfx_samples)
        if (Le16(common, kSampleDir + other * 4) == start)
          sample_alias[index] = other;
      for (const auto& [other, v] : vanilla_music_samples)
        if (!sample_alias.count(index) &&
            Le16(common, kSampleDir + other * 4) == start)
          sample_alias[index] = other;
      if (!sample_alias.count(index))
        vanilla_music_samples[index] = index;
      dir_taken.insert(index);
    }
    std::map<int, int> custom_dir;  // slot -> dir index
    for (int s = 0; s < kInstrumentSlots; ++s) {
      if (!slots[s].custom)
        continue;
      int index = -1;
      for (int d = 0; d < kDirEntries && index < 0; ++d)
        if (!dir_taken.count(d)) index = d;
      if (index < 0)
        return absl::ResourceExhaustedError(absl::StrFormat(
            "The %s bank needs more than %d samples", info.name, kDirEntries));
      dir_taken.insert(index);
      custom_dir[s] = index;
    }

    // Song images (sizes do not depend on the samples).
    std::vector<SongImage> images;
    for (size_t i = 0; i < built.size(); ++i) {
      auto image = SpcSerializer::BuildSongImage(built[i]);
      if (!image.ok())
        return absl::InternalError(absl::StrFormat(
            "%s song could not be written: %s", info.name,
            image.status().message()));
      info.song_bytes += static_cast<int>(image->TotalSize());
      images.push_back(std::move(*image));
    }
    info.songs = 0;
    for (int id = 1; id <= kTableEntries; ++id)
      if (owned(id) && table[id] != silent_index) ++info.songs;

    // Fit: bring custom samples down until everything has a place.
    std::vector<Brr> vanilla_brr;
    for (const auto& [index, v] : vanilla_music_samples)
      vanilla_brr.push_back(ReadAramSample(common, v));
    // Each custom sample's rate before any scaling, and an estimate of the
    // bytes the samples take at a scale, to pick the scale.
    std::map<int, double> full_rate;
    for (const auto& [slot, index] : custom_dir) {
      const PackInstrument& ins = *slots[slot].custom;
      const double hi_rate =
          64000.0 * std::pow(2.0, (60.0 - ins.highest_note) / 12.0);
      full_rate[slot] = std::min({ins.rate, double(options.max_sample_rate),
                                  std::max(hi_rate, 4000.0)});
    }
    auto rate_at = [&](int slot, double sc) {
      return std::max(full_rate[slot] * sc, double(options.min_sample_rate));
    };
    auto estimate = [&](double sc) {
      size_t bytes = 0;
      for (const auto& [slot, index] : custom_dir) {
        const PackInstrument& ins = *slots[slot].custom;
        size_t frames = ins.pcm.size();
        if (!ins.loops && ins.played_frames > 0)
          frames = std::min<size_t>(frames, ins.played_frames + 64);
        const double r = std::min(1.0, rate_at(slot, sc) / ins.rate);
        bytes += BrrCodec::EncodedSize(static_cast<size_t>(frames * r) + 48) + 9;
      }
      return bytes;
    };
    size_t fixed_bytes = static_cast<size_t>(info.song_bytes);
    for (const auto& v : vanilla_brr) fixed_bytes += v.data.size();
    const size_t room =
        (kSampleDir - 0x2880) + (kSfxInstruments - kDriverTables - kDriverTablesSize) + ((options.echo ? 0xC000 : kSongTable) - sfx_end) +
        (0xFF00 - kSongTable - kTableEntries * 2);
    const size_t budget =
        room > fixed_bytes ? static_cast<size_t>((room - fixed_bytes) * 0.97) : 0;
    double scale = 1.0;
    if (!custom_dir.empty() && estimate(1.0) > budget) {
      double lo = 0.0, hi = 1.0;
      for (int k = 0; k < 30; ++k) {
        const double mid = (lo + hi) / 2;
        (estimate(mid) <= budget ? lo : hi) = mid;
      }
      scale = std::max(lo, 1e-4);
      if (estimate(scale) > budget) {
        return absl::ResourceExhaustedError(absl::StrFormat(
            "The %s bank's music does not fit: %d bytes of songs, %zu of "
            "vanilla samples and at least %zu of custom samples (at %d Hz) "
            "for %zu bytes of sound memory. Use fewer or shorter songs or "
            "samples, or silence the unreplaced songs",
            info.name, info.song_bytes, fixed_bytes - info.song_bytes,
            estimate(0.0), options.min_sample_rate, room));
      }
    }
    Aram img(0x10000, 0);
    std::vector<bool> used(0x10000, false);
    std::map<int, uint16_t> tuning;  // slot -> tuning
    bool fitted = false;
    for (int attempt = 0; attempt < 24 && !fitted; ++attempt) {
      std::fill(img.begin(), img.end(), 0);
      std::fill(used.begin(), used.end(), false);
      Allocator alloc;
      alloc.Add(0x2880, kSampleDir);
      alloc.Add(kDriverTables + kDriverTablesSize, kSfxInstruments);
      alloc.Add(sfx_end, options.echo ? 0xC000 : kSongTable);
      alloc.Add(kSongTable + kTableEntries * 2, 0xFF00);
      auto put = [&](const std::vector<uint8_t>& bytes) -> std::optional<uint16_t> {
        auto at = alloc.Take(static_cast<uint32_t>(bytes.size()));
        if (!at) return std::nullopt;
        std::copy(bytes.begin(), bytes.end(), img.begin() + *at);
        std::fill(used.begin() + *at, used.begin() + *at + bytes.size(), true);
        return at;
      };
      std::array<std::pair<uint16_t, uint16_t>, kDirEntries> dir = sfx_dir;
      bool ok = true;
      int sample_bytes = 0;
      // Samples, largest first.
      std::vector<std::pair<int, Brr>> pending;  // dir index, data
      size_t vi = 0;
      for (const auto& [index, v] : vanilla_music_samples)
        pending.push_back({index, vanilla_brr[vi++]});
      for (const auto& [slot, index] : custom_dir) {
        const PackInstrument& ins = *slots[slot].custom;
        const double rate = rate_at(slot, scale);
        double actual = 0;
        pending.push_back({index, EncodeCustom(ins, rate, &actual)});
        tuning[slot] = TuningFor(actual, ins.octave_shift);
      }
      std::stable_sort(pending.begin(), pending.end(), [](const auto& a, const auto& c) {
        return a.second.data.size() > c.second.data.size();
      });
      for (const auto& [index, brr] : pending) {
        auto at = put(brr.data);
        if (!at) { ok = false; break; }
        dir[index] = {*at, static_cast<uint16_t>(*at + brr.loop_offset)};
        sample_bytes += static_cast<int>(brr.data.size());
      }
      for (const auto& [index, other] : sample_alias)
        dir[index] = dir[other];
      // Song data.
      std::vector<std::vector<uint16_t>> blob_at(images.size());
      if (ok) {
        std::vector<std::pair<size_t, size_t>> order;
        for (size_t i = 0; i < images.size(); ++i)
          for (size_t k = 0; k < images[i].blobs.size(); ++k)
            order.push_back({i, k});
        std::stable_sort(order.begin(), order.end(), [&](auto a, auto c) {
          return images[a.first].blobs[a.second].bytes.size() >
                 images[c.first].blobs[c.second].bytes.size();
        });
        for (size_t i = 0; i < images.size(); ++i)
          blob_at[i].assign(images[i].blobs.size(), 0);
        for (auto [i, k] : order) {
          const auto& blob = images[i].blobs[k];
          if (blob.bytes.empty()) continue;
          auto at = alloc.Take(static_cast<uint32_t>(blob.bytes.size()));
          if (!at) { ok = false; break; }
          blob_at[i][k] = *at;
          std::fill(used.begin() + *at, used.begin() + *at + blob.bytes.size(), true);
        }
      }
      if (!ok) {
        if (custom_dir.empty() || scale < 1e-4)
          break;
        scale *= 0.95;
        continue;
      }
      // Resolve song pointers.
      for (size_t i = 0; i < images.size(); ++i) {
        for (size_t k = 0; k < images[i].blobs.size(); ++k) {
          const auto& blob = images[i].blobs[k];
          std::vector<uint8_t> bytes = blob.bytes;
          for (const auto& ref : blob.refs) {
            const uint16_t v =
                static_cast<uint16_t>(blob_at[i][ref.target] + ref.target_offset);
            bytes[ref.offset] = v & 0xFF;
            bytes[ref.offset + 1] = v >> 8;
          }
          std::copy(bytes.begin(), bytes.end(), img.begin() + blob_at[i][k]);
        }
      }
      // Tables.
      for (int id = 1; id <= kTableEntries; ++id) {
        const int song = table[id];
        const uint16_t at = blob_at[song][images[song].root];
        img[kSongTable + (id - 1) * 2] = at & 0xFF;
        img[kSongTable + (id - 1) * 2 + 1] = at >> 8;
      }
      std::fill(used.begin() + kSongTable,
                used.begin() + kSongTable + kTableEntries * 2, true);
      for (int d = 0; d < kDirEntries; ++d) {
        const auto [start, loop] = dir[d];
        img[kSampleDir + d * 4] = start & 0xFF;
        img[kSampleDir + d * 4 + 1] = start >> 8;
        img[kSampleDir + d * 4 + 2] = loop & 0xFF;
        img[kSampleDir + d * 4 + 3] = loop >> 8;
      }
      std::fill(used.begin() + kSampleDir,
                used.begin() + kSampleDir + kDirEntries * 4, true);
      for (int s = 0; s < kInstrumentSlots; ++s) {
        uint8_t* rec = img.data() + kInstrumentTable + s * 6;
        if (slots[s].vanilla >= 0) {
          std::memcpy(rec, common.data() + kInstruments + slots[s].vanilla * 6, 6);
        } else if (slots[s].custom) {
          const uint16_t t = tuning[s];
          const uint8_t rec_bytes[6] = {
              static_cast<uint8_t>(custom_dir[s]), slots[s].custom->adsr1,
              slots[s].custom->adsr2, 0xB8, static_cast<uint8_t>(t >> 8),
              static_cast<uint8_t>(t & 0xFF)};
          std::memcpy(rec, rec_bytes, 6);
        } else {
          // An unused slot plays sample 0 quietly if anything selects it.
          const uint8_t rec_bytes[6] = {0, 0xFF, 0xE0, 0xB8, 0x04, 0x00};
          std::memcpy(rec, rec_bytes, 6);
        }
      }
      std::fill(used.begin() + kInstrumentTable,
                used.begin() + kInstrumentTable + kInstrumentSlots * 6, true);
      std::memcpy(img.data() + kDriverTables, common.data() + kDriverTables,
                  kDriverTablesSize);
      std::fill(used.begin() + kDriverTables,
                used.begin() + kDriverTables + kDriverTablesSize, true);
      info.sample_bytes = sample_bytes;
      info.free_bytes = static_cast<int>(alloc.Free());
      info.sample_rate_scale = scale;
      fitted = true;
    }
    if (!fitted) {
      return absl::ResourceExhaustedError(absl::StrFormat(
          "The %s bank's music does not fit: %d bytes of songs and the "
          "samples need more than the %d bytes of free sound memory",
          info.name, info.song_bytes,
          (kSampleDir - 0x2880) + (kSfxInstruments - kDriverTables - kDriverTablesSize) +
              ((options.echo ? 0xC000 : kSongTable) - sfx_end) +
              (0xFF00 - kSongTable - kTableEntries * 2)));
    }
    if (scale < 0.999)
      report.notes_text.push_back(absl::StrFormat(
          "%s: custom samples brought down to %.0f%% of their rate to fit",
          info.name, scale * 100));
    AppendUsed(bank_blocks[b], img, used);
    report.banks.push_back(info);
  }

  // Chains: the boot chain carries the engine, the effects and the
  // overworld bank (whose own chain is that tail).
  std::vector<uint8_t> boot;
  AppendBlock(boot, kDriver, engine.data.data(), engine.data.size());
  AppendBlock(boot, kSfxData, sfx->data.data(), sfx->data.size());
  AppendBlock(boot, kSfxInstruments, sfx_ins->data.data(), sfx_ins->data.size());
  AppendUsed(boot, sfx_aram, sfx_used);
  const size_t overworld_offset = boot.size();
  boot.insert(boot.end(), bank_blocks[0].begin(), bank_blocks[0].end());
  const uint8_t kEnd[4] = {0x00, 0x00, kDriver & 0xFF, kDriver >> 8};
  boot.insert(boot.end(), kEnd, kEnd + 4);
  std::vector<uint8_t> dungeon = bank_blocks[1];
  dungeon.insert(dungeon.end(), kEnd, kEnd + 4);
  std::vector<uint8_t> credits = bank_blocks[2];
  credits.insert(credits.end(), kEnd, kEnd + 4);

  // Into the free banks: each chain in one run of consecutive banks.
  struct Run {
    uint32_t at, end;
  };
  std::vector<Run> runs;
  for (auto [first, last] : options.rom_banks) {
    if (first < 0 || last < first || (last + 1) * 0x8000u > rom.size())
      return absl::InvalidArgumentError(absl::StrFormat(
          "Bank run $%02X-$%02X is not inside the ROM", first, last));
    const uint32_t a = first * 0x8000u, e = (last + 1) * 0x8000u;
    for (uint32_t p = a; p < e; ++p) {
      if (rom[p] != 0x00 && rom[p] != 0xFF)
        return absl::FailedPreconditionError(absl::StrFormat(
            "Bank $%02X is not empty (byte $%06X); pick free banks",
            p / 0x8000, p));
    }
    runs.push_back({a, e});
  }
  struct Chain {
    int loader;
    std::vector<uint8_t>* bytes;
  };
  std::vector<Chain> pending = {{0, &boot}, {2, &dungeon}, {3, &credits}};
  std::stable_sort(pending.begin(), pending.end(), [](const Chain& a, const Chain& c) {
    return a.bytes->size() > c.bytes->size();
  });
  for (const Chain& c : pending) {
    int best = -1;
    for (int r = 0; r < static_cast<int>(runs.size()); ++r) {
      const uint32_t room = runs[r].end - runs[r].at;
      if (room >= c.bytes->size() &&
          (best < 0 || room < runs[best].end - runs[best].at))
        best = r;
    }
    if (best < 0)
      return absl::ResourceExhaustedError(absl::StrFormat(
          "No free bank run holds the %s chain (%zu bytes)",
          kSpcLoaders[c.loader].name, c.bytes->size()));
    const uint32_t at = runs[best].at;
    std::copy(c.bytes->begin(), c.bytes->end(), rom.begin() + at);
    runs[best].at += static_cast<uint32_t>(c.bytes->size());
    report.chain_pc[c.loader] = at;
    report.chain_size[c.loader] = static_cast<uint32_t>(c.bytes->size());
  }
  report.chain_pc[1] = report.chain_pc[0] + static_cast<uint32_t>(overworld_offset);
  report.chain_size[1] = static_cast<uint32_t>(boot.size() - overworld_offset);

  for (size_t i = 0; i < kSpcLoaders.size(); ++i) {
    const uint32_t snes = PcToFastRom(report.chain_pc[i]);
    const uint32_t lo = kSpcLoaders[i].lo_pc;
    rom[lo] = snes & 0xFF;
    rom[lo + 4] = (snes >> 8) & 0xFF;
    rom[lo + 8] = (snes >> 16) & 0xFF;
  }
  report.notes_text.push_back(absl::StrFormat(
      "echo %s; unreplaced songs %s", options.echo ? "kept" : "removed",
      options.keep_unreplaced ? "keep their vanilla music" : "are silent"));
  return report;
}

}  // namespace yaze::zelda3::music
