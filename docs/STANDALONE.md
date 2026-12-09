# Building libforward on Linux

libforward builds the pinned Godot Vulkan RenderingDevice and
Forward+ compositor into a shared object. The C host creates the context,
scene, camera, mesh, material and render target from inside that library.
It rasterizes a synthetic triangle into a 96 × 96 offscreen image and verifies
its color against the clear color.

## Studio rendering

A host can keep the same camera transform and select perspective (vertical field
of view in degrees) or orthographic (vertical span in scene units). A rectangular
area light accepts independent width and height in scene units. Godot normalizes
its energy over the emitting area. A linear RGB float panorama supplies ambient
and reflected light using Godot sky coordinates.

The default output is RGBA8. Hosts that perform their own display transform can
enable linear output before rendering, use 1, 2, 4 or 8 MSAA samples, and copy
the resolved frame into a same-size RGBA16F GPU texture. The background has zero
coverage. This path lets the host grade the lit scene and composite a backdrop.

## Build and run

Use Linux x86-64 with Git, GCC (including `g++`), Python 3.9 or later with
`venv` and pip, GNU binutils, and a Vulkan loader with a hardware driver.
Run these commands from the libforward checkout in the same shell. They
fetch the public Godot source recorded in [upstream.json](../upstream.json),
install SCons in an isolated environment, and build and test the renderer.

```sh
work=$(mktemp -d /tmp/libforward-build.XXXXXX)
src="$work/godot"
renderer_out="$work/renderer"
git init -q "$src"
git -C "$src" fetch --depth=1 https://github.com/godotengine/godot.git refs/tags/4.7.2-stable
git -C "$src" checkout -q --detach FETCH_HEAD
test "$(git -C "$src" rev-parse HEAD)" = ed1daf0bf001b61586d9930840f2f1394092c079

python3 -m venv "$work/venv"
"$work/venv/bin/python" -m pip install 'scons==4.10.1'
python3 tools/build_standalone.py --source "$src" --scons "$work/venv/bin/scons" \
  --output "$renderer_out" --test
```

The smoke test creates its own geometry and runs without a display server.
Keep `work`, `src` and `renderer_out` set for the examples below.

The build produces `libscoundrill_renderer.so`. Use it with the
[C header](../standalone/scoundrill_rd.h). The build verifies the source pin,
applies the extraction patches to the scratch checkout, compiles selected
object targets and reverses the patches when done. It links with undefined
references forbidden and exports the C entry points. The build outputs
include the C host, link map, compiler inputs, dynamic dependency list and
symbol exports. The scratch upstream checkout is needed during the build.

The standalone builder compiles the editing wrapper with `-O2` for its CPU
vertex packing and validation loops. Engine objects and the other wrappers
inherit the extraction probe flags. The build retains the pinned target,
single precision, and disabled float contraction. Pass
`--editing-optimization none` to reproduce the diagnostic configuration.
The recorded compiler invocations include the effective wrapper flags.

To check the C ABI from Zig 0.16, build and run the small Zig host against
the same output:

```sh
zig build-exe standalone/smoke.zig -I standalone -L "$renderer_out" \
  -lscoundrill_renderer -lc -rpath "$renderer_out" \
  -femit-bin="$renderer_out/zig-smoke"
env -u DISPLAY -u WAYLAND_DISPLAY "$renderer_out/zig-smoke"
```

The library includes the 3D culler, scene and storage machinery, shaders,
glslang and Vulkan driver. The host explicitly starts the core registries,
settings, worker pool, compiler, PNG decoder for embedded lookup textures,
graphics device and offscreen compositor. It constructs no stock
RenderingServerDefault instance and links no Godot application startup,
SceneTree, editor, display server or GDScript runtime. Retained support
includes Godot's Object and Variant machinery, Unix platform services,
resource-loading code and core ScriptServer hooks. The bootstrap registers
no scripting language and opens no project. Volk loads the Vulkan loader and
ICD dynamically.

## Lifetime and verification

The first create call with an output pointer binds the library to that
thread. One device may be live at a time. Create and destroy can repeat on
the owner thread. After destroying the last device, call
`scoundrill_rd_shutdown()` on that thread before unloading the library. This
final core teardown ends the library's use for the current load. The
core tables outlive device lifetimes, and shutdown releases them before
C++ static shader names are destroyed.

`--test` runs three device lifetimes on a discrete or integrated GPU without
the display environment. It checks two exact RGBA8 clears per lifetime,
GLSL-to-SPIR-V compilation, the Forward+ triangle and background colors,
thread affinity, duplicate creation, short-buffer rejection and final
shutdown. A separate process with a missing ICD checks error return and
cleanup after failed initialization. The RTX 4070 produced center RGB
`231 48 80` over background RGB `5 15 33` in all three C runs. The Zig
host checked the same triangle through the C header.

