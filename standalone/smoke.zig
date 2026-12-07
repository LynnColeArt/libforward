const c = @cImport({
    @cInclude("scoundrill_rd.h");
});

pub fn main() !void {
    var device: ?*c.scoundrill_rd = null;
    if (c.scoundrill_rd_create(&device) != c.SCOUNDRILL_RD_OK) {
        _ = c.scoundrill_rd_shutdown();
        return error.DeviceCreation;
    }

    const size = c.SCOUNDRILL_FORWARD_PROBE_SIZE;
    var pixels: [size * size * 4]u8 = undefined;
    const rendered = c.scoundrill_rd_draw_probe(device, &pixels, pixels.len);
    const destroyed = c.scoundrill_rd_destroy(device);
    const shutdown = c.scoundrill_rd_shutdown();
    if (rendered != c.SCOUNDRILL_RD_OK) return error.Render;
    if (destroyed != c.SCOUNDRILL_RD_OK or shutdown != c.SCOUNDRILL_RD_OK) {
        return error.Shutdown;
    }
    const center = ((size / 2) * size + size / 2) * 4;
    if (pixels[center] < 180 or pixels[center + 1] > 85) {
        return error.UnexpectedTriangleColor;
    }
}
