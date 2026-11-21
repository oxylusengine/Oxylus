import common;
import gpu;
import ddgi;

[[vk::binding(0, 0)]] StructuredBuffer<ProbeVolume> probe_volumes;
[[vk::binding(1, 0)]] Texture2D<f32x4> ray_data;
[[vk::binding(2, 0)]] RWStructuredBuffer<ProbeState> probe_states;
[[vk::binding(3, 0)]] StructuredBuffer<u32> probe_update_list;
[[vk::binding(4, 0)]] StructuredBuffer<ProbeUpdateArgs> probe_update_args;

// x^2 / spacing.x^2 + y^2 / spacing.y^2 + z^2 / spacing.z^2 < 0.45^2, so a probe never crosses into its
// neighbour's cell and breaks the trilinear weights that assume a regular grid.
static const f32 MAX_OFFSET_RATIO = 0.45;
static const f32 MAX_OFFSET_RATIO_SQUARED = MAX_OFFSET_RATIO * MAX_OFFSET_RATIO;
static const f32 RELOCATE_MAX_STEP_RATIO = MAX_OFFSET_RATIO * 0.5;
static const f32 RELOCATE_BACKOFF_HYSTERESIS = 2.0;
static const f32 RELOCATE_BACKOFF_RATE = 0.25;
static const f32 RELOCATE_PUSH_GAIN = 4.0;
static const f32 RELOCATE_PUSH_DEAD_ZONE = 0.08;

[[shader("compute")]]
[[numthreads(64, 1, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform u32 rays_per_probe,
    uniform u32 frame_index,
    uniform f32 min_frontface_distance,
    uniform u32 relocation_enabled,
    uniform u32 distance_culling_enabled
) -> void {
    let list_index = thread_id.x;
    if (list_index >= probe_update_args[0].count) {
        return;
    }

    let entry = probe_update_list[list_index];
    let volume = probe_volumes[probe_update_entry_volume(entry)];
    let probe_row = volume.probe_offset + probe_update_entry_index(entry);
    let flags = probe_states[probe_row].flags;

    var offset = probe_states[probe_row].offset;

    var closest_backface_index = -1;
    var closest_frontface_distance = com::HALF_MAX;
    var closest_backface_distance = com::HALF_MAX;
    var closest_mesh_distance = com::HALF_MAX;
    var backface_count = 0.0f;
    var push = f32x3(0.0f);

    let cascade_scale = f32(1u << volume.cascade_index);
    let min_distance = min_frontface_distance * cascade_scale;
    let max_step = RELOCATE_MAX_STEP_RATIO * min(min(volume.spacing.x, volume.spacing.y), volume.spacing.z);

    u32 ray_data_width, ray_data_height;
    ray_data.GetDimensions(ray_data_width, ray_data_height);
    let ray_origin = ray_data_row_origin(list_index, rays_per_probe, ray_data_width);
    let rotation = probe_ray_rotation(frame_index);

    for (u32 ray_index = 0; ray_index < rays_per_probe; ray_index++) {
        var distance = ray_data.Load(u32x3(ray_origin.x + ray_index, ray_origin.y, 0)).a;
        closest_mesh_distance = min(closest_mesh_distance, abs(distance));

        if (distance < 0.0) {
            // backface
            backface_count += 1.0;
            distance = -distance;
            if (distance < closest_backface_distance) {
                closest_backface_distance = distance;
                closest_backface_index = i32(ray_index);
            }
        } else {
            // frontface
            closest_frontface_distance = min(closest_frontface_distance, distance);
            if (distance < min_distance) {
                push -= probe_ray_direction(ray_index, rays_per_probe, rotation) * (min_distance - distance);
            }
        }
    }

    var full_offset = f32x3(com::HALF_MAX);

    let backface_ratio = backface_count / f32(rays_per_probe);
    let was_inside = probe_is_inside_geometry(flags);
    let is_backface_heavy = closest_backface_index != -1 &&
                            backface_ratio > (was_inside ? PROBE_ESCAPED_BACKFACE_RATIO : PROBE_INSIDE_BACKFACE_RATIO);

    var inside_votes = probe_is_reset(flags) ? 0u : probe_inside_votes(flags);
    if (is_backface_heavy) {
        inside_votes = min(inside_votes + 1u, PROBE_INSIDE_VOTES_MAX);
    } else if (inside_votes > 0u) {
        inside_votes -= 1u;
    }

    let inside_geometry = was_inside ? inside_votes > 0u : inside_votes >= PROBE_INSIDE_VOTES_MAX;

    if (inside_geometry) {
        let closest_backface_direction = probe_ray_direction(u32(closest_backface_index), rays_per_probe, rotation);
        let escape = closest_backface_direction * (closest_backface_distance + min_distance * 0.5);
        let escape_length = length(escape);
        full_offset = offset + escape * (escape_length > max_step ? max_step / escape_length : 1.0);
    } else if (closest_frontface_distance < min_distance) {
        let net_push = push / f32(rays_per_probe) * RELOCATE_PUSH_GAIN;
        let net_push_length = length(net_push);
        if (net_push_length > min_distance * RELOCATE_PUSH_DEAD_ZONE) {
            full_offset = offset + net_push * min(1.0f, max_step / net_push_length);
        }
    } else if (closest_frontface_distance > min_distance * RELOCATE_BACKOFF_HYSTERESIS) {
        let offset_length = length(offset);
        if (offset_length > 1e-4) {
            let move_back_margin = min(closest_frontface_distance - min_distance, offset_length) *
                                   RELOCATE_BACKOFF_RATE;
            full_offset = offset - offset * (move_back_margin / offset_length);
        }
    }

    if (relocation_enabled != 0) {
        if (full_offset.x != com::HALF_MAX) {
            let normalized_offset = full_offset / volume.spacing;
            let normalized_length_squared = dot(normalized_offset, normalized_offset);
            if (normalized_length_squared > MAX_OFFSET_RATIO_SQUARED) {
                full_offset *= MAX_OFFSET_RATIO / sqrt(normalized_length_squared);
            }

            offset = full_offset;
        }
    }

    var mesh_distance_grace = 0u;
    var mesh_distant = false;
    if (distance_culling_enabled != 0) {
        let was_mesh_distant = probe_is_mesh_distant(flags);
        let mesh_distance_limit = volume.max_probe_distance * (was_mesh_distant ? 0.9 : 1.0);
        let sees_near_mesh = closest_mesh_distance < mesh_distance_limit;
        mesh_distance_grace = probe_is_reset(flags) ? 0u : probe_mesh_distance_grace(flags);
        if (sees_near_mesh) {
            mesh_distance_grace = PROBE_MESH_DISTANCE_GRACE_UPDATES;
        } else if (mesh_distance_grace > 0u) {
            mesh_distance_grace -= 1u;
        }

        mesh_distant = !sees_near_mesh && mesh_distance_grace == 0u;
    }

    let inactive = inside_geometry || mesh_distant;
    let is_reactivated = !inactive && probe_is_inactive(flags);

    ProbeState state;
    state.offset = com::sanitize(offset);
    state.flags = probe_pack_flags(
        inside_geometry,
        mesh_distant,
        probe_updates_this_frame(flags),
        probe_is_reset(flags) || is_reactivated,
        false,
        probe_is_requested(flags),
        probe_is_requested_directly(flags),
        mesh_distance_grace,
        inside_votes,
        probe_update_interval(flags)
    );

    probe_states[probe_row] = state;
}
