#pragma once

#include <expected>
#include <gir/types.hpp>
#include <glm/ext/vector_uint2.hpp>
#include <memory>
#include <string>
#include <vector>

#include "Asset/Texture.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"
#include "Utils/Timestep.hpp"

namespace ox {
class RendererInstance;
class Scene;

class Renderer {
public:
  constexpr static auto MODULE_NAME = "Renderer";

  auto init(this Renderer& self) -> std::expected<void, std::string>;
  auto deinit(this Renderer& self) -> std::expected<void, std::string>;
  auto update(this Renderer& self, const Timestep& delta_time) -> void;

  auto new_instance(Scene& scene) -> std::unique_ptr<RendererInstance>;

  // every material the scenes draw with, resting at `gir::Access::MemoryRead`
  gir::Buffer materials_buffer = {};
  // `blue_noise`, resting at `gir::Access::MemoryRead`
  Texture blue_noise_texture = {};

  auto sync_materials(this Renderer& self) -> void;

  u32 blend_material_count = 0;
  u32 refractor_material_count = 0;

private:
  RenderContext* render_context = nullptr;
  bool initalized = false;

  std::vector<GPU::Material> gpu_materials = {};
  std::vector<u32> pending_material_indices = {};
  u32 counted_materials_revision = ~0_u32;
};
} // namespace ox
