#include "Scene/Components.hpp"

#include "Scene/ComponentRegistry.hpp"

namespace ox {
// extinction follows from the water content over the effective radius, so the microphysics below sets how dense each
// form looks. water clouds grow their content with height, the base fraction stands in for the smaller droplets there

// continental stratus nebulosus, an overcast deck a few hundred metres up
auto CloudComponent::stratus() -> CloudComponent {
  auto cloud = CloudComponent{};
  cloud.form = GPU::CloudForm::Stratiform;
  cloud.seed = 13;
  cloud.layer_bottom_km = 0.3f;
  cloud.layer_thickness_km = 0.5f;
  cloud.coverage = 0.95f;
  cloud.coverage_variation = 0.2f;
  cloud.water_content_g_m3 = 0.25f;
  cloud.effective_radius_um = 7.0f;
  cloud.base_water_fraction = 0.2f;
  cloud.billow_scale_km = 12.0f;
  cloud.detail_scale_km = 1.5f;
  cloud.detail_depth_km = 0.05f;
  cloud.edge_width_km = 0.05f;
  cloud.edge_softness = 0.35f;
  cloud.curl_scale_km = 4.0f;
  cloud.curl_strength_km = 0.6f;
  cloud.wind_stretch = 2.0f;
  cloud.max_distance_km = 60.0f;
  return cloud;
}

// continental fair weather cumulus, humilis to mediocris, based at the lifting condensation level and capped by the
// inversion
auto CloudComponent::cumulus() -> CloudComponent {
  auto cloud = CloudComponent{};
  cloud.seed = 8;
  cloud.layer_bottom_km = 1.5f;
  cloud.layer_thickness_km = 3.0f;
  cloud.coverage = 0.25f;
  cloud.cloud_size_km = 1.0f;
  cloud.size_spread = 0.8f;
  cloud.aspect = 0.8f;
  cloud.aspect_spread = 0.35f;
  cloud.water_content_g_m3 = 0.5f;
  cloud.effective_radius_um = 7.0f;
  cloud.base_water_fraction = 0.25f;
  return cloud;
}

// altocumulus stratiformis, a sheet of supercooled droplet cloudlets 1 to 5 degrees across seen from below
auto CloudComponent::altocumulus() -> CloudComponent {
  auto cloud = CloudComponent{};
  cloud.seed = 57;
  cloud.layer_bottom_km = 4.0f;
  cloud.layer_thickness_km = 0.4f;
  cloud.coverage = 0.5f;
  cloud.weather_extent_km = 12.0f;
  cloud.cloud_size_km = 0.3f;
  cloud.size_spread = 0.6f;
  cloud.aspect = 0.5f;
  cloud.aspect_spread = 0.4f;
  cloud.dome_roundness = 2.0f;
  cloud.water_content_g_m3 = 0.15f;
  cloud.effective_radius_um = 6.0f;
  cloud.base_water_fraction = 0.25f;
  cloud.billow_scale_km = 0.5f;
  cloud.billow_depth_km = 0.03f;
  cloud.detail_scale_km = 0.2f;
  cloud.detail_depth_km = 0.015f;
  cloud.edge_width_km = 0.025f;
  cloud.curl_scale_km = 3.0f;
  cloud.curl_strength_km = 0.05f;
  cloud.wind_stretch = 1.3f;
  cloud.wind_skew_km = 0.2f;
  cloud.max_distance_km = 80.0f;
  cloud.detail_distance_km = 12.0f;
  return cloud;
}

// cirrocumulus, a thin ice sheet of grains under a degree across
auto CloudComponent::cirrocumulus() -> CloudComponent {
  auto cloud = CloudComponent{};
  cloud.phase = GPU::CloudPhase::Ice;
  cloud.seed = 67;
  cloud.layer_bottom_km = 7.0f;
  cloud.layer_thickness_km = 0.3f;
  cloud.coverage = 0.4f;
  cloud.weather_extent_km = 8.0f;
  cloud.cloud_size_km = 0.15f;
  cloud.size_spread = 0.5f;
  cloud.aspect = 1.0f;
  cloud.aspect_spread = 0.3f;
  cloud.dome_roundness = 2.0f;
  cloud.water_content_g_m3 = 0.03f;
  cloud.effective_radius_um = 15.0f;
  cloud.base_water_fraction = 0.4f;
  cloud.billow_scale_km = 0.3f;
  cloud.billow_depth_km = 0.015f;
  cloud.detail_scale_km = 0.1f;
  cloud.detail_depth_km = 0.008f;
  cloud.edge_width_km = 0.02f;
  cloud.curl_scale_km = 2.0f;
  cloud.curl_strength_km = 0.03f;
  cloud.wind_stretch = 1.5f;
  cloud.wind_skew_km = 0.0f;
  cloud.max_distance_km = 100.0f;
  cloud.detail_distance_km = 12.0f;
  return cloud;
}

// mid-latitude cirrus fibratus, optically thin with an optical depth around 0.5, drawn out along the upper wind
auto CloudComponent::cirrus() -> CloudComponent {
  auto cloud = CloudComponent{};
  cloud.form = GPU::CloudForm::Cirriform;
  cloud.phase = GPU::CloudPhase::Ice;
  cloud.seed = 41;
  cloud.layer_bottom_km = 9.0f;
  cloud.layer_thickness_km = 2.0f;
  cloud.coverage = 0.4f;
  cloud.weather_extent_km = 64.0f;
  cloud.water_content_g_m3 = 0.01f;
  cloud.effective_radius_um = 35.0f;
  cloud.base_water_fraction = 0.5f;
  cloud.billow_scale_km = 12.0f;
  cloud.detail_scale_km = 1.5f;
  cloud.detail_depth_km = 0.1f;
  cloud.edge_width_km = 0.09f;
  cloud.edge_softness = 0.3f;
  cloud.curl_scale_km = 6.0f;
  cloud.curl_strength_km = 1.5f;
  cloud.wind_stretch = 6.0f;
  cloud.wind_skew_km = 0.0f;
  cloud.max_distance_km = 120.0f;
  return cloud;
}

// an asset field reads and writes as its uuid, and assigning one takes the reference the field then
// holds. Every handle type carries `AssetRefTag`, which is how the inspector and the C# bindings find them
template <typename T>
static auto bind_asset_handle(flecs::world& world, const c8* name) -> void {
  world.component<AssetHandle<T>>(name).template add<AssetRefTag>();
  world.component<AssetHandle<T>>()
    .opaque(flecs::String)
    .serialize([](const flecs::serializer* s, const AssetHandle<T>* data) {
      auto str = data->uuid().str();
      auto* cstr = str.c_str();
      return s->value(flecs::String, &cstr);
    })
    .assign_string([](AssetHandle<T>* data, const char* value) {
      *data = AssetHandle<T>::acquire(UUID::from_string(std::string_view(value)).value_or(UUID(nullptr)));
    });
}

CoreComponentsModule::CoreComponentsModule(flecs::world& world) {
  ZoneScoped;

  world.module<CoreComponentsModule>("Core");

  auto registry = ComponentRegistry{world};

  // Math types
  registry.bind_value<&glm::vec2::x, &glm::vec2::y>("glm::vec2");
  registry.bind_value<&glm::ivec2::x, &glm::ivec2::y>("glm::ivec2");
  registry.bind_value<&glm::vec3::x, &glm::vec3::y, &glm::vec3::z>("glm::vec3");
  registry.bind_value<&glm::uvec3::x, &glm::uvec3::y, &glm::uvec3::z>("glm::uvec3");
  registry.bind_value<&glm::vec4::x, &glm::vec4::y, &glm::vec4::z, &glm::vec4::w>("glm::vec4");
  registry.bind_matrix<glm::mat3, glm::vec3, 3>("glm::mat3");
  registry.bind_matrix<glm::mat4, glm::vec4, 4>("glm::mat4");
  registry.bind_value<&glm::quat::x, &glm::quat::y, &glm::quat::z, &glm::quat::w>("glm::quat");
  registry.bind_value<
    &DensityProfileLayer::width,
    &DensityProfileLayer::exp_term,
    &DensityProfileLayer::exp_scale,
    &DensityProfileLayer::linear_term,
    &DensityProfileLayer::constant_term>("DensityProfileLayer");

  world.component<std::string>("std::string")
    .opaque(flecs::String)
    .serialize([](const flecs::serializer* s, const std::string* data) {
      const char* str = data->c_str();
      return s->value(flecs::String, &str);
    })
    .assign_string([](std::string* data, const char* value) { *data = value; });

  world.component<UUID>("ox::UUID")
    .opaque(flecs::String)
    .serialize([](const flecs::serializer* s, const UUID* data) {
      auto str = data->str();
      auto* cstr = str.c_str();
      return s->value(flecs::String, &cstr);
    })
    .assign_string([](UUID* data, const char* value) { *data = UUID::from_string(std::string_view(value)).value(); });

  world.component<AssetRefTag>("ox::AssetRefTag");
  bind_asset_handle<AudioSource>(world, "ox::AudioSourceHandle");
  bind_asset_handle<Skeleton>(world, "ox::SkeletonHandle");
  bind_asset_handle<AnimationClip>(world, "ox::AnimationClipHandle");
  bind_asset_handle<Model>(world, "ox::ModelHandle");
  bind_asset_handle<Material>(world, "ox::MaterialHandle");
  bind_asset_handle<Texture>(world, "ox::TextureHandle");
  bind_asset_handle<ParticleSystem>(world, "ox::ParticleSystemHandle");
  bind_asset_handle<Cinematic>(world, "ox::CinematicHandle");
  bind_asset_handle<TerrainEdits>(world, "ox::TerrainEditsHandle");

  // Enums, bound before the components that use them so flecs registers their constants under these names
  // instead of implicitly deriving a name from the C++ path at first use.
  registry.bind_enum<CameraComponent::Projection>("CameraProjection");
  registry.bind_enum<LightComponent::LightType>("LightType");
  registry.bind_enum<RigidBodyComponent::BodyType>("RigidBodyType");
  registry.bind_enum<VehicleComponent::DriveMode>("VehicleDriveMode");
  registry.bind_enum<VehicleComponent::CollisionMode>("VehicleCollisionMode");
  registry.bind_enum<GPU::TonemapType>("TonemapType");
  registry.bind_enum<LensPreset>("LensPreset");
  registry.bind_enum<GPU::CloudForm>("CloudForm");
  registry.bind_enum<GPU::CloudPhase>("CloudPhase");

  {
    using C = TransformComponent;
    registry.bind<&C::position, &C::rotation, &C::scale>().tags<Networked>();
  }

  // Layer
  {
    using C = LayerComponent;
    registry.bind<&C::layer>();
  }

  // Rendering Components
  {
    using C = MeshComponent;
    registry.bind<&C::model_uuid, &C::mesh_index, &C::material_uuid, &C::cast_shadows>();
  }

  {
    using C = SkinnedMeshComponent;
    registry.bind<&C::skeleton_uuid>();
  }

  {
    using C = AnimatorComponent;
    registry.bind<&C::clip_uuid, &C::speed, &C::blend_time, &C::loop, &C::playing>();
  }

  {
    using C = CinematicPlayerComponent;
    registry.bind<&C::cinematic_uuid, &C::speed, &C::loop, &C::play_on_awake, &C::playing, &C::restore_on_stop>();
  }

  {
    using C = SpriteComponent;
    registry.bind<&C::layer, &C::sort_y, &C::flip_x, &C::material>().tags<Networked>();
  }

  {
    using C = SpriteAnimationComponent;
    registry.bind<&C::num_frames, &C::loop, &C::inverted, &C::fps, &C::columns, &C::frame_size>();
  }

  {
    using C = CameraComponent;
    registry.bind<&C::projection, &C::fov, &C::aspect, &C::far_clip, &C::near_clip, &C::tilt, &C::zoom, &C::active>();
  }

  {
    using C = ParticleSystemComponent;
    registry.bind<
      &C::particle_system,
      &C::play_on_awake,
      &C::simulation_speed,
      &C::seed,
      &C::emission_rate_scale,
      &C::velocity_offset,
      &C::override_parameters,
      &C::param0,
      &C::param1,
      &C::param2,
      &C::param3>();
  }

  {
    using C = LightComponent;
    registry.bind<
      &C::type,
      &C::color,
      &C::intensity,
      &C::radius,
      &C::outer_cone_angle,
      &C::inner_cone_angle,
      &C::cast_shadows,
      &C::first_cascade_far_bound,
      &C::maximum_shadow_distance,
      &C::minimum_shadow_distance,
      &C::first_clipmap_width,
      &C::clipmap_selection_bias>();
  }

  registry.bind<&ContactShadowsComponent::strength>("ContactShadows");

  {
    using C = ProbeVolumeComponent;
    registry.bind<&C::probe_counts, &C::probe_range, &C::cascade_count, &C::cascade_blend, &C::follow_camera>();
  }

  {
    using C = DecalComponent;
    registry.bind<
      &C::material,
      &C::opacity,
      &C::sort_order,
      &C::angle_fade_start,
      &C::angle_fade_end,
      &C::depth_fade,
      &C::layer_mask,
      &C::affect_albedo,
      &C::affect_normal,
      &C::affect_metallic_roughness,
      &C::affect_emissive>();
  }

  {
    using C = HeightFogComponent;
    registry.bind<
      &C::density,
      &C::height_falloff,
      &C::albedo,
      &C::ambient_intensity,
      &C::sun_scattering,
      &C::anisotropy,
      &C::start_distance,
      &C::max_opacity,
      &C::sky_distance,
      &C::volumetric,
      &C::volumetric_distance,
      &C::volumetric_history_weight,
      &C::local_light_scattering>();
  }

  {
    using C = FogVolumeComponent;
    registry
      .bind<&C::density, &C::albedo, &C::emissive, &C::edge_fade, &C::noise_scale, &C::noise_strength, &C::wind>();
  }

  {
    using C = SkyComponent;
    registry.bind<&C::solid_color, &C::ambient_color, &C::texture>();
  }

  {
    using C = TerrainComponent;
    registry.bind<
      &C::world_size,
      &C::height_range,
      &C::resolution,
      &C::patch_count,
      &C::target_edge_pixels,
      &C::max_tessellation,
      &C::domain_size,
      &C::height_frequency,
      &C::height_amplitude,
      &C::height_lacunarity,
      &C::height_gain,
      &C::height_octaves,
      &C::seed,
      &C::erosion_scale,
      &C::erosion_strength,
      &C::gully_weight,
      &C::detail,
      &C::ridge_rounding,
      &C::crease_rounding,
      &C::erosion_octaves,
      &C::slope_rock_begin,
      &C::slope_rock_end,
      &C::altitude_snow_begin,
      &C::altitude_snow_end,
      &C::terrain_edits,
      &C::layer_grass,
      &C::layer_rock,
      &C::layer_drainage,
      &C::layer_snow,
      &C::layer_tiling,
      &C::triplanar_begin,
      &C::collision_enabled,
      &C::collision_resolution,
      &C::collision_friction,
      &C::collision_restitution>();
  }

  {
    using C = AtmosphereComponent;
    registry.bind<
      &C::rayleigh_scattering,
      &C::mie_scattering,
      &C::mie_extinction,
      &C::mie_asymmetry,
      &C::ozone_absorption,
      &C::base_altitude_km,
      &C::aerial_perspective_start_km,
      &C::aerial_perspective_exposure,
      &C::rayleigh_layer_0,
      &C::rayleigh_layer_1,
      &C::mie_layer_0,
      &C::mie_layer_1,
      &C::ozone_layer_0,
      &C::ozone_layer_1>();
  }

  {
    using C = CloudComponent;
    registry.bind<
      &C::form,
      &C::phase,
      &C::seed,
      &C::layer_bottom_km,
      &C::layer_thickness_km,
      &C::coverage,
      &C::coverage_variation,
      &C::weather_extent_km,
      &C::cloud_size_km,
      &C::size_spread,
      &C::aspect,
      &C::aspect_spread,
      &C::water_content_g_m3,
      &C::effective_radius_um,
      &C::base_water_fraction,
      &C::billow_scale_km,
      &C::billow_depth_km,
      &C::detail_scale_km,
      &C::detail_depth_km,
      &C::edge_width_km,
      &C::edge_softness,
      &C::dome_roundness,
      &C::curl_scale_km,
      &C::curl_strength_km,
      &C::wind_direction_degrees,
      &C::wind_skew_km,
      &C::wind_stretch,
      &C::wind_veer_degrees,
      &C::wind_speed_mps,
      &C::weather_drift,
      &C::max_steps,
      &C::step_scale,
      &C::max_distance_km,
      &C::detail_distance_km>();
  }

  {
    using C = AutoExposureComponent;
    registry.bind<&C::min_exposure, &C::max_exposure, &C::adaptation_speed, &C::ev100_bias>();
  }

  {
    using C = VignetteComponent;
    registry.bind<&C::amount>();
  }

  {
    using C = LensFlareComponent;
    registry.bind<
      &C::lens,
      &C::f_number,
      &C::blade_count,
      &C::blade_rotation_deg,
      &C::blade_roundness,
      &C::coating_wavelength_nm,
      &C::ghost_intensity,
      &C::starburst_intensity,
      &C::starburst_size,
      &C::max_local_lights,
      &C::halo_intensity,
      &C::halo_width,
      &C::halo_mask,
      &C::halo_compression,
      &C::halo_chroma_shift>();
  }

  {
    using C = ChromaticAberrationComponent;
    registry.bind<&C::amount>();
  }

  {
    using C = FilmGrainComponent;
    registry.bind<&C::amount, &C::scale>();
  }

  {
    using C = LetterboxComponent;
    registry.bind<&C::amount, &C::target_aspect, &C::color>();
  }

  {
    using C = ScreenFadeComponent;
    registry.bind<&C::color, &C::amount>();
  }

  // Physics Components
  {
    using C = RigidBodyComponent;
    registry.bind<
      &C::allowed_dofs,
      &C::type,
      &C::mass,
      &C::linear_drag,
      &C::angular_drag,
      &C::gravity_factor,
      &C::friction,
      &C::restitution,
      &C::center_of_mass_offset,
      &C::allow_sleep,
      &C::awake,
      &C::continuous,
      &C::interpolation,
      &C::is_sensor>();
  }

  {
    using C = BoxColliderComponent;
    registry.bind<&C::size, &C::offset, &C::density, &C::friction, &C::restitution>();
  }

  {
    using C = SphereColliderComponent;
    registry.bind<&C::radius, &C::offset, &C::density, &C::friction, &C::restitution>();
  }

  {
    using C = CapsuleColliderComponent;
    registry.bind<&C::height, &C::radius, &C::offset, &C::density, &C::friction, &C::restitution>();
  }

  {
    using C = TaperedCapsuleColliderComponent;
    registry
      .bind<&C::height, &C::top_radius, &C::bottom_radius, &C::offset, &C::density, &C::friction, &C::restitution>();
  }

  {
    using C = CylinderColliderComponent;
    registry.bind<&C::height, &C::radius, &C::offset, &C::density, &C::friction, &C::restitution>();
  }

  {
    using C = MeshColliderComponent;
    registry.bind<&C::offset, &C::friction, &C::restitution, &C::convex, &C::density>();
  }

  {
    using C = VehicleComponent;
    registry.bind<
      &C::drive_mode,
      &C::collision_mode,
      &C::up,
      &C::forward,
      &C::max_pitch_roll_angle,
      &C::max_engine_torque,
      &C::min_engine_rpm,
      &C::max_engine_rpm,
      &C::engine_inertia,
      &C::auto_transmission,
      &C::clutch_strength,
      &C::limited_slip_ratio,
      &C::input_forward,
      &C::input_right,
      &C::input_brake,
      &C::input_hand_brake>();
  }

  {
    using C = VehicleWheelComponent;
    registry.bind<
      &C::attachment,
      &C::radius,
      &C::width,
      &C::grip,
      &C::suspension_min_length,
      &C::suspension_max_length,
      &C::suspension_frequency,
      &C::suspension_damping,
      &C::max_steer_angle,
      &C::max_brake_torque,
      &C::max_hand_brake_torque,
      &C::driven>();
  }

  {
    using C = CharacterControllerComponent;
    registry.bind<
      &C::character_height_standing,
      &C::character_radius_standing,
      &C::character_height_crouching,
      &C::character_radius_crouching,
      &C::interpolation,
      &C::control_movement_during_jump,
      &C::jump_force,
      &C::auto_bunny_hop,
      &C::air_control,
      &C::max_ground_speed,
      &C::ground_acceleration,
      &C::ground_deceleration,
      &C::max_air_speed,
      &C::air_acceleration,
      &C::air_deceleration,
      &C::max_strafe_speed,
      &C::strafe_acceleration,
      &C::strafe_deceleration,
      &C::friction,
      &C::gravity,
      &C::collision_tolerance>();
  }

  // Audio Components
  {
    using C = AudioSourceComponent;
    registry.bind<
      &C::audio_source,
      &C::attenuation_model,
      &C::volume,
      &C::pitch,
      &C::play_on_awake,
      &C::looping,
      &C::spatialization,
      &C::roll_off,
      &C::min_gain,
      &C::max_gain,
      &C::min_distance,
      &C::max_distance,
      &C::cone_inner_angle,
      &C::cone_outer_angle,
      &C::cone_outer_gain,
      &C::doppler_factor>();
  }

  {
    using C = AudioListenerComponent;
    registry.bind<&C::active, &C::listener_index, &C::cone_inner_angle, &C::cone_outer_angle, &C::cone_outer_gain>();
  }

  {
    using C = TonemappingComponent;
    registry.bind<
      &C::tonemap_type,
      &C::max_brightness,
      &C::contrast,
      &C::linear_start,
      &C::linear_length,
      &C::black_tightness,
      &C::pedestal,
      &C::hue_preservation>();
  }

  {
    using C = ColorGradingComponent;
    registry.bind<
      &C::temperature,
      &C::tint,
      &C::saturation,
      &C::contrast,
      &C::lift,
      &C::gamma,
      &C::gain,
      &C::lut,
      &C::lut_contribution>();
  }

  {
    using C = ScriptComponent;
    registry.bind<&C::type_name>();
  }
}
} // namespace ox
