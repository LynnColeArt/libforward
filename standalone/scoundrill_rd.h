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

typedef struct scoundrill_rd_adapter {
    uint32_t hardware;
    char name[256];
} scoundrill_rd_adapter;

/* The first create call with a valid output pointer binds the library to that thread.
 * One device may be live at a time. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_create(scoundrill_rd **out);
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_destroy(scoundrill_rd *device);

/* After destroying the last device, tear down the process-local core. Call before unloading. */
SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_shutdown(void);

SCOUNDRILL_RD_API scoundrill_rd_result scoundrill_rd_get_adapter(scoundrill_rd *device,
    scoundrill_rd_adapter *out);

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
