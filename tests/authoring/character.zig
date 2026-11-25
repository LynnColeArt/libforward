const std = @import("std");
pub const c = @cImport({
    @cInclude("vulkan_consumer.h");
    @cInclude("xcb_viewport.h");
});

const Vec = @Vector(3, f32);
const Device = ?*c.scoundrill_rd;
const Handle = c.scoundrill_resource;
const width = 1280;
const height = 720;
const patch_size = 32;
pub const step = 1.0 / 60.0;
const Fixture = struct {
    vertices: u32,
    joints: u32,
    head_joint: usize,
    head_pivot: [3]f32,
    min: [3]f32,
    max: [3]f32,
    front: f32,
    primitives: []const struct {
        indices: u32,
        size: [2]u32,
        alpha_cutoff: ?f32,
    },
    patch: [3]u32,
};

const alpha_shader =
    \\shader_type spatial;
    \\render_mode unshaded;
    \\uniform sampler2D base_color : source_color, filter_nearest;
    \\uniform float alpha_cutoff;
    \\void fragment() {
    \\    vec4 color = texture(base_color, UV);
    \\    ALBEDO = color.rgb;
    \\    ALPHA = color.a;
    \\    ALPHA_SCISSOR_THRESHOLD = alpha_cutoff;
    \\}
;

pub fn check(label: []const u8, result: c.scoundrill_rd_result) !void {
    if (result != c.SCOUNDRILL_RD_OK) {
        std.debug.print("{s} returned {d}\n", .{ label, result });
        return error.RendererError;
    }
}

fn xyz(v: Vec) c.scoundrill_position {
    return .{ .x = v[0], .y = v[1], .z = v[2] };
}

fn yaw(angle: f32, pivot: Vec) c.scoundrill_transform {
    const x: Vec = .{ @cos(angle), 0, -@sin(angle) };
    const z: Vec = .{ @sin(angle), 0, @cos(angle) };
    const y: Vec = .{ 0, 1, 0 };
    const rotated = x * @as(Vec, @splat(pivot[0])) + y * @as(Vec, @splat(pivot[1])) + z * @as(Vec, @splat(pivot[2]));
    return .{ .x_axis = xyz(x), .y_axis = xyz(y), .z_axis = xyz(z), .origin = xyz(pivot - rotated) };
}

fn readFile(init: std.process.Init, dir: []const u8, leaf: []const u8, limit: usize) ![]const u8 {
    const path = try std.fs.path.join(init.arena.allocator(), &.{ dir, leaf });
    return std.Io.Dir.cwd().readFileAlloc(init.io, path, init.gpa, .limited(limit));
}

fn readRecords(comptime T: type, alloc: std.mem.Allocator, stream: *[]const u8, count: usize) ![]const T {
    const size = try std.math.mul(usize, @sizeOf(T), count);
    if (stream.len < size) return error.TruncatedFixture;
    const records = try alloc.alloc(T, count);
    @memcpy(std.mem.sliceAsBytes(records), stream.*[0..size]);
    stream.* = stream.*[size..];
    return records;
}

const Scene = struct {
    textures: []Handle,
    instances: []Handle,
    triangles: u64,
};

