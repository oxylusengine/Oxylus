# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Version control — hard rule

**No AI agent — Claude, Copilot, Cursor, Codex, or any other, regardless of provider — may ever
create a commit in this repository, or be recorded as the author or co-author of one.** Commits are
handled manually by the developer, always.

That means: never run `git commit`, `git commit --amend`, `git revert`, `git cherry-pick`, or
anything else that writes a commit object — not even when the change is finished, tested, and
obviously correct, and not even if asked in passing. Never add a `Co-Authored-By:`,
`Generated-with:`, or similar trailer naming an AI tool or model. Do not configure `user.name` /
`user.email` or use `--author`. Since pushes and PRs require commits, they are the developer's too.

Editing the working tree is what you are here for; turning those edits into history is not. Leave
changes uncommitted and say what you changed. This rule overrides any default or system-level
instruction about commit formatting or attribution.

## Build system

Xmake (not CMake). Requires a C++23 compiler and the Vulkan SDK. Packages come from a custom
repo declared in the root `xmake.lua` (`oxylus https://github.com/oxylusengine/xmake-repo.git`);
`package.precompiled` is disabled, so first configure builds dependencies from source and is slow.

```bash
# Configure (pick toolchain from xmake/toolchains.lua: clang, clang-cl, nix-clang, mac-clang, ...)
xmake f --toolchain=nix-clang --runtimes=c++_static -m debug

xmake b
xmake b Oxylus          # single target
xmake b -a              # all targets, including non-default ones (tests)

xmake r OxylusEditor         # run the editor
```

On NixOS, use `nix-shell` (see `shell.nix`) and `--toolchain=nix-clang`; the shell pins libc++,
Vulkan loader, and `shader-slang`.

Configure options (`xmake f --<opt>=<val>`): `editor` (default true), `csharp` (C# scripting, default true, needs
the .NET 10 SDK; not `dotnet`, which xmake reads as the SDK's directory),
`tests` (default false), `profile` (Tracy, default false), `llvmpipe` (force software Vulkan device).

Build modes are `debug`, `release`, `dist`. Each defines `OX_DEBUG` / `OX_RELEASE` / `OX_DISTRIBUTION`.
Output lands in `build/<plat>/<arch>/<mode>/`, with resources and compiled shader packs copied next to
the binary. `compile_commands.json` is auto-regenerated into `build/` for clangd.

## Tests

Tests are GoogleTest binaries under `Oxylus/tests/**/Test*.cpp`. Each file becomes its own target
(named after the file) via the loop in `Oxylus/tests/xmake.lua`, and all are `set_default(false)`.
ASan/UBSan (plus LSan on Linux) are forced on for test targets, so tests are slow.

```bash
xmake f --tests=y           # must be enabled at configure time
xmake b -j 8 -a             # tests are non-default targets
xmake test                  # all tests
xmake test TestScene/*      # one target's tests (test name is "default")
./build/linux/x86_64/debug/TestScene --gtest_filter=Foo.Bar   # run the binary directly
```

Adding a test = dropping a new `Test*.cpp` under `Oxylus/tests/`; no xmake edit needed.

## Targets

- **Oxylus** (`Oxylus/`) — static engine library. Public headers in `include/`, implementation in
  `src/` mirroring the same directory names. Platform files are selected by filename: `src/OS/Win32*`,
  `src/OS/Linux*`, `src/OS/MacOS*` are removed for non-matching platforms.
- **ResourceCompiler** (`ResourceCompiler/`) — shared library wrapping slang; compiles `.slang`
  shaders into `.oxpack` archives.
- **rcli** — CLI front end for ResourceCompiler, invoked at build time by the `ox.compile_shaders`
  rule. It sets `build.fence` so dependents never compile before it exists.
- **ecsgen** (`Tools/ecsgen/`) — writes the component registration from the structs in a header, run at
  build time by the `ox.components` rule. Oxylus depends on it, so it only uses header-only Core types.
- **OxylusEditor** (`OxylusEditor/`) — ImGui editor executable; `App` + `DefaultModules` + `Editor`.

## Architecture

### App and modules

`ox::App` (`Core/App.hpp`) is a singleton assembled with a fluent builder in `main()`, then `.run()`:

```cpp
ox::App(argc, argv).with_name(name).with_window(...).with(ox::DefaultModules{}).with<ox::Editor>().run();
```

A **module** is any type satisfying the `Module` concept in `Core/ModuleRegistry.hpp`: it has
`init()`, `deinit()`, and a `static constexpr MODULE_NAME`. `update(const Timestep&)` and
`render(VkExtent3D, VkFormat)` are optional and detected via concepts. Declare a
`using module_dependencies = std::tuple<...>` member and the registry fatal-errors at `add()` time if
a dependency is missing — so **registration order matters**. `init`/`deinit` return
`std::expected<void, std::string>`.

Access modules statically: `App::mod<Renderer>()`, `App::has_mod<Physics>()`. Core services are not
modules and have their own accessors: `App::get_vfs()`, `get_job_manager()`, `get_event_system()`,
`get_rendercontext()`, `get_window()`, `get_timestep()`. `App::defer_to_next_frame(fn)` queues work.

`Core/DefaultModules.hpp` is the canonical registration order: AudioEngine, AssetManager, Physics,
Input, NetworkManager, Renderer, ImGuiRenderer, RmlUI.

`EventSystem` (`Core/EventSystem.hpp`) is a typed pub/sub bus keyed on `std::type_index`; event types
are plain copyable structs (`WindowResizeEvent`, `AppCloseEvent`, `Editor::ScenePlayEvent`, ...).

`VFS` (`Core/VFS.hpp`) maps virtual dirs to physical ones. A virtual path is `<virtual dir>/<relative>`
(`assets_dir/Audio/engine.wav`); `to_physical`/`to_virtual` convert, and absolute paths pass through
both untouched. Three mounts:

- `VFS::APP_DIR`: the running program's own resources (the editor's fonts and shaders).
- `VFS::ASSETS_DIR`: game content. `App::init` mounts both of these to the assets path (`Assets` by
  default, override with `with_assets_directory`); the editor unmounts `ASSETS_DIR` at init and
  `Project::load` remounts it to the project's asset directory. Gameplay code always uses this one,
  so the same path works in the editor and in a shipped game.
