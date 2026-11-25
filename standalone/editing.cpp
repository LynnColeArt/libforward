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
    Handle texture = 0;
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

    Result create_material(Handle texture_id, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        Texture *texture = textures.getptr(texture_id);
        if (!texture) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        Material material;
        material.id = view.add_material(material_code, &material.shader);
        material.texture = texture_id;
        RSG::material_storage->material_set_param(material.id, "base_color", texture->view);
        ++texture->users;
        *out = next_handle++;
        materials.insert(*out, material);
        return SCOUNDRILL_RD_OK;
    }

    Result create_mesh(const scoundrill_vertex *vertices, uint32_t count, const uint32_t *indices,
            uint32_t index_count, Handle *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = 0;
        static_assert(sizeof(scoundrill_position) == 3 * sizeof(float));
        constexpr size_t max_region_offset = std::numeric_limits<int>::max();
        if (!vertices || count < 3 || count > max_region_offset / sizeof(scoundrill_position) ||
                !indices || !index_count || index_count % 3 != 0) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (!finite_position(vertices[i].position) ||
                    !std::isfinite(vertices[i].u) || !std::isfinite(vertices[i].v)) {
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
        RenderingServerTypes::SurfaceData surface;
        surface.primitive = RSE::PRIMITIVE_TRIANGLES;
        surface.format = RSE::ARRAY_FORMAT_VERTEX | RSE::ARRAY_FORMAT_TEX_UV | RSE::ARRAY_FORMAT_INDEX |
            RSE::ARRAY_FLAG_FORMAT_CURRENT_VERSION | RSE::ARRAY_FLAG_USE_DYNAMIC_UPDATE;
        surface.vertex_count = count;
        surface.index_count = index_count;
        surface.vertex_data.resize(size_t(count) * sizeof(scoundrill_position));
        surface.attribute_data.resize(size_t(count) * 2 * sizeof(float));
        uint8_t *vertex_data = surface.vertex_data.ptrw();
        uint8_t *uv_data = surface.attribute_data.ptrw();
        for (uint32_t i = 0; i < count; ++i) {
            const auto &vertex = vertices[i];
            mesh.positions[i] = vertex.position;
            std::memcpy(vertex_data + i * sizeof(vertex.position), &vertex.position, sizeof(vertex.position));
            const float uv[] = {vertex.u, vertex.v};
            std::memcpy(uv_data + i * sizeof(uv), uv, sizeof(uv));
        }
        if (count <= 65536) {
            surface.index_data.resize(size_t(index_count) * sizeof(uint16_t));
            uint8_t *index_data = surface.index_data.ptrw();
            for (uint32_t i = 0; i < index_count; ++i) {
                const uint16_t index = static_cast<uint16_t>(indices[i]);
                std::memcpy(index_data + i * sizeof(index), &index, sizeof(index));
            }
        } else {
            surface.index_data.resize(size_t(index_count) * sizeof(uint32_t));
            std::memcpy(surface.index_data.ptrw(), indices, surface.index_data.size());
        }
        surface.aabb = bounds(mesh.positions);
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
        view.set_instance_position(instance->id, vector(position));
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
            --textures.getptr(material->texture)->users;
            materials.erase(id);
        } else if (const Texture *texture = textures.getptr(id)) {
            if (texture->users) {
                return SCOUNDRILL_RD_BUSY;
            }
            flush_updates();
            view.remove_texture(texture->view, texture->backing);
            textures.erase(id);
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
    LocalVector<RID> staging_textures;
    bool has_frame = false;
    uint64_t patch_bytes = 0;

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
        return scene.create_mesh(vertices, vertex_count, indices, index_count, out);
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
