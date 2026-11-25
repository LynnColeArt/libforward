#include "scoundrill_rd.h"

#include "forward_probe.h"
#include "rd_internal.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/core_string_names.h"
#include "core/io/resource.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/message_queue.h"
#include "core/object/worker_thread_pool.h"
#include "core/register_core_types.h"
#include "drivers/unix/os_unix.h"
#include "drivers/vulkan/rendering_context_driver_vulkan.h"
#include "modules/glslang/register_types.h"
#include "servers/rendering/rendering_device.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>

void register_global_constants();
void unregister_global_constants();

// These are the narrow counterparts to the upstream core registration routines.
// Keep their names because ObjectDB, StringName and ResourceCache grant access to them.
void register_core_types() {
    ObjectDB::setup();
    StringName::setup();
    CoreStringNames::create();
    register_global_constants();
    GDREGISTER_CLASS(Object);
    GDREGISTER_CLASS(RefCounted);
    GDREGISTER_CLASS(Resource);
    Variant::register_types();
}

void unregister_core_types() {
    ClassDB::cleanup_defaults();
    ObjectDB::cleanup();
    Variant::unregister_types();
    unregister_global_constants();
    ResourceCache::clear();
    ClassDB::cleanup();
    CoreStringNames::free();
    StringName::cleanup();
}

namespace {

class RendererOS final : public OS_Unix {
public:
    void initialize() override { initialize_core(); }
    void finalize() override {}
    void finalize_core() override { OS_Unix::finalize_core(); }
    void initialize_joypads() override {}
    MainLoop *get_main_loop() const override { return nullptr; }
    void set_main_loop(MainLoop *) override {}
    void delete_main_loop() override {}
    bool _check_internal_feature_support(const String &feature) override {
        return feature == "vulkan";
    }
};

class CoreRuntime {
public:
    const std::thread::id owner = std::this_thread::get_id();

    CoreRuntime() {
        Thread::make_main_thread();
        os.initialize();
        register_core_types();
        settings = memnew(ProjectSettings);
        settings->set_setting("application/config/name", "Scoundrill RenderingDevice");
        settings->set_setting("rendering/rendering_device/pipeline_cache/enable", false);
        messages = memnew(MessageQueue);
        workers = memnew(WorkerThreadPool);
        workers->init(2);
        ResourceLoader::initialize();
        initialize_glslang_module(MODULE_INITIALIZATION_LEVEL_CORE);
    }

    ~CoreRuntime() {
        workers->finish();
        uninitialize_glslang_module(MODULE_INITIALIZATION_LEVEL_CORE);
        ResourceLoader::finalize();
        memdelete(workers);
        memdelete(messages);
        memdelete(settings);
        unregister_core_types();
        os.finalize_core();
    }

private:
    RendererOS os;
    Engine engine;
    ProjectSettings *settings = nullptr;
    MessageQueue *messages = nullptr;
    WorkerThreadPool *workers = nullptr;
};

class RendererVulkanContext final : public RenderingContextDriverVulkan {
public:
    explicit RendererVulkanContext(bool enable_xcb) : xcb(enable_xcb) {}

protected:
    const char *_get_platform_surface_extension() const override {
        return xcb ? "VK_KHR_xcb_surface" : nullptr;
    }

private:
    bool xcb;
};

std::mutex api_mutex;
std::unique_ptr<CoreRuntime> runtime;
scoundrill_rd *active_device = nullptr;
bool shut_down = false;

scoundrill_rd_result check_device(scoundrill_rd *device) {
    if (!device || device != active_device) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    if (std::this_thread::get_id() != runtime->owner) {
        return SCOUNDRILL_RD_WRONG_THREAD;
    }
    return SCOUNDRILL_RD_OK;
}

} // namespace

std::unique_lock<std::mutex> lock_device(scoundrill_rd *device, scoundrill_rd_result &status) {
    std::unique_lock lock(api_mutex);
    status = check_device(device);
    return lock;
}

struct scoundrill_rd {
    explicit scoundrill_rd(bool enable_xcb) : context(enable_xcb) {}

    // Volk's loader must outlive the Vulkan context and device.
    struct LoaderLifetime {
        ~LoaderLifetime() { volkFinalize(); }
    } loader;
    RendererVulkanContext context;
    RenderingDevice *device = nullptr;

    ~scoundrill_rd() {
        if (device) {
            memdelete(device);
        }
    }
};

static scoundrill_rd_result create_device(scoundrill_rd **out, bool enable_xcb) {
    if (!out) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    std::lock_guard lock(api_mutex);
    *out = nullptr;
    if (shut_down) {
        return SCOUNDRILL_RD_SHUT_DOWN;
    }
    if (!runtime) {
        runtime.reset(new CoreRuntime);
    }
    if (std::this_thread::get_id() != runtime->owner) {
        return SCOUNDRILL_RD_WRONG_THREAD;
    }
    if (active_device) {
        return SCOUNDRILL_RD_BUSY;
    }

    std::unique_ptr<scoundrill_rd> result(new (std::nothrow) scoundrill_rd(enable_xcb));
    if (!result || result->context.initialize() != OK) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    result->device = memnew(RenderingDevice);
    if (result->device->initialize(&result->context) != OK) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    active_device = result.release();
    *out = active_device;
    return SCOUNDRILL_RD_OK;
}

