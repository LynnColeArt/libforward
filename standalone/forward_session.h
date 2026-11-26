#ifndef SCOUNDRILL_FORWARD_SESSION_H
#define SCOUNDRILL_FORWARD_SESSION_H

#include "scoundrill_rd.h"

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

class ForwardSession {
public:
    explicit ForwardSession(Vector2i dimensions) {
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
        shadows = RSG::light_storage->shadow_atlas_create();
        scenario = scene->scenario_allocate();
        scene->scenario_initialize(scenario);
        camera = scene->camera_allocate();
        scene->camera_initialize(camera);

        resize(dimensions);
    }

    void resize(Vector2i dimensions) {
        if (dimensions == size) {
            return;
        }
        buffers.unref();
        size = dimensions;
        history = RenderViewHistory();
        RSG::texture_storage->render_target_set_size(target, size.x, size.y, 1);
        buffers = scene->render_buffers_create();
        RenderSceneBuffersConfiguration config;
        config.set_render_target(target);
        config.set_target_size(size);
        config.set_internal_size(size);
        config.set_view_count(1);
        config.set_msaa_3d(msaa);
        buffers->configure(&config);
    }

    ~ForwardSession() {
        if (sky.is_valid()) scene->free(sky);
        if (panorama.is_valid()) RSG::texture_storage->texture_free(panorama);
        for (const RID &id : instances) {
            scene->free(id);
        }
        for (const RID &id : skeletons) {
            RSG::mesh_storage->skeleton_free(id);
        }
        for (const RID &id : lights) {
            RSG::light_storage->light_free(id);
        }
        for (const RID &id : meshes) {
            RSG::mesh_storage->mesh_free(id);
        }
        for (const RID &id : materials) {
            RSG::material_storage->material_free(id);
        }
        for (const RID &id : shaders) {
            RSG::material_storage->shader_free(id);
        }
        for (const RID &id : textures) {
            RSG::texture_storage->texture_free(id);
        }
        for (const RID &id : texture_backing) {
            RD::get_singleton()->free_rid(id);
        }
        scene->free(camera);
        scene->free(scenario);
        if (environment.is_valid()) {
            scene->free(environment);
        }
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

    RID add_material(const String &code, RID *out_shader = nullptr) {
        const RID shader = RSG::material_storage->shader_allocate();
        shaders.push_back(shader);
        if (out_shader) {
            *out_shader = shader;
        }
        RSG::material_storage->shader_initialize(shader);
        RSG::material_storage->shader_set_code(shader, code);
        const RID material = RSG::material_storage->material_allocate();
        materials.push_back(material);
        RSG::material_storage->material_initialize(material);
        RSG::material_storage->material_set_shader(material, shader);
        return material;
    }

    RID add_mesh(const RenderingServerTypes::SurfaceData &surface, uint32_t morph_count = 0) {
        const RID mesh = RSG::mesh_storage->mesh_allocate();
        meshes.push_back(mesh);
        RSG::mesh_storage->mesh_initialize(mesh);
        if (morph_count) {
            RSG::mesh_storage->mesh_set_blend_shape_count(mesh, morph_count);
            RSG::mesh_storage->mesh_set_blend_shape_mode(mesh, RSE::BLEND_SHAPE_MODE_NORMALIZED);
        }
        RSG::mesh_storage->mesh_add_surface(mesh, surface);
        return mesh;
    }

    RID add_instance(RID base, const Transform3D &pose) {
        const RID id = scene->instance_allocate();
        instances.push_back(id);
        scene->instance_initialize(id);
        scene->instance_set_base(id, base);
        scene->instance_set_scenario(id, scenario);
        scene->instance_set_transform(id, pose);
        return id;
    }

    RID attach_texture(RID backing) {
        const RID texture = RSG::texture_storage->texture_allocate();
        RSG::texture_storage->texture_rd_initialize(texture, backing);
        textures.push_back(texture);
        texture_backing.push_back(backing);
        return texture;
    }

    void remove_texture(RID texture, RID backing) {
        RSG::texture_storage->texture_free(texture);
        RD::get_singleton()->free_rid(backing);
        textures.erase(texture);
        texture_backing.erase(backing);
    }

    void remove_mesh(RID mesh) {
        RSG::mesh_storage->mesh_free(mesh);
        meshes.erase(mesh);
    }

    void remove_material(RID material, RID shader) {
        RSG::material_storage->material_free(material);
        RSG::material_storage->shader_free(shader);
        materials.erase(material);
        shaders.erase(shader);
    }

    void remove_instance(RID instance) {
        scene->free(instance);
        instances.erase(instance);
    }

    RID add_skeleton(RID instance, uint32_t joints) {
        const RID id = RSG::mesh_storage->skeleton_allocate();
        RSG::mesh_storage->skeleton_initialize(id);
        RSG::mesh_storage->skeleton_allocate_data(id, joints);
        skeletons.push_back(id);
        scene->instance_attach_skeleton(instance, id);
        return id;
    }

    void remove_skeleton(RID id) {
        RSG::mesh_storage->skeleton_free(id);
        skeletons.erase(id);
    }

    void set_morph_weight(RID instance, uint32_t target_index, float weight) {
        scene->instance_set_blend_shape_weight(instance, target_index, weight);
    }

    RID deformed_vertex_buffer(RID instance) const {
        return RendererRD::MeshStorage::get_singleton()->mesh_instance_get_deformed_vertex_buffer(
            scene->instance_get_deformed_mesh(instance), 0);
    }

    void set_instance_material(RID instance, RID material) {
        scene->instance_geometry_set_material_override(instance, material);
    }

    void set_instance_transform(RID instance, const Transform3D &pose) {
        scene->instance_set_transform(instance, pose);
    }

    void set_instance_bounds(RID instance, const AABB &bounds) {
        scene->instance_set_custom_aabb(instance, bounds);
    }

    Vector2i dimensions() const { return size; }

    RID frame_texture() const {
        return RSG::texture_storage->texture_get_rd_texture(
            RSG::texture_storage->render_target_get_texture(target));
    }

    void set_camera(float width, float near_clip, float far_clip, const Transform3D &pose) {
        scene->camera_set_orthogonal(camera, width, near_clip, far_clip);
        scene->camera_set_transform(camera, pose);
    }

    void set_perspective(float degrees, float near_clip, float far_clip, const Transform3D &pose) {
        scene->camera_set_perspective(camera, degrees, near_clip, far_clip);
        scene->camera_set_transform(camera, pose);
    }

    void enable_linear_output() {
        RSG::texture_storage->render_target_set_transparent(target, true);
        RSG::texture_storage->render_target_set_use_hdr(target, true);
        const Vector2i current = size;
        size = Vector2i();
        resize(current);
    }

    void set_environment(const Color &background, const Color &ambient, float ambient_energy,
            float exposure, float white) {
        if (!environment.is_valid()) {
            environment = scene->environment_allocate();
            scene->environment_initialize(environment);
            scene->scenario_set_environment(scenario, environment);
        }
        scene->environment_set_background(environment, RSE::ENV_BG_COLOR);
        scene->environment_set_bg_color(environment, background);
        scene->environment_set_ambient_light(environment, ambient,
            RSE::ENV_AMBIENT_SOURCE_COLOR, ambient_energy, 0.0f, RSE::ENV_REFLECTION_SOURCE_BG);
        scene->environment_set_tonemap(environment, RSE::ENV_TONE_MAPPER_LINEAR, exposure, white);
    }

    RSE::ViewportMSAA msaa = RSE::VIEWPORT_MSAA_DISABLED;
    void set_samples(RSE::ViewportMSAA samples) {
        if (samples == msaa) return;
        msaa = samples;
        const Vector2i current = size;
        size = Vector2i();
        resize(current);
    }
    RID sky, sky_material, panorama;
    void set_panorama(const float *rgb, int width, int height) {
        if (!environment.is_valid()) set_environment(Color(0, 0, 0, 0), Color(1, 1, 1), 1, 1, 1);
        PackedByteArray storage;
        storage.resize(int64_t(width) * height * 3 * sizeof(float));
        std::memcpy(storage.ptrw(), rgb, storage.size());
        Ref<Image> image = Image::create_from_data(width, height, false, Image::FORMAT_RGBF, storage);
        if (!sky.is_valid()) {
            sky = scene->sky_allocate();
            scene->sky_initialize(sky);
            sky_material = add_material("shader_type sky; uniform sampler2D panorama : filter_linear, repeat_enable; void sky(){ COLOR = texture(panorama, SKY_COORDS).rgb; }");
            scene->sky_set_material(sky, sky_material);
            scene->sky_set_radiance_size(sky, 128);
            scene->sky_set_mode(sky, RSE::SKY_MODE_QUALITY);
        }
        const RID next = RSG::texture_storage->texture_allocate();
        RSG::texture_storage->texture_2d_initialize(next, image);
        RSG::material_storage->material_set_param(sky_material, "panorama", next);
        if (panorama.is_valid()) RSG::texture_storage->texture_free(panorama);
        panorama = next;
        scene->environment_set_sky(environment, sky);
        scene->environment_set_ambient_light(environment, Color(1,1,1), RSE::ENV_AMBIENT_SOURCE_SKY,
            1.0, 1.0, RSE::ENV_REFLECTION_SOURCE_SKY);
    }

    void set_shadow_atlas(int dimension, bool depth_16) {
        RSG::light_storage->shadow_atlas_set_size(shadows, dimension, depth_16);
    }

    void set_shadow_quadrant(int quadrant, int slots) {
        RSG::light_storage->shadow_atlas_set_quadrant_subdivision(shadows, quadrant, slots);
    }

    RID add_light(bool directional, bool area = false) {
        RID light;
        if (area) {
            light = RSG::light_storage->area_light_allocate();
            RSG::light_storage->area_light_initialize(light);
        } else if (directional) {
            light = RSG::light_storage->directional_light_allocate();
            RSG::light_storage->directional_light_initialize(light);
        } else {
            light = RSG::light_storage->spot_light_allocate();
            RSG::light_storage->spot_light_initialize(light);
        }
        lights.push_back(light);
        return light;
    }

    void remove_light(RID light, RID instance) {
        remove_instance(instance);
        RSG::light_storage->light_free(light);
        lights.erase(light);
    }

    void set_light(RID light, bool directional, bool shadow, float energy,
            const Color &color, float range, float angle) {
        RSG::light_storage->light_set_color(light, color);
        RSG::light_storage->light_set_shadow(light, shadow);
        RSG::light_storage->light_set_param(light, RSE::LIGHT_PARAM_ENERGY, energy);
        if (!directional) {
            RSG::light_storage->light_set_param(light, RSE::LIGHT_PARAM_RANGE, range);
            RSG::light_storage->light_set_param(light, RSE::LIGHT_PARAM_SPOT_ANGLE, angle);
        }
    }

    static constexpr char measure_begin[] = "scoundrill scene begin";
    static constexpr char measure_end[] = "scoundrill scene end";

    void frame(double step, const Color &clear, bool measure = false) {
        Ref<RefCounted> mono;
        compositor->begin_frame(step);
        if (measure) {
            RD::get_singleton()->capture_timestamp(measure_begin);
        }
        scene->update();
        RSG::particles_storage->update_particles();
        scene->render_probes();
        RSG::texture_storage->render_target_set_as_unused(target);
        RSG::texture_storage->render_target_request_clear(target, clear);
        scene->render_camera(buffers, camera, scenario, target, Size2(size), 0,
            1.0f / size.x, shadows, mono, 1.0f, history, false);
        MessageQueue::get_singleton()->flush();
        if (measure) {
            RD::get_singleton()->capture_timestamp(measure_end);
        }
        compositor->end_frame(false);
        scene->update_visibility_notifiers();
        Engine::get_singleton()->increment_frames_drawn();
    }

    scoundrill_rd_result capture(uint8_t *pixels) {
        Ref<Image> image = RSG::texture_storage->texture_2d_get(
            RSG::texture_storage->render_target_get_texture(target));
        if (image.is_null() || image->get_size() != size) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        image->convert(Image::FORMAT_RGBA8);
        const auto data = image->get_data();
        if (data.size() != int64_t(size.x) * size.y * 4) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        std::memcpy(pixels, data.ptr(), data.size());
        return SCOUNDRILL_RD_OK;
    }

    scoundrill_rd_result replay(const Dictionary &data, uint8_t *baseline, uint8_t *edited);

private:
    Vector2i size;
    ShaderTypes shader_types;
    Ref<ImageLoaderPNG> png_loader;
    RendererSceneCull *scene;
    RendererCompositorRD *compositor;
    RID target, shadows, scenario, camera, environment;
    LocalVector<RID> instances, lights, meshes, materials, shaders, textures, texture_backing, skeletons;
    Ref<RenderSceneBuffers> buffers;
    RenderViewHistory history;
};

#endif
