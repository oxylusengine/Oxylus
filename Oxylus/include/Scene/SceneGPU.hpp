#pragma once

#include "Core/Types.hpp"
#include "Render/GPU/Shared.hpp"
#include "Utils/OxMath.hpp"

namespace ox::GPU {
enum class TransformID : u64 { Invalid = ~0_u64 };

struct Transforms {
  glm::mat4 world = {};
  glm::mat4 previous_world = {};
};

constexpr static u32 HISTOGRAM_THREADS_X = 16;
constexpr static u32 HISTOGRAM_THREADS_Y = 16;
constexpr static u32 HISTOGRAM_BIN_COUNT = HISTOGRAM_THREADS_X * HISTOGRAM_THREADS_Y;

struct EyeAdaptationSettings {
  f32 min_exposure = -6.0f;
  f32 max_exposure = 18.0f;
  f32 adaptation_speed = 1.1f;
  f32 ev100_bias = 1.0f;
};

// A half's raw bits only compare correctly while it is positive: the sign bit makes every negative
// value look larger than every positive one. Flip so negatives order below positives.
constexpr auto sprite_half_sort_key(u32 bits) -> u32 { return (bits & 0x8000u) ? (~bits & 0xFFFFu) : (bits | 0x8000u); }

// y (when sorting by y) is the low priority half of the key, distance the high one
inline auto sprite_sort_key(const SpriteGPUData& sprite) -> u64 {
  const u64 distance_y = math::unpack_u32_low(sprite.flags16_distance16) & RENDER_FLAGS_2D_SORT_Y
                           ? sprite_half_sort_key(math::unpack_u32_high(sprite.material_id16_ypos16))
                           : 0u;
  const u64 distance_z = math::unpack_u32_high(sprite.flags16_distance16);
  return distance_y | (distance_z << 32u);
}

struct SpriteGreater {
  auto operator()(const SpriteGPUData& lhs, const SpriteGPUData& rhs) const -> bool {
    return sprite_sort_key(lhs) > sprite_sort_key(rhs);
  }
};

constexpr auto encode_particle_op(ParticleOpCode op, u32 dst_register, u32 write_mask) -> u32 {
  return static_cast<u32>(op) | (dst_register << 8u) | (write_mask << 12u);
}

constexpr auto encode_particle_operand(ParticleOperandKind kind, u32 payload) -> u32 {
  return (static_cast<u32>(kind) << 30u) | (payload & 0x3FFFFFFFu);
}

constexpr static u32 PARTICLE_ATTRIBUTE_REGISTERS = 5;

// The emitter program is a third bytecode program run once per emitter per frame, on the CPU, over
// the same instruction encoding. Its registers mean something else entirely.
constexpr static u32 PARTICLE_EMITTER_REG_OUTPUT = 0;  // x spawn count, y spawn rate
constexpr static u32 PARTICLE_EMITTER_REG_CONTEXT = 1; // x time, y delta time, z cycle norm, w queued pulses
constexpr static u32 PARTICLE_EMITTER_ATTRIBUTE_REGISTERS = 2;
constexpr static u32 PARTICLE_EMITTER_STATE_COUNT = 8;
} // namespace ox::GPU
