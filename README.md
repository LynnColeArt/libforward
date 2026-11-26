# Scoundrill Godot renderer extraction

Extract Godot's Forward+ renderer into an independently built, tested library
with a small C ABI usable from Zig. The repository name intentionally follows
`scoundrill-gadot-extraction`.

**Status: the Zig host recreates the stock PBR reference through the public C
ABI and matches both 640 × 640 captures pixel for pixel on the RTX 4070.
The same scene runs at 720p and 1080p. The standalone authoring host
exercises GPU skinning, morphs and live X11/Vulkan presentation at both sizes.**

## Target boundary

- Our host owns application state, UI, stage hierarchy, animation and persistence.
- The renderer owns GPU resources, rendering instances, cameras, lights, visibility,
  shading, shadows and frame execution.
- The public ABI uses plain data and opaque handles, without exposing Godot types.
- Godot's application SceneTree is outside the target library. Internal rendering
  scenarios, culling structures and frame-pass organization can remain.
- Retained engine support dependencies must be explicitly listed and justified.

Build the [standalone Forward+ library and C host](docs/STANDALONE.md).
Run the [Zig authoring tests](docs/STANDALONE.md#deformation-and-vulkan-image-handoff).
Run the [live viewport and resize benchmark](docs/STANDALONE.md#live-x11-viewport).
Run the [stock reference and extraction checks](docs/FIRST_BUILD.md).
See the [engineering handoff](docs/ENGINEERING_HANDOFF.md) for the target boundary.
The [Forward+ dependency audit](docs/FORWARD_PLUS_DEPENDENCY_AUDIT.md) traces
the build boundary and defines the first synthetic reference. The upstream
source pin is in [upstream.json](upstream.json).

The related Menchie Maker/Cerebus viewport experiment is available locally in
`../cerebus/experiments/godot_viewport/`, at Cerebus commit
`93a75c2ed00567a75c5f7a3c5f441853c5175435`. Its reports are behavioral and
performance references, not automatically reusable source for this repository.
No character models, private project files or training data are included here.

New project material is MIT licensed. Godot and its retained third-party code
keep their original notices; see [third-party information](THIRD_PARTY.md).

The [persistent compute API](docs/COMPUTE.md) supplies storage textures/buffers and
retained programs for host-owned GPU editing. Its synthetic hardware test is
separate from real-character authoring and presentation qualification.
