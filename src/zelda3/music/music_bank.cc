#include "zelda3/music/music_bank.h"

#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_format.h"
#include "core/rom_settings.h"
#include "nlohmann/json.hpp"
#include "rom/rom.h"
#include "util/log.h"
#include "util/macro.h"
#include "zelda3/music/song_data.h"
#include "zelda3/music/brr_codec.h"
#include "zelda3/music/spc_parser.h"
#include "zelda3/music/spc_serializer.h"
#include "zelda3/music/wav_io.h"

namespace yaze {
namespace zelda3 {
namespace music {

namespace {

uint32_t ExpandedMusicHookAddress() {
  return core::RomSettings::Get().GetAddressOr(
      core::RomAddressKey::kExpandedMusicHook, kExpandedMusicHookAddress);
}

uint32_t ExpandedOverworldBankRom() {
  return core::RomSettings::Get().GetAddressOr(
      core::RomAddressKey::kExpandedMusicMain, kExpandedOverworldBankRom);
}

uint32_t ExpandedAuxBankRom() {
  return core::RomSettings::Get().GetAddressOr(
      core::RomAddressKey::kExpandedMusicAux, kExpandedAuxBankRom);
}

// Vanilla song table (1-indexed song IDs)
struct VanillaSongInfo {
  const char* name;
  MusicBank::Bank bank;
};

constexpr VanillaSongInfo kVanillaSongs[] = {
    {"Invalid", MusicBank::Bank::Overworld},          // 0 (unused)
    {"Title", MusicBank::Bank::Overworld},            // 1
    {"Light World", MusicBank::Bank::Overworld},      // 2
    {"Beginning", MusicBank::Bank::Overworld},        // 3
    {"Rabbit", MusicBank::Bank::Overworld},           // 4
    {"Forest", MusicBank::Bank::Overworld},           // 5
    {"Intro", MusicBank::Bank::Overworld},            // 6
    {"Town", MusicBank::Bank::Overworld},             // 7
    {"Warp", MusicBank::Bank::Overworld},             // 8
    {"Dark World", MusicBank::Bank::Overworld},       // 9
    {"Master Sword", MusicBank::Bank::Overworld},     // 10
    {"File Select", MusicBank::Bank::Overworld},      // 11
    {"Soldier", MusicBank::Bank::Overworld},          // 12
    {"Mountain", MusicBank::Bank::Overworld},         // 13
    {"Shop", MusicBank::Bank::Overworld},             // 14
    {"Fanfare", MusicBank::Bank::Overworld},          // 15
    {"Castle", MusicBank::Bank::Dungeon},             // 16
    {"Palace (Pendant)", MusicBank::Bank::Dungeon},   // 17
    {"Cave", MusicBank::Bank::Dungeon},               // 18
    {"Clear", MusicBank::Bank::Dungeon},              // 19
    {"Church", MusicBank::Bank::Dungeon},             // 20
    {"Boss", MusicBank::Bank::Dungeon},               // 21
    {"Dungeon (Crystal)", MusicBank::Bank::Dungeon},  // 22
    {"Psychic", MusicBank::Bank::Dungeon},            // 23
    {"Secret Way", MusicBank::Bank::Dungeon},         // 24
    {"Rescue", MusicBank::Bank::Dungeon},             // 25
    {"Crystal", MusicBank::Bank::Dungeon},            // 26
    {"Fountain", MusicBank::Bank::Dungeon},           // 27
    {"Pyramid", MusicBank::Bank::Dungeon},            // 28
    {"Kill Agahnim", MusicBank::Bank::Dungeon},       // 29
    {"Ganon Room", MusicBank::Bank::Dungeon},         // 30
    {"Last Boss", MusicBank::Bank::Dungeon},          // 31
    {"Credits 1", MusicBank::Bank::Credits},          // 32
    {"Credits 2", MusicBank::Bank::Credits},          // 33
    {"Credits 3", MusicBank::Bank::Credits},          // 34
};

constexpr int kVanillaSongCount =
    sizeof(kVanillaSongs) / sizeof(kVanillaSongs[0]) - 1;

struct BankMetadata {
  MusicBank::Bank bank;
  uint8_t spc_bank;
  int vanilla_start_id;
  int vanilla_end_id;
};

// Song ids index one table at ARAM $D000; each bank fills in its own songs.
// Songs 1-15 ship in the overworld bank (song 11 itself stays resident in the
// common blocks), 16-31 in the dungeon bank and 32-34 in the credits bank.
constexpr BankMetadata kBankMetadata[] = {
    {MusicBank::Bank::Overworld, 1, 1, 15},
    {MusicBank::Bank::Dungeon, 2, 16, 31},
    {MusicBank::Bank::Credits, 3, 32, 34},
};

const BankMetadata* GetMetadataForBank(MusicBank::Bank bank) {
  for (const auto& metadata : kBankMetadata) {
    if (metadata.bank == bank) {
      return &metadata;
    }
  }
  return nullptr;
}

struct BankPointerRegisters {
  int low;
  int mid;
  int bank;
};

constexpr BankPointerRegisters kOverworldPointerRegs{0x0914, 0x0918, 0x091C};
constexpr BankPointerRegisters kCreditsPointerRegs{0x0932, 0x0936, 0x093A};

uint8_t EncodeLoRomBank(uint32_t pc_offset) {
  return static_cast<uint8_t>((pc_offset >> 15) & 0xFF);
}

uint8_t EncodeLoRomMid(uint32_t pc_offset) {
  uint16_t addr = static_cast<uint16_t>(pc_offset & 0x7FFF);
  return static_cast<uint8_t>((addr >> 8) & 0x7F);
}

uint8_t EncodeLoRomLow(uint32_t pc_offset) {
  return static_cast<uint8_t>(pc_offset & 0xFF);
}

absl::Status UpdateBankPointerRegisters(Rom& rom,
                                        const BankPointerRegisters& regs,
                                        uint32_t pc_offset) {
  uint8_t preserved_mid = 0;
  auto mid_read = rom.ReadByte(regs.mid);
  if (mid_read.ok()) {
    preserved_mid = mid_read.value() & 0x80;
  }

  auto status = rom.WriteByte(regs.low, EncodeLoRomLow(pc_offset));
  if (!status.ok())
    return status;

  status = rom.WriteByte(
      regs.mid,
      static_cast<uint8_t>(preserved_mid | EncodeLoRomMid(pc_offset)));
  if (!status.ok())
    return status;

  status = rom.WriteByte(regs.bank, EncodeLoRomBank(pc_offset));
  return status;
}

absl::Status UpdateDynamicBankPointer(Rom& rom, MusicBank::Bank bank,
                                      uint32_t pc_offset) {
  switch (bank) {
    case MusicBank::Bank::Overworld:
      return UpdateBankPointerRegisters(rom, kOverworldPointerRegs, pc_offset);
    case MusicBank::Bank::Credits:
      return UpdateBankPointerRegisters(rom, kCreditsPointerRegs, pc_offset);
    default:
      return absl::OkStatus();
  }
}

// ALTTP instrument table metadata
constexpr int kVanillaInstrumentCount = 0x19;  // 25 entries
constexpr int kInstrumentEntrySize = 6;
constexpr const char* kAltTpInstrumentNames[kVanillaInstrumentCount] = {
    "Noise",     "Rain",        "Timpani",      "Square wave", "Saw wave",
    "Clink",     "Wobbly lead", "Compound saw", "Tweet",       "Strings A",
    "Strings B", "Trombone",    "Cymbal",       "Ocarina",     "Chimes",
    "Harp",      "Splash",      "Trumpet",      "Horn",        "Snare A",
    "Snare B",   "Choir",       "Flute",        "Oof",         "Piano"};

// The common SPC upload chain (engine, samples, instruments, ...) starts at
// $19:8000 in both the US and JP 1.0 ROMs.
constexpr uint32_t kCommonUploadChainPc = 0xC8000;
constexpr uint16_t kEmptySampleAddress = 0xFFFF;

struct UploadBlock {
  uint32_t data_pc = 0;
  uint16_t aram = 0;
  uint16_t length = 0;
};

// Reads [length][aram][data] blocks until the zero-length terminator.
absl::StatusOr<std::vector<UploadBlock>> ReadUploadChain(const Rom& rom,
                                                         uint32_t start_pc) {
  std::vector<UploadBlock> blocks;
  uint32_t pc = start_pc;
  for (int guard = 0; guard < 64; ++guard) {
    if (pc + 4 > rom.size()) {
      return absl::OutOfRangeError("SPC upload chain runs past the ROM end");
    }
    const uint8_t* p = rom.data() + pc;
    const uint16_t length = static_cast<uint16_t>(p[0] | (p[1] << 8));
    const uint16_t aram = static_cast<uint16_t>(p[2] | (p[3] << 8));
    if (length == 0)
      return blocks;
    if (pc + 4 + length > rom.size()) {
      return absl::OutOfRangeError("SPC upload block runs past the ROM end");
    }
    blocks.push_back({pc + 4, aram, length});
    pc += 4 + length;
  }
  return absl::DataLossError("SPC upload chain has no terminator");
}

absl::StatusOr<UploadBlock> FindUploadBlock(
    const std::vector<UploadBlock>& blocks, uint16_t aram) {
  for (const auto& block : blocks) {
    if (block.aram == aram)
      return block;
  }
  return absl::NotFoundError(
      absl::StrFormat("No SPC upload block loads to $%04X", aram));
}

// Makes a sample's BRR stream well formed: END only on the last block and
// LOOP matching the sample's loop setting.
absl::Status NormalizeBrrFlags(MusicSample& sample) {
  auto& brr = sample.brr_data;
  if (brr.empty() || brr.size() % BrrCodec::kBlockBytes != 0) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Sample '%s' is not a whole number of BRR blocks (%zu bytes)",
        sample.name, brr.size()));
  }
  if (sample.loops && (sample.loop_point % BrrCodec::kBlockBytes != 0 ||
                       sample.loop_point >= brr.size())) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Sample '%s' loop point %d is not a block inside the sample",
        sample.name, sample.loop_point));
  }
  for (size_t b = 0; b < brr.size(); b += BrrCodec::kBlockBytes) {
    const bool last = b + BrrCodec::kBlockBytes == brr.size();
    uint8_t header = brr[b] & 0xFC;
    if (last)
      header |= 0x01 | (sample.loops ? 0x02 : 0x00);
    else
      header |= brr[b] & 0x02;  // LOOP is ignored except on the END block
    brr[b] = header;
  }
  return absl::OkStatus();
}

}  // namespace

