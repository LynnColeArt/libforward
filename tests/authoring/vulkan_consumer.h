#ifndef SCOUNDRILL_VULKAN_CONSUMER_H
#define SCOUNDRILL_VULKAN_CONSUMER_H

#include "scoundrill_rd.h"

/* Copy into a consumer-owned GPU image. Optional host bytes verify that copy. */
int copy_viewport_image(const scoundrill_vulkan_frame *frame, uint8_t *pixels, size_t capacity);

#endif
