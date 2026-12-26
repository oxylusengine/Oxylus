#pragma once

#include "Core/Types.hpp"

namespace gir {
enum class Access : u64;
enum class Error : i32;
enum class Format : u32;
enum class PipelineId : u32;
enum class ValueId : u32;
struct Buffer;
struct Extent2D;
struct Extent3D;
struct Image;
struct SyncPoint;
class Context;
class Module;
} // namespace gir

namespace gir::vulkan {
struct AccelerationStructureBuild;
class VulkanContext;
} // namespace gir::vulkan

namespace ox {
enum class ImageViewID : u64 { Invalid = ~0_u64 };
enum class SamplerID : u64 { Invalid = ~0_u64 };
class RenderContext;
struct AccelerationStructure;
struct SamplerInfo;
} // namespace ox
