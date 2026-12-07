# Forward+ dependency audit and first build

November 24, 2026

The first build is a synthetic stock Forward+/Vulkan reference on Linux x86-64.
The first extracted build should produce a shared C++ library and a small native
host that renders the same scene to an offscreen Vulkan image. Keep the 3D
rendering scene, culling, shader compiler and GPU resource machinery. Use the
stock reference to isolate changes introduced by the extraction.

This audit verifies the source pin and traces the source and build rules. The
translation-unit closure, startup sequence and surface-free rendering path still
need compile, link and real-GPU verification.

## Source, notices and toolchain

- The official remote advertises `refs/tags/4.7.2-stable` directly at
  `ed1daf0bf001b61586d9930840f2f1394092c079`. A depth-one fetch and detached
  checkout matched it, with tree `8cce5a783df3eb396336ecfb9331aaab0c172807`.
  `git fsck --full` passed. GitHub reports a verified commit signature under
  key `8C6E5FEB5FC03CCC`. Signature trust was checked through GitHub.
  [Official release](https://github.com/godotengine/godot/releases/tag/4.7.2-stable) ·
  [Pinned commit](https://github.com/godotengine/godot/commit/ed1daf0bf001b61586d9930840f2f1394092c079)
- The repository copy of `LICENSE.txt` matched byte for byte.
  SHA-256 of `LICENSE.txt` is
  `b0435e3b3e4e55238f05f4b306f30524a1b2e20147810d436eaa554fa6855c80`
  and of `COPYRIGHT.txt` is
  `cb1980c88089573bcacd7221d777c689bb8bbd778799f24c27fca0fe5f774d6d`.
  When distributing source or binaries, inventory the actual retained files
  against `COPYRIGHT.txt`, preserve per-file headlines and component notices,
  and include assets embedded by generators. In particular,
  `thirdparty/re-spirv/LICENSE` is a separate component notice. The LTC
  generator credits Eric Heitz. Confirm the provenance and redistribution terms
  of the two exact DDS inputs under `servers/rendering/storage/ltc/` before
  redistributing them or the generated table.
  [Godot attribution file](https://github.com/godotengine/godot/blob/ed1daf0bf001b61586d9930840f2f1394092c079/COPYRIGHT.txt) ·
  [LTC generator](https://github.com/godotengine/godot/blob/ed1daf0bf001b61586d9930840f2f1394092c079/servers/rendering/storage/make_ltc_lut.py)
- Observed locally were GCC 13.3.0, Python 3.12.3, CMake 3.28.3, Ninja
  1.11.1, Zig 0.16.0, Xvfb, the Vulkan loader and an RTX 4070 reported by
  `nvidia-smi` with driver 580.196.07. SCons was absent from PATH and the
  system Python. The pinned `SConstruct` requires SCons 4.4 or later and Python
  3.9 or later, uses GNU C++17 on Linux, and defaults to single precision. Pin a
  SCons version in an isolated environment if using the stock source build.
- The installed stock executable reported `4.7.2.stable.official.ed1daf0bf`.
  Its observed executable SHA-256 is
  `8d106cbe6144c2dc7e881d61d2429c1a8a76e6b22ef48bd5e48dcf934953f71e`.
  This records local identity. For a fresh reference install, verify the
  release archive against upstream's published checksum.
- Read the Cerebus viewport README and timing/geometry summary at
  `93a75c2ed00567a75c5f7a3c5f441853c5175435`. Its timings and geometry
  checks inform the fixture, with no source or assets copied and no changes to
  Cerebus. Its roughly 24 ms GPU-backed update-to-render-fence figure includes
  work outside the GPU timestamp scope and is context for the trial only.

To reproduce the source verification from the extraction root:

```sh
src=$(mktemp -d /tmp/scoundrill-upstream.XXXXXX)
git init -q "$src"
git -C "$src" ls-remote https://github.com/godotengine/godot.git refs/tags/4.7.2-stable
git -C "$src" fetch --depth=1 https://github.com/godotengine/godot.git refs/tags/4.7.2-stable
git -C "$src" checkout -q --detach FETCH_HEAD
test "$(git -C "$src" rev-parse HEAD)" = ed1daf0bf001b61586d9930840f2f1394092c079
git -C "$src" fsck --full
cmp third_party/godot.LICENSE.txt "$src/LICENSE.txt"
sha256sum "$src/LICENSE.txt" "$src/COPYRIGHT.txt"
```

Keep the checkout and generated files outside this repository or in an ignored
cache. Remove the temporary checkout after use.

## Runtime path and build closure

The paths below are relative to the pinned Godot source tree. **Keep** identifies
the implementation to carry into the first extraction. **Replace** identifies
responsibilities for the extraction's own code. **Removable** identifies
functions outside the accepted feature set, with the work required to exclude
their objects. **Unresolved** identifies breaks that need a build or runtime test.

| Dependency | Classification and evidence |
| --- | --- |
| 3D rendering scene | **Keep.** `servers/rendering/renderer_scene_cull.cpp` owns scenario, camera and instance RIDs, dirty instance state, spatial/frustum/visibility culling and shadow-caster selection. `render_camera()` builds camera data and dispatches through `_render_scene()` into `renderer_rd/renderer_scene_render_rd.cpp` and `renderer_rd/forward_clustered/render_forward_clustered.cpp`. Keep `rendering_light_culler.cpp`, render scene buffers, camera attributes, environment, clustered light lists, material passes, shadow atlases and their storage under `servers/rendering/storage/` and `renderer_rd/storage_rd/`. |
| Server façade and frame scheduling | **Replace** the broad application-facing façade with an internal C++ façade for initialization and frame orchestration. Use `servers/rendering/rendering_server_default.cpp` `_init()`, `_draw()` and `_finish()` as the ownership and ordering reference. Keep the needed types/enums, `rendering_server_globals.h`, invalidation hooks and mesh packing semantics initially. Audit live singleton and macro references before removing either server translation unit. `RenderingServer::init()` in `rendering_server.cpp` defines renderer defaults that must be supplied even when the façade is bypassed. |
| Viewport, canvas and display | **Replace** with one offscreen 3D view, a stable view RID or mapped equivalent, render target, current/previous camera data, viewport flags and shadow atlas. Use `renderer_viewport.cpp` `_draw_viewport()` and `_draw_3d()` to preserve buffer sizing, clear and camera setup. `RendererSceneCull::_render_scene()` accesses previous camera data via `RSG::viewport` for a valid view RID. RD mesh and particle storage query viewport motion-vector demand. **Removable** after those seams are split are CanvasCull, CanvasRenderRD, screen blits/boot images and display-server window/UI code. `renderer_compositor_rd.cpp` currently constructs canvas, calls it in `begin_frame()` and links Mobile and display code. Selecting Forward+ and disabling canvas drawing leave those dependencies present in the stock object. |
| GPU API | **Keep** `servers/rendering/rendering_device.cpp`, `rendering_device_graph.cpp`, `rendering_context_driver.cpp`, `rendering_device_driver.cpp`, RD shader containers, concrete context/device driver under `drivers/vulkan/`, and the required allocator, descriptors, queue/fence and deferred-destruction machinery. Driver build inputs include bundled Vulkan headers, Volk, VMA and re-spirv per `drivers/vulkan/SCsub`, plus the host Vulkan loader/ICD. **Replace** device selection and configuration with explicit host options and a strict Forward+ capability check. Stock `RendererCompositorRD` falls back to Mobile when fewer than 48 textures per shader stage are available. The extraction should fail clearly on that condition. |
| Platform | **Replace** engine startup with a small POSIX/Linux adapter for logging, timing, processor count, filesystem, render-method settings and render-thread identity. Start from the responsibilities of `core/os/os.cpp`, `drivers/unix/os_unix.cpp`, `file_access_unix.cpp` and `dir_access_unix.cpp`. `OS_Unix` supplies partial implementation of abstract `OS`. `platform/linuxbsd/os_linuxbsd.cpp` and the X11/Wayland display server constructors are references for device setup. **Unresolved** is how much Unix OS code can be linked cleanly without its unrelated process/network services. |
| Shader generation and compilation | **Keep** `glsl_builders.py`, the required `renderer_rd/shaders/**/SCsub` generation rules, `shader_include_db.cpp`, `shader_language.cpp`, `shader_compiler.cpp`, RD `material_storage.cpp` and `shader_rd.cpp`. Godot's spatial material shader language lowers to GLSL, with variant compilation workers invoking the glslang path through `RenderingDevice::shader_compile_spirv_from_source()`. Keep the compiler and its explicit process initialization/finalization from `modules/glslang/register_types.cpp`, SPIRV-Headers, SPIRV-Reflect and Vulkan shader serialization including SMOL-V and any linked codecs. Also generate `ltc_lut.gen.h` per `servers/rendering/storage/SCsub`. Material shaders are part of the renderer. They require no application scripting language runtime. |
| Caches | **Keep** shader variant reuse. **Replace** `user://` and `res://` cache setup in `renderer_compositor_rd.cpp` and `shader_rd.cpp` with explicit absolute paths or memory-only mode. `rendering_device.cpp` separately gates persistent pipeline-cache initialization on a main device with a window. **Unresolved** is enabling device-specific pipeline-cache persistence on the offscreen path. Cold build checks should work with an empty cache. Track warm-cache qualification separately. |
| Base types, resources and handles | **Keep** supporting portions of `core/math/`, `core/string/`, `core/templates/`, `core/os/memory.*`, `core/variant/`, `core/object/`, `core/io/image.cpp` and `core/io/resource.cpp`. The renderer uses vectors, `StringName`, `RID_Owner`, `Variant`, `Ref`, `Image` and callbacks internally. Pack `RenderingServerTypes::SurfaceData` and resource values behind the façade. **Unresolved** is the exact Object/Resource/ClassDB/Variant registration and link floor. `Resource` references `ResourceLoader`, `Image` references `ResourceUID`, and Object calls extension infrastructure. Lack of calls from host code does not make those link dependencies disappear. |
| Registration and settings | **Replace** `main/main.cpp`, `core/register_core_types.cpp` and `servers/register_server_types.cpp` as bootstrap entry points. Stock core setup initializes ObjectDB, StringName, CoreStringNames and Variant support and also registers unrelated classes, loaders and GDExtension support. Audit each retained renderer class and native callback for minimum registration. Keep a narrow internal `ProjectSettings` or compatible lookup initially for `GLOBAL_GET` and constructor defaults, with no project loading. `core/config/project_settings.cpp` itself names ResourceUID and ScriptServer. Engine frame count and GPU selection are consumed by RD and the culler. Replace these globals only after identifying their usages and lifetime requirements. |
| Threads and destruction | **Keep** `core/object/worker_thread_pool.cpp` for culling, shader compilation and background tasks, and the graphics driver's own worker/queue mechanisms. One host thread owns render calls for the first build. The extra server pump in `rendering_server_default.cpp` uses `core/templates/command_queue_mt.h` and DisplayServer hooks. **Removable** after isolating façade calls that enqueue work. **Replace** or compile out the `ScriptServer::thread_enter/exit` hooks in `core/os/thread.cpp` and the worker pool. **Unresolved** is the minimum deferred-call/message-queue and debugger support needed by retained core code. |
| Other rendering branches | **Removable** from the feature slice are XR, other backends, Forward Mobile, and ray-occlusion support. `XR_DISABLED` already guards some code, but `render_camera()` still takes a `Ref<XRInterface>`. Use the built-in default `RendererSceneOcclusionCull` used by the scene culler, and keep its interface while excluding Embree. Keep the common Forward+ initialization and effects closure initially. For example, `RenderForwardClustered::init()` constructs FSR2, TAA and screen-space effects even if fixture settings disable them. Optional effects remain linked until those constructions and call sites are split and the build manifest proves absence. |
| Engine and projects | **Removable** from the target are the application entry point, `scene/main/scene_tree.cpp`, Nodes, editor, language runtimes including GDScript, application UI, importers, broad module registration, audio and physics. Begin from an allowlist and resolve core object extensions, server bindings and generated class dependencies explicitly. Stock `servers/rendering/SCsub` and `renderer_rd/SCsub` aggregate implementations beyond the target. Linking whole stock archives or calling stock `Main::setup` would bypass the extraction boundary. |

### Surface-free startup and presentation

The Vulkan context base in `drivers/vulkan/rendering_context_driver_vulkan.h`
defaults the platform surface extension to null. It can be tried without a
window, with `RenderingDevice::initialize()` receiving `INVALID_WINDOW_ID`.
The pinned context still requires `VK_KHR_surface`, and
`rendering_device_driver_vulkan.cpp` still requires `VK_KHR_swapchain`. Keep these
requirements for the first probe and record what the ICD actually exposes.

With no main window, the singleton RD has `is_main_instance == false` and
starts with one frame slot. Stock compositor `end_frame()` drives
`swap_buffers(p_present)`, which advances the frame ring. RD `submit()` and
`sync()` are restricted to non-main instances and use a different begin/end
sequence. Prove one explicit offscreen submission path, beginning with
`submit()`/ `sync()`, and verify a completed frame, timestamp availability and
resource disposal. Avoid driving both frame loops for one frame. A stock
windowed reference should use the windowed path. Stock `--headless` switches
to the dummy backend and cannot establish Vulkan parity.

For host presentation, the first candidate is an optional native
X11/Wayland surface adapter, taking host window/display handles and letting the
renderer own the swapchain, transitions and acquire/present synchronization.
The precedent is `platform/linuxbsd/{x11,wayland}/rendering_context_driver_vulkan_*.cpp`
plus the Vulkan driver. A later same-device GPU-image handoff needs a render
target image or view, format/color space, current and final layout, queue-family
ownership, producer and consumer completion signals, and lifetime across frame
reuse and resize. RD's `texture_get_native_handle()` and
`texture_create_from_extension()` show a handle path, but do not establish a
device-sharing or synchronization contract. A separate logical device or
process additionally requires validated external memory and semaphore support.
Limit CPU readback to diagnostics and reference captures.

## Build and acceptance sequence

### A. Build the stock reference fixture

Create a small fixture generator with fixed geometry, material parameters and
procedural textures. Feed the same values to the stock and extracted hosts.
A minimal stock test project can use a GDScript harness solely to drive
RenderingServer RIDs and issue captures. Pin the stock executable to the
release and keep the project's cache and results in a supplied scratch directory.
A proposed launch after adding the fixture is:

```sh
xvfb-run -a -s '-screen 0 800x800x24' "$godot" \
  --path "$reference_project" --display-driver x11 \
  --rendering-method forward_plus --rendering-driver vulkan --disable-vsync
```

The harness should exit after running a finite frame sequence and writing its
report. Require the renderer method, Vulkan adapter and actual hardware GPU in
the report, checking logs for a Mobile fallback. Record exact command, fixture
hash, driver/device, settings, internal target format, capture transfer function
and sampling configuration alongside outputs.

Use one fixed 640 × 640 view with an opaque shadow receiver, an indexed
UV-mapped bevelled tile with two metallic/roughness regions and a directional
normal-map pattern, a cutout card with an alpha grid, and a separate
alpha-blended card. Use deterministic orthographic camera framing, a neutral
environment, one directional light and one spot with shadows. Use a fixed
exposure and tone mapper, a 1:1 target, no temporal effects or dynamic
resolution, and alpha scissor for the initial cutout. Qualify alpha-to-coverage
with 4× MSAA separately. Include asymmetric winding, UV and shadow checks so a
flipped texture, reversed face or missing pass is detectable.

Include several distinct position samples below the 0.1 mm grid used by
`core/math/triangle_mesh.cpp` and retain the exact input triangles for host
picking. At the pin, `scene/resources/mesh.cpp` `Mesh::get_faces()` goes through
`generate_triangle_mesh()`, and `TriangleMesh::create()` applies
`snappedf(0.0001)`. Use uncompressed float32 positions at model scale and compare
uploaded surface bytes and raw pick triangles with the source. Target less than
1 µm maximum position error and normal dot products above 0.9999, checking
tangent handedness and lit direction. Disabling
`ARRAY_FLAG_COMPRESS_ATTRIBUTES` preserves the uncompressed position path.
Normals and tangents still use octahedral packing in `rendering_server.cpp`
with corresponding formats in RD mesh storage.

Keep the initial still-frame fixture small. Add deterministic camera and
transform changes, a vertex edit that moves the bounds, and a 16 × 16 patch in
a 256 × 256 texture as update probes. Add one two-joint strip and one morph
target for the ABI stage, with known evaluated positions and silhouettes.

### B. Build the extracted Linux library and native host

Use a dedicated C++17 PIC target with a checked-in source allowlist and a small
C++ executable. CMake with Ninja is the proposed initial driver. Reuse the
pinned generators through narrow Python invocations, declaring their inputs
and outputs in the build graph. Start from the pinned SCons flags and source
groups for the libraries in the audit, including the generated core/version,
class and module headers, GLSL headers/includes and LTC table. Build from a
fresh verified source cache with the selected patches applied. Limit the first
library to Linux x86-64, Vulkan, single precision, single process-wide renderer
and one mono offscreen view.

1. Build a platform/core plus RD smoke target first. Explicitly initialize the
   minimal OS/filesystem adapters, main-thread identity, object/name registries,
   settings/defaults, workers and glslang before constructing the Vulkan context
   and RD. Establish a Vulkan clear/render-to-texture, fence and diagnostic
   capture on hardware. Exercise failure before and after device creation.
   This probe is an intermediate link and lifetime check.
2. Add Forward+ and one rendering scenario. Follow constructor order in the
   stock compositor for caches, storages, scene and initial shaders. Keep
   worker services, device and culler live for resources that use them.
   Split the 3D view and frame clock from window, canvas and main-loop code.
   Preserve the texture storage's internal blit helpers that the 3D path needs.
   At frame entry, update dirty resources and scene instances in upstream
   order, update time/frame counters, render the view, and submit one GPU frame.
   Track previous camera data and resource invalidations explicitly.
3. Match the stock captures using the same fixture inputs. Capture at the
   equivalent stage before presentation and normalize orientation and color
   encoding. Require the correct silhouettes, cutout holes, normal-map
   direction, metallic/roughness response, blended region and shadows.
   Record pixel/region error and thresholds derived from repeated stock
   captures on the same GPU before using those thresholds to judge the library.
4. Free instances before their base resources. Release view buffers, shadows,
   camera and scenario while storages remain live. Drain shader/worker jobs,
   complete GPU work and run deferred disposals before destroying RD and its
   context. Tear down compiler/core state once its users are gone. Loop
   create/render/destroy ten times within one process and exercise fault
   rollback. Audit static caches, callbacks, RID and singleton resets rather
   than assuming reverse construction order is sufficient.
5. Record the source/patch revision, flags, generator inputs, compiled units,
   retained initialization calls, link map and `readelf`/`nm` results.
   Inspect shared-library entries, linked static objects and the runtime
   loader trace, including Volk's dynamic loads. Build from a fresh cache
   with the full-engine link archives absent. The library and host should
   contain no application entry/startup code from Godot, SceneTree, editor,
   application UI, script runtime or broad platform/scene registration.
   Document any remaining core script-facing types and partial shims. Gate
   the milestone on link and runtime evidence, along with image results.

Record CPU update, CPU submission, GPU timestamp interval, fence wait and
optional readback independently, with vsync and capture outside the timing
loop. Report warmup count, sample count, median and p95. Use identical machine,
frame settings, shader-cache state and workload when comparing runs. Diagnostic
fences measure elapsed completion and can include queueing. Use actual GPU
timestamps for GPU time.

### C. Add the C ABI and incremental editing

Expose plain-data descriptors and opaque typed handles for device/capabilities,
mesh, texture, materials, scene objects, cameras, lights, frame submission and
completion. Define validation and error reporting, thread affinity, handle
ownership, buffer lengths and strides, copies versus borrowed data, coordinate
units and conventions, and the point when submitted resources may be reused.
Test error paths and stale/cross-context handles from Zig.

- `MeshStorage::mesh_surface_update_vertex_region()` forwards a byte-range
  `buffer_update()`. It does not recalculate bounds. Plan explicit bounds
  invalidation and deformation visibility checks with edits that cross the
  original AABB. Retain mesh instances, skeleton storage and RD deformation
  dispatch for skinning and blend shapes. Verify the fetch and output layouts.
- RD `texture_update()` takes a full layer byte vector, and RD texture storage's
  normal image update calls it. Prototype a region-sized staging texture and
  `RenderingDevice::texture_copy()` with destination offset or add a
  draw-graph-aware subimage upload. Qualify usage flags, compatible formats,
  layout transitions, row strides and mip propagation. Assert that update bytes
  scale with dirty area and verify pixels outside the edit. Count uploads and
  allocations across a sustained sequence to detect rebuilds and stalls.

### D. Qualify real host integration

Test native presentation, resizing and GPU-image synchronization independently of
the capture path. Qualify repeated activation, faults, resource lifetimes and
sustained edits on real hardware with validation enabled where available.
Windows/macOS and any native Zig renderer port are subsequent milestones.
