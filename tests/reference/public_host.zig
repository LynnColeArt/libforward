const std = @import("std");
const c = @cImport({
    @cInclude("scoundrill_rd.h");
});

const Handle = c.scoundrill_resource;
const Device = ?*c.scoundrill_rd;
const Vector = [3]f32;
const Pose = [4]Vector;
const Color = [4]f32;

const Fixture = struct {
    version: u32,
    size: [2]u32,
    step: f64,
    baseline_frames: u32,
    shadow_atlas_size: u32,
    shadow_atlas_16_bits: bool,
    textures: []const struct { size: [2]u32, rgba: []const u8 },
    materials: []const struct {
        code: []const u8,
        textures: std.json.ArrayHashMap(usize),
        floats: std.json.ArrayHashMap(f32) = .{},
        colors: std.json.ArrayHashMap(Color) = .{},
    },
    meshes: []const struct {
        material: usize,
        positions: []const Vector,
        normals: []const Vector,
        tangents: []const f32,
        uv: []const [2]f32,
        indices: []const u32,
    },
    instances: []const struct { mesh: usize, pose: Pose },
    lights: []const struct {
        kind: enum { directional, spot },
        pose: Pose,
        color: Color,
        shadow: bool,
        energy: f32,
        range: f32 = 0,
        angle: f32 = 0,
    },
    environment: struct {
        background: Color,
        ambient: Color,
        ambient_energy: f32,
        exposure: f32,
        white: f32,
    },
    camera: struct { size: f32, near: f32, far: f32, pose: Pose },
    edit: struct {
        texture: usize,
        rect: [4]u32,
        color: [4]u8,
        mesh: usize,
        vertices: Vector,
        instance: usize,
        bounds: [2]Vector,
        pose: Pose,
        camera: Pose,
    },
};

fn check(label: []const u8, status: c.scoundrill_rd_result) !void {
    if (status != c.SCOUNDRILL_RD_OK) {
        std.debug.print("{s} returned {d}\n", .{ label, status });
        return error.RendererError;
    }
}

fn vector(value: Vector) c.scoundrill_position {
    return .{ .x = value[0], .y = value[1], .z = value[2] };
}

fn pose(value: Pose) c.scoundrill_transform {
    return .{
        .x_axis = vector(value[0]),
        .y_axis = vector(value[1]),
        .z_axis = vector(value[2]),
        .origin = vector(value[3]),
    };
}

fn color(value: Color) c.scoundrill_color {
    return .{ .r = value[0], .g = value[1], .b = value[2], .a = value[3] };
}

fn camera(device: Device, settings: @FieldType(Fixture, "camera"), transform: Pose) !void {
    if (!std.meta.eql(transform[0], Vector{ 1, 0, 0 }) or !std.meta.eql(transform[1], Vector{ 0, 1, 0 }) or
        !std.meta.eql(transform[2], Vector{ 0, 0, 1 })) return error.UnsupportedCameraBasis;
    try check("camera", c.scoundrill_rd_scene_camera_ortho(
        device,
        settings.size,
        settings.near,
        settings.far,
        vector(transform[3]),
    ));
}

