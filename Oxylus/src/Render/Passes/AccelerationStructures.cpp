#include "Render/Passes/AccelerationStructures.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <gir/gir.hpp>
#include <gir/vulkan.hpp>
#include <glm/ext/vector_uint4_sized.hpp>
#include <ranges>
#include <tuple>

#include "Animation/Fwd.hpp"
#include "Asset/AssetManager.hpp"
#include "Asset/Model.hpp"
#include "Core/App.hpp"
#include "Memory/Stack.hpp"
#include "Render/GPU/Shared.hpp"
#include "Render/Passes/CullGeometry.hpp"
#include "Render/Passes/Skinning.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Scene/Scene.hpp"

namespace ox {
// half floats or snorms
constexpr static auto VERTEX_STRIDE = sizeof(glm::u16vec4);
// the most any device asks of where the scratch memory of a build starts
constexpr static auto SCRATCH_ALIGNMENT = 256_u64;
// how many triangles are built at once at most, as every one of them takes some memory until all are done
constexpr static auto MAX_BATCH_SIZE = 2'000'000_u64;
// built once and traced for as long as the mesh is around, so they are worth making small
constexpr static auto MESH_STRUCTURE_FLAGS = VkBuildAccelerationStructureFlagsKHR{
  VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR
};
constexpr static auto SKINNED_STRUCTURE_FLAGS = VkBuildAccelerationStructureFlagsKHR{
  VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR
};
// every ray goes through it, which is why it isn't built the fast way either
constexpr static auto SCENE_STRUCTURE_FLAGS = VkBuildAccelerationStructureFlagsKHR{
  VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR
};

struct MeshStructureBuild {
  MeshTriangles triangles = {};
  // what they are in
  gir::Buffer buffer = {};
  // where the structure goes
  AccelerationStructure* structure = nullptr;
};

static auto to_vk(const AccelerationStructure& structure) -> VkAccelerationStructureKHR {
  return gir::vulkan::from_handle<VkAccelerationStructureKHR>(structure.handle.handle);
}

static auto to_build(const MeshTriangles& triangles, VkBuildAccelerationStructureFlagsKHR flags)
  -> gir::vulkan::AccelerationStructureBuild {
  auto geometry = VkAccelerationStructureGeometryKHR{};
  geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
  geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
  geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
  auto& data = geometry.geometry.triangles;
  data = {};
  data.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
  data.vertexFormat = triangles.transform != 0 ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
  data.vertexData.deviceAddress = triangles.vertices;
  data.vertexStride = VERTEX_STRIDE;
  data.maxVertex = triangles.vertex_count - 1;
  data.indexType = VK_INDEX_TYPE_UINT32;
  data.indexData.deviceAddress = triangles.indices;
  data.transformData.deviceAddress = triangles.transform;

  auto build = gir::vulkan::AccelerationStructureBuild{};
  build.info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
  build.info.flags = flags;
  build.info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  build.geometries = {geometry};
  build.ranges = {VkAccelerationStructureBuildRangeInfoKHR{triangles.index_count / 3, 0, 0, 0}};

  return build;
}

static auto to_scene_build(u32 instance_count) -> gir::vulkan::AccelerationStructureBuild {
  auto geometry = VkAccelerationStructureGeometryKHR{};
  geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
  geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
  geometry.geometry.instances = {};
  geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;

  auto build = gir::vulkan::AccelerationStructureBuild{};
  build.info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
  build.info.flags = SCENE_STRUCTURE_FLAGS;
  build.info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
  build.geometries = {geometry};
  build.ranges = {VkAccelerationStructureBuildRangeInfoKHR{instance_count, 0, 0, 0}};

  return build;
}

// the scratch memory of a build that starts `offset` bytes into `scratch`
static auto to_scratch_address(gir::Module& module, const ScratchBuffer& scratch, u32 build_index, u64 offset)
  -> gir::AccelerationStructureAddress {
  return {
    .build_index = build_index,
    .kind = gir::AccelerationStructureAddressKind::Scratch,
    .buffer = module.import_buffer(scratch.buffer, gir::Access::AccelerationStructureBuildRW),
    .offset = scratch.offset + offset,
  };
}

auto ScratchBuffer::create(this ScratchBuffer& self, u64 needed_size) -> bool {
  ZoneScoped;

  if (needed_size <= self.size) {
    return true;
  }

  auto& render_context = App::get_rendercontext();
  const auto grown_size = std::max(needed_size, self.size * 2);
  const auto grown = render_context.allocator().allocate_buffer({
    .size = grown_size + SCRATCH_ALIGNMENT,
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "structure scratch",
  });
  if (!grown) {
    return false;
  }

  render_context.free(self.buffer);
  const auto address = render_context.device_address(*grown);
  self = {.buffer = *grown, .offset = ox::align_up(address, SCRATCH_ALIGNMENT) - address, .size = grown_size};
  return true;
}

auto ScratchBuffer::destroy(this ScratchBuffer& self) -> void {
  App::get_rendercontext().free(self.buffer);
  self = {};
}

auto TriangleBudget::take(this TriangleBudget& self, u64 count) -> bool {
  if (self.limit != 0 && self.spent != 0 && self.spent + count > self.limit) {
    return false;
  }

  self.spent += count;
  return true;
}

auto MeshTriangles::is_empty(this const MeshTriangles& self) -> bool {
  return self.vertices == 0 || self.indices == 0 || self.vertex_count == 0 || self.index_count < 3;
}

// replaces what turned out to need less memory than it has. The ones that can't be stay the way they are
static auto compact_structures(
  RenderContext& render_context, std::span<AccelerationStructure> structures, std::span<const u64> sizes
) -> void {
  ZoneScoped;

  auto module = render_context.begin_upload();
  if (!module) {
    return;
  }

  auto compacted = std::vector<AccelerationStructure>(structures.size());
  for (auto index = 0_sz; index < structures.size(); index++) {
    const auto& structure = structures[index];
    if (sizes[index] == 0 || sizes[index] >= structure.buffer.size) {
      continue;
    }

    const auto created = render_context.create_acceleration_structure(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      sizes[index],
      "mesh structure"
    );
    if (!created) {
      continue;
    }

    compacted[index] = *created;
    const auto source = module->import_buffer(structure.buffer, gir::Access::MemoryRead);
    const auto target = module->import_buffer(created->buffer, gir::Access::None);
    module->copy_acceleration_structure(source, target, structure.handle, created->handle)
      .export_to(target, gir::Access::MemoryRead);
  }

  const auto is_copied = render_context.end_upload(std::move(*module));
  for (auto index = 0_sz; index < structures.size(); index++) {
    if (is_copied && !compacted[index].is_null()) {
      std::swap(structures[index], compacted[index]);
    }

    render_context.free(compacted[index]);
  }
}

// makes the structures of meshes that never change and waits for them. False when it can't, and then all of them are
// still null
static auto build_mesh_structures(RenderContext& render_context, std::span<const MeshStructureBuild> builds) -> bool {
  ZoneScoped;

  if (builds.empty()) {
    return true;
  }

  const auto count = static_cast<u32>(builds.size());
  auto structures = std::vector<AccelerationStructure>(count);
  auto vulkan_builds = std::vector<gir::vulkan::AccelerationStructureBuild>();
  auto scratch_offsets = std::vector<u64>(count);
  auto scratch_size = 0_u64;
  auto is_allocated = true;
  for (auto index = 0_u32; index < count; index++) {
    auto& build = vulkan_builds.emplace_back(to_build(builds[index].triangles, MESH_STRUCTURE_FLAGS));
    const auto sizes = render_context.acceleration_structure_sizes(build);
    const auto created = render_context.create_acceleration_structure(
      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      sizes.accelerationStructureSize,
      "mesh structure"
    );
    if (!created) {
      is_allocated = false;
      break;
    }

    structures[index] = *created;
    build.info.dstAccelerationStructure = to_vk(*created);
    scratch_offsets[index] = scratch_size;
    scratch_size += ox::align_up(sizes.buildScratchSize, SCRATCH_ALIGNMENT);
  }
  auto scratch = ScratchBuffer{};
  is_allocated = is_allocated && scratch.create(scratch_size);

  const auto queries = render_context.create_query_pool(VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, count);
  auto is_built = false;
  auto module = is_allocated && queries != VK_NULL_HANDLE ? render_context.begin_upload() : nullopt;
  if (module) {
    auto addresses = std::vector<gir::AccelerationStructureAddress>();
    auto resources = std::vector<gir::ResourceAccess>();
    for (auto index = 0_u32; index < count; index++) {
      addresses.push_back(to_scratch_address(*module, scratch, index, scratch_offsets[index]));
      const auto structure = module->import_buffer(structures[index].buffer, gir::Access::None);
      const auto mesh = module->import_buffer(builds[index].buffer, gir::Access::MemoryRead);
      resources.push_back({structure, gir::Access::AccelerationStructureBuildWrite});
      resources.push_back({mesh, gir::Access::AccelerationStructureBuildRead});
    }
    gir::vulkan::build_acceleration_structures(*module, vulkan_builds, addresses, resources);

    const auto pool = module->import_query_pool(
      gir::vulkan::query_pool(queries, gir::QueryType::AccelerationStructureCompactedSize, count)
    );
    for (auto index = 0_u32; index < count; index++) {
      const auto structure = resources[index * 2].resource;
      module->write_acceleration_structure_properties(structure, structures[index].handle, pool, index)
        .export_to(structure, gir::Access::MemoryRead);
    }
    is_built = render_context.end_upload(std::move(*module));
  }
  scratch.destroy();

  if (is_built) {
    auto sizes = std::vector<u64>(count);
    if (render_context.read_query_pool(queries, sizes)) {
      compact_structures(render_context, structures, sizes);
    }
  }
  if (queries != VK_NULL_HANDLE) {
    render_context.destroy_query_pool(queries);
  }

  for (auto index = 0_u32; index < count; index++) {
    if (is_built) {
      *builds[index].structure = structures[index];
    } else {
      render_context.free(structures[index]);
    }
  }

  return is_built;
}

auto find_mesh_structures(const Scene& scene, TriangleBudget budget) -> option<std::vector<u64>> {
  ZoneScoped;

  auto& asset_man = App::mod<AssetManager>();
  auto& render_context = App::get_rendercontext();
  const auto& sources = scene.gpu_mesh_sources;
  auto structures = std::vector<const AccelerationStructure*>(sources.size());
  auto builds = std::vector<MeshStructureBuild>();
  auto batch_size = 0_u64;
  auto model_id = ModelID::Invalid;
  auto model = AssetView<Model>();
  for (const auto& [structure, source] : std::views::zip(structures, sources)) {
    if (source.model_id != model_id) {
      model = asset_man.get_model(source.model_id);
      model_id = source.model_id;
    }

    const auto mesh_index = source.mesh_node_index;
    if (!model || mesh_index >= model->mesh_structures.size() || !model->is_mesh_ready(mesh_index)) {
      continue;
    }

    auto& found = model->mesh_structures[mesh_index];
    structure = &found;
    const auto& mesh = model->gpu_meshes[mesh_index];
    const auto& indices = model->lod0_index_ranges[mesh_index];
    const auto triangles = MeshTriangles{
      .vertices = mesh.vertex_positions,
      .transform = model->blas_transforms[mesh_index],
      .indices = indices.device_address,
      .vertex_count = mesh.vertex_count,
      .index_count = indices.count,
    };
    const auto triangle_count = u64{triangles.index_count / 3};
    if (!found.is_null() || triangles.is_empty() || !budget.take(triangle_count)) {
      continue;
    }

    if (!builds.empty() && batch_size + triangle_count > MAX_BATCH_SIZE) {
      if (!build_mesh_structures(render_context, builds)) {
        return nullopt;
      }

      builds.clear();
      batch_size = 0;
    }
    builds.push_back({.triangles = triangles, .buffer = model->gpu_mesh_buffers[mesh_index], .structure = &found});
    batch_size += triangle_count;
  }
  if (!build_mesh_structures(render_context, builds)) {
    return nullopt;
  }

  auto addresses = std::vector<u64>(sources.size());
  std::ranges::transform(structures, addresses.begin(), [](const AccelerationStructure* structure) -> u64 {
    return structure != nullptr ? structure->device_address : 0_u64;
  });
  return addresses;
}

auto SkinnedStructures::update(
  this SkinnedStructures& self,
  std::span<const SkinnedMeshInstance> instances,
  const Skinning& skinning,
  TriangleBudget budget,
  u32 max_refits
) -> bool {
  ZoneScoped;
  memory::ScopedStack stack;

  auto& render_context = App::get_rendercontext();
  // what a dropped frame did never happened
  const auto is_dropped = self.built_frame != 0 && render_context.last_dropped_frame >= self.built_frame;
  self.builds.clear();
  self.slots.clear();
  for (auto& [slot, entry] : self.entries) {
    entry.is_in_scene = false;
    entry.is_built &= !is_dropped;
  }

  auto is_allocated = true;
  const auto vertices = render_context.device_address(skinning.vertices);
  // the ones that move this frame, in the order of the instances
  auto job = skinning.jobs.begin();
  for (const auto& instance : instances) {
    self.slots.push_back(instance.mesh_instance_slot);
    const auto is_moving = job != skinning.jobs.end() && job->mesh_instance_index == instance.gpu_instance_index;
    if (is_moving) {
      ++job;
    }

    const auto triangles = MeshTriangles{
      .vertices = skinning.vertex_count != 0 ? vertices + instance.vertex_offset * VERTEX_STRIDE : 0_u64,
      .indices = instance.index_address,
      .vertex_count = instance.vertex_count,
      .index_count = instance.index_count,
    };
    // without a skeleton it has no vertices of its own either
    if (instance.bone_count == 0 || triangles.is_empty()) {
      continue;
    }

    auto& entry = self.entries[instance.mesh_instance_slot];
    // only where the vertices are may change
    const auto is_same_mesh = entry.triangles.indices == triangles.indices &&
                              entry.triangles.vertex_count == triangles.vertex_count &&
                              entry.triangles.index_count == triangles.index_count;
    if (entry.structure.is_null() || !is_same_mesh) {
      render_context.free(entry.structure);
      entry = {};
      const auto sizes = render_context.acceleration_structure_sizes(to_build(triangles, SKINNED_STRUCTURE_FLAGS));
      const auto created = render_context.create_acceleration_structure(
        VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        sizes.accelerationStructureSize,
        "skinned structure"
      );
      if (!created) {
        is_allocated = false;
        continue;
      }

      entry.structure = *created;
      entry.build_scratch_size = sizes.buildScratchSize;
      entry.refit_scratch_size = sizes.updateScratchSize;
    }

    entry.triangles = triangles;
    entry.is_outdated |= is_moving;
    entry.is_in_scene = true;
  }

  std::erase_if(self.entries, [&render_context](const auto& slot_entry) -> bool {
    if (slot_entry.second.is_in_scene) {
      return false;
    }

    render_context.free(slot_entry.second.structure);
    return true;
  });

  const auto worn = stack.alloc<u32>(self.entries.size());
  auto worn_count = 0_sz;
  for (const auto& [slot, entry] : self.entries) {
    if (!entry.is_built || entry.refit_count >= max_refits) {
      worn[worn_count++] = slot;
    } else if (entry.is_outdated) {
      self.builds.push_back({.slot = slot, .is_refit = true});
    }
  }

  // the ones without any go first, the smallest ahead so most of them show up soon. Then the ones that fit the worst
  std::ranges::sort(worn.first(worn_count), {}, [&self](u32 slot) -> std::tuple<bool, i64, u32> {
    const auto& entry = self.entries.at(slot);
    const auto order = entry.is_built ? -static_cast<i64>(entry.refit_count) : i64{entry.triangles.index_count};
    return {entry.is_built, order, slot};
  });
  for (const auto slot : worn.first(worn_count)) {
    const auto& entry = self.entries.at(slot);
    if (budget.take(entry.triangles.index_count / 3)) {
      self.builds.push_back({.slot = slot, .is_refit = false});
    } else if (entry.is_built && entry.is_outdated) {
      self.builds.push_back({.slot = slot, .is_refit = true});
    }
  }

  auto scratch_size = 0_u64;
  for (auto& [slot, is_refit, scratch_offset] : self.builds) {
    const auto& entry = self.entries.at(slot);
    scratch_offset = scratch_size;
    scratch_size += ox::align_up(is_refit ? entry.refit_scratch_size : entry.build_scratch_size, SCRATCH_ALIGNMENT);
  }

  return is_allocated && self.scratch.create(scratch_size);
}

auto SkinnedStructures::destroy(this SkinnedStructures& self) -> void {
  auto& render_context = App::get_rendercontext();
  for (const auto& [slot, entry] : self.entries) {
    render_context.free(entry.structure);
  }
  self.scratch.destroy();
  self = {};
}

auto SceneStructure::create(this SceneStructure& self, u32 instance_count) -> bool {
  ZoneScoped;

  if (!self.structure.is_null() && instance_count <= self.max_instance_count) {
    return true;
  }

  auto& render_context = App::get_rendercontext();
  const auto max_instance_count = std::bit_ceil(instance_count);
  const auto sizes = render_context.acceleration_structure_sizes(to_scene_build(max_instance_count));
  if (!self.scratch.create(sizes.buildScratchSize)) {
    return false;
  }

  const auto created = render_context.create_acceleration_structure(
    VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    sizes.accelerationStructureSize,
    "scene structure"
  );
  if (!created) {
    return false;
  }

  render_context.free(self.structure);
  self.structure = *created;
  self.max_instance_count = max_instance_count;
  return true;
}

auto SceneStructure::destroy(this SceneStructure& self) -> void {
  App::get_rendercontext().free(self.structure);
  self.scratch.destroy();
  self = {};
}

auto TracedScene::to_accesses(this const TracedScene& self, gir::Access access)
  -> ankerl::svector<gir::ResourceAccess, 16> {
  auto accesses = ankerl::svector<gir::ResourceAccess, 16>{};
  accesses.push_back({self.buffer, access});
  for (const auto buffer : self.skinned_buffers) {
    accesses.push_back({buffer, access});
  }

  return accesses;
}

static auto build_skinned_structures(gir::Module& module, SkinnedStructures& skinned, gir::ValueId vertices) -> void {
  ZoneScoped;

  auto builds = std::vector<gir::vulkan::AccelerationStructureBuild>();
  auto addresses = std::vector<gir::AccelerationStructureAddress>();
  auto resources = std::vector<gir::ResourceAccess>();
  resources.push_back({vertices, gir::Access::AccelerationStructureBuildRead});
  for (const auto& [slot, is_refit, scratch_offset] : skinned.builds) {
    auto& entry = skinned.entries.at(slot);
    addresses.push_back(to_scratch_address(module, skinned.scratch, static_cast<u32>(builds.size()), scratch_offset));
    auto& build = builds.emplace_back(to_build(entry.triangles, SKINNED_STRUCTURE_FLAGS));
    build.info.dstAccelerationStructure = to_vk(entry.structure);
    if (is_refit) {
      build.info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
      build.info.srcAccelerationStructure = to_vk(entry.structure);
    }
    resources.push_back({
      module.import_buffer(
        entry.structure.buffer,
        gir::Access::AccelerationStructureBuildRW | gir::Access::ComputeAccelerationStructureRead
      ),
      is_refit ? gir::Access::AccelerationStructureBuildRW : gir::Access::AccelerationStructureBuildWrite,
    });

    entry.refit_count = is_refit ? entry.refit_count + 1 : 0;
    entry.is_built = true;
    entry.is_outdated = false;
  }

  gir::vulkan::build_acceleration_structures(module, builds, addresses, resources);
}

auto build_scene_structure(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneStructure& structure,
  SkinnedStructures& skinned,
  const SceneValues& scene,
  std::span<const u64> mesh_structures
) -> TracedScene {
  ZoneScoped;
  memory::ScopedStack stack;

  if (!skinned.builds.empty()) {
    build_skinned_structures(module, skinned, scene.skinned_vertices);
    skinned.builds.clear();
    skinned.built_frame = render_context.num_frames;
  }

  auto traced = TracedScene{
    .structure = structure.structure.handle,
    .buffer = module.import_buffer(
      structure.structure.buffer,
      gir::Access::AccelerationStructureBuildRW | gir::Access::ComputeAccelerationStructureRead
    ),
  };
  const auto skinned_structures = stack.alloc<u64>(skinned.slots.size());
  for (auto index = 0_sz; index < skinned.slots.size(); index++) {
    const auto found = skinned.entries.find(skinned.slots[index]);
    const auto is_built = found != skinned.entries.end() && found->second.is_built;
    skinned_structures[index] = is_built ? found->second.structure.device_address : 0_u64;
    if (is_built) {
      traced.skinned_buffers.push_back(module.import_buffer(
        found->second.structure.buffer,
        gir::Access::AccelerationStructureBuildRW | gir::Access::ComputeAccelerationStructureRead
      ));
    }
  }

  const auto mesh_addresses = uploaded_buffer(module, mesh_structures, "mesh structure addresses");
  const auto skinned_addresses = uploaded_buffer<u64>(module, skinned_structures, "skinned structure addresses");
  const auto instances = module.transient_buffer({
    .size = scene.mesh_instance_count * sizeof(GPU::AccelerationStructureInstance),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "structure instances",
  });
  module //
    .begin_compute(
      {{scene.mesh_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {mesh_addresses, gir::Access::ComputeRead},
       {instances, gir::Access::ComputeWrite},
       {skinned_addresses, gir::Access::ComputeRead},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("write structure instances")
    .bind_compute_pipeline(render_context.pipeline("tlas_write_instances"))
    .bind_buffer(0, 0, scene.mesh_instances)
    .bind_buffer(0, 1, scene.transforms)
    .bind_buffer(0, 2, mesh_addresses)
    .bind_buffer(0, 3, instances)
    .bind_buffer(0, 4, skinned_addresses)
    .bind_buffer(0, 5, scene.materials)
    .push_constants(PushConstants(scene.mesh_instance_count, static_cast<u32>(skinned.slots.size())))
    .dispatch_invocations(scene.mesh_instance_count)
    .end_compute();

  auto build = to_scene_build(scene.mesh_instance_count);
  build.info.dstAccelerationStructure = to_vk(structure.structure);
  const auto addresses = std::array{
    gir::AccelerationStructureAddress{
      .kind = gir::AccelerationStructureAddressKind::Instances,
      .buffer = instances,
    },
    to_scratch_address(module, structure.scratch, 0, 0),
  };
  // the ones it points at have to be done by then
  auto resources = traced.to_accesses(gir::Access::AccelerationStructureBuildRead);
  resources.front().access = gir::Access::AccelerationStructureBuildWrite;
  gir::vulkan::build_acceleration_structures(module, {&build, 1}, addresses, resources);

  return traced;
}
} // namespace ox