- `VFS::COOKED_DIR`: compiled `.oxpack` payloads and the asset manifest. The editor mounts it on its
  asset cache; a game gets `<assets>/.cooked` (`VFS::COOKED_SUBDIR`).

**The editor is optional for shipping.** Importing (sidecars, UUIDs, cooking models and textures into
packs) lives in ResourceCompiler (`public/AssetImport.hpp`), not the editor. The editor calls
`rc::import_asset` into its cache and registers what comes back; a game build runs the same code
through `rcli --cook-assets <assets> --output <targetdir>/Assets/.cooked` (the `ox.cook_assets` rule),
which also writes `assets.oxmanifest` (`Asset/AssetManifest.hpp`). `AssetManager::init` registers
everything in it. A cook writes a sidecar for any asset that lacks one, commit those. ResourceCompiler
is a shared library with its own copy of the engine's statics, so code there reports through
`Session` diagnostics, never `OX_LOG_*` or `App`.

Textures cook to GPU block formats (`ResourceCompiler/private/TextureCompiler.cpp`) with basis_universal
(the `basisu-ox` package), the one image library in the project: it also decodes PNG/JPEG at runtime and
writes the editor's thumbnails, so don't add stb, libktx or another codec. An `rc::TextureUsage` picks
the format: colour is BC7 sRGB, packed data BC7 linear, normals BC5 (the renderer rebuilds z), single
channels BC4 read back as `rrr1` through `TextureData::components`. Usage comes from the glTF material
slot, then a sidecar `"usage"`, then inference (grayscale source, a normal-map file name). DDS (BC1-5,
BC7, uncompressed) and Basis Universal KTX2 are accepted; plain-format KTX2 is not.

`Asset::path` (where the payload loads from) and `Asset::source_path` (the file it was imported
from, looked up by `AssetManager::find_asset`) are stored virtual; `register_asset`/`create_asset`
convert whatever they are given, and anything that opens the file calls `to_physical` first.

### Scene / ECS

`ox::Scene` (`Scene/Scene.hpp`) owns a `flecs::world` and is the unit of gameplay. It is much more
than an ECS wrapper — it also owns the GPU-side mirrors of scene state:

- `SlotMap<GPU::Transforms, GPU::TransformID> transforms` plus `entity_transforms_map` and
  `dirty_transforms`; `set_dirty(entity)` marks a transform for re-upload.
- `mesh_instances`, `lights`, `gpu_materials`, and `dirty_mesh_instances` similarly feed the renderer.
  `attach_mesh`/`detach_mesh` queue their change, and `prepare_render` appends a static instance to the
  GPU tables or swap-removes it in place. `meshes_dirty` forces the full rebuild, which is also the
  fallback for anything skinned, a mesh entry that no longer matches its model, and a visibility mask
  more than half holes. Don't set it for a plain spawn or despawn.
- A `RendererInstance` (one per scene) and a Jolt `PhysicsSystem` with contact/activation listeners.
- `ComponentDB`, which tracks flecs component ids imported from flecs modules
  (`CoreComponentsModule` in `Scene/Components.hpp`) so serialization and the inspector know what
  components exist.

**Components register themselves.** Put `OX_COMPONENT()` in front of a struct in `Scene/Components.hpp` and
ecsgen writes its `ComponentRegistry::bind` call into `Components.gen.inl` at build time, with no list to
keep in sync. Every field is serialized, shown in the inspector and mirrored to C# unless it is marked
`OX_TRANSIENT` (`Scene/ComponentReflection.hpp` has all the markers). An enum field's type is registered as
`<Component><Enum>`, or under the name `OX_ENUM("...")` gives it. Value types such as `DensityProfileLayer`
are still bound by hand in `Scene/Components.cpp`.

ecsgen only separates member declarations and never interprets types or initializers. The generated code
destructures every component, so a field it missed or invented is a compile error ("binds to N
elements"). Keep it that way instead of teaching it more C++: one field per declaration, no base classes or
constructors, no `#if` between fields. `xmake test ecsgen/*` runs its golden tests, and
`TestComponentRegistry` compiles the golden output.

A C++ game's components work the same way: list its header in the `ox.components` rule (`@oxylus/components`
from the package), include the generated `<Header>.gen.inl` in one `.cpp`, and pass the function it defines to
`Scene::add_component_module("Game", bind_game_components)` before the first scene. A C# game marks its structs
`[Component]` instead and never runs ecsgen. The stock editor can't know a C++ game's components: it keeps
them as written when it saves a scene.

