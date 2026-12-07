#include "scoundrill_rd.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

static int require(const char *operation, scoundrill_rd_result actual,
        scoundrill_rd_result expected) {
    if (actual == expected) {
        return 1;
    }
    fprintf(stderr, "%s returned %d, expected %d\n", operation, actual, expected);
    return 0;
}

static void *verify_thread_affinity(void *argument) {
    scoundrill_rd *device = argument;
    return require("wrong-thread call", scoundrill_rd_check_shader_compiler(device),
        SCOUNDRILL_RD_WRONG_THREAD) ? NULL : argument;
}

static int read_shaded_scene(scoundrill_rd *device, uint8_t *pixels, size_t size) {
    return require("render shaded edit", scoundrill_rd_scene_render(device, 1.0 / 60.0, NULL), SCOUNDRILL_RD_OK) &&
        require("read shaded edit", scoundrill_rd_scene_read_rgba8(device, pixels, size), SCOUNDRILL_RD_OK);
}

static int verify_shaded_update(scoundrill_rd *device) {
    enum { size = 96, bytes = size * size * 4 };
    static const char shader[] =
        "shader_type spatial; render_mode unshaded, cull_disabled;"
        "void fragment() { ALBEDO = vec3(0.5 + 0.4 * NORMAL.x,"
        "0.5 + 0.4 * TANGENT.x, 0.5 + 0.4 * BINORMAL.y) * (0.5 + 0.5 * UV.x); }";
    scoundrill_vertex vertices[] = {
        {{-0.65f, -0.45f, 0}, 0, 0},
        {{0, 0.55f, 0}, 0.5f, 1},
        {{0.65f, -0.45f, 0}, 1, 0},
    };
    const uint32_t indices[] = {0, 1, 2};
    scoundrill_position normals[] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    scoundrill_tangent tangents[] = {{{1, 0, 0}, 1}, {{1, 0, 0}, 1}, {{1, 0, 0}, 1}};
    scoundrill_resource material, mesh, instance, reference_mesh, reference_instance;
    uint8_t original[bytes], edited[bytes], reference[bytes];
    if (!require("open shaded scene", scoundrill_rd_scene_open(device, size, size), SCOUNDRILL_RD_OK) ||
            !require("place camera", scoundrill_rd_scene_camera_ortho(device, 2, 0.01f, 10,
                    (scoundrill_position){0, 0, 2}), SCOUNDRILL_RD_OK) ||
            !require("create diagnostic material", scoundrill_rd_material_create_spatial(device,
                    shader, sizeof(shader) - 1, &material), SCOUNDRILL_RD_OK) ||
            !require("create shaded mesh", scoundrill_rd_mesh_create_shaded(device, vertices, normals,
                    tangents, 3, indices, 3, &mesh), SCOUNDRILL_RD_OK) ||
            !require("instance shaded mesh", scoundrill_rd_instance_create(device, mesh, material,
                    (scoundrill_position){0, 0, 0}, &instance), SCOUNDRILL_RD_OK) ||
            !read_shaded_scene(device, original, bytes)) {
        return 0;
    }
    vertices[1].position.x = 0.22f;
    normals[1] = (scoundrill_position){0.6f, 0, 0.8f};
    tangents[1] = (scoundrill_tangent){{0, 1, 0}, -1};
    const scoundrill_tangent invalid = {{0, 1, 0}, 0};
    if (!require("reject invalid shading without partial edit", scoundrill_rd_mesh_update_shaded(
                device, mesh, 1, &vertices[1].position, normals + 1, &invalid, 1),
                SCOUNDRILL_RD_INVALID_ARGUMENT) ||
            !require("reject an out-of-range shaded edit", scoundrill_rd_mesh_update_shaded(device,
                    mesh, 3, &vertices[1].position, normals + 1, tangents + 1, 1),
                    SCOUNDRILL_RD_INVALID_ARGUMENT) ||
            !read_shaded_scene(device, edited, bytes) || memcmp(original, edited, bytes) != 0 ||
            !require("update one shaded vertex", scoundrill_rd_mesh_update_shaded(device, mesh,
                    1, &vertices[1].position, normals + 1, tangents + 1, 1), SCOUNDRILL_RD_OK) ||
            !read_shaded_scene(device, edited, bytes) || memcmp(original, edited, bytes) == 0) {
        fprintf(stderr, "Partial shaded edit did not change only the expected frame.\n");
        return 0;
    }
    if (!require("release original instance", scoundrill_rd_resource_destroy(device, instance), SCOUNDRILL_RD_OK) ||
            !require("create equivalent shaded reference", scoundrill_rd_mesh_create_shaded(device,
                    vertices, normals, tangents, 3, indices, 3, &reference_mesh), SCOUNDRILL_RD_OK) ||
            !require("instance shaded reference", scoundrill_rd_instance_create(device, reference_mesh, material,
                    (scoundrill_position){0, 0, 0}, &reference_instance), SCOUNDRILL_RD_OK) ||
            !read_shaded_scene(device, reference, bytes) || memcmp(edited, reference, bytes) != 0) {
        fprintf(stderr, "Updated surface differs from a newly created shaded surface.\n");
        return 0;
    }
    vertices[1].position.x = 0;
    normals[1] = (scoundrill_position){0, 0, 1};
    tangents[1] = (scoundrill_tangent){{1, 0, 0}, 1};
    const scoundrill_position full_positions[] = {vertices[0].position, vertices[1].position, vertices[2].position};
    if (!require("restore the complete shaded buffer", scoundrill_rd_mesh_update_shaded(device,
                reference_mesh, 0, full_positions, normals, tangents, 3), SCOUNDRILL_RD_OK) ||
            !read_shaded_scene(device, edited, bytes) || memcmp(edited, original, bytes) != 0 ||
            !require("close shaded scene", scoundrill_rd_scene_close(device), SCOUNDRILL_RD_OK)) {
        return 0;
    }
    puts("Persistent partial and full shaded edits match rebuilt references.");
    return 1;
}

