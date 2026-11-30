#pragma once

// every type here is read by both C++ and Slang (through shared.slang), and GPULayoutCheck asserts
// that each field lands at the offset slang computes. rules: no bool, no field that exists on only
// one side, and defaults both languages parse the same way

#include "Prelude.hpp"

OX_GPU_BEGIN

// --- Commands ---

struct DispatchIndirectCommand {
  u32 x = 0;
  u32 y = 0;
  u32 z = 0;
};

struct DrawIndexedIndirectCommand {
  u32 index_count = 0;
  u32 instance_count = 0;
  u32 first_index = 0;
  i32 vertex_offset = 0;
  u32 first_instance = 0;
};

struct DrawIndirectCommand {
  u32 vertex_count = 0;
  u32 instance_count = 0;
  u32 first_vertex = 0;
  u32 first_instance = 0;
};

struct AccelerationStructureInstance {
  f32 transform[12] = {};
  u32 custom_index_and_mask = 0;
  u32 sbt_offset_and_flags = 0;
  u64 blas_address = 0;
};

// --- Mesh ---

struct MeshletBounds {
  u16x3 aabb_center = {};
  i8x2 cone_axis_xy = {};
  u16x3 aabb_extent = {};
  i8 cone_axis_z = {};
  i8 cone_cutoff = {};
};

struct MeshBounds {
  f32x3 aabb_center = {};
  f32x3 aabb_extent = {};
};

struct Meshlet {
  u32 indirect_vertex_index_offset = 0;
  u32 local_triangle_index_offset = 0;
  u32 vertex_count = 0;
  u32 triangle_count = 0;
};

// Every pointer here is a device address at runtime, but a blob-relative offset on disk. Anything that
// changes the layout of this struct, Mesh, Meshlet or MeshletBounds invalidates every compiled
// model, so bump AssetFileHeader::VERSION with it.
struct MeshLOD {
  OX_PTR(u32) indices = {};
  OX_PTR(Meshlet) meshlets = {};
  OX_PTR(MeshletBounds) meshlet_bounds = {};
  // u8 triangle corners on the CPU, read four at a time on the GPU
  OX_PTR(u32) local_triangle_indices = {};
  OX_PTR(u32) indirect_vertex_indices = {};

  u32 indices_count = 0;
  u32 meshlet_count = 0;
  u32 meshlet_bounds_count = 0;
  u32 local_triangle_indices_count = 0;
  u32 indirect_vertex_indices_count = 0;

  f32 error = 0.0f;
};

struct Mesh {
  OX_CONST u32 MAX_LODS = 8;
  OX_CONST u32 MAX_MESHLET_INDICES = 64;
  OX_CONST u32 MAX_MESHLET_PRIMITIVES = 64;

  OX_PTR(u16x4) vertex_positions = {};
  OX_PTR(u32) vertex_normals = {};
  OX_PTR(u16x2) texture_coords = {};
  // u16x4 bone indices and u16x4 unorm weights, both null on a static mesh
  OX_PTR(u16x4) skin_joint_indices = {};
  OX_PTR(u16x4) skin_weights = {};
  u32 vertex_count = 0;
  u32 lod_count = 0;
  OX_PTR(MeshLOD) lods = {};
  MeshBounds bounds = {};
};

// --- Scene ---

struct TransformWorld {
  mat4 world = {};
};

struct TransformPrevious {
  mat4 previous_world = {};
};

enum class DebugView : i32 {
  None = 0,
  Triangles,
  Meshlets,
  Overdraw,
  Materials,
  MeshInstances,
  MeshLods,
  Albedo,
  Normal,
  Emissive,
  Metallic,
  Roughness,
  BakedOcclusion,
  GTAO,
  GeometricNormal,
  RMVSM,
  RMVSMPointSpot,
  DDGIProbes,
  SSSRReflection,
  SSSRConfidence,
  SSSRVariance,
  SSSRSampleCount,
  TransparencyCoverage,
  Refractors,
  RefractorDepth,
  ReactiveMask,
  RTGIHalfRes,
  RTGIRaw,
  RTGIDenoised,
  RTGIRayCount,
  RTGIFireflyFactor,
  RTGIHashGridCells,
  RTGIHashGridRadiance,
  RTGIHashGridSamples,
  RTGIGradient,

  Count,
};

enum class MaterialFlag : u32 {
  None = 0,
  // Image flags
  HasAlbedoImage = 1 << 0,
  HasNormalImage = 1 << 1,
  HasEmissiveImage = 1 << 2,
  HasMetallicRoughnessImage = 1 << 3,
  HasOcclusionImage = 1 << 4,
  // Normal flags
  NormalTwoComponent = 1 << 5,
  NormalFlipY = 1 << 6,
  // Alpha
  AlphaOpaque = 1 << 7,
  AlphaMask = 1 << 8,
  AlphaBlend = 1 << 9,
  DoubleSided = 1 << 10,
  HasTransmissionImage = 1 << 11,
  HasThicknessImage = 1 << 12,
  Water = 1 << 13,
};
OX_BITMASK(MaterialFlag)

enum class MaterialClass : u32 {
  Opaque = 0,
  Blend = 1,
  Refractor = 2,
};

struct Material {
  u16x4 albedo_color = {};
  u16x3 emissive_color = {};
  u16 roughness_factor = 0;
  u16 metallic_factor = 0;
  u16 alpha_cutoff = 0;
  u16 normal_scale = 0;
  u16 occlusion_strength = 0;
  MaterialFlag flags = MaterialFlag::None;
  u32 sampler_index = 0;
  u32 albedo_image_index = 0;
  u32 normal_image_index = 0;
  u32 emissive_image_index = 0;
  u32 metallic_roughness_image_index = 0;
  u32 occlusion_image_index = 0;
  u16x2 uv_size = {};
  u16x2 uv_offset = {};
  u16 transmission_factor = 0;
  u16 ior = 0;
  u16 thickness_factor = 0;
  u16 attenuation_distance = 0;
  u16x3 attenuation_color = {};
  u16 water_detail_scale = 0;
  u16x3 water_scatter_color = {};
  u16 water_shore_fade = 0;
  u16x2 water_flow = {};
  u32 transmission_image_index = 0;
  u32 thickness_image_index = 0;
};