// =============================================================================
// Public Methods
// =============================================================================

absl::Status MusicBank::LoadFromRom(Rom& rom) {
  if (!rom.is_loaded()) {
    return absl::FailedPreconditionError("ROM is not loaded");
  }

  songs_.clear();
  instruments_.clear();
  samples_.clear();
  expanded_bank_info_ = ExpandedBankInfo{};
  expanded_song_count_ = 0;
  auxiliary_song_count_ = 0;

  std::vector<MusicSong> custom_songs;
  custom_songs.reserve(8);

  // Detect Oracle of Secrets expanded music patch
  auto status = DetectExpandedMusicPatch(rom);
  if (!status.ok())
    return status;

  // Where each bank's songs sit, for saving without moving unedited songs.
  for (Bank bank : {Bank::Overworld, Bank::Dungeon, Bank::Credits}) {
    auto layout = SongBankLayout::Read(rom, GetBankRomAddress(bank),
                                       kCommonUploadChainPc,
                                       GetSongTableAddress(),
                                       GetSpcBankId(bank),
                                       GetSongTableEntries(bank));
    if (layout.ok()) {
      bank_layouts_[LayoutSlot(bank)] = std::move(*layout);
    } else {
      bank_layouts_[LayoutSlot(bank)].reset();
      LOG_WARN("MusicBank", "Song bank %d layout unreadable, saving disabled: %s",
               static_cast<int>(bank),
               std::string(layout.status().message()).c_str());
    }
  }

  // Load songs from each vanilla bank
  status = LoadSongTable(rom, Bank::Overworld, &custom_songs);
  if (!status.ok())
    return status;

  status = LoadSongTable(rom, Bank::Dungeon, &custom_songs);
  if (!status.ok())
    return status;

  status = LoadSongTable(rom, Bank::Credits, &custom_songs);
  if (!status.ok())
    return status;

  // Load expanded bank songs if patch detected
  if (expanded_bank_info_.detected) {
    status = LoadExpandedSongTable(rom, &custom_songs);
    if (!status.ok())
      return status;
  }

  for (auto& song : custom_songs) {
    songs_.push_back(std::move(song));
  }

  // Load instruments
  status = LoadInstruments(rom);
  if (!status.ok())
    return status;

  // Load samples
  status = LoadSamples(rom);
  if (!status.ok())
    return status;

  loaded_ = true;
  return absl::OkStatus();
}

absl::Status MusicBank::SaveToRom(Rom& rom) {
  if (!loaded_) {
    return absl::FailedPreconditionError("No music data loaded");
  }

  if (!rom.is_loaded()) {
    return absl::FailedPreconditionError("ROM is not loaded");
  }

  // Plan every bank before writing anything, so a bank that does not fit
  // leaves the ROM untouched.
  for (Bank bank : {Bank::Overworld, Bank::Dungeon, Bank::Credits}) {
    bool modified = false;
    const BankSongRange range = GetBankSongRange(bank);
    for (int id = range.start_id; id <= range.end_id; ++id) {
      if (id - 1 < static_cast<int>(songs_.size()) && songs_[id - 1].modified)
        modified = true;
    }
    if (!modified)
      continue;
    auto plan = PlanSongBank(bank);
    if (!plan.ok())
      return plan.status();
    if (!plan->fits) {
      return absl::ResourceExhaustedError(absl::StrFormat(
          "Bank %d: %s", static_cast<int>(bank), plan->error));
    }
  }
  for (size_t i = kVanillaSongCount; i < songs_.size(); ++i) {
    if (songs_[i].modified) {
      LOG_WARN("MusicBank",
               "Song '%s' has no slot in the game's song table and is not "
               "saved to the ROM; copy it over a vanilla song to use it",
               songs_[i].name.c_str());
    }
  }

  auto status = SaveResidentSongs(rom);
  if (!status.ok())
    return status;
  for (Bank bank : {Bank::Overworld, Bank::Dungeon, Bank::Credits}) {
    status = SaveSongTable(rom, bank);
    if (!status.ok())
      return status;
  }

  // Save instruments if modified
  if (instruments_modified_) {
    status = SaveInstruments(rom);
    if (!status.ok())
      return status;
  }

  // Save samples if modified
  if (samples_modified_) {
    status = SaveSamples(rom);
    if (!status.ok())
      return status;
  }

  ClearModifications();
  return absl::OkStatus();
}

MusicSong* MusicBank::GetSong(int index) {
  if (index < 0 || index >= static_cast<int>(songs_.size())) {
    return nullptr;
  }
  return &songs_[index];
}

const MusicSong* MusicBank::GetSong(int index) const {
  if (index < 0 || index >= static_cast<int>(songs_.size())) {
    return nullptr;
  }
  return &songs_[index];
}

MusicSong* MusicBank::GetSongById(int song_id) {
  // Song IDs are 1-indexed
  if (song_id <= 0 || song_id > static_cast<int>(songs_.size())) {
    return nullptr;
  }
  return &songs_[song_id - 1];
}

int MusicBank::CreateNewSong(const std::string& name, Bank bank) {
  MusicSong song;
  song.name = name;
  song.bank = static_cast<uint8_t>(bank);
  song.modified = true;

  // Add a default empty segment with empty tracks
  MusicSegment segment;
  for (auto& track : segment.tracks) {
    track.is_empty = true;
    track.events.push_back(TrackEvent::MakeEnd(0));
  }
  song.segments.push_back(std::move(segment));

  songs_.push_back(std::move(song));
  return static_cast<int>(songs_.size()) - 1;
}

int MusicBank::DuplicateSong(int index) {
  auto* source = GetSong(index);
  if (!source)
    return -1;

  MusicSong new_song = *source;
  new_song.name += " (Copy)";
  new_song.modified = true;

  songs_.push_back(std::move(new_song));
  return static_cast<int>(songs_.size()) - 1;
}

