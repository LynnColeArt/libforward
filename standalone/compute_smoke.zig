// SPDX-License-Identifier: MIT
//! Hardware test of generic persistent compute resources; synthetic data only.
const std = @import("std");
const c = @cImport({
    @cInclude("scoundrill_rd.h");
    @cInclude("time.h");
});
const shader =
    \\#version 450
    \\layout(local_size_x=16,local_size_y=16) in;
    \\layout(set=0,binding=0) uniform sampler2D inputs[2];
    \\layout(set=0,binding=1,rgba8) uniform writeonly image2D output_image;
    \\layout(set=0,binding=2,std430) readonly buffer Params { vec4 settings; };
    \\layout(push_constant,std430) uniform Push { uvec4 area; };
    \\void main() {
    \\ ivec2 p=ivec2(gl_GlobalInvocationID.xy+area.zw);
    \\ if(any(greaterThanEqual(p,ivec2(area.xy)))) return;
    \\ vec4 a=textureLod(inputs[0],vec2(.5),0), b=textureLod(inputs[1],vec2(.5),0);
    \\ imageStore(output_image,p,mix(a,b,settings.y>0.5 ? 1-settings.x : settings.x));
    \\}
;
fn expect(status: c.scoundrill_rd_result, wanted: c.scoundrill_rd_result) !void {
    if (status != wanted) {
        std.debug.print("status {d}, expected {d}\n", .{ status, wanted });
        return error.WrongStatus;
    }
}
fn ok(status: c.scoundrill_rd_result) !void {
    try expect(status, c.SCOUNDRILL_RD_OK);
}
fn pixel(bytes: []const u8, width: usize, x: usize, y: usize, wanted: [4]u8) !void {
    const actual = bytes[(y * width + x) * 4 ..][0..4];
    for (actual, wanted) |a, b| if (@abs(@as(i32, a) - @as(i32, b)) > 1) {
        std.debug.print("pixel {d},{d}: {any}, expected {any}\n", .{ x, y, actual, wanted });
        return error.WrongPixel;
    };
}
pub fn main() !void {
    var device: ?*c.scoundrill_rd = null;
    try ok(c.scoundrill_rd_create(&device));
    defer {
        _ = c.scoundrill_rd_destroy(device);
        _ = c.scoundrill_rd_shutdown();
    }
    var adapter: c.scoundrill_rd_adapter = undefined;
    try ok(c.scoundrill_rd_get_adapter(device, &adapter));
    if (adapter.hardware == 0) return error.HardwareRequired;
    try ok(c.scoundrill_rd_scene_open(device, 64, 64));
    var red: c.scoundrill_resource = 0;
    var blue: c.scoundrill_resource = 0;
    const rgba_red = [4]u8{ 255, 0, 0, 255 };
    const rgba_blue = [4]u8{ 0, 0, 255, 255 };
    try ok(c.scoundrill_rd_texture_create(device, 1, 1, &rgba_red, 4, 4, &red));
    try ok(c.scoundrill_rd_texture_create(device, 1, 1, &rgba_blue, 4, 4, &blue));
    const size = 2048;
    var output: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_storage_texture_create(device, size, size, c.SCOUNDRILL_TEXTURE_RGBA8, null, 0, 0, &output));
    var settings = [4]f32{ 0.25, 0, 0, 0 };
    var buffer: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_storage_buffer_create(device, @ptrCast(&settings), 16, &buffer));
    const inputs = [2]c.scoundrill_resource{ red, blue };
    var bindings = [3]c.scoundrill_compute_binding{
        .{ .binding = 0, .kind = c.SCOUNDRILL_BIND_SAMPLED_NEAREST, .resources = &inputs, .count = 2 },
        .{ .binding = 1, .kind = c.SCOUNDRILL_BIND_STORAGE_IMAGE, .resources = &output, .count = 1 },
        .{ .binding = 2, .kind = c.SCOUNDRILL_BIND_STORAGE_BUFFER, .resources = &buffer, .count = 1 },
    };
    var program: c.scoundrill_resource = 0;
    try expect(c.scoundrill_rd_compute_create(device, shader, shader.len, &bindings, 3, 0, &program), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    if (program != 0) return error.FailedCreationLeakedHandle;
    try ok(c.scoundrill_rd_compute_create(device, shader, shader.len, &bindings, 3, 16, &program));
    try expect(c.scoundrill_rd_resource_destroy(device, red), c.SCOUNDRILL_RD_BUSY);
    try expect(c.scoundrill_rd_resource_destroy(device, buffer), c.SCOUNDRILL_RD_BUSY);
    try expect(c.scoundrill_rd_storage_buffer_update(device, buffer, 1, @ptrCast(&settings), 16), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    var push = [4]u32{ size, size, 0, 0 };
    try expect(c.scoundrill_rd_compute_dispatch(device, program, &push, 16, 0, 1, 1), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok(c.scoundrill_rd_compute_dispatch(device, program, &push, 16, size / 16, size / 16, 1));
    const bytes = try std.heap.page_allocator.alloc(u8, size * size * 4);
    defer std.heap.page_allocator.free(bytes);
    try expect(c.scoundrill_rd_texture_read(device, output, bytes.ptr, 1), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok(c.scoundrill_rd_texture_read(device, output, bytes.ptr, bytes.len));
    try pixel(bytes, size, 0, 0, .{ 191, 0, 64, 255 });
    try pixel(bytes, size, size - 1, size - 1, .{ 191, 0, 64, 255 });
    // Parameter-only edits retain textures and program; no source re-upload.
    settings[0] = 0.75;
    try ok(c.scoundrill_rd_storage_buffer_update(device, buffer, 0, @ptrCast(&settings), 16));
    push[2] = 32;
    push[3] = 48;
    try ok(c.scoundrill_rd_compute_dispatch(device, program, &push, 16, 1, 1, 1));
    try ok(c.scoundrill_rd_texture_read(device, output, bytes.ptr, bytes.len));
    try pixel(bytes, size, 32, 48, .{ 64, 0, 191, 255 });
    try pixel(bytes, size, 47, 63, .{ 64, 0, 191, 255 });
    try pixel(bytes, size, 31, 48, .{ 191, 0, 64, 255 });
    try pixel(bytes, size, 48, 48, .{ 191, 0, 64, 255 });
    // Reordering resource bindings must reuse compiled code and retain it when
    // the original program is retired. Retire queued bindings before a fence.
    const reversed = [2]c.scoundrill_resource{ blue, red };
    var changed_bindings = bindings;
    changed_bindings[0].resources = &reversed;
    var rebound: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_compute_rebind(device, program, &changed_bindings, 3, &rebound));
    push[2] = 0;
    push[3] = 0;
    try ok(c.scoundrill_rd_compute_dispatch(device, rebound, &push, 16, size / 16, size / 16, 1));
    try ok(c.scoundrill_rd_resource_destroy(device, program));
    try ok(c.scoundrill_rd_compute_rebind(device, rebound, &bindings, 3, &program));
    try ok(c.scoundrill_rd_resource_destroy(device, rebound));
    try ok(c.scoundrill_rd_texture_read(device, output, bytes.ptr, bytes.len));
    try pixel(bytes, size, 32, 48, .{ 191, 0, 64, 255 });
    // Consume the storage result directly as a scene material before explicit
    // framebuffer capture. No material texture download/re-upload is involved.
    var material: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_material_create_unlit(device, output, &material));
    const vertices = [4]c.scoundrill_vertex{
        .{ .position = .{ .x = -1, .y = -1, .z = 0 }, .u = 0, .v = 1 }, .{ .position = .{ .x = -1, .y = 1, .z = 0 }, .u = 0, .v = 0 },
        .{ .position = .{ .x = 1, .y = 1, .z = 0 }, .u = 1, .v = 0 },   .{ .position = .{ .x = 1, .y = -1, .z = 0 }, .u = 1, .v = 1 },
    };
    const indices = [6]u32{ 0, 1, 2, 0, 2, 3 };
    var mesh: c.scoundrill_resource = 0;
    var instance: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_mesh_create(device, &vertices, 4, &indices, 6, &mesh));
    try ok(c.scoundrill_rd_instance_create(device, mesh, material, .{ .x = 0, .y = 0, .z = 0 }, &instance));
    try ok(c.scoundrill_rd_scene_camera_ortho(device, 3, 0.1, 10, .{ .x = 0, .y = 0, .z = 3 }));
    var frame: [64 * 64 * 4]u8 = undefined;
    push[2] = 0;
    push[3] = 0;
    settings[1] = 1;
    try ok(c.scoundrill_rd_storage_buffer_update(device, buffer, 0, @ptrCast(&settings), 16));
    try ok(c.scoundrill_rd_compute_dispatch(device, program, &push, 16, size / 16, size / 16, 1));
    try ok(c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    try ok(c.scoundrill_rd_scene_read_rgba8(device, &frame, frame.len));
    try pixel(&frame, 64, 32, 32, .{ 191, 0, 64, 255 });
    var thread_status: c.scoundrill_rd_result = c.SCOUNDRILL_RD_OK;
    const ForeignThread = struct {
        fn run(d: ?*c.scoundrill_rd, b: c.scoundrill_resource, status: *c.scoundrill_rd_result) void {
            const data = [4]u32{ 0, 0, 0, 0 };
            status.* = c.scoundrill_rd_storage_buffer_update(d, b, 0, @ptrCast(&data), 16);
        }
    };
    const foreign = try std.Thread.spawn(.{}, ForeignThread.run, .{ device, buffer, &thread_status });
    foreign.join();
    try expect(thread_status, c.SCOUNDRILL_RD_WRONG_THREAD);
    // Repeated warm parameter/dispatch/render work. Explicit readback only at
    // the batch boundary; report wall time, not an inferred GPU/input latency.
    try ok(c.scoundrill_rd_scene_resize(device, 1920, 1080));
    for (0..6) |_| try ok(c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    var begin: c.timespec = undefined;
    var end: c.timespec = undefined;
    _ = c.clock_gettime(c.CLOCK_MONOTONIC, &begin);
    for (0..100) |i| {
        settings[1] = @floatFromInt(i % 2);
        try ok(c.scoundrill_rd_storage_buffer_update(device, buffer, 0, @ptrCast(&settings), 16));
        try ok(c.scoundrill_rd_compute_dispatch(device, program, &push, 16, size / 16, size / 16, 1));
        var stats: c.scoundrill_frame_stats = undefined;
        try ok(c.scoundrill_rd_scene_render(device, 1.0 / 60.0, &stats));
        if (stats.texture_patch_bytes != 0) return error.UnexpectedTextureUpload;
    }
    try ok(c.scoundrill_rd_texture_read(device, output, bytes.ptr, bytes.len));
    _ = c.clock_gettime(c.CLOCK_MONOTONIC, &end);
    const elapsed = (end.tv_sec - begin.tv_sec) * 1_000_000_000 + end.tv_nsec - begin.tv_nsec;
    std.debug.print("100 warm 2048x2048 dispatches + 1920x1080 scene frames: {d} ns wall including final texture readback; 1600 parameter bytes, zero source texture patches\n", .{elapsed});
    _ = c.clock_gettime(c.CLOCK_MONOTONIC, &begin);
    for (0..100) |i| {
        changed_bindings[0].resources = if (i % 2 == 0) &inputs else &reversed;
        var transient: c.scoundrill_resource = 0;
        try ok(c.scoundrill_rd_compute_rebind(device, program, &changed_bindings, 3, &transient));
        try ok(c.scoundrill_rd_compute_dispatch(device, transient, &push, 16, size / 16, size / 16, 1));
        try ok(c.scoundrill_rd_resource_destroy(device, transient));
        try ok(c.scoundrill_rd_scene_render(device, 1.0 / 60.0, null));
    }
    try ok(c.scoundrill_rd_texture_read(device, output, bytes.ptr, bytes.len));
    _ = c.clock_gettime(c.CLOCK_MONOTONIC, &end);
    const rebound_elapsed = (end.tv_sec - begin.tv_sec) * 1_000_000_000 + end.tv_nsec - begin.tv_nsec;
    std.debug.print("100 warm rebind/dispatch/retire + 1920x1080 scene frames: {d} ns wall including final texture readback; shared pipeline, zero source uploads\n", .{rebound_elapsed});
    // Float storage formats and mismatch rejection are part of the contract.
    var float_image: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_storage_texture_create(device, 4, 4, c.SCOUNDRILL_TEXTURE_RGBA32F, null, 0, 0, &float_image));
    bindings[1].resources = &float_image;
    var rejected: c.scoundrill_resource = 0;
    try expect(c.scoundrill_rd_compute_create(device, shader, shader.len, &bindings, 3, 16, &rejected), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    const float_shader =
        \\#version 450
        \\layout(local_size_x=4,local_size_y=4) in;
        \\layout(set=0,binding=0,rgba32f) uniform writeonly image2D a;
        \\layout(set=0,binding=1,r32f) uniform writeonly image2D b;
        \\void main(){ ivec2 p=ivec2(gl_GlobalInvocationID.xy); imageStore(a,p,vec4(2,-.25,.125,1)); imageStore(b,p,vec4(.03125)); }
    ;
    var scalar: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_storage_texture_create(device, 4, 4, c.SCOUNDRILL_TEXTURE_R32F, null, 0, 0, &scalar));
    const float_bindings = [2]c.scoundrill_compute_binding{
        .{ .binding = 0, .kind = c.SCOUNDRILL_BIND_STORAGE_IMAGE, .resources = &float_image, .count = 1 },
        .{ .binding = 1, .kind = c.SCOUNDRILL_BIND_STORAGE_IMAGE, .resources = &scalar, .count = 1 },
    };
    var float_program: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_compute_create(device, float_shader, float_shader.len, &float_bindings, 2, 0, &float_program));
    try ok(c.scoundrill_rd_compute_dispatch(device, float_program, null, 0, 1, 1, 1));
    var floats: [16][4]f32 = undefined;
    var scalars: [16]f32 = undefined;
    try ok(c.scoundrill_rd_texture_read(device, float_image, @ptrCast(&floats), @sizeOf(@TypeOf(floats))));
    try ok(c.scoundrill_rd_texture_read(device, scalar, @ptrCast(&scalars), @sizeOf(@TypeOf(scalars))));
    for (floats, scalars) |rgba, value| {
        if (!std.mem.eql(f32, &rgba, &.{ 2, -0.25, 0.125, 1 }) or value != 0.03125) return error.FloatStorageMismatch;
    }
    // A queued dispatch keeps its driver resources alive even after public
    // bindings/storage handles retire. Keep another binding set for close tests.
    var replacement_scalar: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_storage_texture_create(device, 4, 4, c.SCOUNDRILL_TEXTURE_R32F, null, 0, 0, &replacement_scalar));
    var replacement_bindings = float_bindings;
    replacement_bindings[1].resources = &replacement_scalar;
    var retained_float: c.scoundrill_resource = 0;
    try ok(c.scoundrill_rd_compute_rebind(device, float_program, &replacement_bindings, 2, &retained_float));
    try ok(c.scoundrill_rd_compute_dispatch(device, float_program, null, 0, 1, 1, 1));
    try ok(c.scoundrill_rd_resource_destroy(device, float_program));
    try ok(c.scoundrill_rd_resource_destroy(device, scalar));
    try ok(c.scoundrill_rd_texture_read(device, float_image, @ptrCast(&floats), @sizeOf(@TypeOf(floats))));
    for (floats) |rgba| if (!std.mem.eql(f32, &rgba, &.{ 2, -0.25, 0.125, 1 })) return error.RetirementCorruptedDispatch;
    float_program = retained_float;
    // Leave replacement float resources/program live for scene-close cleanup.
    try ok(c.scoundrill_rd_resource_destroy(device, program));
    try ok(c.scoundrill_rd_resource_destroy(device, buffer));
    try ok(c.scoundrill_rd_resource_destroy(device, red));
    try ok(c.scoundrill_rd_resource_destroy(device, blue));
    try expect(c.scoundrill_rd_resource_destroy(device, output), c.SCOUNDRILL_RD_BUSY);
    try ok(c.scoundrill_rd_resource_destroy(device, instance));
    try ok(c.scoundrill_rd_resource_destroy(device, mesh));
    try ok(c.scoundrill_rd_resource_destroy(device, material));
    try ok(c.scoundrill_rd_resource_destroy(device, output));
    try ok(c.scoundrill_rd_scene_close(device));
    try ok(c.scoundrill_rd_scene_open(device, 64, 64));
    try expect(c.scoundrill_rd_compute_dispatch(device, float_program, null, 0, 1, 1, 1), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try expect(c.scoundrill_rd_resource_destroy(device, float_image), c.SCOUNDRILL_RD_INVALID_ARGUMENT);
    try ok(c.scoundrill_rd_scene_close(device));
    std.debug.print("PASS hardware persistent compute: texture arrays, parameter updates, bounded dispatch, material consumption, explicit readback and lifetimes\n", .{});
}
