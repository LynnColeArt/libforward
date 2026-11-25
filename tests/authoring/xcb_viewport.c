#define _POSIX_C_SOURCE 200809L
#define VK_USE_PLATFORM_XCB_KHR

#include "xcb_viewport.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

struct xcb_viewport {
    xcb_connection_t *connection;
    xcb_window_t window;
    xcb_atom_t protocols, delete_window;
    viewport_size window_size;
    int mapped;

    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkExtent2D extent;
    VkSurfaceFormatKHR format;
    VkPresentModeKHR present_mode;
    VkFormat source_format;
    VkImage *images;
    VkSemaphore *ready;
    uint32_t image_count;

    VkSemaphore acquired;
    VkCommandPool pool;
    VkCommandBuffer command;
    VkQueryPool timestamps;
    uint32_t timestamp_bits;
    float timestamp_period;
};

uint64_t viewport_now_ns(void) {
    struct timespec timestamp;
    clock_gettime(CLOCK_MONOTONIC, &timestamp);
    return (uint64_t)timestamp.tv_sec * 1000000000 + timestamp.tv_nsec;
}

static int vk_ok(VkResult result, const char *action) {
    if (result == VK_SUCCESS) return 1;
    fprintf(stderr, "%s returned Vulkan status %d\n", action, result);
    return 0;
}

static int xcb_ok(xcb_connection_t *connection, xcb_void_cookie_t cookie) {
    xcb_generic_error_t *error = xcb_request_check(connection, cookie);
    if (!error) return 1;
    fprintf(stderr, "X11 request returned error %u\n", error->error_code);
    free(error);
    return 0;
}

static xcb_atom_t intern_atom(xcb_connection_t *connection, const char *name) {
    xcb_intern_atom_cookie_t cookie = xcb_intern_atom(connection, 0, strlen(name), name);
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(connection, cookie, NULL);
    xcb_atom_t atom = reply ? reply->atom : XCB_ATOM_NONE;
    free(reply);
    return atom;
}

static int create_window(xcb_viewport *view, viewport_size initial, uint32_t fixed_size_test) {
    int screen_index;
    view->connection = xcb_connect(NULL, &screen_index);
    if (xcb_connection_has_error(view->connection)) {
        fprintf(stderr, "Could not connect to the X11 display\n");
        return 0;
    }
    xcb_connection_t *connection = view->connection;
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(connection));
    for (int i = 0; i < screen_index && screens.rem; ++i) xcb_screen_next(&screens);
    if (!screens.rem) return 0;
    xcb_screen_t *screen = screens.data;

    const uint32_t attributes[] = {fixed_size_test, XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    const xcb_window_t window = xcb_generate_id(connection);
    if (!xcb_ok(connection, xcb_create_window_checked(connection, XCB_COPY_FROM_PARENT, window,
            screen->root, 0, 0, initial.width, initial.height, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
            screen->root_visual, XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, attributes))) return 0;
    view->window = window;
    view->window_size = initial;
    view->protocols = intern_atom(connection, "WM_PROTOCOLS");
    view->delete_window = intern_atom(connection, "WM_DELETE_WINDOW");
    if (!view->protocols || !view->delete_window) return 0;
    const char title[] = "Scoundrill standalone viewport";
    return xcb_ok(connection, xcb_change_property_checked(connection, XCB_PROP_MODE_REPLACE,
               window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, sizeof(title) - 1, title)) &&
           xcb_ok(connection, xcb_change_property_checked(connection, XCB_PROP_MODE_REPLACE,
               window, view->protocols, XCB_ATOM_ATOM, 32, 1, &view->delete_window)) &&
           xcb_ok(connection, xcb_map_window_checked(connection, window));
}

static int choose_format(xcb_viewport *view) {
    uint32_t count = 0;
    if (!vk_ok(vkGetPhysicalDeviceSurfaceFormatsKHR(view->physical, view->surface, &count, NULL),
            "enumerate surface formats") || !count) return 0;
    VkSurfaceFormatKHR *formats = calloc(count, sizeof(*formats));
    if (!formats) return 0;
    int found = 0;
    if (vk_ok(vkGetPhysicalDeviceSurfaceFormatsKHR(view->physical, view->surface, &count, formats),
            "read surface formats")) {
        // Preserve the transfer function when blitting encoded viewport colors.
        const VkFormat alternate = view->source_format == VK_FORMAT_R8G8B8A8_SRGB ?
            VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
        for (uint32_t i = 0; i < count; ++i) {
            VkSurfaceFormatKHR candidate = formats[i];
            if (candidate.format == VK_FORMAT_UNDEFINED) candidate.format = view->source_format;
            if ((candidate.format != view->source_format && candidate.format != alternate) ||
                    candidate.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
            VkFormatProperties properties;
            vkGetPhysicalDeviceFormatProperties(view->physical, candidate.format, &properties);
            if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) continue;
            found = 1;
            view->format = candidate;
            if (candidate.format == view->source_format) break;
        }
    }
    free(formats);
    if (!found) fprintf(stderr, "No blit-compatible X11 swapchain format for source format %u\n", view->source_format);
    return found;
}