scoundrill_rd_result scoundrill_rd_create(scoundrill_rd **out) {
    return create_device(out, false);
}

scoundrill_rd_result scoundrill_rd_create_for_xcb(scoundrill_rd **out) {
    return create_device(out, true);
}

scoundrill_rd_result scoundrill_rd_destroy(scoundrill_rd *device) {
    std::lock_guard lock(api_mutex);
    const auto status = check_device(device);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    if (editing_frame_borrowed()) {
        return SCOUNDRILL_RD_BUSY;
    }
    close_editing_scene();
    delete device;
    active_device = nullptr;
    return SCOUNDRILL_RD_OK;
}

scoundrill_rd_result scoundrill_rd_shutdown() {
    std::lock_guard lock(api_mutex);
    if (runtime && std::this_thread::get_id() != runtime->owner) {
        return SCOUNDRILL_RD_WRONG_THREAD;
    }
    if (active_device) {
        return SCOUNDRILL_RD_BUSY;
    }
    runtime.reset();
    shut_down = true;
    return SCOUNDRILL_RD_OK;
}

scoundrill_rd_result scoundrill_rd_draw_probe(scoundrill_rd *device, uint8_t *pixels, size_t capacity) {
    const size_t required = SCOUNDRILL_FORWARD_PROBE_SIZE * SCOUNDRILL_FORWARD_PROBE_SIZE * 4;
    if (!pixels || capacity < required) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    std::lock_guard lock(api_mutex);
    const auto status = check_device(device);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    return editing_scene_active() ? SCOUNDRILL_RD_BUSY : draw_forward_probe(pixels);
}

scoundrill_rd_result scoundrill_rd_draw_reference(scoundrill_rd *device,
        const uint8_t *fixture, size_t length, uint8_t *baseline, uint8_t *edited, size_t capacity) {
    std::lock_guard lock(api_mutex);
    const auto status = check_device(device);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    return editing_scene_active() ? SCOUNDRILL_RD_BUSY : draw_reference(fixture, length, baseline, edited, capacity);
}

scoundrill_rd_result scoundrill_rd_get_adapter(scoundrill_rd *device, scoundrill_rd_adapter *out) {
    if (!out) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    std::lock_guard lock(api_mutex);
    const auto status = check_device(device);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    const auto type = device->device->get_device_type();
    out->hardware = type == RenderingDeviceEnums::DEVICE_TYPE_DISCRETE_GPU ||
        type == RenderingDeviceEnums::DEVICE_TYPE_INTEGRATED_GPU;
    const auto name = device->device->get_device_name().utf8();
    std::strncpy(out->name, name.get_data(), sizeof(out->name) - 1);
    out->name[sizeof(out->name) - 1] = '\0';
    return SCOUNDRILL_RD_OK;
}

scoundrill_rd_result scoundrill_rd_check_shader_compiler(scoundrill_rd *device) {
    std::lock_guard lock(api_mutex);
    const auto status = check_device(device);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    const auto code = device->device->shader_compile_spirv_from_source(
        RenderingDevice::SHADER_STAGE_COMPUTE,
        "#version 450\nlayout(local_size_x = 1) in;\nvoid main() {}\n");
    return code.size() >= 4 && code[0] == 0x03 && code[1] == 0x02 &&
        code[2] == 0x23 && code[3] == 0x07 ? SCOUNDRILL_RD_OK : SCOUNDRILL_RD_DEVICE_ERROR;
}

scoundrill_rd_result scoundrill_rd_clear_rgba8(scoundrill_rd *device,
        uint32_t width, uint32_t height, const uint8_t color[4], uint8_t *pixels, size_t capacity) {
    if (!width || !height || !color || !pixels || width > capacity / 4 / height) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }

    std::lock_guard lock(api_mutex);
    const auto status = check_device(device);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    if (editing_frame_borrowed()) {
        return SCOUNDRILL_RD_BUSY;
    }
    RenderingDevice &rd = *device->device;
    RenderingDevice::TextureFormat format;
    format.width = width;
    format.height = height;
    format.format = RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM;
    format.usage_bits = RenderingDevice::TEXTURE_USAGE_CAN_COPY_TO_BIT |
        RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT;
    const RID texture = rd.texture_create(format, RenderingDevice::TextureView());
    if (!texture.is_valid()) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    const Color clear(color[0] / 255.0f, color[1] / 255.0f, color[2] / 255.0f, color[3] / 255.0f);
    if (rd.texture_clear(texture, clear, 0, 1, 0, 1) != OK) {
        rd.free_rid(texture);
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    rd.submit();
    rd.sync();
    const auto data = rd.texture_get_data(texture, 0);
    rd.free_rid(texture);

    const size_t expected = static_cast<size_t>(width) * height * 4;
    if (static_cast<size_t>(data.size()) != expected) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    std::memcpy(pixels, data.ptr(), expected);
    return SCOUNDRILL_RD_OK;
}