struct MeshletInstanceVisibility {
  // This is incremented __ONLY__ during cull MESHES pass.
  u32 total_visible_meshlet_instances = 0;
  // Number of meshlets that were visible on first cull MESHLETS pass.
  u32 early_visible_meshlet_instances = 0;
  // Same as above, but if requested (used for two pass occlusion tests)
  u32 late_visible_meshlet_instances = 0;
  u32 total_blend_meshlet_instances = 0;
  u32 total_refractor_meshlet_instances = 0;
  u32 visible_blend_meshlet_instances = 0;
  u32 visible_refractor_meshlet_instances = 0;
};

struct MeshletInstance {
  u32 mesh_instance_index = 0;
  u32 meshlet_index = 0;
};

// half the bandwidth of a 3x4 matrix per bone, and the shader rotates a vector instead of doing a
// matrix multiply
struct SkinningTransform {
  f32x4 rotation = f32x4(0.0f, 0.0f, 0.0f, 1.0f);
  f32x4 translation_scale = f32x4(0.0f, 0.0f, 0.0f, 1.0f);
};

OX_CONST u32 SKIN_GROUP_SIZE = 64;

struct SkinJob {
  u32 mesh_instance_index = 0;
  u32 vertex_offset = 0;
  u32 bone_offset = 0;
  u32 vertex_count = 0;
  u32 bone_count = 0;
  // every job's workgroups follow the previous job's in the one skinning dispatch
  u32 first_group = 0;
};

struct SkinPush {
  u32 job_count = 0;
  // the dispatch wraps into rows past the per-dimension workgroup limit
  u32 groups_x = 0;
};

enum class MeshInstanceFlag : u32 {
  None = 0,
  CastShadows = 1 << 0,
};
OX_BITMASK(MeshInstanceFlag)

struct MeshInstance {
  u32 mesh_index = 0;
  u32 lod_index = 0;
  u32 material_index = 0;
  u32 transform_index = 0;
  u32 meshlet_instance_visibility_offset = 0;
  // rank among the scene's skinned instances, which is what indexes the per-instance BLAS address
  // table. Meaningless unless `skinned_vertex_positions` is set
  u32 skinned_instance_index = 0;
  MeshInstanceFlag flags = MeshInstanceFlag::None;
  // the entity's LayerComponent bits, matched against decal layer masks
  u32 layer_mask = 1;
  // per-instance override of the mesh's bind-pose vertex data, written by the skinning pass, and
  // zero for a static instance so the mesh's own pointers and bounds are used
  OX_PTR(u16x4) skinned_vertex_positions = {};
  OX_PTR(u32) skinned_vertex_normals = {};
  MeshBounds skinned_bounds = {};
};

OX_CONST f32 CAMERA_SCALE_UNIT = 0.01f;
OX_CONST f32 INV_CAMERA_SCALE_UNIT = 1.0f / CAMERA_SCALE_UNIT;
OX_CONST f32 PLANET_RADIUS_OFFSET = 0.001f;

struct DensityProfileLayer {
  f32 width = 0.0f;
  f32 exp_term = 0.0f;
  f32 exp_scale = 0.0f;
  f32 linear_term = 0.0f;
  f32 constant_term = 0.0f;
};

struct Atmosphere {
  f32x3 rayleigh_scatter = f32x3(0.006604931f, 0.012344918f, 0.039412623f);
  f32 base_altitude_km = 6.0f;

  f32x3 mie_scatter = f32x3(0.003996f, 0.003996f, 0.003996f);
  f32 mie_extinction = 0.004440f;
  f32 mie_asymmetry = 3.6f;

  f32x3 ozone_absorption = f32x3(0.00129072f, 0.00254036f, 0.0f);

  f32x3 terrain_albedo = f32x3(0.3f, 0.3f, 0.3f);
  f32 planet_radius = 6360.0f;
  f32 atmos_radius = 6460.0f;
  f32 aerial_perspective_start_km = 8.0f;
  f32 aerial_perspective_exposure = 1.0f;

  DensityProfileLayer rayleigh_layer_0 = {23.1f, 2.0f, -0.325f, 0.0f, 0.166f};
  DensityProfileLayer rayleigh_layer_1 = {100.0f, 0.0f, -0.085f, 0.0f, 0.021f};
  DensityProfileLayer mie_layer_0 = {11.0f, 1.19f, -0.530f, 0.0f, 0.266f};
  DensityProfileLayer mie_layer_1 = {74.7f, 0.730f, -0.090f, 0.0f, 0.0f};
  DensityProfileLayer ozone_layer_0 = {52.9f, 0.00182376393f, 0.122f, 0.0f, 0.0f};
  DensityProfileLayer ozone_layer_1 = {52.2f, 20.6245170027f, -0.06666666666f, 0.0f, 0.0f};

  i32x3 transmittance_lut_size = {};
  i32x3 sky_view_lut_size = {};
  i32x3 multiscattering_lut_size = {};
  i32x3 aerial_perspective_lut_size = {};
};

struct Sky {
  f32x4 solid_color = f32x4(0.0f, 0.0f, 0.0f, 1.0f);
  f32x3 ambient_color = f32x3(0.03f, 0.03f, 0.03f);
  u32 has_texture = 0;
};

// exponential in height, so a ray's optical depth through it has a closed form
struct HeightFog {
  f32x3 ambient_radiance = {};
  // 0 when the scene has no fog
  f32 density = 0.0f;
  // the sun's illuminance after the atmosphere, times albedo and the scattering scale
  f32x3 sun_radiance = {};
  f32 height_falloff = 0.0f;
  // toward the sun
  f32x3 sun_direction = {};
  f32 base_height = 0.0f;
  f32 start_distance = 0.0f;
  f32 max_opacity = 1.0f;
  f32 anisotropy = 0.0f;
  f32 sky_distance = 0.0f;
  // view depth the froxels reach, 0 without volumetric fog. The analytic fog only starts past it
  f32 volumetric_distance = 0.0f;
  f32 volumetric_near = 0.0f;
  // where in its froxel this frame samples, in [0, 1). Fog injection and the shadow page marking both read it
  f32x3 volumetric_jitter = {};
  u32x3 pad = {};
};

