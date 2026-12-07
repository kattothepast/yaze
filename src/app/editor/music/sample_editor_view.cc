#include "app/editor/music/sample_editor_view.h"
#include "util/i18n/tr.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <optional>

#include "absl/strings/str_format.h"
#include "app/gui/core/icons.h"
#include "app/gui/core/style_guard.h"
#include "app/gui/core/theme_manager.h"
#include "app/gui/core/ui_helpers.h"
#include "app/gui/plots/implot_support.h"
#include "app/gui/widgets/centered_icon_button.h"
#include "imgui/imgui.h"
#include "implot.h"
#include "util/file_util.h"
#include "zelda3/music/spc_parser.h"

namespace yaze {
namespace editor {
namespace music {

using namespace yaze::zelda3::music;

static void HelpMarker(const char* desc, bool show_details) {
  ImGui::TextDisabled("(?)");
  if ((show_details || ImGui::GetIO().KeyAlt) && ImGui::IsItemHovered()) {
    ImGui::BeginTooltip();
    {
      gui::TextWrapScope wrap_scope(ImGui::GetFontSize() * 35.0f);
      ImGui::TextUnformatted(desc);
    }
    ImGui::EndTooltip();
  }
}

void SampleEditorView::Draw(MusicBank& bank) {
  // Layout: List (20%), Properties (25%), Waveform (Rest)
  float total_w = ImGui::GetContentRegionAvail().x;
  float list_w = std::max(150.0f, total_w * 0.2f);
  float props_w = std::max(220.0f, total_w * 0.25f);

  ImGui::BeginChild("SampleList", ImVec2(list_w, 0), ImGuiChildFlags_Borders);
  DrawSampleList(bank);
  ImGui::EndChild();

  ImGui::SameLine();

  ImGui::BeginChild("SampleProps", ImVec2(props_w, 0), ImGuiChildFlags_Borders);
  if (selected_sample_index_ >= 0 &&
      selected_sample_index_ < static_cast<int>(bank.GetSampleCount())) {
    DrawProperties(*bank.GetSample(selected_sample_index_));
  } else {
    ImGui::TextDisabled(tr("Select a sample"));
  }
  ImGui::EndChild();

  ImGui::SameLine();

  ImGui::BeginChild("SampleWaveform", ImVec2(0, 0), ImGuiChildFlags_Borders);
  if (selected_sample_index_ >= 0 &&
      selected_sample_index_ < static_cast<int>(bank.GetSampleCount())) {
    DrawWaveform(*bank.GetSample(selected_sample_index_));
  }
  ImGui::EndChild();
}

namespace {
// Import rates offered in the UI. 0 keeps the source rate (capped at 32 kHz).
constexpr int kImportRates[] = {0, 32000, 16000, 12000, 8000};
constexpr const char* kImportRateLabels[] = {"Source rate (max 32 kHz)",
                                             "32000 Hz", "16000 Hz",
                                             "12000 Hz", "8000 Hz"};

bool HasExtension(const std::string& path, const char* ext) {
  const size_t n = std::strlen(ext);
  if (path.size() < n)
    return false;
  for (size_t i = 0; i < n; ++i) {
    if (std::tolower(static_cast<unsigned char>(path[path.size() - n + i])) !=
        ext[i])
      return false;
  }
  return true;
}

std::string StemOf(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  return dot == std::string::npos ? name : name.substr(0, dot);
}
}  // namespace

void SampleEditorView::ImportFromFile(MusicBank& bank,
                                      const std::string& path) {
  const int replace =
      import_replace_selected_ &&
              selected_sample_index_ >= 0 &&
              selected_sample_index_ < static_cast<int>(bank.GetSampleCount())
          ? selected_sample_index_
          : -1;
  absl::StatusOr<int> result;
  if (HasExtension(path, ".brr")) {
    result = bank.ImportSampleFromBrr(path, StemOf(path), replace);
  } else {
    MusicBank::SampleImportOptions options;
    options.target_rate = kImportRates[import_rate_choice_];
    options.normalize = import_normalize_;
    options.replace_index = replace;
    result = bank.ImportSampleFromWav(path, StemOf(path), options);
  }
  if (!result.ok()) {
    status_message_ = std::string(result.status().message());
    status_is_error_ = true;
    return;
  }
  selected_sample_index_ = *result;
  const auto* sample = bank.GetSample(*result);
  status_message_ = absl::StrFormat(
      "Imported %s: %zu bytes BRR%s", sample->name, sample->brr_data.size(),
      sample->sample_rate > 0
          ? absl::StrFormat(" at %d Hz", sample->sample_rate)
          : std::string());
  status_is_error_ = false;
  if (on_edit_)
    on_edit_();
}

void SampleEditorView::DrawImportControls(MusicBank& bank) {
  if (ImGui::Button(ICON_MD_FILE_OPEN " Import WAV/BRR")) {
    util::FileDialogOptions options;
    options.filters = {{"Audio samples", "wav,brr"}, {"All files", "*"}};
    const std::string path = util::FileDialogWrapper::ShowOpenFileDialog(options);
    if (!path.empty())
      ImportFromFile(bank, path);
  }
  ImGui::SameLine();
  {
    const bool can_export =
        selected_sample_index_ >= 0 &&
        selected_sample_index_ < static_cast<int>(bank.GetSampleCount()) &&
        bank.GetSample(selected_sample_index_)->IsLoaded();
    gui::DisabledScope disabled_export(!can_export);
    if (ImGui::Button(ICON_MD_SAVE_ALT " Export WAV") && can_export) {
      const std::string path = util::FileDialogWrapper::ShowSaveFileDialog(
          bank.GetSample(selected_sample_index_)->name + ".wav", "wav");
      if (!path.empty()) {
        auto status = bank.ExportSampleToWav(selected_sample_index_, path);
        status_message_ = status.ok() ? "Exported " + path
                                      : std::string(status.message());
        status_is_error_ = !status.ok();
      }
    }
  }

  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::Combo("##ImportRate", &import_rate_choice_, kImportRateLabels,
               IM_ARRAYSIZE(kImportRateLabels));
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(tr("Rate WAV imports are resampled to. Lower rates use "
                         "less of the shared sample space."));
  }
  ImGui::Checkbox(tr("Normalize"), &import_normalize_);
  ImGui::SameLine();
  ImGui::Checkbox(tr("Replace selected"), &import_replace_selected_);

