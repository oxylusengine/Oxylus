#pragma once

#include <algorithm>
#include <gir/gir.hpp>
#include <glm/vec2.hpp>

#include "Asset/Texture.hpp"
#include "Core/App.hpp"
#include "Render/RenderContext.hpp"

namespace ox {
// the image a panel renders a scene into and then shows through ImGui. It outlives the frame because ImGui samples it
// by bindless index, and it is replaced when the panel resizes
struct SceneTarget {
  Texture texture = {};

  // the frame's hold on it, for a texture that is `size` big
  auto begin(this SceneTarget& self, gir::Module& module, glm::uvec2 size) -> gir::ValueId {
    const auto format = App::get_rendercontext().swapchain_format;
    const auto extent = gir::Extent3D{std::max(size.x, 1_u32), std::max(size.y, 1_u32), 1};
    if (!self.texture || self.texture.image.extent != extent || self.texture.image.format != format) {
      self.texture = Texture::create({
        .format = format,
        .extent = extent,
        .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc |
                 gir::ImageUsage::TransferDst,
      });
      // so it rests where the UI samples it whether or not this frame runs
      self.texture.clear(gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f), gir::Access::FragmentSampled);
    }

    return module.import_image(self.texture.image, self.texture.access);
  }
};
} // namespace ox