// --- Volumetric fog ---

OX_CONST u32 FROXEL_TILE_SIZE = 8;
OX_CONST u32 FROXEL_DEPTH_SLICES = 64;
// one texel past the last slice holds each column's ambient at the far end, for the analytic fog beyond it
OX_CONST u32 FROXEL_DEPTH_TEXELS = FROXEL_DEPTH_SLICES + 1;
OX_CONST u32 MAX_FOG_VOLUMES = 64;
// the volume noise repeats every this many cells, so its drift can wrap without a jump
OX_CONST u32 FOG_NOISE_PERIOD = 256;

struct FogVolume {
  // world to the unit box [-0.5, 0.5]^3
  mat4 world_to_volume = {};
  f32x3 albedo = {};
  f32 density = 0.0f;
  f32x3 emissive = {};
  // in box space, 0.5 fades over the whole half size
  f32 edge_fade = 0.0f;
  // where the wind has carried the noise, in noise cells and wrapped to FOG_NOISE_PERIOD
  f32x3 noise_offset = {};
  // noise cells per meter, 0 without noise
  f32 noise_frequency = 0.0f;
  f32 noise_strength = 0.0f;
  u32x3 pad = {};
};

struct VolumetricFogParams {
  // the height fog's albedo, which HeightFog folds into its radiances
  f32x3 height_albedo = {};
  // scales the probe or sky light the fog scatters
  f32 ambient_intensity = 0.0f;
  // the sun after the atmosphere, times the scattering scale, before any albedo
  f32x3 sun_illuminance = {};
  f32 local_light_scattering = 0.0f;
  u32x3 grid_size = {};
  f32 history_weight = 0.0f;
  // the ambient without an atmosphere or probes, the scene's sky ambient or the renderer's base one
  f32x3 sky_ambient = {};
  u32 fog_volume_count = 0;
  u32 is_history_valid = 0;
  // the lighting passes dim the sky's light by the same amount as the sun sets
  f32 horizon_darkening = 0.0f;
  u32x2 pad = {};
};

struct Camera {
  f32x4 position = {};

  mat4 projection = {};
  mat4 inv_projection = {};
  mat4 view = {};
  mat4 inv_view = {};
  mat4 projection_view = {};
  mat4 inv_projection_view = {};

  mat4 previous_projection = {};
  mat4 previous_inv_projection = {};
  mat4 previous_view = {};
  mat4 previous_inv_view = {};
  mat4 previous_projection_view = {};
  mat4 previous_inv_projection_view = {};

  f32x2 temporalaa_jitter = {};
  f32x2 temporalaa_jitter_prev = {};

  f32x4 frustum_planes[6] = {};

  f32x3 up = {};
  f32 near_clip = 0.0f;
  f32x3 forward = {};
  f32 far_clip = 0.0f;
  f32x3 right = {};
  f32 fov = 0.0f;
  u32 output_index = 0;
  f32x2 resolution = {};
  f32 acceptable_lod_error = 2.0f; // TODO: Make this configurable
  // negative when upscaling, so material textures keep display resolution detail
  f32 texture_mip_bias = 0.0f;
  HeightFog fog = {};
};

struct CullCamera {
  mat4 projection_view = {};
  f32x3 position = {};
  f32 acceptable_lod_error = {};
  f32x2 resolution = {};
  f32 near_clip = {};
  u32 mesh_instance_count = {};
  // only the main geometry pass sets this, culling and shadow users leave it zero
  f32x2 jitter = {};
  f32 texture_mip_bias = {};
  u32 meshlet_instance_capacity = {};
};

// --- Lights ---

OX_CONST u32 MAX_POINT_LIGHTS = 128;
OX_CONST u32 MAX_SPOT_LIGHTS = 128;
OX_CONST u32 MAX_LIGHTS = MAX_POINT_LIGHTS + MAX_SPOT_LIGHTS;

OX_CONST u32 MAX_SHADOW_POINT_LIGHTS = 64;
OX_CONST u32 MAX_SHADOW_SPOT_LIGHTS = 64;

// per-cell shadow mask, point 0-63, then spot 0-63, packed into u32x4
OX_CONST i32x3 LIGHT_GRID_RESOLUTION = i32x3(64, 32, 64);
OX_CONST f32 LIGHT_GRID_CELL_SIZE = 8.0f;
OX_CONST u32 LIGHT_GRID_CELL_COUNT = 64u * 32u * 64u;
OX_CONST u32 LIGHT_GRID_LIGHT_WORDS = MAX_LIGHTS / 32;

struct LightGridCell {
  u32x4 shadow_mask = {};
  // bit i is light index i, lo holds lights 0-127 and hi 128-255
  u32x4 light_mask_lo = {};
  u32x4 light_mask_hi = {};
};

struct DirectionalLight {
  f32x3 color = f32x3(0.02f, 0.02f, 0.02f);
  f32 intensity = 10.0f;
  f32x3 direction = {};
};

enum class LightKind : u32 { Directional = 0, Point = 1, Spot = 2 };

struct Light {
  f32x3 position = {};
  f32 intensity = 1.0f;
  f32x3 color = f32x3(1.0f, 1.0f, 1.0f);
  f32 range = 0.0f;
  f32x3 direction = {};
  f32 inner_cone_angle = 0.0f; // spot only (radians)
  f32 outer_cone_angle = 0.0f; // spot only (radians)
  LightKind kind = LightKind::Point;
  // -1 disables virtual shadow maps
  i32 shadow_map_index = -1;
  f32 contact_shadow_strength = 0.0f;
};

// --- Decals ---

OX_CONST u32 MAX_DECALS = 256;
// one cull thread per pixel of a tile and one per decal, so a tile has as many pixels as there are decals
OX_CONST u32 DECAL_TILE_SIZE = 16;
OX_CONST u32 DECAL_TILE_WORDS = MAX_DECALS / 32;

enum class DecalFlag : u32 {
  None = 0,
  AffectAlbedo = 1 << 0,
  AffectNormal = 1 << 1,
  AffectMetallicRoughness = 1 << 2,
  AffectEmissive = 1 << 3,
};
OX_BITMASK(DecalFlag)

