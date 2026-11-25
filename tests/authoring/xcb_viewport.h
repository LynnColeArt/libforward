#ifndef SCOUNDRILL_XCB_VIEWPORT_H
#define SCOUNDRILL_XCB_VIEWPORT_H

#include "scoundrill_rd.h"

typedef struct xcb_viewport xcb_viewport;

typedef enum viewport_result {
    VIEWPORT_OK,
    VIEWPORT_RETRY,
    VIEWPORT_RECONFIGURE,
    VIEWPORT_CLOSED,
    VIEWPORT_ERROR,
} viewport_result;

typedef struct viewport_size {
    uint32_t width, height;
} viewport_size;

typedef struct viewport_times {
    uint64_t image_acquire_ns, submit_ns, present_ns, gpu_blit_ns;
} viewport_times;

xcb_viewport *viewport_open(const scoundrill_vulkan_frame *frame, viewport_size initial,
    uint32_t fixed_size_test, uint32_t uncapped);
void viewport_close(xcb_viewport *view);
viewport_result viewport_poll(xcb_viewport *view, viewport_size *window);
viewport_result viewport_request_size(xcb_viewport *view, viewport_size size);
viewport_result viewport_resize(xcb_viewport *view, viewport_size window, viewport_size *drawable);
viewport_result viewport_present(xcb_viewport *view, const scoundrill_vulkan_frame *frame, viewport_times *times);
/* Read the blit timestamps after releasing the renderer frame lease. */
viewport_result viewport_read_timestamps(xcb_viewport *view, viewport_times *times);
uint64_t viewport_now_ns(void);
void viewport_wait_events(xcb_viewport *view);

#endif
