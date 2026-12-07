const std = @import("std");
const c = @cImport({
    @cInclude("scoundrill_rd.h");
});

const Device = ?*c.scoundrill_rd;
const Result = c.scoundrill_rd_result;
const Pixel = [4]u8;
const width = 320;
const height = 240;
const texture_size = 32;
const origin = c.scoundrill_position{ .x = 0, .y = 0, .z = 0 };

fn expect(operation: []const u8, result: Result, expected: Result) !void {
    if (result != expected) {
        std.debug.print("{s} returned {d}, expected {d}\n", .{ operation, result, expected });
        return error.UnexpectedStatus;
    }
}

fn ok(operation: []const u8, result: Result) !void {
    try expect(operation, result, c.SCOUNDRILL_RD_OK);
}

fn render(device: Device, output: []u8) !void {
    try ok("render", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    try ok("read frame", c.scoundrill_rd_scene_read_rgba8(device, output.ptr, output.len));
}

fn pixel(image: []const u8, stride: usize, x: usize, y: usize) Pixel {
    return image[(y * stride + x) * 4 ..][0..4].*;
}

fn equal(first: Pixel, second: Pixel) bool {
    return std.mem.eql(u8, &first, &second);
}

fn vertex(x: f32, y: f32, u: f32, v: f32) c.scoundrill_vertex {
    return .{ .position = .{ .x = x, .y = y, .z = 0 }, .u = u, .v = v };
}

fn measure(device: Device, w: u32, h: u32) !void {
    try ok("resize for measurement", c.scoundrill_rd_scene_resize(device, w, h));
    for (0..8) |_| try ok("warm up", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    var samples: [24]u64 = undefined;
    var stats: c.scoundrill_frame_stats = undefined;
    for (&samples) |*sample| {
        try ok("measure GPU frame", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, &stats));
        if (stats.gpu_time_ns == 0 or stats.texture_patch_bytes != 0) return error.InvalidFrameStats;
        sample.* = stats.gpu_time_ns;
    }
    std.mem.sort(u64, &samples, {}, std.sort.asc(u64));
    const median_ns = (samples[11] + samples[12]) / 2;
    std.debug.print("{d}x{d}: GPU median {d} ns, p95 {d} ns, texture {d} B, buffer {d} B\n", .{
        w, h, median_ns, samples[22], stats.texture_bytes, stats.buffer_bytes,
    });
}

pub fn main() !void {
    var device: Device = null;
    try ok("create device", c.scoundrill_rd_create(&device));
    errdefer {
        _ = c.scoundrill_rd_destroy(device);
        _ = c.scoundrill_rd_shutdown();
    }

    var adapter: c.scoundrill_rd_adapter = undefined;
    try ok("get adapter", c.scoundrill_rd_get_adapter(device, &adapter));
    if (adapter.hardware == 0) return error.ExpectedHardware;
    try ok("open scene", c.scoundrill_rd_scene_open(device, width, height));
    try expect("duplicate scene", c.scoundrill_rd_scene_open(device, width, height), c.SCOUNDRILL_RD_BUSY);
    try expect("zero viewport size", c.scoundrill_rd_scene_resize(device, 0, height), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok("set camera", c.scoundrill_rd_scene_camera_ortho(device, 3, 0.1, 10, .{ .x = 0, .y = 0, .z = 3 }));

    var base: [texture_size * texture_size]Pixel = @splat(.{ 230, 20, 27, 255 });
    const base_bytes = std.mem.sliceAsBytes(base[0..]);
    var texture: c.scoundrill_resource = 0;
    try ok("upload texture", c.scoundrill_rd_texture_create(
        device,
        texture_size,
        texture_size,
        base_bytes.ptr,
        texture_size * 4,
        base_bytes.len,
        &texture,
    ));
    var material: c.scoundrill_resource = 0;
    try ok("create material", c.scoundrill_rd_material_create_unlit(device, texture, &material));
    try expect("destroy a referenced texture", c.scoundrill_rd_resource_destroy(device, texture), c.SCOUNDRILL_RD_BUSY);

    const vertices = [_]c.scoundrill_vertex{
        vertex(-1, -1, 0, 1), vertex(-1, 1, 0, 0),
        vertex(1, 1, 1, 0),   vertex(1, -1, 1, 1),
    };
    const indices = [_]u32{ 0, 1, 2, 0, 2, 3 };
    var mesh: c.scoundrill_resource = 0;
    try ok("upload indexed mesh", c.scoundrill_rd_mesh_create(
        device,
        &vertices,
        vertices.len,
        &indices,
        indices.len,
        &mesh,
    ));
    var instance: c.scoundrill_resource = 0;
    try ok("create instance", c.scoundrill_rd_instance_create(device, mesh, material, origin, &instance));
    try expect("destroy a referenced mesh", c.scoundrill_rd_resource_destroy(device, mesh), c.SCOUNDRILL_RD_BUSY);
    try expect("destroy a referenced material", c.scoundrill_rd_resource_destroy(device, material), c.SCOUNDRILL_RD_BUSY);

    const alloc = std.heap.page_allocator;
    const baseline = try alloc.alloc(u8, width * height * 4);
    defer alloc.free(baseline);
    const edited = try alloc.alloc(u8, baseline.len);
    defer alloc.free(edited);
    try expect("read before first render", c.scoundrill_rd_scene_read_rgba8(device, baseline.ptr, baseline.len), c.SCOUNDRILL_RD_BUSY);
    try render(device, baseline);
    const red = pixel(baseline, width, width / 2, height / 2);
    const background = pixel(baseline, width, 2, 2);
    if (red[0] < 180 or red[2] > 60 or equal(red, background)) return error.UnexpectedBaseline;

    // Eight RGBA8 pixels per row, followed by two unused padding pixels.
    var patch: [8][10]Pixel = undefined;
    for (&patch) |*row| {
        row.* = @splat(.{ 3, 248, 3, 255 });
        for (row[0..8]) |*rgba| rgba.* = .{ 22, 51, 231, 255 };
    }
    const patch_bytes = std.mem.asBytes(&patch);
    try expect("reject out-of-bounds patch", c.scoundrill_rd_texture_patch(
        device,
        texture,
        31,
        12,
        8,
        8,
        patch_bytes.ptr,
        40,
        patch_bytes.len,
    ), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try expect("reject short patch", c.scoundrill_rd_texture_patch(
        device,
        texture,
        12,
        12,
        8,
        8,
        patch_bytes.ptr,
        40,
        311,
    ), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok("patch eight by eight texels", c.scoundrill_rd_texture_patch(
        device,
        texture,
        12,
        12,
        8,
        8,
        patch_bytes.ptr,
        40,
        patch_bytes.len,
    ));
    var patch_stats: c.scoundrill_frame_stats = undefined;
    try ok("render patched texture", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, &patch_stats));
    if (patch_stats.texture_patch_bytes != 8 * 8 * 4) return error.PatchUploadSize;
    try ok("read patched texture frame", c.scoundrill_rd_scene_read_rgba8(device, edited.ptr, edited.len));
    const blue = pixel(edited, width, width / 2, height / 2);
    if (blue[2] < 180 or blue[0] > 60) return error.PatchNotVisible;
    var changed: usize = 0;
    for (0..height) |y| {
        for (0..width) |x| {
            if (!equal(pixel(baseline, width, x, y), pixel(edited, width, x, y))) {
                // The centered quarter-width texture patch is well inside this envelope.
                if (x < width / 3 or x >= width * 2 / 3 or y < height / 3 or y >= height * 2 / 3) {
                    return error.PatchModifiedAnUnrelatedPixel;
                }
                changed += 1;
            }
        }
    }
    if (changed == 0 or !equal(pixel(edited, width, 2, 2), background)) return error.PatchNotLocalized;

    // Shift vertices outside the view, then return them with the same mesh handle.
    var positions: [vertices.len]c.scoundrill_position = undefined;
    for (vertices, &positions) |v, *p| {
        p.* = v.position;
        p.x += 8;
    }
    try expect("reject invalid mesh range", c.scoundrill_rd_mesh_update_positions(
        device,
        mesh,
        1,
        &positions,
        positions.len,
    ), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok("edit positions outside view", c.scoundrill_rd_mesh_update_positions(
        device,
        mesh,
        0,
        &positions,
        positions.len,
    ));
    try render(device, edited);
    if (!equal(pixel(edited, width, width / 2, height / 2), background)) return error.MeshStillVisible;
    for (vertices, &positions) |v, *p| p.* = v.position;
    try ok("edit positions into view", c.scoundrill_rd_mesh_update_positions(
        device,
        mesh,
        0,
        &positions,
        positions.len,
    ));
    try render(device, edited);
    if (!equal(pixel(edited, width, width / 2, height / 2), blue)) return error.MeshCullingBoundsWereStale;

    try ok("move instance out of view", c.scoundrill_rd_instance_set_position(device, instance, .{ .x = 8, .y = 0, .z = 0 }));
    try render(device, edited);
    if (!equal(pixel(edited, width, width / 2, height / 2), background)) return error.InstanceTransform;
    try ok("restore instance transform", c.scoundrill_rd_instance_set_position(device, instance, origin));

    const large_width = 1280;
    const large_height = 720;
    const large = try alloc.alloc(u8, large_width * large_height * 4);
    defer alloc.free(large);
    try ok("resize to 1280 by 720", c.scoundrill_rd_scene_resize(device, large_width, large_height));
    try expect("reject short resized readback", c.scoundrill_rd_scene_read_rgba8(device, edited.ptr, edited.len), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try expect("invalidate pre-resize frame", c.scoundrill_rd_scene_read_rgba8(device, large.ptr, large.len), c.SCOUNDRILL_RD_BUSY);
    try render(device, large);
    if (!equal(pixel(large, large_width, large_width / 2, large_height / 2), blue)) return error.ResizeLostScene;
    try ok("resize back", c.scoundrill_rd_scene_resize(device, width, height));
    try render(device, edited);
    if (!equal(pixel(edited, width, width / 2, height / 2), blue)) return error.ResizeBackLostScene;

    for (0..40) |iteration| {
        const color: Pixel = if (iteration % 2 == 0)
            .{ 230, 20, 27, 255 }
        else
            .{ 22, 51, 231, 255 };
        for (&patch) |*row| {
            for (row[0..8]) |*rgba| rgba.* = color;
        }
        var corner = vertices[2].position;
        corner.z = if (iteration % 2 == 0) 0.01 else 0.0;
        try ok("edit one vertex at a nonzero offset", c.scoundrill_rd_mesh_update_positions(
            device,
            mesh,
            2,
            &corner,
            1,
        ));
        try ok("queue texture patch", c.scoundrill_rd_texture_patch(
            device,
            texture,
            12,
            12,
            8,
            8,
            patch_bytes.ptr,
            40,
            patch_bytes.len,
        ));
        try ok("render edit burst", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, &patch_stats));
        if (patch_stats.texture_patch_bytes != 8 * 8 * 4) return error.PatchUploadSize;
    }
    try ok("read the final burst frame", c.scoundrill_rd_scene_read_rgba8(device, edited.ptr, edited.len));
    if (!equal(pixel(edited, width, width / 2, height / 2), blue)) return error.EditBurstLostScene;

    try measure(device, 640, 640);
    try measure(device, 1280, 720);
    try measure(device, 1920, 1080);

    try ok("release instance", c.scoundrill_rd_resource_destroy(device, instance));
    try ok("release mesh", c.scoundrill_rd_resource_destroy(device, mesh));
    try ok("release material", c.scoundrill_rd_resource_destroy(device, material));
    try ok("release texture", c.scoundrill_rd_resource_destroy(device, texture));
    try expect("reject stale texture", c.scoundrill_rd_resource_destroy(device, texture), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok("close scene", c.scoundrill_rd_scene_close(device));
    try ok("reopen scene", c.scoundrill_rd_scene_open(device, width, height));
    try expect("reject old scene handle", c.scoundrill_rd_resource_destroy(device, mesh), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    const camera: c.scoundrill_transform = .{ .x_axis = .{ .x = 1 }, .y_axis = .{ .y = 1 }, .z_axis = .{ .z = 1 }, .origin = .{ .z = 3 } };
    try expect("invalid field of view", c.scoundrill_rd_scene_camera_perspective_pose(device, 180, 0.1, 10, &camera), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok("perspective camera", c.scoundrill_rd_scene_camera_perspective_pose(device, 38, 0.1, 10, &camera));
    try expect("invalid sample count", c.scoundrill_rd_scene_set_msaa(device, 3), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok("multisampled HDR target", c.scoundrill_rd_scene_set_msaa(device, 4));
    try ok("linear target", c.scoundrill_rd_scene_enable_linear_output(device));
    const sky = [_]f32{ 1, 0.5, 2 } ** 8;
    try ok("panorama on a fresh scene", c.scoundrill_rd_scene_set_panorama(device, &sky, 4, 2, sky.len));
    var lamp: c.scoundrill_resource = 0;
    try ok("rectangular light", c.scoundrill_rd_light_create(device, &.{ .kind = c.SCOUNDRILL_LIGHT_AREA, .pose = camera, .color = .{ .r = 1, .g = 1, .b = 1, .a = 1 }, .energy = 1, .range = 10, .spot_angle_degrees = 45, .shadows = 0 }, &lamp));
    try ok("independent softbox dimensions", c.scoundrill_rd_light_set_area_size(device, lamp, 1, 2));
    var hdr: c.scoundrill_resource = 0;
    try ok("HDR destination", c.scoundrill_rd_storage_texture_create(device, width, height, c.SCOUNDRILL_TEXTURE_RGBA16F, null, 0, 0, &hdr));
    try ok("HDR frame", c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    try ok("GPU HDR copy", c.scoundrill_rd_scene_copy_linear_output(device, hdr));
    try ok("destroy device with an open scene", c.scoundrill_rd_destroy(device));
    device = null;
    try ok("shutdown", c.scoundrill_rd_shutdown());
    std.debug.print("Zig editing checks passed on {s}. Patch changed {d} pixels.\n", .{ std.mem.sliceTo(&adapter.name, 0), changed });
}