struct Decal {
  // world to the unit box [-0.5, 0.5]^3, which projects along its -z
  mat4 world_to_decal = {};
  f32x3 world_axis_z = {};
  u32 material_index = 0;
  f32 opacity = 1.0f;
  f32 angle_fade_start_cos = 0.0f;
  f32 angle_fade_end_cos = 0.0f;
  // in box space, so 0.5 fades over the whole half depth
  f32 depth_fade = 0.0f;
  DecalFlag flags = DecalFlag::None;
  u32 layer_mask = ~0u;
  u32x2 pad = {};
};

// --- DDGI ---

OX_CONST u32 DDGI_MAX_IMAGE_DIMENSION = 16384;

OX_CONST u32 DDGI_MAX_PROBE_COUNT = 1u << 18;
OX_CONST u32 DDGI_MAX_CASCADE_COUNT = 8;
// Octahedral tiles, each padded with a one texel border that mirrors the opposite edge so bilinear
// taps stay continuous across the octahedron seam.
OX_CONST u32 DDGI_IRRADIANCE_TEXELS = 12;
OX_CONST u32 DDGI_RADIANCE_TEXELS = 6;
OX_CONST u32 DDGI_DISTANCE_TEXELS = 12;
OX_CONST u32 DDGI_TRACE_TEXELS = 12;
OX_CONST u32 DDGI_RAYS_PER_PROBE = DDGI_TRACE_TEXELS * DDGI_TRACE_TEXELS;
OX_CONST u32 DDGI_PROBES_PER_ATLAS_ROW = 512;
OX_CONST u32 DDGI_IRRADIANCE_ATLAS_WIDTH = DDGI_PROBES_PER_ATLAS_ROW * (DDGI_IRRADIANCE_TEXELS + 2);
OX_CONST u32 DDGI_RADIANCE_PROBES_PER_ATLAS_ROW = DDGI_IRRADIANCE_ATLAS_WIDTH / (DDGI_RADIANCE_TEXELS + 2);

OX_CONST u32 DDGI_PROBE_SELECT_GROUP = 64;
OX_CONST u32 DDGI_TEXEL_UPDATE_GROUP = 8;
OX_CONST u32 DDGI_TEXEL_UPDATE_THREADS_Y = 48;
OX_CONST u32 DDGI_TEXEL_UPDATE_GROUPS_Y = DDGI_TEXEL_UPDATE_THREADS_Y / DDGI_TEXEL_UPDATE_GROUP;

OX_CONST u32 DDGI_DEBUG_SPHERE_RINGS = 8;
OX_CONST u32 DDGI_DEBUG_SPHERE_SECTORS = 12;
OX_CONST u32 DDGI_DEBUG_SPHERE_VERTEX_COUNT = DDGI_DEBUG_SPHERE_RINGS * DDGI_DEBUG_SPHERE_SECTORS * 6;

struct ProbeUpdateArgs {
  u32 count = 0;
  u32 wanted = 0;
  DispatchIndirectCommand irradiance = {};
  DispatchIndirectCommand distance = {};
  DispatchIndirectCommand relocate = {};
};

struct ProbeState {
  f32x3 offset = {};
  u32 flags = 0;
};

struct ProbeVolume {
  f32x3 origin = {};
  u32 probe_offset = 0;
  f32x3 spacing = {};
  u32 probe_count = 0;
  f32x3 spacing_rcp = {};
  u32 cascade_index = 0;
  u32x3 counts = {};
  u32 cascade_count = 0;
  i32x3 scroll = {};
  f32 cascade_blend = 0.3f;
  f32x3 center = {};
  f32 max_probe_distance = 0.0f;
  f32 visibility_floor = 0.0f;
  f32 visibility_power = 3.0f;
  f32 facing_bias = 0.05f;
  u32 is_conservative_distance = 1;
};

// --- RTGI ---

OX_CONST f32 RTGI_RADIANCE_SCALE = 1.0f;
OX_CONST u32 RTGI_RAY_LIST_CAPACITY_MUL = 4;
OX_CONST f32 RTGI_RAY_MISS_T = 1000000000000.0f;
OX_CONST u32 RTGI_PIONEER_GRID_DIV = 4;
OX_CONST u32 RTGI_GRADIENT_STRATUM = 4;

struct RTGIRayEntry {
  u32 packed_xy = 0;
  u32 sample_index = 0;
};

struct RTGIRayResult {
  f32x3 radiance = {};
  f32 t = 0.0f;
  u32 packed_dir = 0;
};

struct RTGIRayCounters {
  u32 ray_list_count = 0;
  u32 total_geo_rays = 0;
  u32 total_extra_rays = 0;
};

OX_CONST u32 RTGI_SETTINGS_FLAG_EYE_ADAPTED = 1u << 0u;
OX_CONST u32 RTGI_SETTINGS_FLAG_FIREFLY_FILTER = 1u << 1u;
OX_CONST u32 RTGI_SETTINGS_FLAG_FIREFLY_MONO = 1u << 2u;
OX_CONST u32 RTGI_SETTINGS_FLAG_HASH_GRID_DISOCCLUSION_FILL = 1u << 3u;
OX_CONST u32 RTGI_SETTINGS_FLAG_TEMPORAL_GRADIENTS = 1u << 4u;
OX_CONST u32 RTGI_SETTINGS_FLAG_HISTORY_FIX = 1u << 5u;

