#include "Render/RendererInstance.hpp"

#include <gir/gir.hpp>

#include "Scene/Scene.hpp"

namespace ox {
RendererInstance::RendererInstance(Scene& owner_scene) : scene(owner_scene) {}

auto RendererInstance::update(this RendererInstance& self, const RendererInstanceUpdateInfo&, const RendererCVar&)
  -> void {
  ZoneScoped;

  // nothing draws them yet, and the scene adds more every frame
  self.scene.debug_renderer.discard();
}

auto RendererInstance::render(
  this RendererInstance& self, gir::Module& module, gir::ValueId target, glm::ivec2, glm::ivec2 viewport_size
) -> void {
  ZoneScoped;

  self.viewport_size = viewport_size;

  module.clear(target, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));
}
} // namespace ox
