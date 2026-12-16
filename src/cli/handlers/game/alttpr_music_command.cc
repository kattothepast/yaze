#include "cli/handlers/game/alttpr_music_command.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "app/emu/audio/spc_song_render.h"
#include "rom/rom.h"
#include "zelda3/alttpr/alttpr_base.h"
#include "zelda3/alttpr/alttpr_export.h"
#include "zelda3/alttpr/alttpr_workflow.h"
#include "zelda3/music/midi_import.h"
#include "zelda3/music/music_bank.h"

namespace yaze::cli::handlers {

namespace {

namespace alttpr = zelda3::alttpr;
namespace music = zelda3::music;
namespace fs = std::filesystem;

absl::StatusOr<std::vector<uint8_t>> ReadAll(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return absl::NotFoundError(absl::StrCat("Cannot open ", path));
  return std::vector<uint8_t>{std::istreambuf_iterator<char>(in), {}};
}

absl::Status WriteAll(const std::string& path, const void* data, size_t n) {
  std::ofstream out(path, std::ios::binary);
  out.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
  if (!out)
    return absl::PermissionDeniedError(absl::StrCat("Cannot write ", path));
  return absl::OkStatus();
}

std::vector<uint8_t> StereoWav(const emu::RenderedAudio& audio) {
  const uint32_t data_size = static_cast<uint32_t>(audio.stereo.size() * 2);
  std::vector<uint8_t> out;
  auto u32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i)
      out.push_back(static_cast<uint8_t>(v >> (8 * i)));
  };
  auto u16 = [&](uint16_t v) {
    out.push_back(static_cast<uint8_t>(v));
    out.push_back(static_cast<uint8_t>(v >> 8));
  };
  out.insert(out.end(), {'R', 'I', 'F', 'F'});
  u32(36 + data_size);
  out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  u32(16);
  u16(1);
  u16(2);
  u32(static_cast<uint32_t>(audio.sample_rate));
  u32(static_cast<uint32_t>(audio.sample_rate) * 4);
  u16(4);
  u16(16);
  out.insert(out.end(), {'d', 'a', 't', 'a'});
  u32(data_size);
  const auto* bytes = reinterpret_cast<const uint8_t*>(audio.stereo.data());
  out.insert(out.end(), bytes, bytes + data_size);
  return out;
}

// The SPC upload chain each bank's songs come from.
uint32_t ChainPc(music::MusicBank::Bank bank) {
  switch (bank) {
    case music::MusicBank::Bank::Dungeon:
      return 0xD8000;
    case music::MusicBank::Bank::Credits:
      return 0xD5380;
    default:
      return 0xD1EF5;
  }
}

struct Replacement {
  int song_id = 0;
  std::string midi_path;
};

absl::StatusOr<Replacement> ParseSong(const std::string& arg) {
  std::vector<std::string> parts = absl::StrSplit(arg, absl::MaxSplits('=', 1));
  Replacement r;
  if (parts.size() != 2 || !absl::SimpleAtoi(parts[0], &r.song_id) ||
      parts[1].empty()) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "--song takes <number>=<file.mid> (e.g. 2=jingle.mid), not '%s'",
        arg));
  }
  r.midi_path = parts[1];
  return r;
}

}  // namespace

absl::Status AlttprMusicCommandHandler::ValidateArgs(
    const resources::ArgumentParser& parser) {
  if (parser.HasFlag("list-songs"))
    return parser.RequireArgs({"base"});
  if (!parser.GetStrings("render").empty() &&
      parser.GetStrings("song").empty())
    return parser.RequireArgs({"base", "preview-dir"});
  if (auto s = parser.RequireArgs({"base", "out"}); !s.ok())
    return s;
  if (parser.GetStrings("song").empty())
    return absl::InvalidArgumentError(
        "Give at least one --song <number>=<file.mid> (or --list-songs)");
  return absl::OkStatus();
}

