#pragma once

#include <simdjson.h>

#include "Utils/CVars.hpp"
#include "Utils/JsonWriter.hpp"

namespace ox {
struct RendererCVar {
  CVarSystem system;

  RendererCVar();

  auto init(this RendererCVar& self) -> void;

  auto to_json(this const RendererCVar& self, JsonWriter& writer) -> void;
  auto from_json(this const RendererCVar& self, simdjson::ondemand::value& json) -> void;

  AutoCVar_Int cvar_enable_debug_renderer;
  AutoCVar_Int cvar_draw_bounding_boxes;
  AutoCVar_Int cvar_enable_physics_debug_renderer;
  AutoCVar_Int cvar_freeze_culling_frustum;
  AutoCVar_Int cvar_draw_camera_frustum;
  AutoCVar_Int cvar_debug_view;
  AutoCVar_Int cvar_culling_frustum;
  AutoCVar_Int cvar_culling_occlusion;
  AutoCVar_Int cvar_culling_triangle;
  AutoCVar_Int cvar_transparent_background;
  AutoCVar_Int cvar_vsm_force_invalidate;

  AutoCVar_Int cvar_contact_shadows_enabled;
  AutoCVar_Int cvar_contact_shadows_steps;
  AutoCVar_Float cvar_contact_shadows_thickness;
  AutoCVar_Float cvar_contact_shadows_length;

  AutoCVar_Int cvar_vbgtao_enable;
  AutoCVar_Int cvar_vbgtao_quality_level;
  AutoCVar_Float cvar_vbgtao_thickness;
  AutoCVar_Float cvar_vbgtao_radius;
  AutoCVar_Float cvar_vbgtao_final_power;

  AutoCVar_Int cvar_rt_skinned_rebuild_budget;
  AutoCVar_Int cvar_rt_skinned_max_refits;
  AutoCVar_Int cvar_rt_static_build_budget;

  AutoCVar_Int cvar_sssr_enable;
  AutoCVar_Float cvar_sssr_roughness_threshold;
  AutoCVar_Float cvar_sssr_depth_thickness;
  AutoCVar_Int cvar_sssr_max_traversal_intersections;
  AutoCVar_Int cvar_sssr_min_traversal_occupancy;
  AutoCVar_Int cvar_sssr_most_detailed_mip;
  AutoCVar_Int cvar_sssr_samples_per_quad;
  AutoCVar_Int cvar_sssr_temporal_variance_guided;
  AutoCVar_Float cvar_sssr_variance_threshold;
  AutoCVar_Float cvar_sssr_temporal_stability;

  AutoCVar_Int cvar_bloom_enable;
  AutoCVar_Float cvar_bloom_threshold;
  AutoCVar_Float cvar_bloom_soft_threshold;
  AutoCVar_Float cvar_bloom_radius;
  AutoCVar_Float cvar_bloom_intensity;
  AutoCVar_Float cvar_bloom_clamp;

  AutoCVar_Int cvar_particles_enable;
  AutoCVar_Int cvar_particle_sort;

  AutoCVar_Int cvar_fxaa_enable;

  AutoCVar_Int cvar_upscaler_backend;
  AutoCVar_Int cvar_upscaler_quality;
  AutoCVar_Float cvar_upscaler_sharpness;
  AutoCVar_Int cvar_upscaler_debug_view;
  AutoCVar_Int cvar_upscaler_disable_jitter;

  AutoCVar_Int cvar_tonemapper;
  AutoCVar_Float cvar_exposure;
  AutoCVar_Float cvar_gamma;
};
} // namespace ox
