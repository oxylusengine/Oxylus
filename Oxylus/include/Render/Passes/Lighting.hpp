#pragma once

#include <gir/types.hpp>
#include <span>
#include <vector>

#include "Asset/Texture.hpp"
#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"
#include "Render/Passes/Shadows.hpp"

namespace ox {
// the ambient light of a scene without an atmosphere or a sky
constexpr static auto BASE_AMBIENT_COLOR = glm::vec3(0.02f, 0.03f, 0.04f);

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
  // empty when the sun casts no shadow
  option<SunShadow> sun_shadow = nullopt;
  // point and spot lights, no more than GPU::MAX_LIGHTS
  std::vector<GPU::Light> lights = {};
  // the entity of every one of those that casts a shadow, 0 for the others
  std::vector<u64> shadow_casters = {};
  // how a light with contact shadows looks through the depth for casters too small or too close for its shadow map.
  // Empty when they are turned off, whatever the strengths say
  option<GPU::ContactShadowTraceSettings> contact_shadows = nullopt;
  // from 0 to 1, a point or spot light has its own in GPU::Light
  f32 sun_contact_shadow_strength = 0.0f;
  // the background and the ambient light. The atmosphere wins over the sky, and with neither the background is black
  option<GPU::Atmosphere> atmosphere = nullopt;
  option<GPU::Sky> sky = nullopt;
  bool is_background_transparent = false;
  // whether later frames average the noise in this one, so it can do with fewer samples
  bool is_upscaled = false;
  // whether `trace_reflections` adds what surfaces mirror afterwards, so lighting them leaves that out
  bool has_reflections = false;
  // seconds, what water and the noise in fog move by
  f64 time = 0.0;
};

// the lights of this frame
struct LightValues {
  // a GPU::Light each
  gir::ValueId lights = gir::ValueId::Invalid;
  u32 count = 0;
  // which of them reach each cell of a grid around the camera, a GPU::LightGridCell each
  gir::ValueId grid = gir::ValueId::Invalid;
  glm::vec3 grid_origin = {};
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

// the background and the ambient light. Without an atmosphere all of the images are empty
struct SkyValues {
  // a GPU::Atmosphere, or the GPU::Sky when there is none, which shaders take at the same place
  gir::ValueId environment = gir::ValueId::Invalid;
  gir::ValueId transmittance = gir::ValueId::Invalid;
  gir::ValueId cubemap = gir::ValueId::Invalid;
  // as this frame's camera sees it
  gir::ValueId view = gir::ValueId::Invalid;
  gir::ValueId aerial_perspective = gir::ValueId::Invalid;
};

// what every pass that lights a surface reads
struct LightingValues {
  // what the scene has of all this
  GPU::SceneFlags flags = GPU::SceneFlags::None;
  // a GPU::PBRLighting
  gir::ValueId settings = gir::ValueId::Invalid;
  LightValues lights = {};
  ShadowValues shadows = {};
  SkyValues sky = {};
  // the volumetric fog in front of everything, see `draw_volumetric_fog`. Without any it is just some 3D image, which
  // shaders have to be given but don't read
  gir::ValueId froxels = gir::ValueId::Invalid;
};

// how much of the sun and the sky is left as the sun goes down, which only an atmosphere dims
auto get_horizon_darkening(const SceneLighting& lighting) -> f32;
// what the sun shines on a surface at this height that faces it, the same as in the shaders
auto get_sun_illuminance(const SceneLighting& lighting, f32 height) -> glm::vec3;

auto upload_lights(
  gir::Module& module,
  const RenderContext& render_context,
  std::span<const GPU::Light> lights,
  glm::vec3 camera_position
) -> LightValues;

// draws the sky and gathers everything else a surface is lit with. `atmosphere_images` have to exist when the scene has
// an atmosphere, and no light may have a slot in the shadow maps when `shadows` are the empty ones
auto prepare_lighting(
  gir::Module& module,
  RenderContext& render_context,
  const SceneLighting& lighting,
  const LightValues& lights,
  const ShadowValues& shadows,
  AtmosphereImages& atmosphere_images,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer
) -> LightingValues;

// lights the G-buffer and draws the background behind it, in linear HDR. `ambient_occlusion` is what
// `generate_ambient_occlusion` returned, or Invalid when nothing is occluded
auto draw_lighting(
  gir::Module& module,
  RenderContext& render_context,
  const SceneLighting& lighting,
  const LightingValues& values,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer,
  gir::ValueId depth,
  const GBuffer& gbuffer,
  gir::ValueId ambient_occlusion
) -> gir::ValueId;
} // namespace ox
