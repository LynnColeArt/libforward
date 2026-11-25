#include "vulkan_consumer.h"

#include <string.h>
#include <vulkan/vulkan.h>

static uint32_t memory_type(VkPhysicalDevice physical, uint32_t allowed, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if ((allowed & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return UINT32_MAX;
}

int copy_viewport_image(const scoundrill_vulkan_frame *frame, uint8_t *pixels, size_t capacity) {
    const VkDevice device = (VkDevice)(uintptr_t)frame->device;
    const VkPhysicalDevice physical = (VkPhysicalDevice)(uintptr_t)frame->physical_device;
    const VkQueue queue = (VkQueue)(uintptr_t)frame->queue;
    const VkImage source = (VkImage)frame->image;
    const size_t bytes = (size_t)frame->width * frame->height * 4;
    if (frame->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
            (frame->format != VK_FORMAT_R8G8B8A8_UNORM && frame->format != VK_FORMAT_R8G8B8A8_SRGB) ||
            (pixels && capacity < bytes)) {
        return 1;
    }

    VkImage viewport = VK_NULL_HANDLE;
    VkDeviceMemory viewport_memory = VK_NULL_HANDLE, staging_memory = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    int result = 1;

    const VkExtent3D size = {frame->width, frame->height, 1};
    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = frame->format, .extent = size, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(device, &image_info, NULL, &viewport) != VK_SUCCESS) goto cleanup;
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(device, viewport, &requirements);
    VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(physical, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    if (allocation.memoryTypeIndex == UINT32_MAX ||
            vkAllocateMemory(device, &allocation, NULL, &viewport_memory) != VK_SUCCESS ||
            vkBindImageMemory(device, viewport, viewport_memory, 0) != VK_SUCCESS) goto cleanup;

    if (pixels) {
        VkBufferCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vkCreateBuffer(device, &info, NULL, &staging) != VK_SUCCESS) goto cleanup;
        vkGetBufferMemoryRequirements(device, staging, &requirements);
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memory_type(physical, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (allocation.memoryTypeIndex == UINT32_MAX ||
                vkAllocateMemory(device, &allocation, NULL, &staging_memory) != VK_SUCCESS ||
                vkBindBufferMemory(device, staging, staging_memory, 0) != VK_SUCCESS) goto cleanup;
    }

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = frame->queue_family,
    };
    if (vkCreateCommandPool(device, &pool_info, NULL, &pool) != VK_SUCCESS) goto cleanup;
    VkCommandBufferAllocateInfo commands = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VkCommandBuffer command;
    VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vkAllocateCommandBuffers(device, &commands, &command) != VK_SUCCESS ||
            vkBeginCommandBuffer(command, &begin) != VK_SUCCESS) goto cleanup;

    VkImageMemoryBarrier image_barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = viewport, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, NULL, 0, NULL, 1, &image_barrier);
    const VkImageSubresourceLayers layer = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const VkImageCopy copy = {.srcSubresource = layer, .dstSubresource = layer, .extent = size};
    vkCmdCopyImage(command, source, frame->layout, viewport, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

    if (pixels) {
        image_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        image_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        image_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        image_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 1, &image_barrier);
        VkBufferImageCopy region = {.imageSubresource = layer, .imageExtent = size};
        vkCmdCopyImageToBuffer(command, viewport, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);
        VkBufferMemoryBarrier host_barrier = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = staging, .size = VK_WHOLE_SIZE,
        };
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 1, &host_barrier, 0, NULL);
    }

    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command,
    };
    if (vkEndCommandBuffer(command) != VK_SUCCESS ||
            vkCreateFence(device, &fence_info, NULL, &fence) != VK_SUCCESS ||
            vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS ||
            vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) goto cleanup;

    if (pixels) {
        void *mapped;
        if (vkMapMemory(device, staging_memory, 0, bytes, 0, &mapped) != VK_SUCCESS) goto cleanup;
        memcpy(pixels, mapped, bytes);
        vkUnmapMemory(device, staging_memory);
    }
    result = 0;

cleanup:
    if (fence) vkDestroyFence(device, fence, NULL);
    if (pool) vkDestroyCommandPool(device, pool, NULL);
    if (staging) vkDestroyBuffer(device, staging, NULL);
    if (staging_memory) vkFreeMemory(device, staging_memory, NULL);
    if (viewport) vkDestroyImage(device, viewport, NULL);
    if (viewport_memory) vkFreeMemory(device, viewport_memory, NULL);
    return result;
}
