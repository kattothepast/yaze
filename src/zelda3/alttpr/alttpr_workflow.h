#ifndef YAZE_ZELDA3_ALTTPR_ALTTPR_WORKFLOW_H
#define YAZE_ZELDA3_ALTTPR_ALTTPR_WORKFLOW_H

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "app/gfx/types/snes_tile.h"
#include "zelda3/alttpr/alttpr_export.h"
#include "zelda3/overworld/overworld_map.h"

/**
 * @file alttpr_workflow.h
 * @brief From an edited view to a Futaba patch for the ALTTPR base.
 *
 * Open the US view of the base (BuildUsView) in the editors, change the
 * overworld terrain, tile16 and music, then export: the terrain is rewritten
 * in the JP layout, music bytes are copied, and the difference from the base
 * becomes a patch the base's own build can include.
 */
namespace yaze::zelda3::alttpr {

/// Modes in which the base stamps a tile over the overworld at runtime.
enum StampMode : uint8_t {
  kBonkTrees = 1,  // bonk drops: the trees that hide items
  kInverted = 2,   // inverted mode only
  kAnyMode = 4,    // any mode, depending on game state
};

/// One tile16 the base writes over a screen's terrain when it loads.
struct RuntimeStamp {
  uint8_t screen;  // overworld screen ($00-$7F)
  uint8_t x;       // tile16 column in the screen (0-31)
  uint8_t y;       // tile16 row in the screen (0-31)
  uint8_t modes;   // StampMode bits
};
std::span<const RuntimeStamp> RuntimeStamps();

/// One line per screen whose edited tiles the base overwrites at runtime.
std::vector<std::string> StampWarnings(const OverworldMapTiles& before,
                                       const OverworldMapTiles& after);

struct BaseExportSettings {
  bool terrain = true;
  bool music = true;
  TerrainExportOptions terrain_options;
  // Comment lines at the top of the patch.
  std::vector<std::string> header;
};

struct BaseExportResult {
  PatchExport patch;
  TerrainExportReport terrain;
  size_t music_bytes = 0;
  // Things that will not look as edited in game (runtime stamps).
  std::vector<std::string> warnings;
};

/**
 * @brief The patch for edits held by the editors.
 *
 * @p tiles and @p tile16 are the overworld model; @p view the edited view's
 * bytes, from which music changes are taken.
 */
absl::StatusOr<BaseExportResult> ExportBasePatch(
    std::span<const uint8_t> base, const OverworldMapTiles& tiles,
    std::span<const gfx::Tile16> tile16, std::span<const uint8_t> view,
    const BaseExportSettings& settings);

/// The same, for an edited view saved to disk: loads its overworld.
absl::StatusOr<BaseExportResult> ExportBasePatchFromView(
    std::span<const uint8_t> base, std::span<const uint8_t> view,
    const BaseExportSettings& settings);

/// The file an ALTTPR base is edited through: `<stem>.view.sfc` beside it.
struct ViewFile {
  std::string path;
  bool created = false;  // written now, rather than found from earlier work
  std::vector<std::string> notes;  // what the view hides (BuildUsView)
};

/**
 * @brief If @p path is an ALTTPR base, its view file; nullopt otherwise.
 *
 * The view is written when it does not exist yet. An existing one holds
 * earlier edits and is kept as it is.
 */
absl::StatusOr<std::optional<ViewFile>> PrepareViewFile(
    const std::string& path);

/// The base beside a view file (`<stem>.sfc` for `<stem>.view.sfc`), if
/// that file exists and is an ALTTPR base.
std::optional<std::string> BaseForViewFile(const std::string& view_path);

/// Writes `<patch stem>.futaba` beside @p patch_path: a project that applies
/// the patch to @p base_path and builds `<patch stem>.sfc`. Returns its path.
absl::StatusOr<std::string> WriteFutabaProjectFor(const std::string& patch_path,
                                                  const std::string& base_path);

}  // namespace yaze::zelda3::alttpr

#endif  // YAZE_ZELDA3_ALTTPR_ALTTPR_WORKFLOW_H