bool MusicBank::IsVanilla(int index) const {
  return index >= 0 && index < kVanillaSongCount;
}

absl::Status MusicBank::DeleteSong(int index) {
  if (index < 0 || index >= static_cast<int>(songs_.size())) {
    return absl::InvalidArgumentError("Invalid song index");
  }

  if (IsVanilla(index)) {
    return absl::InvalidArgumentError("Cannot delete vanilla songs");
  }

  songs_.erase(songs_.begin() + index);
  return absl::OkStatus();
}

std::vector<MusicSong*> MusicBank::GetSongsInBank(Bank bank) {
  std::vector<MusicSong*> result;
  for (auto& song : songs_) {
    if (static_cast<Bank>(song.bank) == bank) {
      result.push_back(&song);
    }
  }
  return result;
}

MusicInstrument* MusicBank::GetInstrument(int index) {
  if (index < 0 || index >= static_cast<int>(instruments_.size())) {
    return nullptr;
  }
  return &instruments_[index];
}

const MusicInstrument* MusicBank::GetInstrument(int index) const {
  if (index < 0 || index >= static_cast<int>(instruments_.size())) {
    return nullptr;
  }
  return &instruments_[index];
}

int MusicBank::CreateNewInstrument(const std::string& name) {
  MusicInstrument inst;
  inst.name = name;
  inst.sample_index = 0;
  inst.attack = 15;  // Default fast attack
  inst.decay = 7;
  inst.sustain_level = 7;
  inst.sustain_rate = 0;
  inst.pitch_mult = 0x1000;  // 1.0 multiplier

  instruments_.push_back(std::move(inst));
  instruments_modified_ = true;
  return static_cast<int>(instruments_.size()) - 1;
}

MusicSample* MusicBank::GetSample(int index) {
  if (index < 0 || index >= static_cast<int>(samples_.size())) {
    return nullptr;
  }
  return &samples_[index];
}

const MusicSample* MusicBank::GetSample(int index) const {
  if (index < 0 || index >= static_cast<int>(samples_.size())) {
    return nullptr;
  }
  return &samples_[index];
}

absl::StatusOr<int> MusicBank::ImportSampleFromWav(const std::string& filepath,
                                                   const std::string& name) {
  return ImportSampleFromWav(filepath, name, SampleImportOptions{});
}

absl::StatusOr<int> MusicBank::ImportSampleFromWav(
    const std::string& filepath, const std::string& name,
    const SampleImportOptions& options) {
  ASSIGN_OR_RETURN(auto wav, ReadWavFile(filepath));
  SampleImportOptions effective = options;
  if (effective.loop_start < 0 && effective.use_file_loop && wav.loop) {
    effective.loop_start = static_cast<int>(wav.loop->first);
    effective.loop_end = static_cast<int>(wav.loop->second);
  }
  return ImportSampleFromPcm(wav.samples, wav.sample_rate, name, effective);
}

absl::StatusOr<int> MusicBank::ImportSampleFromPcm(
    const std::vector<float>& samples, int sample_rate, const std::string& name,
    const SampleImportOptions& options) {
  constexpr int kBlock = BrrCodec::kSamplesPerBlock;
  if (samples.empty())
    return absl::InvalidArgumentError("Cannot import an empty sound");
  if (sample_rate <= 0)
    return absl::InvalidArgumentError("Sample rate must be positive");
  if (options.replace_index >= static_cast<int>(samples_.size())) {
    return absl::OutOfRangeError(absl::StrFormat(
        "No sample %d to replace", options.replace_index));
  }

  std::vector<float> source = samples;
  const bool loops = options.loop_start >= 0;
  int loop_start = options.loop_start;
  int loop_end = options.loop_end < 0 ? static_cast<int>(source.size()) - 1
                                      : options.loop_end;
  if (loops) {
    if (loop_start > loop_end || loop_end >= static_cast<int>(source.size())) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Loop %d-%d does not fit a %zu-frame sound", loop_start, loop_end,
          source.size()));
    }
    source.resize(static_cast<size_t>(loop_end) + 1);  // never played past it
  }

  const int target_rate =
      options.target_rate > 0 ? options.target_rate
                              : std::min(sample_rate, 32000);
  double ratio = static_cast<double>(target_rate) / sample_rate;
  int loop_blocks = 0;
  if (loops) {
    // Stretch slightly so the loop is a whole number of BRR blocks.
    const double loop_frames = loop_end - loop_start + 1;
    loop_blocks = std::max(
        1, static_cast<int>(std::lround(loop_frames * ratio / kBlock)));
    ratio = loop_blocks * kBlock / loop_frames;
  }

  std::vector<float> resampled = Resample(source, ratio);
  int out_loop_start = 0;
  if (loops) {
    out_loop_start = static_cast<int>(std::lround(loop_start * ratio));
    resampled.resize(static_cast<size_t>(out_loop_start) + loop_blocks * kBlock,
                     resampled.empty() ? 0.0f : resampled.back());
    const int pad = (kBlock - out_loop_start % kBlock) % kBlock;
    resampled.insert(resampled.begin(), pad, 0.0f);
    out_loop_start += pad;
  }

  float gain = options.gain;
  if (options.normalize) {
    float peak = 0.0f;
    for (float v : resampled)
      peak = std::max(peak, std::abs(v));
    if (peak > 0.0f)
      gain = 0.97f / peak;
  }
  const auto pcm = FloatToPcm16(resampled, gain);

  BrrCodec::EncodeOptions encode;
  encode.loop_start = loops ? out_loop_start : -1;
  ASSIGN_OR_RETURN(auto brr, BrrCodec::EncodeChecked(pcm, encode));

  MusicSample sample;
  sample.name = name;
  sample.brr_data = std::move(brr);
  sample.pcm_data = BrrCodec::Decode(sample.brr_data);
  sample.loops = loops;
  sample.loop_point = static_cast<uint16_t>(
      loops ? out_loop_start / kBlock * BrrCodec::kBlockBytes : 0);
  sample.sample_rate = static_cast<int>(std::lround(sample_rate * ratio));

  int index = options.replace_index;
  if (index >= 0) {
    samples_[index] = std::move(sample);
  } else {
    samples_.push_back(std::move(sample));
    index = static_cast<int>(samples_.size()) - 1;
  }
  samples_modified_ = true;
  return index;
}

absl::StatusOr<int> MusicBank::ImportSampleFromBrr(const std::string& filepath,
                                                   const std::string& name,
                                                   int replace_index) {
  std::ifstream in(filepath, std::ios::binary);
  if (!in)
    return absl::NotFoundError("Could not open BRR file: " + filepath);
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
  return ImportSampleFromBrrBytes(bytes, name, replace_index);
}

absl::StatusOr<int> MusicBank::ImportSampleFromBrrBytes(
    const std::vector<uint8_t>& bytes, const std::string& name,
    int replace_index) {
  if (replace_index >= static_cast<int>(samples_.size())) {
    return absl::OutOfRangeError(
        absl::StrFormat("No sample %d to replace", replace_index));
  }
  MusicSample sample;
  sample.name = name;
  size_t start = 0;
  int loop_offset = 0;
  if (bytes.size() % BrrCodec::kBlockBytes == 2) {
    loop_offset = bytes[0] | (bytes[1] << 8);
    start = 2;
  } else if (bytes.size() % BrrCodec::kBlockBytes != 0) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "%zu bytes is neither raw BRR nor BRR with a loop header",
        bytes.size()));
  }
  if (bytes.size() <= start)
    return absl::InvalidArgumentError("BRR file has no blocks");
  sample.brr_data.assign(bytes.begin() + start, bytes.end());
  // Honor END if it appears before the last block: data after it never plays.
  for (size_t b = 0; b < sample.brr_data.size(); b += BrrCodec::kBlockBytes) {
    if (sample.brr_data[b] & 0x01) {
      sample.brr_data.resize(b + BrrCodec::kBlockBytes);
      break;
    }
  }
  sample.loops = (sample.brr_data[sample.brr_data.size() -
                                  BrrCodec::kBlockBytes] &
                  0x02) != 0;
  if (sample.loops) {
    if (loop_offset % BrrCodec::kBlockBytes != 0 ||
        loop_offset >= static_cast<int>(sample.brr_data.size())) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "BRR loop offset %d is not a block inside the sample", loop_offset));
    }
    sample.loop_point = static_cast<uint16_t>(loop_offset);
  }
  RETURN_IF_ERROR(NormalizeBrrFlags(sample));
  sample.pcm_data = BrrCodec::Decode(sample.brr_data);

  int index = replace_index;
  if (index >= 0) {
    samples_[index] = std::move(sample);
  } else {
    samples_.push_back(std::move(sample));
    index = static_cast<int>(samples_.size()) - 1;
  }
  samples_modified_ = true;
  return index;
}