pub fn loadScene(init: std.process.Init, dir: []const u8, fixture: Fixture, device: Device) !Scene {
    const alloc = init.arena.allocator();
    const vertex_bytes = try readFile(init, dir, "vertices.bin", 32 * 1024 * 1024);
    defer init.gpa.free(vertex_bytes);
    var stream = vertex_bytes;
    const count = fixture.vertices;
    const vertices = try readRecords(c.scoundrill_vertex, alloc, &stream, count);
    const normals = try readRecords(c.scoundrill_position, alloc, &stream, count);
    const tangents = try readRecords(c.scoundrill_tangent, alloc, &stream, count);
    const influences = try readRecords(c.scoundrill_skin4, alloc, &stream, count);
    const target = c.scoundrill_morph_target{
        .positions = (try readRecords(c.scoundrill_position, alloc, &stream, count)).ptr,
        .normals = (try readRecords(c.scoundrill_position, alloc, &stream, count)).ptr,
        .tangents = (try readRecords(c.scoundrill_tangent, alloc, &stream, count)).ptr,
    };
    if (stream.len != 0) return error.ExtraVertexBytes;
    const deformation = c.scoundrill_mesh_deformation{
        .skin = influences.ptr,
        .joint_count = fixture.joints,
        .morph_count = 1,
        .morphs = &target,
    };

    const textures = try alloc.alloc(Handle, fixture.primitives.len);
    const instances = try alloc.alloc(Handle, fixture.primitives.len);
    var triangles: u64 = 0;
    for (fixture.primitives, textures, instances, 0..) |primitive, *texture, *instance, i| {
        const index_name = try std.fmt.allocPrint(alloc, "indices-{d}.bin", .{i});
        const index_bytes = try readFile(init, dir, index_name, 16 * 1024 * 1024);
        defer init.gpa.free(index_bytes);
        var index_stream = index_bytes;
        const indices = try readRecords(u32, alloc, &index_stream, primitive.indices);
        if (index_stream.len != 0) return error.ExtraIndexBytes;
        triangles += indices.len / 3;

        const texture_name = try std.fmt.allocPrint(alloc, "texture-{d}.rgba", .{i});
        const texture_bytes = try readFile(init, dir, texture_name, 64 * 1024 * 1024);
        defer init.gpa.free(texture_bytes);
        const texture_width, const texture_height = primitive.size;
        try check("upload character texture", c.scoundrill_rd_texture_create(
            device,
            texture_width,
            texture_height,
            texture_bytes.ptr,
            @as(usize, texture_width) * 4,
            texture_bytes.len,
            texture,
        ));
        var material: Handle = 0;
        if (primitive.alpha_cutoff) |cutoff| {
            try check("cutout material", c.scoundrill_rd_material_create_spatial(device, alpha_shader, alpha_shader.len, &material));
            try check("cutout texture", c.scoundrill_rd_material_set_texture(device, material, "base_color", texture.*));
            try check("cutout threshold", c.scoundrill_rd_material_set_float(device, material, "alpha_cutoff", cutoff));
        } else {
            try check("base color material", c.scoundrill_rd_material_create_unlit(device, texture.*, &material));
        }
        var mesh: Handle = 0;
        try check("upload deformable character mesh", c.scoundrill_rd_mesh_create_deformable(
            device,
            vertices.ptr,
            normals.ptr,
            tangents.ptr,
            count,
            indices.ptr,
            primitive.indices,
            &deformation,
            &mesh,
        ));
        try check("character surface instance", c.scoundrill_rd_instance_create(device, mesh, material, xyz(@splat(0)), instance));
    }
    return .{ .textures = textures, .instances = instances, .triangles = triangles };
}

pub fn pose(device: Device, fixture: Fixture, instances: []const Handle, bones: []c.scoundrill_transform, phase: f32) !void {
    const min: Vec = fixture.min;
    const max: Vec = fixture.max;
    const center = (min + max) * @as(Vec, @splat(0.5));
    const angle = (if (fixture.front < 0) @as(f32, std.math.pi) else @as(f32, 0)) + 0.34 * @sin(phase);
    var camera = yaw(angle, @splat(0));
    const offset: Vec = .{ 3 * camera.z_axis.x, 0, 3 * camera.z_axis.z };
    camera.origin = xyz(center + offset);
    try check("orbit character", c.scoundrill_rd_scene_camera_ortho_pose(device, 1.17 * (max[1] - min[1]), 0.05, 10, &camera));
    bones[fixture.head_joint] = yaw(0.16 * @sin(phase * 0.65), fixture.head_pivot);
    const jaw = 0.75 * @sin(phase * 0.5) * @sin(phase * 0.5);
    for (instances) |instance| {
        try check("pose character", c.scoundrill_rd_instance_set_deformation(
            device,
            instance,
            bones.ptr,
            fixture.joints,
            &jaw,
            1,
            xyz(min - @as(Vec, @splat(0.25))),
            xyz(max - min + @as(Vec, @splat(0.5))),
        ));
    }
}

fn changedRgb(before: []const u8, after: []const u8) usize {
    var changed: usize = 0;
    var i: usize = 0;
    while (i < before.len) : (i += 4) {
        changed += @intFromBool(!std.mem.eql(u8, before[i..][0..3], after[i..][0..3]));
    }
    return changed;
}

fn copyFrame(device: Device) !void {
    var frame: c.scoundrill_vulkan_frame = undefined;
    try check("borrow native character frame", c.scoundrill_rd_scene_acquire_vulkan_frame(device, &frame));
    const copied = c.copy_viewport_image(&frame, null, 0);
    try check("release native character frame", c.scoundrill_rd_scene_release_vulkan_frame(device));
    if (copied != 0 or frame.width != width or frame.height != height) return error.ViewportCopyFailed;
}

