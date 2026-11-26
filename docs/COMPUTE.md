# Persistent compute resources

The public C ABI now exposes generic storage textures (RGBA8, RGBA32F, R32F),
storage buffers, persistent compute programs and bounded dispatch. Product layer,
mask, brush, history and project semantics remain in the consuming application.
No application code or assets were imported into this MIT repository.

Programs retain their texture/buffer dependencies. `compute_rebind` creates new
bindings sharing an existing compiled kernel; no GLSL compilation occurs. The
original and rebound programs can be retired independently. Destroying a referenced
resource returns BUSY. Destroying a program releases those references; closing
its scene cleans up all remaining programs and storage resources. Calls use the
existing owner-thread/device and borrowed-frame rules. Storage buffers are
bounded to 128 MiB per allocation. Descriptor set zero, fixed 2D texture arrays,
explicit local workgroup sizes and up to 128 bytes of push constants are supported.
SPIR-V reflection checks binding types/counts, storage image formats, buffer block
sizes, local workgroup limits and the exact push size before GPU creation.

Dispatch records work without a host fence or download. Compute programs, buffers
and storage textures retire through RenderingDevice frame fences; retirement does
not queue-idle per edit. Legacy scene/mesh and ordinary texture paths retain their
previous synchronization contract. RenderingDevice tracks
resource dependencies between dispatches and material sampling. Keep programs and
bindings alive across edits; update parameter buffers or dirty source regions.
`texture_read` is an explicit synchronization/readback boundary for tests and
persistence. It is not required between compute output and scene rendering.
Programs and input shader text are trusted host code, not project-supplied code.
Shader authors remain responsible for bounds and avoiding data races within a
kernel; ABI validation is not a sandbox or a general shader verifier.

Set `SCOUNDRILL_COMPUTE_TRACE=1` when diagnosing trusted host shaders. Rejected
compilations print compiler diagnostics to stderr, and reflection mismatches
print the observed binding and push-constant layout. Diagnostics are disabled
when the variable is absent; return codes and the ABI are unchanged.

Build the library with the existing pinned-source build procedure, then run:

```sh
zig build-exe standalone/compute_smoke.zig -O ReleaseSafe -lc -I standalone \
  -L "$renderer_out" -lscoundrill_renderer -rpath "$renderer_out" \
  -femit-bin="$renderer_out/compute-smoke"
env -u DISPLAY -u WAYLAND_DISPLAY "$renderer_out/compute-smoke"
```

The hardware test uses only synthetic colors and a quad. It checks two-texture
sampling, parameter edits, bounded region dispatch preserving surrounding pixels,
GPU material consumption without an intermediate material readback, exact HDR
and signed float storage, invalid bindings/push sizes/formats, short readback,
wrong-thread access, resource dependencies, shared-kernel rebinding, retirement
before recorded work completes and stale handles after scene close.
RGBA8 comparisons permit one quantization level; float storage uses exact values.

The warm batch records 100 full 2048×2048 compute dispatches and 1920×1080 quad
scene frames, 16 parameter bytes per edit, zero source texture patches and one
final explicit material readback. A second batch alternates bindings against the
shared pipeline and retires each temporary program before scene rendering, again
without uploading source maps. The reported time is **wall time for the whole
batch**, including the final readback; it is neither isolated GPU time nor app
input-to-visible latency. See the synthetic [hardware log](../tests/compute/hardware.log).
The separate existing editing smoke still passes camera/texture/resource tests at
640×640, 1280×720 and 1920×1080 on the NVIDIA RTX 4070.

This proves a resource path for a future GPU compositor. It does not implement
Actamorph's layer graph, recovered brushes, dirty-tile history, Apply/Cancel,
persistence or GPU presentation. It must not be advertised as real-character
editing performance. The current frame lease still synchronizes and its release
waits the queue idle; replacing that with an asynchronous presentation contract
remains separate work. No Khronos validation layer is installed on this host;
hardware checks and API rejection tests are not validation-layer qualification.
