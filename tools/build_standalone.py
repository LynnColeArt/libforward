#!/usr/bin/env python3
"""Build the standalone Linux Forward+ renderer library from the pinned Godot source."""

import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess

from probe_link import PATCHES, PIN, ROOT, SCONS_FLAGS


SUPPORT = (
    "core/", "drivers/png/", "drivers/unix/", "drivers/vulkan/",
    "thirdparty/amd-fsr2/", "thirdparty/brotli/", "thirdparty/clipper2/",
    "thirdparty/glslang/", "thirdparty/libpng/", "thirdparty/mbedtls/",
    "thirdparty/minizip/", "thirdparty/misc/", "thirdparty/re-spirv/",
    "thirdparty/spirv-reflect/", "thirdparty/volk/", "thirdparty/vulkan/",
    "thirdparty/zlib/", "thirdparty/zstd/",
)
EXCLUDED_RENDERERS = (
    "servers/rendering/dummy/",
    "servers/rendering/renderer_rd/forward_mobile/",
)
EXCLUDED_RENDERER_FILES = {
    "renderer_canvas_cull.cpp", "renderer_canvas_render.cpp", "renderer_canvas_render_rd.cpp",
    "renderer_viewport.cpp", "rendering_server_default.cpp",
}
STOCK_CORE_ENTRY = "core/register_core_types.cpp"


def include_source(path):
    if path == STOCK_CORE_ENTRY:
        return False
    if path.startswith(SUPPORT) or path == "modules/glslang/register_types.cpp":
        return True
    return (path.startswith("servers/rendering/") and not path.startswith(EXCLUDED_RENDERERS)
            and Path(path).name not in EXCLUDED_RENDERER_FILES)


def build(source, output, scons, jobs, editing_optimization, log):
    flags = [
        *SCONS_FLAGS, "disable_xr=yes", "extra_suffix=scoundrill", "cppdefines=SCOUNDRILL_OFFSCREEN_ONLY",
        "ccflags=-fPIC -ffunction-sections -fdata-sections -fvisibility=hidden",
    ]
    scons_command = [str(scons), *flags, f"-j{jobs}"]

    def run(command):
        subprocess.run(command, cwd=source, stdout=log, stderr=subprocess.STDOUT, check=True)

    run([*scons_command, "compiledb=yes", "compiledb_gen_only=yes"])
    database = json.loads((source / "compile_commands.json").read_text())
    entries = [entry for entry in database if include_source(entry["file"])]
    objects = [entry["output"] for entry in entries]
    run([*scons_command, *objects])

    standalone = ROOT / "standalone"
    template = next(entry for entry in entries
                    if entry["file"] == "servers/rendering/rendering_device.cpp")
    bootstrap_objects = []
    bootstrap_commands = []
    for name in ("rd", "forward_probe", "editing"):
        wrapper = output / f"{name}.o"
        compiler = shlex.split(template["command"])
        compiler[compiler.index(template["file"])] = str(standalone / f"{name}.cpp")
        compiler[compiler.index("-o") + 1] = str(wrapper)
        if name == "editing" and editing_optimization == "speed":
            # Keep the probe's engine configuration and floating-point flags.
            # The standalone wrapper contains the per-vertex host loops.
            compiler.append("-O2")
        run(compiler)
        bootstrap_commands.append(compiler)
        bootstrap_objects.append(str(wrapper))

    archive = output / "upstream.a"
    run(["ar", "crsT", str(archive), *(str(source / path) for path in objects)])
    library = output / "libscoundrill_renderer.so"
    run([compiler[0], "-shared", "-Wl,--no-undefined,--gc-sections",
         f"-Wl,--version-script={standalone / 'exports.map'}",
         f"-Wl,-Map,{output / 'link.map'}", "-o", str(library), *bootstrap_objects,
         str(archive), "-pthread", "-ldl"])
    run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(standalone / "smoke.c"),
         "-L", str(output), "-lscoundrill_renderer", "-pthread", "-Wl,-rpath,$ORIGIN",
         "-o", str(output / "renderer-smoke")])

    (output / "build-inputs.json").write_text(json.dumps({
        "upstream_revision": PIN,
        "scons_flags": flags,
        "editing_optimization": editing_optimization,
        "upstream_compile_commands": entries,
        "bootstrap_compile_commands": bootstrap_commands,
        "patches": [path.name for path in PATCHES],
    }, indent=2) + "\n")
    for filename, command in {
        "dynamic.txt": ["readelf", "-d", str(library)],
        "exports.txt": ["nm", "-D", "--defined-only", "--format=posix", str(library)],
    }.items():
        with (output / filename).open("w") as report:
            subprocess.run(command, stdout=report, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="Scratch Godot checkout")
    parser.add_argument("--scons", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--editing-optimization", choices=("speed", "none"), default="speed",
                        help="Optimize the editing wrapper for speed (default) or retain probe flags")
    parser.add_argument("--test", action="store_true", help="Run the hardware smoke and failure case")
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

    log_path = output / "build.log"
    patch = ["git", "apply", *map(str, PATCHES)]
    subprocess.run(patch, cwd=source, check=True)
    try:
        with log_path.open("w") as log:
            build(source, output, args.scons.resolve(strict=True), args.jobs, args.editing_optimization, log)
        if args.test:
            environment = {key: value for key, value in os.environ.items()
                           if key not in ("DISPLAY", "WAYLAND_DISPLAY")}
            smoke = str(output / "renderer-smoke")
            log_path = output / "smoke.log"
            with log_path.open("w") as log:
                subprocess.run([smoke], env=environment, stdout=log,
                               stderr=subprocess.STDOUT, timeout=120, check=True)
            if "ERROR:" in log_path.read_text():
                raise SystemExit(f"unexpected Godot error; see {log_path}")
            bad_driver = dict(environment, VK_DRIVER_FILES=str(output / "missing-icd.json"))
            log_path = output / "missing-icd.log"
            with log_path.open("w") as log:
                subprocess.run([smoke, "--expect-no-device"], env=bad_driver, stdout=log,
                               stderr=subprocess.STDOUT, timeout=30, check=True)
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"{error}; see {log_path}") from None
    finally:
        subprocess.run([*patch, "--reverse"], cwd=source, check=True)
    print(output / "libscoundrill_renderer.so")


if __name__ == "__main__":
    main()
