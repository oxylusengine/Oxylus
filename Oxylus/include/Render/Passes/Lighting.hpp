#pragma once

#include <gir/types.hpp>
#include <vector>

#include "Asset/Texture.hpp"
#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
// what lighting knows of the surface behind every pixel, besides its depth
struct GBuffer {
  // baked occlusion in alpha
  gir::ValueId albedo = gir::ValueId::Invalid;
  // octahedral, mapped in xy and geometric in zw
  gir::ValueId normal = gir::ValueId::Invalid;
  gir::ValueId emissive = gir::ValueId::Invalid;
  gir::ValueId metallic_roughness = gir::ValueId::Invalid;
  gir::ValueId velocity = gir::ValueId::Invalid;
};

// everything that lights a scene
struct SceneLighting {
  // points toward the sun
  option<GPU::DirectionalLight> sun = nullopt;
  // point and spot lights, no more than GPU::MAX_LIGHTS
  std::vector<GPU::Light> lights = {};
  // the background and the ambient light. The atmosphere wins over the sky, and with neither the background is black
  option<GPU::Atmosphere> atmosphere = nullopt;
  option<GPU::Sky> sky = nullopt;
  bool is_background_transparent = false;
};

// the parts of the atmosphere that outlive a frame. Compute passes write them and shaders sample them last, so every
// module finds them at `Texture::access`
struct AtmosphereImages {
  Texture transmittance = {};
  Texture multiscattering = {};
  // the ambient light from every direction, which gathers more samples every frame
  Texture cubemap = {};
  // what the first two were computed for
  option<GPU::Atmosphere> baked = nullopt;
  // and the frame that did it
  u64 baked_frame = 0;

  // does nothing when they already exist, false when out of memory
  auto create(this AtmosphereImages& self) -> bool;
};

// lights the G-buffer and draws the background behind it, in linear HDR. `atmosphere_images` have to exist when the
// scene has an atmosphere
auto draw_lighting(
  gir::Module& module,
  RenderContext& render_context,
  const SceneLighting& lighting,
  AtmosphereImages& atmosphere_images,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer,
  gir::ValueId depth,
  const GBuffer& gbuffer
) -> gir::ValueId;
} // namespace ox
