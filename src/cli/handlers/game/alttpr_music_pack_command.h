#ifndef YAZE_CLI_HANDLERS_GAME_ALTTPR_MUSIC_PACK_COMMAND_H_
#define YAZE_CLI_HANDLERS_GAME_ALTTPR_MUSIC_PACK_COMMAND_H_

#include "cli/service/resources/command_handler.h"

namespace yaze::cli::handlers {

/// Rebuilds all of an ALTTPR base's music from tracker modules (MOD, S3M,
/// XM, IT) and MIDI files, with samples of their own, moved to free banks.
class AlttprMusicPackCommandHandler : public resources::CommandHandler {
 public:
  std::string GetName() const override { return "alttpr-music-pack"; }
  std::string GetUsage() const override {
    return "alttpr-music-pack --base <base.sfc> --out <patch.asm> "
           "--song <number>=<file.mod|s3m|xm|it|mid> [--song ...] [--songs-file <list>] "
           "[--silence-unreplaced] [--keep-echo] [--vanilla-instruments] "
           "[--map <song>:<sample>=<instrument>] [--music-banks 3C-3E,34-35,38] "
           "[--max-voices <1-8>] [--transpose <n>] [--volume <percent>] "
           "[--separation <percent>] [--restrike] [--no-compress] [--max-seconds <n>] "
           "[--max-rate <hz>] "
           "[--rom-out <file.sfc>] [--futaba-project] "
           "[--preview-dir <dir>] [--preview-seconds <n>]\n"
           "       alttpr-music-pack --base <rom.sfc> --render <number> "
           "[--render ...] --preview-dir <dir>\n"
           "       alttpr-music-pack --info <file.mod|s3m|xm|it>";
  }
  std::string GetOutputTitle() const override { return "ALTTPR music pack"; }
  bool RequiresRom() const override { return false; }
  Descriptor Describe() const override {
    Descriptor d;
    d.display_name = "alttpr-music-pack";
    d.summary =
        "Replace all ALTTPR music with tracker modules and custom samples.";
    return d;
  }
  absl::Status ValidateArgs(const resources::ArgumentParser& parser) override;
  absl::Status Execute(Rom* rom, const resources::ArgumentParser& parser,
                       resources::OutputFormatter& formatter) override;
};

}  // namespace yaze::cli::handlers

#endif  // YAZE_CLI_HANDLERS_GAME_ALTTPR_MUSIC_PACK_COMMAND_H_