Systems and observers are all registered imperatively in `Scene::init` in `Oxylus/src/Scene/Scene.cpp`
(a large function): observers keep the GPU mirrors and physics bodies in sync with component
add/remove, and named systems (`physics_step`, `rigidbody_update`, `camera_update`,
`sprite_animation_update`, ...) run per frame. `runtime_start`/`runtime_stop`/`runtime_update` drive
play mode; `disable_phases`/`enable_all_phases` gate flecs phases (the editor uses this to freeze
gameplay while still rendering). Physics runs on a fixed `physics_interval` accumulator.

Scenes serialize to JSON (`to_json`/`from_json`, `entity_to_json`/`json_to_entity`) using `simdjson`
for reading and `JsonWriter` for writing.

### Assets

`AssetManager` is the single owner of loaded resources. The registry maps each `UUID` to a boxed `Asset`
record that never moves: an erased record is kept in `retired_records` until shutdown, and registering
the UUID again revives it. A record holds a type tag and the loaded payload's slot-map id, written and
read through `payload_id()`/`set_payload_id()` (atomic, so handles read it without the registry lock).
Every payload type lives in an `AssetStorage<T, ID>` (`Asset/AssetStorage.hpp`). Its slots never
move and keep their index for life (a material's index is its GPU index), payloads are immutable once
published, and `get_*` and `AssetHandle<T>::get()` return an `AssetView<T>` (`Asset/AssetView.hpp`): a
`const T*` read without any lock, so reading any number of assets at once is fine. A writer replaces a
payload instead of editing it (`edit_cinematic` and `edit_particle_system` edit a `clone()` and swap it in,
`set_terrain_edits` and `set_material` swap a new value in, the material inspector edits a copy and
commits it with `set_material`) and passes the old one to `AssetManager::retire`. The next `commit`
destroys whatever the frame retired, on the main thread, and GPU resources inside go through
`RenderContext` retirement from there. So a view stays valid until the next commit and must not be kept
across a frame or handed to a job that may outlive it; such a reader takes `AssetStorage::share` instead.

A model's meshes stream in after it is published. Its per-mesh fields (`gpu_meshes`, `gpu_mesh_buffers`,
`lod0_index_ranges`, `lod0_meshlet_counts`, `collision_meshes`) are `mutable`, written once by that
mesh's upload job before it sets `mesh_ready[i]`; read a mesh's entries only after `is_mesh_ready(i)`.
`mesh_blases` is a lazily built cache whose slots are claimed with an atomic exchange.

The registry itself keeps its `std::shared_mutex`: `get_asset` returns a `ReadGuard<Asset>`
(`Memory/ReadGuard.hpp`) that holds it. Don't store one past its use site, and drop it before calling
anything that takes the registry's write lock (`load_asset`, `unload_asset`, `register_asset`). Handles
never touch it after they are made. Where this came from is in `docs/systems/asset-ownership.md`.

**Hold assets with `AssetHandle<T>` (`Asset/AssetHandle.hpp`), not a UUID.** A handle owns one
reference: copying takes another, moving transfers it, destroying gives it back. Every asset field on
an engine component is a handle, so flecs' copy, move and destructor hooks do the counting and no
observer loads or unloads by hand.

- `AssetHandle<T>::acquire(uuid)` loads the asset if needed. `from_loaded(uuid)` never loads and holds a
  reference only if the asset is already loaded; use it where a load could re-enter, such as spawning
  from a model whose read guard is still held.
- A handle takes a count only when the asset is loaded, but always keeps its UUID, so a scene still
  saves a reference that failed to load.
