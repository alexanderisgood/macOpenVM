#!/usr/bin/env python3
"""Exercise the production display sender in a windowless QEMU event loop."""
# SPDX-License-Identifier: Apache-2.0
import argparse
import json
import shlex
import subprocess
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qemu_build", type=Path, help="configured, built macOS QEMU directory")
    parser.add_argument("--snapshot", action="store_true", help="time the Metal snapshot path")
    parser.add_argument("--expect-buffered", action="store_true", help="require early snapshots")
    parser.add_argument("--desktop-120hz", action="store_true",
                        help="measure 3456x2168 producer CPU time and completed copies at 120 Hz")
    parser.add_argument("--producer-ui", type=Path,
                        help="use these two QEMU display source files for the 120 Hz comparison")
    args = parser.parse_args()
    if args.expect_buffered and not args.snapshot:
        parser.error("--expect-buffered requires --snapshot")
    if args.desktop_120hz and (args.snapshot or args.expect_buffered):
        parser.error("--desktop-120hz is a separate fixture mode")
    if args.producer_ui and not args.desktop_120hz:
        parser.error("--producer-ui requires --desktop-120hz")
    build = args.qemu_build.resolve()
    fixtures = Path(__file__).resolve().parent
    repo = fixtures.parents[1]
    wire = repo / "Backends/SharedFrameWire"
    platform_fixture = repo / "Tests/SharedFrameFixture"

    entries = json.loads((build / "compile_commands.json").read_text())
    entry = next(row for row in entries if row["file"].endswith("/ui/mvo-shared-frame.c"))
    compiler = shlex.split(entry["command"])
    fixture = fixtures / ("QemuSnapshotPacing.m" if args.snapshot or args.desktop_120hz
                          else "QemuScanoutHandoff.c")
    # Reuse the QEMU compile flags and the unit test's event-loop link closure.
    with tempfile.TemporaryDirectory(prefix="mvo-qemu-scanout.", dir="/tmp") as output:
        output = Path(output)
        obj = output / "test.o"
        subprocess.run(
            compiler[:compiler.index("-MD")] + [
                "-I" + str(wire / "include"), "-I" + str(platform_fixture / "include"),
                "-c", str(fixture), "-o", str(obj),
            ], cwd=build, check=True,
        )
        ninja = (build / "build.ninja").read_text().splitlines()
        target = next(i for i, line in enumerate(ninja) if line.startswith("build tests/unit/test-util-sockets:"))
        objects = shlex.split(ninja[target])[3:]
        objects = [item for item in objects[:objects.index("|")] if not item.startswith("tests/unit/")]
        link = shlex.split(ninja[target + 1].partition(" = ")[2])
        display_objects = ["libsystem.a.p/ui_mvo-shared-frame.c.o",
                           "libsystem.a.p/ui_mvo-metal-readback.m.o"]
        if args.desktop_120hz:
            # Count writes to the export slots, leaving the production copy code intact.
            display_objects = []
            for name in ("mvo-shared-frame.c", "mvo-metal-readback.m"):
                rule = next(row for row in entries if row["file"].endswith("/ui/" + name))
                flags = shlex.split(rule["command"])
                source = (build / rule["file"]).resolve()
                input_file = args.producer_ui.resolve() / name if args.producer_ui else source
                compiled = output / (name + ".o")
                wrap = (["-Dmvo_metal_publish=fixture_metal_publish",
                         "-Dmvo_metal_publish_cpu=fixture_metal_publish_cpu"]
                        if name == "mvo-shared-frame.c" else [])
                subprocess.run(flags[:flags.index("-MD")] + wrap + ["-iquote", str(source.parent),
                               "-c", str(input_file), "-o", str(compiled)], cwd=build, check=True)
                display_objects.append(str(compiled))
        subprocess.run(
            [compiler[0], "-arch", "arm64", str(obj), *objects,
             *display_objects,
             "-I" + str(wire / "include"), "-I" + str(platform_fixture / "include"),
             str(wire / "SharedFrameWire.c"), str(wire / "SharedHDRFrameWire.c"),
             str(wire / "SharedHDRFrameTransport.c"), str(wire / "ScanoutLeasePool.c"),
             str(platform_fixture / "SharedFrameFixture.c"), *link,
             "-lproc", "-framework", "Foundation", "-framework", "Metal",
             "-o", str(output / "test")], cwd=build, check=True,
        )
        command = [str(output / "test"), str(output / "frames.sock")]
        if args.expect_buffered:
            command.append("--expect-buffered")
        if args.desktop_120hz:
            command.append("--desktop-120hz")
        subprocess.run(command, check=True, timeout=15)


if __name__ == "__main__":
    main()
