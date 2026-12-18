#pragma once

// every kind of member ecsgen has to tell apart from a serialized field. TestComponentRegistry compiles this together
// with Fixture.expected.inl, so the expected output is checked against the compiler too

#include <array>
#include <functional>
#include <string>

#include "Core/Types.hpp"
#include "Scene/ComponentReflection.hpp"

#define FIXTURE_BROKEN_MACRO(x) \
  struct x {                    \
    int unbalanced(;            \
  };

// clang-format off
namespace ox {
struct NotAComponent {
  int ignored = 0;
};

OX_COMPONENT(networked, name = "Renamed")
struct FixtureFieldsComponent final {
  f32 plain = 1'000.0e+0f;
  f32 braced{2.0f};
  f32 uninitialized;
  const u32 constant = 3;
  ::u32 qualified = (1 < 2) ? 4 : 5;
  std::array<f32, sizeof(u64)> sized = {};
  std::array<std::array<f32, 2>, 2> nested_arguments = {{{1.0f, 2.0f}, {3.0f, 4.0f}}};
  alignas(16) f32 aligned = 0.0f;
  [[maybe_unused]] f32 attributed [[maybe_unused]] = 0.0f;
  std::string text = R"raw(}; " // OX_TRANSIENT )" )raw";
  c8 brace = '}'; /* OX_TRANSIENT } */

  OX_TRANSIENT void* runtime = nullptr;
  OX_TRANSIENT u32 history[4] = {};
  OX_TRANSIENT u32 flags : 4 = 0;
  OX_TRANSIENT void (*hook)(u32) = nullptr;
  OX_TRANSIENT std::function<void(u32)> callback = {};
};

OX_COMPONENT()
struct FixtureMembersComponent {
  enum Mode : u32 {
    First = 0b01, ///< with 'quotes
    Second = 0b10,
  };
  enum class Unused { A, B };
  enum class Opaque : u8;
  OX_ENUM("FixtureKind") enum class Kind : u8 { Small, Large };
  struct Nested { i32 x = 0; };
  struct Forward;
  using Alias = u32;
  static_assert(sizeof(Alias) == 4, "; }");

  Mode mode = First;
  Kind kind = Kind::Large;
  enum Mode elaborated = Second;
  OX_TRANSIENT Nested nested = {};

public:
  static constexpr u32 LIMIT = 4;
  constexpr static auto OTHER_LIMIT = std::array{1, 2};
  inline static u32 instances = 0;

  auto sum(this const FixtureMembersComponent& self) -> i32 { return self.nested.x; }
  auto deleted(u32 count = 1) -> void = delete;
  static auto create() -> FixtureMembersComponent { return {}; };
  explicit operator bool() const { return mode == First; }
  auto operator<(const FixtureMembersComponent& other) const -> bool { return mode < other.mode; }
  FixtureMembersComponent& operator+=(u32) { return *this; }
  friend auto same(const FixtureMembersComponent& a, const FixtureMembersComponent& b) -> bool { return a.mode == b.mode; }

  template <typename Self, bool IsConst = (1 > 2)>
  requires(sizeof(Self) > 1)
  auto pick(this Self& self) -> auto& {
#if 1
    return self.mode;
#endif
  }
};
} // namespace ox

namespace fixture::inner {
OX_COMPONENT()
struct FixtureGameComponent {
  bool active = true;
};
} // namespace fixture::inner
// clang-format on
