#ifndef SCOUNDRILL_RD_H
#define SCOUNDRILL_RD_H

#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__)
#define SCOUNDRILL_RD_API __attribute__((visibility("default")))
#else
#define SCOUNDRILL_RD_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct scoundrill_rd scoundrill_rd;

typedef enum scoundrill_rd_result {
    SCOUNDRILL_RD_OK = 0,
    SCOUNDRILL_RD_INVALID_ARGUMENT = 1,
    SCOUNDRILL_RD_WRONG_THREAD = 2,
    SCOUNDRILL_RD_BUSY = 3,
    SCOUNDRILL_RD_DEVICE_ERROR = 4,
    SCOUNDRILL_RD_SHUT_DOWN = 5,
} scoundrill_rd_result;

/* Optional synchronous diagnostics for the calling thread. Times use Linux
 * CLOCK_MONOTONIC in nanoseconds. Names and arguments are diagnostic and may
 * change. The sink must not reenter the renderer. Pass NULL to unregister
 * before destroying its context. No other thread inherits this sink. */
typedef void (*scoundrill_rd_trace_sink)(void *context, const char *stage,
    uint64_t start_ns, uint64_t duration_ns, uint64_t a, uint64_t b);
SCOUNDRILL_RD_API void scoundrill_rd_set_trace_sink(scoundrill_rd_trace_sink sink, void *context);

typedef struct scoundrill_rd_adapter {
    uint32_t hardware;
    char name[256];
} scoundrill_rd_adapter;

/* The first create call with a valid output pointer binds the library to that thread.
 * One device may be live at a time. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_create(scoundrill_rd **out);
/* Like create, with VK_KHR_xcb_surface enabled for a host-owned X11 surface.
 * Destroy host Vulkan resources before destroying the renderer device. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_create_for_xcb(scoundrill_rd **out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_destroy(scoundrill_rd *device);

/* After destroying the last device, tear down the process-local core. Call before unloading. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_shutdown(void);

SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_get_adapter(scoundrill_rd *device,
    scoundrill_rd_adapter *out);

typedef uint64_t scoundrill_resource;

typedef struct scoundrill_position {
    float x, y, z;
} scoundrill_position;

typedef struct scoundrill_vertex {
    scoundrill_position position;
    float u, v;
} scoundrill_vertex;

typedef struct scoundrill_tangent {
    scoundrill_position direction;
    float handedness;
} scoundrill_tangent;

typedef struct scoundrill_skin4 {
    uint16_t joints[4];
    float weights[4];
} scoundrill_skin4;

/* Absolute mesh-local target vectors, one entry per vertex. */
typedef struct scoundrill_morph_target {
    const scoundrill_position *positions;
    const scoundrill_position *normals;
    const scoundrill_tangent *tangents;
} scoundrill_morph_target;

typedef struct scoundrill_mesh_deformation {
    uint32_t joint_count;
    const scoundrill_skin4 *skin;
    uint32_t morph_count;
    const scoundrill_morph_target *morphs;
} scoundrill_mesh_deformation;

typedef struct scoundrill_deformed_vertex {
    scoundrill_position position, normal;
    scoundrill_tangent tangent;
} scoundrill_deformed_vertex;

typedef struct scoundrill_transform {
    scoundrill_position x_axis, y_axis, z_axis, origin;
} scoundrill_transform;

typedef struct scoundrill_color {
    float r, g, b, a;
} scoundrill_color;

typedef struct scoundrill_environment {
    scoundrill_color background, ambient;
    float ambient_energy, exposure, white;
} scoundrill_environment;

typedef enum scoundrill_light_kind {
    SCOUNDRILL_LIGHT_DIRECTIONAL = 0,
    SCOUNDRILL_LIGHT_SPOT = 1,
    SCOUNDRILL_LIGHT_AREA = 2,
} scoundrill_light_kind;

typedef struct scoundrill_light {
    scoundrill_light_kind kind;
    scoundrill_transform pose;
    scoundrill_color color;
    float energy, range, spot_angle_degrees;
    uint32_t shadows;
} scoundrill_light;

