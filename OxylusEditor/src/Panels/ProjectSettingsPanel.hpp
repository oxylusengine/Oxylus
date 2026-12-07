#pragma once

#include <filesystem>

#include "Core/ProjectSettings.hpp"
#include "EditorPanelState.hpp"
#include "Render/Fwd.hpp"

namespace ox {
class ProjectSettingsPanel : public EditorPanelState {
public:
  ProjectSettingsPanel();

  auto on_update(this ProjectSettingsPanel& self) -> void {}
  auto on_render(this ProjectSettingsPanel& self, const SwapchainInfo& swapchain_info) -> void;

private:
  // the copy the widgets edit, so a text field keeps what was typed until it is committed
  ProjectSettings draft = {};
  std::filesystem::path draft_path = {};
};
} // namespace ox
