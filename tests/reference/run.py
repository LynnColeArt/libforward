#!/usr/bin/env python3
"""Run the pinned stock reference in an isolated X11 project."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
PIN = json.loads((ROOT / "upstream.json").read_text())["revision"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--godot", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--samples", type=int, default=80)
    args = parser.parse_args()
    if args.samples < 2:
        parser.error("--samples must be at least 2")
    godot = args.godot.resolve(strict=True)
    version = subprocess.check_output([godot, "--version"], text=True).strip()
    if not version.startswith(f"4.7.2.stable.official.{PIN[:9]}"):
        parser.error(f"unexpected Godot version {version}")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if any(output.iterdir()):
        parser.error("--output must be an empty directory")

    fixture = Path(__file__).with_name("reference.gd")
    settings = fixture.with_name("project.godot")
    with tempfile.TemporaryDirectory(prefix="scoundrill-reference-") as scratch:
        project = Path(scratch)
        shutil.copyfile(fixture, project / fixture.name)
        shutil.copyfile(settings, project / settings.name)
        command = [
            "xvfb-run", "-a", "-s", "-screen 0 800x800x24", str(godot),
            "--path", str(project), "--display-driver", "x11",
            "--rendering-method", "forward_plus", "--rendering-driver", "vulkan",
            "--disable-vsync", "--script", fixture.name, "--",
            str(output), str(args.samples),
        ]
        environment = os.environ.copy()
        for variable, directory in (
            ("XDG_DATA_HOME", "data"), ("XDG_CACHE_HOME", "cache"),
            ("XDG_CONFIG_HOME", "config"),
        ):
            environment[variable] = str(project / directory)
        log_path = output / "godot.log"
        try:
            with log_path.open("w") as log:
                subprocess.run(command, env=environment, stdout=log, stderr=subprocess.STDOUT,
                               timeout=180, check=True)
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
            raise SystemExit(f"Godot run failed ({error}); see {log_path}") from None

    log = (output / "godot.log").read_text()
    if re.search(r"^(SCRIPT ERROR:|ERROR:)", log, re.MULTILINE):
        raise SystemExit(f"Godot logged an error in {output / 'godot.log'}")
    report_path = output / "report.json"
    report = json.loads(report_path.read_text())
    if (report["renderer"], report["driver"]) != ("forward_plus", "vulkan"):
        raise SystemExit(f"unexpected renderer or driver in {report_path}")
    if report["adapter_type"] not in ("discrete", "integrated"):
        raise SystemExit(f"expected a hardware GPU in {report_path}")
    if not re.search(r"^Vulkan .*Forward\+", log, re.MULTILINE):
        raise SystemExit(f"missing Vulkan Forward+ startup line in {output / 'godot.log'}")
    gpu_median = report["gpu_ms"]["median"]
    if report["sample_count"] != args.samples or not (math.isfinite(gpu_median) and gpu_median > 0):
        raise SystemExit(f"missing GPU timing samples in {report_path}")
    if report["max_position_error_m"] >= 1e-6 or report["min_normal_dot"] <= 0.9999:
        raise SystemExit(f"geometry precision check failed in {report_path}")
    if not report["indices_match"] or report["local_rd"]["clear_frames"] != 2:
        raise SystemExit(f"mesh index or local device check failed in {report_path}")
    report.update(
        godot_version=version,
        stock_command=command,
        input_sha256={
            path.name: hashlib.sha256(path.read_bytes()).hexdigest()
            for path in (fixture, settings)
        },
        scene_sha256=hashlib.sha256((output / "scene.json").read_bytes()).hexdigest(),
        fixture_sha256=hashlib.sha256((output / "fixture.variant").read_bytes()).hexdigest(),
        capture_sha256={
            name: hashlib.sha256((output / name).read_bytes()).hexdigest()
            for name in ("baseline.png", "edited.png")
        },
    )
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    print(report_path)


if __name__ == "__main__":
    main()
