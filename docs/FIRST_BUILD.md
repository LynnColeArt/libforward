# Forward+ reference and extraction checks

Milestone A is runnable. The first extraction patches compile against the pin.
The [standalone library](STANDALONE.md) builds independently and matches both
stock reference captures on the RTX 4070.

## Run the stock scene

Use the official Godot 4.7.2 Linux x86-64 executable, Python 3.9 or later,
Xvfb with xauth, and a hardware Vulkan driver. Run from the repository root:

```sh
ref_out=$(mktemp -d /tmp/scoundrill-reference-results.XXXXXX)
python3 tests/reference/run.py --godot /absolute/path/to/godot --output "$ref_out"
```

The runner uses a scratch project under Xvfb, checks the release revision
and Vulkan Forward+ startup, and rejects software devices and Godot errors.
The harness uses RenderingServer RIDs for its camera, scenario, instances,
lights, textures, shaders and meshes. Its GDScript and SceneTree provide the
entry point for the stock application.

`baseline.png` shows the indexed tile, both roughness/metallic regions,
patterned normal map, cutout with a matching shadow, and the blended card.
`edited.png` adds a 16 × 16 logical texture patch, one vertex update, an
explicit bounds update, a new tile transform and a camera move. Stock uploads
a complete 256 × 256 image for the logical patch. The standalone dirty-region
upload is a later check.

`report.json` records adapter, frame settings, input and image hashes, timing,
and geometry readback checks. On an RTX 4070 with NVIDIA driver 580.196.07,
two runs with 24 warmup and 80 measured frames produced identical baseline
captures and identical edited captures. The viewport GPU timestamp median was
about 0.104 ms for this small fixture. The timestamp is returned after GPU
completion and can lag the submission that reads it. The CPU `force_draw`
scope includes CPU-side rendering and may include waits for frame resources.
Capture readback is outside the timing loop. The fixture's surface arrays
read back with zero position error, matching indices and normal dot products
above 0.9999. This measures the selected float32 surface data before GPU
deformation. A separate host picking check remains part of the standalone
comparison.

The runner also creates a local Vulkan RenderingDevice through stock Godot.
Two consecutive offscreen clear frames use `submit()` and `sync()` and verify
all RGBA bytes. The local device has no surface of its own and borrows the
stock application's Vulkan context. The `local_rd.sync_wait_ms` values apply
to that clear probe. They do not measure the Forward+ view.

## Compare the extracted renderer

Build the [standalone library](STANDALONE.md), run the stock reference above,
and install Pillow in the Python environment running the comparison.
Set `renderer_out` to the standalone build directory and run:

```sh
parity_out=$(mktemp -d /tmp/scoundrill-reference-parity.XXXXXX)
python3 tests/reference/compare.py --stock "$ref_out" \
  --library "$renderer_out/libscoundrill_renderer.so" --output "$parity_out"
```

The stock harness emits `fixture.variant` with the actual packed mesh buffers,
RGBA8 textures, shader code and parameters, scene transforms and edit. The
standalone host replays those inputs on the same hardware adapter and checks
the tile vertex, attribute and index buffers before and after the edit. It
captures the 640 × 640 RGB8 output before presentation. The runner checks the
stock input hashes and writes both extracted images and a per-frame report. It
requires exact RGB equality on the test machine.

On an RTX 4070 with NVIDIA 580.196.07, both frames matched all 409,600 pixels
with a maximum channel error of zero. Repeated stock captures matched as well.
The two paths used the same persistent mesh and texture resources for the edit.
The parity fixture uploads the complete texture after changing its 16 × 16
rectangle. The [persistent editing API](STANDALONE.md#persistent-editing-api)
has a separate test for region-sized GPU uploads. The comparison checks this fixed scene and resolution.


## Run the native Vulkan bootstrap

Fetch and verify upstream into a scratch checkout using the commands in the
[dependency audit](FORWARD_PLUS_DEPENDENCY_AUDIT.md). Set `src` to that
checkout. The CMake target uses Volk and Vulkan headers from the pin.

```sh
probe_build=$(mktemp -d /tmp/scoundrill-vulkan-build.XXXXXX)
cmake -S tests/vulkan -B "$probe_build" -G Ninja -DGODOT_SOURCE="$src"
cmake --build "$probe_build"
env -u DISPLAY -u WAYLAND_DISPLAY ctest --test-dir "$probe_build" -V
```

On the RTX 4070 this created and destroyed a Vulkan context, device, queue
submission and checked fence three times. It enables the two extensions the
pinned context/device driver require, `VK_KHR_surface` and `VK_KHR_swapchain`,
without opening a window or creating a swapchain. This qualifies the loader
and ICD boundary. The queue submission has no draw or compute work.

## Compile the offscreen extraction cuts

Install SCons 4.10.1 in an isolated Python environment and run the probe twice.
Use a clean scratch checkout. The probe generates objects inside the checkout,
and its default mode applies and reverses the extraction patches around the build.

```sh
python3 -m venv "$src/.venv"
"$src/.venv/bin/pip" install 'scons==4.10.1'
stock_link=$(mktemp -d /tmp/scoundrill-stock-link.XXXXXX)
cut_link=$(mktemp -d /tmp/scoundrill-cut-link.XXXXXX)
python3 tools/probe_link.py --source "$src" --scons "$src/.venv/bin/scons" \
  --output "$stock_link" --stock
python3 tools/probe_link.py --source "$src" --scons "$src/.venv/bin/scons" \
  --output "$cut_link"
```

The view patch gives the 3D caller its own camera-history state and an explicit
occluder-debug flag. A scenario still receives a stable view RID for visibility
and occlusion. Motion-vector demand is shared through the compositor storage
that already tracks compositor-effect demand. This removes the direct
`RendererViewport` symbol dependencies from the culler and RD mesh and particle
storage. The probe checks the affected objects and records these edges in
`roots.json`.

The compositor patch adds a Linux offscreen build mode. It selects Forward+
explicitly and checks the texture-stage limit. It excludes screen blits, boot
images, the canvas renderer and the Mobile fallback from the compositor object.
The compositor advances frame time and drives a synchronous RD submit/wait.
A standalone caller must initialize a surface-free RD and provide its own
rendering scenario and view configuration before using this path. The stock
rendering server's canvas and viewport frame loop still expects stock mode.

The probe compiles selected renderer, driver and shader roots with X11,
Wayland, OpenGL and other modules disabled. It combines those objects, with
the stock viewport object omitted in offscreen mode, using relocatable
linking. Remaining references in `undefined.txt` include the server façade,
core ClassDB, ProjectSettings, resource loading and the worker pool. The
patches have been compiled and inspected for these dependencies. The stock
reference uses the official unpatched executable, and the standalone capture
runs through the patched compositor.

The native host now assembles a minimal offscreen view. Its first smoke test
uses synchronous readback and in-memory shader compilation. Application
integration, persistent cache policy and presentation qualification remain open.