pub fn loadFixture(init: std.process.Init, dir: []const u8) !Fixture {
    const json = try readFile(init, dir, "fixture.json", 64 * 1024);
    defer init.gpa.free(json);
    const fixture = try std.json.parseFromSliceLeaky(Fixture, init.arena.allocator(), json, .{});
    if (fixture.head_joint >= fixture.joints or fixture.patch[0] >= fixture.primitives.len) return error.InvalidFixture;
    return fixture;
}

pub fn bindPose(alloc: std.mem.Allocator, fixture: Fixture) ![]c.scoundrill_transform {
    const bones = try alloc.alloc(c.scoundrill_transform, fixture.joints);
    @memset(bones, yaw(0, @splat(0)));
    return bones;
}

pub const paint_bytes = patch_size * patch_size * 4;

pub fn paint(device: Device, fixture: Fixture, scene: Scene, color: [4]u8) !void {
    const texture_index, const x, const y = fixture.patch;
    const pixels: [patch_size * patch_size][4]u8 = @splat(color);
    try check("paint character texture", c.scoundrill_rd_texture_patch(
        device,
        scene.textures[texture_index],
        x,
        y,
        patch_size,
        patch_size,
        std.mem.asBytes(&pixels),
        patch_size * 4,
        paint_bytes,
    ));
}

pub fn main(init: std.process.Init) !void {
    const alloc = init.arena.allocator();
    const args = try init.minimal.args.toSlice(alloc);
    if (args.len != 2) return error.ExpectedLocalFixtureDirectory;
    const fixture = try loadFixture(init, args[1]);

    var device: Device = null;
    defer _ = c.scoundrill_rd_shutdown();
    try check("create device", c.scoundrill_rd_create(&device));
    defer _ = c.scoundrill_rd_destroy(device);
    var adapter: c.scoundrill_rd_adapter = undefined;
    try check("adapter", c.scoundrill_rd_get_adapter(device, &adapter));
    if (adapter.hardware == 0) return error.ExpectedHardware;
    try check("open viewport", c.scoundrill_rd_scene_open(device, width, height));
    const scene = try loadScene(init, args[1], fixture, device);
    const bones = try bindPose(alloc, fixture);
    var stats: c.scoundrill_frame_stats = undefined;
    const before = try alloc.alloc(u8, width * height * 4);
    const after = try alloc.alloc(u8, before.len);
    try pose(device, fixture, scene.instances, bones, 0);
    try check("bind frame", c.scoundrill_rd_scene_render(device, step, null));
    try check("bind frame pixels", c.scoundrill_rd_scene_read_rgba8(device, before.ptr, before.len));

    var times: [24]u64 = undefined;
    for (&times, 1..) |*time, i| {
        // End front-on again with the jaw open and a nonzero head transform.
        const phase = std.math.pi * @as(f32, @floatFromInt(i)) / @as(f32, @floatFromInt(times.len));
        try pose(device, fixture, scene.instances, bones, phase);
        try check("posed frame", c.scoundrill_rd_scene_render(device, step, &stats));
        if (stats.gpu_time_ns == 0) return error.MissingGpuTimestamp;
        time.* = stats.gpu_time_ns;
    }
    try check("posed frame pixels", c.scoundrill_rd_scene_read_rgba8(device, after.ptr, after.len));
    if (changedRgb(before, after) == 0) return error.CharacterPoseUnchanged;
    @memcpy(before, after);

    try paint(device, fixture, scene, .{ 245, 35, 160, 255 });
    try check("painted frame", c.scoundrill_rd_scene_render(device, step, &stats));
    if (stats.texture_patch_bytes != paint_bytes) return error.UnexpectedTexturePatchBytes;
    try check("painted frame pixels", c.scoundrill_rd_scene_read_rgba8(device, after.ptr, after.len));
    const painted_pixels = changedRgb(before, after);
    if (painted_pixels == 0) return error.TexturePatchNotVisible;

    try check("render handoff frame", c.scoundrill_rd_scene_render(device, step, null));
    try copyFrame(device);

    std.mem.sort(u64, &times, {}, std.sort.asc(u64));
    const median_ms = @as(f64, @floatFromInt(times[11] + times[12])) / 2e6;
    std.debug.print(
        "{s}: {d} shared vertices, {d} triangles, {d} surfaces, {d} joints. {d}x{d} median GPU render {d:.3} ms over {d} frames. " ++
            "{d} staged paint bytes changed {d} RGB pixels. GPU-only consumer copy completed.\n",
        .{ std.mem.sliceTo(&adapter.name, 0), fixture.vertices, scene.triangles, scene.instances.len, fixture.joints, width, height, median_ms, times.len, stats.texture_patch_bytes, painted_pixels },
    );
}
