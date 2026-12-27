# Render tests

The render graph is the separate `gir` package ([exdal/gir](https://github.com/exdal/gir)) with tests of its own. These
cover what the engine builds on it.

- `TestEngineShaders` reads the shader packs of the build and checks that every pipeline's stages agree on their
  descriptors. It needs no device.
- `TestRenderContextGPU` creates every pipeline of the shader packs, records an engine pass over more frames than are in
  flight, and checks that queued uploads and upload modules work while a frame records.
- `TestGameFrameGPU` runs a scene through `App::render_scene`, the frame a shipped game draws.
- `TestSceneRenderGPU` draws small scenes and reads the pixels back: depth, culling, every debug view, that edits to the
  scene reach the GPU, what the sun, lights, sky, atmosphere, ambient occlusion, eye adaptation, bloom, color grading,
  lens effects and FXAA do to it, what debug shapes look like in front of and behind a mesh, how glass and water tint,
  blur and bend what is behind them, that what blends needs no order, that both are lit like what is opaque, that cached
  shadows look the same as freshly drawn ones, that contact shadows find what those miss, that occlusion culling leaves
  out what is hidden without changing a pixel, what order sprites and particles are drawn in, how particles are born,
  move, age and die, that skinned meshes, their shadows and their motion vectors follow the pose, that mirrors, glossy
  surfaces and glass show what is on screen and the sky where that ends, that a target may have any size, that the image
  the editor picks and outlines entities by agrees with the picture, and that mesh shaders draw the same as vertex
  shaders.
- `TestHiZGPU` checks every level of the depth hierarchy that culls against the CPU, at sizes that aren't powers of two,
  tiny or much wider than high.
- `TestRmlRenderGPU` (`tests/UI`) and `TestModelLoadGPU` (`tests/Asset`) read back what the UI draws and what the model
  loader uploads.

The GPU ones derive from `GPUTest` (`tests/GPUTest.hpp`), which makes the engine's own device on a window of SDL's
offscreen driver and skips without a Vulkan device. An error in the log fails the test. `OX_GPU_VALIDATION=1` turns on
Vulkan validation, whose errors end up in that log too. `OX_MESH_SHADERS=0` draws with vertex shaders on a device that
has mesh shaders, so run them once with and once without after a change to either.

```sh
xmake build TestRenderContextGPU
xmake test 'TestRenderContextGPU/*'
OX_GPU_VALIDATION=1 ./build/linux/x86_64/debug/TestRenderContextGPU
```
