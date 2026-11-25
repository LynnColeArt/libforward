#include "rd_internal.h"

#include "forward_session.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace {

using Result = scoundrill_rd_result;
using Handle = scoundrill_resource;

constexpr char material_code[] =
    "shader_type spatial; render_mode unshaded; "
    "uniform sampler2D base_color : source_color, filter_nearest, repeat_disable; "
    "void fragment() { ALBEDO = texture(base_color, UV).rgb; }";

struct Texture {
    RID view, backing;
    uint32_t width = 0, height = 0, users = 0;
};

struct Material {
    RID id, shader;
    HashMap<StringName, Handle> texture_bindings;
    uint32_t users = 0;
};

struct Mesh {
    RID id;
    LocalVector<scoundrill_position> positions;
    uint32_t users = 0;
};

struct Instance {
    RID id;
    Handle mesh = 0, material = 0;
};

struct Light {
    RID light, instance;
    scoundrill_light_kind kind;
};

Handle next_handle = 1;

RenderingDevice &gpu() {
    return *RD::get_singleton();
}

bool finite_position(scoundrill_position position) {
    return std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z);
}

Vector3 vector(scoundrill_position position) {
    return {position.x, position.y, position.z};
}

bool finite_color(scoundrill_color color) {
    return std::isfinite(color.r) && std::isfinite(color.g) &&
        std::isfinite(color.b) && std::isfinite(color.a);
}

Color to_color(scoundrill_color color) {
    return {color.r, color.g, color.b, color.a};
}

bool finite_pose(const scoundrill_transform &pose) {
    return finite_position(pose.x_axis) && finite_position(pose.y_axis) &&
        finite_position(pose.z_axis) && finite_position(pose.origin);
}

Transform3D to_pose(const scoundrill_transform &pose) {
    return {Basis(vector(pose.x_axis), vector(pose.y_axis), vector(pose.z_axis)), vector(pose.origin)};
}

bool valid_light(const scoundrill_light *light) {
    if (!light || !finite_pose(light->pose) || !finite_color(light->color) ||
            !std::isfinite(light->energy) || light->shadows > 1) {
        return false;
    }
    if (light->kind == SCOUNDRILL_LIGHT_DIRECTIONAL) {
        return true;
    }
    return light->kind == SCOUNDRILL_LIGHT_SPOT && std::isfinite(light->range) && light->range > 0 &&
        std::isfinite(light->spot_angle_degrees) && light->spot_angle_degrees > 0 &&
        light->spot_angle_degrees < 180;
}

AABB bounds(const LocalVector<scoundrill_position> &positions) {
    AABB result(vector(positions[0]), Vector3());
    for (uint32_t i = 1; i < positions.size(); ++i) {
        result.expand_to(vector(positions[i]));
    }
    return result;
}

bool valid_texture_size(uint32_t width, uint32_t height) {
    const uint64_t limit = gpu().limit_get(RD::LIMIT_MAX_TEXTURE_SIZE_2D);
    return width > 0 && height > 0 && width <= limit && height <= limit;
}

bool valid_view_size(uint32_t width, uint32_t height) {
    return valid_texture_size(width, height) && width >= 2 && height >= 2 &&
        width <= gpu().limit_get(RD::LIMIT_MAX_FRAMEBUFFER_WIDTH) &&
        height <= gpu().limit_get(RD::LIMIT_MAX_FRAMEBUFFER_HEIGHT);
}

bool pack_rgba(PackedByteArray &packed, const uint8_t *pixels, uint32_t width, uint32_t height,
        size_t stride, size_t length) {
    const size_t row = size_t(width) * 4;
    if (!pixels || !row || !height || stride < row || length < row ||
            height - 1 > (length - row) / stride) {
        return false;
    }
    packed.resize(row * height);
    uint8_t *destination = packed.ptrw();
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(destination + y * row, pixels + y * stride, row);
    }
    return true;
}