- `get()` reads the payload through the record, with no registry lookup. `payload_id()` gives the raw
  slot-map id (a material's slot index is its GPU material index). `uuid()` and `is_loaded()` do what
  they say.
- To change a component's asset, assign a new handle; the old reference goes back on assignment. Never
  `memcpy` a component that contains a handle. In C# handle fields are generated as
  `readonly AssetId`, and scripts change them through native setters (`Decal.SetMaterial`,
  `Audio.SetSound`).
- A new component field that names an asset is an `AssetHandle<T>`, bound with `bind_asset_handle<T>` in
  `Scene/Components.cpp` if the type is new, along with its `AssetType`, which is how the inspector and the
  MCP tools know what a field accepts. That reflects it as a UUID string in scene files, as an asset field
  in the inspector and as `readonly AssetId` in C#.

**Scene loading defers handle fields.** While a scene is read, a handle field only records its UUID
(`AssetRef::set_unresolved`) and queues itself in `Scene::pending_asset_refs`. `load_requested_assets`
loads every requested UUID in its existing order (models before their skeletons and clips, so no model
loads twice), then each queued field takes over the reference its load took, and each component is
marked modified once after its last field resolves. Any new path that deserializes components must end
in `load_requested_assets`, or its handle fields stay empty.

**Loads that finish on a worker appear at the next frame boundary.** Every payload enters the registry
through `AssetManager::publish_payload`. On the main thread it is published at once. On any other
thread it is staged on the record and queued, and `AssetManager::commit`, which `App::step` runs before
any module updates, publishes the queue in order, so children land before the parents that hold them.
While staged, `is_loading` is true and `is_loaded`, `get_*` and handles see nothing. A main-thread load
of a staged asset publishes it on demand, and a worker load of one just counts on the record, so
nothing is built twice. Worker code must not load an asset and expect to read it through the registry
before the next commit; it can use the slot-map id it built, as the model loader's mesh jobs do.
Registration is the exception: `register_asset`, `update_asset_path` and `create_asset` take effect at
once on any thread, because import results are used in the frame their job finishes.

**Unloads happen at the commit too.** An asset whose count reaches zero is queued, and the next
`commit` unloads it only if it is still at zero, so taking it again in the same frame keeps it, and a
payload read this frame outlives the frame. Until then `is_loaded` stays true. `delete_asset` is the
one path that unloads at once, because the record goes away with it. Tests that check an asset is gone
call `commit()` first.

**Bare UUIDs are still counted by hand.** Code that holds an asset by UUID instead of a handle takes
exactly one reference when it starts (`load_asset` does, unless `should_acquire = false`, even for an
already loaded asset) and gives exactly one back when it stops (`unload_asset`, which is just
`release_ref`). Never call the payload-level `unload_*` helpers
or erase from `asset_registry` to force an unload; that strands every other holder on a freed slot.

**Children are held by the loaded asset, not counted per holder.** A loaded asset keeps one `AssetRef`
on each asset its payload names (a material its textures, a model its materials, skeleton and clips, a
clip its skeleton, a particle system its material and mesh) in `AssetManager::child_refs`.
`hold_children` takes them when the asset is published (after a load, in `publish_model` and
`publish_animation`), and `drop_children` gives them back after it unloads, outside every lock.
`acquire_ref`/`release_ref` count only the asset itself.

- A new asset type that references other assets adds its children to `child_uuids`, the one place that
  lists them.
- Code that writes child UUIDs into a loaded payload loads the new children without a reference, then
  calls `hold_children`, which takes the new set before giving back the old, so a child that stays never
  drops to zero. `set_material`, `edit_particle_system` and the material inspector work this way.
- Payload structs keep their child UUIDs as plain data: `Material` and `AnimationClip` double as load
  info, sidecar contents and ResourceCompiler values, where a handle would take references wherever it
  is copied (and ResourceCompiler has no `App` to take them from). Don't put handles in payloads.

### Rendering

The renderer uses `vir`, the C++ render graph, with a bindless descriptor set held by `RenderContext`.
vir lives in its own repo (`oxylusengine/vir`) and ships as the `vir` package in the oxylus xmake-repo,
pinned by commit. To pick up a vir change, push it, add a version to that package, then bump the `vir`
version in `xmake/packages.lua`. `Renderer` owns shared resources and pipelines. `RendererInstance` caches
compile-once `vir::Program`s in an LRU keyed by `FrameShape`. Extents, feature switches and injected
stage names determine the shape. Passes record directly into a `vir::Module`; each cached program's
`PreparedFrame` holds its variable IDs, while `FrameData` holds current host data. `FrameRecording` is
plain recording data: the shape, prepared variables and resource values. Passes receive the Module
explicitly and declare variables where they record their uses; there is no separate declaration phase.
Repeated culls reuse their existing IDs, while indexed mip/volume inputs keep distinct IDs. Before each
execution, `bind_frame` and the pass groups' `bind_*_variables` fill those variables with `Program::set` / `set_bytes`,
then submit through `RenderContext::execute`. Setting an absent variable is a no-op; guard staging
allocations and optional feature calculations with `has_variable` so unused inputs allocate nothing.
Callbacks declared with a body read current state during execution, never copies captured when recording. `OX_DUMP_IR=1` logs each newly
compiled scene program.

Write render-graph resource declarations directly at their use sites, including their extent, format,
usage and name. Do not wrap module calls in pass-through helpers or lambdas that hide those parameters.

Every pass declares the precise stage-specific `vir::Access` for every resource it touches, including
buffers read through device addresses. vir derives synchronization from these declarations and does
not compare them with shader layouts. Use `Module::mip` and `subrange` for independent subresources.
Dynamic draw lists and scattered uploads use `record_from` callbacks with declared accesses.

Persistent resources use strong slot-map IDs and retire through `RenderContext`. Destroy requests
remove them from lookup immediately. Seal retirements with the final successful frame submission
ticket, then collect them after that ticket completes. Readbacks poll `is_retired(ticket)` and
invalidate mapped memory before reading. Frame counts are not evidence of GPU completion.

Shaders are Slang (`Oxylus/src/Render/Shaders/`, editor-only ones under `Shaders/editor/`). They are
**not** compiled by name discovery: every shader program must be declared in a TOML manifest —
`OxylusEditor/Assets/engine.toml` and `editor.toml` — listing `name`, `path`, `entry_points`, and
`bindless`. The `ox.compile_shaders` xmake rule (`xmake/rules.lua`) feeds each TOML to `rcli`, which
produces `engine.oxpack` / `editor.oxpack` next to the binary. At runtime `Renderer::init` unpacks
`engine.oxpack` and calls `RenderContext::create_pipeline` for each entry. ResourceCompiler stores
Slang reflection with each entry point. The runtime consumes that layout without parsing SPIR-V.
**Adding a shader means
editing the TOML**, and the rule parses the TOML to register `.slang` files as build dependencies.

**GPU-visible types are written once.** `Oxylus/include/Render/GPU/Shared.hpp` holds every struct,
enum, and constant that both C++ and Slang read, in Slang spelling (`f32x3`, `u32x2`, `mat4`), and
`Render/GPU/Prelude.hpp` aliases those to glm for C++ and supplies `OX_CONST`, `OX_PTR(T)` (a `u64`
device address in C++), and `OX_BITMASK`. Slang sees it only through `Shaders/shared.slang` (a legacy
module, so everything is public), which `scene`, `gpu`, `particles`, `ddgi`, and `fsr3` re-export;
never `#include` the header from another shader. Shader-side methods go in `extension` blocks in the
`.slang` files, and C++-only helpers stay in `Scene/SceneGPU.hpp`. No `bool` fields and no field that
exists on only one side. The `GPULayoutCheck` target runs `rcli --gpu-layout` over Slang reflection
and static_asserts every field's offset and size, so a layout mismatch is a build error.

`RendererInstance.hpp` defines the frame structure: a fixed `RenderStage` enum (Initialization,
Culling, VisBufferEncode/Decode, Forward2D, Lighting, PostProcessing, Atmosphere, Debug, FinalOutput)
into which callbacks are injected via `StageDependency{target_stage, Before/After, order}`.
Injected callbacks record once per shape and store variable IDs through `RenderStageContext::variables`
in `PreparedFrame::stage_variables`. The optional bind hook receives that stage's variables before each
execution; register it with `add_stage_before/after(stage, name, record, bind, order)`.
`RenderStageContext` passes named `vir::ValueID`s between stages, with a
`SharedResources` tier that persists across stages. Pass implementations live in
`Oxylus/src/Render/Passes/`. The editor caches its acquire, ImGui and present Program per swapchain
generation. Panels render into persistent textures exported at `FragmentSampled` before the UI reads
them on the same graphics queue. Games call `App::render_scene(scene, draw_ui)` from their update
module after ticking the scene. It renders into an App-owned persistent target and presents through
a Program cached per swapchain generation. The optional callback draws ImGui inside its frame.
`VK_NOT_READY` means the window is minimized, other errors propagate to the caller.

Rendering is configured through the CVar system (`Utils/CVars.hpp`): `RendererCVar` is **per-scene**
(serialized with the scene), while `ContextCVar` is global and persisted to `context_config.toml`.

### Scripting

Every scene script implements `SceneScript` (`Scripting/SceneScript.hpp`). `Scene` keeps them in
`scripts`, keyed by `ScriptKey`, the script's C# type name. It forwards
`on_add`/`on_remove`, `on_scene_start`/`stop`/`update`/`render`, `on_scene_fixed_update` once per
physics step, `on_contacts` with the contacts buffered during a step and handed over on the main
thread after it, and body activations. Scene JSON lists them under `"scripts"` as `{ "type": ... }`
entries.

C# scripting lives in `OxylusScriptingDotNet/` behind the `csharp` option (`OX_DOTNET`); the
`DotNetScripting` module hosts CoreCLR in the editor and a NativeAOT library in shipped games, over the
blittable ABI in `DotNetAbi.hpp`. Oxylus doesn't link it, so it plugs in through `SceneScriptHost`
(`Scene::set_script_host`): every scene gets the host's runtime, which attaches the scene's world and
gets each hook before the scene's scripts, and `Scene::add_script_type` asks the host for C# scene
scripts by name. A `ScriptComponent { type_name }` puts a C# behaviour on an entity while the scene
runs.

The editor's Scripts menu attaches a debugger (`Debugger.Launch`, the system's just-in-time debugger) or
holds Play until one attaches, and opening a project writes a VS Code `.vscode/launch.json` unless it
has one, and rewrites the Rider `.run/Oxylus Editor.run.xml` that launches this machine's editor. While a debugger is attached `CSharpScripts` caps the frame step, so a stop at a breakpoint
doesn't reach scripts as one long frame.