/* Borrowed native handles. The instance, physical device, device and queue remain
 * valid until renderer device destruction. The image is valid for the lease only. */
typedef struct scoundrill_vulkan_frame {
    uint64_t instance, physical_device, device, queue, image;
    uint32_t queue_family, format, layout, width, height;
} scoundrill_vulkan_frame;

typedef struct scoundrill_frame_stats {
    uint64_t gpu_time_ns;
    uint64_t texture_bytes;
    uint64_t buffer_bytes;
    uint64_t texture_patch_bytes;
} scoundrill_frame_stats;

/* One persistent view per device. Resize invalidates its previous frame. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_open(scoundrill_rd *device,
    uint32_t width, uint32_t height);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_close(scoundrill_rd *device);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_resize(scoundrill_rd *device,
    uint32_t width, uint32_t height);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_camera_ortho(scoundrill_rd *device,
    float size, float near_clip, float far_clip, scoundrill_position position);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_camera_ortho_pose(scoundrill_rd *device,
    float size, float near_clip, float far_clip, const scoundrill_transform *pose);
/* Vertical FOV in degrees. Projection and camera transform are independent of viewport aspect. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_camera_perspective_pose(scoundrill_rd *device,
    float vertical_fov, float near_clip, float far_clip, const scoundrill_transform *pose);
/* Enable linear HDR output with transparent background before the first frame.
 * A same-size RGBA16F storage texture can receive a GPU copy after rendering. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_set_msaa(scoundrill_rd *device, uint32_t samples);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_enable_linear_output(scoundrill_rd *device);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_copy_linear_output(scoundrill_rd *device, scoundrill_resource destination);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_light_set_area_size(scoundrill_rd *device,
    scoundrill_resource light, float width, float height);
/* The renderer completes its work on acquire. Submit copies or blits on the returned
 * queue on the owner thread without changing the source layout or ownership.
 * Release waits for the consumer queue and allows editing, rendering, resize and
 * destruction again. Keep host Vulkan work on the owner thread between ABI calls. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_acquire_vulkan_frame(scoundrill_rd *device,
    scoundrill_vulkan_frame *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_release_vulkan_frame(scoundrill_rd *device);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_set_environment(scoundrill_rd *device,
    const scoundrill_environment *environment);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_set_shadow_atlas(scoundrill_rd *device,
    uint32_t size, uint32_t use_16_bits);
/* Linear equirectangular RGB float environment in Godot sky coordinates. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_set_panorama(scoundrill_rd *device,
    const float *rgb, uint32_t width, uint32_t height, size_t count);
/* Zero slots disables a quadrant. Configure positional shadows before rendering. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_set_shadow_quadrant(scoundrill_rd *device,
    uint32_t quadrant, uint32_t slots);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_light_create(scoundrill_rd *device,
    const scoundrill_light *light, scoundrill_resource *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_light_update(scoundrill_rd *device,
    scoundrill_resource light, const scoundrill_light *settings);
/* Optional stats measure the GPU scene commands and device-owned memory.
 * Texture patch bytes count input payload staged since the previous render.
 * DEVICE_ERROR if any scene mesh needs repair after a failed vertex upload. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_render(scoundrill_rd *device,
    double delta_seconds, scoundrill_frame_stats *stats);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_scene_read_rgba8(scoundrill_rd *device,
    uint8_t *pixels, size_t capacity);

/* Input buffers are borrowed only during the call. Textures have one RGBA8 mip with top-left origin.
 * Stride is bytes between rows, and length includes any supplied row padding. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_texture_create(scoundrill_rd *device,
    uint32_t width, uint32_t height, const uint8_t *pixels, size_t stride, size_t length,
    scoundrill_resource *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_texture_patch(scoundrill_rd *device,
    scoundrill_resource texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
    const uint8_t *pixels, size_t stride, size_t length);

/* Generic persistent compute resources. Product-specific graph/brush semantics stay
 * in the host. Calls follow the scene owner-thread/borrow rules. Dispatch records
 * work without a host fence; rendering and dependent dispatches order GPU access.
 * Readback is an explicit synchronization boundary, not required by dispatch. */