absl::Status MusicBank::ExportSampleToWav(int index,
                                          const std::string& filepath,
                                          int sample_rate) const {
  const MusicSample* sample = GetSample(index);
  if (!sample)
    return absl::OutOfRangeError(absl::StrFormat("No sample %d", index));
  std::vector<int16_t> pcm = sample->brr_data.empty()
                                 ? sample->pcm_data
                                 : BrrCodec::Decode(sample->brr_data);
  if (pcm.empty())
    return absl::FailedPreconditionError("Sample has no audio");
  int rate = sample_rate > 0 ? sample_rate : sample->sample_rate;
  if (rate <= 0)
    rate = 32000;
  const auto wav = EncodeWav16(pcm, rate);
  std::ofstream out(filepath, std::ios::binary);
  if (!out)
    return absl::PermissionDeniedError("Could not write " + filepath);
  out.write(reinterpret_cast<const char*>(wav.data()),
            static_cast<std::streamsize>(wav.size()));
  return out ? absl::OkStatus()
             : absl::DataLossError("Failed writing " + filepath);
}

MusicBank::SampleSpaceInfo MusicBank::GetSampleSpace() const {
  SampleSpaceInfo info;
  info.capacity_bytes = sample_storage_.data_capacity;
  info.directory_capacity = sample_storage_.directory_capacity;
  auto packed = PackSamples();
  if (packed.ok())
    info.used_bytes = static_cast<int>(packed->data.size());
  for (const auto& sample : samples_) {
    if (!sample.brr_data.empty() || !sample.pcm_data.empty())
      ++info.directory_entries;
  }
  return info;
}

MusicBank::SpaceInfo MusicBank::CalculateSpaceUsage(Bank bank) const {
  SpaceInfo info;
  info.total_bytes = GetBankMaxSize(bank);
  info.used_bytes = 0;

  const int slot = LayoutSlot(bank);
  if (slot >= 0 && bank_layouts_[slot]) {
    // Real layout: what a save would leave in the bank.
    auto plan = PlanSongBank(bank);
    info.total_bytes = static_cast<int>(bank_layouts_[slot]->Capacity());
    if (plan.ok()) {
      info.used_bytes = static_cast<int>(plan->used_bytes);
      if (!plan->fits) {
        info.used_bytes = std::max(
            info.used_bytes, info.total_bytes + static_cast<int>(
                                 plan->needed_bytes - plan->available_bytes));
        info.recommendation = plan->error;
      }
    } else {
      info.recommendation = std::string(plan.status().message());
    }
    info.free_bytes = info.total_bytes - info.used_bytes;
    info.usage_percent = info.total_bytes > 0
                             ? (100.0f * info.used_bytes / info.total_bytes)
                             : 0.0f;
    info.is_warning = info.usage_percent > 97.0f;
    info.is_critical = !plan.ok() || !plan->fits;
    if (info.recommendation.empty() && info.is_warning)
      info.recommendation = "Little room left for longer songs";
    return info;
  }

  for (const auto& song : songs_) {
    if (static_cast<Bank>(song.bank) == bank) {
      info.used_bytes += CalculateSongSize(song);
    }
  }

  info.free_bytes = info.total_bytes - info.used_bytes;
  info.usage_percent = (info.total_bytes > 0)
                           ? (100.0f * info.used_bytes / info.total_bytes)
                           : 0.0f;

  // Set warning/critical flags
  info.is_warning = info.usage_percent > 75.0f;
  info.is_critical = info.usage_percent > 90.0f;

  // Generate recommendations
  if (info.is_critical) {
    if (bank == Bank::Overworld && expanded_bank_info_.detected) {
      info.recommendation = "Move songs to Expanded bank";
    } else if (bank == Bank::OverworldExpanded) {
      info.recommendation = "Move songs to Auxiliary bank";
    } else {
      info.recommendation = "Remove or shorten songs";
    }
  } else if (info.is_warning) {
    info.recommendation = "Approaching bank limit";
  }

  return info;
}

bool MusicBank::AllSongsFit() const {
  for (Bank bank : {Bank::Overworld, Bank::Dungeon, Bank::Credits}) {
    const int slot = LayoutSlot(bank);
    if (slot >= 0 && bank_layouts_[slot]) {
      auto plan = PlanSongBank(bank);
      if (!plan.ok() || !plan->fits)
        return false;
    } else if (CalculateSpaceUsage(bank).free_bytes < 0) {
      return false;
    }
  }
  return true;
}

int MusicBank::GetBankMaxSize(Bank bank) {
  switch (bank) {
    case Bank::Overworld:
      return kOverworldBankMaxSize;
    case Bank::Dungeon:
      return kDungeonBankMaxSize;
    case Bank::Credits:
      return kCreditsBankMaxSize;
    case Bank::OverworldExpanded:
      return kExpandedOverworldBankMaxSize;
    case Bank::Auxiliary:
      return kAuxBankMaxSize;
  }
  return 0;
}

uint32_t MusicBank::GetBankRomAddress(Bank bank) {
  switch (bank) {
    case Bank::Overworld:
      return kOverworldBankRom;
    case Bank::Dungeon:
      return kDungeonBankRom;
    case Bank::Credits:
      return kCreditsBankRom;
    case Bank::OverworldExpanded:
      return ExpandedOverworldBankRom();
    case Bank::Auxiliary:
      return ExpandedAuxBankRom();
  }
  return 0;
}

bool MusicBank::HasModifications() const {
  if (instruments_modified_ || samples_modified_) {
    return true;
  }
  for (const auto& song : songs_) {
    if (song.modified) {
      return true;
    }
  }
  return false;
}

void MusicBank::ClearModifications() {
  instruments_modified_ = false;
  samples_modified_ = false;
  for (auto& song : songs_) {
    song.modified = false;
  }
}

// =============================================================================
// Private Methods
// =============================================================================

absl::Status MusicBank::DetectExpandedMusicPatch(Rom& rom) {
  // Reset expanded bank info
  expanded_bank_info_ = ExpandedBankInfo{};

  // Check if ROM has the Oracle of Secrets expanded music hook at $008919
  // The vanilla code at this address is NOT a JSL, but the expanded patch
  // replaces it with: JSL LoadOverworldSongsExpanded
  const uint32_t hook_address = ExpandedMusicHookAddress();
  if (hook_address >= rom.size()) {
    return absl::OkStatus();  // ROM too small, no expanded patch
  }

  auto opcode_result = rom.ReadByte(hook_address);
  if (!opcode_result.ok()) {
    return absl::OkStatus();  // Can't read, assume no patch
  }

  if (opcode_result.value() != kJslOpcode) {
    return absl::OkStatus();  // Not a JSL, no expanded patch
  }

  // Read the JSL target address (3 bytes: low, mid, bank)
  auto addr_low = rom.ReadByte(hook_address + 1);
  auto addr_mid = rom.ReadByte(hook_address + 2);
  auto addr_bank = rom.ReadByte(hook_address + 3);

  if (!addr_low.ok() || !addr_mid.ok() || !addr_bank.ok()) {
    return absl::OkStatus();  // Can't read address, assume no patch
  }

  // Construct the 24-bit SNES address
  uint32_t jsl_target = static_cast<uint32_t>(addr_low.value()) |
                        (static_cast<uint32_t>(addr_mid.value()) << 8) |
                        (static_cast<uint32_t>(addr_bank.value()) << 16);

  // Validate the JSL target is in a reasonable range (freespace or bank $1A-$1B)
  // Oracle of Secrets typically places the hook handler in bank $00 or $1A
  uint8_t target_bank = (jsl_target >> 16) & 0xFF;
  if (target_bank > 0x3F && target_bank < 0x80) {
    return absl::OkStatus();  // Invalid bank range
  }

  // Expanded patch detected!
  expanded_bank_info_.detected = true;
  expanded_bank_info_.hook_address = jsl_target;

  // Use known Oracle of Secrets bank locations
  // These are the standard locations used by the Oracle of Secrets expanded music patch
  expanded_bank_info_.main_rom_offset = ExpandedOverworldBankRom();
  expanded_bank_info_.aux_rom_offset = ExpandedAuxBankRom();
  expanded_bank_info_.aux_aram_address = kAuxSongTableAram;

  return absl::OkStatus();
}