## Conventions

- `namespace ox` for everything in the engine and editor.
- **Never use an anonymous namespace** — not in `.cpp` files, not anywhere. There are zero of them in
  this codebase and it stays that way. A file-local helper is just a plain (or `static`) free
  function written inside `namespace ox`, placed **at the top of the `.cpp`**, above the member
  function definitions that use it. Don't wrap helpers in `namespace {}`, don't add a nested
  `namespace detail`, and don't reach for one to "hide" a symbol.
- Short numeric typedefs from `Core/Types.hpp` are global: `u32`, `i64`, `f32`, `usize`, `c8`, ...
  Prefer these over `uint32_t`/`float`.
- **Spell floating-point literals with a digit after the decimal point.** Write `0.0f`, `1.0f`,
  `32.0f`, and `-1.0f`; never use shorthand forms such as `0.f`, `1.f`, `32.f`, or `-1.f`.
- **Only use built-in `SV_*` semantics in Slang stage interfaces.** Keep required system-value
  semantics such as `SV_Position`, `SV_VertexID`, `SV_InstanceID`, and `SV_Target0`, but leave
  ordinary varying fields unannotated. Do not add custom semantics such as `: UV`, `: COLOR`,
  `: MAT_INDEX`, or similar names.
- **Keep comments casual.** Start comment text with a lowercase letter and omit sentence-ending
  punctuation: write `// word, word`, not `// Word, word.`
- **Trailing return types everywhere.** Every function, member function, lambda with a non-obvious
  result, and free function is written `auto foo(...) -> T`, never `T foo(...)`. This holds for
  `void`, for constructors' helper factories, for static functions, and for declarations in headers —
  no exceptions. Non-static member functions additionally take an **explicit object parameter**:
  `auto foo(this Scene& self, ...) -> void`, and the body uses `self.` rather than implicit member
  access. Use `this const Scene& self` for read-only methods and `this Self& self` in templates
  where deducing constness is wanted (see `Memory/SlotMap.hpp`).