RID create_gpu_texture(uint32_t width, uint32_t height, const PackedByteArray &data, bool sampled) {
    RD::TextureFormat format;
    format.width = width;
    format.height = height;
    format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
    format.usage_bits = RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
    if (sampled) {
        format.usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
        format.usage_bits |= RD::TEXTURE_USAGE_SAMPLING_BIT;
        format.shareable_formats.push_back(format.format);
        format.shareable_formats.push_back(RD::DATA_FORMAT_R8G8B8A8_SRGB);
    }
    Vector<PackedByteArray> layers;
    layers.push_back(data);
    return gpu().texture_create(format, RD::TextureView(), layers);
}

class EditingScene {
public:
    explicit EditingScene(Vector2i size) : view(size) {
        view.set_camera(3.0f, 0.1f, 100.0f, Transform3D(Basis(), Vector3(0, 0, 3)));
    }

    ~EditingScene() { flush_updates(); }

    Result create_texture(uint32_t width, uint32_t height, const uint8_t *pixels,
            size_t stride, size_t length, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        PackedByteArray data;
        if (!valid_texture_size(width, height) || !pack_rgba(data, pixels, width, height, stride, length)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const RID backing = create_gpu_texture(width, height, data, true);
        if (!backing.is_valid()) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        const RID texture = view.attach_texture(backing);
        *out = next_handle++;
        textures.insert(*out, Texture{texture, backing, width, height, 0});
        return SCOUNDRILL_RD_OK;
    }

    Result patch_texture(Handle id, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
            const uint8_t *pixels, size_t stride, size_t length) {
        const Texture *texture = textures.getptr(id);
        PackedByteArray data;
        if (!texture || x >= texture->width || y >= texture->height ||
                width > texture->width - x || height > texture->height - y ||
                !pack_rgba(data, pixels, width, height, stride, length)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const RID staging = create_gpu_texture(width, height, data, false);
        if (!staging.is_valid()) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        const Error error = gpu().texture_copy(staging, texture->backing, Vector3(),
            Vector3(x, y, 0), Vector3(width, height, 1), 0, 0, 0, 0);
        if (error != OK) {
            gpu().free_rid(staging);
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        staging_textures.push_back(staging);
        patch_bytes += data.size();
        return SCOUNDRILL_RD_OK;
    }

    Result create_material(Handle texture, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        if (!textures.has(texture)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const auto status = create_shader(material_code, sizeof(material_code) - 1, out);
        return status == SCOUNDRILL_RD_OK ? bind_texture(*out, "base_color", texture) : status;
    }

    Result create_shader(const char *source, size_t length, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        if (!source || !length || length > size_t(std::numeric_limits<int>::max()) ||
                std::memchr(source, 0, length)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const String code = String::utf8(source, length);
        if (ShaderLanguage::get_shader_type(code) != "spatial") {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        Material material;
        material.id = view.add_material(code, &material.shader);
        const auto *data = RendererRD::MaterialStorage::get_singleton()->material_get_shader_data(material.id);
        if (!data || !data->get_native_shader_and_version().second.is_valid()) {
            view.remove_material(material.id, material.shader);
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = next_handle++;
        materials.insert(*out, material);
        return SCOUNDRILL_RD_OK;
    }

    Result bind_texture(Handle id, const char *uniform, Handle texture_id) {
        Material *material = materials.getptr(id);
        Texture *texture = textures.getptr(texture_id);
        if (!material || !uniform || !*uniform || (texture_id && !texture)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const StringName name(uniform);
        clear_texture_binding(*material, name);
        if (texture) {
            ++texture->users;
            material->texture_bindings.insert(name, texture_id);
        }
        RSG::material_storage->material_set_param(material->id, name, texture ? texture->view : RID());
        return SCOUNDRILL_RD_OK;
    }

    Result set_parameter(Handle id, const char *uniform, const Variant &value) {
        Material *material = materials.getptr(id);
        if (!material || !uniform || !*uniform) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const StringName name(uniform);
        clear_texture_binding(*material, name);
        RSG::material_storage->material_set_param(material->id, name, value);
        return SCOUNDRILL_RD_OK;
    }

    Result create_mesh(const scoundrill_vertex *vertices, const scoundrill_position *normals,
            const scoundrill_tangent *tangents, uint32_t count, const uint32_t *indices,
            uint32_t index_count, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        static_assert(sizeof(scoundrill_position) == 3 * sizeof(float));
        constexpr uint32_t max_bytes = std::numeric_limits<int>::max();
        const bool shaded = normals && tangents;
        const uint32_t vertex_bytes = shaded ? 20 : 12;
        if (!vertices || count < 3 || count > max_bytes / vertex_bytes ||
                !indices || !index_count || index_count % 3 != 0 ||
                index_count > max_bytes / sizeof(uint32_t) || bool(normals) != bool(tangents)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (!finite_position(vertices[i].position) ||
                    !std::isfinite(vertices[i].u) || !std::isfinite(vertices[i].v)) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
            if (shaded && (!finite_position(normals[i]) || vector(normals[i]).is_zero_approx() ||
                    !finite_position(tangents[i].direction) || vector(tangents[i].direction).is_zero_approx() ||
                    (tangents[i].handedness != 1 && tangents[i].handedness != -1))) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
        }
        for (uint32_t i = 0; i < index_count; ++i) {
            if (indices[i] >= count) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
        }

        Mesh mesh;
        mesh.positions.resize(count);
        PackedVector3Array positions;
        PackedVector2Array uv;
        PackedVector3Array normal_data;
        PackedFloat32Array tangent_data;
        PackedInt32Array index_data;
        positions.resize(count);
        uv.resize(count);
        index_data.resize(index_count);
        if (shaded) {
            normal_data.resize(count);
            tangent_data.resize(size_t(count) * 4);
        }
        auto *position_out = positions.ptrw();
        auto *uv_out = uv.ptrw();
        auto *normal_out = normal_data.ptrw();
        auto *tangent_out = tangent_data.ptrw();
        auto *index_out = index_data.ptrw();
        for (uint32_t i = 0; i < count; ++i) {
            const auto &vertex = vertices[i];
            mesh.positions[i] = vertex.position;
            position_out[i] = vector(vertex.position);
            uv_out[i] = Vector2(vertex.u, vertex.v);
            if (shaded) {
                normal_out[i] = vector(normals[i]);
                const auto &tangent = tangents[i];
                tangent_out[i * 4] = tangent.direction.x;
                tangent_out[i * 4 + 1] = tangent.direction.y;
                tangent_out[i * 4 + 2] = tangent.direction.z;
                tangent_out[i * 4 + 3] = tangent.handedness;
            }
        }
        for (uint32_t i = 0; i < index_count; ++i) {
            index_out[i] = indices[i];
        }

        Array arrays;
        arrays.resize(RSE::ARRAY_MAX);
        arrays[RSE::ARRAY_VERTEX] = positions;
        arrays[RSE::ARRAY_TEX_UV] = uv;
        arrays[RSE::ARRAY_INDEX] = index_data;
        if (shaded) {
            arrays[RSE::ARRAY_NORMAL] = normal_data;
            arrays[RSE::ARRAY_TANGENT] = tangent_data;
        }
        RenderingServerTypes::SurfaceData surface;
        if (RS::pack_surface_from_arrays(&surface, RSE::PRIMITIVE_TRIANGLES, arrays,
                Array(), Dictionary(), RSE::ARRAY_FLAG_USE_DYNAMIC_UPDATE) != OK) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        mesh.id = view.add_mesh(surface);
        if (RSG::mesh_storage->mesh_get_surface_count(mesh.id) != 1) {
            view.remove_mesh(mesh.id);
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        *out = next_handle++;
        meshes.insert(*out, mesh);
        return SCOUNDRILL_RD_OK;
    }

    Result update_mesh(Handle id, uint32_t first, const scoundrill_position *positions, uint32_t count) {
        Mesh *mesh = meshes.getptr(id);
        if (!mesh || !positions || !count || first >= mesh->positions.size() ||
                count > mesh->positions.size() - first) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (!finite_position(positions[i])) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
        }
        PackedByteArray bytes;
        bytes.resize(size_t(count) * sizeof(*positions));
        std::memcpy(bytes.ptrw(), positions, bytes.size());
        RSG::mesh_storage->mesh_surface_update_vertex_region(mesh->id, 0, first * sizeof(*positions), bytes);
        std::memcpy(mesh->positions.ptr() + first, positions, bytes.size());
        RSG::mesh_storage->mesh_set_custom_aabb(mesh->id, bounds(mesh->positions));
        return SCOUNDRILL_RD_OK;
    }

    Result create_instance(Handle mesh_id, Handle material_id, scoundrill_position position, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        Mesh *mesh = meshes.getptr(mesh_id);
        Material *material = materials.getptr(material_id);
        if (!mesh || !material || !finite_position(position)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const RID id = view.add_instance(mesh->id, Transform3D(Basis(), vector(position)));
        view.set_instance_material(id, material->id);
        ++mesh->users;
        ++material->users;
        *out = next_handle++;
        instances.insert(*out, Instance{id, mesh_id, material_id});
        return SCOUNDRILL_RD_OK;
    }

    Result set_position(Handle id, scoundrill_position position) {
        const Instance *instance = instances.getptr(id);
        if (!instance || !finite_position(position)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_instance_transform(instance->id, Transform3D(Basis(), vector(position)));
        return SCOUNDRILL_RD_OK;
    }

    Result set_transform(Handle id, const scoundrill_transform *pose) {
        const Instance *instance = instances.getptr(id);
        if (!instance || !pose || !finite_pose(*pose)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_instance_transform(instance->id, to_pose(*pose));
        return SCOUNDRILL_RD_OK;
    }

    Result set_bounds(Handle id, scoundrill_position minimum, scoundrill_position extent) {
        const Instance *instance = instances.getptr(id);
        if (!instance || !finite_position(minimum) || !finite_position(extent) ||
                extent.x < 0 || extent.y < 0 || extent.z < 0) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_instance_bounds(instance->id, AABB(vector(minimum), vector(extent)));
        return SCOUNDRILL_RD_OK;
    }

    Result environment(const scoundrill_environment *settings) {
        if (!settings || !finite_color(settings->background) || !finite_color(settings->ambient) ||
                !std::isfinite(settings->ambient_energy) || settings->ambient_energy < 0 ||
                !std::isfinite(settings->exposure) || settings->exposure <= 0 ||
                !std::isfinite(settings->white) || settings->white <= 0) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_environment(to_color(settings->background), to_color(settings->ambient),
            settings->ambient_energy, settings->exposure, settings->white);
        return SCOUNDRILL_RD_OK;
    }

    Result shadow_atlas(uint32_t size, uint32_t depth_16) {
        if (depth_16 > 1 || (size && ((size & (size - 1)) || !valid_view_size(size, size)))) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_shadow_atlas(size, depth_16);
        return SCOUNDRILL_RD_OK;
    }

    Result shadow_quadrant(uint32_t quadrant, uint32_t slots) {
        if (quadrant >= 4 || slots >= 16384) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_shadow_quadrant(quadrant, slots);
        return SCOUNDRILL_RD_OK;
    }

    Result create_light(const scoundrill_light *settings, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        if (!valid_light(settings)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const bool directional = settings->kind == SCOUNDRILL_LIGHT_DIRECTIONAL;
        const RID light = view.add_light(directional);
        apply_light(light, *settings);
        const RID instance = view.add_instance(light, to_pose(settings->pose));
        *out = next_handle++;
        lights.insert(*out, Light{light, instance, settings->kind});
        return SCOUNDRILL_RD_OK;
    }

    Result update_light(Handle id, const scoundrill_light *settings) {
        const Light *light = lights.getptr(id);
        if (!light || !valid_light(settings) || light->kind != settings->kind) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        apply_light(light->light, *settings);
        view.set_instance_transform(light->instance, to_pose(settings->pose));
        return SCOUNDRILL_RD_OK;
    }

    Result destroy(Handle id) {
        if (const Instance *instance = instances.getptr(id)) {
            view.remove_instance(instance->id);
            --meshes.getptr(instance->mesh)->users;
            --materials.getptr(instance->material)->users;
            instances.erase(id);
        } else if (const Mesh *mesh = meshes.getptr(id)) {
            if (mesh->users) {
                return SCOUNDRILL_RD_BUSY;
            }
            flush_updates();
            view.remove_mesh(mesh->id);
            meshes.erase(id);
        } else if (const Material *material = materials.getptr(id)) {
            if (material->users) {
                return SCOUNDRILL_RD_BUSY;
            }
            view.remove_material(material->id, material->shader);
            for (const auto &binding : material->texture_bindings) {
                --textures.getptr(binding.value)->users;
            }
            materials.erase(id);
        } else if (const Texture *texture = textures.getptr(id)) {
            if (texture->users) {
                return SCOUNDRILL_RD_BUSY;
            }
            flush_updates();
            view.remove_texture(texture->view, texture->backing);
            textures.erase(id);
        } else if (const Light *light = lights.getptr(id)) {
            view.remove_light(light->light, light->instance);
            lights.erase(id);
        } else {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        return SCOUNDRILL_RD_OK;
    }

    Result resize(uint32_t width, uint32_t height) {
        if (!valid_view_size(width, height)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const Vector2i requested(width, height);
        if (requested != view.dimensions()) {
            view.resize(requested);
            has_frame = false;
        }
        return SCOUNDRILL_RD_OK;
    }

    Result camera(float size, float near_clip, float far_clip, scoundrill_position position) {
        if (!std::isfinite(size) || size <= 0 || !std::isfinite(near_clip) || near_clip <= 0 ||
                !std::isfinite(far_clip) || far_clip <= near_clip || !finite_position(position)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_camera(size, near_clip, far_clip, Transform3D(Basis(), vector(position)));
        return SCOUNDRILL_RD_OK;
    }

    Result render(double delta, scoundrill_frame_stats *stats) {
        if (!std::isfinite(delta) || delta < 0) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.frame(delta, Color(0.02, 0.06, 0.13), stats != nullptr);
        release_staging();
        has_frame = true;
        if (stats) {
            uint64_t begin = 0, end = 0;
            for (uint32_t i = 0; i < gpu().get_captured_timestamps_count(); ++i) {
                const String name = gpu().get_captured_timestamp_name(i);
                if (name == ForwardSession::measure_begin) {
                    begin = gpu().get_captured_timestamp_gpu_time(i);
                } else if (name == ForwardSession::measure_end) {
                    end = gpu().get_captured_timestamp_gpu_time(i);
                }
            }
            stats->gpu_time_ns = begin && end > begin ? end - begin : 0;
            stats->texture_bytes = gpu().get_memory_usage(RD::MEMORY_TEXTURES);
            stats->buffer_bytes = gpu().get_memory_usage(RD::MEMORY_BUFFERS);
            stats->texture_patch_bytes = patch_bytes;
        }
        patch_bytes = 0;
        return SCOUNDRILL_RD_OK;
    }

    Result read(uint8_t *pixels, size_t capacity) {
        const Vector2i size = view.dimensions();
        if (!pixels || capacity < size_t(size.x) * size.y * 4) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        return has_frame ? view.capture(pixels) : SCOUNDRILL_RD_BUSY;
    }

private:
    ForwardSession view;
    HashMap<Handle, Texture> textures;
    HashMap<Handle, Material> materials;
    HashMap<Handle, Mesh> meshes;
    HashMap<Handle, Instance> instances;
    HashMap<Handle, Light> lights;
    LocalVector<RID> staging_textures;
    bool has_frame = false;
    uint64_t patch_bytes = 0;

    void clear_texture_binding(Material &material, const StringName &name) {
        if (const Handle *previous = material.texture_bindings.getptr(name)) {
            --textures.getptr(*previous)->users;
            material.texture_bindings.erase(name);
        }
    }

    void apply_light(RID id, const scoundrill_light &settings) {
        view.set_light(id, settings.kind == SCOUNDRILL_LIGHT_DIRECTIONAL, settings.shadows,
            settings.energy, to_color(settings.color), settings.range, settings.spot_angle_degrees);
    }

    void release_staging() {
        for (const RID &texture : staging_textures) {
            gpu().free_rid(texture);
        }
        staging_textures.clear();
    }

    void flush_updates() {
        gpu().submit();
        gpu().sync();
        release_staging();
    }
};

EditingScene *editing_scene = nullptr;

template <typename Action>
Result edit(scoundrill_rd *device, const Action &action) {
    Result status;
    const auto lock = lock_device(device, status);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    return editing_scene ? action(*editing_scene) : SCOUNDRILL_RD_INVALID_ARGUMENT;
}

} // namespace

bool editing_scene_active() {
    return editing_scene != nullptr;
}

void close_editing_scene() {
    if (editing_scene) {
        memdelete(editing_scene);
        editing_scene = nullptr;
    }
}

Result scoundrill_rd_scene_open(scoundrill_rd *device, uint32_t width, uint32_t height) {
    Result status;
    const auto lock = lock_device(device, status);
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    if (editing_scene) {
        return SCOUNDRILL_RD_BUSY;
    }
    if (!valid_view_size(width, height)) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    if (RendererCompositorRD::is_viable() != OK) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    editing_scene = memnew(EditingScene(Vector2i(width, height)));
    return SCOUNDRILL_RD_OK;
}

Result scoundrill_rd_scene_close(scoundrill_rd *device) {
    return edit(device, [](EditingScene &) {
        close_editing_scene();
        return SCOUNDRILL_RD_OK;
    });
}

Result scoundrill_rd_scene_resize(scoundrill_rd *device, uint32_t width, uint32_t height) {
    return edit(device, [&](EditingScene &scene) { return scene.resize(width, height); });
}

Result scoundrill_rd_scene_camera_ortho(scoundrill_rd *device, float size, float near_clip,
        float far_clip, scoundrill_position position) {
    return edit(device, [&](EditingScene &scene) { return scene.camera(size, near_clip, far_clip, position); });
}

Result scoundrill_rd_scene_render(scoundrill_rd *device, double delta_seconds, scoundrill_frame_stats *stats) {
    return edit(device, [&](EditingScene &scene) { return scene.render(delta_seconds, stats); });
}

Result scoundrill_rd_scene_read_rgba8(scoundrill_rd *device, uint8_t *pixels, size_t capacity) {
    return edit(device, [&](EditingScene &scene) { return scene.read(pixels, capacity); });
}

Result scoundrill_rd_texture_create(scoundrill_rd *device, uint32_t width, uint32_t height,
        const uint8_t *pixels, size_t stride, size_t length, Handle *out) {
    return edit(device, [&](EditingScene &scene) {
        return scene.create_texture(width, height, pixels, stride, length, out);
    });
}

Result scoundrill_rd_texture_patch(scoundrill_rd *device, Handle texture,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height,
        const uint8_t *pixels, size_t stride, size_t length) {
    return edit(device, [&](EditingScene &scene) {
        return scene.patch_texture(texture, x, y, width, height, pixels, stride, length);
    });
}

Result scoundrill_rd_material_create_unlit(scoundrill_rd *device, Handle texture, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.create_material(texture, out); });
}

Result scoundrill_rd_mesh_create(scoundrill_rd *device, const scoundrill_vertex *vertices,
        uint32_t vertex_count, const uint32_t *indices, uint32_t index_count, Handle *out) {
    return edit(device, [&](EditingScene &scene) {
        return scene.create_mesh(vertices, nullptr, nullptr, vertex_count, indices, index_count, out);
    });
}

Result scoundrill_rd_mesh_update_positions(scoundrill_rd *device, Handle mesh, uint32_t first,
        const scoundrill_position *positions, uint32_t count) {
    return edit(device, [&](EditingScene &scene) { return scene.update_mesh(mesh, first, positions, count); });
}

Result scoundrill_rd_instance_create(scoundrill_rd *device, Handle mesh, Handle material,
        scoundrill_position position, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.create_instance(mesh, material, position, out); });
}

Result scoundrill_rd_instance_set_position(scoundrill_rd *device, Handle instance,
        scoundrill_position position) {
    return edit(device, [&](EditingScene &scene) { return scene.set_position(instance, position); });
}

Result scoundrill_rd_resource_destroy(scoundrill_rd *device, Handle resource) {
    return edit(device, [&](EditingScene &scene) { return scene.destroy(resource); });
}

Result scoundrill_rd_scene_set_environment(scoundrill_rd *device, const scoundrill_environment *settings) {
    return edit(device, [&](EditingScene &scene) { return scene.environment(settings); });
}

Result scoundrill_rd_scene_set_shadow_atlas(scoundrill_rd *device, uint32_t size, uint32_t use_16_bits) {
    return edit(device, [&](EditingScene &scene) { return scene.shadow_atlas(size, use_16_bits); });
}

Result scoundrill_rd_scene_set_shadow_quadrant(scoundrill_rd *device, uint32_t quadrant, uint32_t slots) {
    return edit(device, [&](EditingScene &scene) { return scene.shadow_quadrant(quadrant, slots); });
}

Result scoundrill_rd_light_create(scoundrill_rd *device, const scoundrill_light *settings, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.create_light(settings, out); });
}

Result scoundrill_rd_light_update(scoundrill_rd *device, Handle light, const scoundrill_light *settings) {
    return edit(device, [&](EditingScene &scene) { return scene.update_light(light, settings); });
}

Result scoundrill_rd_material_create_spatial(scoundrill_rd *device, const char *source,
        size_t length, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.create_shader(source, length, out); });
}

Result scoundrill_rd_material_set_texture(scoundrill_rd *device, Handle material,
        const char *uniform, Handle texture) {
    return edit(device, [&](EditingScene &scene) { return scene.bind_texture(material, uniform, texture); });
}

Result scoundrill_rd_material_set_float(scoundrill_rd *device, Handle material,
        const char *uniform, float value) {
    if (!std::isfinite(value)) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    return edit(device, [&](EditingScene &scene) { return scene.set_parameter(material, uniform, value); });
}

Result scoundrill_rd_material_set_color(scoundrill_rd *device, Handle material,
        const char *uniform, scoundrill_color value) {
    if (!finite_color(value)) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    return edit(device, [&](EditingScene &scene) { return scene.set_parameter(material, uniform, to_color(value)); });
}

Result scoundrill_rd_mesh_create_shaded(scoundrill_rd *device, const scoundrill_vertex *vertices,
        const scoundrill_position *normals, const scoundrill_tangent *tangents, uint32_t vertex_count,
        const uint32_t *indices, uint32_t index_count, Handle *out) {
    if (!normals || !tangents) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    return edit(device, [&](EditingScene &scene) {
        return scene.create_mesh(vertices, normals, tangents, vertex_count, indices, index_count, out);
    });
}

Result scoundrill_rd_instance_set_transform(scoundrill_rd *device, Handle instance,
        const scoundrill_transform *transform) {
    return edit(device, [&](EditingScene &scene) { return scene.set_transform(instance, transform); });
}

Result scoundrill_rd_instance_set_bounds(scoundrill_rd *device, Handle instance,
        scoundrill_position minimum, scoundrill_position extent) {
    return edit(device, [&](EditingScene &scene) { return scene.set_bounds(instance, minimum, extent); });
}
