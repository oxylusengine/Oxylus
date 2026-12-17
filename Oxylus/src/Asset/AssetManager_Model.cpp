#include <atomic>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/quaternion.hpp>
#include <memory>
#include <ranges>
#include <vir/Allocator.hpp>
#include <vir/Module.hpp>
#include <vir/Resource.hpp>

#include "Animation/AnimationClip.hpp"
#include "Animation/Skeleton.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Render/AccelerationStructure.hpp"
#include "Render/RenderContext.hpp"
#include "Render/UploadBatch.hpp"

namespace ox {
// meshes are read through device addresses from any stage, so they rest at a read every stage covers
constexpr static auto MESH_BUFFER_ACCESS = vir::Access::MemoryRead;

struct UploadedMesh {
  GPU::Mesh gpu_mesh = {};
  std::array<GPU::MeshLOD, GPU::Mesh::MAX_LODS> lods = {};
  BufferID buffer = BufferID::Invalid;
  u64 blas_transform = 0;
};

// the bytes of a mesh's blob: what its vector holds, or for a mesh that only has chunk refs what they expand to
static auto mesh_blob_size(const ModelData::Mesh& mesh) -> u64 {
  return mesh.blob.empty() ? mesh.blob_chunk.size + mesh.lod0_indices_chunk.size : mesh.blob.size();
}

// `is_host_visible` puts the mesh in memory the CPU writes straight into: nothing is staged, copied or
// submitted, which is what a small mesh made at runtime wants. The GPU may read it slower than device
// memory, so it is not for meshes of any size.
// A mesh with chunk refs and no blob is decoded from `reader` here, so only the meshes being uploaded at this moment
// sit decompressed in memory. It goes through a buffer of its own rather than straight into the staging allocation:
// staging is write combined memory, and zstd reads its own output back for matches when it decodes a whole chunk at
// once
auto upload_mesh(
  RenderContext& render_context,
  const ModelData::Mesh& mesh,
  const AssetPackReader* reader,
  UploadBatch* batch,
  bool is_host_visible = false
) -> UploadedMesh {
  ZoneScoped;

  auto result = UploadedMesh();
  const auto blob_size = mesh_blob_size(mesh);
  if (mesh.lod_count == 0 || blob_size == 0) {
    return result;
  }

  auto decoded = std::unique_ptr<u8[]>();
  auto blob = std::span<const u8>(mesh.blob);
  if (mesh.blob.empty()) {
    if (!reader) {
      OX_LOG_ERROR("Mesh '{}' has no data and no pack to read it from.", mesh.name);
      return result;
    }

    decoded = std::make_unique_for_overwrite<u8[]>(blob_size);
    const auto bytes = std::span(decoded.get(), blob_size);
    if (const auto read = reader->read_mesh_blob(mesh, bytes); !read) {
      OX_LOG_ERROR("Failed to read mesh '{}': {}", mesh.name, read.error());
      return result;
    }

    blob = bytes;
  }

  auto usage = VkBufferUsageFlags{
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
  };
  if (render_context.features & RenderContext::Feature::RayTracing) {
    usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  }

  const auto buffer_id = render_context.allocate_buffer({
    .size = blob.size(),
    .usage = usage,
    .location = is_host_visible ? vir::MemoryLocation::CpuToGpu : vir::MemoryLocation::GpuOnly,
    .alignment = 16,
    .name = "mesh",
  });
  if (!buffer_id) {
    OX_LOG_ERROR("Failed to allocate a mesh buffer ({}).", std::to_underlying(buffer_id.error()));
    return result;
  }

  const auto gpu_buffer = render_context.buffer(*buffer_id);
  const auto gpu_mesh_bda = gpu_buffer.device_address;

  auto& gpu_mesh = result.gpu_mesh;
  gpu_mesh.vertex_count = mesh.vertex_count;
  gpu_mesh.lod_count = mesh.lod_count;
  gpu_mesh.bounds.aabb_center = glm::make_vec3(mesh.bounds_center.data());
  gpu_mesh.bounds.aabb_extent = glm::make_vec3(mesh.bounds_extent.data());
  gpu_mesh.vertex_positions = gpu_mesh_bda + mesh.vertex_positions_offset;
  if (mesh.blas_transform_offset != 0) {
    result.blas_transform = gpu_mesh_bda + mesh.blas_transform_offset;
  }

  gpu_mesh.vertex_normals = gpu_mesh_bda + mesh.vertex_normals_offset;
  if (mesh.has_texture_coords) {
    gpu_mesh.texture_coords = gpu_mesh_bda + mesh.texture_coords_offset;
  }
  if (mesh.has_skin) {
    gpu_mesh.skin_joint_indices = gpu_mesh_bda + mesh.skin_joint_indices_offset;
    gpu_mesh.skin_weights = gpu_mesh_bda + mesh.skin_weights_offset;
  }
  gpu_mesh.lods = gpu_mesh_bda + mesh.lod_metadata_offset;

  result.lods = mesh.lods;
  for (auto lod_index = 0_u32; lod_index < gpu_mesh.lod_count; lod_index++) {
    auto& lod = result.lods[lod_index];
    // only LOD0 stores an index list
    if (lod.indices_count != 0) {
      lod.indices += gpu_mesh_bda;
    }

    lod.meshlets += gpu_mesh_bda;
    lod.meshlet_bounds += gpu_mesh_bda;
    lod.local_triangle_indices += gpu_mesh_bda;
    lod.indirect_vertex_indices += gpu_mesh_bda;
  }

  // the compiler reserves the LOD table at the blob tail but leaves it zeroed: every offset in it
  // only becomes an address once there is a buffer to add
  const auto lod_table = std::span{
    reinterpret_cast<const u8*>(result.lods.data()),
    gpu_mesh.lod_count * sizeof(GPU::MeshLOD)
  };

  if (is_host_visible) {
    const auto is_written = gpu_buffer.write_bytes(0, blob) &&
                            gpu_buffer.write_bytes(mesh.lod_metadata_offset, lod_table) &&
                            render_context.persistent->flush_buffer(gpu_buffer);
    if (!is_written) {
      OX_LOG_ERROR("Failed to write a host visible mesh buffer.");
      render_context.destroy_buffer(*buffer_id);
      return result;
    }

    result.buffer = *buffer_id;
    return result;
  }

  auto staging = render_context.allocate_staging(blob);
  if (!staging) {
    OX_LOG_ERROR("Failed to allocate mesh staging ({}).", std::to_underlying(staging.error()));
    render_context.destroy_buffer(*buffer_id);
    return result;
  }

  const auto is_patched = staging->write_bytes(mesh.lod_metadata_offset, lod_table) &&
                          render_context.persistent->flush_buffer(*staging, mesh.lod_metadata_offset, lod_table.size());
  if (!is_patched) {
    OX_LOG_ERROR("Failed to write the mesh LOD table.");
    render_context.persistent->deallocate_buffer(*staging);
    render_context.destroy_buffer(*buffer_id);
    return result;
  }

  // the staging allocation holds the bytes now
  decoded.reset();

  auto module = vir::Module{};
  const auto uploaded = module.copy_buffer(
    module.import_buffer(*staging, vir::Access::HostWrite),
    module.import_buffer(gpu_buffer, vir::Access::None)
  );
  module.export_to(uploaded, MESH_BUFFER_ACCESS);
  if (const auto submitted = render_context.submit_upload(std::move(module), {*staging}, batch); !submitted) {
    OX_LOG_ERROR("Failed to upload a mesh ({}).", std::to_underlying(submitted.error()));
    render_context.destroy_buffer(*buffer_id);
    return result;
  }

  result.buffer = *buffer_id;

  return result;
}

auto AssetManager::resolve_mesh_blas(
  RenderContext& render_context, const Model& model, const usize mesh_index, StaticBLASBudget* budget
) -> u64 {
  ZoneScoped;

  if (mesh_index >= model.mesh_blases.size()) {
    return 0;
  }

  // two scenes rendering from different threads can both find the slot empty, so the loser of the
  // exchange below throws its copy away
  auto blas = std::atomic_ref(model.mesh_blases[mesh_index]);
  const auto is_unbuilt = blas.load(std::memory_order_acquire) == AccelerationStructureID::Invalid;
  // published models may mark a mesh ready without any GPU side at all
  const auto has_gpu_mesh = mesh_index < model.gpu_mesh_buffers.size() && mesh_index < model.gpu_meshes.size() &&
                            mesh_index < model.lod0_index_ranges.size() && model.is_mesh_ready(mesh_index) &&
                            model.gpu_mesh_buffers[mesh_index] != BufferID::Invalid;
  if (budget && is_unbuilt && has_gpu_mesh) {
    const auto& gpu_mesh = model.gpu_meshes[mesh_index];
    const auto& lod0_indices = model.lod0_index_ranges[mesh_index];
    // a static mesh's positions are snorm16 and its transform brings them back to mesh space, a skinned mesh's bind
    // pose is half floats
    const auto blas_transform = mesh_index < model.blas_transforms.size() ? model.blas_transforms[mesh_index] : 0_u64;
    const auto triangles = lod0_indices.count / 3;
    if (gpu_mesh.vertex_count != 0 && triangles != 0 && budget->admits(triangles)) {
      budget->spent += triangles;
      const auto built = build_mesh_blas(
        render_context,
        model.gpu_mesh_buffers[mesh_index],
        MESH_BUFFER_ACCESS,
        BLASBuildInfo{
          .vertex_positions = gpu_mesh.vertex_positions,
          .vertex_format = blas_transform != 0 ? vir::Format::RGBA16Snorm : vir::Format::RGBA16Sfloat,
          .transform = blas_transform,
          .indices = lod0_indices.device_address,
          .vertex_count = gpu_mesh.vertex_count,
          .index_count = lod0_indices.count,
        }
      );
      auto expected = AccelerationStructureID::Invalid;
      if (
        built != AccelerationStructureID::Invalid &&
        !blas.compare_exchange_strong(expected, built, std::memory_order_acq_rel)
      ) {
        render_context.destroy_acceleration_structure(built);
      }
    }
  }

  return render_context.acceleration_structure(blas.load(std::memory_order_acquire)).device_address;
}

auto to_collision_mesh(const ModelData::Mesh& mesh) -> Model::CollisionMesh {
  ZoneScoped;

  auto collision = Model::CollisionMesh{};
  collision.positions.reserve(mesh.collision_positions.size() / 3);
  for (auto i = 0_sz; i + 2 < mesh.collision_positions.size(); i += 3) {
    collision.positions
      .emplace_back(mesh.collision_positions[i], mesh.collision_positions[i + 1], mesh.collision_positions[i + 2]);
  }

  // the LOD0 index list lives in the blob, and `lods` still holds an offset into it before upload
  const auto& lod0 = mesh.lods[0];
  const auto index_bytes = static_cast<usize>(lod0.indices_count) * sizeof(u32);
  if (mesh.lod_count != 0 && lod0.indices_count != 0 && lod0.indices + index_bytes <= mesh.blob.size()) {
    collision.indices.resize(lod0.indices_count);
    std::memcpy(collision.indices.data(), mesh.blob.data() + lod0.indices, index_bytes);
  }

  return collision;
}

auto AssetManager::load_model(
  this AssetManager& self,
  ModelData&& model_data,
  const std::filesystem::path& model_path,
  bool async,
  std::shared_ptr<AssetPackReader> reader
) -> ModelID {
  ZoneScoped;

  auto& job_man = App::get_job_manager();
  auto& render_context = App::get_rendercontext();

  // the mesh jobs outlive this call when `async`, so the source has to be owned by them
  auto data = std::make_shared<const ModelData>(std::move(model_data));

  // a model this small is written faster than a job wakes up or a copy is submitted, so a blocking load
  // of one runs here and its meshes go to host visible memory
  constexpr static auto INLINE_UPLOAD_BYTES = 256_sz * 1024_sz;
  auto blob_bytes = 0_sz;
  for (const auto& mesh : data->meshes) {
    blob_bytes += mesh_blob_size(mesh);
  }
  const auto is_inline = !async && data->textures.empty() && blob_bytes <= INLINE_UPLOAD_BYTES;

  const auto use_jobs = job_man.get_thread_count() > 1 && !is_inline;
  auto dispatch = [&job_man, use_jobs](const Arc<Barrier>& barrier, auto&& work) {
    if (!use_jobs) {
      work();
      return;
    }

    auto job = Job::create(std::forward<decltype(work)>(work));
    job->signal(barrier);
    job_man.submit(std::move(job));
  };

  auto textures = std::vector<UUID>();
  textures.reserve(data->textures.size());
  for (const auto& texture : data->textures) {
    textures.push_back(texture.uuid.unpack());
  }

  auto texture_barrier = Barrier::create();
  auto texture_batch = UploadBatch::create();
  for (const auto& [texture, texture_uuid] : std::views::zip(data->textures, textures)) {
    if (!texture_uuid) {
      continue;
    }

    dispatch(texture_barrier, [&asset_man = self, texture_uuid, is_srgb = texture.is_srgb, texture_batch]() {
      asset_man.load_asset(texture_uuid, TextureLoadInfo{.is_srgb = is_srgb, .batch = texture_batch.get()}, false);
    });
  }

  texture_barrier->wait(job_man);
  // One fence wait and one vkUpdateDescriptorSets for every texture in the model. Has to happen
  // before the materials below reach the GPU, since they index the slots written here.
  texture_batch->flush(render_context);

  auto materials = std::vector<UUID>();
  materials.reserve(data->materials.size());
  for (const auto& material : data->materials) {
    auto material_uuid = material.uuid.unpack();
    materials.push_back(material_uuid);
    if (!material_uuid) {
      continue;
    }

    self.load_asset(material_uuid, to_material(material, textures), false);
  }

  auto model = Model{};
  model.textures = std::move(textures);
  model.materials = std::move(materials);
  model.default_scene_index = data->default_scene_index;
  model.legacy_mesh_indices = data->legacy_mesh_indices;
  model.max_bone_influence_radius = data->skeleton.max_bone_influence_radius;

  // the skeleton and the clips have no file of their own: the model pack is where they live, so
  // publishing them here is the only way they ever enter the registry
  if (!data->skeleton.bone_names.empty()) {
    const auto skeleton_uuid = data->skeleton.uuid.unpack();
    if (skeleton_uuid) {
      model.skeleton_uuid = skeleton_uuid;
      self.register_asset(skeleton_uuid, AssetType::Skeleton, model_path);
      self.publish_skeleton(skeleton_uuid, to_skeleton(data->skeleton));

      for (const auto& animation : data->animations) {
        const auto animation_uuid = animation.uuid.unpack();
        if (!animation_uuid || animation.frame_count == 0) {
          continue;
        }

        self.register_asset(animation_uuid, AssetType::Animation, model_path);
        self.publish_animation(animation_uuid, to_animation_clip(animation, skeleton_uuid));
        model.animations.emplace_back(animation_uuid);
      }
    }
  }

  model.lights.reserve(data->lights.size());
  for (const auto& light : data->lights) {
    model.lights.push_back({
      .name = light.name,
      .type = static_cast<Model::LightType>(light.type),
      .color = glm::make_vec3(light.color.data()),
      .intensity = light.intensity,
      .range = light.has_range ? option<f32>(light.range) : nullopt,
      .inner_cone_angle = light.has_inner_cone_angle ? option<f32>(light.inner_cone_angle) : nullopt,
      .outer_cone_angle = light.has_outer_cone_angle ? option<f32>(light.outer_cone_angle) : nullopt,
    });
  }

  model.mesh_groups.reserve(data->mesh_groups.size());
  for (const auto& group : data->mesh_groups) {
    auto& mesh_group = model.mesh_groups.emplace_back();
    mesh_group.name = group.name;
    mesh_group.child_indices.assign(group.child_indices.begin(), group.child_indices.end());
    mesh_group.mesh_indices.assign(group.mesh_indices.begin(), group.mesh_indices.end());
    mesh_group.light_indices.assign(group.light_indices.begin(), group.light_indices.end());
    mesh_group.translation = glm::make_vec3(group.translation.data());
    mesh_group.rotation = glm::quat::wxyz(group.rotation[3], group.rotation[0], group.rotation[1], group.rotation[2]);
    mesh_group.scale = glm::make_vec3(group.scale.data());
  }

  const auto mesh_count = data->meshes.size();
  model.material_indices.reserve(mesh_count);
  for (const auto& mesh : data->meshes) {
    model.material_indices.push_back(
      mesh.material_index == ModelData::INVALID_INDEX ? option<u32>(nullopt) : option<u32>(mesh.material_index)
    );
  }

  model.gpu_meshes.resize(mesh_count);
  model.lod0_meshlet_counts.assign(mesh_count, 0_u32);
  model.lod0_index_ranges.resize(mesh_count);
  model.gpu_mesh_buffers.assign(mesh_count, BufferID::Invalid);
  model.blas_transforms.assign(mesh_count, 0_u64);
  model.mesh_blases.assign(mesh_count, AccelerationStructureID::Invalid);
  // a pack's meshes decode their collision when something asks for it, the rest give it up as they upload
  if (reader) {
    model.use_pack_collision(*data, model_path, reader->header().source_hash);
  } else {
    model.use_in_memory_collision(mesh_count);
  }

  model.mesh_ready = std::vector<std::atomic_flag>(mesh_count);
  model.pending_meshes = static_cast<u32>(mesh_count);

  // published as const, the upload jobs below fill each mesh's streamed fields and set its ready flag
  const auto model_id = self.model_storage.create(model_payload(std::move(model)));

  auto mesh_barrier = Barrier::create();
  auto mesh_batch = UploadBatch::create();
  for (auto mesh_index = 0_sz; mesh_index < mesh_count; mesh_index++) {
    dispatch(
      mesh_barrier,
      [&asset_man = self, model_id, data, reader, &render_context, mesh_index, mesh_batch, is_inline]() {
        ZoneScopedN("Mesh Upload");

        const auto& mesh_data = data->meshes[mesh_index];
        auto uploaded = upload_mesh(render_context, mesh_data, reader.get(), mesh_batch.get(), is_inline);

        auto loaded_model = asset_man.get_model(model_id);
        if (!loaded_model) {
          // Still notify, or every waiter on this id blocks forever.
          mesh_batch->flush(render_context);
          asset_man.notify_model_loaded();
          return;
        }

        if (uploaded.buffer != BufferID::Invalid) {
          loaded_model->gpu_mesh_buffers[mesh_index] = uploaded.buffer;
          loaded_model->gpu_meshes[mesh_index] = uploaded.gpu_mesh;
          loaded_model->blas_transforms[mesh_index] = uploaded.blas_transform;
          if (!reader) {
            loaded_model->set_collision_mesh(mesh_index, to_collision_mesh(mesh_data));
          }

          loaded_model->lod0_meshlet_counts[mesh_index] = uploaded.lods[0].meshlet_count;
          loaded_model->lod0_index_ranges[mesh_index] = {uploaded.lods[0].indices, uploaded.lods[0].indices_count};

          loaded_model->mesh_ready[mesh_index].test_and_set(std::memory_order_release);
        }

        auto pending = std::atomic_ref(loaded_model->pending_meshes);
        const auto was_last = pending.fetch_sub(1, std::memory_order_acq_rel) == 1;
        loaded_model.reset();

        if (was_last) {
          // Nothing waits on `mesh_barrier` when async, so the last mesh in has to settle the batch
          // before the model is announced as loaded.
          mesh_batch->flush(render_context);
          asset_man.notify_model_loaded();
        }
      }
    );
  }

  if (!async) {
    mesh_barrier->wait(job_man);
  }

  return model_id;
}

auto AssetManager::load_model(this AssetManager& self, const std::filesystem::path& path, bool async) -> ModelID {
  ZoneScoped;

  auto pack = AssetFile::open_deferred(path);
  if (!pack) {
    return ModelID::Invalid;
  }

  for (auto& entry : pack->file.entries) {
    if (auto* model_data = std::get_if<ModelData>(&entry.data)) {
      return self.load_model(std::move(*model_data), path, async, std::move(pack->reader));
    }
  }

  OX_LOG_ERROR("Asset pack '{}' contains no model.", path);

  return ModelID::Invalid;
}

auto AssetManager::model_payload(Model&& model) -> std::shared_ptr<const Model> {
  return std::shared_ptr<const Model>(new Model(std::move(model)), [](const Model* payload) {
    payload->destroy_gpu_resources(App::get_rendercontext());
    delete payload;
  });
}

auto AssetManager::unload_model(this AssetManager& self, const ModelID model_id) -> bool {
  ZoneScoped;

  // its upload jobs write into it until they are done
  self.wait_until_model_loaded(model_id);
  self.retire(self.model_storage.destroy(model_id));

  return true;
}
} // namespace ox
