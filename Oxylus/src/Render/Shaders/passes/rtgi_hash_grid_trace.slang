import common;
import gpu;
import scene;
import hit;
import pbr;
import sky;
import rmvsm;
import rtgi_common;

#include <passes/rtgi_rt_common.slang>

[[vk::binding(18, 0)]] StructuredBuffer<RTGIHashGridCounters> hash_grid_counters;
[[vk::binding(19, 0)]] StructuredBuffer<u32> candidate_cells;
[[vk::binding(20, 0)]] RWStructuredBuffer<RTGIHashGridTraceResult> trace_results;

static const f32 RTGI_HASH_GRID_TRACE_T_MIN_RATIO = 0.25;
static const f32 RTGI_HASH_GRID_TRACE_MIN_PUSH_OFF = 0.25;
static const u32 RTGI_HASH_GRID_TRACE_HIT_SALT = 0x7F4A7C15u;

[[shader("raygeneration")]]
[[require(spvRayTracingKHR)]]
func rgs_main() -> void {
    let trace_index = DispatchRaysIndex().y * 128u + DispatchRaysIndex().x;
    if (trace_index >= hash_grid_counters[0].trace_count) {
        return;
    }

    let cell = candidate_cells[rtgi_hash_grid_trace_candidate(trace_index, hash_grid_counters[0])];
    let sample_position = hash_grid_cells[cell].sample_position;
    let sample_normal = com::decompress_normal_32(hash_grid_cells[cell].sample_normal);

    // the world width of one half res pixel per unit of distance
    let half_height = (u32(camera.resolution.y) + 1u) / 2u;
    let pixel_width_per_distance = 2.0 / max(abs(camera.projection[1][1]) * f32(half_height), 1.0e-6);
    let push_off = max(
        distance(sample_position, camera.position.xyz) * pixel_width_per_distance,
        RTGI_HASH_GRID_TRACE_MIN_PUSH_OFF
    );

    let cell_seed = rtgi_hash_grid_seed(cell, constants.frame_index);
    com::rand_seed(cell_seed);
    let direction = com::build_tangent_basis(sample_normal).to_world(com::rand_cosine_sample_hemi());

    RayDesc ray;
    ray.Origin = sample_position + sample_normal * push_off;
    ray.Direction = direction;
    ray.TMin = push_off * RTGI_HASH_GRID_TRACE_T_MIN_RATIO;
    ray.TMax = constants.max_distance;

    RTGIPayload payload = {};
    payload.t = RTGI_RAY_MISS_T;
    payload.instance_id = RTGI_NO_HIT;
    TraceRay(scene_tlas, RAY_FLAG_NONE, TLAS_MASK_GEOMETRY, 0, 0, 0, ray, payload);

    var radiance = f32x3(0.0);
    if (payload.instance_id == RTGI_NO_HIT) {
        radiance = miss_radiance(
            constants.atmosphere,
            ray.Origin,
            direction,
            constants.sun_direction,
            constants.ambient_color
        );
    } else {
        radiance = shade_ray_hit(
            payload,
            direction,
            false,
            com::lowbias32(cell_seed ^ RTGI_HASH_GRID_TRACE_HIT_SALT)
        );
    }

    RTGIHashGridTraceResult result;
    result.radiance = clamp(com::sanitize(radiance), 0.0, com::HALF_MAX) * RTGI_RADIANCE_SCALE;
    result.packed_dir = com::compress_normal_32(direction);
    result.cell = cell;
    trace_results[trace_index] = result;
}