  const auto space = bank.GetSampleSpace();
  if (space.capacity_bytes > 0) {
    const float used = static_cast<float>(space.used_bytes) /
                       static_cast<float>(space.capacity_bytes);
    const std::string overlay =
        absl::StrFormat("%d / %d bytes", space.used_bytes,
                        space.capacity_bytes);
    ImGui::ProgressBar(std::min(used, 1.0f), ImVec2(-FLT_MIN, 0),
                       overlay.c_str());
    if (space.used_bytes > space.capacity_bytes) {
      ImGui::TextColored(gui::GetErrorColor(),
                         tr("Over by %d bytes: saving will fail"),
                         space.used_bytes - space.capacity_bytes);
    }
    ImGui::TextDisabled(tr("Directory: %d / %d slots"),
                        static_cast<int>(bank.GetSampleCount()),
                        space.directory_capacity);
  }
  if (!status_message_.empty()) {
    ImGui::PushTextWrapPos(0.0f);
    if (status_is_error_)
      ImGui::TextColored(gui::GetErrorColor(), "%s", status_message_.c_str());
    else
      ImGui::TextDisabled("%s", status_message_.c_str());
    ImGui::PopTextWrapPos();
  }
}

void SampleEditorView::DrawSampleList(MusicBank& bank) {
  DrawImportControls(bank);

  ImGui::Separator();

  for (size_t i = 0; i < bank.GetSampleCount(); ++i) {
    const auto* sample = bank.GetSample(i);
    std::string label = absl::StrFormat("%02X: %s%s", i, sample->name.c_str(),
                                        sample->IsLoaded() ? "" : " (empty)");
    if (ImGui::Selectable(label.c_str(),
                          selected_sample_index_ == static_cast<int>(i))) {
      selected_sample_index_ = static_cast<int>(i);
    }
  }
}

void SampleEditorView::DrawProperties(MusicSample& sample) {
  bool changed = false;
  const bool show_hints = show_hover_details_ || ImGui::GetIO().KeyAlt;

  ImGui::Text(tr("Sample Properties"));
  ImGui::SameLine();
  {
    std::optional<gui::StyleColorGuard> hint_guard;
    if (show_hover_details_) {
      hint_guard.emplace(ImGuiCol_Button, gui::GetPrimaryVec4());
    }
    if (gui::CenteredIconButton(ICON_MD_INFO_OUTLINE "##SampleHoverHints",
                                ImGui::GetFrameHeight())) {
      show_hover_details_ = !show_hover_details_;
    }
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(tr("Toggle hover help details (hold Alt to peek)"));
  }
  ImGui::Separator();

  // Name
  char name_buf[64] = {};
  std::strncpy(name_buf, sample.name.c_str(), sizeof(name_buf) - 1);
  name_buf[sizeof(name_buf) - 1] = '\0';
  if (ImGui::InputText(tr("Name"), name_buf, sizeof(name_buf))) {
    sample.name = name_buf;
    changed = true;
  }

  ImGui::Spacing();

  // Size Info
  ImGui::Text(tr("BRR Size: %zu bytes"), sample.brr_data.size());
  int blocks = static_cast<int>(sample.brr_data.size() / 9);
  ImGui::Text(tr("Blocks: %d"), blocks);
  const float rate = sample.sample_rate > 0 ? sample.sample_rate : 32000.0f;
  ImGui::Text(tr("Duration: %.3f s at %.0f Hz"), (blocks * 16) / rate, rate);

  ImGui::Spacing();
  ImGui::Separator();
  ImGui::Text(tr("Loop Settings"));
  ImGui::SameLine();
  HelpMarker(
      "SNES samples can loop. The loop point is defined in BRR blocks (groups "
      "of 16 samples).",
      show_hover_details_);

  // Loop Flag
  bool loops = sample.loops;
  if (ImGui::Checkbox(tr("Loop Enabled"), &loops)) {
    sample.loops = loops;
    changed = true;
  }

  // Loop Point
  // Stored as byte offset in brr_data (must be multiple of 9)
  int max_block = std::max(0, blocks - 1);
  int loop_block =
      std::clamp(static_cast<int>(sample.loop_point / 9), 0, max_block);

  {
    gui::DisabledScope disabled_loop(!loops);
    if (ImGui::SliderInt(tr("Loop Start (Block)"), &loop_block, 0, max_block) &&
        loops) {
      sample.loop_point = loop_block * 9;
      changed = true;
    }
  }
  if (loops) {
    ImGui::TextDisabled(tr("Offset: $%04X bytes"), sample.loop_point);
    ImGui::TextDisabled(tr("Sample: %d"), loop_block * 16);
  }

  ImGui::Spacing();
  ImGui::Separator();

  {
    gui::DisabledScope disabled_preview(!on_preview_);
    if (ImGui::Button(ICON_MD_PLAY_ARROW " Preview Sample") && on_preview_) {
      on_preview_(selected_sample_index_);
    }
  }
  if (on_preview_) {
    if (show_hints && ImGui::IsItemHovered()) {
      ImGui::SetTooltip(
          tr("Play this sample at default pitch (requires ROM loaded)"));
    }
  } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
    ImGui::SetTooltip(tr("Preview not available - load a ROM first"));
  }