static int choose_present_mode(xcb_viewport *view, uint32_t uncapped) {
    view->present_mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!uncapped) return 1;
    uint32_t count = 0;
    if (!vk_ok(vkGetPhysicalDeviceSurfacePresentModesKHR(view->physical, view->surface, &count, NULL),
            "enumerate presentation modes") || !count) return 0;
    VkPresentModeKHR *modes = calloc(count, sizeof(*modes));
    if (!modes) return 0;
    int available = 0;
    if (vk_ok(vkGetPhysicalDeviceSurfacePresentModesKHR(view->physical, view->surface, &count, modes),
            "read presentation modes")) {
        for (uint32_t i = 0; i < count; ++i) available |= modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    free(modes);
    if (!available) fprintf(stderr, "The X11 surface does not support immediate presentation\n");
    view->present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    return available;
}

static int init_gpu(xcb_viewport *view, uint32_t uncapped) {
    const VkXcbSurfaceCreateInfoKHR surface_info = {
        .sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
        .connection = view->connection, .window = view->window,
    };
    if (!vk_ok(vkCreateXcbSurfaceKHR(view->instance, &surface_info, NULL, &view->surface),
            "create XCB surface")) return 0;
    VkBool32 present_supported;
    if (!vk_ok(vkGetPhysicalDeviceSurfaceSupportKHR(view->physical, view->family, view->surface,
            &present_supported), "check graphics queue surface support")) return 0;
    if (!present_supported) {
        fprintf(stderr, "The renderer graphics queue cannot present to this X11 surface\n");
        return 0;
    }
    VkFormatProperties source;
    vkGetPhysicalDeviceFormatProperties(view->physical, view->source_format, &source);
    if (!(source.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
            !choose_format(view) || !choose_present_mode(view, uncapped)) return 0;

    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(view->physical, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    if (!families) return 0;
    vkGetPhysicalDeviceQueueFamilyProperties(view->physical, &count, families);
    if (view->family < count) view->timestamp_bits = families[view->family].timestampValidBits;
    free(families);
    if (!view->timestamp_bits) {
        fprintf(stderr, "The renderer graphics queue does not support timestamps\n");
        return 0;
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(view->physical, &properties);
    view->timestamp_period = properties.limits.timestampPeriod;

    const VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    const VkCommandPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = view->family,
    };
    const VkQueryPoolCreateInfo timestamps = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2,
    };
    if (!vk_ok(vkCreateSemaphore(view->device, &semaphore, NULL, &view->acquired), "create acquire semaphore") ||
            !vk_ok(vkCreateCommandPool(view->device, &pool, NULL, &view->pool), "create blit command pool") ||
            !vk_ok(vkCreateQueryPool(view->device, &timestamps, NULL, &view->timestamps), "create blit timestamps")) return 0;
    const VkCommandBufferAllocateInfo command = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = view->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    return vk_ok(vkAllocateCommandBuffers(view->device, &command, &view->command), "allocate blit command buffer");
}

xcb_viewport *viewport_open(const scoundrill_vulkan_frame *frame, viewport_size initial,
        uint32_t fixed_size_test, uint32_t uncapped) {
    xcb_viewport *view = calloc(1, sizeof(*view));
    if (!view) return NULL;
    view->instance = (VkInstance)(uintptr_t)frame->instance;
    view->physical = (VkPhysicalDevice)(uintptr_t)frame->physical_device;
    view->device = (VkDevice)(uintptr_t)frame->device;
    view->queue = (VkQueue)(uintptr_t)frame->queue;
    view->family = frame->queue_family;
    view->source_format = frame->format;
    if (create_window(view, initial, fixed_size_test) && init_gpu(view, uncapped)) return view;
    viewport_close(view);
    return NULL;
}

static void destroy_swapchain(xcb_viewport *view) {
    if (view->ready) {
        for (uint32_t i = 0; i < view->image_count; ++i) {
            if (view->ready[i]) vkDestroySemaphore(view->device, view->ready[i], NULL);
        }
    }
    if (view->swapchain) vkDestroySwapchainKHR(view->device, view->swapchain, NULL);
    free(view->images);
    free(view->ready);
    view->images = NULL;
    view->ready = NULL;
    view->image_count = 0;
    view->swapchain = VK_NULL_HANDLE;
}

void viewport_close(xcb_viewport *view) {
    if (!view) return;
    if (view->swapchain) vkDeviceWaitIdle(view->device);
    destroy_swapchain(view);
    if (view->timestamps) vkDestroyQueryPool(view->device, view->timestamps, NULL);
    if (view->pool) vkDestroyCommandPool(view->device, view->pool, NULL);
    if (view->acquired) vkDestroySemaphore(view->device, view->acquired, NULL);
    if (view->surface) vkDestroySurfaceKHR(view->instance, view->surface, NULL);
    if (view->window) xcb_destroy_window(view->connection, view->window);
    if (view->connection) xcb_disconnect(view->connection);
    free(view);
}

viewport_result viewport_poll(xcb_viewport *view, viewport_size *window) {
    xcb_generic_event_t *event;
    int closed = view->window == XCB_WINDOW_NONE;
    while ((event = xcb_poll_for_event(view->connection))) {
        switch (event->response_type & 0x7f) {
            case XCB_MAP_NOTIFY:
                view->mapped = 1;
                break;
            case XCB_UNMAP_NOTIFY:
                view->mapped = 0;
                break;
            case XCB_CONFIGURE_NOTIFY: {
                const xcb_configure_notify_event_t *size = (const xcb_configure_notify_event_t *)event;
                view->window_size = (viewport_size){size->width, size->height};
                break;
            }
            case XCB_CLIENT_MESSAGE: {
                const xcb_client_message_event_t *message = (const xcb_client_message_event_t *)event;
                if (message->type == view->protocols && message->format == 32 &&
                        message->data.data32[0] == view->delete_window) closed = 1;
                break;
            }
            case XCB_DESTROY_NOTIFY:
                view->window = XCB_WINDOW_NONE;
                closed = 1;
                break;
        }
        free(event);
    }
    if (xcb_connection_has_error(view->connection)) return VIEWPORT_ERROR;
    if (closed) return VIEWPORT_CLOSED;
    *window = view->mapped ? view->window_size : (viewport_size){0, 0};
    return view->mapped ? VIEWPORT_OK : VIEWPORT_RETRY;
}

void viewport_wait_events(xcb_viewport *view) {
    struct pollfd descriptor = {.fd = xcb_get_file_descriptor(view->connection), .events = POLLIN};
    poll(&descriptor, 1, 16);
}

viewport_result viewport_request_size(xcb_viewport *view, viewport_size size) {
    const uint32_t values[] = {size.width, size.height};
    return xcb_ok(view->connection, xcb_configure_window_checked(view->connection, view->window,
        XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values)) ? VIEWPORT_OK : VIEWPORT_ERROR;
}

static uint32_t clamp_extent(uint32_t value, uint32_t min, uint32_t max) {
    return value < min ? min : (value > max ? max : value);
}

viewport_result viewport_resize(xcb_viewport *view, viewport_size window, viewport_size *drawable) {
    VkSurfaceCapabilitiesKHR capabilities;
    if (!vk_ok(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(view->physical, view->surface, &capabilities),
            "query surface capabilities")) return VIEWPORT_ERROR;
    VkExtent2D extent = capabilities.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = clamp_extent(window.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
        extent.height = clamp_extent(window.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
    }
    if (extent.width < 2 || extent.height < 2) return VIEWPORT_RETRY;
    if (!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        fprintf(stderr, "The X11 surface does not support Vulkan blit destinations\n");
        return VIEWPORT_ERROR;
    }
    uint32_t images = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount && images > capabilities.maxImageCount) images = capabilities.maxImageCount;
    const VkCompositeAlphaFlagsKHR alpha = capabilities.supportedCompositeAlpha;
    const VkSwapchainCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = view->surface,
        .minImageCount = images, .imageFormat = view->format.format, .imageColorSpace = view->format.colorSpace,
        .imageExtent = extent, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = capabilities.currentTransform,
        .compositeAlpha = alpha & (0u - alpha), .presentMode = view->present_mode, .clipped = VK_TRUE,
        .oldSwapchain = view->swapchain,
    };
    if (view->swapchain && !vk_ok(vkDeviceWaitIdle(view->device), "drain swapchain before resize")) return VIEWPORT_ERROR;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    const VkResult created = vkCreateSwapchainKHR(view->device, &info, NULL, &swapchain);
    destroy_swapchain(view);
    if (created == VK_ERROR_OUT_OF_DATE_KHR) return VIEWPORT_RETRY;
    if (!vk_ok(created, "create Vulkan swapchain")) return VIEWPORT_ERROR;
    view->swapchain = swapchain;
    if (!vk_ok(vkGetSwapchainImagesKHR(view->device, swapchain, &view->image_count, NULL),
            "count swapchain images") || !view->image_count) return VIEWPORT_ERROR;
    view->images = calloc(view->image_count, sizeof(*view->images));
    view->ready = calloc(view->image_count, sizeof(*view->ready));
    if (!view->images || !view->ready ||
            !vk_ok(vkGetSwapchainImagesKHR(view->device, swapchain, &view->image_count, view->images),
                "get swapchain images")) return VIEWPORT_ERROR;
    const VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < view->image_count; ++i) {
        if (!vk_ok(vkCreateSemaphore(view->device, &semaphore, NULL, &view->ready[i]),
                "create image-specific present semaphore")) return VIEWPORT_ERROR;
    }
    view->extent = extent;
    *drawable = (viewport_size){extent.width, extent.height};
    return VIEWPORT_OK;
}