absl::Status MusicBank::LoadExpandedSongTable(
    Rom& rom, std::vector<MusicSong>* custom_songs) {
  if (!expanded_bank_info_.detected) {
    return absl::OkStatus();  // No expanded patch, nothing to load
  }

  // Load songs from the expanded overworld bank
  // This bank contains the Dark World songs in Oracle of Secrets
  const uint32_t expanded_rom_offset = expanded_bank_info_.main_rom_offset;

  // Read the block header: size (2 bytes) + ARAM dest (2 bytes)
  if (expanded_rom_offset + 4 >= rom.size()) {
    return absl::OkStatus();  // Can't read header
  }

  auto header_result = rom.ReadByteVector(expanded_rom_offset, 4);
  if (!header_result.ok()) {
    return absl::OkStatus();  // Can't read header
  }

  const auto& header = header_result.value();
  uint16_t block_size = static_cast<uint16_t>(header[0]) |
                        (static_cast<uint16_t>(header[1]) << 8);
  uint16_t aram_dest = static_cast<uint16_t>(header[2]) |
                       (static_cast<uint16_t>(header[3]) << 8);

  // Verify this looks like a valid song bank block (dest should be $D000)
  if (aram_dest != kSongTableAram || block_size == 0 ||
      block_size > kExpandedOverworldBankMaxSize) {
    return absl::OkStatus();  // Invalid header, skip expanded loading
  }

  // Use SPC bank ID 4 for expanded (same format as overworld bank 1)
  const uint8_t expanded_spc_bank = 4;

  // Read song pointers from the expanded bank
  // Each entry is 2 bytes, count entries until we hit song data or null
  const int max_songs =
      16;  // Oracle of Secrets uses ~15 songs in expanded bank
  auto pointer_result = SpcParser::ReadSongPointerTable(
      rom, kSongTableAram, expanded_spc_bank, max_songs);

  if (!pointer_result.ok()) {
    // Failed to read pointers, but don't fail completely
    return absl::OkStatus();
  }

  std::vector<uint16_t> song_addresses = std::move(pointer_result.value());

  // Parse each song in the expanded bank
  int expanded_index = 0;
  for (const uint16_t spc_address : song_addresses) {
    if (spc_address == 0)
      continue;  // Skip null entries

    MusicSong song;
    auto parsed_song =
        SpcParser::ParseSong(rom, spc_address, expanded_spc_bank);
    if (parsed_song.ok()) {
      song = std::move(parsed_song.value());
    } else {
      // Create empty placeholder on parse failure
      MusicSegment segment;
      for (auto& track : segment.tracks) {
        track.is_empty = true;
        track.events.push_back(TrackEvent::MakeEnd(0));
      }
      song.segments.push_back(std::move(segment));
    }

    song.name = absl::StrFormat("Expanded Song %d", ++expanded_index);
    song.bank = static_cast<uint8_t>(Bank::OverworldExpanded);
    song.modified = false;

    if (custom_songs) {
      custom_songs->push_back(std::move(song));
    } else {
      songs_.push_back(std::move(song));
    }
  }

  expanded_song_count_ = expanded_index;

  // TODO: Load auxiliary bank songs from $2B00 if needed
  // For now, we only load the main expanded bank

  return absl::OkStatus();
}

bool MusicBank::IsExpandedSong(int index) const {
  if (index < 0 || index >= static_cast<int>(songs_.size())) {
    return false;
  }
  const auto& song = songs_[index];
  return song.bank == static_cast<uint8_t>(Bank::OverworldExpanded) ||
         song.bank == static_cast<uint8_t>(Bank::Auxiliary);
}

absl::Status MusicBank::LoadSongTable(Rom& rom, Bank bank,
                                      std::vector<MusicSong>* custom_songs) {
  (void)custom_songs;  // vanilla tables have no slots past song 34
  const BankSongRange range = GetBankSongRange(bank);
  const uint8_t spc_bank = GetSpcBankId(bank);

  // One table at $D000 is indexed by song id - 1; each bank fills in the
  // entries for its own songs.
  std::vector<uint16_t> table;
  const int slot = LayoutSlot(bank);
  if (slot >= 0 && bank_layouts_[slot]) {
    table = bank_layouts_[slot]->table;
  } else {
    auto pointer_result = SpcParser::ReadSongPointerTable(
        rom, GetSongTableAddress(), spc_bank, range.end_id);
    if (!pointer_result.ok()) {
      return absl::Status(
          pointer_result.status().code(),
          absl::StrFormat("Failed to read song table for bank %d: %s",
                          static_cast<int>(bank),
                          pointer_result.status().message()));
    }
    table = std::move(pointer_result.value());
  }

  auto make_empty_song = []() -> MusicSong {
    MusicSong song;
    MusicSegment segment;
    for (auto& track : segment.tracks) {
      track.is_empty = true;
      track.events.clear();
      track.events.push_back(TrackEvent::MakeEnd(0));
    }
    song.segments.push_back(std::move(segment));
    return song;
  };

  for (int song_id = range.start_id; song_id <= range.end_id; ++song_id) {
    const size_t index = static_cast<size_t>(song_id - 1);
    const uint16_t spc_address = index < table.size() ? table[index] : 0;
    MusicSong song;
    if (spc_address == 0) {
      song = make_empty_song();
    } else {
      auto parsed = SpcParser::ParseSong(rom, spc_address, spc_bank);
      if (parsed.ok()) {
        song = std::move(*parsed);
      } else {
        // Keep going: the song is left alone on save.
        song = make_empty_song();
        song.load_error = std::string(parsed.status().message());
        LOG_WARN("MusicBank", "Song %d at $%04X not loaded: %s", song_id,
                 spc_address, song.load_error.c_str());
      }
    }
    song.rom_address = spc_address;
    song.name = (song_id <= kVanillaSongCount)
                    ? GetVanillaSongName(song_id)
                    : absl::StrFormat("Vanilla Song %d", song_id);
    song.bank = static_cast<uint8_t>(bank);
    song.modified = false;
    if (songs_.size() < index)
      songs_.resize(index);  // keep songs_[id - 1] == song id
    songs_.push_back(std::move(song));
  }

  const int total_songs = static_cast<int>(table.size());
  switch (bank) {
    case Bank::Overworld:
      overworld_song_count_ = total_songs;
      break;
    case Bank::Dungeon:
      dungeon_song_count_ = total_songs;
      break;
    case Bank::Credits:
      credits_song_count_ = total_songs;
      break;
    default:
      break;
  }

  return absl::OkStatus();
}

int MusicBank::LayoutSlot(Bank bank) {
  switch (bank) {
    case Bank::Overworld:
      return 0;
    case Bank::Dungeon:
      return 1;
    case Bank::Credits:
      return 2;
    default:
      return -1;
  }
}

