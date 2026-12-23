#pragma once

#include <RmlUi/Core/RenderInterface.h>
#include <gir/types.hpp>
#include <glm/vec2.hpp>
#include <memory>
#include <vector>

#include "Asset/Texture.hpp"
#include "Memory/SlotMap.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"
#include "UI/RmlRenderPlan.hpp"

namespace ox {

// RmlUi's pixel space to Vulkan clip space, applied after the element's own transform so a perspective one divides
auto rml_projection(f32 width, f32 height) -> Rml::Matrix4f;

// host visible, written once per geometry, each geometry a range of it
struct RmlGeometryPage {
  gir::Buffer buffer = {};
  u64 address = 0;
  RmlRangeAllocator ranges = {};
};

// the vertices, then the indices, in a range of one page
struct RmlCompiledGeometry {
  RmlGeometryPage* page = nullptr;
  RmlRange range = {};
  u64 vertices = 0;
  u64 indices = 0;
  u32 index_count = 0;
};

struct RmlTexture {
  Texture texture = {};
  // what RmlUi generates and what a saved layer holds, an image file is straight
  bool is_premultiplied = false;
};

// one per context. RmlUi's calls build a plan, which is drawn into `output` with whatever layers, filters and masks it
// needs. A frame equal to the last one keeps `output` and only composites it
class RmlRenderer : public Rml::RenderInterface {
public:
  // the frame that drew `output`, 0 when it has to be drawn again
  u64 output_frame = 0;

  RmlRenderer();
  ~RmlRenderer() override;

  // before RmlUi renders
  auto begin_frame(this RmlRenderer& self, glm::ivec2 extent) -> void;
  // draws what was collected since `begin_frame` and composites it over `target`
  auto render(this RmlRenderer& self, gir::Module& module, gir::ValueId target) -> void;

  auto CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices)
    -> Rml::CompiledGeometryHandle override;
  auto RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture)
    -> void override;
  auto ReleaseGeometry(Rml::CompiledGeometryHandle geometry) -> void override;
  auto LoadTexture(Rml::Vector2i& texture_dimensions, const Rml::String& source) -> Rml::TextureHandle override;
  auto GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i source_dimensions)
    -> Rml::TextureHandle override;
  auto ReleaseTexture(Rml::TextureHandle texture) -> void override;
  auto EnableScissorRegion(bool enable) -> void override;
  auto SetScissorRegion(Rml::Rectanglei region) -> void override;
  auto SetTransform(const Rml::Matrix4f* transform) -> void override;

  auto EnableClipMask(bool enable) -> void override;
  auto RenderToClipMask(
    Rml::ClipMaskOperation operation, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation
  ) -> void override;
  auto PushLayer() -> Rml::LayerHandle override;
  auto CompositeLayers(
    Rml::LayerHandle source,
    Rml::LayerHandle destination,
    Rml::BlendMode blend_mode,
    Rml::Span<const Rml::CompiledFilterHandle> filters
  ) -> void override;
  auto PopLayer() -> void override;
  auto SaveLayerAsTexture() -> Rml::TextureHandle override;
  auto SaveLayerAsMaskImage() -> Rml::CompiledFilterHandle override;
  auto CompileFilter(const Rml::String& name, const Rml::Dictionary& parameters) -> Rml::CompiledFilterHandle override;
  auto ReleaseFilter(Rml::CompiledFilterHandle filter) -> void override;
  auto CompileShader(const Rml::String& name, const Rml::Dictionary& parameters) -> Rml::CompiledShaderHandle override;
  auto RenderShader(
    Rml::CompiledShaderHandle shader,
    Rml::CompiledGeometryHandle geometry,
    Rml::Vector2f translation,
    Rml::TextureHandle texture
  ) -> void override;
  auto ReleaseShader(Rml::CompiledShaderHandle shader) -> void override;

private:
  enum class RmlTextureID : u64 { Invalid = ~0_u64 };
  enum class RmlGeometryID : u64 { Invalid = ~0_u64 };
  enum class RmlFilterID : u64 { Invalid = ~0_u64 };
  enum class RmlShaderID : u64 { Invalid = ~0_u64 };

  auto stage_geometry(
    this RmlRenderer& self, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture
  ) -> option<RmlDrawCmd>;
  // draws `drawn` into `output`, false when it can't be
  auto draw_plan(this RmlRenderer& self, gir::Module& module, gir::ValueId output_image) -> bool;
  auto geometry_page(this RmlRenderer& self, RenderContext& context, u64 size) -> RmlGeometryPage*;
  auto collect_geometry(this RmlRenderer& self, RenderContext& context) -> void;

  RmlPlanBuilder builder = {};
  // what `output` holds
  RmlRenderPlan drawn = {};
  std::vector<GPU::RmlGradient> frame_gradients = {};
  std::vector<GPU::RmlGradient> drawn_gradients = {};

  // boxed, so compiled geometry keeps pointing at its page
  std::vector<std::unique_ptr<RmlGeometryPage>> geometry_pages = {};
  // a range RmlUi released while a frame that may read it is in flight, given back once that frame is done
  struct RetiredRange {
    RmlGeometryPage* page = nullptr;
    RmlRange range = {};
    option<gir::SyncPoint> last_use = nullopt;
  };
  std::vector<RetiredRange> retired_ranges = {};

  SlotMap<RmlCompiledGeometry, RmlGeometryID> compiled_geometries = {};
  SlotMap<RmlTexture, RmlTextureID> loaded_textures = {};
  SlotMap<RmlFilter, RmlFilterID> compiled_filters = {};
  SlotMap<GPU::RmlGradient, RmlShaderID> compiled_shaders = {};
  Texture white_texture = {};
  // premultiplied and gamma encoded, the size of the context
  Texture output = {};

  Rml::Matrix4f current_transform = Rml::Matrix4f::Identity();
};
} // namespace ox