struct RTGISettings {
  u32x2 half_size = {};
  f32 max_temporal_samples = 64.0f;
  f32 fast_convergence_samples = 32.0f;
  u32 temporal_fast_history_frames = 4;
  f32 temporal_firefly_std_dev_clamp = 3.5f;
  f32 temporal_variance_fast_history_blend = 4.0f;
  f32 temporal_parallax_penalty_strength = 1.0f;
  u32 post_blur_max_width = 16;
  u32 post_blur_stride = 2;
  f32 post_blur_ao_guide_floor = 0.2f;
  f32 post_blur_perceptual_radiance_guide_tolerance = 0.5f;
  f32 max_visibility_pixel_range = 20.0f;
  u32 flags = 0;
  f32 fixed_exposure = 1.0f;
  f32 ray_percentage = 1.0f;
  f32 min_ray_budget = 0.125f;
  u32 max_rays_per_pixel = 12;
  u32 frame_index = 0;
  f32 firefly_perceptual_tolerance = 4.0f;
  u32 pre_blur_iterations = 1;
  f32 pre_blur_base_width = 20.0f;
  f32 hash_grid_cell_size_px = 4.0f;
  f32 hash_grid_min_cell_size = 0.05f;
  u32 hash_grid_max_untouched_frames = 64;
  // world width of one half res pixel per unit of distance from the camera
  f32 hash_grid_pixel_width_per_distance = 0.0f;
  f32 hash_grid_history_samples = 32.0f;
  f32 temporal_gradient_gain = 2.0f;
};

OX_CONST u32 RTGI_TRACE_FLAG_GUIDING = 1u << 0u;
OX_CONST u32 RTGI_TRACE_FLAG_HASH_GRID_BOUNCE = 1u << 1u;
OX_CONST u32 RTGI_TRACE_FLAG_HASH_GRID_TOUCH = 1u << 2u;
OX_CONST u32 RTGI_TRACE_FLAG_GRADIENT_RECORD = 1u << 3u;

OX_CONST u32 RTGI_HASH_GRID_CAPACITY = 1u << 20u;
OX_CONST u32 RTGI_HASH_GRID_MAX_PROBES = 16;
OX_CONST u32 RTGI_HASH_GRID_MAX_LEVEL = 15;
OX_CONST u32 RTGI_HASH_GRID_INVALID_CELL = 0xffffffffu;
OX_CONST f32 RTGI_HASH_GRID_MAX_FOOTPRINT_STRETCH = 16.0f;
OX_CONST u32 RTGI_HASH_GRID_BLEND_MAX_PIXELS = 64;
OX_CONST f32 RTGI_HASH_GRID_LEVEL_BLEND_WIDTH = 0.5f;
OX_CONST f32 RTGI_HASH_GRID_LOOKUP_SIGMA = 0.5f;
OX_CONST u32 RTGI_HASH_GRID_LOOKUP_UP_LEVELS = 2;
OX_CONST f32 RTGI_HASH_GRID_FIREFLY_RATIO = 8.0f;

OX_CONST u32 RTGI_HASH_GRID_CELL_HAS_SAMPLE = 1u << 0u;
// the one thread that may write the sample this frame, cleared by the allocate pass
OX_CONST u32 RTGI_HASH_GRID_CELL_SAMPLE_CLAIMED = 1u << 1u;

// keys live in their own u32 buffer, a checksum of the cell key and 0 for an empty slot
struct RTGIHashGridCell {
  f32x4 sh_y = {};
  f32x3 sample_position = {};
  u32 sample_normal = 0;
  f32x2 co_cg = {};
  f32 sample_count = 0.0f;
  u32 frames_untouched = 0;
  u32 pixel_count = 0;
  u32 hit_count = 0;
  u32 list_offset = 0;
  u32 flags = 0;
};

struct RTGIHashGridCounters {
  u32 segment_count = 0;
  u32 pixel_offset = 0;
  u32 candidate_count = 0;
  u32 trace_count = 0;
  u32 trace_stride = 0;
  u32 trace_rotation = 0;
};

// the direction is kept at full precision, a quantized one hits a different texel or shadow edge and reads as a change
struct RTGIHashGridGradient {
  f32x3 origin = {};
  f32 t_min = 0.0f;
  f32x3 direction = {};
  u32 hit_seed = 0;
  f32 y = 0.0f;
  u32 checksum = 0;
};

struct RTGIGradientRecord {
  f32x3 origin = {};
  f32 t_min = 0.0f;
  f32x3 direction = {};
  u32 hit_seed = 0;
  f32 y = 0.0f;
  u32 is_valid = 0;
};

struct RTGIHashGridTraceResult {
  f32x3 radiance = {};
  u32 packed_dir = 0;
  u32 cell = 0;
  f32 gradient = 0.0f;
};

// --- Post processing ---

enum class SceneFlags : u32 {
  None = 0,
  HasDirectionalLight = 1 << 0,
  HasAtmosphere = 1 << 1,
  HasEyeAdaptation = 1 << 2,
  HasBloom = 1 << 3,
  HasFXAA = 1 << 4,
  HasGTAO = 1 << 5,
  HasFilmGrain = 1 << 6,
  HasChromaticAberration = 1 << 7,
  HasVignette = 1 << 8,
  HasContactShadows = 1 << 9,
  HasSky = 1 << 10,
  TransparentBackground = 1 << 11,
  HasDDGI = 1 << 12,
  HasParticles = 1 << 13,
  HasParticleSorting = 1 << 14,
  HasLetterbox = 1 << 15,
  HasScreenFade = 1 << 16,
  HasTemporalUpscaler = 1 << 17,
  HasSSSR = 1 << 18,
  HasColorGrading = 1 << 19,
  HasLocalContactShadows = 1 << 20,
  HasRTGI = 1 << 21,
};
OX_BITMASK(SceneFlags)

// the exposure multiplier is the second field, the first is the adapted scene luminance
struct HistogramLuminance {
  f32 adapted_luminance = 0.0f;
  f32 exposure = 0.0f;
};

struct VBGTAOSettings {
  f32 thickness = 0.25f;
  u32 slice_count = 3;
  u32 samples_per_slice_side = 3;
  f32 effect_radius = 0.5f;
  u32 noise_index = 0;
  f32 final_power = 2.2f;
};

struct FilmicSettings {
  f32 max_brightness = 1.0f;
  f32 contrast = 1.0f;
  f32 linear_start = 0.22f;
  f32 linear_length = 0.4f;
  f32 black_tightness = 1.33f;
  f32 pedestal = 0.0f;
  f32 hue_preservation = 0.0f;
};

