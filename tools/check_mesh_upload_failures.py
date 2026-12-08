#!/usr/bin/env python3
"""Relink one instrumented Godot object to fault-test the standalone mesh ABI."""

import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess

from probe_link import PATCHES, PIN, ROOT


RD_SOURCE = "servers/rendering/rendering_device.cpp"
STAGING_CALL = (
    "Error err = _staging_buffer_allocate(upload_staging_buffers, MIN(to_submit, "
    "upload_staging_buffers.block_size), required_align, block_write_offset, "
    "block_write_amount, required_action);"
)
INJECTED_CALL = """unsigned offset, size;
        const char *fault = std::getenv("SCOUNDRILL_TEST_UPLOAD");
        Error err = fault && std::sscanf(fault, "%u:%u", &offset, &size) == 2 &&
                offset == p_offset && size == p_size ?
                ERR_OUT_OF_MEMORY : _staging_buffer_allocate(upload_staging_buffers, MIN(to_submit,
                upload_staging_buffers.block_size), required_align, block_write_offset,
                block_write_amount, required_action);"""


VERTEX_CREATE = (
    "RID RenderingDevice::vertex_buffer_create(uint32_t p_size_bytes, "
    "Span<uint8_t> p_data, BitField<BufferCreationBits> p_creation_bits) {"
)
FAILED_CREATE = """
    unsigned size;
    const char *fault = std::getenv("SCOUNDRILL_TEST_VERTEX_CREATE");
    if (fault && std::sscanf(fault, "%u", &size) == 1 && size == p_size_bytes) {
        return RID();
    }
"""


BUFFER_MAP = "uint8_t *data_ptr = driver->buffer_map(transfer_worker->staging_buffer);"
FAILED_MAP = """unsigned size;
    const char *fault = std::getenv("SCOUNDRILL_TEST_BUFFER_MAP");
    uint8_t *data_ptr = fault && std::sscanf(fault, "%u", &size) == 1 && size == p_data.size() ?
            nullptr : driver->buffer_map(transfer_worker->staging_buffer);"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="Scratch pinned Godot checkout")
    parser.add_argument("--build", type=Path, required=True, help="Matching standalone build output")
    parser.add_argument("--output", type=Path, required=True, help="New directory for test artifacts")
    args = parser.parse_args()
    source, build, output = (path.resolve() for path in (args.source, args.build, args.output))
    metadata = json.loads((build / "build-inputs.json").read_text())
    if metadata["upstream_revision"] != PIN or metadata["patches"] != [path.name for path in PATCHES]:
        parser.error("standalone build manifest does not match this checkout")
    output.mkdir()
    git = ["git", "-C", str(source)]
    subprocess.run([*git, "diff", "--quiet", "HEAD", "--"], check=True)
    revision = subprocess.check_output([*git, "rev-parse", "HEAD"], text=True).strip()
    if revision != PIN:
        parser.error(f"expected Godot {PIN}, found {revision}")
    entries = metadata["upstream_compile_commands"]
    entry = next(item for item in entries if item["file"] == RD_SOURCE)
    patched = output / "rendering_device_fault.cpp"
    obj = output / "rendering_device_fault.o"
    command = shlex.split(entry["command"])
    command[command.index(RD_SOURCE)] = str(patched)
    command[command.index("-o") + 1] = str(obj)
    command.extend(["-I", str(source / "servers/rendering")])
    patch = [*git, "apply", *map(str, PATCHES)]
    subprocess.run(patch, check=True)
    try:
        code = (source / RD_SOURCE).read_text()
        if code.count(STAGING_CALL) != 1:
            raise RuntimeError("expected a single staging allocation in the buffer update loop")
        if code.count(VERTEX_CREATE) != 1:
            raise RuntimeError("expected one vertex buffer creation implementation")
        if code.count(BUFFER_MAP) != 1:
            raise RuntimeError("expected one initial buffer map")
        patched.write_text("#include <cstdio>\n#include <cstdlib>\n" +
                           code.replace(STAGING_CALL, INJECTED_CALL)
                           .replace(VERTEX_CREATE, VERTEX_CREATE + FAILED_CREATE)
                           .replace(BUFFER_MAP, FAILED_MAP))
        subprocess.run(command, cwd=source, check=True)
    finally:
        subprocess.run([*patch, "--reverse"], check=True)

    archive = output / "upstream.a"
    subprocess.run(["ar", "crsT", str(archive), *(str(source / item["output"])
                    for item in entries if item["file"] != RD_SOURCE), str(obj)], check=True)
    standalone = ROOT / "standalone"
    subprocess.run([command[0], "-shared", "-Wl,--no-undefined,--gc-sections",
                    f"-Wl,--version-script={standalone / 'exports.map'}", "-o",
                    str(output / "libscoundrill_renderer.so"),
                    *(str(build / f"{name}.o") for name in ("rd", "forward_probe", "editing")),
                    str(archive), "-pthread", "-ldl"], check=True)
    smoke = output / "mesh-failure-smoke"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(standalone / "mesh_failure_smoke.c"), "-L", str(output),
                    "-lscoundrill_renderer", "-Wl,-rpath,$ORIGIN", "-o", str(smoke)], check=True)
    environment = {key: value for key, value in os.environ.items()
                   if key not in ("DISPLAY", "WAYLAND_DISPLAY", "LD_LIBRARY_PATH", "SCOUNDRILL_TEST_UPLOAD",
                                  "SCOUNDRILL_TEST_VERTEX_CREATE", "SCOUNDRILL_TEST_BUFFER_MAP")}
    subprocess.run([str(smoke)], env=environment, timeout=120, check=True)


if __name__ == "__main__":
    main()
