#ifndef YAZE_CLI_HANDLERS_GAME_ALTTPR_MUSIC_COMMAND_H_
#define YAZE_CLI_HANDLERS_GAME_ALTTPR_MUSIC_COMMAND_H_

#include "cli/service/resources/command_handler.h"

namespace yaze::cli::handlers {

/// Replaces songs of an ALTTPR base with MIDI files and writes a Futaba
/// patch with only the music changes.
class AlttprMusicCommandHandler : public resources::CommandHandler {
 public:
  std::string GetName() const override { return "alttpr-music"; }
  std::string GetUsage() const override {
    return "alttpr-music --base <base.sfc> --out <patch.asm> "
           "--song <number>=<file.mid> [--song ...] [--futaba-project] "
           "[--preview-dir <dir>] [--preview-seconds <n>] "
           "[--max-voices <1-8>] [--transpose <semitones>]\n"
           "       alttpr-music --base <rom.sfc> --render <number> [--render ...] "
           "--preview-dir <dir> [--preview-seconds <n>]\n"
           "       alttpr-music --base <base.sfc> --list-songs";
  }
  std::string GetOutputTitle() const override { return "ALTTPR music"; }
  bool RequiresRom() const override { return false; }
  Descriptor Describe() const override {
    Descriptor d;
    d.display_name = "alttpr-music";
    d.summary =
        "Replace ALTTPR base songs with MIDI files and export a Futaba patch.";
    return d;
  }
  absl::Status ValidateArgs(const resources::ArgumentParser& parser) override;
  absl::Status Execute(Rom* rom, const resources::ArgumentParser& parser,
                       resources::OutputFormatter& formatter) override;
};

}  // namespace yaze::cli::handlers

#endif  // YAZE_CLI_HANDLERS_GAME_ALTTPR_MUSIC_COMMAND_H_
