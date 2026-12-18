#pragma once

#include <flecs.h>
#include <string>

#include "Core/Option.hpp"

namespace ox {
struct EditorContext {
  enum class Type { None = 0, Entity, File, Script };

  Type type = Type::None;
  option<std::string> str = ox::nullopt;
  option<flecs::entity> entity = ox::nullopt;

  auto reset(
    this EditorContext& self,
    Type type = Type::None,
    option<std::string> str = nullopt,
    option<flecs::entity> entity = nullopt
  ) -> void {
    self.type = type;
    self.str = str;
    self.entity = entity;
  }

  // for after an edit that may have taken the selected entity with it
  auto drop_dead_entity(this EditorContext& self) -> void {
    if (self.entity.has_value() && !self.entity->is_alive()) {
      self.reset();
    }
  }
};
} // namespace ox