struct SSSRSettings {
  u32x2 render_size = {};
  f32 roughness_threshold = 0.2f;
  f32 depth_thickness = 0.015f;
  u32 max_traversal_intersections = 128;
  u32 min_traversal_occupancy = 4;
  u32 most_detailed_mip = 0;
  u32 samples_per_quad = 1;
  u32 is_temporal_variance_guided = 1;
  f32 variance_threshold = 0.0f;
  f32 temporal_stability = 0.7f;
  u32 frame_index = 0;
  u32 ddgi_volume_count = 0;
  f32 ddgi_normal_bias = 0.0f;
  f32 ddgi_view_bias = 0.0f;
  f32 gi_intensity = 1.0f;
  f32 horizon_darkening = 1.0f;
  f32x3 sky_ambient_color = {};
  f32x3 base_ambient_color = {};
  f32x3 sun_direction = {};
  u32 is_eye_adapted = 0;
  f32 fixed_exposure = 1.0f;
};

struct PostProcessSettings {
  f32 exposure = 1.0f;
  f32 chromatic_aberration_amount = 0.5f;
  f32 vignette_amount = 0.5f;
  f32 film_grain_scale = 1.0f;
  f32 film_grain_amount = 0.5f;
  u32 film_grain_seed = 0;
  f32 letterbox_amount = 0.0f;
  f32 letterbox_aspect = 2.39f;
  f32x3 letterbox_color = {};
  f32 fade_amount = 0.0f;
  f32x3 fade_color = {};
  FilmicSettings filmic = {};
};

// a 32 grid bent smooth gradients by more than one 8-bit step between nodes
OX_CONST u32 COLOR_GRADING_LUT_SIZE = 64;

struct ColorGradingSettings {
  f32 temperature = 6500.0f;
  f32 tint = 0.0f;
  f32 saturation = 1.0f;
  f32 contrast = 1.0f;
  f32x3 lift = {};
  f32x3 gamma = {1.0f, 1.0f, 1.0f};
  f32x3 gain = {1.0f, 1.0f, 1.0f};
  f32 lut_contribution = 1.0f;
  u32 user_lut_view_index = ~0u;
  FilmicSettings filmic = {};
};

// same field order as the SDK's cbFSR3Upscaler so the port stays comparable against the reference
struct FSR3Constants {
  i32x2 render_size = {};
  i32x2 previous_frame_render_size = {};

  i32x2 upscale_size = {};
  i32x2 previous_frame_upscale_size = {};

  i32x2 max_render_size = {};
  i32x2 max_upscale_size = {};

  f32x4 device_to_view_depth = {};

  f32x2 jitter_offset = {};
  f32x2 previous_frame_jitter_offset = {};

  f32x2 motion_vector_scale = {};
  f32x2 downscale_factor = {};

  f32x2 motion_vector_jitter_cancellation = {};
  f32 tan_half_fov = 0.0f;
  f32 jitter_phase_count = 1.0f;

  f32 delta_time = 0.0f;
  f32 delta_pre_exposure = 1.0f;
  f32 view_space_to_meters_factor = 1.0f;
  f32 frame_index = 0.0f;

  f32 velocity_factor = 1.0f;
  f32 reactiveness_scale = 1.0f;
  f32 shading_change_scale = 1.0f;
  f32 accumulation_added_per_frame = 1.0f / 3.0f;
  f32 min_disocclusion_accumulation = -1.0f / 3.0f;
};

enum class TonemapType : u32 {
  None = 0,
  ACES,
  AgX,
  GT7,
  Filmic,
};

// --- Virtual shadow maps ---

// evictable pages are sorted into this many age buckets, oldest handed out first
OX_CONST u32 VSM_EVICTION_BUCKET_COUNT = 8;

OX_CONST u32 VSM_MAX_DIRECTIONAL_CLIPMAP_COUNT = 10;

OX_CONST u32 VSM_DIRTY_TILE_PAGES = 8;

OX_CONST u32 VSM_DIRTY_TILES_PER_SIDE = 8;

struct VSMAllocRequest {
  i32x3 page_table_address = {};
  // -1 for directional pages
  i32 mip = -1;
};

struct VSMPageAllocator {
  u32 active_request_count = 0;
  u32 dirty_physical_page_count = 0;
  u32 free_page_count = 0;
  u32 alloc_cursor = 0;
  u32 request_capacity = 0;
  u32 evictable_page_count = 0;
  OX_PTR(VSMAllocRequest) requests = {};
  OX_PTR(u32x2) dirty_physical_page_coords = {};
  OX_PTR(u32) free_page_list = {};
  // backed pages nothing sees this frame, oldest first, taken once the free pages run out
  OX_PTR(u32) evictable_page_list = {};
  // page-local texel rect per dirty physical page, packed x0 | y0 << 8 | x1 << 16 | y1 << 24
  OX_PTR(u32) dirty_physical_page_rects = {};
};

// point layer = light * 6 + face, spot layers follow all point layers
struct VSMPointSpotView {
  mat4 projection_view = {};
  f32x3 light_position = {};
  f32 range = 0.0f;             // 0 means the layer is inactive
  u32 light_index = 0;
  f32 z_near = 0.0f;
  f32 texel_world_scale = 1.0f; // tan(fov/2), for world-space texel sizing in shading
  u32 pad = 0;
};

struct VSMMeshletInstance {
  u32 mesh_instance_index = 0;
  u32 meshlet_index = 0;
  u32 layer = 0;
};

struct VSMPointSpotContext {
  i32 curr_mip = 0;
  u32 layer_count = 0;
  u32 mesh_instance_count = 0;
  i32x2 depth_extent = {};
  u32 mip_bias_min = 0;
  u32 shadow_point_light_count = 0;
  u32 shadow_spot_light_count = 0;
};

struct VSMContext {
  i32 page_size = 0;
  i32 page_table_size = 0;
  i32 physcial_page_table_size = 0;
  i32 curr_clipmap_index = 0;
  i32 clipmap_count = 0;
  i32x2 depth_extent = {};
  f32 first_clipmap_width = 0.0f;
  f32 clipmap_selection_bias = 0.0f;
  f32 virtual_extent = 0.0f;
  f32 z_length = 0.0f;
  f32x3 directional_light_dir = {};
};

OX_CONST u32 CONTACT_SHADOW_MAX_STEPS = 64;

