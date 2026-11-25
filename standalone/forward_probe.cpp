#include "forward_probe.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/image.h"
#include "core/io/marshalls.h"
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

class ForwardSession {
public:
    explicit ForwardSession(Vector2i dimensions) : size(dimensions) {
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
        RSG::texture_storage->render_target_set_size(target, size.x, size.y, 1);
        shadows = RSG::light_storage->shadow_atlas_create();
        scenario = scene->scenario_allocate();
        scene->scenario_initialize(scenario);
        camera = scene->camera_allocate();
        scene->camera_initialize(camera);

        buffers = scene->render_buffers_create();
        RenderSceneBuffersConfiguration config;
        config.set_render_target(target);
        config.set_target_size(size);
        config.set_internal_size(size);
        config.set_view_count(1);
        buffers->configure(&config);
    }

    ~ForwardSession() {
        for (const RID &id : instances) {
            scene->free(id);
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

    RID add_material(const String &code) {
        const RID shader = RSG::material_storage->shader_allocate();
        shaders.push_back(shader);
        RSG::material_storage->shader_initialize(shader);
        RSG::material_storage->shader_set_code(shader, code);
        const RID material = RSG::material_storage->material_allocate();
        materials.push_back(material);
        RSG::material_storage->material_initialize(material);
        RSG::material_storage->material_set_shader(material, shader);
        return material;
    }

    RID add_mesh(const RenderingServerTypes::SurfaceData &surface) {
        const RID mesh = RSG::mesh_storage->mesh_allocate();
        meshes.push_back(mesh);
        RSG::mesh_storage->mesh_initialize(mesh);
        RSG::mesh_storage->mesh_add_surface(mesh, surface);
        return mesh;
    }

    void add_instance(RID base, const Transform3D &pose) {
        const RID id = scene->instance_allocate();
        instances.push_back(id);
        scene->instance_initialize(id);
        scene->instance_set_base(id, base);
        scene->instance_set_scenario(id, scenario);
        scene->instance_set_transform(id, pose);
    }

    void set_camera(float width, float near_clip, float far_clip, const Transform3D &pose) {
        scene->camera_set_orthogonal(camera, width, near_clip, far_clip);
        scene->camera_set_transform(camera, pose);
    }

    void add_environment(const Dictionary &settings) {
        environment = scene->environment_allocate();
        scene->environment_initialize(environment);
        scene->environment_set_background(environment, RSE::ENV_BG_COLOR);
        scene->environment_set_bg_color(environment, settings["background"]);
        scene->environment_set_ambient_light(environment, settings["ambient"],
            RSE::ENV_AMBIENT_SOURCE_COLOR, settings["ambient_energy"], 0.0f, RSE::ENV_REFLECTION_SOURCE_BG);
        scene->environment_set_tonemap(environment, RSE::ENV_TONE_MAPPER_LINEAR,
            settings["exposure"], settings["white"]);
        scene->scenario_set_environment(scenario, environment);
    }

    void add_light(const Dictionary &settings) {
        const String kind = settings["kind"];
        RID light;
        if (kind == "directional") {
            light = RSG::light_storage->directional_light_allocate();
            RSG::light_storage->directional_light_initialize(light);
        } else {
            light = RSG::light_storage->spot_light_allocate();
            RSG::light_storage->spot_light_initialize(light);
            RSG::light_storage->light_set_param(light, RSE::LIGHT_PARAM_RANGE, settings["range"]);
            RSG::light_storage->light_set_param(light, RSE::LIGHT_PARAM_SPOT_ANGLE, settings["angle"]);
        }
        lights.push_back(light);
        RSG::light_storage->light_set_shadow(light, settings["shadow"]);
        RSG::light_storage->light_set_param(light, RSE::LIGHT_PARAM_ENERGY, settings["energy"]);
        add_instance(light, settings["pose"]);
    }

    void frame(double step, const Color &clear) {
        Ref<RefCounted> mono;
        compositor->begin_frame(step);
        scene->update();
        RSG::particles_storage->update_particles();
        scene->render_probes();
        RSG::texture_storage->render_target_set_as_unused(target);
        RSG::texture_storage->render_target_request_clear(target, clear);
        scene->render_camera(buffers, camera, scenario, target, Size2(size), 0,
            1.0f / size.x, shadows, mono, 1.0f, history, false);
        MessageQueue::get_singleton()->flush();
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
    const Vector2i size;
    ShaderTypes shader_types;
    Ref<ImageLoaderPNG> png_loader;
    RendererSceneCull *scene;
    RendererCompositorRD *compositor;
    RID target, shadows, scenario, camera, environment;
    LocalVector<RID> instances, lights, meshes, materials, shaders, textures;
    Ref<RenderSceneBuffers> buffers;
    RenderViewHistory history;
};

bool valid_index(int index, int count) {
    return index >= 0 && index < count;
}

bool surface_bytes_match(RID mesh, const Dictionary &fixture, const PackedByteArray &vertices) {
    const RenderingServerTypes::SurfaceData actual = RSG::mesh_storage->mesh_get_surface(mesh, 0);
    const PackedByteArray attributes = fixture["attribute_data"];
    const PackedByteArray indices = fixture["index_data"];
    return actual.vertex_data == vertices && actual.attribute_data == attributes && actual.index_data == indices;
}

scoundrill_rd_result ForwardSession::replay(const Dictionary &data, uint8_t *baseline, uint8_t *edited) {
    const Array texture_data = data["textures"];
    LocalVector<Ref<Image>> images;
    for (const Variant &entry : texture_data) {
        const Dictionary item = entry;
        const Vector2i dimensions = item["size"];
        const PackedByteArray rgba = item["rgba"];
        if (dimensions.x <= 0 || dimensions.y <= 0 ||
                dimensions.x > rgba.size() / 4 / dimensions.y ||
                rgba.size() != int64_t(dimensions.x) * dimensions.y * 4) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const Ref<Image> image = Image::create_from_data(dimensions.x, dimensions.y, false,
            Image::FORMAT_RGBA8, rgba);
        images.push_back(image);
        const RID texture = RSG::texture_storage->texture_allocate();
        textures.push_back(texture);
        RSG::texture_storage->texture_2d_initialize(texture, image);
    }
    const Array material_data = data["materials"];
    for (const Variant &entry : material_data) {
        const Dictionary item = entry;
        const RID material = add_material(item["code"]);
        const Dictionary parameters = item["textures"];
        for (const Variant *key = parameters.next(nullptr); key; key = parameters.next(key)) {
            const int slot = parameters[*key];
            if (!valid_index(slot, textures.size())) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
            RSG::material_storage->material_set_param(material, StringName(*key), textures[slot]);
        }
    }
    const Array mesh_data = data["meshes"];
    for (const Variant &entry : mesh_data) {
        const Dictionary item = entry;
        RenderingServerTypes::SurfaceData surface;
        surface.primitive = RSE::PRIMITIVE_TRIANGLES;
        surface.format = item["format"];
        surface.vertex_data = item["vertex_data"];
        surface.attribute_data = item["attribute_data"];
        surface.vertex_count = item["vertex_count"];
        surface.index_data = item["index_data"];
        surface.index_count = item["index_count"];
        surface.aabb = item["aabb"];
        surface.uv_scale = item["uv_scale"];
        const int slot = item["material"];
        if (!valid_index(slot, materials.size())) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        surface.material = materials[slot];
        add_mesh(surface);
    }
    const Array instance_data = data["instances"];
    for (const Variant &entry : instance_data) {
        const Dictionary item = entry;
        const int slot = item["mesh"];
        if (!valid_index(slot, meshes.size())) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        add_instance(meshes[slot], item["pose"]);
    }
    const Array light_data = data["lights"];
    for (const Variant &entry : light_data) {
        add_light(entry);
    }
    add_environment(data["environment"]);
    const Dictionary camera_data = data["camera"];
    set_camera(camera_data["size"], camera_data["near"], camera_data["far"], camera_data["pose"]);
    RSG::light_storage->shadow_atlas_set_size(shadows, data["shadow_atlas_size"], data["shadow_atlas_16_bits"]);

    const Dictionary edit = data["edit"];
    const int texture = edit["texture"];
    const int mesh = edit["mesh"];
    const int instance = edit["instance"];
    if (!valid_index(texture, textures.size()) || !valid_index(mesh, meshes.size()) ||
            !valid_index(instance, instance_data.size())) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    const Dictionary tile = mesh_data[mesh];
    PackedByteArray expected_vertices = tile["vertex_data"];
    const PackedByteArray update_bytes = edit["vertices"];
    if (update_bytes.size() != 3 * sizeof(float) || update_bytes.size() > expected_vertices.size()) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }

    const int baseline_frames = data["baseline_frames"];
    const double step = data["step"];
    const Color clear = RSG::texture_storage->get_default_clear_color();
    for (int i = 0; i < baseline_frames; ++i) {
        frame(step, clear);
    }
    const auto status = capture(baseline);
    if (status != SCOUNDRILL_RD_OK || !surface_bytes_match(meshes[mesh], tile, expected_vertices)) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }

    images[texture]->fill_rect(edit["rect"], edit["color"]);
    RSG::texture_storage->texture_2d_update(textures[texture], images[texture], 0);
    RSG::mesh_storage->mesh_surface_update_vertex_region(meshes[mesh], 0, 0, update_bytes);
    std::memcpy(expected_vertices.ptrw(), update_bytes.ptr(), update_bytes.size());
    scene->instance_set_custom_aabb(instances[instance], edit["bounds"]);
    scene->instance_set_transform(instances[instance], edit["pose"]);
    scene->camera_set_transform(camera, edit["camera"]);
    frame(step, clear);
    if (!surface_bytes_match(meshes[mesh], tile, expected_vertices)) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    return capture(edited);
}

} // namespace