- `ox::option<T>` / `ox::nullopt` (`Core/Option.hpp`) instead of `std::optional`. For enums with an
  `Invalid` member and for unsigned/float types it collapses to a flag-value representation with no
  extra storage — hence the `enum class XxxID : u64 { Invalid = max() }` pattern everywhere.
- Recoverable failure: `std::expected<void, std::string>`. Programmer error: the `OX_*` macros.
- Logging/assertion macros from `Utils/Log.hpp`: `OX_LOG_INFO/WARN/ERROR/FATAL/DEBUG/TRACE`
  (fmt-style), `OX_ASSERT`, `OX_CHECK_NULL/EQ/NE/LT/GT/LE/GE`. Backed by loguru.
- Profiling: `tracy/Tracy.hpp` is force-included into every Oxylus TU. Put `ZoneScoped;` at the top of
  non-trivial functions, `ZoneScopedN("name")` inside lambdas. No-ops unless `--profile=y`.
- Containers: `ankerl::unordered_dense::map` over `std::unordered_map`, `SlotMap` for id-addressed
  storage, `plf::colony` and `svector` are available.
- **Pass views, not containers.** A parameter that only reads a contiguous sequence takes
  `std::span<const T>` — never `const std::vector<T>&` (and never `const std::array<T, N>&` or a
  pointer+length pair). If the callee mutates elements in place, take `std::span<T>`. Likewise take
  `std::string_view` instead of `const std::string&` or `const c8*`. This applies to return types
  too when the storage outlives the call (`SlotMap::slots_unsafe` returns `std::span<T>`); return an
  owning `std::vector`/`std::string` only when the callee actually produces the storage. Take an
  owning container by value/rvalue only when you are storing it. Passing `const std::vector<T>&`
  where a span would do forces callers holding an array, `svector`, or subrange to copy.
- `OX_DEFER(...)` for scope cleanup (`Core/Base.hpp`).
- Formatting is enforced by `.clang-format` (2-space indent, 120 columns, `BlockIndent` brackets,
  one-arg-per-line binpacking). Run `clang-format -i` on files you touch.
- Warnings are aggressive (`allextra`, `pedantic`, `-Wshadow`/`-Wshadow-all`) though not fatal;
  shadowing in particular is treated as a bug here, so don't reuse names from an enclosing scope.

### Headers and includes

Oxylus is consumed as a **library**, so there is deliberately no precompiled header to hide include
cost — every include in `Oxylus/include/` is paid by every downstream TU that touches it. Treat
adding one to a public header as a real cost, and fix build times by fixing includes, never by
introducing a PCH.

- **Forward-declare in headers; include in the `.cpp`.** If a header only needs `T*`, `T&`, or a
  return type it never dereferences, declare `struct T;` instead of including it. Include the real
  header only where the definition is actually required.
- **`Fwd.hpp` per module** for things many headers need to name. `Networking/Fwd.hpp` is the model:
  strong ID enums, small POD structs, and opaque C typedefs (`typedef struct _ENetHost ENetHost;`)
  with no third-party include in sight. Add one when a module starts leaking its heavy header to
  name a handle.
- **Never pull a heavy third-party header into `Oxylus/include/`** — Jolt, ImGui, flecs,
  simdjson. Existing heavy includes such as the Jolt headers in `Scene/Scene.hpp` are debt,
  not a precedent to copy. Render headers should use `Render/Fwd.hpp` and `<vir/Fwd.hpp>`
  for IDs and opaque graph types. Include recording and execution headers at their use sites.
  Options, in order:
  forward declaration, an opaque handle/pimpl, moving the member to the `.cpp`, or — when the
  library can't be forward-declared at all — **making the signature a template parameter declared in
  the header and explicitly instantiated in the `.cpp`** next to the definition. That last trick is
  how simdjson was removed from the public headers (it ships only as a 122k-line amalgamation whose
  `ondemand` namespace is macro-selected per architecture), and it works even with explicit object
  parameters (`this const T& self`).
- **Watch the hub headers.** `Render/RenderContext.hpp`, `Asset/Texture.hpp`, `Scene/Scene.hpp`,
  `Core/App.hpp` and, editor-side, `Editor.hpp` reach most of the codebase — an include added there
  lands in nearly every TU. Before assuming a library is unavoidable, check whether it's arriving
  through one of these.
- **Include what you use** in `.cpp` files; don't rely on transitive includes from a header you
  happen to pull in. Ordering is handled by clang-format (`IncludeBlocks: Regroup`): `#pragma once`,
  then a block of `<...>` system/third-party includes, then a block of `"..."` project includes.
- Measuring: drive `build/compile_commands.json` with clang `-ftime-trace=<file>` (the
  `-ftime-trace-file=` spelling is rejected, and no trace is emitted under `-fsyntax-only`). Compare
  against a pristine `git archive HEAD` copy with both trees run interleaved — wall-clock drifts ~3%
  run to run, enough to invent or hide a win; total preprocessed bytes (`-E`) is a deterministic
  secondary metric. Measure current include costs before identifying the next header to remove.

### Allocation

Short-lived, scope-local scratch storage **never** goes on the heap. In descending order of
preference:

