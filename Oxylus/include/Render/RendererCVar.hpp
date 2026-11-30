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

  AutoCVar_Int cvar_rtao_enable;
  AutoCVar_Int cvar_rtao_ray_count;
  AutoCVar_Float cvar_rtao_radius;
  AutoCVar_Float cvar_rtao_power;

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

  AutoCVar_Float cvar_gi_intensity;

  AutoCVar_Int cvar_rtgi_enable;
  AutoCVar_Float cvar_rtgi_max_distance;
  AutoCVar_Int cvar_rtgi_max_temporal_samples;
  AutoCVar_Float cvar_rtgi_fast_convergence_samples;
  AutoCVar_Int cvar_rtgi_temporal_fast_history_frames;
  AutoCVar_Int cvar_rtgi_post_blur_max_width;
  AutoCVar_Float cvar_rtgi_ray_percentage;
  AutoCVar_Float cvar_rtgi_min_ray_budget;
  AutoCVar_Int cvar_rtgi_max_rays_per_pixel;
  AutoCVar_Int cvar_rtgi_firefly_filter;
  AutoCVar_Float cvar_rtgi_firefly_tolerance;
  AutoCVar_Int cvar_rtgi_pre_blur;
  AutoCVar_Int cvar_rtgi_pre_blur_iterations;
  AutoCVar_Float cvar_rtgi_pre_blur_width;
  AutoCVar_Int cvar_rtgi_pioneer_guiding;
  AutoCVar_Float cvar_rtgi_shadow_ray_offset;
  AutoCVar_Float cvar_rtgi_guide_concentration;
  AutoCVar_Int cvar_rtgi_hash_grid;
  AutoCVar_Float cvar_rtgi_hash_grid_cell_size_px;
  AutoCVar_Float cvar_rtgi_hash_grid_min_cell_size;
  AutoCVar_Int cvar_rtgi_hash_grid_max_untouched_frames;
  AutoCVar_Int cvar_rtgi_hash_grid_disocclusion_fill;
  AutoCVar_Int cvar_rtgi_hash_grid_bounce;
  AutoCVar_Int cvar_rtgi_hash_grid_history;
  AutoCVar_Int cvar_rtgi_hash_grid_trace_budget;
  AutoCVar_Int cvar_rtgi_temporal_gradients;
  AutoCVar_Float cvar_rtgi_temporal_gradient_gain;
  AutoCVar_Int cvar_rtgi_history_fix;

  AutoCVar_Int cvar_ddgi_enable;
  AutoCVar_Int cvar_ddgi_rays_per_probe;
  AutoCVar_Float cvar_ddgi_max_ray_distance;
  AutoCVar_Float cvar_ddgi_max_ray_radiance;
  AutoCVar_Int cvar_ddgi_update_max_interval;
  AutoCVar_Float cvar_ddgi_update_full_rate_distance;
  AutoCVar_Int cvar_ddgi_distance_culling;
  AutoCVar_Int cvar_ddgi_probe_requests;
  AutoCVar_Int cvar_ddgi_max_probe_updates;
  AutoCVar_Int cvar_ddgi_probe_relocation;
  AutoCVar_Float cvar_ddgi_min_frontface_distance;
  AutoCVar_Float cvar_ddgi_shadow_ray_offset;
  AutoCVar_Float cvar_ddgi_normal_bias;
  AutoCVar_Float cvar_ddgi_view_bias;
  AutoCVar_Float cvar_ddgi_hysteresis;
  AutoCVar_Float cvar_ddgi_max_brightness_step;
  AutoCVar_Float cvar_ddgi_firefly_ratio;
  AutoCVar_Float cvar_ddgi_hysteresis_dark_bias;
  AutoCVar_Float cvar_ddgi_probe_debug_radius;
  AutoCVar_Float cvar_ddgi_visibility_floor;
  AutoCVar_Float cvar_ddgi_visibility_power;
  AutoCVar_Float cvar_ddgi_facing_bias;
  AutoCVar_Int cvar_ddgi_conservative_distance;
  AutoCVar_Float cvar_ddgi_ambient_fill;
  AutoCVar_Int cvar_ddgi_apply_terms;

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
