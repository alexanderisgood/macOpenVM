#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure the production shared-frame view in a visible AppKit window."""
from pathlib import Path
import plistlib
import shlex
import subprocess
import tempfile


def main():
    sources = Path(__file__).resolve().parent
    repository = sources.parents[1]
    subprocess.run(
        [repository / "scripts/swift.sh", "test", "--filter", "replacementRendererReusesBothPipelines",
         "--no-parallel"], cwd=repository, check=True,
    )
    build = repository / ".build/out"
    products = build / "Products/Debug"
    module_map = build / "Intermediates.noindex/GeneratedModuleMaps/SharedFrameFixture.modulemap"
    file_list = list(build.glob("**/Debug/BackendTests-p.build/**/BackendTests.LinkFileList"))
    if len(file_list) != 1:
        raise RuntimeError("Use the Xcode Swift build system to build the BackendTests objects")
    objects = [row for row in shlex.split(file_list[0].read_text())
               if Path(row).name != "test_entry_point.o"]
    platform = Path(subprocess.check_output(
        ["/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-platform-path"], text=True).strip())
    frameworks = platform / "Developer/Library/Frameworks"

    with tempfile.TemporaryDirectory(prefix="display-measurement-", dir=build.parent) as directory:
        app = Path(directory) / "Display Measurement.app"
        executable = app / "Contents/MacOS/DisplayProbe"
        executable.parent.mkdir(parents=True)
        (app / "Contents/Info.plist").write_bytes(plistlib.dumps({
            "CFBundleExecutable": executable.name,
            "CFBundleName": "macOpenVM Display Measurement",
            "CFBundleIdentifier": "local.macOpenVM.display-measurement",
            "CFBundlePackageType": "APPL",
            "CFBundleVersion": "1",
            "NSHighResolutionCapable": True,
        }))
        subprocess.run([
            "/usr/bin/xcrun", "--sdk", "macosx", "swiftc", "-swift-version", "6",
            "-parse-as-library", "-target", "arm64-apple-macosx14.0", "-module-name",
            "MacOpenVMDisplayMeasurement", "-module-cache-path", build / "ModuleCache.noindex",
            "-I", products, "-F", frameworks, "-I", repository / "Backends/SharedFrameWire/include",
            "-Xcc", f"-fmodule-map-file={module_map}", "-Xcc", f"-I{repository / 'Tests/SharedFrameFixture/include'}",
            "-framework", "XCTest", "-Xlinker", "-rpath", "-Xlinker", frameworks,
            sources / "Main.swift", *objects, "-o", executable,
        ], check=True, cwd=repository)
        subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", app], check=True)
        subprocess.run([executable], check=True, timeout=75)


if __name__ == "__main__":
    main()