static int record_blit(xcb_viewport *view, VkImage destination, const scoundrill_vulkan_frame *frame) {
    const VkCommandBuffer command = view->command;
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (!vk_ok(vkResetCommandPool(view->device, view->pool, 0), "reset blit command pool") ||
            !vk_ok(vkBeginCommandBuffer(command, &begin), "begin blit")) return 0;
    vkCmdResetQueryPool(command, view->timestamps, 0, 2);
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = destination, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, 1, &barrier);
    const VkImageSubresourceLayers layers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const VkImageBlit region = {
        .srcSubresource = layers, .srcOffsets = {{0, 0, 0}, {frame->width, frame->height, 1}},
        .dstSubresource = layers, .dstOffsets = {{0, 0, 0}, {view->extent.width, view->extent.height, 1}},
    };
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TRANSFER_BIT, view->timestamps, 0);
    vkCmdBlitImage(command, (VkImage)frame->image, frame->layout, destination,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TRANSFER_BIT, view->timestamps, 1);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0, 0, NULL, 0, NULL, 1, &barrier);
    return vk_ok(vkEndCommandBuffer(command), "end blit");
}

viewport_result viewport_present(xcb_viewport *view, const scoundrill_vulkan_frame *frame, viewport_times *times) {
    if (!view->swapchain || frame->format != view->source_format ||
            frame->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
            frame->width != view->extent.width || frame->height != view->extent.height) return VIEWPORT_ERROR;
    uint32_t index;
    uint64_t start = viewport_now_ns();
    const VkResult acquired = vkAcquireNextImageKHR(view->device, view->swapchain,
        250000000, view->acquired, VK_NULL_HANDLE, &index);
    times->image_acquire_ns = viewport_now_ns() - start;
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) return VIEWPORT_RECONFIGURE;
    if (acquired == VK_TIMEOUT || acquired == VK_NOT_READY) return VIEWPORT_RETRY;
    if (acquired != VK_SUBOPTIMAL_KHR && !vk_ok(acquired, "acquire swapchain image")) return VIEWPORT_ERROR;

    start = viewport_now_ns();
    if (!record_blit(view, view->images[index], frame)) return VIEWPORT_ERROR;
    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
    // Reacquiring this image protects reuse of its presentation wait semaphore.
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
        .pWaitSemaphores = &view->acquired, .pWaitDstStageMask = &wait,
        .commandBufferCount = 1, .pCommandBuffers = &view->command,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &view->ready[index],
    };
    if (!vk_ok(vkQueueSubmit(view->queue, 1, &submit, VK_NULL_HANDLE), "submit blit")) return VIEWPORT_ERROR;
    times->submit_ns = viewport_now_ns() - start;

    const VkPresentInfoKHR present = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &view->ready[index],
        .swapchainCount = 1, .pSwapchains = &view->swapchain, .pImageIndices = &index,
    };
    start = viewport_now_ns();
    const VkResult presented = vkQueuePresentKHR(view->queue, &present);
    times->present_ns = viewport_now_ns() - start;
    if (presented == VK_ERROR_OUT_OF_DATE_KHR || presented == VK_SUBOPTIMAL_KHR) return VIEWPORT_RECONFIGURE;
    return vk_ok(presented, "present swapchain image") ? VIEWPORT_OK : VIEWPORT_ERROR;
}

viewport_result viewport_read_timestamps(xcb_viewport *view, viewport_times *times) {
    uint64_t stamps[2];
    if (!vk_ok(vkGetQueryPoolResults(view->device, view->timestamps, 0, 2, sizeof(stamps), stamps,
            sizeof(stamps[0]), VK_QUERY_RESULT_64_BIT), "read GPU blit timestamps")) return VIEWPORT_ERROR;
    const uint64_t mask = UINT64_MAX >> (64 - view->timestamp_bits);
    times->gpu_blit_ns = (uint64_t)((double)((stamps[1] - stamps[0]) & mask) * view->timestamp_period);
    return VIEWPORT_OK;
}