struct ContactShadowTraceSettings {
  f32x3 depth_unpack = {};
  f32 length_ws = 0.0f;
  f32 thickness = 0.0f;
  u32 steps = 0;
};

struct ContactShadowSettings {
  f32x4 light_clip = {};
  ContactShadowTraceSettings trace = {};
};

struct PBRLighting {
  VSMContext vsm = {};
  f32x3 sun_direction = {};
  f32 sun_intensity = 0.0f;
  f32x3 base_ambient_color = {};
  u32 light_count = 0;
  f32x3 light_grid_origin = {};
  u32 vsm_mip_bias_min = 0;
  u32 frame_index = 0;
  // seconds, wrapped hourly so f32 keeps sub-millisecond precision
  f32 time = 0.0f;
  ContactShadowTraceSettings contact_shadows = {};
  f32 sun_contact_shadow_strength = 0.0f;
};

struct VirtualClipmap {
  mat4 projection_view_mat = {};
  i32x2 page_offset = {};
  f32 z_near = 0.0f;
};

enum class CullFlag : u32 {
  None = 0,
  TestFrustum = 1 << 0,
  SelectLOD = 1 << 1,
  TestOcclusion = 1 << 2,
  LatePass = 1 << 3,
  // drops instances without `MeshInstanceFlag::CastShadows`, for the shadow map passes
  ShadowCastersOnly = 1 << 4,
  RouteBlend = 1 << 5,
  RouteRefractors = 1 << 6,
  // the cull pass processes a transparent list instead of the opaque one
  Transparent = 1 << 7,
  // with `Transparent`, selects the refractor list, otherwise the blend list
  RefractorList = 1 << 8,

  TestAll = (1 << 0) | (1 << 1) | (1 << 2),
};
OX_BITMASK(CullFlag)

// --- Terrain ---

OX_CONST u32 TERRAIN_MAX_LAYERS = 4;

struct TerrainErosion {
  f32 scale = 0.15f;
  f32 strength = 0.22f;
  f32 gully_weight = 0.5f;
  f32 detail = 1.5f;
  // x: ridge rounding, y: crease rounding, z: input height rounding, w: per-octave multiplier
  f32x4 rounding = f32x4(0.1f, 0.0f, 0.1f, 2.0f);
  // x: input slope -> mask, y: octave slope -> mask, z: input slope -> ridge mask, w: octave -> ridge mask
  f32x4 onset = f32x4(1.25f, 1.25f, 2.8f, 1.5f);
  // x: the pretended input slope magnitude, y: blend between real and assumed slope
  f32x2 assumed_slope = f32x2(0.7f, 1.0f);
  f32 cell_scale = 0.7f;
  f32 gain = 0.5f;
  f32 lacunarity = 2.0f;
  f32 normalization = 0.5f;
  u32 octaves = 5;
  u32 seed = 0;
};

struct TerrainGenerate {
  TerrainErosion erosion = {};
  u32x2 resolution = {};
  f32x2 height_offset = f32x2(-0.65f, 0.0f);
  f32 domain_size = 2.0f;
  f32 height_frequency = 3.0f;
  f32 height_amplitude = 0.125f;
  f32 height_lacunarity = 2.0f;
  f32 height_gain = 0.1f;
  u32 height_octaves = 3;
};

struct TerrainDerive {
  u32x2 resolution = {};
  f32x2 texel_world_size = {};
  f32 height_range = 0.0f;
  f32 slope_rock_begin = 0.55f;
  f32 slope_rock_end = 0.8f;
  f32 altitude_snow_begin = 0.7f;
  f32 altitude_snow_end = 0.85f;
  f32 ridge_drainage_scale = 1.0f;
};

struct TerrainMinMax {
  u32x2 resolution = {};
  u32x2 patch_count = {};
};

struct TerrainRegion {
  u32x2 texel_origin = {};
  u32x2 patch_origin = {};
};

struct TerrainTrack {
  u32 point_count = 0;
  // metres along the track, either side of the nearest point, that the track's height is averaged over
  f32 smoothing = 0.0f;
  f32x2 world_size = {};
  u32 stamp_count = 0;
};

// metres from the terrain's minimum corner, height in normalized heightmap units
struct TerrainStamp {
  f32x2 start = {};
  f32x2 end = {};
  f32 radius = 0.0f;
  f32 height = 0.0f;
};

// metres from the terrain's minimum corner
struct TerrainTrackPoint {
  f32x2 position = {};
  f32 half_width = 0.0f;
  f32 shoulder = 0.0f;
};

enum class TerrainBrushMode : u32 {
  Raise = 0,
  Smooth,
  Flatten,
  Noise,
  PaintLayer,
};

struct TerrainBrushHit {
  f32x3 world_position = {};
  u32 valid = 0;
};

struct TerrainBrushParams {
  f32x3 ray_origin = {};
  f32 radius_texels = 0.0f;
  f32x3 ray_direction = {};
  f32 strength = 0.0f;
  u32x2 resolution = {};
  f32x2 world_min = {};
  f32x2 world_size = {};
  f32x2 inv_world_size = {};
  u32x2 patch_count = {};
  f32 base_height = 0.0f;
  f32 height_scale = 0.0f;
  f32 falloff = 1.0f;
  f32 flatten_height = 0.0f;
  u32 mode = 0;
  u32 layer = 0;
};

OX_CONST u32 TERRAIN_INVALID_LAYER_MATERIAL = ~0u;

struct TerrainData {
  f32x2 world_min = {};
  f32x2 world_size = {};
  f32x2 inv_world_size = {};
  u32x2 patch_count = {};
  f32 base_height = 0.0f;
  f32 height_scale = 0.0f;
  f32 target_edge_pixels = 16.0f;
  f32 max_tessellation = 64.0f;
  f32 layer_tiling = 8.0f;
  f32 triplanar_begin = 0.5f;
  u32x4 layer_material_indices = u32x4(TERRAIN_INVALID_LAYER_MATERIAL);
  f32 brush_radius = 0.0f;
  // the terrain entity's LayerComponent bits, matched against decal layer masks
  u32 layer_mask = 1;
};

// --- 2D ---

