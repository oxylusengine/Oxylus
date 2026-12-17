#pragma once

#include <expected>
#include <vulkan/vulkan_core.h>

#include "Core/Types.hpp"
#include "Render/Fwd.hpp"

namespace ox {
struct PendingPick {
  BufferID buffer = BufferID::Invalid;
  vir::SubmitTicket ticket = {};
  bool pending = false;
  // the last pick was read back into `texel`, which is ~0 where nothing is. Not an option, that has ~0 as its flag
  bool is_resolved = false;
  u32 texel = ~0_u32;

  auto request(this PendingPick& self) -> bool {
    if (self.pending) {
      return false;
    }

    self.ticket = {};
    self.pending = true;
    self.is_resolved = false;
    self.texel = ~0_u32;

    return true;
  }

  auto submitted(this PendingPick& self, const std::expected<vir::SubmitTicket, VkResult>& result) -> void {
    if (!self.pending || self.ticket.queue != vir::QueueID::Invalid) {
      return;
    }

    if (!result || result->queue == vir::QueueID::Invalid) {
      self.pending = false;
      return;
    }

    self.ticket = *result;
  }

  auto is_ready(this const PendingPick& self, const auto& context) -> bool {
    return self.pending && self.ticket.queue != vir::QueueID::Invalid && context.is_retired(self.ticket);
  }
};
} // namespace ox
