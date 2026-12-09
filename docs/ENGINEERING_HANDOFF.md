# Standalone renderer extraction

libforward provides an independently buildable Forward+ renderer for host
applications. It keeps render-scene management and the Vulkan RenderingDevice
behind a C ABI. The host owns application and document state.

The [Linux build guide](STANDALONE.md) uses the public Godot revision recorded
in [upstream.json](../upstream.json). The [reference harness](FIRST_BUILD.md)
generates its own PBR scene and compares stock Godot with libforward. The
[synthetic deformation test](STANDALONE.md#deformation-and-vulkan-image-handoff)
checks float32 positions and packed shading attributes.

## Architecture boundary

Application SceneTree/Node lifecycle is not needed for the renderer library.
A rendering scene is still needed: instances, lights, cameras, transforms, bounds,
visibility and resource lifetimes. Retain the rendering scenarios, culling and
render-pass machinery initially; replacing them is a separate substantial task.

The host owns hierarchy, animation and authored data. It supplies resolved
world transforms, bone matrices, morph weights and changed texture regions
through the C ABI.

Initial implementation can remain C++ with a C ABI. Independent ownership/builds
come first. Assess an incremental Zig port later rather than attempting a
big-bang translation before an extracted baseline exists.

Retain Forward+ shading, GPU skinning/morph support, materials, lighting, shadows,
normal maps, transparency/cutouts and required shader compilation/caching.
RenderingDevice alone is lower-level graphics infrastructure and does not supply
the complete Forward+ renderer we want to borrow.

## Initial audit deliverables

1. Authenticate and record the pinned upstream checkout, notices and toolchain.
   Put upstream source/cache in an ignored directory or outside this repository;
   do not initially commit the full engine history or a generated build tree.
2. Trace the required closure from RenderingServer/Forward+ through RenderingDevice,
   Vulkan/platform setup, shader machinery, resources/handles, memory, threading,
   type registration and required initialization/singletons.
3. Classify each dependency as keep, replace, removable or unresolved, with source
   paths and reasons. Distinguish runtime usage from compile/link dependencies.
4. Propose a minimal build target and lifecycle: initialize, create/update/free
   resources, render, synchronize/present as needed, shut down cleanly.
5. Identify host presentation options: native surface or GPU texture/native image
   handoff with explicit ownership and synchronization. Avoid compulsory CPU
   framebuffer readback on every interactive frame.
6. Record a phased plan, concrete acceptance checks, uncertain cut points and the
   first synthetic scene that will prove the build boundary.

## First buildable milestones

A. Build a small independently launched synthetic scene against a pinned stock
reference, capturing geometry/material images and timing scope.

B. Build the extracted renderer library and a small host without Godot's editor,
scripting, UI, SceneTree or application main/startup. Explicitly initialize only
retained support infrastructure. A hidden full engine dependency does not satisfy
this milestone. Run the synthetic scene and compare against A.

C. Add the C ABI and a Zig host with mesh upload, camera/light changes, textures,
material creation, incremental geometry, skinning/morph inputs and dirty texture
patches. Keep Godot types and global engine lifecycle out of the public API.

D. Qualify surfaces, shutdown/reinitialization, errors, GPU resource lifetime,
precision, normals/cutouts and sustained editing on real hardware. Later qualify
Windows/macOS; initial Linux results are not cross-platform qualification.

## Candidate ABI responsibilities (not a frozen signature list)

- Renderer creation/destruction, device/capability reporting and explicit errors.
- Mesh buffers, index ranges, morph targets, skinning data and incremental updates.
- Texture creation and dirty-region updates, with explicit format/color space.
- Materials and shader/cache lifetime, normal-map convention and roughness/metallic.
- Instance handles, resolved transforms, visibility, light and camera state.
- Frame submission, render target/native surface handling and synchronization.
- Clear ownership, lengths, units, threading guarantees and handle invalidation.

Use arrays/plain structs and opaque handles. No Godot classes, Variant, StringName,
Node, project filesystem assumptions or script callbacks should cross the ABI.

## Acceptance and limits

- Build the library and host without the full Godot application entrypoint.
- Produce a dependency manifest proving what remains linked and initialized.
- Preserve float32 geometry; target render/pick error below 1 micrometre for the
  synthetic tests. Quantization must be explicit and justified, not accidental.
- Qualify PBR/normal/cutout/shadow behavior with reference scenes. Do not substitute
  a simpler shader and call that renderer parity.
- Use persistent resources and bounded updates; do not rebuild complete scenes,
  reparse projects or spawn a process on each brush dab or slider tick.
- Record update/submit/GPU/fence/readback scopes separately. Headless tests cannot
  establish GPU performance; raster/path-tracing differences must be disclosed.
- Test repeated initialization/shutdown and resource release. Keep new work
  committed, with honest milestone status and reproducible commands.
- Use reproducible synthetic fixtures for public tests. Optional asset-driven
  examples take user-supplied models.

## Primary references

- <https://docs.godotengine.org/en/stable/tutorials/performance/using_servers.html>
- <https://docs.godotengine.org/en/stable/classes/class_renderingserver.html>
- <https://docs.godotengine.org/en/stable/classes/class_renderingdevice.html>
- <https://docs.godotengine.org/en/4.6/engine_details/development/compiling/optimizing_for_size.html>
- <https://docs.godotengine.org/en/stable/about/faq.html#is-it-possible-to-use-godot-as-a-library>
- <https://godotengine.org/license/>

Upstream supports bypassing the scene system; stock builds still compile it.
LibGodot embedding is experimental. These are useful audit references and possible
intermediate tools, not proof that standalone extraction has been accomplished.
