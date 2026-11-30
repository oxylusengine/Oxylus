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
[[vk::binding(21, 0)]] RWStructuredBuffer<RTGIHashGridGradient> gradients;

static const f32 RTGI_HASH_GRID_TRACE_T_MIN_RATIO = 0.25;
static const f32 RTGI_HASH_GRID_TRACE_MIN_PUSH_OFF = 0.25;
static const u32 RTGI_HASH_GRID_TRACE_HIT_SALT = 0x7F4A7C15u;

func rtgi_hash_grid_trace_radiance(f32x3 origin, f32x3 direction, f32 t_min, u32 hit_seed) -> f32x3 {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = t_min;
    ray.TMax = constants.max_distance;

    RTGIPayload payload = {};
    payload.t = RTGI_RAY_MISS_T;
    payload.instance_id = RTGI_NO_HIT;
    TraceRay(scene_tlas, RAY_FLAG_NONE, TLAS_MASK_GEOMETRY, 0, 0, 0, ray, payload);

    var radiance = f32x3(0.0);
    if (payload.instance_id == RTGI_NO_HIT) {
        radiance = miss_radiance(
            constants.atmosphere,
            origin,
            direction,
            constants.sun_direction,
            constants.ambient_color
        );
    } else {
        radiance = shade_ray_hit(payload, direction, false, hit_seed);
    }

    return clamp(com::sanitize(radiance), 0.0, com::HALF_MAX) * RTGI_RADIANCE_SCALE;
}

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

    let origin = sample_position + sample_normal * push_off;
    let t_min = push_off * RTGI_HASH_GRID_TRACE_T_MIN_RATIO;
    let hit_seed = com::lowbias32(cell_seed ^ RTGI_HASH_GRID_TRACE_HIT_SALT);

    // the cell's previous ray traced again, the gradient is how much its luminance moved
    let record = gradients[cell];
    var gradient = 0.0;
    if (record.checksum == hash_grid_keys[cell]) {
        let old_radiance = rtgi_hash_grid_trace_radiance(
            record.origin,
            com::decompress_normal_32(record.packed_dir),
            record.t_min,
            record.hit_seed
        );
        let old_y = com::rgb_to_ycocg(old_radiance).x;
        gradient = abs(old_y - record.y) / max(max(old_y, record.y), 1.0e-4);
    }

    let radiance = rtgi_hash_grid_trace_radiance(origin, direction, t_min, hit_seed);

    RTGIHashGridGradient new_record;
    new_record.origin = origin;
    new_record.packed_dir = com::compress_normal_32(direction);
    new_record.t_min = t_min;
    new_record.hit_seed = hit_seed;
    new_record.y = com::rgb_to_ycocg(radiance).x;
    new_record.checksum = hash_grid_keys[cell];
    gradients[cell] = new_record;

    RTGIHashGridTraceResult result;
    result.radiance = radiance;
    result.packed_dir = new_record.packed_dir;
    result.cell = cell;
    result.gradient = gradient;
    trace_results[trace_index] = result;
}
