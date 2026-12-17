// one mistake per component, every one is reported in the same run
namespace ox {
OX_COMPONENT(replicated)
struct A { u32 x = 0; };

OX_COMPONENT()
class B { u32 x = 0; };

OX_COMPONENT()
struct C : Base { u32 x = 0; };

OX_COMPONENT()
struct D { OX_TRANSIENT u32 x = 0; };

OX_COMPONENT()
struct E { u32 x, y; };

OX_COMPONENT()
struct F { u32 x[4] = {}; };

OX_COMPONENT()
struct G { u32 x : 4 = 0; };

OX_COMPONENT()
struct H { void (*x)(u32) = nullptr; };

OX_COMPONENT()
struct I { u32 x = 0; I(u32 value) : x{value} {} };

OX_COMPONENT()
struct J { u32 x = 0; OX_TRANSIENT auto f() -> void {} };

OX_COMPONENT()
struct K { OX_ENUM("Mode") u32 x = 0; };

OX_COMPONENT()
struct L { OX_ENUM() enum Mode { M0 }; Mode x = M0; };

OX_COMPONENT()
struct M { struct Inner { u32 y = 0; } x = {}; };

OX_COMPONENT()
struct N { u32 x = 0 };

OX_COMPONENT()
struct O {
#ifdef OX_DEBUG
  u32 x = 0;
#endif
};

OX_COMPONENT()
struct P { u32 OX_TRANSIENT x = 0; };

struct Outer {
  OX_COMPONENT()
  struct Q { u32 x = 0; };
};
} // namespace ox
