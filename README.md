# libforward

libforward extracts Godot's Forward+ renderer into an independently built
and tested library with a small C ABI usable from Zig.

```sh
git clone https://github.com/LynnColeArt/libforward.git
cd libforward
```

**Status: the Zig host recreates the stock PBR reference through the public C
ABI and matches both 640 × 640 captures pixel for pixel on the RTX 4070.
The same scene runs at 720p and 1080p. The standalone authoring host
exercises GPU skinning, morphs and live X11/Vulkan presentation at both sizes.**

## Getting started

The Linux build and included smoke tests use this repository, public Godot
source and standard build tools. The tests generate their own scenes.

Follow the [standalone build guide](docs/STANDALONE.md) to build the shared
library and run the C smoke test. For deeper validation, run the
[stock Godot image comparison](docs/FIRST_BUILD.md),
[synthetic Zig deformation test](docs/STANDALONE.md#deformation-and-vulkan-image-handoff)
or [compute smoke test](docs/COMPUTE.md). The
[live X11 example](docs/STANDALONE.md#live-x11-viewport) uses a compatible
GLB or VRM that you supply.

## Target boundary

- The host application owns state, UI, stage hierarchy, animation and persistence.
- The renderer owns GPU resources, rendering instances, cameras, lights, visibility,
  shading, shadows and frame execution.
- The public ABI uses plain data and opaque handles, without exposing Godot types.
- Godot's application SceneTree is outside the target library. Internal rendering
  scenarios, culling structures and frame-pass organization can remain.
- Retained engine support dependencies must be explicitly listed and justified.

The [engineering handoff](docs/ENGINEERING_HANDOFF.md) describes the
architecture. The [dependency audit](docs/FORWARD_PLUS_DEPENDENCY_AUDIT.md)
traces the build boundary, and [upstream.json](upstream.json) records the Godot
source pin.

New project material is MIT licensed. Godot and its retained third-party code
keep their original notices. See [third-party information](THIRD_PARTY.md).
