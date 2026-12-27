#include "ShaderSession.hpp"

#include <fmt/std.h>

#include "OS/File.hpp"
#include "ShaderLayout.hpp"

namespace ox::rc {
static auto to_shader_stage(SlangStage stage) -> ShaderStage {
  switch (stage) {
    case SLANG_STAGE_VERTEX        : return ShaderStage::Vertex;
    case SLANG_STAGE_HULL          : return ShaderStage::Hull;
    case SLANG_STAGE_DOMAIN        : return ShaderStage::Domain;
    case SLANG_STAGE_GEOMETRY      : return ShaderStage::Geometry;
    case SLANG_STAGE_FRAGMENT      : return ShaderStage::Fragment;
    case SLANG_STAGE_COMPUTE       : return ShaderStage::Compute;
    case SLANG_STAGE_RAY_GENERATION: return ShaderStage::RayGeneration;
    case SLANG_STAGE_INTERSECTION  : return ShaderStage::Intersection;
    case SLANG_STAGE_ANY_HIT       : return ShaderStage::AnyHit;
    case SLANG_STAGE_CLOSEST_HIT   : return ShaderStage::ClosestHit;
    case SLANG_STAGE_MISS          : return ShaderStage::Miss;
    case SLANG_STAGE_CALLABLE      : return ShaderStage::Callable;
    case SLANG_STAGE_MESH          : return ShaderStage::Mesh;
    case SLANG_STAGE_AMPLIFICATION : return ShaderStage::Amplification;
    default                        : return ShaderStage::None;
  }
}

static auto blob_to_sv(slang::IBlob* blob) -> std::string_view {
  return {
    static_cast<const c8*>(blob->getBufferPointer()),
    blob->getBufferSize(),
  };
}

auto ShaderSession::compile_shader(this ShaderSession& self, const ShaderCompileInfo& info, ShaderDiagnostics& diag)
  -> option<std::vector<ShaderEntryPointData>> {
  const auto shader_path = (self.root_directory / info.path).lexically_normal();
  const auto shader_path_str = shader_path.string();
  const auto prefix = fmt::format("{}::{}", self.name, info.module_name);

  slang::IModule* main_module = nullptr;
  auto entry_point_names = std::vector<std::string>{};
  {
    auto front_end_lock = std::unique_lock(self.front_end_mutex);

    const auto slang_module_it = self.cached_modules.find(shader_path);
    if (slang_module_it == self.cached_modules.end()) {
      const auto source_data = File::to_string(shader_path);
      if (source_data.empty()) {
        diag.errors.emplace_back(fmt::format("{}: file '{}' is empty.", prefix, shader_path));
        return nullopt;
      }

      auto load_diag = Slang::ComPtr<slang::IBlob>();
      main_module = self.slang_session->loadModuleFromSourceString(
        info.module_name.c_str(),
        shader_path_str.c_str(),
        source_data.c_str(),
        load_diag.writeRef()
      );

      if (load_diag) {
        diag.errors.emplace_back(fmt::format("{}: {}", prefix, blob_to_sv(load_diag)));
      }

      if (!main_module) {
        if (!load_diag) {
          diag.errors.emplace_back(fmt::format("{}: failed to load module (no diagnostics).", prefix));
        }
        return nullopt;
      }

      self.cached_modules.emplace(shader_path, main_module);
    } else {
      main_module = slang_module_it->second;
    }

    if (info.entry_points.empty()) {
      const auto count = main_module->getDefinedEntryPointCount();
      for (i32 i = 0; i < count; i++) {
        auto ep = Slang::ComPtr<slang::IEntryPoint>();
        main_module->getDefinedEntryPoint(i, ep.writeRef());
        entry_point_names.emplace_back(ep->getFunctionReflection()->getName());
      }
    } else {
      entry_point_names = info.entry_points;
    }
  }

  auto results = std::vector<ShaderEntryPointData>{};

  for (const auto& entry_point_name : entry_point_names) {
    const auto ep_prefix = fmt::format("{}::{}", prefix, entry_point_name);

    // everything up to and including reflection mutates session state, so it stays serialized. only
    // the codegen below is safe to run concurrently, and only on a fully linked component type
    auto linked_program = Slang::ComPtr<slang::IComponentType>();
    auto stage = ShaderStage::None;
    auto layout = ShaderLayout{};
    {
      auto front_end_lock = std::unique_lock(self.front_end_mutex);

      auto entry_point = Slang::ComPtr<slang::IEntryPoint>();
      if (SLANG_FAILED(main_module->findEntryPointByName(entry_point_name.c_str(), entry_point.writeRef()))) {
        diag.errors.emplace_back(fmt::format("{}: entry point not found.", ep_prefix));
        return nullopt;
      }

      // Composition
      auto component_types = std::vector<slang::IComponentType*>();
      component_types.push_back(main_module);
      component_types.push_back(entry_point);
      auto composed_program = Slang::ComPtr<slang::IComponentType>();
      auto compose_diag = Slang::ComPtr<slang::IBlob>();
      const auto compose_result = self.slang_session->createCompositeComponentType(
        component_types.data(),
        component_types.size(),
        composed_program.writeRef(),
        compose_diag.writeRef()
      );
      if (compose_diag) {
        diag.messages.emplace_back(fmt::format("[Composer] {}: {}", ep_prefix, blob_to_sv(compose_diag)));
      }
      if (SLANG_FAILED(compose_result)) {
        if (!compose_diag) {
          diag.errors.emplace_back(fmt::format("{}: composition failed (no diagnostics).", ep_prefix));
        }
        return nullopt;
      }

      // Linking
      auto link_diag = Slang::ComPtr<slang::IBlob>();
      const auto link_result = composed_program->link(linked_program.writeRef(), link_diag.writeRef());
      if (link_diag) {
        diag.messages.emplace_back(fmt::format("[Linker] {}: {}", ep_prefix, blob_to_sv(link_diag)));
      }
      if (SLANG_FAILED(link_result)) {
        if (!link_diag) {
          diag.errors.emplace_back(fmt::format("{}: linking failed (no diagnostics).", ep_prefix));
        }
        return nullopt;
      }

      // Reflection
      auto* entry_point_layout = linked_program->getLayout();
      auto* entry_point_reflection = entry_point_layout->getEntryPointByIndex(0);
      stage = to_shader_stage(entry_point_reflection->getStage());
      if (stage == ShaderStage::None) {
        diag.errors.emplace_back(fmt::format("{}: its stage has no Vulkan pipeline stage.", ep_prefix));
        return nullopt;
      }

      auto reflected = reflect_shader_layout(linked_program, entry_point_name);
      if (!reflected) {
        diag.errors.emplace_back(fmt::format("{}: {}", ep_prefix, reflected.error()));
        return nullopt;
      }

      layout = std::move(*reflected);
    }

    // Codegen
    auto spirv_code = Slang::ComPtr<slang::IBlob>();
    auto codegen_diag = Slang::ComPtr<slang::IBlob>();
    const auto codegen_result = linked_program->getEntryPointCode(0, 0, spirv_code.writeRef(), codegen_diag.writeRef());
    if (codegen_diag) {
      diag.messages.emplace_back(fmt::format("[Codegen] {}: {}", ep_prefix, blob_to_sv(codegen_diag)));
    }
    if (SLANG_FAILED(codegen_result)) {
      if (!codegen_diag) {
        diag.errors.emplace_back(fmt::format("{}: codegen failed (no diagnostics).", ep_prefix));
      }
      return nullopt;
    }

    auto spirv = std::vector<u32>(spirv_code->getBufferSize() / sizeof(u32));
    std::memcpy(spirv.data(), spirv_code->getBufferPointer(), ox::size_bytes(spirv));
    remove_unused_bindings(layout, linked_program);

    results.push_back({
      .name = entry_point_name,
      .shader_stage = stage,
      .spirv = std::move(spirv),
      .layout = std::move(layout),
    });
  }

  return results;
}

} // namespace ox::rc
