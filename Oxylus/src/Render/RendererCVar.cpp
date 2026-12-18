#include "Render/RendererCVar.hpp"

#include "Scene/SceneGPU.hpp"

namespace ox {
constexpr static auto CONTACT_SHADOW_STEPS = 32;
constexpr static auto CONTACT_SHADOW_LENGTH = 0.35f;

using JsonValue = simdjson::simdjson_result<simdjson::ondemand::value>;

// a missing or mistyped key leaves the cvar as it is. These are functions because simdjson's temporaries otherwise pile
// up in the caller, which took most of a thread's stack in unoptimized builds
static auto read(JsonValue& object, const std::string_view key, const AutoCVar_Int& cvar) -> void {
  auto value = object[key];
  auto boolean = false;
  auto integer = 0_i64;
  if (!value.get_bool().get(boolean)) {
    cvar.set(boolean ? 1 : 0);
  } else if (!value.get_int64().get(integer)) {
    cvar.set(static_cast<i32>(integer));
  }
}

static auto read(JsonValue& object, const std::string_view key, const AutoCVar_Float& cvar) -> void {
  auto number = 0.0;
  if (!object[key].get_double().get(number)) {
    cvar.set(static_cast<f32>(number));
  }
}

RendererCVar::RendererCVar() { init(); }

auto RendererCVar::init(this RendererCVar& self) -> void {
  ZoneScoped;

  self.cvar_enable_debug_renderer.init(self.system, "rr.debug_renderer", "enable debug renderer", 1);
  self.cvar_draw_bounding_boxes.init(self.system, "rr.draw_bounding_boxes", "draw mesh and sprite bounding boxes", 0);
  self.cvar_enable_physics_debug_renderer
    .init(self.system, "rr.physics_debug_renderer", "enable physics debug renderer", 0);
  self.cvar_freeze_culling_frustum.init(self.system, "rr.freeze_culling_frustum", "freeze culling frustum", 0);
  self.cvar_draw_camera_frustum.init(self.system, "rr.draw_camera_frustum", "draw camera frustum", 1);
  self.cvar_debug_view.init(
    self.system,
    "rr.debug_view",
    "0: None, 1: Triangles, 2: Meshlets, 3: Overdraw, 4: Materials, 5: Mesh Instances, 6: Mesh LoDs, 7: Albedo Color, "
    "8: Normal Color, 9: Emissive Color, 10: Metallic Color, 11: Roughness Color, 12: Baked Ambient Occlusion, 13: "
    "Screen Space Ambient Occlusion, 14: Geometric Normal, 15: Virtual Shadowmaps, 16: Virtual Shadowmaps "
    "(Point/Spot), 17: DDGI Probes",
    0
  );
  self.cvar_culling_frustum.init(self.system, "rr.culling_frustum", "Frustum Culling", 1);
  self.cvar_culling_occlusion.init(self.system, "rr.culling_occlusion", "Occlusion culling", 1);
  self.cvar_culling_triangle.init(self.system, "rr.culling_triangle", "Triangle culling", 1);
  self.cvar_transparent_background
    .init(self.system, "rr.transparent_background", "skip the sky and leave the background transparent", 0);
  self.cvar_vsm_force_invalidate.init(
    self.system,
    "rr.vsm_force_invalidate",
    "reset every virtual shadowmap page each frame, so a still camera reproduces the worst-case rebuild",
    0
  );

  self.cvar_contact_shadows_enabled.init(self.system, "pp.contact_shadows", "enable contact shadows", 1);
  self.cvar_contact_shadows_steps.init(
    self.system,
    "pp.contact_shadows_steps",
    "maximum traced pixels toward each contact-shadow light",
    CONTACT_SHADOW_STEPS
  );
  self.cvar_contact_shadows_thickness
    .init(self.system, "pp.contact_shadows_thickness", "caster depth thickness in world units", 0.1f);
  self.cvar_contact_shadows_length
    .init(self.system, "pp.contact_shadows_length", "maximum contact ray length in world units", CONTACT_SHADOW_LENGTH);

  self.cvar_vbgtao_enable.init(self.system, "pp.vbgtao", "use vbgtao", 1);
  self.cvar_vbgtao_quality_level
    .init(self.system, "pp.vbgtao_quality_level", "0: Low, 1: Medium, 2: High, 3: Ultra", 3);
  self.cvar_vbgtao_thickness.init(self.system, "pp.vbgtao_thickness", "vbgtao thickness", 0.25f);
  self.cvar_vbgtao_radius.init(self.system, "pp.vbgtao_radius", "vbgtao radius", 0.5f);
  self.cvar_vbgtao_final_power.init(self.system, "pp.vbgtao_final_power", "vbgtao final power", 1.2f);

  self.cvar_rt_skinned_rebuild_budget.init(
    self.system,
    "rr.rt_skinned_rebuild_budget",
    "triangles a frame may spend rebuilding skinned acceleration structures, 0 for no cap",
    50000
  );
  self.cvar_rt_skinned_max_refits.init(
    self.system,
    "rr.rt_skinned_max_refits",
    "refits a skinned acceleration structure takes before its tree is rebuilt, subject to the budget",
    8
  );
  self.cvar_rt_static_build_budget.init(
    self.system,
    "rr.rt_static_build_budget",
    "triangles a frame may spend building static mesh acceleration structures, 0 for no cap. One build always runs",
    100000
  );

  self.cvar_rtao_enable
    .init(self.system, "pp.rtao", "trace ambient occlusion against the scene TLAS instead of screen space", 0);
  self.cvar_rtao_ray_count.init(self.system, "pp.rtao_ray_count", "rays traced per pixel", 2);
  self.cvar_rtao_radius.init(self.system, "pp.rtao_radius", "rtao world space ray length", 1.0f);
  self.cvar_rtao_power.init(self.system, "pp.rtao_power", "rtao final power", 1.0f);

  self.cvar_sssr_enable.init(self.system, "rr.sssr", "enable stochastic screen space reflections", 0);
  self.cvar_sssr_roughness_threshold
    .init(self.system, "sssr.roughness_threshold", "GGX alpha above which pixels get no reflection ray", 0.2f);
  self.cvar_sssr_depth_thickness
    .init(self.system, "sssr.depth_thickness", "depth thickness used to validate hits", 0.015f);
  self.cvar_sssr_max_traversal_intersections
    .init(self.system, "sssr.max_traversal_intersections", "hierarchical traversal iteration cap", 128);
  self.cvar_sssr_min_traversal_occupancy
    .init(self.system, "sssr.min_traversal_occupancy", "wave occupancy below which rough rays stop traversing", 4);
  self.cvar_sssr_most_detailed_mip
    .init(self.system, "sssr.most_detailed_mip", "most detailed depth hierarchy mip the traversal starts from", 0);
  self.cvar_sssr_samples_per_quad
    .init(self.system, "sssr.samples_per_quad", "rays traced per 2x2 quad, one of 1, 2 or 4", 1);
  self.cvar_sssr_temporal_variance_guided
    .init(self.system, "sssr.temporal_variance_guided", "trace extra rays where last frame's variance is high", 1);
  self.cvar_sssr_variance_threshold
    .init(self.system, "sssr.variance_threshold", "variance above which a pixel gets an extra ray", 0.0f);
  self.cvar_sssr_temporal_stability
    .init(self.system, "sssr.temporal_stability", "how strongly the temporal pass favours history", 0.7f);

  self.cvar_ddgi_enable.init(self.system, "rr.ddgi", "enable dynamic diffuse global illumination probe volumes", 1);
  self.cvar_ddgi_rays_per_probe
    .init(self.system, "rr.ddgi_rays_per_probe", "rays traced per probe each frame", GPU::DDGI_RAYS_PER_PROBE);
  self.cvar_ddgi_max_ray_distance.init(
    self.system,
    "rr.ddgi_max_ray_distance",
    "world space length of a cascade 0 probe ray, doubled per cascade",
    50.0f
  );
  self.cvar_ddgi_max_ray_radiance
    .init(self.system, "rr.ddgi_max_ray_radiance", "luminance cap on a single probe ray, tames fireflies", 25.0f);
  self.cvar_ddgi_update_max_interval
    .init(self.system, "rr.ddgi_update_max_interval", "most frames a probe may go without being retraced", 8);
  self.cvar_ddgi_update_full_rate_distance.init(
    self.system,
    "rr.ddgi_update_full_rate_distance",
    "probes within this distance of the camera retrace every frame",
    10.0f
  );
  self.cvar_ddgi_distance_culling.init(
    self.system,
    "rr.ddgi_distance_culling",
    "deactivate probes far from meshes and reuse cached probe radiance for far ray hits",
    1
  );
  self.cvar_ddgi_probe_relocation
    .init(self.system, "rr.ddgi_probe_relocation", "move probes out of the geometry they are buried in", 1);
  self.cvar_ddgi_min_frontface_distance
    .init(self.system, "rr.ddgi_min_frontface_distance", "how far a probe keeps off a surface, in world units", 0.5f);
  self.cvar_ddgi_shadow_ray_offset
    .init(self.system, "rr.ddgi_shadow_ray_offset", "surface bias used for DDGI shadow visibility", 0.05f);
  self.cvar_ddgi_normal_bias
    .init(self.system, "rr.ddgi_normal_bias", "probe lookup offset along the normal, in probe spacings", 0.25f);
  self.cvar_ddgi_view_bias
    .init(self.system, "rr.ddgi_view_bias", "probe lookup offset toward the camera, in probe spacings", 0.1f);
  self.cvar_ddgi_intensity.init(self.system, "rr.ddgi_intensity", "scales the probe indirect diffuse", 1.0f);
  self.cvar_ddgi_hysteresis
    .init(self.system, "rr.ddgi_hysteresis", "how much of a probe's history survives each update", 0.97f);
  self.cvar_ddgi_max_brightness_step.init(
    self.system,
    "rr.ddgi_max_brightness_step",
    "how far a probe may brighten in one update before the step is quartered, tames emissive flicker",
    0.1f
  );
  self.cvar_ddgi_firefly_ratio.init(
    self.system,
    "rr.ddgi_firefly_ratio",
    "how many times its own value a probe texel lets one ray carry before clamping it",
    32.0f
  );
  self.cvar_ddgi_hysteresis_dark_bias.init(
    self.system,
    "rr.ddgi_hysteresis_dark_bias",
    "encoded irradiance below which a texel stops treating a brightness swing as a lighting change",
    0.15f
  );
  self.cvar_ddgi_probe_debug_radius
    .init(self.system, "rr.ddgi_probe_debug_radius", "world space radius of debug drawn probes", 0.1f);

  self.cvar_bloom_enable.init(self.system, "pp.bloom", "use bloom", 1);
  self.cvar_bloom_threshold.init(self.system, "pp.bloom_threshold", "bloom threshold", 1.0f);
  self.cvar_bloom_soft_threshold.init(self.system, "pp.bloom_soft_threshold", "bloom soft threshold", 0.125f);
  self.cvar_bloom_radius.init(self.system, "pp.bloom_radius", "bloom radius", 0.75f);
  self.cvar_bloom_intensity.init(self.system, "pp.bloom_intensity", "bloom intensity", 0.1f);
  self.cvar_bloom_clamp.init(self.system, "pp.bloom_clamp", "bloom source clamp", 4.0f);
  self.cvar_particles_enable.init(self.system, "rr.particles", "simulate and draw GPU particle systems", 1);
  self.cvar_particle_sort.init(self.system, "rr.particle_sort", "sort particles back to front before drawing", 1);

  self.cvar_fxaa_enable.init(self.system, "pp.fxaa", "use fxaa", 0);

  self.cvar_upscaler_backend.init(self.system, "pp.upscaler_backend", "0: None, 1: FSR3", 1);
  self.cvar_upscaler_quality.init(
    self.system,
    "pp.upscaler_quality",
    "0: Native AA (1.0x), 1: Quality (1.5x), 2: Balanced (1.7x), 3: Performance (2.0x), 4: Ultra Performance (3.0x)",
    0
  );
  self.cvar_upscaler_sharpness
    .init(self.system, "pp.upscaler_sharpness", "RCAS sharpening strength, 0 skips the sharpen pass", 0.0f);
  self.cvar_upscaler_debug_view.init(
    self.system,
    "pp.upscaler_debug_view",
    "replace the upscaled output with an upscaler intermediate. 0: Off, 1: Dilated Motion Vectors, "
    "2: Disocclusion, 3: Reactive, 4: Shading Change, 5: Accumulation, 6: Luma Instability, 7: Dilated Depth",
    0
  );
  self.cvar_upscaler_disable_jitter
    .init(self.system, "pp.upscaler_disable_jitter", "hold the jitter at zero, to isolate jitter related artifacts", 0);

  self.cvar_tonemapper.init(self.system, "pp.tonemapper", "tonemapper preset", 0);
  self.cvar_exposure.init(self.system, "pp.exposure", "tonemapping exposure", 1.0f);
  self.cvar_gamma.init(self.system, "pp.gamma", "screen gamma", 2.2f);
}

auto RendererCVar::to_json(this const RendererCVar& self, JsonWriter& writer) -> void {
  ZoneScoped;

  writer["config"].begin_obj();

  writer["debug"].begin_obj();
  writer["enable_debug_renderer"] = self.cvar_enable_debug_renderer.as_bool();
  writer["draw_bounding_boxes"] = self.cvar_draw_bounding_boxes.as_bool();
  writer["enable_physics_debug_renderer"] = self.cvar_enable_physics_debug_renderer.as_bool();
  writer.end_obj();

  writer["color"].begin_obj();
  writer["tonemapper"] = self.cvar_tonemapper.get();
  writer["exposure"] = self.cvar_exposure.get();
  writer["gamma"] = self.cvar_gamma.get();
  writer.end_obj();

  writer["gtao"].begin_obj();
  writer["enabled"] = self.cvar_vbgtao_enable.as_bool();
  writer["quality_level"] = self.cvar_vbgtao_quality_level.get();
  writer["thickness"] = self.cvar_vbgtao_thickness.get();
  writer["radius"] = self.cvar_vbgtao_radius.get();
  writer["final_power"] = self.cvar_vbgtao_final_power.get();
  writer.end_obj();

  writer["raytracing"].begin_obj();
  writer["skinned_rebuild_budget"] = self.cvar_rt_skinned_rebuild_budget.get();
  writer["skinned_max_refits"] = self.cvar_rt_skinned_max_refits.get();
  writer["static_build_budget"] = self.cvar_rt_static_build_budget.get();
  writer.end_obj();

  writer["rtao"].begin_obj();
  writer["enabled"] = self.cvar_rtao_enable.as_bool();
  writer["ray_count"] = self.cvar_rtao_ray_count.get();
  writer["radius"] = self.cvar_rtao_radius.get();
  writer["power"] = self.cvar_rtao_power.get();
  writer.end_obj();

  writer["sssr"].begin_obj();
  writer["enabled"] = self.cvar_sssr_enable.as_bool();
  writer["roughness_threshold"] = self.cvar_sssr_roughness_threshold.get();
  writer["depth_thickness"] = self.cvar_sssr_depth_thickness.get();
  writer["max_traversal_intersections"] = self.cvar_sssr_max_traversal_intersections.get();
  writer["min_traversal_occupancy"] = self.cvar_sssr_min_traversal_occupancy.get();
  writer["most_detailed_mip"] = self.cvar_sssr_most_detailed_mip.get();
  writer["samples_per_quad"] = self.cvar_sssr_samples_per_quad.get();
  writer["temporal_variance_guided"] = self.cvar_sssr_temporal_variance_guided.as_bool();
  writer["variance_threshold"] = self.cvar_sssr_variance_threshold.get();
  writer["temporal_stability"] = self.cvar_sssr_temporal_stability.get();
  writer.end_obj();

  writer["ddgi"].begin_obj();
  writer["enabled"] = self.cvar_ddgi_enable.as_bool();
  writer["rays_per_probe"] = self.cvar_ddgi_rays_per_probe.get();
  writer["max_ray_distance"] = self.cvar_ddgi_max_ray_distance.get();
  writer["max_ray_radiance"] = self.cvar_ddgi_max_ray_radiance.get();
  writer["update_max_interval"] = self.cvar_ddgi_update_max_interval.get();
  writer["update_full_rate_distance"] = self.cvar_ddgi_update_full_rate_distance.get();
  writer["probe_relocation"] = self.cvar_ddgi_probe_relocation.as_bool();
  writer["min_frontface_distance"] = self.cvar_ddgi_min_frontface_distance.get();
  writer["shadow_ray_offset"] = self.cvar_ddgi_shadow_ray_offset.get();
  writer["normal_bias"] = self.cvar_ddgi_normal_bias.get();
  writer["view_bias"] = self.cvar_ddgi_view_bias.get();
  writer["hysteresis"] = self.cvar_ddgi_hysteresis.get();
  writer["max_brightness_step"] = self.cvar_ddgi_max_brightness_step.get();
  writer["firefly_ratio"] = self.cvar_ddgi_firefly_ratio.get();
  writer["hysteresis_dark_bias"] = self.cvar_ddgi_hysteresis_dark_bias.get();
  writer["intensity"] = self.cvar_ddgi_intensity.get();
  writer["probe_debug_radius"] = self.cvar_ddgi_probe_debug_radius.get();
  writer["distance_culling"] = self.cvar_ddgi_distance_culling.as_bool();
  writer.end_obj();

  writer["bloom"].begin_obj();
  writer["enabled"] = self.cvar_bloom_enable.as_bool();
  writer["threshold"] = self.cvar_bloom_threshold.get();
  writer["soft_threshold"] = self.cvar_bloom_soft_threshold.get();
  writer["radius"] = self.cvar_bloom_radius.get();
  writer["intensity"] = self.cvar_bloom_intensity.get();
  writer["clamp"] = self.cvar_bloom_clamp.get();
  writer.end_obj();

  writer["particles"].begin_obj();
  writer["enabled"] = self.cvar_particles_enable.as_bool();
  writer["sort"] = self.cvar_particle_sort.as_bool();
  writer.end_obj();

  writer["fxaa"].begin_obj();
  writer["enabled"] = self.cvar_fxaa_enable.as_bool();
  writer.end_obj();

  writer["upscaler"].begin_obj();
  writer["backend"] = self.cvar_upscaler_backend.get();
  writer["quality"] = self.cvar_upscaler_quality.get();
  writer["sharpness"] = self.cvar_upscaler_sharpness.get();
  writer.end_obj();

  writer["contact_shadows"].begin_obj();
  writer["version"] = 2;
  writer["enabled"] = self.cvar_contact_shadows_enabled.as_bool();
  writer["steps"] = self.cvar_contact_shadows_steps.get();
  writer["thickness"] = self.cvar_contact_shadows_thickness.get();
  writer["length"] = self.cvar_contact_shadows_length.get();
  writer.end_obj();

  writer.end_obj(); // config obj
}

auto RendererCVar::from_json(this const RendererCVar& self, simdjson::ondemand::value& json) -> void {
  ZoneScoped;

  auto debug_obj = json["debug"];
  if (!debug_obj.error()) {
    read(debug_obj, "enable_debug_renderer", self.cvar_enable_debug_renderer);
    read(debug_obj, "draw_bounding_boxes", self.cvar_draw_bounding_boxes);
    read(debug_obj, "enable_physics_debug_renderer", self.cvar_enable_physics_debug_renderer);
  }

  auto color_obj = json["color"];
  if (!color_obj.error()) {
    read(color_obj, "tonemapper", self.cvar_tonemapper);
    read(color_obj, "exposure", self.cvar_exposure);
    read(color_obj, "gamma", self.cvar_gamma);
  }

  auto gtao_obj = json["gtao"];
  if (!gtao_obj.error()) {
    read(gtao_obj, "enabled", self.cvar_vbgtao_enable);
    read(gtao_obj, "quality_level", self.cvar_vbgtao_quality_level);
    read(gtao_obj, "thickness", self.cvar_vbgtao_thickness);
    read(gtao_obj, "radius", self.cvar_vbgtao_radius);
    read(gtao_obj, "final_power", self.cvar_vbgtao_final_power);
  }

  auto raytracing_obj = json["raytracing"];
  if (!raytracing_obj.error()) {
    read(raytracing_obj, "skinned_rebuild_budget", self.cvar_rt_skinned_rebuild_budget);
    read(raytracing_obj, "skinned_max_refits", self.cvar_rt_skinned_max_refits);
    read(raytracing_obj, "static_build_budget", self.cvar_rt_static_build_budget);
  }

  auto rtao_obj = json["rtao"];
  if (!rtao_obj.error()) {
    read(rtao_obj, "enabled", self.cvar_rtao_enable);
    read(rtao_obj, "ray_count", self.cvar_rtao_ray_count);
    read(rtao_obj, "radius", self.cvar_rtao_radius);
    read(rtao_obj, "power", self.cvar_rtao_power);
  }

  auto sssr_obj = json["sssr"];
  if (!sssr_obj.error()) {
    read(sssr_obj, "enabled", self.cvar_sssr_enable);
    read(sssr_obj, "roughness_threshold", self.cvar_sssr_roughness_threshold);
    read(sssr_obj, "depth_thickness", self.cvar_sssr_depth_thickness);
    read(sssr_obj, "max_traversal_intersections", self.cvar_sssr_max_traversal_intersections);
    read(sssr_obj, "min_traversal_occupancy", self.cvar_sssr_min_traversal_occupancy);
    read(sssr_obj, "most_detailed_mip", self.cvar_sssr_most_detailed_mip);
    read(sssr_obj, "samples_per_quad", self.cvar_sssr_samples_per_quad);
    read(sssr_obj, "temporal_variance_guided", self.cvar_sssr_temporal_variance_guided);
    read(sssr_obj, "variance_threshold", self.cvar_sssr_variance_threshold);
    read(sssr_obj, "temporal_stability", self.cvar_sssr_temporal_stability);
  }

  auto ddgi_obj = json["ddgi"];
  if (!ddgi_obj.error()) {
    read(ddgi_obj, "enabled", self.cvar_ddgi_enable);
    read(ddgi_obj, "rays_per_probe", self.cvar_ddgi_rays_per_probe);
    read(ddgi_obj, "max_ray_distance", self.cvar_ddgi_max_ray_distance);
    read(ddgi_obj, "max_ray_radiance", self.cvar_ddgi_max_ray_radiance);
    read(ddgi_obj, "update_max_interval", self.cvar_ddgi_update_max_interval);
    read(ddgi_obj, "update_full_rate_distance", self.cvar_ddgi_update_full_rate_distance);
    read(ddgi_obj, "probe_relocation", self.cvar_ddgi_probe_relocation);
    read(ddgi_obj, "min_frontface_distance", self.cvar_ddgi_min_frontface_distance);
    read(ddgi_obj, "shadow_ray_offset", self.cvar_ddgi_shadow_ray_offset);
    read(ddgi_obj, "normal_bias", self.cvar_ddgi_normal_bias);
    read(ddgi_obj, "view_bias", self.cvar_ddgi_view_bias);
    read(ddgi_obj, "hysteresis", self.cvar_ddgi_hysteresis);
    read(ddgi_obj, "max_brightness_step", self.cvar_ddgi_max_brightness_step);
    read(ddgi_obj, "firefly_ratio", self.cvar_ddgi_firefly_ratio);
    read(ddgi_obj, "hysteresis_dark_bias", self.cvar_ddgi_hysteresis_dark_bias);
    read(ddgi_obj, "intensity", self.cvar_ddgi_intensity);
    read(ddgi_obj, "probe_debug_radius", self.cvar_ddgi_probe_debug_radius);
    read(ddgi_obj, "distance_culling", self.cvar_ddgi_distance_culling);
  }

  auto bloom_obj = json["bloom"];
  if (!bloom_obj.error()) {
    read(bloom_obj, "threshold", self.cvar_bloom_threshold);
    read(bloom_obj, "soft_threshold", self.cvar_bloom_soft_threshold);
    read(bloom_obj, "radius", self.cvar_bloom_radius);
    read(bloom_obj, "intensity", self.cvar_bloom_intensity);
    read(bloom_obj, "clamp", self.cvar_bloom_clamp);
  }

  auto particles_obj = json["particles"];
  if (!particles_obj.error()) {
    read(particles_obj, "enabled", self.cvar_particles_enable);
    read(particles_obj, "sort", self.cvar_particle_sort);
  }

  auto fxaa_obj = json["fxaa"];
  if (!fxaa_obj.error()) {
    read(fxaa_obj, "enabled", self.cvar_fxaa_enable);
  }

  auto upscaler_obj = json["upscaler"];
  if (!upscaler_obj.error()) {
    read(upscaler_obj, "backend", self.cvar_upscaler_backend);
    read(upscaler_obj, "quality", self.cvar_upscaler_quality);
    read(upscaler_obj, "sharpness", self.cvar_upscaler_sharpness);
  }

  auto cs_obj = json["contact_shadows"];
  if (!cs_obj.error()) {
    read(cs_obj, "enabled", self.cvar_contact_shadows_enabled);
    const auto steps = static_cast<i32>(cs_obj["steps"].get_int64());
    const auto thickness = static_cast<f32>(cs_obj["thickness"].get_double());
    const auto length = static_cast<f32>(cs_obj["length"].get_double());
    // scenes saved all three settings even when the artist had never touched them
    const auto old_defaults = cs_obj["version"].error() == simdjson::NO_SUCH_FIELD && steps == 8 && thickness == 0.1f &&
                              length == 0.01f;
    self.cvar_contact_shadows_steps.set(old_defaults ? CONTACT_SHADOW_STEPS : steps);
    self.cvar_contact_shadows_thickness.set(thickness);
    self.cvar_contact_shadows_length.set(old_defaults ? CONTACT_SHADOW_LENGTH : length);
  }
}
} // namespace ox
