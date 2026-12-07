const std = @import("std");
const c = @cImport({
    @cInclude("vulkan_consumer.h");
});

const origin = c.scoundrill_position{ .x = 0, .y = 0, .z = 0 };
const identity = c.scoundrill_transform{
    .x_axis = .{ .x = 1, .y = 0, .z = 0 },
    .y_axis = .{ .x = 0, .y = 1, .z = 0 },
    .z_axis = .{ .x = 0, .y = 0, .z = 1 },
    .origin = origin,
};
const width = 320;
const height = 240;

fn expect(label: []const u8, actual: c.scoundrill_rd_result, expected: c.scoundrill_rd_result) !void {
    if (actual != expected) {
        std.debug.print("{s} returned {d}, expected {d}\n", .{ label, actual, expected });
        return error.RendererError;
    }
}

fn ok(label: []const u8, status: c.scoundrill_rd_result) !void {
    try expect(label, status, c.SCOUNDRILL_RD_OK);
}

fn xyz(x: f32, y: f32, z: f32) c.scoundrill_position {
    return .{ .x = x, .y = y, .z = z };
}

fn directionDot(a: c.scoundrill_position, b: c.scoundrill_position) f32 {
    return (a.x * b.x + a.y * b.y + a.z * b.z) / @sqrt(b.x * b.x + b.y * b.y + b.z * b.z);
}

fn unpackedWeight(weight: f32) f32 {
    return @trunc(weight * 65535) / 65535;
}

fn mixPosition(a: c.scoundrill_position, b: c.scoundrill_position, w0: f32, w1: f32) c.scoundrill_position {
    return xyz(w0 * a.x + w1 * b.x, w0 * a.y + w1 * b.y, w0 * a.z + w1 * b.z);
}

fn positionError(a: c.scoundrill_position, b: c.scoundrill_position) f32 {
    return @max(@abs(a.x - b.x), @abs(a.y - b.y), @abs(a.z - b.z));
}

