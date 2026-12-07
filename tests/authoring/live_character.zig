const std = @import("std");
const character = @import("character.zig");
const c = character.c;
const check = character.check;

const Size = c.viewport_size;
const initial: Size = .{ .width = 1280, .height = 720 };
const sizes = [_]Size{ initial, .{ .width = 1920, .height = 1080 }, initial };
const warmup = 12;
const frame_count = 120;
const timeout_ns = 10 * std.time.ns_per_s;

const Sample = struct {
    edit: u64,
    render_call: u64,
    renderer_gpu: u64,
    producer_lease: u64,
    image_acquire: u64,
    record_submit: u64,
    blit_gpu: u64,
    present_call: u64,
    release_wait: u64,
    frame: u64,
};

fn sameSize(a: Size, b: Size) bool {
    return a.width == b.width and a.height == b.height;
}

fn now() u64 {
    return c.viewport_now_ns();
}

fn ms(ns: u64) f64 {
    return @as(f64, @floatFromInt(ns)) / 1e6;
}

fn report(samples: *const [frame_count]Sample, size: Size, first_present: u64, resize_work: u64, paint_count: usize, retries: usize) void {
    std.debug.print("{d}x{d}: {d} measured presents, {d} paint patches, {d} presentation retries. ", .{
        size.width, size.height, samples.len, paint_count, retries,
    });
    std.debug.print("Resize to first successful present {d:.3} ms (resize work {d:.3} ms).\n", .{ ms(first_present), ms(resize_work) });
    std.debug.print("                          p50 ms    p95 ms    max ms\n", .{});
    inline for (@typeInfo(Sample).@"struct".fields) |field| {
        var times: [frame_count]u64 = undefined;
        for (samples, &times) |sample, *time| time.* = @field(sample, field.name);
        std.mem.sort(u64, &times, {}, std.sort.asc(u64));
        const median = (times[times.len / 2 - 1] + times[times.len / 2]) / 2;
        const p95 = times[(95 * times.len + 99) / 100 - 1];
        std.debug.print("{s: >22}  {d: >8.3}  {d: >8.3}  {d: >8.3}\n", .{ field.name, ms(median), ms(p95), ms(times[times.len - 1]) });
    }
}

fn present(device: ?*c.scoundrill_rd, view: *c.xcb_viewport, sample: *Sample) !c.viewport_result {
    var stamp = now();
    var frame: c.scoundrill_vulkan_frame = undefined;
    try check("acquire producer frame", c.scoundrill_rd_scene_acquire_vulkan_frame(device, &frame));
    sample.producer_lease = now() - stamp;
    var times: c.viewport_times = undefined;
    const result = c.viewport_present(view, &frame, &times);
    stamp = now();
    try check("release producer frame", c.scoundrill_rd_scene_release_vulkan_frame(device));
    sample.release_wait = now() - stamp;
    if (result == c.VIEWPORT_RETRY or result == c.VIEWPORT_RECONFIGURE) return result;
    if (result != c.VIEWPORT_OK) return error.PresentationFailed;
    if (c.viewport_read_timestamps(view, &times) != c.VIEWPORT_OK) return error.MissingBlitTiming;
    sample.image_acquire = times.image_acquire_ns;
    sample.record_submit = times.submit_ns;
    sample.blit_gpu = times.gpu_blit_ns;
    sample.present_call = times.present_ns;
    return c.VIEWPORT_OK;
}

