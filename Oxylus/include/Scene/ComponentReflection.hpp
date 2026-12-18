#pragma once

// markers for ecsgen (Tools/ecsgen), which writes the `ComponentRegistry` calls for a header's components. They expand
// to nothing. Every field is serialized, shown in the inspector and mirrored to C# unless it is marked OX_TRANSIENT

// in front of `struct`, takes `networked` and `name = "Name"` for a flecs name other than the struct's
#define OX_COMPONENT(...)
// in front of a field that only lives at runtime
#define OX_TRANSIENT
// in front of a nested enum, names it when `<Component><Enum>` reads badly
#define OX_ENUM(name)