pub fn main() !void {
    var device: ?*c.scoundrill_rd = null;
    defer _ = c.scoundrill_rd_shutdown();
    try ok("create device", c.scoundrill_rd_create(&device));
    defer if (device != null) {
        _ = c.scoundrill_rd_destroy(device);
    };
    var adapter: c.scoundrill_rd_adapter = undefined;
    try ok("adapter", c.scoundrill_rd_get_adapter(device, &adapter));
    if (adapter.hardware == 0) return error.ExpectedHardware;
    try ok("open scene", c.scoundrill_rd_scene_open(device, width, height));

    var empty: c.scoundrill_vulkan_frame = undefined;
    try expect("acquire before any render", c.scoundrill_rd_scene_acquire_vulkan_frame(device, &empty), c.SCOUNDRILL_RD_BUSY);
    const red = [_]u8{ 228, 22, 15, 255 };
    var texture: c.scoundrill_resource = 0;
    var material: c.scoundrill_resource = 0;
    try ok("texture", c.scoundrill_rd_texture_create(device, 1, 1, &red, 4, 4, &texture));
    try ok("material", c.scoundrill_rd_material_create_unlit(device, texture, &material));

    const vertices = [_]c.scoundrill_vertex{
        .{ .position = xyz(-0.5, -0.5, 0), .u = 0, .v = 1 },
        .{ .position = xyz(-0.5, 0.5, 0), .u = 0, .v = 0 },
        .{ .position = xyz(0.5, 0.5, 0), .u = 1, .v = 0 },
        .{ .position = xyz(0.5, -0.5, 0), .u = 1, .v = 1 },
    };
    const indices = [_]u32{ 0, 1, 2, 0, 2, 3 };
    const normals: [4]c.scoundrill_position = @splat(xyz(0.6, 0, 0.8));
    const morph_normals: [4]c.scoundrill_position = @splat(xyz(0, 0.6, 0.8));
    var tangents: [4]c.scoundrill_tangent = @splat(.{ .direction = xyz(0, 1, 0), .handedness = 1 });
    tangents[3].handedness = -1;
    var morph_tangents: [4]c.scoundrill_tangent = @splat(.{ .direction = xyz(0.8, 0.48, -0.36), .handedness = 1 });
    morph_tangents[3].handedness = -1;
    const joint1 = [_]f32{ 0, 0, 0.6, 1 };
    var skin: [4]c.scoundrill_skin4 = undefined;
    var target: [4]c.scoundrill_position = undefined;
    for (vertices, joint1, 0..) |v, bone_weight, i| {
        skin[i] = .{ .joints = .{ 0, 1, 0, 0 }, .weights = .{ 1 - bone_weight, bone_weight, 0, 0 } };
        target[i] = xyz(v.position.x + 0.2, v.position.y, 0.1);
    }
    const shape = c.scoundrill_morph_target{ .positions = &target, .normals = &morph_normals, .tangents = &morph_tangents };
    var mesh: c.scoundrill_resource = 0;
    try ok("deformable mesh", c.scoundrill_rd_mesh_create_deformable(
        device,
        &vertices,
        &normals,
        &tangents,
        vertices.len,
        &indices,
        indices.len,
        &.{ .skin = &skin, .joint_count = 2, .morph_count = 1, .morphs = &shape },
        &mesh,
    ));
    var instance: c.scoundrill_resource = 0;
    try ok("instance", c.scoundrill_rd_instance_create(device, mesh, material, origin, &instance));
    const bones = [_]c.scoundrill_transform{
        identity,
        .{ .x_axis = xyz(0, 1, 0), .y_axis = xyz(-1, 0, 0), .z_axis = xyz(0, 0, 1), .origin = xyz(0.5, -0.25, 0.1) },
    };
    const shape_weight: f32 = 0.5;
    try expect("reject wrong joint count", c.scoundrill_rd_instance_set_deformation(
        device,
        instance,
        &bones,
        1,
        &shape_weight,
        1,
        xyz(-2, -2, -1),
        xyz(4, 4, 2),
    ), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok("morph plus joint transforms", c.scoundrill_rd_instance_set_deformation(
        device,
        instance,
        &bones,
        bones.len,
        &shape_weight,
        1,
        xyz(-2, -2, -1),
        xyz(4, 4, 2),
    ));
    try ok("first render", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    var actual: [4]c.scoundrill_deformed_vertex = undefined;
    try ok("read GPU vertex buffer", c.scoundrill_rd_instance_read_deformed(device, instance, &actual, actual.len));
    var max_position_error: f32 = 0;
    var max_packed_error: f32 = 0;
    for (vertices, actual, joint1, tangents) |v, gpu, w1, tangent| {
        // The normalized morph moves the bind position before the weighted joint transform.
        const morphed = xyz(v.position.x + 0.1, v.position.y, 0.05);
        const transformed = xyz(-morphed.y + 0.5, morphed.x - 0.25, morphed.z + 0.1);
        const w0 = 1 - w1;
        const ideal = mixPosition(morphed, transformed, w0, w1);
        const packed_position = mixPosition(morphed, transformed, unpackedWeight(w0), unpackedWeight(w1));
        max_position_error = @max(max_position_error, positionError(ideal, gpu.position));
        max_packed_error = @max(max_packed_error, positionError(packed_position, gpu.position));
        const normal = mixPosition(xyz(0.3, 0.3, 0.8), xyz(-0.3, 0.3, 0.8), w0, w1);
        const tangent_dir = mixPosition(xyz(0.4, 0.74, -0.18), xyz(-0.74, 0.4, -0.18), w0, w1);
        if (directionDot(gpu.normal, normal) < 0.9999) return error.WrongSkinnedNormal;
        if (directionDot(gpu.tangent.direction, tangent_dir) < 0.9999 or
            gpu.tangent.handedness != tangent.handedness) return error.WrongSkinnedTangent;
    }
    if (max_position_error > 0.00005 or max_packed_error > 0.000001) return error.WrongSkinnedPosition;

    const alloc = std.heap.page_allocator;
    const reference = try alloc.alloc(u8, width * height * 4);
    defer alloc.free(reference);
    const copied = try alloc.alloc(u8, reference.len);
    defer alloc.free(copied);
    try ok("reference pixels", c.scoundrill_rd_scene_read_rgba8(device, reference.ptr, reference.len));
    var drawn = false;
    for (0..(reference.len / 4)) |i| {
        if (reference[i * 4] > 180) {
            drawn = true;
            break;
        }
    }
    if (!drawn) return error.EmptyConsumerFixture;

    // Render once more to exercise the producer's transfer-source transition.
    try ok("producer frame", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    var frame: c.scoundrill_vulkan_frame = undefined;
    try ok("borrow native frame", c.scoundrill_rd_scene_acquire_vulkan_frame(device, &frame));
    var borrowed = true;
    defer if (borrowed) {
        _ = c.scoundrill_rd_scene_release_vulkan_frame(device);
    };
    try expect("render during lease", c.scoundrill_rd_scene_render(device, 0, null), c.SCOUNDRILL_RD_BUSY);
    try expect("resize during lease", c.scoundrill_rd_scene_resize(device, 640, 360), c.SCOUNDRILL_RD_BUSY);
    try expect("destroy during lease", c.scoundrill_rd_destroy(device), c.SCOUNDRILL_RD_BUSY);
    if (frame.width != width or frame.height != height or c.copy_viewport_image(&frame, copied.ptr, copied.len) != 0) {
        return error.GpuCopyFailed;
    }
    const released = c.scoundrill_rd_scene_release_vulkan_frame(device);
    borrowed = false;
    try ok("release native frame", released);
    for (0..(reference.len / 4)) |i| {
        if (!std.mem.eql(u8, reference[i * 4 ..][0..3], copied[i * 4 ..][0..3])) {
            return error.GpuCopyChangedPixels;
        }
    }
    try ok("resize after release", c.scoundrill_rd_scene_resize(device, 640, 360));
    try ok("render after lease", c.scoundrill_rd_scene_render(device, 0, null));
    try ok("destroy posed instance", c.scoundrill_rd_resource_destroy(device, instance));
    try ok("destroy device", c.scoundrill_rd_destroy(device));
    device = null;
    std.debug.print("{s}: deformation error {d:.8} m ideal, {d:.8} m packed. Same-device consumer matched {d} RGB pixels.\n", .{
        std.mem.sliceTo(&adapter.name, 0), max_position_error, max_packed_error, width * height,
    });
}