The triangle isolates geometry submission, culling, shader compilation and
the frame path. The [reference comparison](FIRST_BUILD.md#compare-the-public-abi-with-stock-godot)
also verifies the 640 × 640 baseline and edited PBR frames. Its fixture
replay entry point accepts the trusted, version-pinned stock harness output.

## Persistent editing API

Open one scene per device on the owner thread. The scene owns a viewport,
orthographic camera, and the mesh, texture, material and instance handles.
Destroy instances before their mesh and material, and materials before their
textures. Destroying a referenced resource returns `BUSY`. Closing the scene
or destroying its device invalidates all scene handles.

The editable surface supports indexed clockwise triangles, float32
positions and UVs, and optional per-vertex normals and tangents with
handedness. It uses the uncompressed layout of the pinned Godot revision. Position updates
write a contiguous vertex range, preserve the other attributes, and
recompute the mesh bounds for all its instances. Use
`scoundrill_rd_mesh_update_shaded` to update positions, normals and tangents
together on a CPU-shaded mesh while keeping its UVs, indices and resource
handles. Inputs are validated as one update. GPU-morphed and skinned meshes
continue to use their existing deformation API. The smoke test compares
partial and full updates against a rebuilt, normally shaded reference and
checks that invalid updates leave the result unchanged. Packed positions are
float32 triples, and each shaded vertex adds eight bytes of octahedral normal
and tangent data. Existing meshes keep their UV and index buffers.
A vertex upload that fails in RenderingDevice returns `SCOUNDRILL_RD_DEVICE_ERROR`
through the existing C ABI. The edited mesh needs repair and the current scene
frame is invalidated. Until all affected meshes are repaired or destroyed,
scene rendering returns `DEVICE_ERROR` and the frame cannot be read or leased.
After a positions-only failure a full positions update can repair the mesh.
After a shaded failure, only a full shaded update or mesh replacement can do so.
Callers can retain copies of previously completed images. CPU positions and
bounds commit only after all writes succeed. Initial mesh creation also checks
that the required device buffers exist before issuing a handle.

A separate hardware fault test replaces the staging allocator's return for
selected writes and exercises a missing vertex allocation and a failed initial
staging map during reconstruction. It uses a scratch library, with no fault controls in production.

```sh
python3 tools/check_mesh_upload_failures.py --source "$src" \
  --build "$renderer_out" --output "$work/fault-test"
```

This covers observable staging errors and missing buffer handles. A successful
CPU-side update still provides no guarantee for deferred driver failures,
queue submission failures with no propagated result, or process termination.

The instance API accepts a
column-basis transform and can override local culling bounds.

Materials can use the built-in unlit shader or trusted host-authored Godot
spatial source. The host binds texture, float and color uniforms. Color
values follow the conversion hints declared in the shader. Spatial
shader code drives normal maps, alpha scissor and alpha blending. The scene
supports ambient and background color, linear tonemapping, directional
and spot lights, and positional shadow atlas slots. Texture input is one
RGBA8 mip with an explicit row stride. A dirty rectangle stages its packed
texels and queues a Vulkan copy into the persistent texture before drawing.
Mip-chain updates remain open.

The host sets width and height when it opens or resizes the scene. A resize
recreates the view buffers and invalidates the previous frame while keeping
the camera and scene resources. Rendering currently submits and waits on the
calling thread. Optional RGBA8 readback copies the completed frame into a
caller-owned buffer. A frame stats pointer requests GPU timestamps and the
device's texture and buffer byte counts. Patch payload bytes are counted
since the previous render call.

For CPU attribution, register `scoundrill_rd_set_trace_sink` on the renderer
owner thread. The sink receives synchronous spans in `CLOCK_MONOTONIC`
nanoseconds. Keep the callback lightweight and unregister it before
releasing its context. `mesh_update_shaded` reports the first vertex and
count. `mesh_submit_region` reports the byte count and first vertex.
`rd_buffer_update` and `rd_staging_copy` show upload work nested in the
call that issued it. Scene render, compute dispatch, texture readback
and Vulkan waits have separate spans. GPU timer results remain durations
in the frame stats. Stage names and diagnostic values can evolve.

Build the Zig editing host against the same library:

```sh
zig build-exe standalone/edit_smoke.zig -I standalone -L "$renderer_out" \
  -lscoundrill_renderer -lc -rpath "$renderer_out" \
  -femit-bin="$renderer_out/edit-smoke"
env -u DISPLAY -u WAYLAND_DISPLAY "$renderer_out/edit-smoke"
```

The RTX 4070 test changed an 8 × 8 region of a 32 × 32 texture using 256
payload bytes and checked the resulting 1,600 changed pixels. It checked
invalid ranges, stale and referenced handles, culling after mesh edits,
retained resources after resizing, and a burst of 40 edits on the same handles.

### Resolution measurements for the unlit smoke scene

The Zig host measures 24 frames after eight warmup frames at each size.
The table reports the GPU timestamp interval for the unlit textured quad and
RenderingDevice's own texture and buffer allocations. Readback is outside
the timed interval. These figures characterize this fixture on an RTX 4070
with NVIDIA 580.196.07. Larger PBR workloads and high-DPI presentation still
need qualification.

| Output | Median GPU time | p95 GPU time | Textures | Buffers |
| --- | ---: | ---: | ---: | ---: |
| 640 × 640 | 0.042 ms | 0.044 ms | 9.38 MiB | 7.80 MiB |
| 1280 × 720 | 0.059 ms | 0.060 ms | 20.32 MiB | 13.51 MiB |
| 1920 × 1080 | 0.103 ms | 0.110 ms | 43.76 MiB | 25.81 MiB |

### Resolution measurements for the PBR reference

The [public Zig reference host](FIRST_BUILD.md#compare-the-public-abi-with-stock-godot)
measures the edited PBR scene using the same eight warmup and 24 sampled
frames per size. The scene includes the normal-mapped tile, cutout and
blended cards, directional shadows and a spot light. Positional shadow
slots are enabled for a separate control check after the timings. Readback
is outside the GPU timestamp interval.

| Output | Median GPU time | p95 GPU time | Textures | Buffers |
| --- | ---: | ---: | ---: | ---: |
| 640 × 640 | 0.337 ms | 0.339 ms | 41.88 MiB | 8.49 MiB |
| 1280 × 720 | 0.414 ms | 0.429 ms | 52.82 MiB | 14.20 MiB |
| 1920 × 1080 | 0.484 ms | 0.489 ms | 76.26 MiB | 26.51 MiB |

## Deformation and Vulkan image handoff

Upload a deformable mesh with four joint indices and finite weights per
vertex, absolute morph targets, and float32 positions, normals and tangents.
The host resolves joint transforms with the inverse bind included, and supplies
a conservative posed mesh-local culling box. Each instance owns its pose.
Godot blends the morphs before skinning and packs skin weights as UNORM16.
Morph target directions participate in the blend. Tangent handedness comes
from the base mesh. The GPU vertex readback is a diagnostic for a deformable
instance drawn in the completed frame.

After rendering, acquire a Vulkan frame lease on the renderer owner thread.
The producer completes a transfer-source transition before returning. Copy the
image using the returned graphics queue and keep the source in
`VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL`, with its existing ownership. The host
owns the destination. Release on the renderer owner thread after the consumer
submits, allowing the library to wait for that queue before editing, rendering,
or destroying the scene. This is a synchronous same-device copy path. The X11
test below uses the same lease to blit into a host-owned swapchain.

Build the authoring hosts with Zig 0.16 and the Vulkan loader development
headers. The `deformation` host generates its own analytical mesh. The
optional `character` host takes a user-supplied fixture.

```sh
for host in deformation character; do
  zig build-exe "tests/authoring/$host.zig" tests/authoring/vulkan_consumer.c \
    -I standalone -I tests/authoring -L "$renderer_out" \
    -lscoundrill_renderer -lc -lvulkan -rpath "$renderer_out" \
    -femit-bin="$renderer_out/$host"
done
env -u DISPLAY -u WAYLAND_DISPLAY "$renderer_out/deformation"
```

The analytical mesh checks morph-then-skin positions, normals, tangents and
handedness on the GPU. On the RTX 4070 it measured 0.03 µm maximum component
error against the expected packed weights and 9.13 µm against ideal float
weights. The consumer image matched all 76,800 RGB pixels. The test also
checks that the lease prevents render, resize and device destruction, and
that rendering can resume after release.

For the optional character workload, supply your own GLB or VRM with embedded
base colors, a skinned body with indexed triangles sharing vertex streams, and
a named jaw morph. Use a file you have permission to use.
The preparer uses NumPy and Pillow. Defaults select `Body`, `head` and
`jawOpen`. It accepts overrides via `--body`, `--joint` and `--morph`.
The preparer writes the derived mesh and textures to the scratch directory.

```sh
fixture_root=$(mktemp -d /tmp/scoundrill-local-character.XXXXXX)
python3 tests/authoring/prepare_character.py /absolute/path/to/character.vrm "$fixture_root/body"
env -u DISPLAY -u WAYLAND_DISPLAY "$renderer_out/character" "$fixture_root/body"
```

The workload uploads the body once, then orbits the camera while driving the
head joint and jaw morph. It uses the authored base colors and cutout
thresholds with unlit shading. A 32 × 32 texture patch must stage 4,096 bytes
and visibly change the rendered character. Validation reads back diagnostic
frames. A separate final frame is copied to the consumer image entirely on
the GPU. The printed GPU timing covers scene commands and excludes the
diagnostic readback and consumer copy.

On an RTX 4070 with NVIDIA 580.196.11, the local body had 29,430 triangles
across seven surfaces and a 54-joint skin. The 1280 × 720 run measured a
0.527 ms median GPU interval over 24 posed frames. The patch changed six
pixels at that framing.

## Live X11 viewport

The Zig host uses the same character fixture and edit path as the offscreen
test. The XCB consumer owns the X11 window, Vulkan surface, swapchain and
commands. The renderer's opt-in XCB entry point enables the instance
extension while keeping rendering offscreen. The consumer requires a graphics
queue that can present to the X11 surface and blit-compatible source and
destination formats. It reuses the swapchain images directly, with no
intermediate host image or pixel readback.

Build with the XCB and Vulkan loader development packages. Run on an active
X11 desktop with the GLB or VRM fixture you prepared above.

```sh
zig build-exe tests/authoring/live_character.zig tests/authoring/xcb_viewport.c \
  -O ReleaseFast -I standalone -I tests/authoring -L "$renderer_out" \
  -lscoundrill_renderer -lc -lvulkan -lxcb -rpath "$renderer_out" \
  -femit-bin="$renderer_out/live-character"
"$renderer_out/live-character" "$fixture_root/body"
"$renderer_out/live-character" "$fixture_root/body" --benchmark
"$renderer_out/live-character" "$fixture_root/body" --benchmark-uncapped
```

The default opens a resizable window and exits when it is closed. Benchmark
mode runs 720p, 1080p and 720p again in an unmanaged X11 window so decorations
and work-area limits cannot change the requested client dimensions. Each
size has 12 warmup presents and 120 measured presents. The camera orbits and
the head and jaw deform on every frame. Every eighth frame stages a 4 KiB
texture edit. FIFO is the default. The uncapped control requires Vulkan
immediate presentation, which can tear.

The report separates CPU edit time, renderer call wall time, renderer GPU
time, producer lease acquisition, swapchain acquisition, CPU command
recording and submission, GPU blit, the present call and the release wait.
Renderer call wall time includes renderer synchronization. GPU intervals can
overlap the corresponding CPU measurements. Total frame time ends after
lease release and query retrieval. Resize time runs from the window request
through the first successful present and lease release. These measurements
cover application and queue behavior. Measuring monitor scanout would
require display timing instrumentation.

The 29,430-triangle fixture completed 360 measured frames per mode on the
RTX 4070 with NVIDIA 580.196.11, with zero presentation retries and 45
texture edits in each mode. The resize column shows time until the first
successful frame at the new size. The first row in each mode instead
measures window startup after the character was loaded.

| Mode and size | CPU frame p50 / p95 | GPU renderer p50 | GPU blit p50 | Release wait p50 | Startup or resize |
| --- | ---: | ---: | ---: | ---: | ---: |
| FIFO 720p | 16.67 / 16.70 ms | 0.072 ms | 0.082 ms | 15.86 ms | 177 ms |
| FIFO 1080p | 16.66 / 16.91 ms | 0.151 ms | 0.171 ms | 15.79 ms | 126 ms |
| FIFO back to 720p | 16.74 / 17.14 ms | 0.184 ms | 0.232 ms | 15.47 ms | 100 ms |
| Immediate 720p | 0.49 / 0.77 ms | 0.049 ms | 0.010 ms | 0.026 ms | 142 ms |
| Immediate 1080p | 0.51 / 0.80 ms | 0.069 ms | 0.018 ms | 0.026 ms | 102 ms |
| Immediate back to 720p | 0.50 / 0.79 ms | 0.049 ms | 0.010 ms | 0.026 ms | 67 ms |

Steady FIFO frame time was dominated by the queue wait after presentation.
The immediate-mode control reduced that wait while retaining the same
renderer and blit path. Resizes took 67–126 ms in this sweep. A separate
managed-window run continued displaying animated frames after a resize to
1500 × 840 and closed without Vulkan validation errors.

The consumer uses one present semaphore per acquired swapchain image.
The current prototype drains the device when replacing or destroying the
swapchain and waits on the queue after each present. A renderer thread or
asynchronous handoff would keep the creator's UI event loop independent of
FIFO waits. Resize stalls need separate attention because both the swapchain
and the offscreen render targets are recreated.
[Vulkan swapchain semaphore guidance](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html)