absl::Status AlttprMusicCommandHandler::Execute(
    Rom* /*rom*/, const resources::ArgumentParser& parser,
    resources::OutputFormatter& formatter) {
  const std::string base_path = *parser.GetString("base");
  const std::string out_path = parser.GetString("out").value_or("");
  auto base_or = ReadAll(base_path);
  if (!base_or.ok())
    return base_or.status();
  const std::vector<uint8_t>& base = *base_or;
  const auto detection = alttpr::DetectBaseRom(base);
  if (!detection.is_base) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "%s is not an ALTTPR base ROM: %s", base_path, detection.detail));
  }

  Rom rom;
  Rom::LoadOptions load;
  load.strip_header = false;
  load.load_resource_labels = false;
  if (auto s = rom.LoadFromData(base, load); !s.ok())
    return s;
  music::MusicBank bank;
  if (auto s = bank.LoadFromRom(rom); !s.ok())
    return s;

  if (parser.HasFlag("list-songs")) {
    formatter.BeginArray("songs");
    for (int id = 1; id <= 34; ++id) {
      if (const auto* song = bank.GetSongById(id)) {
        formatter.AddArrayItem(absl::StrFormat(
            "%d: %s (%s)", id, song->name,
            song->bank == 0 ? "overworld" : song->bank == 1 ? "dungeon"
                                                            : "credits"));
      }
    }
    formatter.EndArray();
    return absl::OkStatus();
  }

  // --render: play songs of the ROM as it is (a patched build, say).
  if (parser.GetStrings("song").empty()) {
    const std::string dir = *parser.GetString("preview-dir");
    fs::create_directories(dir);
    double seconds = 40;
    if (auto v = parser.GetInt("preview-seconds"); v.ok())
      seconds = *v;
    formatter.BeginArray("previews");
    for (const auto& arg : parser.GetStrings("render")) {
      int id = 0;
      const auto* song = absl::SimpleAtoi(arg, &id) ? bank.GetSongById(id)
                                                     : nullptr;
      if (!song || id > 31) {
        return absl::InvalidArgumentError(absl::StrFormat(
            "--render %s: not an overworld or dungeon song (1-31)", arg));
      }
      auto audio = emu::RenderRomSong(
          base, ChainPc(static_cast<music::MusicBank::Bank>(song->bank)),
          static_cast<uint8_t>(id), seconds);
      if (!audio.ok())
        return audio.status();
      const std::string wav =
          (fs::path(dir) / absl::StrFormat("song%02d.wav", id)).string();
      const auto bytes = StereoWav(*audio);
      if (auto s = WriteAll(wav, bytes.data(), bytes.size()); !s.ok())
        return s;
      formatter.AddArrayItem(absl::StrFormat("%s (peak %d)", wav,
                                             emu::PeakLevel(*audio)));
    }
    formatter.EndArray();
    return absl::OkStatus();
  }

  music::MidiImportOptions options;
  if (auto v = parser.GetInt("max-voices"); v.ok())
    options.max_voices = *v;
  if (auto v = parser.GetInt("transpose"); v.ok())
    options.transpose = *v;

  std::vector<Replacement> replacements;
  for (const auto& arg : parser.GetStrings("song")) {
    auto r = ParseSong(arg);
    if (!r.ok())
      return r.status();
    // The base points song 15 (dark woods) at song 13's data.
    if (r->song_id == 13 || r->song_id == 15) {
      return absl::InvalidArgumentError(
          "Songs 13 and 15 share data the randomizer points at; pick "
          "another song");
    }
    auto* song = bank.GetSongById(r->song_id);
    if (!song || r->song_id > 31) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "Song %d is not an overworld or dungeon song (1-31; see --list-songs)",
          r->song_id));
    }
    replacements.push_back(*r);
  }

  formatter.BeginArray("songs");
  std::map<int, music::MusicBank::Bank> banks;
  for (const auto& r : replacements) {
    auto midi = ReadAll(r.midi_path);
    if (!midi.ok())
      return midi.status();
    music::MidiImportReport report;
    auto imported = music::ImportMidi(*midi, options, &report);
    if (!imported.ok()) {
      return absl::Status(imported.status().code(),
                          absl::StrCat(r.midi_path, ": ",
                                       imported.status().message()));
    }
    auto* song = bank.GetSongById(r.song_id);
    song->segments = imported->segments;
    song->loop_point = imported->loop_point;
    song->subroutines.clear();
    song->load_error.clear();
    song->modified = true;
    banks[r.song_id] = static_cast<music::MusicBank::Bank>(song->bank);
    formatter.AddArrayItem(absl::StrFormat(
        "%d %s <- %s: %s", r.song_id, song->name,
        fs::path(r.midi_path).filename().string(),
        report.notes_text.back()));
    for (size_t i = 0; i + 1 < report.notes_text.size(); ++i)
      formatter.AddArrayItem(absl::StrCat("  ", report.notes_text[i]));
  }
  formatter.EndArray();

  if (auto s = bank.SaveToRom(rom); !s.ok()) {
    return absl::Status(
        s.code(), absl::StrCat("The songs do not fit their banks: ",
                               s.message(),
                               ". Shorten them or replace fewer songs."));
  }

  // Only the music upload areas go into the patch.
  std::vector<uint8_t> edited(base.begin(), base.end());
  const size_t music_bytes = alttpr::ExportMusic(base, rom.vector(), edited);
  auto patch = alttpr::MakeBasePatch(
      base, edited,
      {"Music replacements for the ALTTPR base, exported by yaze.",
       "Apply with Futaba onto the base (or include from its build)."});
  if (!patch.ok())
    return patch.status();
  if (auto s = WriteAll(out_path, patch->futaba.data(), patch->futaba.size());
      !s.ok())
    return s;
  formatter.AddField("patch", out_path);
  formatter.AddField("changed_bytes", static_cast<uint64_t>(music_bytes));
  if (parser.HasFlag("futaba-project")) {
    auto project = alttpr::WriteFutabaProjectFor(out_path, base_path);
    if (!project.ok())
      return project.status();
    formatter.AddField("futaba_project", *project);
  }

  if (auto dir = parser.GetString("preview-dir")) {
    fs::create_directories(*dir);
    double seconds = 40;
    if (auto v = parser.GetInt("preview-seconds"); v.ok())
      seconds = *v;
    formatter.BeginArray("previews");
    for (const auto& r : replacements) {
      auto audio = emu::RenderRomSong(edited, ChainPc(banks[r.song_id]),
                                      static_cast<uint8_t>(r.song_id),
                                      seconds);
      if (!audio.ok())
        return audio.status();
      const std::string wav =
          (fs::path(*dir) /
           absl::StrFormat("song%02d_%s.wav", r.song_id,
                           fs::path(r.midi_path).stem().string()))
              .string();
      const auto bytes = StereoWav(*audio);
      if (auto s = WriteAll(wav, bytes.data(), bytes.size()); !s.ok())
        return s;
      formatter.AddArrayItem(absl::StrFormat("%s (peak %d)", wav,
                                             emu::PeakLevel(*audio)));
    }
    formatter.EndArray();
  }
  return absl::OkStatus();
}

}  // namespace yaze::cli::handlers