static int verify_device(scoundrill_rd *device) {
    if (!require("shutdown with live device", scoundrill_rd_shutdown(), SCOUNDRILL_RD_BUSY)) {
        return 0;
    }

    scoundrill_rd_adapter adapter;
    if (!require("query adapter", scoundrill_rd_get_adapter(device, &adapter), SCOUNDRILL_RD_OK)) {
        return 0;
    }
    if (!adapter.hardware) {
        fprintf(stderr, "Expected a hardware Vulkan adapter, found %s\n", adapter.name);
        return 0;
    }
    printf("Vulkan hardware adapter: %s\n", adapter.name);

    scoundrill_rd *duplicate = NULL;
    if (!require("duplicate device", scoundrill_rd_create(&duplicate), SCOUNDRILL_RD_BUSY) ||
            duplicate != NULL) {
        return 0;
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, verify_thread_affinity, device) != 0) {
        return 0;
    }
    void *thread_result = NULL;
    if (pthread_join(thread, &thread_result) != 0 || thread_result != NULL) {
        return 0;
    }
    if (!require("compile compute shader", scoundrill_rd_check_shader_compiler(device),
            SCOUNDRILL_RD_OK)) {
        return 0;
    }

    const uint8_t colors[][4] = {{17, 53, 91, 197}, {241, 101, 38, 255}};
    uint8_t pixels[7 * 5 * 4];
    if (!require("short readback buffer", scoundrill_rd_clear_rgba8(device,
            7, 5, colors[0], pixels, sizeof(pixels) - 1), SCOUNDRILL_RD_INVALID_ARGUMENT)) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(colors) / sizeof(colors[0]); ++i) {
        if (!require("clear and read back", scoundrill_rd_clear_rgba8(device,
                7, 5, colors[i], pixels, sizeof(pixels)), SCOUNDRILL_RD_OK)) {
            return 0;
        }
        for (size_t offset = 0; offset < sizeof(pixels); offset += 4) {
            if (memcmp(pixels + offset, colors[i], 4) != 0) {
                fprintf(stderr, "Pixel %zu differs in clear %zu\n", offset / 4, i);
                return 0;
            }
        }
    }
    const size_t size = SCOUNDRILL_FORWARD_PROBE_SIZE;
    uint8_t scene[SCOUNDRILL_FORWARD_PROBE_SIZE * SCOUNDRILL_FORWARD_PROBE_SIZE * 4];
    if (!require("render Forward+ triangle", scoundrill_rd_draw_probe(device,
            scene, sizeof(scene)), SCOUNDRILL_RD_OK)) {
        return 0;
    }
    const size_t center = (size / 2 * size + size / 2) * 4;
    const size_t corner = (6 * size + 6) * 4;
    if (scene[center] < 180 || scene[center + 1] > 85 || scene[center + 2] > 120
            || scene[corner] > 40 || scene[corner + 1] > 45 || scene[corner + 2] < 25) {
        fprintf(stderr, "Unexpected Forward+ center/background pixels\n");
        return 0;
    }
    printf("Forward+ center RGB %u %u %u, background RGB %u %u %u\n",
        (unsigned)scene[center], (unsigned)scene[center + 1], (unsigned)scene[center + 2],
        (unsigned)scene[corner], (unsigned)scene[corner + 1], (unsigned)scene[corner + 2]);
    return verify_shaded_update(device);
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--expect-no-device") == 0) {
        scoundrill_rd *device = NULL;
        return require("unavailable Vulkan", scoundrill_rd_create(&device),
            SCOUNDRILL_RD_DEVICE_ERROR) && device == NULL &&
            require("shutdown after failed create", scoundrill_rd_shutdown(), SCOUNDRILL_RD_OK)
            ? 0 : 1;
    }

    for (int i = 0; i < 3; ++i) {
        scoundrill_rd *device = NULL;
        if (!require("create device", scoundrill_rd_create(&device), SCOUNDRILL_RD_OK) ||
                device == NULL) {
            return 1;
        }
        const int passed = verify_device(device);
        if (!require("destroy device", scoundrill_rd_destroy(device), SCOUNDRILL_RD_OK) ||
                !passed) {
            return 1;
        }
    }
    scoundrill_rd *device = NULL;
    if (!require("shutdown", scoundrill_rd_shutdown(), SCOUNDRILL_RD_OK) ||
            !require("create after shutdown", scoundrill_rd_create(&device), SCOUNDRILL_RD_SHUT_DOWN) ||
            device != NULL) {
        return 1;
    }
    puts("Standalone Vulkan device and Forward+ rendering checks passed.");
    return 0;
}
