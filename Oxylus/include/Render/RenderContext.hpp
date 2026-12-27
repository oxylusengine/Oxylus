#pragma once

#include <ankerl/svector.h>
#include <ankerl/unordered_dense.h>
#include <gir/types.hpp>
#include <memory>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include <vulkan/vulkan_core.h>

#include "Core/Option.hpp"
#include "Memory/SlotMap.hpp"
#include "Render/AccelerationStructure.hpp"
#include "Render/ContextCVar.hpp"
#include "Render/Fwd.hpp"
#include "Render/Utils/Samplers.hpp"

namespace gir {
class Allocator;
} // namespace gir

namespace ox {
struct AssetFile;
struct Window;
struct ShaderPipelineData;
struct RenderDevice;

enum : u32 {
  DescriptorTable_SamplerIndex = 0,
  DescriptorTable_SampledImageIndex,
  DescriptorTable_StorageImageIndex,
};

// what a shader sees at an image's bindless index
struct ImageViewInfo {
  // the image's own when Auto and Undefined
  gir::ImageViewType view_type = gir::ImageViewType::Auto;
  gir::Format format = gir::Format::Undefined;
  VkComponentMapping components = {};
  gir::Subresource range = {};
  std::string_view name = {};
};

// a copy or clear waiting for the main thread to record it. Any thread may queue one, see `queue_upload`
struct PendingUpload {
  std::variant<gir::Image, gir::Buffer> target = {};
  // how the target was last used, None when it was never written
  gir::Access last_access = gir::Access::None;
  // what the target is left at
  gir::Access rests_at = gir::Access::FragmentSampled;
  // TransferSrc, freed once the copy is submitted. Null for a clear
  gir::Buffer staging = {};
  ankerl::svector<gir::BufferImageCopy, 1> image_regions = {};
  ankerl::svector<gir::BufferCopy, 1> buffer_regions = {};
  option<gir::ClearValue> clear = nullopt;
  // the last level the copies filled, every one after it is blitted from it
  option<u32> generate_mips_from = nullopt;
};

struct RetiredImageView {
  ImageViewID id = ImageViewID::Invalid;
  // unset until the frame that may still name the view is submitted
  option<gir::SyncPoint> last_use = nullopt;
};

struct RetiredStructure {
  AccelerationStructure structure = {};
  // the same as for a view
  option<gir::SyncPoint> last_use = nullopt;
};

struct PipelineNameHash {
  using is_transparent = void;
  using is_avalanching = void;
  auto operator()(std::string_view name) const noexcept -> u64 {
    return ankerl::unordered_dense::hash<std::string_view>{}(name);
  }
};

// the device, the swapchain and everything a frame needs besides what it records. A frame is one `gir::Module`:
// `begin_frame` hands it out, whatever draws is passed it and records into it, and `end_frame` presents it. Nothing
// recorded outlives the frame
//
// main thread only, except allocating, freeing and queueing uploads, which asset jobs do
class RenderContext {
public:
  enum class Feature : u32 {
    None = 0,
    MeshShaders = 1 << 0,
    RayTracing = 1 << 1,
    RayTracingPipeline = 1 << 2,
  };

  Feature features = {};
  ContextCVar context_cvar = {};
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  u32 num_inflight_frames = 3;
  // counts the frames begun, so it also names the one recording
  u64 num_frames = 0;
  // the last frame that never ran, because its swapchain image couldn't be acquired. 0 when all of them did
  u64 last_dropped_frame = 0;
  std::string device_name = {};
  u32 device_api_version = 0;

  std::unique_ptr<gir::vulkan::VulkanContext> vulkan = {};
  // records the frame
  std::unique_ptr<gir::Context> frame_context = {};
  // records what is submitted on its own, uploads and `begin_upload`, also while a frame is recording
  std::unique_ptr<gir::Context> upload_context = {};

  gir::Swapchain swapchain = {};
  gir::Format swapchain_format = gir::Format::Undefined;
  gir::Extent2D swapchain_extent = {};

  RenderContext();
  ~RenderContext();
  RenderContext(const RenderContext&) = delete;
  auto operator=(const RenderContext&) -> RenderContext& = delete;

  auto create_context(this RenderContext& self, const Window& window, bool vulkan_validation_layers) -> void;
  auto destroy_context(this RenderContext& self) -> void;

  // submits what was queued for upload, then starts the frame. Empty when there is nothing to draw to, because the
  // window is minimized or the device failed, which is logged
  auto begin_frame(this RenderContext& self) -> option<gir::Module>;
  // the swapchain image this frame presents, once per frame
  auto acquire_next_image(this RenderContext& self, gir::Module& module) -> gir::ValueId;
  // leaves something the frame imported at `access` for the next one. It is exported as the frame ends, so whatever
  // records until then can still use it, like a second viewport drawing the same scene
  auto leave_at(this RenderContext& self, gir::ValueId value, gir::Access access) -> void;
  // presents `swapchain_image` and submits the frame
  auto end_frame(this RenderContext& self, gir::Module&& module, gir::ValueId swapchain_image) -> void;

  // a module of its own for work the CPU waits for, like a bake or a readback, also while a frame records. Empty when
  // the device failed
  auto begin_upload(this RenderContext& self) -> option<gir::Module>;
  // submits it and returns once the GPU is done, false when it failed
  auto end_upload(this RenderContext& self, gir::Module&& module) -> bool;

