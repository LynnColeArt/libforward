#include <volk.h>

#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(VkResult result, const char *operation) {
    if (result != VK_SUCCESS) {
        throw std::runtime_error(std::string(operation) + " returned " + std::to_string(result));
    }
}

struct Context {
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    Context() = default;
    Context(const Context &) = delete;
    Context &operator=(const Context &) = delete;

    ~Context() {
        if (device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
            if (fence != VK_NULL_HANDLE) {
                vkDestroyFence(device, fence, nullptr);
            }
            vkDestroyDevice(device, nullptr);
        }
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
        }
    }
};

void probe() {
    Context context;
    const char *instance_extension = VK_KHR_SURFACE_EXTENSION_NAME;
    const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr,
        "Scoundrill Vulkan bootstrap", 0, nullptr, 0, VK_API_VERSION_1_2};
    const VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        nullptr, 0, &app, 0, nullptr, 1, &instance_extension};
    check(vkCreateInstance(&instance_info, nullptr, &context.instance), "vkCreateInstance");
    volkLoadInstance(context.instance);

    uint32_t device_count = 0;
    check(vkEnumeratePhysicalDevices(context.instance, &device_count, nullptr),
        "vkEnumeratePhysicalDevices (count)");
    std::vector<VkPhysicalDevice> devices(device_count);
    check(vkEnumeratePhysicalDevices(context.instance, &device_count, devices.data()),
        "vkEnumeratePhysicalDevices (list)");
    for (const VkPhysicalDevice physical : devices) {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(physical, &properties);
        if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
            properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            continue;
        }

        uint32_t queue_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, nullptr);
        std::vector<VkQueueFamilyProperties> queues(queue_count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, queues.data());
        for (uint32_t index = 0; index < queue_count; ++index) {
            if (!(queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                continue;
            }
            const float priority = 1.0F;
            const VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                nullptr, 0, index, 1, &priority};
            const char *device_extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
            const VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                nullptr, 0, 1, &queue_info, 0, nullptr, 1, &device_extension, nullptr};
            check(vkCreateDevice(physical, &device_info, nullptr, &context.device), "vkCreateDevice");
            volkLoadDevice(context.device);

            VkQueue queue = VK_NULL_HANDLE;
            vkGetDeviceQueue(context.device, index, 0, &queue);
            const VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
            check(vkCreateFence(context.device, &fence_info, nullptr, &context.fence), "vkCreateFence");
            check(vkQueueSubmit(queue, 0, nullptr, context.fence), "vkQueueSubmit");
            check(vkWaitForFences(context.device, 1, &context.fence, VK_TRUE, 5'000'000'000),
                "vkWaitForFences");
            std::printf("%s, graphics queue family %u, surface and swapchain extensions enabled\n",
                properties.deviceName, index);
            return;
        }
    }
    throw std::runtime_error("No hardware Vulkan graphics queue was found");
}

} // namespace

int main() {
    try {
        check(volkInitialize(), "volkInitialize");
        for (int cycle = 0; cycle < 3; ++cycle) {
            probe();
        }
        volkFinalize();
        return 0;
    } catch (const std::exception &error) {
        volkFinalize();
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