pub fn main(init: std.process.Init) !void {
    const alloc = init.arena.allocator();
    const args = try init.minimal.args.toSlice(alloc);
    const uncapped = args.len == 3 and std.mem.eql(u8, args[2], "--benchmark-uncapped");
    const benchmark = uncapped or (args.len == 3 and std.mem.eql(u8, args[2], "--benchmark"));
    if (args.len != 2 and !benchmark) {
        std.debug.print("Usage: live-character FIXTURE_DIRECTORY [--benchmark | --benchmark-uncapped]\n", .{});
        return error.InvalidArguments;
    }
    const fixture = try character.loadFixture(init, args[1]);
    var device: ?*c.scoundrill_rd = null;
    defer _ = c.scoundrill_rd_shutdown();
    try check("create XCB-capable renderer", c.scoundrill_rd_create_for_xcb(&device));
    defer _ = c.scoundrill_rd_destroy(device);
    var adapter: c.scoundrill_rd_adapter = undefined;
    try check("read adapter", c.scoundrill_rd_get_adapter(device, &adapter));
    if (adapter.hardware == 0) return error.ExpectedHardware;

    try check("open scene", c.scoundrill_rd_scene_open(device, initial.width, initial.height));
    const scene = try character.loadScene(init, args[1], fixture, device);
    const bones = try character.bindPose(alloc, fixture);
    try character.pose(device, fixture, scene.instances, bones, 0);
    try check("render initial frame", c.scoundrill_rd_scene_render(device, character.step, null));

    var frame: c.scoundrill_vulkan_frame = undefined;
    try check("acquire initial frame", c.scoundrill_rd_scene_acquire_vulkan_frame(device, &frame));
    const window_started = now();
    const maybe_view = c.viewport_open(&frame, initial, @intFromBool(benchmark), @intFromBool(uncapped));
    defer c.viewport_close(maybe_view);
    try check("release initial frame", c.scoundrill_rd_scene_release_vulkan_frame(device));
    const view = maybe_view orelse return error.ViewportOpenFailed;

    std.debug.print("{s}, X11/Vulkan {s}, {d} triangles from {d} deformable surfaces.\n", .{
        std.mem.sliceTo(&adapter.name, 0), if (uncapped) "immediate" else "FIFO", scene.triangles, scene.instances.len,
    });

    var renderer_size = initial;
    var configured: ?Size = null;
    var samples: [frame_count]Sample = undefined;
    var phase_index: usize = 0;
    var presented: usize = 0;
    var paint_count: usize = 0;
    var retries: usize = 0;
    var resize_started = window_started;
    var resize_work: u64 = 0;
    var first_present: u64 = 0;
    var last_present = window_started;
    var attempt: u64 = 0;

    while (true) {
        if (benchmark and now() - last_present > timeout_ns) return error.ViewportProgressTimedOut;
        var window: Size = undefined;
        switch (c.viewport_poll(view, &window)) {
            c.VIEWPORT_CLOSED => {
                if (benchmark) return error.BenchmarkWindowClosed;
                return;
            },
            c.VIEWPORT_RETRY => {
                c.viewport_wait_events(view);
                continue;
            },
            c.VIEWPORT_OK => {},
            else => return error.ViewportEventFailed,
        }
        if (benchmark and !sameSize(window, sizes[phase_index])) {
            c.viewport_wait_events(view);
            continue;
        }
        if (configured == null or !sameSize(configured.?, window)) {
            const resize_begin = now();
            var drawable: Size = undefined;
            switch (c.viewport_resize(view, window, &drawable)) {
                c.VIEWPORT_OK => {},
                c.VIEWPORT_RETRY => {
                    configured = null;
                    c.viewport_wait_events(view);
                    continue;
                },
                else => return error.SwapchainResizeFailed,
            }
            if (benchmark and !sameSize(drawable, sizes[phase_index])) {
                configured = null;
                c.viewport_wait_events(view);
                continue;
            }
            if (!sameSize(renderer_size, drawable)) {
                try check("resize renderer", c.scoundrill_rd_scene_resize(device, drawable.width, drawable.height));
                renderer_size = drawable;
            }
            configured = window;
            if (first_present == 0) resize_work += now() - resize_begin;
        }

        const start = now();
        const elapsed_seconds = ms((start - window_started) % (60 * std.time.ns_per_s)) / 1000;
        const animation_phase: f32 = @floatCast(elapsed_seconds * (2.0 * std.math.pi / 5.0));
        try character.pose(device, fixture, scene.instances, bones, animation_phase);
        const painted = attempt % 8 == 0;
        if (painted) {
            const color: [4]u8 = if ((attempt / 8) % 2 == 0) .{ 245, 35, 160, 255 } else .{ 38, 189, 233, 255 };
            try character.paint(device, fixture, scene, color);
        }
        attempt += 1;
        const render_start = now();
        var stats: c.scoundrill_frame_stats = undefined;
        try check("render edited frame", c.scoundrill_rd_scene_render(device, character.step, &stats));
        var sample: Sample = undefined;
        sample.edit = render_start - start;
        sample.render_call = now() - render_start;
        sample.renderer_gpu = stats.gpu_time_ns;
        const expected_bytes: u64 = if (painted) character.paint_bytes else 0;
        if (stats.texture_patch_bytes != expected_bytes or stats.gpu_time_ns == 0) return error.InvalidRendererFrameStats;
        const present_result = try present(device, view, &sample);
        if (present_result != c.VIEWPORT_OK) {
            retries += 1;
            if (present_result == c.VIEWPORT_RECONFIGURE) configured = null;
            continue;
        }

        last_present = now();
        sample.frame = last_present - start;
        if (!benchmark) continue;
        if (first_present == 0) first_present = last_present - resize_started;
        if (presented >= warmup) {
            samples[presented - warmup] = sample;
            if (painted) paint_count += 1;
        }
        presented += 1;
        if (presented < warmup + frame_count) continue;

        report(&samples, renderer_size, first_present, resize_work, paint_count, retries);
        phase_index += 1;
        if (phase_index == sizes.len) return;
        presented = 0;
        paint_count = 0;
        retries = 0;
        first_present = 0;
        resize_work = 0;
        resize_started = now();
        if (c.viewport_request_size(view, sizes[phase_index]) != c.VIEWPORT_OK) return error.WindowResizeFailed;
    }
}
