# Standalone Linux Forward+

The native library builds the pinned Godot Vulkan RenderingDevice and
Forward+ compositor into a shared object. The C host creates the context,
scene, camera, mesh, material and render target from inside that library.
It rasterizes a synthetic triangle into a 96 × 96 offscreen image and verifies
its color against the clear color.

## Build and run

Use Linux x86-64 with GCC, Python 3.9 or later, GNU binutils and a Vulkan
loader with a hardware ICD. Set `src` to the pinned source checkout and
install SCons 4.10.1 there using the
[first-build instructions](FIRST_BUILD.md). From this repository root, run:

```sh
renderer_out=$(mktemp -d /tmp/scoundrill-renderer-build.XXXXXX)
python3 tools/build_standalone.py --source "$src" --scons "$src/.venv/bin/scons" \
  --output "$renderer_out" --test
```

Use `libscoundrill_renderer.so` with the
[C header](../standalone/scoundrill_rd.h). The build verifies the source pin,
applies the extraction patches to the scratch checkout, compiles selected
object targets and reverses the patches when done. It links with undefined
references forbidden and exports the C entry points. The build outputs
include the C host, link map, compiler inputs, dynamic dependency list and
symbol exports. The scratch upstream checkout is needed during the build.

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
the frame path. The [reference comparison](FIRST_BUILD.md#compare-the-extracted-renderer)
also verifies the 640 × 640 baseline and edited PBR frames. The C ABI currently
covers bootstrap and diagnostics. Its fixture replay entry point accepts the
trusted, version-pinned stock harness output. General scene resource editing,
application Zig integration, GPU image handoff and presentation are
subsequent work.