absl::StatusOr<BankWritePlan> MusicBank::PlanSongBank(Bank bank) const {
  const int slot = LayoutSlot(bank);
  if (slot < 0 || !bank_layouts_[slot]) {
    return absl::FailedPreconditionError(absl::StrFormat(
        "Song bank %d was not read from a ROM", static_cast<int>(bank)));
  }
  const SongBankLayout& layout = *bank_layouts_[slot];
  const BankSongRange range = GetBankSongRange(bank);

  std::vector<SongImage> images;
  std::vector<int> indices;
  BankSaveRequest request;
  request.reclaim_unreferenced = reclaim_unreferenced_;
  for (int song_id = range.start_id; song_id <= range.end_id; ++song_id) {
    const int index = song_id - 1;
    request.editor_indices.push_back(index);
    if (index >= static_cast<int>(songs_.size()))
      continue;
    const MusicSong& song = songs_[index];
    if (!song.modified)
      continue;
    // Resident songs (song 11) are saved in place, not in the bank.
    if (song.rom_address != 0 && !layout.InBank(song.rom_address))
      continue;
    if (!song.load_error.empty()) {
      return absl::FailedPreconditionError(absl::StrFormat(
          "Song %d (%s) could not be read from the ROM (%s) and cannot be "
          "saved",
          song_id, song.name, song.load_error));
    }
    auto image = SpcSerializer::BuildSongImage(song);
    if (!image.ok()) {
      return absl::Status(image.status().code(),
                          absl::StrFormat("Song %d (%s): %s", song_id,
                                          song.name, image.status().message()));
    }
    images.push_back(std::move(*image));
    indices.push_back(index);
  }
  for (size_t i = 0; i < images.size(); ++i)
    request.songs.emplace_back(indices[i], &images[i]);
  return PlanBankWrite(layout, request);
}

absl::Status MusicBank::SaveSongTable(Rom& rom, Bank bank) {
  const int slot = LayoutSlot(bank);
  if (slot < 0)
    return absl::OkStatus();  // expanded banks are not written yet

  const BankSongRange range = GetBankSongRange(bank);
  bool any_modified = false;
  for (int song_id = range.start_id; song_id <= range.end_id; ++song_id) {
    const int index = song_id - 1;
    if (index < static_cast<int>(songs_.size()) && songs_[index].modified)
      any_modified = true;
  }
  if (!any_modified)
    return absl::OkStatus();  // leave the bank's bytes alone

  auto plan = PlanSongBank(bank);
  if (!plan.ok())
    return plan.status();
  if (!plan->fits) {
    return absl::ResourceExhaustedError(absl::StrFormat(
        "Bank %d: %s", static_cast<int>(bank), plan->error));
  }
  for (auto& [pc, bytes] : plan->writes) {
    auto status = rom.WriteVector(static_cast<int>(pc), bytes);
    if (!status.ok())
      return status;
  }
  for (const auto& [index, address] : plan->song_address) {
    songs_[index].rom_address = address;
    songs_[index].modified = false;
  }

  // Re-read so the next save sees the new footprints.
  auto layout = SongBankLayout::Read(rom, GetBankRomAddress(bank),
                                     kCommonUploadChainPc,
                                     GetSongTableAddress(),
                                     GetSpcBankId(bank),
                                     GetSongTableEntries(bank));
  if (!layout.ok())
    return layout.status();
  bank_layouts_[slot] = std::move(*layout);
  return absl::OkStatus();
}

absl::Status MusicBank::SaveResidentSongs(Rom& rom) {
  const auto& layout = bank_layouts_[LayoutSlot(Bank::Overworld)];
  if (!layout)
    return absl::OkStatus();
  for (size_t index = 0; index < songs_.size() &&
                         index < static_cast<size_t>(kVanillaSongCount);
       ++index) {
    MusicSong& song = songs_[index];
    if (!song.modified || song.rom_address == 0)
      continue;
    // A bank's own blocks are loaded over the resident data (the credits
    // bank overlays part of it), so a song inside them is a bank song.
    const auto& own = bank_layouts_[LayoutSlot(GetVanillaSongBank(
        static_cast<int>(index) + 1))];
    if (own && own->InBank(song.rom_address))
      continue;
    const auto block = layout->CommonBlockFor(song.rom_address);
    if (!block)
      continue;  // a bank song
    if (!song.load_error.empty()) {
      return absl::FailedPreconditionError(absl::StrFormat(
          "Song %zu (%s) could not be read from the ROM and cannot be saved",
          index + 1, song.name));
    }
    // Every bank's table points here, so the song keeps its address.
    auto serialized = SpcSerializer::SerializeSong(song, song.rom_address);
    if (!serialized.ok())
      return serialized.status();
    const uint32_t room =
        block->aram + static_cast<uint32_t>(block->length) - song.rom_address;
    if (serialized->data.size() > room) {
      return absl::ResourceExhaustedError(absl::StrFormat(
          "Song %zu (%s) needs %zu bytes but its resident block holds %u",
          index + 1, song.name, serialized->data.size(), room));
    }
    auto status = rom.WriteVector(
        static_cast<int>(block->data_pc + (song.rom_address - block->aram)),
        serialized->data);
    if (!status.ok())
      return status;
    song.modified = false;
  }
  return absl::OkStatus();
}

absl::Status MusicBank::LoadInstruments(Rom& rom) {
  instruments_.clear();
  ASSIGN_OR_RETURN(auto chain, ReadUploadChain(rom, kCommonUploadChainPc));
  ASSIGN_OR_RETURN(auto block, FindUploadBlock(chain, kInstrumentTableAram));
  // The block also carries the engine's note velocity/volume tables after the
  // instrument records, so only the vanilla record count is instruments.
  if (block.length < kVanillaInstrumentCount * kInstrumentEntrySize) {
    return absl::DataLossError(absl::StrFormat(
        "Instrument block is %d bytes; expected at least %d", block.length,
        kVanillaInstrumentCount * kInstrumentEntrySize));
  }
  instrument_table_pc_ = block.data_pc;
  instrument_capacity_ = kVanillaInstrumentCount;

  const uint8_t* bytes = rom.data() + block.data_pc;
  instruments_.reserve(kVanillaInstrumentCount);
  for (int i = 0; i < kVanillaInstrumentCount; ++i) {
    const uint8_t* rec = bytes + i * kInstrumentEntrySize;
    MusicInstrument inst;
    inst.sample_index = rec[0];
    inst.SetFromBytes(rec[1], rec[2]);
    inst.gain = rec[3];
    inst.pitch_mult = static_cast<uint16_t>((rec[4] << 8) | rec[5]);
    inst.name = kAltTpInstrumentNames[i];
    instruments_.push_back(std::move(inst));
  }
  return absl::OkStatus();
}

absl::Status MusicBank::SaveInstruments(Rom& rom) {
  if (instrument_table_pc_ == 0) {
    return absl::FailedPreconditionError("Instrument table was not loaded");
  }
  if (static_cast<int>(instruments_.size()) > instrument_capacity_) {
    return absl::ResourceExhaustedError(absl::StrFormat(
        "%zu instruments do not fit; the ROM's instrument table holds %d",
        instruments_.size(), instrument_capacity_));
  }
  std::vector<uint8_t> table;
  table.reserve(instruments_.size() * kInstrumentEntrySize);
  for (size_t i = 0; i < instruments_.size(); ++i) {
    const auto& inst = instruments_[i];
    if (inst.sample_index >= samples_.size()) {
      return absl::FailedPreconditionError(absl::StrFormat(
          "Instrument %02zX uses sample %02X, but only %zu samples exist", i,
          inst.sample_index, samples_.size()));
    }
    const auto record = inst.ToBytes();
    table.insert(table.end(), record.begin(), record.end());
  }
  return rom.WriteVector(static_cast<int>(instrument_table_pc_),
                         std::move(table));
}

