#include "Scripting/SceneScript.hpp"

#include <gir/types.hpp>

namespace ox {
auto SceneScript::on_scene_render(Scene*, gir::Extent3D) -> void {}
} // namespace ox