  auto is_reached(this const RenderContext& self, gir::SyncPoint sync_point) -> bool;
  auto wait_idle(this const RenderContext& self) -> void;

  auto set_vsync(this RenderContext& self, bool enable) -> void;
  auto is_vsync(this const RenderContext& self) -> bool;

  // buffers and images that live until freed
  auto allocator(this const RenderContext& self) -> gir::Allocator;
  // for anything `allocator` made, right after its last use. Frames in flight keep it until they are done
  auto free(this RenderContext& self, const gir::Buffer& buffer) -> void;
  auto free(this RenderContext& self, const gir::Image& image) -> void;
  auto free(this RenderContext& self, const AccelerationStructure& structure) -> void;
  auto device_address(this const RenderContext& self, const gir::Buffer& buffer) -> u64;
  // the target holds the data in every frame that ends after this. A frame recording right now sees it too, its
  // uploads are submitted ahead of it. A module of `begin_upload` only sees what was queued before it began
  auto queue_upload(this RenderContext& self, PendingUpload&& upload) -> void;
  auto flush_uploads(this RenderContext& self) -> void;

  // these need `use_ray_tracing`. The addresses in `build` don't matter for how much memory it takes
  auto acceleration_structure_sizes(
    this const RenderContext& self, const gir::vulkan::AccelerationStructureBuild& build
  ) -> VkAccelerationStructureBuildSizesInfoKHR;
  // empty when out of memory
  auto create_acceleration_structure(
    this const RenderContext& self, VkAccelerationStructureTypeKHR type, u64 size, std::string_view name
  ) -> option<AccelerationStructure>;

  // for results the CPU reads, null when out of memory
  auto create_query_pool(this const RenderContext& self, VkQueryType type, u32 count) -> VkQueryPool;
  // what the first queries wrote, which has to be done by now. False when it is gone
  auto read_query_pool(this const RenderContext& self, VkQueryPool pool, std::span<u64> results) -> bool;
  // no frame may use it anymore
  auto destroy_query_pool(this const RenderContext& self, VkQueryPool pool) -> void;

  // a view and its bindless descriptors, whose index is the id's slot
  auto create_image_view(this RenderContext& self, const gir::Image& image, const ImageViewInfo& info) -> ImageViewID;
  auto destroy_image_view(this RenderContext& self, ImageViewID id) -> void;
  auto image_view(this const RenderContext& self, ImageViewID id) -> VkImageView;
  // samplers are made once per description and kept, bindless included
  auto sampler(this RenderContext& self, const SamplerInfo& info) -> SamplerID;
  auto sampler_handle(this RenderContext& self, const SamplerInfo& info) -> gir::Sampler;
  auto set_name(this const RenderContext& self, VkObjectType type, u64 handle, std::string_view name) -> void;

  // false when the pipeline is broken. One the device has no support for is skipped, and `pipeline` finds none
  auto create_pipeline(this RenderContext& self, const ShaderPipelineData& pipeline_data) -> bool;
  auto create_pipelines(this RenderContext& self, const AssetFile& pack) -> void;
  auto pipeline(this const RenderContext& self, std::string_view name) -> gir::PipelineId;

  auto use_mesh_shaders(this const RenderContext& self) -> bool;
  auto use_ray_tracing(this const RenderContext& self) -> bool;
  auto use_ray_tracing_pipeline(this const RenderContext& self) -> bool;

private:
  std::unique_ptr<RenderDevice> render_device = {};
  bool is_swapchain_stale = true;
  bool is_vsync_active = false;

  SlotMap<VkImageView, ImageViewID> image_views = {};
  std::vector<RetiredImageView> retired_image_views = {};
  std::vector<RetiredStructure> retired_structures = {};
  mutable std::shared_mutex retired_mutex = {};

  SlotMap<VkSampler, SamplerID> samplers = {};
  std::vector<std::pair<SamplerInfo, SamplerID>> samplers_by_info = {};
  mutable std::shared_mutex sampler_mutex = {};

  std::shared_mutex descriptor_mutex = {};

  // what `leave_at` was given this frame
  ankerl::unordered_dense::map<gir::ValueId, gir::Access> frame_exports = {};

  std::vector<PendingUpload> pending_uploads = {};
  std::shared_mutex upload_mutex = {};

  ankerl::unordered_dense::map<std::string, gir::PipelineId, PipelineNameHash, std::equal_to<>> pipelines = {};

  auto create_device(this RenderContext& self, const Window& window, bool vulkan_validation_layers) -> void;
  auto create_gir(this RenderContext& self) -> void;
  auto create_bindless_set(this RenderContext& self) -> void;
  auto recreate_swapchain(this RenderContext& self) -> bool;
  auto write_descriptor(
    this RenderContext& self, u32 binding, u32 index, VkDescriptorType type, const VkDescriptorImageInfo& info
  ) -> void;
  // gives everything retired so far the point after which nothing uses it
  auto seal_retired(this RenderContext& self, gir::SyncPoint last_use) -> void;
  auto collect_retired(this RenderContext& self) -> void;
  auto destroy_structure(this const RenderContext& self, const AccelerationStructure& structure) -> void;
};

consteval auto enable_bitmask(RenderContext::Feature) -> void;
} // namespace ox
