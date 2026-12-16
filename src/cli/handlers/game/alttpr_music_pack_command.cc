#include "cli/handlers/game/alttpr_music_pack_command.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "app/emu/audio/spc_song_render.h"
#include "zelda3/alttpr/alttpr_base.h"
#include "zelda3/alttpr/alttpr_export.h"
#include "zelda3/alttpr/alttpr_workflow.h"
#include "zelda3/music/midi_import.h"
#include "zelda3/music/music_bank.h"
#include "zelda3/music/music_pack.h"
#include "zelda3/music/tracker_import.h"
#include "zelda3/music/tracker_module.h"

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

bool IsMidi(const std::vector<uint8_t>& data) {
  return data.size() >= 4 && data[0] == 'M' && data[1] == 'T' &&
         data[2] == 'h' && data[3] == 'd';
}

absl::StatusOr<std::vector<std::pair<int, int>>> ParseBanks(
    const std::string& arg) {
  std::vector<std::pair<int, int>> runs;
  for (absl::string_view part : absl::StrSplit(arg, ',')) {
    std::vector<std::string> ends = absl::StrSplit(part, '-');
    int a = 0, b = 0;
    auto hex = [](const std::string& s, int* v) {
      std::string t = s;
      if (!t.empty() && t[0] == '$') t = t.substr(1);
      return absl::SimpleHexAtoi(t, v);
    };
    if (ends.empty() || ends.size() > 2 || !hex(ends[0], &a) ||
        !hex(ends.back(), &b) || b < a) {
      return absl::InvalidArgumentError(absl::StrFormat(
          "--music-banks takes hex bank runs like 3C-3E,34-35, not '%s'", arg));
    }
    runs.push_back({a & 0x7F, b & 0x7F});
  }
  return runs;
}

// The chain a song of a (possibly packed) ROM plays from.
absl::StatusOr<uint32_t> ChainForSong(std::span<const uint8_t> rom, int id) {
  auto chains = music::ReadSpcLoaderChains(rom);
  if (!chains.ok())
    return chains.status();
  const int bank = music::PackBankForSong(id);
  if (bank < 0)
    return absl::InvalidArgumentError(
        absl::StrFormat("Song %d is not a game song (1-34)", id));
  return (*chains)[bank + 1];
}

absl::Status Render(std::span<const uint8_t> rom, int id, double seconds,
                    const std::string& wav,
                    resources::OutputFormatter& formatter) {
  auto chain = ChainForSong(rom, id);
  if (!chain.ok())
    return chain.status();
  auto audio = emu::RenderRomSong(rom, *chain, static_cast<uint8_t>(id), seconds);
  if (!audio.ok())
    return audio.status();
  const auto bytes = StereoWav(*audio);
  if (auto s = WriteAll(wav, bytes.data(), bytes.size()); !s.ok())
    return s;
  formatter.AddArrayItem(
      absl::StrFormat("%s (peak %d)", wav, emu::PeakLevel(*audio)));
  return absl::OkStatus();
}

int PercentOr(const resources::ArgumentParser& parser, const char* name,
              int fallback) {
  auto v = parser.GetInt(name);
  return v.ok() ? *v : fallback;
}

