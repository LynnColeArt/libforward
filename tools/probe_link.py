#!/usr/bin/env python3
"""Compile a pinned renderer subset and record its unresolved link dependencies."""

import argparse
import json
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parents[1]
PIN = json.loads((ROOT / "upstream.json").read_text())["revision"]
PATCHES = sorted((ROOT / "patches").glob("*.patch"))
# Roots of the proposed extraction, with the current compositor and view as seam probes.
# SCons may additionally compile dependencies of these targets. Only roots are folded below.
SOURCES = (
    "drivers/vulkan/rendering_context_driver_vulkan.cpp",
    "drivers/vulkan/rendering_device_driver_vulkan.cpp",
    "modules/glslang/register_types.cpp",
    "servers/rendering/rendering_context_driver.cpp",
    "servers/rendering/rendering_device.cpp",
    "servers/rendering/rendering_device_graph.cpp",
    "servers/rendering/renderer_scene_cull.cpp",
    "servers/rendering/renderer_compositor.cpp",
    "servers/rendering/renderer_viewport.cpp",
    "servers/rendering/renderer_rd/renderer_compositor_rd.cpp",
    "servers/rendering/renderer_rd/renderer_scene_render_rd.cpp",
    "servers/rendering/renderer_rd/shader_rd.cpp",
    "servers/rendering/renderer_rd/forward_clustered/scene_shader_forward_clustered.cpp",
    "servers/rendering/renderer_rd/effects/copy_effects.cpp",
    "servers/rendering/renderer_rd/effects/tone_mapper.cpp",
    "servers/rendering/renderer_rd/effects/vrs.cpp",
    "servers/rendering/renderer_rd/environment/sky.cpp",
    "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp",
    "servers/rendering/renderer_rd/storage_rd/material_storage.cpp",
    "servers/rendering/renderer_rd/storage_rd/mesh_storage.cpp",
    "servers/rendering/renderer_rd/storage_rd/particles_storage.cpp",
    "servers/rendering/renderer_rd/storage_rd/texture_storage.cpp",
    "servers/rendering/storage/compositor_storage.cpp",
)

VIEW_CONSUMERS = (
    "servers/rendering/renderer_scene_cull.cpp",
    "servers/rendering/renderer_rd/storage_rd/mesh_storage.cpp",
    "servers/rendering/renderer_rd/storage_rd/particles_storage.cpp",
)
VIEW_SYMBOLS = ("RendererViewport::", "RenderingServerGlobals::viewport")
COMPOSITOR = "servers/rendering/renderer_rd/renderer_compositor_rd.cpp"
WINDOW_SYMBOLS = ("DisplayServer::", "RendererCanvasRenderRD::", "RenderForwardMobile::")

SCONS_FLAGS = (
    "platform=linuxbsd", "arch=x86_64", "target=template_release",
    "dev_build=yes", "optimize=none", "debug_symbols=no", "precision=single",
    "x11=no", "wayland=no", "accesskit=no", "alsa=no", "pulseaudio=no",
    "opengl3=no", "vulkan=yes", "modules_enabled_by_default=no",
    "module_glslang_enabled=yes",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="Scratch Godot checkout")
    parser.add_argument("--scons", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--stock", action="store_true",
                        help="Compile untouched upstream for comparison")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be at least 1")

    source = args.source.resolve(strict=True)
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=source,
                                       text=True).strip()
    if revision != PIN:
        parser.error(f"expected upstream commit {PIN}, found {revision}")
    subprocess.run(["git", "diff", "--quiet", "HEAD", "--"], cwd=source, check=True)

    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if any(output.iterdir()):
        parser.error("--output must be an empty directory")
    scons = args.scons.resolve(strict=True)
    flags = SCONS_FLAGS if args.stock else (
        *SCONS_FLAGS, "cppdefines=SCOUNDRILL_OFFSCREEN_ONLY", "disable_xr=yes",
    )
    scons_command = [str(scons), *flags, f"-j{args.jobs}"]
    patches = [] if args.stock else PATCHES
    patch = ["git", "apply", *map(str, patches)] if patches else []
    if patch:
        subprocess.run(patch, cwd=source, check=True)
    try:
        with (output / "build.log").open("w") as log:
            subprocess.run([*scons_command, "compiledb=yes", "compiledb_gen_only=yes"],
                           cwd=source, stdout=log, stderr=subprocess.STDOUT, check=True)
            database = json.loads((source / "compile_commands.json").read_text())
            by_source = {Path(entry["file"]).as_posix(): entry for entry in database}
            entries = [by_source[path] for path in SOURCES]
            objects = [entry["output"] for entry in entries]
            subprocess.run([*scons_command, *objects], cwd=source, stdout=log,
                           stderr=subprocess.STDOUT, check=True)

    finally:
        if patch:
            subprocess.run([*patch, "--reverse"], cwd=source, check=True)

    # Relocatable linking resolves references among the selected roots. The
    # result is inspection-only and deliberately leaves the rest unresolved.
    combined = output / "renderer-roots.o"
    link_inputs = [
        entry["output"] for entry in entries
        if args.stock or entry["file"] != "servers/rendering/renderer_viewport.cpp"
    ]
    subprocess.run(["ld", "-r", "-o", combined, *link_inputs], cwd=source, check=True)
    with (output / "undefined.txt").open("w") as symbols:
        subprocess.run(["nm", "--undefined-only", "--demangle", combined],
                       stdout=symbols, check=True)
    def references(consumer, symbols):
        undefined = subprocess.check_output(
            ["nm", "--undefined-only", "--demangle", by_source[consumer]["output"]],
            cwd=source, text=True,
        )
        return [
            line.strip() for line in undefined.splitlines()
            if any(symbol in line for symbol in symbols)
        ]

    view_edges = {consumer: references(consumer, VIEW_SYMBOLS) for consumer in VIEW_CONSUMERS}
    window_edges = references(COMPOSITOR, WINDOW_SYMBOLS)
    (output / "roots.json").write_text(json.dumps({
        "upstream_revision": revision,
        "scons_flags": flags,
        "patches": [path.name for path in patches],
        "compile_commands": entries,
        "link_inputs": link_inputs,
        "direct_viewport_edges": view_edges,
        "compositor_window_edges": window_edges,
    }, indent=2) + "\n")
    if not args.stock and (any(view_edges.values()) or window_edges):
        raise SystemExit(f"window or viewport dependency reintroduced, see {output / 'roots.json'}")
    print(output / "undefined.txt")


if __name__ == "__main__":
    main()
