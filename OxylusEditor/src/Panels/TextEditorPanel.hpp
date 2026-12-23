#pragma once

#include "Panels/EditorPanelState.hpp"
#include "Render/Fwd.hpp"
#include "UI/TextEditor.hpp"

namespace ox {
class TextEditorPanel : public EditorPanelState {
public:
  TextEditor text_editor = {};

  TextEditorPanel();

  auto on_update(this TextEditorPanel& self) -> void {}
  auto on_render(this TextEditorPanel& self, gir::Module& module) -> void;
};
} // namespace ox
