# Standalone renderer extraction: engineering handoff

November 24, 2026. Owner and decision maker: Lynn Cole (`lynncoleart`).

## User intent

Lynn chose the larger renderer-extraction project to obtain ownership, control and
an independently maintainable renderer. Menchie Maker's current editing path has
latency and incomplete UI workflows. A Godot viewport trial is promising, but the
new project is specifically an extraction, not adoption of the whole Godot app.
The UI foundation and Makeup Lab workflow are managed in the original session.

The user will manage this new session. Start with a bounded dependency audit and
first-build plan. Report findings and commit the audit; do not silently turn the
initial audit into an open-ended full engine port.

## Baselines and local references

- Godot: `4.7.2-stable`, exact source revision
  `ed1daf0bf001b61586d9930840f2f1394092c079`.
- Source: <https://github.com/godotengine/godot>.
- Cerebus trial: sibling checkout `../cerebus`, commit
  `93a75c2ed00567a75c5f7a3c5f441853c5175435`.
- Trial code/instructions: `../cerebus/experiments/godot_viewport/README.md`.
- Trial evidence: `../cerebus/migration/godot-viewport/README.md` and `summary.json`.
- Qualified machine: Linux x64, RTX 4070, NVIDIA driver 580.196.07.
- Installed reference executable, when available locally:
  `~/.local/share/menchie-maker/tools/godot-4.7.2/Godot_v4.7.2-stable_linux.x86_64`.

Read the trial as a behavioral reference. Cerebus contains separate license
notices, including an AGPL notice. Do not assume its implementation can be copied
into this MIT repository. Author the extraction harness independently and verify
licenses before reusing any code. Godot source is the primary permissive upstream.

## What the trial established

At 640x640 on the qualified machine, Godot diagnostic paint frames measured about
24 ms. The current Studio synthetic hierarchical paint path measured about
366 ms, including roughly 256 ms in full-tile composition/upload. Rendering
techniques, lighting and display transforms differed, so these are editing-path
measurements, not equal-quality rendering benchmarks.

The prototype slider bridge starts the native executable, reads a project and
exchanges JSON per update. That took roughly 396–415 ms, followed by 244–266 ms
background mesh/collision preparation and a 14–16 ms main-thread installation.
Persistent interfaces and incremental updates are required; this process bridge
is not the production design. Painting in the trial is a disposable UV diagnostic
and bypasses the actual layer compositor and tablet/brush libraries.

Both bases' native render vertices and explicit picking triangles matched exactly
before/after facial edits. Packed-normal dot products exceeded 0.9999997.
Godot's `Mesh.get_faces()`/triangle-mesh convenience cache rounded positions;
explicit raw picking triangles avoided that precision loss. Preserve this lesson
and independently verify the pinned source behavior before choosing an API.

## Architecture boundary

Application SceneTree/Node lifecycle is not needed for the renderer library.
A rendering scene is still needed: instances, lights, cameras, transforms, bounds,
visibility and resource lifetimes. Retain the rendering scenarios, culling and
render-pass machinery initially; replacing them is a separate substantial task.

Zig owns actors, clothing, props, parenting, animation, project files and authored
layers. It supplies resolved world transforms, bone matrices, morph weights and
changed texture regions. The renderer consumes those through a narrow ABI.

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
- Use procedural/synthetic public fixtures. The user's UMA models and `.cerb`
  snapshots stay local unless separately authorized for publication.

## Explicitly outside this initial project slice

Menchie Maker's UI rewrite, layer overflow menus, preset tint fixes, CPU layer
compositor optimizations, CNN training, animation timeline/curve editor, and a full
Godot-to-Zig port. Preserve the original application's renderer while extraction
is evaluated. Those workstreams can integrate through the eventual ABI.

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