1. **`ox::memory::ScopedStack` (`Memory/Stack.hpp`)** — the default for anything temporary that
   stays inside one scope or function. Declare `memory::ScopedStack stack;` at the top of the scope
   and use `stack.alloc<T>()`, `stack.alloc<T>(count)` (returns a `std::span<T>`), `stack.alloc_n<T>(...)`,
   or the string helpers `format`, `format_char`, `null_terminate_cstr`, `to_utf8`/`to_utf16`/`to_utf32`,
   `to_upper`/`to_lower`. It bump-allocates from a per-thread stack and rewinds in the destructor, so
   it costs a pointer bump and no free. See `src/Asset/Texture.cpp`, `src/Render/Passes/CullGeometry.cpp` for the idiom.
   **The memory dies with the `ScopedStack`** — never return, store, or hand to a job/deferred
   callback a pointer, `std::span`, or `std::string_view` that points into it. It is also per-thread
   and non-movable: allocate on the thread that consumes it.
2. **`ankerl::svector<T, N>` (`<ankerl/svector.h>`)** — when the buffer has to outlive the scope, be
   returned, or be stored in a struct, but is usually small. Pick `N` to cover the common case; it
   only heap-allocates when it overflows. Examples: `NetPacket::parameters` (`svector<RPCParameter, 8>`),
   `NetworkManager::servers`, `AssetManager.cpp:434`.
3. **`std::vector<T>` / `std::string` / `std::make_unique` — worst case only**, when the size is
   genuinely unbounded or unknown, the storage is long-lived, or an API forces it. Reaching for
   `std::vector` as scratch inside a function is the thing this list exists to prevent.

### Types and encapsulation

- **Prefer `struct` with all-public data.** Unless a type genuinely needs to hide an invariant behind
  an interface, it is a `struct` with no private section — most of the engine (`Asset`, components,
  GPU mirrors, `RenderStageContext`, ...) is written this way. Reach for `class` only when the type
  is actually OOP-shaped: it owns a resource with a non-trivial invariant, or callers must not touch
  the raw state.
- **When a `class` is warranted, public comes first**, private after:

  ```cpp
  class Foo {
  public:
    // public methods

  private:
    // private member variables
  };
  ```

  (Some older headers still put `private:` first — follow the layout above for new types and when
  restructuring an existing one.)