  if (changed && on_edit_) {
    on_edit_();
  }
}

void SampleEditorView::DrawWaveform(const MusicSample& sample) {
  // Ensure ImPlot context exists before plotting
  yaze::gui::plotting::EnsureImPlotContext();

  std::vector<int16_t> decoded_pcm;
  const std::vector<int16_t>* pcm = &sample.pcm_data;
  if (pcm->empty() && !sample.brr_data.empty()) {
    decoded_pcm = BrrCodec::Decode(sample.brr_data);
    pcm = &decoded_pcm;
  }

  if (pcm->empty()) {
    ImGui::TextDisabled(tr("Empty sample (No PCM/BRR data)"));
    ImGui::TextWrapped(tr("Import a WAV file or BRR sample to view waveform."));
    return;
  }

  plot_x_.clear();
  plot_y_.clear();

  // Downsample for performance if needed
  int step = 1;
  if (pcm->size() > 4000)
    step = static_cast<int>(pcm->size()) / 4000;
  if (step < 1)
    step = 1;

  for (size_t i = 0; i < pcm->size(); i += step) {
    plot_x_.push_back(static_cast<float>(i));
    plot_y_.push_back(static_cast<float>((*pcm)[i]) / 32768.0f);
  }

  if (ImPlot::BeginPlot("Waveform", ImVec2(-1, -1))) {
    ImPlot::SetupAxes("Sample", "Amplitude");
    ImPlot::SetupAxesLimits(0, pcm->size(), -1.1, 1.1);

    ImPlot::PlotLine("PCM", plot_x_.data(), plot_y_.data(),
                     static_cast<int>(plot_x_.size()));

    // Draw Loop Point
    if (sample.loops) {
      const auto& theme = gui::ThemeManager::Get().GetCurrentTheme();
      double loop_sample = (sample.loop_point / 9.0) * 16.0;
      ImPlot::TagX(loop_sample, gui::ConvertColorToImVec4(theme.success),
                   "Loop Start");
      ImPlotSpec loop_spec;
      loop_spec.LineColor =
          gui::ConvertColorToImVec4(theme.success.WithAlpha(0.5f));
      double loop_x[] = {loop_sample, loop_sample};
      double loop_y[] = {-1.0, 1.0};
      ImPlot::PlotLine("Loop", loop_x, loop_y, 2, loop_spec);
    }

    ImPlot::EndPlot();
  }
}

}  // namespace music
}  // namespace editor
}  // namespace yaze