// The --song arguments, then the lines of --songs-file: "<number>=<file>"
// per line, # starts a comment, and a file named without a directory part
// is looked for next to the list.
absl::StatusOr<std::vector<std::string>> SongArgs(
    const resources::ArgumentParser& parser) {
  std::vector<std::string> out = parser.GetStrings("song");
  auto list = parser.GetString("songs-file");
  if (!list)
    return out;
  std::ifstream in(*list);
  if (!in)
    return absl::NotFoundError(absl::StrCat("Cannot read ", *list));
  const fs::path dir = fs::path(*list).parent_path();
  std::string line;
  int number = 0;
  while (std::getline(in, line)) {
    ++number;
    if (auto hash = line.find('#'); hash != std::string::npos)
      line.resize(hash);
    const std::string entry(absl::StripAsciiWhitespace(line));
    if (entry.empty())
      continue;
    std::vector<std::string> parts =
        absl::StrSplit(entry, absl::MaxSplits('=', 1));
    if (parts.size() != 2)
      return absl::InvalidArgumentError(absl::StrFormat(
          "%s line %d: expected <number>=<file>, not '%s'", *list, number,
          entry));
    const std::string id(absl::StripAsciiWhitespace(parts[0]));
    fs::path file(std::string(absl::StripAsciiWhitespace(parts[1])));
    if (file.is_relative())
      file = dir / file;
    out.push_back(absl::StrCat(id, "=", file.string()));
  }
  return out;
}

}  // namespace

absl::Status AlttprMusicPackCommandHandler::ValidateArgs(
    const resources::ArgumentParser& parser) {
  if (parser.GetString("info"))
    return absl::OkStatus();
  const bool no_songs =
      parser.GetStrings("song").empty() && !parser.GetString("songs-file");
  if (!parser.GetStrings("render").empty() && no_songs)
    return parser.RequireArgs({"base", "preview-dir"});
  if (auto s = parser.RequireArgs({"base", "out"}); !s.ok())
    return s;
  if (no_songs && !parser.HasFlag("silence-unreplaced"))
    return absl::InvalidArgumentError(
        "Give at least one --song <number>=<file> or a --songs-file (or "
        "--silence-unreplaced)");
  return absl::OkStatus();
}