scoundrill_rd_result draw_forward_probe(uint8_t *pixels) {
    if (RendererCompositorRD::is_viable() != OK) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    constexpr int size = SCOUNDRILL_FORWARD_PROBE_SIZE;
    ForwardSession session{Vector2i(size, size)};
    session.set_camera(3.0f, 0.1f, 20.0f, Transform3D(Basis(), Vector3(0, 0, 3)));
    RenderingServerTypes::SurfaceData surface;
    surface.format = RSE::ARRAY_FORMAT_VERTEX | RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION;
    surface.primitive = RSE::PRIMITIVE_TRIANGLES;
    surface.vertex_count = 3;
    const float positions[] = {-1.f, -1.f, 0.f, 0.f, 1.f, 0.f, 1.f, -1.f, 0.f};
    surface.vertex_data.resize(sizeof(positions));
    std::memcpy(surface.vertex_data.ptrw(), positions, sizeof(positions));
    surface.aabb = AABB(Vector3(-1, -1, 0), Vector3(2, 2, 0));
    surface.material = session.add_material(
        "shader_type spatial; render_mode unshaded; "
        "void fragment() { ALBEDO = vec3(0.8, 0.03, 0.08); }");
    session.add_instance(session.add_mesh(surface), Transform3D());
    for (int i = 0; i < 2; ++i) {
        session.frame(1.0 / 60.0, Color(0.02, 0.06, 0.13));
    }
    return session.capture(pixels);
}

scoundrill_rd_result draw_reference(const uint8_t *fixture, size_t length,
        uint8_t *baseline, uint8_t *edited, size_t capacity) {
    constexpr size_t max_fixture_size = 2 * 1024 * 1024;
    if (!fixture || !length || length > max_fixture_size || !baseline || !edited || baseline == edited) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    Variant decoded;
    int consumed = 0;
    if (decode_variant(decoded, fixture, static_cast<int>(length), &consumed) != OK ||
            size_t(consumed) != length || decoded.get_type() != Variant::DICTIONARY) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    const Dictionary data = decoded;
    if (int(data.get("version", 0)) != 1 || !data.has("size") || !data.has("baseline_frames")) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    const Vector2i dimensions = data["size"];
    const int frames = data["baseline_frames"];
    if (dimensions.x <= 0 || dimensions.x > 2048 || dimensions.y <= 0 || dimensions.y > 2048 ||
            frames <= 0 || frames > 1024 || size_t(dimensions.x) > capacity / 4 / dimensions.y) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    if (RendererCompositorRD::is_viable() != OK) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    ForwardSession session(dimensions);
    return session.replay(data, baseline, edited);
}