absl::Status MusicBank::LoadSamples(Rom& rom) {
  samples_.clear();
  ASSIGN_OR_RETURN(auto chain, ReadUploadChain(rom, kCommonUploadChainPc));
  ASSIGN_OR_RETURN(auto dir_block, FindUploadBlock(chain, kSampleTableAram));
  ASSIGN_OR_RETURN(auto data_block, FindUploadBlock(chain, kSampleDataAram));
  sample_storage_ = SampleStorage{};
  sample_storage_.directory_pc = dir_block.data_pc;
  sample_storage_.directory_capacity = dir_block.length / 4;
  sample_storage_.data_pc = data_block.data_pc;
  sample_storage_.data_aram = data_block.aram;
  sample_storage_.data_capacity = data_block.length;

  const uint8_t* dir = rom.data() + dir_block.data_pc;
  const uint32_t data_begin = data_block.aram;
  const uint32_t data_end = data_begin + data_block.length;
  for (int i = 0; i < sample_storage_.directory_capacity; ++i) {
    const uint16_t start = dir[i * 4] | (dir[i * 4 + 1] << 8);
    const uint16_t loop = dir[i * 4 + 2] | (dir[i * 4 + 3] << 8);
    MusicSample sample;
    sample.name = absl::StrFormat("Sample %02X", i);
    if (start == kEmptySampleAddress || start < data_begin ||
        start >= data_end) {
      samples_.push_back(std::move(sample));  // empty slot
      continue;
    }
    const uint8_t* p = rom.data() + data_block.data_pc + (start - data_begin);
    size_t offset = start - data_begin;
    bool ended = false;
    while (offset + BrrCodec::kBlockBytes <= data_block.length) {
      sample.brr_data.insert(sample.brr_data.end(), p,
                             p + BrrCodec::kBlockBytes);
      offset += BrrCodec::kBlockBytes;
      if (p[0] & 0x01) {
        ended = true;
        sample.loops = (p[0] & 0x02) != 0;
        break;
      }
      p += BrrCodec::kBlockBytes;
    }
    if (!ended) {
      return absl::DataLossError(absl::StrFormat(
          "Sample %02X at $%04X has no END block", i, start));
    }
    sample_storage_.data_used_end =
        std::max(sample_storage_.data_used_end, static_cast<int>(offset));
    if (sample.loops) {
      const int loop_offset = loop - start;
      if (loop_offset < 0 ||
          loop_offset >= static_cast<int>(sample.brr_data.size()) ||
          loop_offset % BrrCodec::kBlockBytes != 0) {
        return absl::DataLossError(absl::StrFormat(
            "Sample %02X loop $%04X is not a block of the sample", i, loop));
      }
      sample.loop_point = static_cast<uint16_t>(loop_offset);
    }
    sample.pcm_data = BrrCodec::Decode(sample.brr_data);
    samples_.push_back(std::move(sample));
  }
  return absl::OkStatus();
}

absl::StatusOr<MusicBank::PackedSamples> MusicBank::PackSamples() const {
  if (static_cast<int>(samples_.size()) > sample_storage_.directory_capacity) {
    return absl::ResourceExhaustedError(absl::StrFormat(
        "%zu samples do not fit; the ROM's sample directory holds %d",
        samples_.size(), sample_storage_.directory_capacity));
  }
  PackedSamples packed;
  // Identical BRR data is stored once, as the vanilla ROM does.
  std::map<std::vector<uint8_t>, uint16_t> placed;
  auto put16 = [&](uint16_t v) {
    packed.directory.push_back(v & 0xFF);
    packed.directory.push_back(v >> 8);
  };
  for (const auto& original : samples_) {
    MusicSample sample = original;
    if (sample.brr_data.empty() && !sample.pcm_data.empty()) {
      BrrCodec::EncodeOptions encode;
      encode.loop_start =
          sample.loops ? sample.loop_point / BrrCodec::kBlockBytes *
                             BrrCodec::kSamplesPerBlock
                       : -1;
      ASSIGN_OR_RETURN(sample.brr_data,
                       BrrCodec::EncodeChecked(sample.pcm_data, encode));
    }
    if (sample.brr_data.empty()) {
      put16(kEmptySampleAddress);
      put16(kEmptySampleAddress);
      continue;
    }
    RETURN_IF_ERROR(NormalizeBrrFlags(sample));
    uint16_t start;
    auto it = placed.find(sample.brr_data);
    if (it != placed.end()) {
      start = it->second;
    } else {
      start = static_cast<uint16_t>(sample_storage_.data_aram +
                                    packed.data.size());
      packed.data.insert(packed.data.end(), sample.brr_data.begin(),
                         sample.brr_data.end());
      placed.emplace(sample.brr_data, start);
    }
    put16(start);
    // A one-shot sample never jumps, so vanilla points its loop at its end.
    put16(static_cast<uint16_t>(
        start + (sample.loops ? sample.loop_point : sample.brr_data.size())));
  }
  if (static_cast<int>(packed.data.size()) > sample_storage_.data_capacity) {
    return absl::ResourceExhaustedError(absl::StrFormat(
        "Samples need %zu bytes of BRR data; the ROM's sample block holds %d "
        "(%zu over). Shorten, downsample or remove samples.",
        packed.data.size(), sample_storage_.data_capacity,
        packed.data.size() - sample_storage_.data_capacity));
  }
  return packed;
}

absl::Status MusicBank::SaveSamples(Rom& rom) {
  if (sample_storage_.data_pc == 0) {
    return absl::FailedPreconditionError("Sample storage was not loaded");
  }
  // Everything is validated and packed before the first ROM write.
  ASSIGN_OR_RETURN(auto packed, PackSamples());
  std::vector<uint8_t> data = std::move(packed.data);
  // Clear bytes the previous layout used and the new one does not.
  if (static_cast<int>(data.size()) < sample_storage_.data_used_end)
    data.resize(sample_storage_.data_used_end, 0x00);
  const int used_end = static_cast<int>(data.size());
  RETURN_IF_ERROR(
      rom.WriteVector(static_cast<int>(sample_storage_.data_pc), data));
  RETURN_IF_ERROR(rom.WriteVector(
      static_cast<int>(sample_storage_.directory_pc), packed.directory));
  sample_storage_.data_used_end = used_end;
  return absl::OkStatus();
}

int MusicBank::CalculateSongSize(const MusicSong& song) const {
  return SpcSerializer::CalculateRequiredSpace(song);
}

absl::Status MusicBank::ReplaceSongContents(int dest_index, int source_index) {
  MusicSong* dest = GetSong(dest_index);
  const MusicSong* source = GetSong(source_index);
  if (!dest || !source)
    return absl::InvalidArgumentError("Invalid song index");
  if (dest_index == source_index)
    return absl::OkStatus();
  dest->segments = source->segments;
  dest->loop_point = source->loop_point;
  dest->subroutines = source->subroutines;
  dest->load_error.clear();
  dest->modified = true;
  return absl::OkStatus();
}

namespace {

nlohmann::json TrackToJson(const MusicTrack& track) {
  nlohmann::json jt;
  jt["rom_address"] = track.rom_address;
  jt["duration_ticks"] = track.duration_ticks;
  jt["is_empty"] = track.is_empty;
  nlohmann::json events = nlohmann::json::array();
  for (const auto& evt : track.events) {
    nlohmann::json jevt;
    jevt["tick"] = evt.tick;
    jevt["rom_offset"] = evt.rom_offset;
    switch (evt.type) {
      case TrackEvent::Type::Note:
        jevt["type"] = "note";
        jevt["note"]["pitch"] = evt.note.pitch;
        jevt["note"]["duration"] = evt.note.duration;
        jevt["note"]["velocity"] = evt.note.velocity;
        jevt["note"]["has_duration_prefix"] = evt.note.has_duration_prefix;
        jevt["note"]["has_velocity_byte"] = evt.note.has_velocity_byte;
        jevt["note"]["source_duration"] = evt.note.source_duration;
        jevt["note"]["source_velocity"] = evt.note.source_velocity;
        break;
      case TrackEvent::Type::Command:
        jevt["type"] = "command";
        jevt["command"]["opcode"] = evt.command.opcode;
        jevt["command"]["params"] = evt.command.params;
        break;
      case TrackEvent::Type::SubroutineCall:
        jevt["type"] = "subroutine";
        jevt["command"]["opcode"] = evt.command.opcode;
        jevt["command"]["params"] = evt.command.params;
        break;
      case TrackEvent::Type::End:
      default:
        jevt["type"] = "end";
        break;
    }
    events.push_back(std::move(jevt));
  }
  jt["events"] = std::move(events);
  return jt;
}

void TrackFromJson(const nlohmann::json& jt, MusicTrack& track) {
  track.rom_address = jt.value("rom_address", 0);
  track.duration_ticks = jt.value("duration_ticks", 0);
  track.is_empty = jt.value("is_empty", false);
  if (!jt.contains("events") || !jt["events"].is_array())
    return;
  track.events.clear();
  for (const auto& jevt : jt["events"]) {
    TrackEvent evt;
    evt.tick = jevt.value("tick", 0);
    evt.rom_offset = jevt.value("rom_offset", 0);
    std::string type = jevt.value("type", "end");
    if (type == "note" && jevt.contains("note")) {
      evt.type = TrackEvent::Type::Note;
      evt.note.pitch = jevt["note"].value("pitch", kNoteRest);
      evt.note.duration = jevt["note"].value("duration", uint8_t{0});
      evt.note.velocity = jevt["note"].value("velocity", uint8_t{0});
      evt.note.has_duration_prefix =
          jevt["note"].value("has_duration_prefix", false);
      evt.note.has_velocity_byte =
          jevt["note"].value("has_velocity_byte", false);
      evt.note.source_duration =
          jevt["note"].value("source_duration", uint8_t{0});
      evt.note.source_velocity =
          jevt["note"].value("source_velocity", uint8_t{0});
    } else if (type == "command" || type == "subroutine") {
      evt.type = (type == "subroutine") ? TrackEvent::Type::SubroutineCall
                                        : TrackEvent::Type::Command;
      evt.command.opcode = jevt["command"].value("opcode", uint8_t{0});
      evt.command.params = jevt["command"].value(
          "params", std::array<uint8_t, 3>{0, 0, 0});
    } else {
      evt.type = TrackEvent::Type::End;
    }
    track.events.push_back(std::move(evt));
  }
}

}  // namespace

