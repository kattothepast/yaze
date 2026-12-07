#ifndef YAZE_CLI_HANDLERS_GAME_ALTTPR_COMMANDS_H_
#define YAZE_CLI_HANDLERS_GAME_ALTTPR_COMMANDS_H_

#include "cli/service/resources/command_handler.h"

namespace yaze::cli::handlers {

/// Writes the US-layout view of an ALTTPR base, for editing in yaze.
class AlttprViewCommandHandler : public resources::CommandHandler {
 public:
  std::string GetName() const override { return "alttpr-view"; }
  std::string GetUsage() const override {
    return "alttpr-view --base <base.sfc> --out <view.sfc>";
  }
  std::string GetOutputTitle() const override { return "ALTTPR view"; }
  bool RequiresRom() const override { return false; }
  Descriptor Describe() const override {
    Descriptor d;
    d.display_name = "alttpr-view";
    d.summary =
        "Write an editable US-layout view of the ALTTPR base ROM (JP 1.0).";
    return d;
  }
  absl::Status ValidateArgs(const resources::ArgumentParser& parser) override {
    return parser.RequireArgs({"base", "out"});
  }
  absl::Status Execute(Rom* rom, const resources::ArgumentParser& parser,
                       resources::OutputFormatter& formatter) override;
};

/// Turns an edited view into a Futaba patch for the ALTTPR base.
class AlttprExportCommandHandler : public resources::CommandHandler {
 public:
  std::string GetName() const override { return "alttpr-export"; }
  std::string GetUsage() const override {
    return "alttpr-export --base <base.sfc> --view <edited view.sfc> "
           "--out <patch.asm> [--futaba-project <file.futaba>] "
           "[--no-terrain] [--no-music] [--map32 auto|never|always]";
  }
  std::string GetOutputTitle() const override { return "ALTTPR export"; }
  bool RequiresRom() const override { return false; }
  Descriptor Describe() const override {
    Descriptor d;
    d.display_name = "alttpr-export";
    d.summary =
        "Export overworld terrain and music edits made on an ALTTPR view as "
        "a Futaba patch for the base.";
    return d;
  }
  absl::Status ValidateArgs(const resources::ArgumentParser& parser) override;
  absl::Status Execute(Rom* rom, const resources::ArgumentParser& parser,
                       resources::OutputFormatter& formatter) override;
};

}  // namespace yaze::cli::handlers

#endif  // YAZE_CLI_HANDLERS_GAME_ALTTPR_COMMANDS_H_