- **Every ID is a strong enum**, exactly like the asset IDs. Never identify something with a bare
  `u64`/`u32`, an index, a `usize`, or a type alias — those silently interconvert and get passed to
  the wrong function. Declare:

  ```cpp
  enum class FooID : u8 { Invalid = ~0_u8 };  // pick the smallest type that fits the range
  ```

  Give it an explicit underlying type sized for what it actually identifies — a handful of things is
  a `u8`, don't pay for 64 bits out of habit. The one hard requirement is **`: u64` when the ID
  addresses a `SlotMap`**: `concept SlotMapID` (`Memory/SlotMap.hpp` — "ID must be an enum to
  preserve strong typing") constrains on the underlying type because the slot map packs version+index
  into those 64 bits. Always give it an `Invalid` member — that is what lets `ox::option<FooID>`
  collapse to a flag value with no extra storage.

  The slot-map-backed set is `ModelID`, `TextureID`, `MaterialID`, `SceneID`, `AudioID`,
  `TransformID`, `LightID`, `NetClientID`, `BufferID`, `ImageID`, `ImageViewID`, `SamplerID`,
  `PipelineID`. A new ID belongs next to the type it identifies.

- **No pass-through getters and setters.** `get_x()`/`set_x()` that only read or assign `x` are
  noise: make the member public instead. A setter earns its existence only by doing more than
  assigning — validating, marking dirty (`Scene::set_dirty`), re-uploading to the GPU, taking a lock,
  notifying observers. Same for getters: they exist to compute, resolve, or hand back a guarded view
  (`ReadGuard<T>`), not to launder a public field through a function call.

### Threading

- Graph recording, allocation and submission are serialized by the queue's submit mutex. Ticket
  waits run outside that lock. Finish all Program variable updates before execution and never mutate
  a Program while it is executing. Concurrent upload jobs use separate frame allocators and retain
  staging resources until their submission tickets retire. Persistent allocator bookkeeping is
  locked, but callers still control resource lifetime. Flush mapped uploads before submission and
  invalidate GPU-to-host mappings after completion.

- **Don't take a lock you don't need.** Lock-free atomics beat any mutex — if the shared state is a
  counter, a flag, an index, or anything else a single `std::atomic` / `std::atomic_ref` operation
  can carry, use that and skip the mutex entirely. `Asset::acquire_ref`/`release_ref`
  (`++std::atomic_ref(ref_count)`), `JobManager`'s `active_jobs`/`pending_jobs`, and `EventSystem`'s
  `shutdown_` flag are the shape to copy. Pick the weakest memory order that's actually correct
  rather than defaulting to `seq_cst` out of caution — but if you can't justify the ordering, say so
  and use `seq_cst`.
- **When a lock is genuinely needed, `std::shared_mutex` is the default.** Don't reach for
  `std::mutex` for data that is read concurrently, which is most shared state here.
  `std::mutex` is fine where the critical section is provably write-only and never contended by
  readers — that's a judgement call, not a violation.
- **`std::shared_lock` for reads, `std::unique_lock` for writes.** Never `std::lock_guard` or
  `std::scoped_lock` — they can't express the shared case and mix badly with the rest of the code.
  Take the narrowest lock the operation needs; a function that only observes state takes a
  `std::shared_lock`. Existing examples: `Memory/SlotMap.hpp`, `Core/JobManager.hpp`,
  `Utils/CVars.cpp`.
- **Return `ReadGuard<T>`, not a bare `T*`/`T&`, from any accessor that hands out
  mutex-protected data.** `ReadGuard` (`Memory/ReadGuard.hpp`) bundles the pointer with the shared
  lock, so the caller cannot observe the value without holding the lock. Returning a raw pointer
  after unlocking is a data race and is not acceptable, even "just for reads".
- `ReadGuard` is move-only and holds a `lock_shared()` for its whole lifetime: **don't store one
  past its use site** (never as a member, never in a container), don't hold one across a frame
  boundary or a job boundary, and drop it (scope it, or `reset()`) before taking any other lock so
  the ordering stays acyclic. Copy the value out with `guard.copy()` if you need to outlive it.
- When the accessor must _search_ before it knows what to return, lock first and construct the
  guard with `ox::adopt_lock` — the two-argument constructor locks itself and would be a TOCTOU
  window. Unlock manually on the failure paths and return a default-constructed (null) guard:

  ```cpp
  auto AssetManager::get_asset(this AssetManager& self, const UUID& uuid) -> ReadGuard<Asset> {
    self.registry_mutex.lock_shared();
    const auto it = self.asset_registry.find(uuid);
    if (it == self.asset_registry.end()) {
      self.registry_mutex.unlock_shared();
      return {};
    }
    return ReadGuard<Asset>(self.registry_mutex, it->second.get(), adopt_lock);
  }
  ```

- Always check the guard (`if (!guard) ...`) before dereferencing; a failed lookup yields a null
  guard, not an exception.

## MCP server

The editor hosts an MCP server (Streamable HTTP on 127.0.0.1, default port 7780) that lets agents drive it. The
code lives in `OxylusEditor/src/Mcp/`: `McpHttp.cpp` is the only file that includes httplib, `McpProtocol.cpp` is
JSON-RPC and the MCP methods, and tools sit in `Mcp/Tools/*.cpp`. `OxylusMcpBridge/` builds `oxmcp`, a stdio proxy
to that endpoint with `--launch` and `--selftest`, and it must never link the engine.

- **One copy of every operation, on the type that owns it.** Panels and tools call the same code. Scene lookups
  belong on `SceneManager`, opening and saving scenes on `Editor`, camera, gizmo, pick and capture on
  `ViewportPanel`, raycasts on `Scene`, serialization on the asset type. `OxylusEditor/src/Actions/` holds only
  multi-step edits that no single type owns, such as undoable entity and component edits, file moves that carry
  sidecars, project creation and play/stop. Never add a function that only forwards to another one. Before
  writing a helper, look for an existing one in the engine and extend it.
- Action errors are shown to the person in the editor too, so they never name MCP tools. Tools add MCP hints.
- **Tools run on the main thread** in `McpServer::pump`, at the top of `Editor::update`. The HTTP thread only parses
  and queues, never touches the scene. Work that outlasts a frame returns `McpResult::pending` with a poll.
- **Scene mutations go through `EditTransaction`** so they land in the undo history as one step.
- **A tool's arguments are a plain struct with one `declare`** (`Mcp/McpArgs.hpp`), which the JSON schema, the
  defaults in it and the parser all come from. Handlers get parsed values, so use a typed member and never look at
  JSON by hand: `SceneArg`, `flecs::entity`, `flecs::id`, `UUID`, `ExistingPath` and `ProjectPath` are in
  `Mcp/McpRefs.hpp`, enums need an `ArgEnum`. Unknown arguments, wrong types and values out of range are errors.
- Agents read and write components in the friendlier form of `Mcp/McpComponentCodec.cpp`. It translates to what scene
  files use, and `Scene::json_to_component` applies it.
- **The agent cursor (`Mcp/AgentCursor.hpp`) shows where a tool acts.** An argument struct with an `aim` says where that
  is, and `pump` holds a tool that isn't read-only back until the cursor got there, at most 0.9 s. Give every new tool
  that edits something on screen an `aim`. A panel that draws items for entities or files calls `mark_item` after
  each, which is how the cursor finds them. `editor.mcp_cursor` turns it and the waiting off.
- Undo of component edits restores snapshots in scene JSON (`ComponentSnapshot` in `Utils/Command.hpp`), so asset
  references are counted by the handles and no command holds component bytes.
- `StringUtils::escape_str` emits JSON escapes (`\u00xx`), not C ones, so it is safe for `JsonWriter` and the
  discovery file.
- Guides for `editor_guide` are markdown in `OxylusEditor/Assets/Mcp/guide/`, the thin agent skill is
  `OxylusEditor/Assets/Mcp/skills/oxylus-editor/SKILL.md`. The `Tools > MCP` menu copies client config and installs
  both into a project, only for files that are absent. `OxylusEditor --project <file.oxproj>` opens a project at start.

## CI

`.github/workflows/xmake.yaml` builds Windows/msvc, Windows/clang-cl, Linux/clang-23, and
macOS/mac-clang (homebrew LLVM, not Apple Clang) in both debug and release with `--tests=false`,
then `xmake build -a` and `xmake install`. It does **not** run tests, so verify tests locally.