nlohmann::json MusicBank::ToJson() const {
  nlohmann::json root;
  nlohmann::json songs = nlohmann::json::array();
  for (const auto& song : songs_) {
    nlohmann::json js;
    js["name"] = song.name;
    js["bank"] = song.bank;
    js["loop_point"] = song.loop_point;
    js["rom_address"] = song.rom_address;
    js["modified"] = song.modified;

    nlohmann::json segments = nlohmann::json::array();
    for (const auto& segment : song.segments) {
      nlohmann::json jseg;
      jseg["rom_address"] = segment.rom_address;
      nlohmann::json tracks = nlohmann::json::array();
      for (const auto& track : segment.tracks)
        tracks.push_back(TrackToJson(track));
      jseg["tracks"] = std::move(tracks);
      segments.push_back(std::move(jseg));
    }
    js["segments"] = std::move(segments);
    nlohmann::json subroutines = nlohmann::json::array();
    for (const auto& [address, track] : song.subroutines) {
      nlohmann::json jsub = TrackToJson(track);
      jsub["address"] = address;
      subroutines.push_back(std::move(jsub));
    }
    js["subroutines"] = std::move(subroutines);
    if (!song.load_error.empty())
      js["load_error"] = song.load_error;
    songs.push_back(std::move(js));
  }

  nlohmann::json instruments = nlohmann::json::array();
  for (const auto& inst : instruments_) {
    nlohmann::json ji;
    ji["name"] = inst.name;
    ji["sample_index"] = inst.sample_index;
    ji["attack"] = inst.attack;
    ji["decay"] = inst.decay;
    ji["sustain_level"] = inst.sustain_level;
    ji["sustain_rate"] = inst.sustain_rate;
    ji["gain"] = inst.gain;
    ji["pitch_mult"] = inst.pitch_mult;
    ji["use_adsr"] = inst.use_adsr;
    instruments.push_back(std::move(ji));
  }

  nlohmann::json samples = nlohmann::json::array();
  for (const auto& sample : samples_) {
    nlohmann::json jsample;
    jsample["name"] = sample.name;
    jsample["loop_point"] = sample.loop_point;
    jsample["loops"] = sample.loops;
    jsample["pcm_data"] = sample.pcm_data;
    jsample["brr_data"] = sample.brr_data;
    jsample["sample_rate"] = sample.sample_rate;
    samples.push_back(std::move(jsample));
  }

  root["songs"] = std::move(songs);
  root["instruments"] = std::move(instruments);
  root["samples"] = std::move(samples);
  root["overworld_song_count"] = overworld_song_count_;
  root["dungeon_song_count"] = dungeon_song_count_;
  root["credits_song_count"] = credits_song_count_;
  return root;
}

absl::Status MusicBank::LoadFromJson(const nlohmann::json& j) {
  try {
    songs_.clear();
    instruments_.clear();
    samples_.clear();

    if (j.contains("songs") && j["songs"].is_array()) {
      for (const auto& js : j["songs"]) {
        MusicSong song;
        song.name = js.value("name", "");
        song.bank = js.value("bank", 0);
        song.loop_point = js.value("loop_point", -1);
        song.rom_address = js.value("rom_address", 0);
        song.modified = js.value("modified", false);

        if (js.contains("segments") && js["segments"].is_array()) {
          for (const auto& jseg : js["segments"]) {
            MusicSegment seg;
            seg.rom_address = jseg.value("rom_address", 0);
            if (jseg.contains("tracks") && jseg["tracks"].is_array()) {
              int track_idx = 0;
              for (const auto& jt : jseg["tracks"]) {
                if (track_idx >= 8)
                  break;
                TrackFromJson(jt, seg.tracks[track_idx++]);
              }
            }
            song.segments.push_back(std::move(seg));
          }
        }
        if (js.contains("subroutines") && js["subroutines"].is_array()) {
          for (const auto& jsub : js["subroutines"]) {
            MusicTrack sub;
            TrackFromJson(jsub, sub);
            song.subroutines[jsub.value("address", uint16_t{0})] =
                std::move(sub);
          }
        }
        song.load_error = js.value("load_error", std::string());
        songs_.push_back(std::move(song));
      }
    }

    if (j.contains("instruments") && j["instruments"].is_array()) {
      for (const auto& ji : j["instruments"]) {
        MusicInstrument inst;
        inst.name = ji.value("name", "");
        inst.sample_index = ji.value("sample_index", 0);
        inst.attack = ji.value("attack", 0);
        inst.decay = ji.value("decay", 0);
        inst.sustain_level = ji.value("sustain_level", 0);
        inst.sustain_rate = ji.value("sustain_rate", 0);
        inst.gain = ji.value("gain", 0);
        inst.pitch_mult = ji.value("pitch_mult", 0);
        inst.use_adsr = ji.value("use_adsr", true);
        instruments_.push_back(std::move(inst));
      }
    }

    if (j.contains("samples") && j["samples"].is_array()) {
      for (const auto& jsample : j["samples"]) {
        MusicSample sample;
        sample.name = jsample.value("name", "");
        sample.loop_point = jsample.value("loop_point", 0);
        sample.loops = jsample.value("loops", false);
        sample.pcm_data = jsample.value("pcm_data", std::vector<int16_t>{});
        sample.brr_data = jsample.value("brr_data", std::vector<uint8_t>{});
        sample.sample_rate = jsample.value("sample_rate", 0);
        samples_.push_back(std::move(sample));
      }
    }

    overworld_song_count_ = j.value("overworld_song_count", 0);
    dungeon_song_count_ = j.value("dungeon_song_count", 0);
    credits_song_count_ = j.value("credits_song_count", 0);

    loaded_ = true;
    return absl::OkStatus();
  } catch (const std::exception& e) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Failed to parse music state: %s", e.what()));
  }
}

// =============================================================================
// Helper Functions
// =============================================================================

const char* GetVanillaSongName(int song_id) {
  if (song_id <= 0 || song_id > kVanillaSongCount) {
    return "Unknown";
  }
  return kVanillaSongs[song_id].name;
}

MusicBank::Bank GetVanillaSongBank(int song_id) {
  if (song_id <= 0 || song_id > kVanillaSongCount) {
    return MusicBank::Bank::Overworld;
  }
  return kVanillaSongs[song_id].bank;
}

MusicBank::BankSongRange MusicBank::GetBankSongRange(Bank bank) {
  if (const auto* metadata = GetMetadataForBank(bank)) {
    return BankSongRange{metadata->vanilla_start_id, metadata->vanilla_end_id};
  }
  return {};
}

uint8_t MusicBank::GetSpcBankId(Bank bank) {
  if (const auto* metadata = GetMetadataForBank(bank)) {
    return metadata->spc_bank;
  }
  return 0;
}

}  // namespace music
}  // namespace zelda3
}  // namespace yaze
