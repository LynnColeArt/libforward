#!/usr/bin/env python3
"""Replay a stock reference capture through the standalone Forward+ library."""

import argparse
import ctypes as c
import hashlib
import json
import os
from pathlib import Path

from PIL import Image


class Adapter(c.Structure):
    _fields_ = [("hardware", c.c_uint32), ("name", c.c_char * 256)]


def require(operation, status):
    if status != 0:
        raise SystemExit(f"{operation} returned {status}")


def render(library, fixture, size, stock_adapter):
    os.environ.pop("DISPLAY", None)
    os.environ.pop("WAYLAND_DISPLAY", None)
    lib = c.CDLL(str(library))
    pixels = c.POINTER(c.c_uint8)
    lib.scoundrill_rd_create.argtypes = [c.POINTER(c.c_void_p)]
    lib.scoundrill_rd_draw_reference.argtypes = [
        c.c_void_p, pixels, c.c_size_t, pixels, pixels, c.c_size_t,
    ]
    lib.scoundrill_rd_get_adapter.argtypes = [c.c_void_p, c.POINTER(Adapter)]
    lib.scoundrill_rd_destroy.argtypes = [c.c_void_p]
    lib.scoundrill_rd_shutdown.argtypes = []

    source = (c.c_uint8 * len(fixture)).from_buffer_copy(fixture)
    pixel_count = size[0] * size[1] * 4
    baseline = (c.c_uint8 * pixel_count)()
    edited = (c.c_uint8 * pixel_count)()
    device = c.c_void_p()
    try:
        require("create device", lib.scoundrill_rd_create(c.byref(device)))
        adapter = Adapter()
        require("query adapter", lib.scoundrill_rd_get_adapter(device, c.byref(adapter)))
        name = adapter.name.decode()
        if not adapter.hardware or name != stock_adapter:
            raise SystemExit(f"expected hardware adapter {stock_adapter!r}, got {name!r}")
        require("draw reference", lib.scoundrill_rd_draw_reference(
            device, source, len(source), baseline, edited, pixel_count))
    finally:
        try:
            if device:
                require("destroy device", lib.scoundrill_rd_destroy(device))
        finally:
            require("shut down renderer", lib.scoundrill_rd_shutdown())

    return [Image.frombytes("RGBA", size, bytes(rgba)).convert("RGB") for rgba in (baseline, edited)]


def compare(stock, extracted):
    if stock.size != extracted.size:
        raise SystemExit(f"image size mismatch {stock.size} vs {extracted.size}")
    different = 0
    total_error = 0
    maximum = 0
    for expected, actual in zip(stock.getdata(), extracted.getdata()):
        errors = [abs(a - b) for a, b in zip(expected, actual)]
        different += any(errors)
        total_error += sum(errors)
        maximum = max(maximum, *errors)
    count = stock.width * stock.height
    return {
        "different_pixels": different,
        "total_pixels": count,
        "max_channel_error": maximum,
        "mean_channel_absolute_error": total_error / (3 * count),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    source = args.stock.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if any(output.iterdir()):
        parser.error("--output must be empty")
    report = json.loads((source / "report.json").read_text())
    fixture = (source / "fixture.variant").read_bytes()
    fixture_hash = hashlib.sha256(fixture).hexdigest()
    if fixture_hash != report["fixture_sha256"]:
        raise SystemExit("fixture hash does not match the stock report")
    for name, expected in report["capture_sha256"].items():
        if hashlib.sha256((source / name).read_bytes()).hexdigest() != expected:
            raise SystemExit(f"stock capture hash does not match the report for {name}")
    size = tuple(report["capture"]["size"])
    extracted = render(args.library.resolve(strict=True), fixture, size, report["adapter"])
    results = {}
    for name, image in zip(("baseline.png", "edited.png"), extracted):
        image.save(output / name)
        with Image.open(source / name) as stock:
            results[name] = compare(stock.convert("RGB"), image)
    path = output / "comparison.json"
    path.write_text(json.dumps({
        "adapter": report["adapter"], "size": size, "fixture_sha256": fixture_hash,
        "stock": str(source), "results": results,
    }, indent=2) + "\n")
    print(path)
    if any(frame["different_pixels"] for frame in results.values()):
        raise SystemExit("stock and standalone RGB pixels differ")


if __name__ == "__main__":
    main()
