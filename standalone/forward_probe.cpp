#include "forward_probe.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/image.h"
#include "core/object/message_queue.h"
#include "core/os/os.h"
#include "drivers/png/image_loader_png.h"
#include "servers/rendering/renderer_rd/renderer_compositor_rd.h"
#include "servers/rendering/renderer_scene_cull.h"
#include "servers/rendering/rendering_server_default.h"
#include "servers/rendering/shader_types.h"
#include "servers/rendering/storage/render_scene_buffers.h"

#include <cstring>

// Retained renderer code uses this inline redraw counter. The host drives frames.
int RenderingServerDefault::changes = 0;

namespace {

constexpr int size = SCOUNDRILL_FORWARD_PROBE_SIZE;

class ForwardProbe {
public:
    ForwardProbe() {
        png_loader.instantiate();
        RS::register_renderer_defaults();
        ProjectSettings::get_singleton()->set_setting(
            "rendering/shader_compiler/shader_cache/enabled", false);
        OS::get_singleton()->set_current_rendering_method("forward_plus", OS::RENDERING_SOURCE_DEFAULT);

        scene = memnew(RendererSceneCull);
        RSG::scene = scene;
        RSG::camera_attributes = memnew(RendererCameraAttributes);
        compositor = memnew(RendererCompositorRD);
        RSG::rasterizer = compositor;
        RSG::utilities = compositor->get_utilities();
        compositor->initialize();
        RSG::light_storage = compositor->get_light_storage();
        RSG::material_storage = compositor->get_material_storage();
        RSG::mesh_storage = compositor->get_mesh_storage();
        RSG::particles_storage = compositor->get_particles_storage();
        RSG::texture_storage = compositor->get_texture_storage();
        RSG::gi = compositor->get_gi();
        RSG::fog = compositor->get_fog();
        scene->set_scene_render(compositor->get_scene());

        target = RSG::texture_storage->render_target_create();
        RSG::texture_storage->render_target_set_size(target, size, size, 1);
        shadows = RSG::light_storage->shadow_atlas_create();
        scenario = scene->scenario_allocate();
        scene->scenario_initialize(scenario);
        camera = scene->camera_allocate();
        scene->camera_initialize(camera);
        scene->camera_set_orthogonal(camera, 3.0f, 0.1f, 20.0f);
        scene->camera_set_transform(camera, Transform3D(Basis(), Vector3(0, 0, 3)));

        shader = RSG::material_storage->shader_allocate();
        RSG::material_storage->shader_initialize(shader);
        RSG::material_storage->shader_set_code(shader,
            "shader_type spatial; render_mode unshaded; "
            "void fragment() { ALBEDO = vec3(0.8, 0.03, 0.08); }");
        material = RSG::material_storage->material_allocate();
        RSG::material_storage->material_initialize(material);
        RSG::material_storage->material_set_shader(material, shader);
        mesh = RSG::mesh_storage->mesh_allocate();
        RSG::mesh_storage->mesh_initialize(mesh);
        RenderingServerTypes::SurfaceData surface;
        surface.format = RSE::ARRAY_FORMAT_VERTEX | RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION;
        surface.primitive = RSE::PRIMITIVE_TRIANGLES;
        surface.vertex_count = 3;
        const float positions[] = {-1.f, -1.f, 0.f, 0.f, 1.f, 0.f, 1.f, -1.f, 0.f};
        surface.vertex_data.resize(sizeof(positions));
        std::memcpy(surface.vertex_data.ptrw(), positions, sizeof(positions));
        surface.aabb = AABB(Vector3(-1, -1, 0), Vector3(2, 2, 0));
        surface.material = material;
        RSG::mesh_storage->mesh_add_surface(mesh, surface);

        instance = scene->instance_allocate();
        scene->instance_initialize(instance);
        scene->instance_set_base(instance, mesh);
        scene->instance_set_scenario(instance, scenario);

        buffers = scene->render_buffers_create();
        RenderSceneBuffersConfiguration config;
        config.set_render_target(target);
        config.set_target_size(Size2i(size, size));
        config.set_internal_size(Size2i(size, size));
        config.set_view_count(1);
        buffers->configure(&config);
    }

    ~ForwardProbe() {
        scene->free(instance);
        RSG::mesh_storage->mesh_free(mesh);
        RSG::material_storage->material_free(material);
        RSG::material_storage->shader_free(shader);
        scene->free(camera);
        scene->free(scenario);
        buffers.unref();
        RSG::light_storage->shadow_atlas_free(shadows);
        RSG::texture_storage->render_target_free(target);
        memdelete(scene);
        compositor->finalize();
        memdelete(compositor);
        memdelete(RSG::camera_attributes);
        RSG::scene = nullptr;
        RSG::rasterizer = nullptr;
        RSG::utilities = nullptr;
        RSG::light_storage = nullptr;
        RSG::material_storage = nullptr;
        RSG::mesh_storage = nullptr;
        RSG::particles_storage = nullptr;
        RSG::texture_storage = nullptr;
        RSG::gi = nullptr;
        RSG::fog = nullptr;
        RSG::camera_attributes = nullptr;
    }

    scoundrill_rd_result capture(uint8_t *pixels) {
        RenderViewHistory history;
        Ref<RefCounted> mono;
        for (int frame = 0; frame < 2; ++frame) {
            compositor->begin_frame(1.0 / 60.0);
            scene->update();
            RSG::particles_storage->update_particles();
            scene->render_probes();
            RSG::texture_storage->render_target_request_clear(target, Color(0.02, 0.06, 0.13));
            scene->render_camera(buffers, camera, scenario, target, Size2(size, size), 0,
                1.0f / size, shadows, mono, 1.0f, history, false);
            MessageQueue::get_singleton()->flush();
            compositor->end_frame(false);
            Engine::get_singleton()->increment_frames_drawn();
        }
        Ref<Image> image = RSG::texture_storage->texture_2d_get(
            RSG::texture_storage->render_target_get_texture(target));
        if (image.is_null() || image->get_size() != Vector2i(size, size)) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        image->convert(Image::FORMAT_RGBA8);
        const auto data = image->get_data();
        if (data.size() != size * size * 4) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        std::memcpy(pixels, data.ptr(), data.size());
        return SCOUNDRILL_RD_OK;
    }

private:
    ShaderTypes shader_types;
    Ref<ImageLoaderPNG> png_loader;
    RendererSceneCull *scene;
    RendererCompositorRD *compositor;
    RID target, shadows, scenario, camera, shader, material, mesh, instance;
    Ref<RenderSceneBuffers> buffers;
};

} // namespace

scoundrill_rd_result draw_forward_probe(uint8_t *pixels) {
    if (RendererCompositorRD::is_viable() != OK) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    ForwardProbe probe;
    return probe.capture(pixels);
}