OX_CONST u32 RENDER_FLAGS_2D_NONE = 0;
OX_CONST u32 RENDER_FLAGS_2D_SORT_Y = 1u << 0u;
OX_CONST u32 RENDER_FLAGS_2D_FLIP_X = 1u << 1u;

// also the sprite vertex input, one attribute per field
struct SpriteGPUData {
  u32 material_id16_ypos16 = 0;
  u32 flags16_distance16 = 0;
  u32 transform_id = 0;
  // half2 each: an animated sprite's frame rect in texture uv, applied before the material's own uv
  // transform. 0x3c003c00 is (1.0, 1.0), the whole texture
  u32 frame_uv_size16x2 = 0x3c003c00;
  u32 frame_uv_offset16x2 = 0;
};

// --- Particles ---

OX_CONST u32 PARTICLE_REGISTER_COUNT = 16;
OX_CONST u32 PARTICLE_SIMULATE_GROUP = 64;
OX_CONST u32 PARTICLE_SORT_GROUP = 256;
OX_CONST u32 PARTICLE_CURVE_ATLAS_WIDTH = 64;
OX_CONST u32 PARTICLE_USER_PARAM_COUNT = 4;

enum class ParticleOperandKind : u32 {
  Register = 0,
  Constant = 1,
  Immediate = 2,
};

enum class ParticleOpCode : u32 {
  Nop = 0,
  Mov,
  Swizzle,
  Add,
  Sub,
  Mul,
  Div,
  Mad,
  Min,
  Max,
  Clamp,
  Lerp,
  Abs,
  Floor,
  Frac,
  Pow,
  Dot,
  Cross,
  Normalize,
  Length,
  Sin,
  Cos,
  Step,
  Smoothstep,
  Select,
  Curve,
  Gradient,
  Noise,
  Random,
  Time,
  AgeNorm,
  Param,
  // CPU-only, executed by the emitter program interpreter. The GPU never sees these.
  LoadState,
  StoreState,
  Count,
};

struct ParticleInstruction {
  u32 op_dst = 0;
  u32 src0 = 0;
  u32 src1 = 0;
  u32 src2 = 0;
};

OX_CONST u32 PARTICLE_REG_POSITION_LIFE = 0;  // xyz position, w life_remaining
OX_CONST u32 PARTICLE_REG_VELOCITY_TOTAL = 1; // xyz velocity, w life_total
OX_CONST u32 PARTICLE_REG_SIZE_ROT_SEED = 2;  // xy size, z rotation, w seed
OX_CONST u32 PARTICLE_REG_COLOR = 3;          // rgba
OX_CONST u32 PARTICLE_REG_CONTEXT = 4;        // x age_norm, y emitter time, z delta time, w flipbook frame

struct Particle {
  f32x3 position = {};
  f32 life_remaining = 0.0f;
  f32x3 velocity = {};
  f32 life_total = 0.0f;
  f32x2 size = {};
  f32 rotation = 0.0f;
  f32 seed = 0.0f;
  u32 color = 0;
  u32 flipbook_frame = 0;
  u32 emitter_index = 0;
  u32 flags = 0;
};

enum class ParticleEmitterFlags : u32 {
  None = 0,
  LocalSpace = 1 << 0,
  Additive = 1 << 1,
  VelocityStretched = 1 << 2,
  SoftParticles = 1 << 3,
  DepthCollision = 1 << 4,
  MeshRenderer = 1 << 5,
  HorizontalPlane = 1 << 6,
  VerticalPlane = 1 << 7,
};
OX_BITMASK(ParticleEmitterFlags)

enum class ParticleEmissionShape : u32 {
  Point = 0,
  Sphere,
  Hemisphere,
  Box,
  Circle,
  Cone,
  Count,
};

struct ParticleEmitter {
  mat4 transform = mat4(1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
  f32x4 rotation = f32x4(0.0f, 0.0f, 0.0f, 1.0f);

  u32 pool_offset = 0;
  u32 capacity = 0;
  u32 spawn_count = 0;
  u32 spawn_offset = 0;

  u32 spawn_program_offset = 0;
  u32 spawn_program_count = 0;
  u32 update_program_offset = 0;
  u32 update_program_count = 0;

  u32 constants_offset = 0;
  u32 curve_atlas_index = ~0u;
  u32 curve_sampler_index = 0;
  u32 curve_row_count = 0;

  u32 atlas_row_count = 0;
  u32 material_index = 0;
  u32 flipbook_x = 1;
  u32 flipbook_y = 1;

  ParticleEmitterFlags flags = ParticleEmitterFlags::None;
  ParticleEmissionShape shape = ParticleEmissionShape::Point;
  u32 seed = 0;
  f32 time = 0.0f;

  f32 delta_time = 0.0f;
  f32 restitution = 0.4f;
  f32 soft_particle_distance = 0.0f;
  f32 velocity_stretch = 1.0f;

  f32x2 lifetime = f32x2(1.0f, 1.0f);
  f32x4 shape_params = {};
  f32x4 velocity_offset = {};
  f32x4 user_params[PARTICLE_USER_PARAM_COUNT] = {};
};

struct ParticleSortKey {
  u32 key = ~0u;
  u32 index = ~0u;
};

struct ParticleCounters {
  u32 alive_count = 0;
  u32 alive_count_next = 0;
  u32 draw_count = 0;
  u32 pad = 0;
};

// --- RmlUi ---

OX_CONST u32 RML_GRADIENT_MAX_STOPS = 16;

enum class RmlGradientFunction : u32 {
  Linear = 0,
  Radial,
  Conic,
  RepeatingLinear,
  RepeatingRadial,
  RepeatingConic,
};

struct RmlGradient {
  RmlGradientFunction function = RmlGradientFunction::Linear;
  u32 stop_count = 0;
  // linear: start point, radial and conic: center
  f32x2 p = {};
  // linear: start to end, radial: inverse radius, conic: unit vector at the start angle
  f32x2 v = {};
  f32x2 pad = {};
  // premultiplied
  f32x4 stop_colors[RML_GRADIENT_MAX_STOPS] = {};
  // 0 at the start point, 1 at the end
  f32 stop_positions[RML_GRADIENT_MAX_STOPS] = {};
};

OX_GPU_END
