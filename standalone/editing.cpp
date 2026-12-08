#include "rd_internal.h"

#include "forward_session.h"

#include "drivers/vulkan/godot_vulkan.h"
#include "servers/rendering/renderer_rd/storage_rd/mesh_storage.h"
#include "servers/rendering/scoundrill_trace.h"
#include "thirdparty/spirv-reflect/spirv_reflect.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <time.h>

namespace {

thread_local scoundrill_rd_trace_sink trace_sink = nullptr;
thread_local void *trace_context = nullptr;

uint64_t trace_time() {
    timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) {
        return 0;
    }
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

} // namespace

extern "C" uint64_t scoundrill_trace_begin() {
    return trace_sink ? trace_time() : 0;
}

extern "C" void scoundrill_trace_end(const char *stage, uint64_t start, uint64_t a, uint64_t b) {
    if (trace_sink) {
        const uint64_t end = trace_time();
        if (end >= start) {
            trace_sink(trace_context, stage, start, end - start, a, b);
        }
    }
}

void scoundrill_rd_set_trace_sink(scoundrill_rd_trace_sink sink, void *context) {
    trace_sink = sink;
    trace_context = sink ? context : nullptr;
}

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
    uint32_t pixel_bytes = 4;
    bool byte_rgba = true;
    bool compute_storage = false;
};

struct StorageBuffer {
    RID id;
    uint32_t size = 0, users = 0;
};
struct ComputeKernel {
    RID shader, pipeline;
    Vector<uint8_t> code;
    uint32_t push_size = 0, users = 0;
};
struct ComputeProgram {
    RID shader, pipeline, uniforms;
    Handle kernel = 0;
    LocalVector<RID> samplers;
    LocalVector<Handle> dependencies;
    uint32_t push_size = 0;
};

struct Material {
    RID id, shader;
    HashMap<StringName, Handle> texture_bindings;
    uint32_t users = 0;
};

enum class MeshRepair { none, positions, shaded };

struct Mesh {
    RID id;
    Vector<scoundrill_position> positions;
    uint32_t users = 0;
    uint32_t joint_count = 0, morph_count = 0;
    bool shaded = false;
    MeshRepair repair = MeshRepair::none;
};

