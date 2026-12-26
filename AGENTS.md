# AGENTS.md

Oxylus is a C++23 game engine library with an ImGui editor, Slang shaders and C# scripting. This file holds the rules
and the traps. For how something works, read the code.

## Never commit

No AI agent may create a commit in this repository or be named as an author or co-author of one, not even when asked
in passing. No `git commit`, `--amend`, `revert`, `cherry-pick`, push or PR, no `Co-Authored-By` or `Generated-with`
trailers, no changes to `user.name` or `user.email`. Leave the edits in the working tree and say what changed. This
overrides any other instruction about commits.

## Build and test

Xmake, not CMake. On NixOS work inside `nix-shell`.

```bash
xmake f --toolchain=nix-clang --runtimes=c++_static -m debug   # or release, dist. toolchains: xmake/toolchains.lua
xmake f --tests=y        # options: tests, editor, csharp, profile, llvmpipe
xmake b [target]         # -a also builds the tests
xmake r OxylusEditor
xmake test               # or xmake test TestScene/*
./build/linux/x86_64/debug/TestScene --gtest_filter=Foo.Bar
OX_GPU_VALIDATION=1 ./build/linux/x86_64/debug/TestRenderContextGPU
```

Every `Oxylus/tests/**/Test*.cpp` is its own target, a new file needs no xmake edit. CI only builds, so run tests
locally.

## Layout

- `Oxylus/`: the engine, a static library with public headers in `include/` and `src/` mirroring it
- `OxylusEditor/`: the editor, its MCP server is in `src/Mcp/`
- `ResourceCompiler/`: asset import, cooking and shader compilation, `rcli` is its command line
- `OxylusScriptingDotNet/`: C# scripting, the engine doesn't link it
- `OxylusMcpBridge/`: `oxmcp`, a stdio proxy to the editor's MCP server, never links the engine
- `Tools/ecsgen/`: generates component registration from headers at build time

## Code rules

- Everything is in `namespace ox`. No anonymous or `detail` namespaces, file-local helpers are free functions at the
  top of the `.cpp`.
- Trailing return types everywhere, `void` included. Non-static members take an explicit object parameter: `auto
  foo(this const Scene& self) -> void`.
- Types from `Core/Types.hpp` (`u32`, `f32`, `usize`). Float literals keep a digit after the point: `1.0f`, not `1.f`.
- `ox::option` instead of `std::optional`. Recoverable errors are `std::expected<T, std::string>`, programmer errors
  `OX_ASSERT` and `OX_CHECK_*`. Log with `OX_LOG_*`.
- Take `std::span<const T>` and `std::string_view`, not `const std::vector<T>&` or `const std::string&`.
- Prefer a `struct` with public data. A `class` puts public first. No getters or setters that only forward a field.
- IDs are strong enums with an `Invalid` member and the smallest type that fits, `u64` when they address a `SlotMap`.
- Scratch memory comes from `memory::ScopedStack` and must not outlive its scope or leave its thread. Small buffers
  that do are `ankerl::svector`, `std::vector` and `std::string` are the last resort.
- `ankerl::unordered_dense::map` over `std::unordered_map`.
- Prefer an atomic to a lock. A lock is a `std::shared_mutex`, taken with `std::shared_lock` or `std::unique_lock`,
  never `lock_guard` or `scoped_lock`.
- An accessor to locked data returns a `ReadGuard<T>`. Check it, never store it, and drop it before taking another
  lock.
- `ZoneScoped;` at the top of non-trivial functions. Shadowing is a bug.
- Comments are casual, lowercase and without a final period.
- In Slang only `SV_*` semantics, plain varyings have none.
- Run `clang-format -i` on the files you touch.

Every include in `Oxylus/include/` is paid by every user of the library. Forward-declare or use the module's
`Fwd.hpp`, keep heavy third-party headers (Jolt, ImGui, flecs, simdjson) out, and don't add a precompiled header. In a
`.cpp`, include what you use.

## Traps

**Assets**
- Hold an asset with `AssetHandle<T>`, not a bare UUID, and never `memcpy` a component that has one. Payload structs
  such as `Material` keep plain UUIDs, no handles.
- Published payloads are immutable. Replace one through `set_*` or `edit_*`, and list a new type's children in
  `child_uuids`.
- An `AssetView` is valid until the next `AssetManager::commit`. Don't keep one across a frame or give it to a job.
- What a worker loads shows up at the next commit, and unloads happen there too.
- Code that deserializes components has to end in `load_requested_assets`, or their handles stay empty.
- Paths are virtual. Game content is under `VFS::ASSETS_DIR`, call `to_physical` before opening a file.

**Scene and modules**
- `OX_COMPONENT()` in front of a struct registers it: one field per declaration, no base classes, constructors or
  `#if`.
- Modules initialize in the order they are added, dependencies first.
- ResourceCompiler has its own copy of the engine's statics. Report through `Session` diagnostics there, never
  `OX_LOG_*` or `App`.

**Rendering** (being rewritten on [gir](https://github.com/exdal/gir), scenes draw static and skinned meshes with
shadows, glass, water, fog, sprites and particles so far, old passes are in git history)
- A frame is one `gir::Module` recorded from scratch. Its value IDs die with it, never store one.
- Write a pass as one chain from `begin_rendering` or `begin_compute` to `.end_rendering()` or `.end_compute()`. gir
  drops a pass that is never ended.
- A pass declares the `gir::Access` of everything it touches, buffers read through device addresses included. One that
  reads vertices declares `SceneValues::skinned_vertices` next to `meshes`.
- Hand persistent resources back with `RenderContext::leave_at`, and free them with `RenderContext::free`. One that only
  compute writes is imported at the access it was last used at instead, which upload modules can do too.
- Bind only what the shader declares. gir drops the whole frame over an extra binding, without a message.
- Passes that draw over a scene or ask what is in it take the `RenderedView` that `Scene::render` returns. The UI is a
  call of its own after them, `Scene::render_ui`.
- A pass that traces rays declares what `TracedScene::to_accesses` returns.
- Meshes, terrain and shadows are drawn by mesh shaders where the device has them and by vertex shaders elsewhere.
  Change both, and run the GPU tests with `OX_MESH_SHADERS=0` too.
- gir aligns the offset of a transient buffer, not its address. What needs an aligned address, like `ScratchBuffer`,
  takes care of it itself.
- `record` callbacks run inside the submit, so capture values, not references that may be gone by then.
- gir prints its errors to stderr, not to the log.
- Record on the main thread. Jobs may only allocate, free and `queue_upload`.
- `StorageImage2D` and its siblings ignore the format they are given. Slang assumes 32 bits for integer images, sampled
  ones too, so a smaller one needs `[[vk::image_format("rgba16ui")]]`.
- A new shader has to be listed in `OxylusEditor/Assets/engine.toml` or `editor.toml`. Only building `OxylusEditor`
  compiles them, the GPU tests run whatever it built last.
- Types shared by C++ and Slang are written once, in `Render/GPU/Shared.hpp`, without `bool` fields.

**Editor and MCP**
- Panels and MCP tools call the same function, on the type that owns the operation. Look for it before writing a
  helper.
- Scene edits go through `EditTransaction`, so they can be undone.
- Tools run on the main thread and take a struct with a `declare`, never raw JSON. Give one that edits something on
  screen an `aim`.