fn buildScene(device: Device, fixture: Fixture, output: Output, alloc: std.mem.Allocator) !State {
    const textures = try alloc.alloc(Handle, fixture.textures.len);
    for (fixture.textures, textures) |texture, *handle| {
        const decoder = std.base64.standard.Decoder;
        const bytes = try alloc.alloc(u8, try decoder.calcSizeForSlice(texture.rgba));
        defer alloc.free(bytes);
        try decoder.decode(bytes, texture.rgba);
        try check("texture", c.scoundrill_rd_texture_create(
            device,
            texture.size[0],
            texture.size[1],
            bytes.ptr,
            @as(usize, texture.size[0]) * 4,
            bytes.len,
            handle,
        ));
    }
    const materials = try alloc.alloc(Handle, fixture.materials.len);
    for (fixture.materials, materials) |material, *handle| {
        try check("spatial shader", c.scoundrill_rd_material_create_spatial(device, material.code.ptr, material.code.len, handle));
        var bindings = material.textures.map.iterator();
        while (bindings.next()) |binding| {
            const name = try alloc.dupeZ(u8, binding.key_ptr.*);
            try check("material texture", c.scoundrill_rd_material_set_texture(
                device,
                handle.*,
                name.ptr,
                textures[binding.value_ptr.*],
            ));
        }
        var floats = material.floats.map.iterator();
        while (floats.next()) |binding| {
            const name = try alloc.dupeZ(u8, binding.key_ptr.*);
            try check("material float", c.scoundrill_rd_material_set_float(
                device,
                handle.*,
                name.ptr,
                binding.value_ptr.*,
            ));
        }
        var colors = material.colors.map.iterator();
        while (colors.next()) |binding| {
            const name = try alloc.dupeZ(u8, binding.key_ptr.*);
            try check("material color", c.scoundrill_rd_material_set_color(
                device,
                handle.*,
                name.ptr,
                color(binding.value_ptr.*),
            ));
        }
    }
    const meshes = try alloc.alloc(Handle, fixture.meshes.len);
    for (fixture.meshes, meshes) |mesh, *handle| {
        if (mesh.positions.len != mesh.uv.len or mesh.positions.len != mesh.normals.len or
            mesh.tangents.len != mesh.positions.len * 4) return error.InconsistentMesh;
        const geometry = try alloc.alloc(c.scoundrill_vertex, mesh.positions.len);
        const normals = try alloc.alloc(c.scoundrill_position, mesh.normals.len);
        const tangents = try alloc.alloc(c.scoundrill_tangent, mesh.positions.len);
        for (geometry, normals, tangents, mesh.positions, mesh.uv, mesh.normals, 0..) |*vertex, *normal, *tangent, position, uv, n, i| {
            vertex.* = .{ .position = vector(position), .u = uv[0], .v = uv[1] };
            normal.* = vector(n);
            const t = mesh.tangents[i * 4 ..][0..4];
            tangent.* = .{ .direction = .{ .x = t[0], .y = t[1], .z = t[2] }, .handedness = t[3] };
        }
        try check("shaded mesh", c.scoundrill_rd_mesh_create_shaded(
            device,
            geometry.ptr,
            normals.ptr,
            tangents.ptr,
            @intCast(geometry.len),
            mesh.indices.ptr,
            @intCast(mesh.indices.len),
            handle,
        ));
    }
    const instances = try alloc.alloc(Handle, fixture.instances.len);
    for (fixture.instances, instances) |info, *handle| {
        try check("instance", c.scoundrill_rd_instance_create(
            device,
            meshes[info.mesh],
            materials[fixture.meshes[info.mesh].material],
            vector(info.pose[3]),
            handle,
        ));
        const transform = pose(info.pose);
        try check("instance transform", c.scoundrill_rd_instance_set_transform(device, handle.*, &transform));
    }
    for (fixture.lights) |light| {
        const settings: c.scoundrill_light = .{
            .kind = switch (light.kind) {
                .directional => c.SCOUNDRILL_LIGHT_DIRECTIONAL,
                .spot => c.SCOUNDRILL_LIGHT_SPOT,
            },
            .pose = pose(light.pose),
            .color = color(light.color),
            .shadows = @intFromBool(light.shadow),
            .energy = light.energy,
            .range = light.range,
            .spot_angle_degrees = light.angle,
        };
        var handle: Handle = 0;
        var initially_dark = settings;
        initially_dark.energy = 0;
        try check("create light", c.scoundrill_rd_light_create(device, &initially_dark, &handle));
        try check("update light energy", c.scoundrill_rd_light_update(device, handle, &settings));
    }
    try check("environment", c.scoundrill_rd_scene_set_environment(device, &.{
        .background = color(fixture.environment.background),
        .ambient = color(fixture.environment.ambient),
        .ambient_energy = fixture.environment.ambient_energy,
        .exposure = fixture.environment.exposure,
        .white = fixture.environment.white,
    }));
    try check("shadow atlas", c.scoundrill_rd_scene_set_shadow_atlas(
        device,
        fixture.shadow_atlas_size,
        @intFromBool(fixture.shadow_atlas_16_bits),
    ));
    try camera(device, fixture.camera, fixture.camera.pose);

    for (0..fixture.baseline_frames) |_| try check("baseline frame", c.scoundrill_rd_scene_render(device, fixture.step, null));
    const pending = State{ .textures = textures, .materials = materials, .meshes = meshes, .instances = instances };
    try renderAndEdit(device, fixture, pending, output, alloc);
    return pending;
}

