#include "cli/handlers/game/alttpr_commands.h"

#include <filesystem>
#include <fstream>
#include <iterator>

#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "rom/futaba_patch.h"
#include "zelda3/alttpr/alttpr_base.h"
#include "zelda3/alttpr/alttpr_workflow.h"

namespace yaze::cli::handlers {

namespace {

namespace alttpr = zelda3::alttpr;

absl::StatusOr<std::vector<uint8_t>> ReadBase(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return absl::NotFoundError(absl::StrCat("Cannot open ", path));
  std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
  const auto detection = alttpr::DetectBaseRom(bytes);
  if (!detection.is_base) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "%s is not an ALTTPR base ROM: %s", path, detection.detail));
  }
  return bytes;
}

absl::Status WriteFile(const std::string& path, const void* data, size_t size) {
  std::ofstream out(path, std::ios::binary);
  if (!out)
    return absl::PermissionDeniedError(absl::StrCat("Cannot write ", path));
  out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
  if (!out)
    return absl::DataLossError(absl::StrCat("Writing ", path, " failed"));
  return absl::OkStatus();
}

}  // namespace

absl::Status AlttprViewCommandHandler::Execute(
    Rom* /*rom*/, const resources::ArgumentParser& parser,
    resources::OutputFormatter& formatter) {
  const std::string base_path = *parser.GetString("base");
  const std::string out_path = *parser.GetString("out");
  if (std::filesystem::exists(out_path) &&
      std::filesystem::equivalent(base_path, out_path)) {
    return absl::InvalidArgumentError("--out must not be the base ROM");
  }
  auto base = ReadBase(base_path);
  if (!base.ok())
    return base.status();
  std::vector<std::string> notes;
  const auto view = alttpr::BuildUsView(*base, &notes);
  if (auto status = WriteFile(out_path, view.data(), view.size());
      !status.ok())
    return status;
  formatter.AddField("view", out_path);
  formatter.BeginArray("notes");
  for (const auto& note : notes)
    formatter.AddArrayItem(note);
  formatter.EndArray();
  return absl::OkStatus();
}

absl::Status AlttprExportCommandHandler::ValidateArgs(
    const resources::ArgumentParser& parser) {
  if (auto status = parser.RequireArgs({"base", "view", "out"}); !status.ok())
    return status;
  const auto map32 = parser.GetString("map32").value_or("auto");
  if (map32 != "auto" && map32 != "never" && map32 != "always")
    return absl::InvalidArgumentError("--map32 is auto, never or always");
  if (parser.HasFlag("no-terrain") && parser.HasFlag("no-music"))
    return absl::InvalidArgumentError("Nothing to export");
  return absl::OkStatus();
}

absl::Status AlttprExportCommandHandler::Execute(
    Rom* /*rom*/, const resources::ArgumentParser& parser,
    resources::OutputFormatter& formatter) {
  const std::string base_path = *parser.GetString("base");
  const std::string view_path = *parser.GetString("view");
  const std::string out_path = *parser.GetString("out");
  auto base = ReadBase(base_path);
  if (!base.ok())
    return base.status();
  std::ifstream in(view_path, std::ios::binary);
  if (!in)
    return absl::NotFoundError(absl::StrCat("Cannot open ", view_path));
  const std::vector<uint8_t> view{std::istreambuf_iterator<char>(in), {}};

  alttpr::BaseExportSettings settings;
  settings.terrain = !parser.HasFlag("no-terrain");
  settings.music = !parser.HasFlag("no-music");
  const auto map32 = parser.GetString("map32").value_or("auto");
  settings.terrain_options.map32_expansion =
      map32 == "never"    ? alttpr::Map32Expansion::kNever
      : map32 == "always" ? alttpr::Map32Expansion::kAlways
                          : alttpr::Map32Expansion::kWhenNeeded;
  settings.header = {
      "Overworld and music edits for the ALTTPR base, exported by yaze.",
      absl::StrCat("Edited view: ",
                   std::filesystem::path(view_path).filename().string())};
  auto result = alttpr::ExportBasePatchFromView(*base, view, settings);
  if (!result.ok())
    return result.status();
  if (auto status = WriteFile(out_path, result->patch.futaba.data(),
                              result->patch.futaba.size());
      !status.ok())
    return status;
  if (auto project = parser.GetString("futaba-project")) {
    const auto dir = std::filesystem::path(*project).parent_path();
    auto relative = [&](const std::string& p) {
      return std::filesystem::absolute(p)
          .lexically_relative(std::filesystem::absolute(dir.empty() ? "." : dir))
          .generic_string();
    };
    // The patched ROM goes next to the patch.
    const std::string built =
        std::filesystem::path(out_path).replace_extension(".sfc").string();
    const std::string text = rom::WriteFutabaProject(
        relative(out_path), relative(base_path), relative(built));
    if (auto status = WriteFile(*project, text.data(), text.size());
        !status.ok())
      return status;
    formatter.AddField("futaba_project", *project);
  }
  formatter.AddField("patch", out_path);
  formatter.AddField("changed_bytes", static_cast<uint64_t>(result->patch.changed_bytes));
  formatter.AddField("runs", static_cast<uint64_t>(result->patch.runs.size()));
  formatter.BeginArray("changed_screens");
  for (int screen : result->terrain.changed_screens)
    formatter.AddArrayItem(absl::StrFormat("$%02X", screen));
  formatter.EndArray();
  formatter.AddField("changed_tile16", result->terrain.changed_tile16);
  formatter.AddField("changed_map32", result->terrain.changed_map32);
  formatter.AddField("moved_streams", result->terrain.moved_streams);
  formatter.AddField("map32_tables_relocated", result->terrain.map32_expanded);
  formatter.AddField("music_bytes", static_cast<uint64_t>(result->music_bytes));
  formatter.BeginArray("warnings");
  for (const auto& warning : result->warnings)
    formatter.AddArrayItem(warning);
  formatter.EndArray();
  return absl::OkStatus();
}

}  // namespace yaze::cli::handlers
