#pragma once

#include <functional>
#include <span>
#include <string_view>
#include <type_traits>

#include "Render/RenderContext.hpp"

namespace ox {
// an upload whose staging memory still has to be written, `indices` names the element each of its slots holds
struct StagedArray {
  PendingUpload upload = {};
  std::span<const u32> indices = {};
  // the slots hold every element in order instead, and `indices` is empty
  bool is_full = false;
};

// makes room for `count` elements in `buffer` and stages the dirty ones, or all of them when the buffer had to grow.
// Sorts `dirty_indices` in place. Empty when out of memory, which is logged
auto stage_array(
  RenderContext& render_context,
  gir::Buffer& buffer,
  usize count,
  usize element_size,
  std::span<u32> dirty_indices,
  bool is_full,
  std::string_view name
) -> option<StagedArray>;

// queues what changed in an array the CPU owns for its storage buffer, which rests at `gir::Access::MemoryRead` and
// is only ever written here. The indices may repeat and may lie past the end. `projection` turns an element into what
// the GPU reads. False when out of memory, and then the buffer needs a full upload
template <typename T, typename Projection = std::identity>
auto upload_array(
  RenderContext& render_context,
  gir::Buffer& buffer,
  std::span<const T> elements,
  std::span<u32> dirty_indices,
  bool is_full,
  std::string_view name,
  Projection projection = {}
) -> bool {
  using Element = std::remove_cvref_t<std::invoke_result_t<Projection, const T&>>;
  static_assert(std::is_trivially_copyable_v<Element>);

  if (elements.empty() || (dirty_indices.empty() && !is_full)) {
    return true;
  }

  auto staged = stage_array(render_context, buffer, elements.size(), sizeof(Element), dirty_indices, is_full, name);
  if (!staged) {
    return false;
  }

  if (staged->upload.staging.is_null()) {
    return true;
  }

  auto* slots = static_cast<Element*>(staged->upload.staging.mapped);
  if (staged->is_full) {
    for (const auto& element : elements) {
      *slots++ = std::invoke(projection, element);
    }
  } else {
    for (const auto index : staged->indices) {
      *slots++ = std::invoke(projection, elements[index]);
    }
  }

  render_context.queue_upload(std::move(staged->upload));
  return true;
}
} // namespace ox