const State = struct { textures: []Handle, materials: []Handle, meshes: []Handle, instances: []Handle };
const Output = struct { io: std.Io, directory: []const u8 };

fn capture(device: Device, size: [2]u32, name: []const u8, output: Output, alloc: std.mem.Allocator) !void {
    const rgba = try alloc.alloc(u8, @as(usize, size[0]) * size[1] * 4);
    defer alloc.free(rgba);
    try check("read RGBA frame", c.scoundrill_rd_scene_read_rgba8(device, rgba.ptr, rgba.len));
    const path = try std.fs.path.join(alloc, &.{ output.directory, name });
    defer alloc.free(path);
    try std.Io.Dir.cwd().writeFile(output.io, .{ .sub_path = path, .data = rgba });
}

fn renderAndEdit(device: Device, fixture: Fixture, state: State, output: Output, alloc: std.mem.Allocator) !void {
    try capture(device, fixture.size, "baseline.rgba", output, alloc);
    const edit = fixture.edit;
    const texel_count = @as(usize, edit.rect[2]) * edit.rect[3];
    const patch = try alloc.alloc([4]u8, texel_count);
    defer alloc.free(patch);
    @memset(patch, edit.color);
    const bytes = std.mem.sliceAsBytes(patch);
    try check("texture patch", c.scoundrill_rd_texture_patch(
        device,
        state.textures[edit.texture],
        edit.rect[0],
        edit.rect[1],
        edit.rect[2],
        edit.rect[3],
        bytes.ptr,
        @as(usize, edit.rect[2]) * 4,
        bytes.len,
    ));
    const position = vector(edit.vertices);
    try check("vertex update", c.scoundrill_rd_mesh_update_positions(device, state.meshes[edit.mesh], 0, &position, 1));
    const instance = state.instances[edit.instance];
    try check("edited bounds", c.scoundrill_rd_instance_set_bounds(
        device,
        instance,
        vector(edit.bounds[0]),
        vector(edit.bounds[1]),
    ));
    const transform = pose(edit.pose);
    try check("edited transform", c.scoundrill_rd_instance_set_transform(device, instance, &transform));
    try camera(device, fixture.camera, edit.camera);
    var stats: c.scoundrill_frame_stats = undefined;
    try check("edited frame", c.scoundrill_rd_scene_render(device, fixture.step, &stats));
    if (stats.texture_patch_bytes != bytes.len) return error.UnexpectedPatchSize;
    try capture(device, fixture.size, "edited.rgba", output, alloc);
}

fn measure(device: Device, size: [2]u32, step: f64) !void {
    try check("resize", c.scoundrill_rd_scene_resize(device, size[0], size[1]));
    for (0..8) |_| try check("PBR warmup", c.scoundrill_rd_scene_render(device, step, null));
    var samples: [24]u64 = undefined;
    var stats: c.scoundrill_frame_stats = undefined;
    for (&samples) |*sample| {
        try check("measure PBR frame", c.scoundrill_rd_scene_render(device, step, &stats));
        if (stats.gpu_time_ns == 0 or stats.texture_patch_bytes != 0) return error.InvalidFrameStats;
        sample.* = stats.gpu_time_ns;
    }
    std.mem.sort(u64, &samples, {}, std.sort.asc(u64));
    std.debug.print("{d}x{d}: GPU median {d} ns, p95 {d} ns, texture {d} B, buffer {d} B\n", .{
        size[0],             size[1],            (samples[11] + samples[12]) / 2, samples[22],
        stats.texture_bytes, stats.buffer_bytes,
    });
}

