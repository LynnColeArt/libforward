#define _POSIX_C_SOURCE 200809L
#include "scoundrill_rd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        return 0; \
    } \
} while (0)

enum { size = 96, frame_bytes = size * size * 4 };

static int unchanged_output_unavailable(scoundrill_rd *device) {
    uint8_t pixels[frame_bytes];
    memset(pixels, 0x5a, sizeof(pixels));
    scoundrill_vulkan_frame frame;
    CHECK(scoundrill_rd_scene_render(device, 0, NULL) == SCOUNDRILL_RD_DEVICE_ERROR);
    CHECK(scoundrill_rd_scene_read_rgba8(device, pixels, sizeof(pixels)) == SCOUNDRILL_RD_BUSY);
    CHECK(scoundrill_rd_scene_acquire_vulkan_frame(device, &frame) == SCOUNDRILL_RD_BUSY);
    for (size_t i = 0; i < sizeof(pixels); ++i) CHECK(pixels[i] == 0x5a);
    return 1;
}

static int verify_failure(scoundrill_rd *device, unsigned offset, unsigned bytes, int mode) {
    const char shader[] = "shader_type spatial; render_mode unshaded, cull_disabled;"
        "void fragment() { ALBEDO = vec3(0.5 + 0.4 * NORMAL.x,"
        "0.5 + 0.4 * TANGENT.x, 0.5 + 0.4 * BINORMAL.y); }";
    scoundrill_vertex vertices[] = {
        {{-0.65f, -0.45f, 0}, 0, 0}, {{0, 0.55f, 0}, 0.5f, 1}, {{0.65f, -0.45f, 0}, 1, 0},
    };
    scoundrill_position normals[] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    scoundrill_tangent tangents[] = {{{1, 0, 0}, 1}, {{1, 0, 0}, 1}, {{1, 0, 0}, 1}};
    const uint32_t indices[] = {0, 1, 2};
    const scoundrill_position origin = {0, 0, 0};
    scoundrill_resource material, mesh, instance;
    uint8_t original[frame_bytes], recovered[frame_bytes], reference[frame_bytes];
    CHECK(scoundrill_rd_scene_open(device, size, size) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_scene_camera_ortho(device, 2, 0.01f, 10,
                (scoundrill_position){0, 0, 2}) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_material_create_spatial(device, shader, sizeof(shader) - 1,
                &material) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_mesh_create_shaded(device, vertices, normals, tangents, 3,
                indices, 3, &mesh) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_instance_create(device, mesh, material, origin, &instance) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_scene_render(device, 0, NULL) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_scene_read_rgba8(device, original, sizeof(original)) == SCOUNDRILL_RD_OK);

    vertices[1].position.x = 0.22f;
    if (mode != 2) {
        normals[1] = (scoundrill_position){0.6f, 0, 0.8f};
        tangents[1] = (scoundrill_tangent){{0, 1, 0}, -1};
    }
    scoundrill_position positions[] = {vertices[0].position, vertices[1].position, vertices[2].position};

    char target[32];
    snprintf(target, sizeof(target), "%u:%u", offset, bytes);
    CHECK(setenv("SCOUNDRILL_TEST_UPLOAD", target, 1) == 0);
    if (mode == 2) {
        CHECK(scoundrill_rd_mesh_update_positions(device, mesh, 1, positions + 1, 1) ==
                SCOUNDRILL_RD_DEVICE_ERROR);
    } else if (offset == 0) {
        CHECK(scoundrill_rd_mesh_update_shaded(device, mesh, 0, positions, normals, tangents, 3) ==
                SCOUNDRILL_RD_DEVICE_ERROR);
    } else {
        CHECK(scoundrill_rd_mesh_update_shaded(device, mesh, 1, positions + 1, normals + 1, tangents + 1, 1) ==
                SCOUNDRILL_RD_DEVICE_ERROR);
    }
    CHECK(unsetenv("SCOUNDRILL_TEST_UPLOAD") == 0);
    CHECK(unchanged_output_unavailable(device));
    if (mode == 3) {
        // Owner teardown may flush earlier staged copies without rendering.
        CHECK(scoundrill_rd_scene_close(device) == SCOUNDRILL_RD_OK);
        puts("PASS close with a quarantined mesh");
        return 1;
    }
    if (mode == 2) {
        CHECK(scoundrill_rd_mesh_update_positions(device, mesh, 1, positions + 1, 1) ==
                SCOUNDRILL_RD_DEVICE_ERROR);
        CHECK(scoundrill_rd_mesh_update_positions(device, mesh, 0, positions, 3) == SCOUNDRILL_RD_OK);
    } else {
        CHECK(scoundrill_rd_mesh_update_shaded(device, mesh, 1, positions + 1, normals + 1, tangents + 1, 1) ==
                SCOUNDRILL_RD_DEVICE_ERROR);
        CHECK(scoundrill_rd_mesh_update_positions(device, mesh, 0, positions, 3) == SCOUNDRILL_RD_DEVICE_ERROR);
        CHECK(setenv("SCOUNDRILL_TEST_UPLOAD", "0:60", 1) == 0);
        CHECK(scoundrill_rd_mesh_update_shaded(device, mesh, 0, positions, normals, tangents, 3) ==
                SCOUNDRILL_RD_DEVICE_ERROR);
        CHECK(unsetenv("SCOUNDRILL_TEST_UPLOAD") == 0);
        CHECK(unchanged_output_unavailable(device));
        if (mode == 1) {
            // Recover a different revision by replacing the quarantined resource.
            vertices[1].position.x = -0.31f;
            CHECK(scoundrill_rd_resource_destroy(device, instance) == SCOUNDRILL_RD_OK);
            CHECK(scoundrill_rd_resource_destroy(device, mesh) == SCOUNDRILL_RD_OK);
            CHECK(setenv("SCOUNDRILL_TEST_VERTEX_CREATE", "60", 1) == 0);
            CHECK(scoundrill_rd_mesh_create_shaded(device, vertices, normals, tangents, 3,
                        indices, 3, &mesh) == SCOUNDRILL_RD_DEVICE_ERROR);
            CHECK(mesh == 0);
            CHECK(unsetenv("SCOUNDRILL_TEST_VERTEX_CREATE") == 0);
            CHECK(setenv("SCOUNDRILL_TEST_BUFFER_MAP", "60", 1) == 0);
            CHECK(scoundrill_rd_mesh_create_shaded(device, vertices, normals, tangents, 3,
                        indices, 3, &mesh) == SCOUNDRILL_RD_DEVICE_ERROR);
            CHECK(mesh == 0);
            CHECK(unsetenv("SCOUNDRILL_TEST_BUFFER_MAP") == 0);
            CHECK(scoundrill_rd_mesh_create_shaded(device, vertices, normals, tangents, 3,
                        indices, 3, &mesh) == SCOUNDRILL_RD_OK);
            CHECK(scoundrill_rd_instance_create(device, mesh, material, origin, &instance) ==
                    SCOUNDRILL_RD_OK);
        } else {
            CHECK(scoundrill_rd_mesh_update_shaded(device, mesh, 0, positions, normals, tangents, 3) ==
                    SCOUNDRILL_RD_OK);
        }
    }

    CHECK(scoundrill_rd_scene_render(device, 0, NULL) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_scene_read_rgba8(device, recovered, sizeof(recovered)) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_resource_destroy(device, instance) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_resource_destroy(device, mesh) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_mesh_create_shaded(device, vertices, normals, tangents, 3,
                indices, 3, &mesh) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_instance_create(device, mesh, material, origin, &instance) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_scene_render(device, 0, NULL) == SCOUNDRILL_RD_OK);
    CHECK(scoundrill_rd_scene_read_rgba8(device, reference, sizeof(reference)) == SCOUNDRILL_RD_OK);
    CHECK(memcmp(original, recovered, sizeof(original)) != 0);
    CHECK(memcmp(recovered, reference, sizeof(recovered)) == 0);
    CHECK(scoundrill_rd_scene_close(device) == SCOUNDRILL_RD_OK);
    printf("PASS fault at offset %u, size %u, recovery mode %d\n", offset, bytes, mode);
    return 1;
}

static int verify(scoundrill_rd *device) {
    return verify_failure(device, 12, 12, 0) &&
        verify_failure(device, 44, 8, 0) &&
        verify_failure(device, 44, 8, 1) &&
        verify_failure(device, 0, 60, 0) &&
        verify_failure(device, 12, 12, 2) &&
        verify_failure(device, 44, 8, 3);
}

int main(void) {
    scoundrill_rd *device = NULL;
    if (scoundrill_rd_create(&device) != SCOUNDRILL_RD_OK) return EXIT_FAILURE;
    const int passed = verify(device);
    if (scoundrill_rd_destroy(device) != SCOUNDRILL_RD_OK ||
            scoundrill_rd_shutdown() != SCOUNDRILL_RD_OK || !passed) return EXIT_FAILURE;
    return EXIT_SUCCESS;
}