typedef enum scoundrill_texture_format {
    SCOUNDRILL_TEXTURE_RGBA8 = 0,
    SCOUNDRILL_TEXTURE_RGBA32F = 1,
    SCOUNDRILL_TEXTURE_R32F = 2,
    SCOUNDRILL_TEXTURE_RGBA16F = 3,
} scoundrill_texture_format;
typedef enum scoundrill_compute_binding_kind {
    SCOUNDRILL_BIND_STORAGE_IMAGE = 0,
    SCOUNDRILL_BIND_SAMPLED_NEAREST = 1,
    SCOUNDRILL_BIND_SAMPLED_LINEAR = 2,
    SCOUNDRILL_BIND_STORAGE_BUFFER = 3,
} scoundrill_compute_binding_kind;
typedef struct scoundrill_compute_binding {
    uint32_t binding;
    scoundrill_compute_binding_kind kind;
    const scoundrill_resource *resources;
    uint32_t count;
} scoundrill_compute_binding;
/* NULL data is allowed only with zero stride/length and leaves contents undefined.
 * Dispatch must initialize outputs before use. Supplied rows are copied eagerly. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_storage_texture_create(scoundrill_rd *device,
    uint32_t width, uint32_t height, scoundrill_texture_format format,
    const uint8_t *data, size_t stride, size_t length, scoundrill_resource *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_texture_read(scoundrill_rd *device,
    scoundrill_resource texture, uint8_t *bytes, size_t capacity);
/* Storage buffer allocations are aligned and bounded to 128 MiB per resource. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_storage_buffer_create(scoundrill_rd *device,
    const uint8_t *data, uint32_t length, scoundrill_resource *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_storage_buffer_update(scoundrill_rd *device,
    scoundrill_resource buffer, uint32_t offset, const uint8_t *data, uint32_t length);
/* GLSL compute source is trusted host code. Only descriptor set zero is exposed.
 * Bindings and their resources are retained until program destruction. Resources
 * cannot be destroyed while referenced. Push size is exact, aligned and <=128.
 * Texture arrays are supported; buffer bindings contain exactly one resource. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_compute_create(scoundrill_rd *device,
    const char *glsl, size_t length, const scoundrill_compute_binding *bindings,
    uint32_t binding_count, uint32_t push_size, scoundrill_resource *out);
/* New bindings share the existing compiled pipeline; this does not compile GLSL
 * or wait the GPU. Either program may be destroyed independently. Driver resource
 * retirement follows RenderingDevice frame fences, not a queue-idle per edit. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_compute_rebind(scoundrill_rd *device,
    scoundrill_resource prototype, const scoundrill_compute_binding *bindings,
    uint32_t binding_count, scoundrill_resource *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_compute_dispatch(scoundrill_rd *device,
    scoundrill_resource program, const void *push, uint32_t push_size,
    uint32_t groups_x, uint32_t groups_y, uint32_t groups_z);

/* The material samples RGBA8 as sRGB color, using nearest filtering. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_material_create_unlit(scoundrill_rd *device,
    scoundrill_resource texture, scoundrill_resource *out);

/* Shader text is trusted host-authored Godot spatial source. Length excludes a terminator.
 * Uniform names are NUL-terminated, and their types must match the shader declarations. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_material_create_spatial(scoundrill_rd *device,
    const char *source, size_t length, scoundrill_resource *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_material_set_texture(scoundrill_rd *device,
    scoundrill_resource material, const char *uniform, scoundrill_resource texture);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_material_set_float(scoundrill_rd *device,
    scoundrill_resource material, const char *uniform, float value);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_material_set_color(scoundrill_rd *device,
    scoundrill_resource material, const char *uniform, scoundrill_color value);

/* Indexed triangles have clockwise front faces. Edits preserve UVs and indices. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_mesh_create(scoundrill_rd *device,
    const scoundrill_vertex *vertices, uint32_t vertex_count, const uint32_t *indices,
    uint32_t index_count, scoundrill_resource *out);
/* Normals and tangents each contain vertex_count entries. Position edits preserve both. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_mesh_create_shaded(scoundrill_rd *device,
    const scoundrill_vertex *vertices, const scoundrill_position *normals,
    const scoundrill_tangent *tangents, uint32_t vertex_count, const uint32_t *indices,
    uint32_t index_count, scoundrill_resource *out);
/* Morphs are blended before skinning. Skin weights sum to one per vertex.
 * Skin is NULL with zero joints. Morphs is NULL with zero targets. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_mesh_create_deformable(scoundrill_rd *device,
    const scoundrill_vertex *vertices, const scoundrill_position *normals,
    const scoundrill_tangent *tangents, uint32_t vertex_count, const uint32_t *indices,
    uint32_t index_count, const scoundrill_mesh_deformation *deformation, scoundrill_resource *out);
/* A failed device write invalidates the scene's current frame and blocks rendering.
 * Repair the mesh with a successful whole-buffer update or destroy it. A failed
 * shaded upload requires a whole shaded update. Invalid inputs do not write. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_mesh_update_positions(scoundrill_rd *device,
    scoundrill_resource mesh, uint32_t first, const scoundrill_position *positions, uint32_t count);
/* Update a contiguous range of a CPU-shaded mesh. All arrays have count entries.
 * Preserves topology, UVs, material and instance handles, and updates local bounds.
 * Meshes with GPU skinning or morph targets use their deformation API instead.
 * Device write failures follow the mesh repair contract above. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_mesh_update_shaded(scoundrill_rd *device,
    scoundrill_resource mesh, uint32_t first, const scoundrill_position *positions,
    const scoundrill_position *normals, const scoundrill_tangent *tangents, uint32_t count);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_instance_create(scoundrill_rd *device,
    scoundrill_resource mesh, scoundrill_resource material, scoundrill_position position,
    scoundrill_resource *out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_instance_set_position(scoundrill_rd *device,
    scoundrill_resource instance, scoundrill_position position);

SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_instance_set_transform(scoundrill_rd *device,
    scoundrill_resource instance, const scoundrill_transform *transform);
/* A conservative local-space bounds override, useful for matching authored culling bounds. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_instance_set_bounds(scoundrill_rd *device,
    scoundrill_resource instance, scoundrill_position minimum, scoundrill_position extent);

/* Joint transforms map bind mesh space to posed mesh space and include inverse bind.
 * Morph weights use base * (1 - sum(weights)) + sum(target[i] * weights[i]).
 * The caller supplies conservative posed bounds in mesh-local space. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_instance_set_deformation(scoundrill_rd *device,
    scoundrill_resource instance, const scoundrill_transform *joints, uint32_t joint_count,
    const float *weights, uint32_t morph_count, scoundrill_position minimum, scoundrill_position extent);
/* Diagnostic GPU readback for a deformable instance drawn in the completed frame. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_instance_read_deformed(scoundrill_rd *device,
    scoundrill_resource instance, scoundrill_deformed_vertex *vertices, size_t capacity);

/* Referenced resources return BUSY. Closing the scene invalidates all its handles. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_resource_destroy(scoundrill_rd *device,
    scoundrill_resource resource);

/* Compile a built-in GLSL compute shader through Godot's runtime compiler. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_check_shader_compiler(scoundrill_rd *device);

/* Synchronous RGBA8 diagnostic for the device, submit, fence and readback path. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_clear_rgba8(scoundrill_rd *device,
    uint32_t width, uint32_t height, const uint8_t color[4], uint8_t *pixels, size_t capacity);

enum { SCOUNDRILL_FORWARD_PROBE_SIZE = 96 };

/* Render a fixed offscreen Forward+ triangle. Pixels are tightly packed RGBA8. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_draw_probe(scoundrill_rd *device,
    uint8_t *pixels, size_t capacity);

/* Test-only replay of the trusted fixture emitted by the pinned stock harness.
 * Baseline and edited each receive tightly packed RGBA8 and require capacity bytes. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_draw_reference(scoundrill_rd *device,
    const uint8_t *fixture, size_t length, uint8_t *baseline, uint8_t *edited, size_t capacity);

#ifdef __cplusplus
}
#endif

#undef SCOUNDRILL_RD_API
#endif