absl::Status AlttprMusicPackCommandHandler::Execute(
    Rom* /*rom*/, const resources::ArgumentParser& parser,
    resources::OutputFormatter& formatter) {
  // --info: what a module holds and how it would map.
  if (auto info = parser.GetString("info")) {
    auto data = ReadAll(*info);
    if (!data.ok())
      return data.status();
    auto module = music::LoadTrackerModule(*data);
    if (!module.ok())
      return module.status();
    formatter.AddField("format", music::TrackerFormatName(module->format));
    formatter.AddField("title", module->title);
    formatter.AddField("channels", module->channels);
    formatter.AddField("orders", static_cast<int>(module->orders.size()));
    formatter.AddField("speed", module->initial_speed);
    formatter.AddField("tempo", module->initial_tempo);
    formatter.BeginArray("samples");
    for (size_t i = 0; i < module->samples.size(); ++i) {
      const auto& s = module->samples[i];
      if (s.pcm.empty())
        continue;
      formatter.AddArrayItem(absl::StrFormat(
          "%d \"%s\": %zu frames at %.0f Hz%s, vanilla guess %d", i, s.name,
          s.pcm.size(), s.c5_rate, s.loops ? " (loops)" : "",
          music::GuessVanillaInstrument(s.name, s)));
    }
    formatter.EndArray();
    return absl::OkStatus();
  }

  const std::string base_path = *parser.GetString("base");
  auto base_or = ReadAll(base_path);
  if (!base_or.ok())
    return base_or.status();
  const std::vector<uint8_t>& base = *base_or;
  double seconds = 40;
  if (auto v = parser.GetInt("preview-seconds"); v.ok())
    seconds = *v;

  auto song_args = SongArgs(parser);
  if (!song_args.ok())
    return song_args.status();
  // --render: songs of a ROM as it is.
  if (song_args->empty() && !parser.GetStrings("render").empty()) {
    const std::string dir = *parser.GetString("preview-dir");
    fs::create_directories(dir);
    formatter.BeginArray("previews");
    for (const auto& arg : parser.GetStrings("render")) {
      int id = 0;
      if (!absl::SimpleAtoi(arg, &id))
        return absl::InvalidArgumentError(absl::StrCat("--render ", arg));
      if (auto s = Render(base, id, seconds,
                          (fs::path(dir) / absl::StrFormat("song%02d.wav", id))
                              .string(),
                          formatter);
          !s.ok())
        return s;
    }
    formatter.EndArray();
    return absl::OkStatus();
  }

  const auto detection = alttpr::DetectBaseRom(base);
  if (!detection.is_base) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "%s is not an ALTTPR base ROM: %s", base_path, detection.detail));
  }

  music::TrackerImportOptions topt;
  if (auto v = parser.GetInt("max-voices"); v.ok()) topt.max_voices = *v;
  if (auto v = parser.GetInt("transpose"); v.ok()) topt.transpose = *v;
  topt.volume = PercentOr(parser, "volume", 100) / 100.0;
  topt.stereo_separation = PercentOr(parser, "separation", 60) / 100.0;
  topt.restrike_at_boundaries = parser.HasFlag("restrike");
  topt.compress_phrases = !parser.HasFlag("no-compress");
  if (auto v = parser.GetInt("max-seconds"); v.ok()) {
    if (*v < 5)
      return absl::InvalidArgumentError("--max-seconds takes 5 or more");
    topt.max_seconds = *v;
  }
  topt.vanilla_instruments = parser.HasFlag("vanilla-instruments");
  // --map <song>:<sample>=<instrument>
  std::map<int, std::map<int, int>> maps;
  for (const auto& arg : parser.GetStrings("map")) {
    int song = 0, sample = 0, ins = 0;
    std::vector<std::string> a = absl::StrSplit(arg, absl::ByAnyChar(":="));
    if (a.size() != 3 || !absl::SimpleAtoi(a[0], &song) ||
        !absl::SimpleAtoi(a[1], &sample) || !absl::SimpleAtoi(a[2], &ins))
      return absl::InvalidArgumentError(absl::StrFormat(
          "--map takes <song>:<sample>=<instrument> (e.g. 2:3=22), not '%s'",
          arg));
    maps[song][sample] = ins;
  }
  music::MidiImportOptions mopt;
  if (auto v = parser.GetInt("max-voices"); v.ok()) mopt.max_voices = *v;
  if (auto v = parser.GetInt("transpose"); v.ok()) mopt.transpose = *v;

  std::vector<music::PackSong> songs;
  formatter.BeginArray("songs");
  for (const auto& arg : *song_args) {
    std::vector<std::string> parts = absl::StrSplit(arg, absl::MaxSplits('=', 1));
    int id = 0;
    if (parts.size() != 2 || !absl::SimpleAtoi(parts[0], &id) || parts[1].empty())
      return absl::InvalidArgumentError(absl::StrFormat(
          "--song takes <number>=<file> (e.g. 2=overworld.xm), not '%s'", arg));
    if (music::PackBankForSong(id) < 0)
      return absl::InvalidArgumentError(
          absl::StrFormat("Song %d is not a game song (1-34)", id));
    auto data = ReadAll(parts[1]);
    if (!data.ok())
      return data.status();
    music::PackSong ps;
    ps.id = id;
    ps.label = fs::path(parts[1]).filename().string();
    std::error_code ec;
    ps.source_key = fs::weakly_canonical(parts[1], ec).string();
    if (auto m = maps.find(id); m != maps.end())
      for (const auto& [sample, ins] : m->second)
        ps.source_key += absl::StrFormat("|%d=%d", sample, ins);
    std::vector<std::string> notes;
    if (IsMidi(*data)) {
      music::MidiImportReport report;
      auto song = music::ImportMidi(*data, mopt, &report);
      if (!song.ok())
        return absl::Status(song.status().code(),
                            absl::StrCat(parts[1], ": ", song.status().message()));
      ps.song = std::move(*song);
      notes = report.notes_text;
    } else {
      music::TrackerImportOptions o = topt;
      if (auto m = maps.find(id); m != maps.end())
        o.vanilla_for_sample = m->second;
      auto imported = music::ImportTrackerFile(*data, o);
      if (!imported.ok())
        return absl::Status(imported.status().code(),
                            absl::StrCat(parts[1], ": ",
                                         imported.status().message()));
      ps.song = std::move(imported->song);
      for (const auto& ins : imported->instruments)
        ps.instruments.push_back(music::ToPackInstrument(ins));
      notes = imported->report.notes_text;
    }
    formatter.AddArrayItem(absl::StrFormat(
        "%d <- %s: %s", id, ps.label, notes.empty() ? "" : notes.front()));
    for (size_t i = 1; i < notes.size(); ++i)
      formatter.AddArrayItem(absl::StrCat("  ", notes[i]));
    songs.push_back(std::move(ps));
  }
  formatter.EndArray();

  music::MusicPackOptions popt;
  popt.keep_unreplaced = !parser.HasFlag("silence-unreplaced");
  popt.echo = parser.HasFlag("keep-echo");
  if (auto v = parser.GetInt("max-rate"); v.ok()) popt.max_sample_rate = *v;
  if (auto b = parser.GetString("music-banks")) {
    auto runs = ParseBanks(*b);
    if (!runs.ok())
      return runs.status();
    popt.rom_banks = std::move(*runs);
  }
  std::vector<uint8_t> edited(base.begin(), base.end());
  auto report = music::BuildMusicPack(edited, songs, popt);
  if (!report.ok())
    return report.status();
  formatter.BeginArray("banks");
  for (const auto& b : report->banks) {
    formatter.AddArrayItem(absl::StrFormat(
        "%s: %d songs, %d instruments (%d samples of their own), %d bytes of "
        "songs, %d of samples, %d free%s",
        b.name, b.songs, b.instruments, b.custom_samples, b.song_bytes,
        b.sample_bytes, b.free_bytes,
        b.sample_rate_scale < 0.999
            ? absl::StrFormat(", samples at %.0f%% rate",
                              b.sample_rate_scale * 100)
            : ""));
  }
  for (size_t i = 0; i < 4; ++i) {
    formatter.AddArrayItem(absl::StrFormat(
        "%s chain: $%06X, %u bytes", music::kSpcLoaders[i].name,
        report->chain_pc[i], report->chain_size[i]));
  }
  for (const auto& n : report->notes_text) formatter.AddArrayItem(n);
  formatter.EndArray();

  const std::string out_path = *parser.GetString("out");
  auto patch = alttpr::MakeBasePatch(
      base, edited,
      {"Music pack for the ALTTPR base, exported by yaze: every song bank",
       "rebuilt in free banks, the SPC loaders repointed.",
       "Apply with Futaba onto the base (or include from its build)."});
  if (!patch.ok())
    return patch.status();
  if (auto s = WriteAll(out_path, patch->futaba.data(), patch->futaba.size());
      !s.ok())
    return s;
  formatter.AddField("patch", out_path);
  formatter.AddField("changed_bytes", static_cast<uint64_t>(patch->changed_bytes));
  if (parser.HasFlag("futaba-project")) {
    auto project = alttpr::WriteFutabaProjectFor(out_path, base_path);
    if (!project.ok())
      return project.status();
    formatter.AddField("futaba_project", *project);
  }
  if (auto rom_out = parser.GetString("rom-out")) {
    if (auto s = WriteAll(*rom_out, edited.data(), edited.size()); !s.ok())
      return s;
    formatter.AddField("rom", *rom_out);
  }
  if (auto dir = parser.GetString("preview-dir")) {
    fs::create_directories(*dir);
    formatter.BeginArray("previews");
    for (const auto& s : songs) {
      const std::string wav =
          (fs::path(*dir) / absl::StrFormat("song%02d_%s.wav", s.id,
                                            fs::path(s.label).stem().string()))
              .string();
      if (auto st = Render(edited, s.id, seconds, wav, formatter); !st.ok())
        return st;
    }
    formatter.EndArray();
  }
  return absl::OkStatus();
}

}  // namespace yaze::cli::handlers