struct Instance {
    RID id, skeleton;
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

bool valid_direction(scoundrill_position direction) {
    return finite_position(direction) &&
        !(Math::is_zero_approx(direction.x) && Math::is_zero_approx(direction.y) &&
            Math::is_zero_approx(direction.z));
}

bool valid_vertex_frame(scoundrill_position normal, const scoundrill_tangent &tangent) {
    return valid_direction(normal) && valid_direction(tangent.direction) &&
        (tangent.handedness == 1 || tangent.handedness == -1);
}

// Use the same encoding and truncating quantization as the stock packer
// for the uncompressed ARRAY_NORMAL and ARRAY_TANGENT streams.
void pack_octahedral(Vector2 oct, uint16_t *out) {
    out[0] = uint16_t(CLAMP(oct.x * 65535, 0, 65535));
    out[1] = uint16_t(CLAMP(oct.y * 65535, 0, 65535));
}

void pack_shading(uint8_t *out, scoundrill_position normal, const scoundrill_tangent &tangent) {
    uint16_t encoded[4];
    pack_octahedral(vector(normal).octahedron_encode(), encoded);
    pack_octahedral(vector(tangent.direction).octahedron_tangent_encode(tangent.handedness), encoded + 2);
    // Stock uses (65535, 65535) for the equivalent pole to avoid
    // confusing this value with a compressed tangent.
    if (encoded[2] == 0 && encoded[3] == 65535) {
        encoded[2] = 65535;
    }
    std::memcpy(out, encoded, sizeof(encoded));
}

bool valid_bounds(scoundrill_position minimum, scoundrill_position extent) {
    return finite_position(minimum) && finite_position(extent) &&
        extent.x >= 0 && extent.y >= 0 && extent.z >= 0;
}

Result pack_morphs(const scoundrill_mesh_deformation &deformation, uint32_t count, Array &shapes) {
    if (shapes.resize(deformation.morph_count) != OK) return SCOUNDRILL_RD_DEVICE_ERROR;
    for (uint32_t shape = 0; shape < deformation.morph_count; ++shape) {
        const auto &target = deformation.morphs[shape];
        if (!target.positions || !target.normals || !target.tangents) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        PackedVector3Array positions, normals;
        PackedFloat32Array tangents;
        if (positions.resize(count) != OK || normals.resize(count) != OK ||
                tangents.resize(size_t(count) * 4) != OK) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        auto *p = positions.ptrw();
        auto *n = normals.ptrw();
        auto *t = tangents.ptrw();
        for (uint32_t i = 0; i < count; ++i) {
            if (!finite_position(target.positions[i]) ||
                    !valid_vertex_frame(target.normals[i], target.tangents[i])) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
            p[i] = vector(target.positions[i]);
            n[i] = vector(target.normals[i]);
            const auto &tangent = target.tangents[i];
            t[i * 4] = tangent.direction.x;
            t[i * 4 + 1] = tangent.direction.y;
            t[i * 4 + 2] = tangent.direction.z;
            t[i * 4 + 3] = tangent.handedness;
        }
        Array arrays;
        if (arrays.resize(RSE::ARRAY_MAX) != OK) return SCOUNDRILL_RD_DEVICE_ERROR;
        arrays[RSE::ARRAY_VERTEX] = positions;
        arrays[RSE::ARRAY_NORMAL] = normals;
        arrays[RSE::ARRAY_TANGENT] = tangents;
        shapes[shape] = arrays;
    }
    return SCOUNDRILL_RD_OK;
}

Result pack_skin(const scoundrill_mesh_deformation &deformation, uint32_t count, Array &arrays) {
    if (!deformation.joint_count) {
        return SCOUNDRILL_RD_OK;
    }
    PackedInt32Array joints;
    PackedFloat32Array weights;
    if (joints.resize(size_t(count) * 4) != OK || weights.resize(size_t(count) * 4) != OK) {
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }
    auto *joint_out = joints.ptrw();
    auto *weight_out = weights.ptrw();
    for (uint32_t i = 0; i < count; ++i) {
        const auto &skin = deformation.skin[i];
        float total = 0;
        for (uint32_t j = 0; j < 4; ++j) {
            const float weight = skin.weights[j];
            if (skin.joints[j] >= deformation.joint_count || !std::isfinite(weight) || weight < 0 || weight > 1) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
            joint_out[i * 4 + j] = skin.joints[j];
            weight_out[i * 4 + j] = weight;
            total += weight;
        }
        if (std::abs(total - 1) > 0.0001f) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
    }
    arrays[RSE::ARRAY_BONES] = joints;
    arrays[RSE::ARRAY_WEIGHTS] = weights;
    return SCOUNDRILL_RD_OK;
}

scoundrill_position abi_vector(const Vector3 &value) {
    return {value.x, value.y, value.z};
}

Vector2 unpack_octahedron(const uint8_t *bytes) {
    uint16_t coords[2];
    std::memcpy(coords, bytes, sizeof(coords));
    return {coords[0] / 65535.0f, coords[1] / 65535.0f};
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
    if (light->kind == SCOUNDRILL_LIGHT_AREA) return std::isfinite(light->range) && light->range > 0;
    return light->kind == SCOUNDRILL_LIGHT_SPOT && std::isfinite(light->range) && light->range > 0 &&
        std::isfinite(light->spot_angle_degrees) && light->spot_angle_degrees > 0 &&
        light->spot_angle_degrees < 180;
}

AABB bounds(const Vector<scoundrill_position> &positions) {
    scoundrill_position lo = positions[0], hi = lo;
    for (uint32_t i = 1; i < positions.size(); ++i) {
        const auto &p = positions[i];
        lo.x = p.x < lo.x ? p.x : lo.x;
        lo.y = p.y < lo.y ? p.y : lo.y;
        lo.z = p.z < lo.z ? p.z : lo.z;
        hi.x = p.x > hi.x ? p.x : hi.x;
        hi.y = p.y > hi.y ? p.y : hi.y;
        hi.z = p.z > hi.z ? p.z : hi.z;
    }
    const Vector3 minimum = vector(lo);
    const Vector3 maximum = vector(hi);
    Vector3 size = maximum - minimum;
    for (int axis = 0; axis < 3; ++axis) {
        if (minimum[axis] + size[axis] < maximum[axis]) {
            size[axis] = std::nextafter(size[axis], std::numeric_limits<real_t>::infinity());
        }
    }
    return AABB(minimum, size);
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

RID create_gpu_texture(uint32_t width, uint32_t height, const PackedByteArray &data, bool material_texture) {
    RD::TextureFormat format;
    format.width = width;
    format.height = height;
    format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
    // RenderingDevice creates an image view and uses shader-read layout during uploads.
    format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT |
        RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
    if (material_texture) {
        format.usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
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

    ~EditingScene() {
        flush_updates();
        while (!programs.is_empty()) destroy(programs.begin()->key);
        for (const auto &buffer : buffers) gpu().free_rid(buffer.value.id);
        buffers.clear();
        if (handoff_probe.is_valid()) {
            gpu().free_rid(handoff_probe);
        }
    }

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
        if (!texture.is_valid()) { gpu().free_rid(backing); return SCOUNDRILL_RD_DEVICE_ERROR; }
        *out = next_handle++;
        textures.insert(*out, Texture{texture, backing, width, height, 0});
        return SCOUNDRILL_RD_OK;
    }

    Result patch_texture(Handle id, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
            const uint8_t *pixels, size_t stride, size_t length) {
        const Texture *texture = textures.getptr(id);
        if (texture && !texture->byte_rgba) return SCOUNDRILL_RD_INVALID_ARGUMENT;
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

    Result storage_texture(uint32_t width, uint32_t height, scoundrill_texture_format kind,
            const uint8_t *data, size_t stride, size_t length, Handle *out) {
        if (!out) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        *out = 0;
        if (!valid_texture_size(width, height)) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        RD::TextureFormat format;
        uint32_t bytes;
        switch (kind) {
            case SCOUNDRILL_TEXTURE_RGBA8: format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM; bytes = 4; break;
            case SCOUNDRILL_TEXTURE_RGBA32F: format.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT; bytes = 16; break;
            case SCOUNDRILL_TEXTURE_RGBA16F: format.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT; bytes = 8; break;
            case SCOUNDRILL_TEXTURE_R32F: format.format = RD::DATA_FORMAT_R32_SFLOAT; bytes = 4; break;
            default: return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        format.width = width; format.height = height;
        format.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT |
            RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
        format.shareable_formats.push_back(format.format);
        if (kind == SCOUNDRILL_TEXTURE_RGBA8) format.shareable_formats.push_back(RD::DATA_FORMAT_R8G8B8A8_SRGB);
        Vector<PackedByteArray> layers;
        if (data) {
            const size_t row = size_t(width) * bytes;
            if (stride < row || length < row || height - 1 > (length - row) / stride || row * height > INT32_MAX)
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            PackedByteArray packed; packed.resize(row * height);
            for (uint32_t y = 0; y < height; ++y) std::memcpy(packed.ptrw() + y * row, data + y * stride, row);
            layers.push_back(packed);
        } else if (stride || length) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        const RID backing = gpu().texture_create(format, RD::TextureView(), layers);
        if (!backing.is_valid()) return SCOUNDRILL_RD_DEVICE_ERROR;
        const RID texture = view.attach_texture(backing);
        if (!texture.is_valid()) { gpu().free_rid(backing); return SCOUNDRILL_RD_DEVICE_ERROR; }
        *out = next_handle++;
        textures.insert(*out, Texture{texture, backing, width, height, 0, bytes, kind == SCOUNDRILL_TEXTURE_RGBA8, true});
        return SCOUNDRILL_RD_OK;
    }
    Result texture_read(Handle id, uint8_t *bytes, size_t capacity) {
        const Texture *texture = textures.getptr(id);
        if (!texture || !bytes || capacity < size_t(texture->width) * texture->height * texture->pixel_bytes)
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        const auto data = gpu().texture_get_data(texture->backing, 0);
        const size_t expected = size_t(texture->width) * texture->height * texture->pixel_bytes;
        if (size_t(data.size()) != expected) return SCOUNDRILL_RD_DEVICE_ERROR;
        std::memcpy(bytes, data.ptr(), expected);
        return SCOUNDRILL_RD_OK;
    }
    Result storage_buffer(const uint8_t *data, uint32_t length, Handle *out) {
        if (!out) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        *out = 0;
        if (!data || !length || length % 4 || length > 128u * 1024u * 1024u)
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        const RID id = gpu().storage_buffer_create(length, Span<uint8_t>(const_cast<uint8_t *>(data), length));
        if (!id.is_valid()) return SCOUNDRILL_RD_DEVICE_ERROR;
        *out = next_handle++;
        buffers.insert(*out, StorageBuffer{id, length, 0});
        return SCOUNDRILL_RD_OK;
    }
    Result buffer_update(Handle id, uint32_t offset, const uint8_t *data, uint32_t length) {
        const auto *buffer = buffers.getptr(id);
        if (!buffer || !data || !length || offset % 4 || length % 4 || offset > buffer->size || length > buffer->size - offset)
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        return gpu().buffer_update(buffer->id, offset, length, data) == OK ? SCOUNDRILL_RD_OK : SCOUNDRILL_RD_DEVICE_ERROR;
    }
    bool validate_compute(const Vector<uint8_t> &code, const scoundrill_compute_binding *bindings,
            uint32_t count, uint32_t push_size) {
        SpvReflectShaderModule module{};
        if (spvReflectCreateShaderModule(code.size(), code.ptr(), &module) != SPV_REFLECT_RESULT_SUCCESS) return false;
        const bool valid = [&]() {
            if (module.entry_point_count != 1 || module.shader_stage != SPV_REFLECT_SHADER_STAGE_COMPUTE_BIT ||
                    module.descriptor_binding_count != count || module.push_constant_block_count > 1 ||
                    (module.push_constant_block_count ? module.push_constant_blocks[0].size : 0) != push_size) return false;
            const auto local = module.entry_points[0].local_size;
            if (!local.x || !local.y || !local.z ||
                    local.x > gpu().limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X) ||
                    local.y > gpu().limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Y) ||
                    local.z > gpu().limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_Z) ||
                    uint64_t(local.x) * local.y * local.z > gpu().limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS)) return false;
            for (uint32_t i = 0; i < module.descriptor_binding_count; ++i) {
                const auto &desc = module.descriptor_bindings[i];
                if (desc.set != 0) return false;
                const scoundrill_compute_binding *binding = nullptr;
                for (uint32_t j = 0; j < count; ++j) if (bindings[j].binding == desc.binding) binding = &bindings[j];
                if (!binding || binding->count != desc.count) return false;
                if (binding->kind == SCOUNDRILL_BIND_STORAGE_BUFFER) {
                    if (desc.descriptor_type != SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                            buffers.getptr(binding->resources[0])->size < desc.block.size) return false;
                } else {
                    const auto expected = binding->kind == SCOUNDRILL_BIND_STORAGE_IMAGE ?
                        SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE : SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    if (desc.descriptor_type != expected || desc.image.dim != SpvDim2D || desc.image.arrayed || desc.image.ms) return false;
                    if (binding->kind == SCOUNDRILL_BIND_STORAGE_IMAGE) {
                        const auto expected_format = desc.image.image_format == SpvImageFormatRgba8 ? RD::DATA_FORMAT_R8G8B8A8_UNORM :
                            desc.image.image_format == SpvImageFormatRgba32f ? RD::DATA_FORMAT_R32G32B32A32_SFLOAT :
                            desc.image.image_format == SpvImageFormatR32f ? RD::DATA_FORMAT_R32_SFLOAT : RD::DATA_FORMAT_MAX;
                        for (uint32_t j = 0; j < binding->count; ++j) {
                            const RID texture = textures.getptr(binding->resources[j])->backing;
                            if (gpu().texture_get_format(texture).format != expected_format) return false;
                        }
                    }
                }
            }
            return true;
        }();
        if (!valid && std::getenv("SCOUNDRILL_COMPUTE_TRACE")) {
            std::fprintf(stderr, "compute reflection mismatch: bindings %u/%u, push %u/%u, entries %u\n", module.descriptor_binding_count, count,
                module.push_constant_block_count ? module.push_constant_blocks[0].size : 0, push_size, module.entry_point_count);
            for (uint32_t i = 0; i < module.descriptor_binding_count; ++i) {
                const auto &d = module.descriptor_bindings[i];
                std::fprintf(stderr, "  binding %u set %u count %u type %u format %u\n",
                    d.binding, d.set, d.count, unsigned(d.descriptor_type), unsigned(d.image.image_format));
            }
        }
        spvReflectDestroyShaderModule(&module);
        return valid;
    }
    bool compute_arguments(const scoundrill_compute_binding *bindings, uint32_t count) {
        if (!bindings || !count || count > 64) return false;
        // Validate handles before compilation or GPU allocations. Duplicate bindings
        // and unsupported kinds must not reach RenderingDevice's assertions.
        for (uint32_t i = 0; i < count; ++i) {
            const auto &binding = bindings[i];
            if (!binding.resources || !binding.count || binding.count > 128 || binding.binding > 63 ||
                    binding.kind < SCOUNDRILL_BIND_STORAGE_IMAGE || binding.kind > SCOUNDRILL_BIND_STORAGE_BUFFER ||
                    (binding.kind == SCOUNDRILL_BIND_STORAGE_BUFFER && binding.count != 1)) return false;
            for (uint32_t j = 0; j < i; ++j) if (binding.binding == bindings[j].binding) return false;
            for (uint32_t j = 0; j < binding.count; ++j) {
                if (binding.kind == SCOUNDRILL_BIND_STORAGE_BUFFER ? !buffers.has(binding.resources[j]) : !textures.has(binding.resources[j]))
                    return false;
            }
        }
        return true;
    }
    Result compute_create(const char *source, size_t length, const scoundrill_compute_binding *bindings,
            uint32_t count, uint32_t push_size, Handle *out) {
        if (!out) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        *out = 0;
        if (!source || !length || length > 1024 * 1024 || push_size > 128 || push_size % 4 ||
                !compute_arguments(bindings, count)) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        String error;
        RD::ShaderStageSPIRVData stage;
        stage.shader_stage = RD::SHADER_STAGE_COMPUTE;
        stage.spirv = gpu().shader_compile_spirv_from_source(stage.shader_stage,
            String::utf8(source, length), RD::SHADER_LANGUAGE_GLSL, &error);
        if (stage.spirv.is_empty()) {
            if (std::getenv("SCOUNDRILL_COMPUTE_TRACE")) {
                std::fprintf(stderr, "compute compilation failed: %s\n", error.utf8().get_data());
            }
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        if (!validate_compute(stage.spirv, bindings, count, push_size)) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        Vector<RD::ShaderStageSPIRVData> stages; stages.push_back(stage);
        ComputeKernel kernel;
        kernel.code = stage.spirv;
        kernel.push_size = push_size;
        kernel.shader = gpu().shader_create_from_spirv(stages, "host-compute");
        if (!kernel.shader.is_valid()) return SCOUNDRILL_RD_DEVICE_ERROR;
        kernel.pipeline = gpu().compute_pipeline_create(kernel.shader);
        if (!kernel.pipeline.is_valid()) { gpu().free_rid(kernel.shader); return SCOUNDRILL_RD_DEVICE_ERROR; }
        const Handle handle = next_handle++;
        kernels.insert(handle, kernel);
        const Result result = bind_compute(handle, bindings, count, out);
        if (result != SCOUNDRILL_RD_OK) {
            gpu().free_rid(kernel.pipeline); gpu().free_rid(kernel.shader);
            kernels.erase(handle);
        }
        return result;
    }
    Result rebind_compute(Handle prototype, const scoundrill_compute_binding *bindings, uint32_t count, Handle *out) {
        if (!out) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        *out = 0;
        const auto *program = programs.getptr(prototype);
        if (!program) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        return bind_compute(program->kernel, bindings, count, out);
    }
    Result bind_compute(Handle kernel_handle, const scoundrill_compute_binding *bindings, uint32_t count, Handle *out) {
        auto *kernel = kernels.getptr(kernel_handle);
        if (!compute_arguments(bindings, count) || !validate_compute(kernel->code, bindings, count, kernel->push_size))
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        ComputeProgram program;
        program.kernel = kernel_handle;
        program.shader = kernel->shader;
        program.pipeline = kernel->pipeline;
        program.push_size = kernel->push_size;
        Vector<RD::Uniform> uniforms;
        for (uint32_t i = 0; i < count; ++i) {
            const auto &binding = bindings[i];
            RD::Uniform uniform;
            uniform.binding = binding.binding;
            uniform.uniform_type = binding.kind == SCOUNDRILL_BIND_STORAGE_BUFFER ? RD::UNIFORM_TYPE_STORAGE_BUFFER :
                binding.kind == SCOUNDRILL_BIND_STORAGE_IMAGE ? RD::UNIFORM_TYPE_IMAGE : RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
            RID sampler;
            if (binding.kind == SCOUNDRILL_BIND_SAMPLED_LINEAR || binding.kind == SCOUNDRILL_BIND_SAMPLED_NEAREST) {
                RD::SamplerState state;
                if (binding.kind == SCOUNDRILL_BIND_SAMPLED_LINEAR) state.min_filter = state.mag_filter = RD::SAMPLER_FILTER_LINEAR;
                sampler = gpu().sampler_create(state);
                if (!sampler.is_valid()) {
                    for (RID previous : program.samplers) gpu().free_rid(previous);
                    return SCOUNDRILL_RD_DEVICE_ERROR;
                }
                program.samplers.push_back(sampler);
            }
            for (uint32_t j = 0; j < binding.count; ++j) {
                const Handle handle = binding.resources[j];
                if (sampler.is_valid()) uniform.append_id(sampler);
                uniform.append_id(binding.kind == SCOUNDRILL_BIND_STORAGE_BUFFER ? buffers.getptr(handle)->id : textures.getptr(handle)->backing);
                program.dependencies.push_back(handle);
            }
            uniforms.push_back(uniform);
        }
        program.uniforms = gpu().uniform_set_create(uniforms, program.shader, 0);
        if (!program.uniforms.is_valid()) {
            for (RID sampler : program.samplers) gpu().free_rid(sampler);
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        for (Handle handle : program.dependencies) {
            if (auto *buffer = buffers.getptr(handle)) ++buffer->users;
            else ++textures.getptr(handle)->users;
        }
        ++kernel->users;
        *out = next_handle++;
        programs.insert(*out, program);
        return SCOUNDRILL_RD_OK;
    }
    Result dispatch(Handle id, const void *push, uint32_t push_size, uint32_t x, uint32_t y, uint32_t z) {
        const ComputeProgram *program = programs.getptr(id);
        if (!program || push_size != program->push_size || (push_size && !push) || !x || !y || !z ||
                x > gpu().limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X) ||
                y > gpu().limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y) ||
                z > gpu().limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z)) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        const auto list = gpu().compute_list_begin();
        gpu().compute_list_bind_compute_pipeline(list, program->pipeline);
        gpu().compute_list_bind_uniform_set(list, program->uniforms, 0);
        if (push_size) gpu().compute_list_set_push_constant(list, push, push_size);
        gpu().compute_list_dispatch(list, x, y, z);
        gpu().compute_list_end();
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
            uint32_t index_count, Handle *out, const scoundrill_mesh_deformation *deformation = nullptr) {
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
        if (deformation && (!shaded || (!deformation->joint_count && !deformation->morph_count) ||
                bool(deformation->skin) != bool(deformation->joint_count) ||
                bool(deformation->morphs) != bool(deformation->morph_count) ||
                deformation->joint_count > 65536 ||
                deformation->morph_count > max_bytes / vertex_bytes / count)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (!finite_position(vertices[i].position) ||
                    !std::isfinite(vertices[i].u) || !std::isfinite(vertices[i].v)) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
            if (shaded && !valid_vertex_frame(normals[i], tangents[i])) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
        }
        for (uint32_t i = 0; i < index_count; ++i) {
            if (indices[i] >= count) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
        }

        Mesh mesh;
        mesh.shaded = shaded;
        if (mesh.positions.resize(count) != OK) return SCOUNDRILL_RD_DEVICE_ERROR;
        PackedVector3Array positions;
        PackedVector2Array uv;
        PackedVector3Array normal_data;
        PackedFloat32Array tangent_data;
        PackedInt32Array index_data;
        if (positions.resize(count) != OK || uv.resize(count) != OK ||
                index_data.resize(index_count) != OK ||
                (shaded && (normal_data.resize(count) != OK || tangent_data.resize(size_t(count) * 4) != OK))) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        auto *cached_positions = mesh.positions.ptrw();
        auto *position_out = positions.ptrw();
        auto *uv_out = uv.ptrw();
        auto *normal_out = normal_data.ptrw();
        auto *tangent_out = tangent_data.ptrw();
        auto *index_out = index_data.ptrw();
        for (uint32_t i = 0; i < count; ++i) {
            const auto &vertex = vertices[i];
            cached_positions[i] = vertex.position;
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
        if (arrays.resize(RSE::ARRAY_MAX) != OK) return SCOUNDRILL_RD_DEVICE_ERROR;
        arrays[RSE::ARRAY_VERTEX] = positions;
        arrays[RSE::ARRAY_TEX_UV] = uv;
        arrays[RSE::ARRAY_INDEX] = index_data;
        if (shaded) {
            arrays[RSE::ARRAY_NORMAL] = normal_data;
            arrays[RSE::ARRAY_TANGENT] = tangent_data;
        }
        Array shapes;
        if (deformation) {
            const Result skin_result = pack_skin(*deformation, count, arrays);
            if (skin_result != SCOUNDRILL_RD_OK) return skin_result;
            const Result morph_result = pack_morphs(*deformation, count, shapes);
            if (morph_result != SCOUNDRILL_RD_OK) return morph_result;
            mesh.joint_count = deformation->joint_count;
            mesh.morph_count = deformation->morph_count;
        }
        RenderingServerTypes::SurfaceData surface;
        if (RS::pack_surface_from_arrays(&surface, RSE::PRIMITIVE_TRIANGLES, arrays,
                shapes, Dictionary(), RSE::ARRAY_FLAG_USE_DYNAMIC_UPDATE) != OK) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        mesh.id = view.add_mesh(surface, mesh.morph_count);
        auto *storage = RendererRD::MeshStorage::get_singleton();
        if (storage->mesh_get_surface_count(mesh.id) != 1 || !storage->mesh_surface_buffers_valid(mesh.id, 0)) {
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
        const bool whole_mesh = first == 0 && count == mesh->positions.size();
        if (mesh->repair == MeshRepair::shaded ||
                (mesh->repair == MeshRepair::positions && !whole_mesh)) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        const uint32_t bytes = count * sizeof(*positions);
        auto *storage = RendererRD::MeshStorage::get_singleton();
        if (storage->mesh_surface_update_vertex_region_checked(mesh->id, 0,
                first * sizeof(*positions), reinterpret_cast<const uint8_t *>(positions), bytes) != OK) {
            return fail_mesh_upload(*mesh, MeshRepair::positions);
        }
        finish_mesh_repair(*mesh);
        std::memcpy(mesh->positions.ptrw() + first, positions, bytes);
        RSG::mesh_storage->mesh_set_custom_aabb(mesh->id, bounds(mesh->positions));
        return SCOUNDRILL_RD_OK;
    }

    Result update_shaded_mesh(Handle id, uint32_t first, const scoundrill_position *positions,
            const scoundrill_position *normals, const scoundrill_tangent *tangents, uint32_t count) {
        Mesh *mesh;
        {
            ScoundrillTraceScope trace("mesh_validate", first, count);
            mesh = meshes.getptr(id);
            if (!mesh || !mesh->shaded || mesh->joint_count || mesh->morph_count ||
                    !positions || !normals || !tangents || !count || first >= mesh->positions.size() ||
                    count > mesh->positions.size() - first) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
            for (uint32_t i = 0; i < count; ++i) {
                if (!finite_position(positions[i]) || !valid_vertex_frame(normals[i], tangents[i])) {
                    return SCOUNDRILL_RD_INVALID_ARGUMENT;
                }
            }
        }

        const bool whole_mesh = first == 0 && count == mesh->positions.size();
        if (mesh->repair != MeshRepair::none && !whole_mesh) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }

        static_assert(sizeof(scoundrill_position) == 12);
        constexpr uint32_t frame_stride = 4 * sizeof(uint16_t);
        const uint32_t position_bytes = count * sizeof(scoundrill_position);
        const uint32_t frame_bytes = count * frame_stride;
        PackedByteArray packed;
        {
            ScoundrillTraceScope trace("mesh_allocate_packed", position_bytes + frame_bytes, 1);
            if (packed.resize(position_bytes + frame_bytes) != OK) {
                return SCOUNDRILL_RD_DEVICE_ERROR;
            }
        }
        {
            ScoundrillTraceScope trace("mesh_pack", position_bytes + frame_bytes, count);
            uint8_t *out = packed.ptrw();
            std::memcpy(out, positions, position_bytes);
            uint8_t *shading = out + position_bytes;
            for (uint32_t i = 0; i < count; ++i) {
                pack_shading(shading + i * frame_stride, normals[i], tangents[i]);
            }
        }
        // Position bytes are contiguous, followed by one pair of packed
        // octahedral directions per vertex. UVs, skin data and indices live
        // elsewhere and never enter this path.
        {
            ScoundrillTraceScope trace("mesh_submit_region", position_bytes + frame_bytes, first);
            auto *storage = RendererRD::MeshStorage::get_singleton();
            const uint8_t *data = packed.ptr();
            const Error positions_result = storage->mesh_surface_update_vertex_region_checked(mesh->id, 0,
                first * sizeof(scoundrill_position), data, position_bytes + (whole_mesh ? frame_bytes : 0));
            if (positions_result != OK) {
                return fail_mesh_upload(*mesh, MeshRepair::shaded);
            }
            if (!whole_mesh && storage->mesh_surface_update_vertex_region_checked(mesh->id, 0,
                    mesh->positions.size() * sizeof(scoundrill_position) + first * frame_stride,
                    data + position_bytes, frame_bytes) != OK) {
                return fail_mesh_upload(*mesh, MeshRepair::shaded);
            }
        }
        finish_mesh_repair(*mesh);
        {
            ScoundrillTraceScope trace("mesh_cache_positions", position_bytes, 0);
            std::memcpy(mesh->positions.ptrw() + first, positions, position_bytes);
        }
        AABB updated_bounds;
        {
            ScoundrillTraceScope trace("mesh_bounds", mesh->positions.size(), 0);
            updated_bounds = bounds(mesh->positions);
        }
        {
            ScoundrillTraceScope trace("mesh_bounds_notify", mesh->users, 0);
            RSG::mesh_storage->mesh_set_custom_aabb(mesh->id, updated_bounds);
        }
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
        RID skeleton;
        if (mesh->joint_count) {
            skeleton = view.add_skeleton(id, mesh->joint_count);
            for (uint32_t i = 0; i < mesh->joint_count; ++i) {
                RSG::mesh_storage->skeleton_bone_set_transform(skeleton, i, Transform3D());
            }
        }
        ++mesh->users;
        ++material->users;
        *out = next_handle++;
        instances.insert(*out, Instance{id, skeleton, mesh_id, material_id});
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
        if (!instance || !valid_bounds(minimum, extent)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        view.set_instance_bounds(instance->id, AABB(vector(minimum), vector(extent)));
        return SCOUNDRILL_RD_OK;
    }

    Result set_deformation(Handle id, const scoundrill_transform *joints, uint32_t joint_count,
            const float *weights, uint32_t morph_count, scoundrill_position minimum, scoundrill_position extent) {
        const Instance *instance = instances.getptr(id);
        if (!instance || !valid_bounds(minimum, extent) || (joint_count && !joints) ||
                (morph_count && !weights)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const Mesh &mesh = *meshes.getptr(instance->mesh);
        if (joint_count != mesh.joint_count || morph_count != mesh.morph_count ||
                (!joint_count && !morph_count)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        for (uint32_t i = 0; i < joint_count; ++i) {
            if (!finite_pose(joints[i])) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
        }
        for (uint32_t i = 0; i < morph_count; ++i) {
            if (!std::isfinite(weights[i])) {
                return SCOUNDRILL_RD_INVALID_ARGUMENT;
            }
        }

        for (uint32_t i = 0; i < joint_count; ++i) {
            RSG::mesh_storage->skeleton_bone_set_transform(instance->skeleton, i, to_pose(joints[i]));
        }
        for (uint32_t i = 0; i < morph_count; ++i) {
            view.set_morph_weight(instance->id, i, weights[i]);
        }
        view.set_instance_bounds(instance->id, AABB(vector(minimum), vector(extent)));
        return SCOUNDRILL_RD_OK;
    }

    Result read_deformed(Handle id, scoundrill_deformed_vertex *vertices, size_t capacity) {
        const Instance *instance = instances.getptr(id);
        if (!instance || !vertices) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const Mesh &mesh = *meshes.getptr(instance->mesh);
        const size_t count = mesh.positions.size();
        if ((!mesh.joint_count && !mesh.morph_count) || capacity < count) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const RID buffer = view.deformed_vertex_buffer(instance->id);
        if (!has_frame || !buffer.is_valid()) {
            return SCOUNDRILL_RD_BUSY;
        }
        const PackedByteArray bytes = gpu().buffer_get_data(buffer);
        const size_t position_bytes = count * sizeof(scoundrill_position);
        if (size_t(bytes.size()) < position_bytes + count * 8) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        for (size_t i = 0; i < count; ++i) {
            std::memcpy(&vertices[i].position, bytes.ptr() + i * sizeof(scoundrill_position), sizeof(scoundrill_position));
            const uint8_t *frame = bytes.ptr() + position_bytes + i * 8;
            vertices[i].normal = abi_vector(Vector3::octahedron_decode(unpack_octahedron(frame)));
            auto &t = vertices[i].tangent;
            t.direction = abi_vector(Vector3::octahedron_tangent_decode(unpack_octahedron(frame + 4), &t.handedness));
        }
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

    Result panorama(const float *rgb, uint32_t width, uint32_t height, size_t count) {
        if (!rgb || !valid_texture_size(width, height) || width != 2 * height ||
                count != size_t(width) * height * 3) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        for (size_t i = 0; i < count; ++i) if (!std::isfinite(rgb[i]) || rgb[i] < 0) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        view.set_panorama(rgb, width, height);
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
        const RID light = view.add_light(directional, settings->kind == SCOUNDRILL_LIGHT_AREA);
        apply_light(light, *settings);
        const RID instance = view.add_instance(light, to_pose(settings->pose));
        *out = next_handle++;
        lights.insert(*out, Light{light, instance, settings->kind});
        return SCOUNDRILL_RD_OK;
    }

    Result area_size(Handle id, float width, float height) {
        const Light *l = lights.getptr(id);
        if (!l || l->kind != SCOUNDRILL_LIGHT_AREA || !std::isfinite(width) || width <= 0 ||
                !std::isfinite(height) || height <= 0) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        RSG::light_storage->light_area_set_size(l->light, Vector2(width, height));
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
        if (const ComputeProgram *program = programs.getptr(id)) {
            // RenderingDevice defers driver resource deletion until its frame
            // fences permit it; editing must not queue-idle to retire bindings.
            gpu().free_rid(program->uniforms);
            for (RID sampler : program->samplers) gpu().free_rid(sampler);
            auto *kernel = kernels.getptr(program->kernel);
            if (--kernel->users == 0) {
                gpu().free_rid(kernel->pipeline); gpu().free_rid(kernel->shader);
                kernels.erase(program->kernel);
            }
            for (Handle dependency : program->dependencies) {
                if (auto *buffer = buffers.getptr(dependency)) --buffer->users;
                else --textures.getptr(dependency)->users;
            }
            programs.erase(id);
        } else if (const StorageBuffer *buffer = buffers.getptr(id)) {
            if (buffer->users) return SCOUNDRILL_RD_BUSY;
            gpu().free_rid(buffer->id);
            buffers.erase(id);
        } else if (const Instance *instance = instances.getptr(id)) {
            view.remove_instance(instance->id);
            if (instance->skeleton.is_valid()) {
                view.remove_skeleton(instance->skeleton);
            }
            --meshes.getptr(instance->mesh)->users;
            --materials.getptr(instance->material)->users;
            instances.erase(id);
        } else if (Mesh *mesh = meshes.getptr(id)) {
            if (mesh->users) {
                return SCOUNDRILL_RD_BUSY;
            }
            flush_updates();
            view.remove_mesh(mesh->id);
            finish_mesh_repair(*mesh);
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
            if (!texture->compute_storage) flush_updates();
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
        const scoundrill_transform pose{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, position};
        return camera_pose(size, near_clip, far_clip, &pose);
    }

    Result camera_pose(float size, float near_clip, float far_clip, const scoundrill_transform *pose, bool perspective = false) {
        if (!std::isfinite(size) || size <= 0 || !std::isfinite(near_clip) || near_clip <= 0 ||
                !std::isfinite(far_clip) || far_clip <= near_clip || !pose || !finite_pose(*pose)) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        if (perspective) {
            if (size >= 179) return SCOUNDRILL_RD_INVALID_ARGUMENT;
            view.set_perspective(size, near_clip, far_clip, to_pose(*pose));
        } else view.set_camera(size, near_clip, far_clip, to_pose(*pose));
        return SCOUNDRILL_RD_OK;
    }

    Result set_samples(uint32_t samples) {
        switch (samples) {
            case 1: view.set_samples(RSE::VIEWPORT_MSAA_DISABLED); break;
            case 2: view.set_samples(RSE::VIEWPORT_MSAA_2X); break;
            case 4: view.set_samples(RSE::VIEWPORT_MSAA_4X); break;
            case 8: view.set_samples(RSE::VIEWPORT_MSAA_8X); break;
            default: return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        has_frame = false;
        return SCOUNDRILL_RD_OK;
    }
    Result enable_linear() {
        if (has_frame) return SCOUNDRILL_RD_BUSY;
        if (handoff_probe.is_valid()) {
            gpu().free_rid(handoff_probe);
            handoff_probe = RID();
        }
        view.enable_linear_output();
        linear_output = true;
        return SCOUNDRILL_RD_OK;
    }

    Result copy_linear(Handle id) {
        const Texture *dst = textures.getptr(id);
        const auto size = view.dimensions();
        if (!linear_output || !has_frame || !dst || dst->pixel_bytes != 8 ||
                dst->width != uint32_t(size.x) || dst->height != uint32_t(size.y)) return SCOUNDRILL_RD_INVALID_ARGUMENT;
        return gpu().texture_copy(view.frame_texture(), dst->backing, Vector3(), Vector3(),
            Vector3(size.x, size.y, 1), 0, 0, 0, 0) == OK ? SCOUNDRILL_RD_OK : SCOUNDRILL_RD_DEVICE_ERROR;
    }

    bool linear_output = false;
    Result acquire_frame(scoundrill_vulkan_frame *out) {
        if (!out) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        *out = {};
        if (!has_frame || borrowed()) {
            return SCOUNDRILL_RD_BUSY;
        }
        const RID frame = view.frame_texture();
        if (!frame.is_valid()) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        if (!handoff_probe.is_valid()) {
            RD::TextureFormat format;
            format.format = gpu().texture_get_format(frame).format;
            format.width = format.height = 1;
            // RenderingDevice creates a view even for this copy destination.
            format.usage_bits = RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
            handoff_probe = gpu().texture_create(format, RD::TextureView());
            if (!handoff_probe.is_valid()) {
                return SCOUNDRILL_RD_DEVICE_ERROR;
            }
        }
        // The graph synchronizes the render target and leaves its sole subresource
        // in transfer-source layout. The consumer may now copy on the same queue.
        if (gpu().texture_copy(frame, handoff_probe, Vector3(), Vector3(), Vector3(1, 1, 1),
                0, 0, 0, 0) != OK) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        flush_updates();
        const Vector2i size = view.dimensions();
        *out = {
            gpu().get_driver_resource(RD::DRIVER_RESOURCE_VULKAN_INSTANCE),
            gpu().get_driver_resource(RD::DRIVER_RESOURCE_VULKAN_PHYSICAL_DEVICE),
            gpu().get_driver_resource(RD::DRIVER_RESOURCE_VULKAN_DEVICE),
            gpu().get_driver_resource(RD::DRIVER_RESOURCE_VULKAN_QUEUE),
            gpu().get_driver_resource(RD::DRIVER_RESOURCE_VULKAN_IMAGE, frame),
            uint32_t(gpu().get_driver_resource(RD::DRIVER_RESOURCE_QUEUE_FAMILY)),
            uint32_t(gpu().get_driver_resource(RD::DRIVER_RESOURCE_VULKAN_IMAGE_NATIVE_TEXTURE_FORMAT, frame)),
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, uint32_t(size.x), uint32_t(size.y),
        };
        leased_queue = reinterpret_cast<VkQueue>(out->queue);
        return SCOUNDRILL_RD_OK;
    }

    Result release_frame() {
        if (!borrowed()) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        const VkResult result = vkQueueWaitIdle(leased_queue);
        leased_queue = VK_NULL_HANDLE;
        return result == VK_SUCCESS ? SCOUNDRILL_RD_OK : SCOUNDRILL_RD_DEVICE_ERROR;
    }

    bool borrowed() const { return leased_queue != VK_NULL_HANDLE; }

    Result render(double delta, scoundrill_frame_stats *stats) {
        if (!std::isfinite(delta) || delta < 0) {
            return SCOUNDRILL_RD_INVALID_ARGUMENT;
        }
        if (invalid_meshes != 0) {
            return SCOUNDRILL_RD_DEVICE_ERROR;
        }
        view.frame(delta, linear_output ? Color(0, 0, 0, 0) : Color(0.02, 0.06, 0.13), stats != nullptr);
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
    HashMap<Handle, StorageBuffer> buffers;
    HashMap<Handle, ComputeProgram> programs;
    HashMap<Handle, ComputeKernel> kernels;
    HashMap<Handle, Material> materials;
    HashMap<Handle, Mesh> meshes;
    HashMap<Handle, Instance> instances;
    HashMap<Handle, Light> lights;
    LocalVector<RID> staging_textures;
    RID handoff_probe;
    VkQueue leased_queue = VK_NULL_HANDLE;
    bool has_frame = false;
    uint32_t invalid_meshes = 0;
    uint64_t patch_bytes = 0;

    Result fail_mesh_upload(Mesh &mesh, MeshRepair repair) {
        if (mesh.repair == MeshRepair::none) ++invalid_meshes;
        mesh.repair = repair;
        has_frame = false;
        return SCOUNDRILL_RD_DEVICE_ERROR;
    }

    void finish_mesh_repair(Mesh &mesh) {
        if (mesh.repair == MeshRepair::none) return;
        mesh.repair = MeshRepair::none;
        --invalid_meshes;
    }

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
Result edit(scoundrill_rd *device, const Action &action, bool allow_borrowed = false) {
    Result status;
    const auto lock = [&] {
        ScoundrillTraceScope trace("renderer_owner_lock");
        return lock_device(device, status);
    }();
    if (status != SCOUNDRILL_RD_OK) {
        return status;
    }
    if (!editing_scene) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    return editing_scene->borrowed() && !allow_borrowed ? SCOUNDRILL_RD_BUSY : action(*editing_scene);
}

} // namespace

bool editing_scene_active() {
    return editing_scene != nullptr;
}

bool editing_frame_borrowed() {
    return editing_scene && editing_scene->borrowed();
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
    ScoundrillTraceScope trace("scene_render_cpu");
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

Result scoundrill_rd_mesh_update_shaded(scoundrill_rd *device, Handle mesh, uint32_t first,
        const scoundrill_position *positions, const scoundrill_position *normals,
        const scoundrill_tangent *tangents, uint32_t count) {
    ScoundrillTraceScope trace("mesh_update_shaded", first, count);
    return edit(device, [&](EditingScene &scene) { return scene.update_shaded_mesh(mesh, first, positions, normals, tangents, count); });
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

Result scoundrill_rd_mesh_create_deformable(scoundrill_rd *device, const scoundrill_vertex *vertices,
        const scoundrill_position *normals, const scoundrill_tangent *tangents, uint32_t vertex_count,
        const uint32_t *indices, uint32_t index_count, const scoundrill_mesh_deformation *deformation, Handle *out) {
    if (!deformation) {
        return SCOUNDRILL_RD_INVALID_ARGUMENT;
    }
    return edit(device, [&](EditingScene &scene) {
        return scene.create_mesh(vertices, normals, tangents, vertex_count, indices, index_count, out, deformation);
    });
}

Result scoundrill_rd_instance_set_deformation(scoundrill_rd *device, Handle instance,
        const scoundrill_transform *joints, uint32_t joint_count, const float *weights,
        uint32_t morph_count, scoundrill_position minimum, scoundrill_position extent) {
    return edit(device, [&](EditingScene &scene) {
        return scene.set_deformation(instance, joints, joint_count, weights, morph_count, minimum, extent);
    });
}

Result scoundrill_rd_instance_read_deformed(scoundrill_rd *device, Handle instance,
        scoundrill_deformed_vertex *vertices, size_t capacity) {
    return edit(device, [&](EditingScene &scene) { return scene.read_deformed(instance, vertices, capacity); });
}

Result scoundrill_rd_scene_camera_ortho_pose(scoundrill_rd *device, float size, float near_clip,
        float far_clip, const scoundrill_transform *pose) {
    return edit(device, [&](EditingScene &scene) { return scene.camera_pose(size, near_clip, far_clip, pose); });
}

Result scoundrill_rd_scene_acquire_vulkan_frame(scoundrill_rd *device, scoundrill_vulkan_frame *out) {
    return edit(device, [&](EditingScene &scene) { return scene.acquire_frame(out); }, true);
}

Result scoundrill_rd_scene_release_vulkan_frame(scoundrill_rd *device) {
    return edit(device, [](EditingScene &scene) { return scene.release_frame(); }, true);
}

Result scoundrill_rd_storage_texture_create(scoundrill_rd *device, uint32_t w, uint32_t h,
        scoundrill_texture_format format, const uint8_t *data, size_t stride, size_t length, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.storage_texture(w, h, format, data, stride, length, out); });
}
Result scoundrill_rd_texture_read(scoundrill_rd *device, Handle texture, uint8_t *data, size_t capacity) {
    ScoundrillTraceScope trace("texture_read_cpu", capacity);
    return edit(device, [&](EditingScene &scene) { return scene.texture_read(texture, data, capacity); });
}
Result scoundrill_rd_storage_buffer_create(scoundrill_rd *device, const uint8_t *data, uint32_t length, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.storage_buffer(data, length, out); });
}
Result scoundrill_rd_storage_buffer_update(scoundrill_rd *device, Handle buffer, uint32_t offset, const uint8_t *data, uint32_t length) {
    return edit(device, [&](EditingScene &scene) { return scene.buffer_update(buffer, offset, data, length); });
}
Result scoundrill_rd_compute_create(scoundrill_rd *device, const char *source, size_t length,
        const scoundrill_compute_binding *bindings, uint32_t count, uint32_t push_size, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.compute_create(source, length, bindings, count, push_size, out); });
}
Result scoundrill_rd_compute_dispatch(scoundrill_rd *device, Handle program, const void *push,
        uint32_t push_size, uint32_t x, uint32_t y, uint32_t z) {
    ScoundrillTraceScope trace("compute_dispatch");
    return edit(device, [&](EditingScene &scene) { return scene.dispatch(program, push, push_size, x, y, z); });
}

Result scoundrill_rd_compute_rebind(scoundrill_rd *device, Handle prototype,
        const scoundrill_compute_binding *bindings, uint32_t count, Handle *out) {
    return edit(device, [&](EditingScene &scene) { return scene.rebind_compute(prototype, bindings, count, out); });
}


Result scoundrill_rd_scene_camera_perspective_pose(scoundrill_rd *device, float fov, float near_clip,
        float far_clip, const scoundrill_transform *pose) {
    return edit(device, [&](EditingScene &scene) { return scene.camera_pose(fov, near_clip, far_clip, pose, true); });
}
Result scoundrill_rd_scene_enable_linear_output(scoundrill_rd *device) {
    return edit(device, [](EditingScene &scene) { return scene.enable_linear(); });
}
Result scoundrill_rd_scene_copy_linear_output(scoundrill_rd *device, Handle destination) {
    ScoundrillTraceScope trace("linear_frame_copy");
    return edit(device, [&](EditingScene &scene) { return scene.copy_linear(destination); });
}
Result scoundrill_rd_light_set_area_size(scoundrill_rd *device, Handle light, float width, float height) {
    return edit(device, [&](EditingScene &scene) { return scene.area_size(light, width, height); });
}

Result scoundrill_rd_scene_set_panorama(scoundrill_rd *device, const float *rgb, uint32_t width, uint32_t height, size_t count) {
    return edit(device, [&](EditingScene &scene) { return scene.panorama(rgb, width, height, count); });
}

Result scoundrill_rd_scene_set_msaa(scoundrill_rd *device, uint32_t samples) {
    return edit(device, [&](EditingScene &scene) { return scene.set_samples(samples); });
}
