#include "forward_probe.h"

#include "core/io/marshalls.h"
#include "forward_session.h"

// Retained renderer code uses this inline redraw counter. The host drives frames.
int RenderingServerDefault::changes = 0;

namespace {

bool valid_index(int index, int count) {
    return index >= 0 && index < count;
}

bool surface_bytes_match(RID mesh, const Dictionary &fixture, const PackedByteArray &vertices) {
    const RenderingServerTypes::SurfaceData actual = RSG::mesh_storage->mesh_get_surface(mesh, 0);
    const PackedByteArray attributes = fixture["attribute_data"];
    const PackedByteArray indices = fixture["index_data"];
    return actual.vertex_data == vertices && actual.attribute_data == attributes && actual.index_data == indices;
}

} // namespace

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
        for (const char *group : {"floats", "colors"}) {
            const Dictionary values = item.get(group, Dictionary());
            for (const Variant *key = values.next(nullptr); key; key = values.next(key)) {
                RSG::material_storage->material_set_param(material, StringName(*key), values[*key]);
            }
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
        const Dictionary settings = entry;
        const String kind = settings["kind"];
        const bool directional = kind == "directional";
        const RID light = add_light(directional);
        set_light(light, directional, settings["shadow"], settings["energy"], Color(1, 1, 1),
            settings.get("range", 0.0f), settings.get("angle", 0.0f));
        add_instance(light, settings["pose"]);
    }
    const Dictionary environment_data = data["environment"];
    set_environment(environment_data["background"], environment_data["ambient"],
        environment_data["ambient_energy"], environment_data["exposure"], environment_data["white"]);
    const Dictionary camera_data = data["camera"];
    set_camera(camera_data["size"], camera_data["near"], camera_data["far"], camera_data["pose"]);
    set_shadow_atlas(data["shadow_atlas_size"], data["shadow_atlas_16_bits"]);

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