fn verifyControls(device: Device, fixture: Fixture, state: State, alloc: std.mem.Allocator) !void {
    // Probe changes only after the fixture captures and timing runs.
    const receiver = state.materials[fixture.meshes[0].material];
    const bytes = @as(usize, fixture.size[0]) * fixture.size[1] * 4;
    const before = try alloc.alloc(u8, bytes);
    defer alloc.free(before);
    const after = try alloc.alloc(u8, bytes);
    defer alloc.free(after);
    try check("resize for control checks", c.scoundrill_rd_scene_resize(device, fixture.size[0], fixture.size[1]));
    try readControlFrame(device, fixture.step, before);
    try check("change receiver roughness", c.scoundrill_rd_material_set_float(device, receiver, "receiver_roughness", 0.1));
    try readControlFrame(device, fixture.step, after);
    if (std.mem.eql(u8, before, after)) return error.FloatUniformHadNoEffect;

    @memcpy(before, after);
    try check("change receiver color", c.scoundrill_rd_material_set_color(device, receiver, "receiver_color", color(.{ 0.6, 0.02, 0.02, 1 })));
    try readControlFrame(device, fixture.step, after);
    if (std.mem.eql(u8, before, after)) return error.ColorUniformHadNoEffect;

    @memcpy(before, after);
    try check("allocate spot shadow slots", c.scoundrill_rd_scene_set_shadow_quadrant(device, 0, 4));
    try readControlFrame(device, fixture.step, after);
    if (std.mem.eql(u8, before, after)) return error.SpotShadowHadNoEffect;
    std.debug.print("Scalar and color uniform edits and positional shadow slots changed the rendered frame.\n", .{});
}

fn readControlFrame(device: Device, step: f64, pixels: []u8) !void {
    try check("control test frame", c.scoundrill_rd_scene_render(device, step, null));
    try check("read control test frame", c.scoundrill_rd_scene_read_rgba8(device, pixels.ptr, pixels.len));
}

pub fn main(init: std.process.Init) !void {
    const alloc = init.arena.allocator();
    const args = try init.minimal.args.toSlice(alloc);
    if (args.len != 4) return error.ExpectedFixtureOutputAndAdapter;
    const json = try std.Io.Dir.cwd().readFileAlloc(init.io, args[1], alloc, .limited(2 * 1024 * 1024));
    const parsed = try std.json.parseFromSlice(Fixture, alloc, json, .{});
    const fixture = parsed.value;
    if (fixture.version != 1 or fixture.size[0] == 0 or fixture.size[1] == 0) return error.UnsupportedFixture;
    const output: Output = .{ .io = init.io, .directory = args[2] };

    var device: Device = null;
    defer _ = c.scoundrill_rd_shutdown();
    try check("device", c.scoundrill_rd_create(&device));
    defer if (device != null) {
        _ = c.scoundrill_rd_destroy(device);
    };
    var adapter: c.scoundrill_rd_adapter = undefined;
    try check("adapter", c.scoundrill_rd_get_adapter(device, &adapter));
    if (adapter.hardware == 0 or !std.mem.eql(u8, std.mem.sliceTo(&adapter.name, 0), args[3])) return error.AdapterMismatch;

    try check("scene", c.scoundrill_rd_scene_open(device, fixture.size[0], fixture.size[1]));
    const state = try buildScene(device, fixture, output, alloc);
    try measure(device, fixture.size, fixture.step);
    try measure(device, .{ 1280, 720 }, fixture.step);
    try measure(device, .{ 1920, 1080 }, fixture.step);
    try capture(device, .{ 1920, 1080 }, "1080p.rgba", output, alloc);
    try verifyControls(device, fixture, state, alloc);
    try check("close scene", c.scoundrill_rd_scene_close(device));
    try check("destroy device", c.scoundrill_rd_destroy(device));
    device = null;
    try check("shutdown", c.scoundrill_rd_shutdown());
}
