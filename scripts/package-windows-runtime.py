#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage the reviewed accelerated Windows runtime for relocation testing."""

import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile


LOAD_COMMANDS = {
    "LC_LOAD_DYLIB",
    "LC_LOAD_WEAK_DYLIB",
    "LC_REEXPORT_DYLIB",
    "LC_LOAD_UPWARD_DYLIB",
    "LC_LAZY_LOAD_DYLIB",
}
LOADER_PREFIX = "@loader_path/"
# The accelerated GPU uses 4 KiB IPA granules through Hypervisor.framework.
MINIMUM_ACCELERATED_HOST_MAJOR = 26
LEGACY_HOST_MAJOR = 27
EPOXY = "libepoxy.0.dylib"
EGL = "libEGL.dylib"
ANGLE_LOADS = {
    EPOXY: (EGL, "libGLESv2.dylib"),
    EGL: ("libGLESv2.dylib",),
}
REQUIRED_FILES = {
    "qemu-system-aarch64": "qemu",
    "swtpm": "executable",
    "virgl_render_server": "executable",
    "firmware-code-64m.fd": "data",
    "en-us": "data",
    "en-gb": "data",
    EGL: "library",
    EPOXY: "library",
    "libGLESv2.dylib": "library",
    "libdxmt-native.dylib": "library",
}
SECURE_BOOT_SEED = "windows-secure-boot.json"
SECURE_BOOT_LICENSE = "Microsoft-Secure-Boot-LICENSE.txt"
SECURE_BOOT_FILES = {
    SECURE_BOOT_SEED: (18446, "3ac78c5c1963e58d8c32006ca985648aed345f8b224d0539adaff18a9f03275d"),
    SECURE_BOOT_LICENSE: (2716, "840a8918b28ff140fa720bd3d1b4845a74047914d16883ea74df6977234845fb"),
}
VULKAN_ICD = "KosmicKrisp_icd.json"
VULKAN_ICD_BYTES = (b'{\n  "file_format_version": "1.0.0",\n  "ICD": {\n'
                    b'    "api_version": "1.4.0",\n'
                    b'    "library_path": "./libmacopenvm-vulkan-kosmickrisp.dylib"\n  }\n}\n')
VULKAN_LIBRARIES = ("libvulkan.1.dylib", "libmacopenvm-vulkan-kosmickrisp.dylib", "libSPIRV-Tools.dylib")
VULKAN_RENDERER = {"virgl_render_server": "executable", "libvirglrenderer.1.dylib": "library"}
VULKAN_IMAGES = {**VULKAN_RENDERER, **dict.fromkeys(VULKAN_LIBRARIES, "library")}


def secure_boot_entries():
    return {name: {"kind": "data", "bytes": size, "sha256": sha256,
                   "sourceSHA256": sha256, "imports": []}
            for name, (size, sha256) in SECURE_BOOT_FILES.items()}


def vulkan_icd_entry():
    checksum = hashlib.sha256(VULKAN_ICD_BYTES).hexdigest()
    return {"kind": "data", "bytes": len(VULKAN_ICD_BYTES), "sha256": checksum,
            "sourceSHA256": checksum, "imports": []}


def run(*arguments):
    return subprocess.check_output(arguments, text=True)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def macho(path):
    if run("/usr/bin/lipo", "-archs", path).strip() != "arm64":
        raise ValueError(f"Expected a thin ARM64 image: {path.name}")
    imports, rpaths, ids = [], [], []
    command = ""
    for line in run("/usr/bin/otool", "-l", path).splitlines():
        key, _, value = line.strip().partition(" ")
        if key == "cmd":
            command = value
        elif key == "name" and command in LOAD_COMMANDS:
            imports.append(value.rsplit(" (offset ", 1)[0])
        elif key == "path" and command == "LC_RPATH":
            rpaths.append(value.rsplit(" (offset ", 1)[0])
        elif key == "name" and command == "LC_ID_DYLIB":
            ids.append(value.rsplit(" (offset ", 1)[0])
    return imports, rpaths, ids


def minimum_host_major(path):
    commands = run("/usr/bin/vtool", "-show-build", path)
    platforms = re.findall(r"^\s*platform (\S+)\s*$", commands, re.MULTILINE)
    versions = re.findall(r"^\s*minos (\d+)\.(\d+)(?:\.(\d+))?\s*$", commands, re.MULTILINE)
    if platforms != ["MACOS"] or len(versions) != 1:
        raise ValueError(f"Expected one macOS deployment target: {path.name}")
    major, minor, patch = (int(part or "0") for part in versions[0])
    # The launcher admits whole major versions. Round up for a later point release.
    return major + int(bool(minor or patch))


def checked_copy(source, target, sha256, byte_count):
    if source.is_symlink() or not source.is_file() or source.stat().st_size != byte_count:
        raise ValueError(f"Unexpected input file: {target.name}")
    shutil.copyfile(source, target)
    if digest(target) != sha256:
        raise ValueError(f"Input checksum mismatch: {target.name}")


def verified_manifest(root):
    descriptor = root / "runtime-manifest.json"
    if root.is_symlink() or descriptor.is_symlink() or not descriptor.is_file():
        raise ValueError("Choose a staged runtime directory")
    if not 0 < descriptor.stat().st_size <= 65536:
        raise ValueError("Unexpected runtime manifest size")
    manifest = json.loads(descriptor.read_bytes())
    rows = manifest["files"]
    if manifest["schemaVersion"] != 1 or not len(REQUIRED_FILES) <= len(rows) <= 38:
        raise ValueError("Unsupported runtime manifest")
    if any(rows.get(name, {}).get("kind") != kind for name, kind in REQUIRED_FILES.items()):
        raise ValueError("Required Windows runtime assets are missing")
    if rows.keys() & SECURE_BOOT_FILES.keys() and any(
        rows.get(name) != entry for name, entry in secure_boot_entries().items()
    ):
        raise ValueError("Windows Secure Boot defaults or license do not match Microsoft v1.7.2")
    vulkan = manifest.get("experimentalVulkan", False)
    vulkan_assets = {VULKAN_ICD, *VULKAN_LIBRARIES}
    if type(vulkan) is not bool or (rows.keys() & vulkan_assets != (vulkan_assets if vulkan else set())):
        raise ValueError("Windows Vulkan runtime is incomplete")
    if vulkan and (rows.get(VULKAN_ICD) != vulkan_icd_entry() or any(
        rows.get(name, {}).get("kind") != kind for name, kind in
        VULKAN_IMAGES.items()
    )):
        raise ValueError("Unexpected Windows Vulkan runtime assets")
    if {path.name for path in root.iterdir()} != set(rows) | {descriptor.name}:
        raise ValueError("Runtime directory differs from its manifest")
    library_paths = set()
    for name, row in rows.items():
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,95}", name):
            raise ValueError("Invalid runtime filename")
        if row["kind"] == "library" and name.endswith(".dylib"):
            library_paths.add(LOADER_PREFIX + name)
        elif name not in REQUIRED_FILES and name not in SECURE_BOOT_FILES and name != VULKAN_ICD:
            raise ValueError(f"Unexpected runtime file {name}")
    required_host = MINIMUM_ACCELERATED_HOST_MAJOR
    for name, row in rows.items():
        path = root / name
        if (path.is_symlink() or not path.is_file() or path.stat().st_size != row["bytes"]
                or digest(path) != row["sha256"]):
            raise ValueError(f"Runtime checksum mismatch: {name}")
        if row["kind"] != "data":
            imports, rpaths, ids = macho(path)
            if (imports != row["imports"] or rpaths
                    or ids != ([LOADER_PREFIX + name] if row["kind"] == "library" else [])
                    or any(p not in library_paths and not p.startswith(("/usr/lib/", "/System/Library/"))
                           for p in imports)):
                raise ValueError(f"Unexpected runtime library dependency: {name}")
            run("/usr/bin/codesign", "--verify", "--strict", path)
            required_host = max(required_host, minimum_host_major(path))
            if vulkan and name in VULKAN_RENDERER and b"@loader_path/libvulkan.1.dylib\0" not in path.read_bytes():
                raise ValueError(f"Apply the bundled Venus loader patch to {name}")
    if "minimumHostMajorVersion" in manifest:
        if manifest["minimumHostMajorVersion"] != required_host:
            raise ValueError("Runtime deployment target differs from its manifest")
    elif required_host > LEGACY_HOST_MAJOR:
        raise ValueError("The runtime deployment target requires an updated manifest")
    return manifest


def bundle(source, destination, secure_boot_defaults=None, experimental_vulkan=None):
    original = verified_manifest(source)
    expected = original
    secure_boot_sources = {}
    if secure_boot_defaults is not None:
        secure_boot_sources = {
            SECURE_BOOT_SEED: secure_boot_defaults,
            SECURE_BOOT_LICENSE: Path(__file__).resolve().parents[1] / "packaging" / SECURE_BOOT_LICENSE,
        }
        for name, path in secure_boot_sources.items():
            size, sha256 = SECURE_BOOT_FILES[name]
            if path.is_symlink() or not path.is_file() or path.stat().st_size != size or digest(path) != sha256:
                raise ValueError(f"Unexpected input file: {name}")
        expected = {**original, "files": {**original["files"], **secure_boot_entries()}}
    current = verified_manifest(destination) if destination.exists() or destination.is_symlink() else None
    if experimental_vulkan is None and current == expected:
        destination.chmod(0o755)
        (destination / "runtime-manifest.json").chmod(0o444)
        return
    with tempfile.TemporaryDirectory(prefix=".runtime-bundle-", dir=destination.parent) as staging:
        staged = Path(staging) / "next"
        shutil.copytree(source, staged)
        if expected != original:
            for name, path in secure_boot_sources.items():
                size, sha256 = SECURE_BOOT_FILES[name]
                target = staged / name
                checked_copy(path, target, sha256, size)
                target.chmod(0o444)
        if experimental_vulkan is not None:
            if experimental_vulkan.is_symlink() or not experimental_vulkan.is_dir():
                raise ValueError("Choose a relocated Vulkan renderer directory")
            rows = {**expected["files"]}
            for name, kind in VULKAN_IMAGES.items():
                path = experimental_vulkan / name
                target = staged / name
                if path.is_symlink() or not path.is_file():
                    raise ValueError(f"Unexpected Vulkan input file: {name}")
                size = path.stat().st_size
                if not 0 < size <= 134_217_728:
                    raise ValueError(f"Unexpected Vulkan input file: {name}")
                checksum = digest(path)
                target.unlink(missing_ok=True)
                checked_copy(path, target, checksum, size)
                target.chmod(0o555 if kind == "executable" else 0o444)
                imports, _, _ = macho(target)
                rows[name] = {"kind": kind, "bytes": size, "sha256": checksum,
                              "sourceSHA256": checksum, "imports": imports}
            icd = staged / VULKAN_ICD
            icd.unlink(missing_ok=True)
            icd.write_bytes(VULKAN_ICD_BYTES)
            icd.chmod(0o444)
            rows[VULKAN_ICD] = vulkan_icd_entry()
            expected = {**expected, "files": rows, "experimentalVulkan": True,
                        "minimumHostMajorVersion": max(MINIMUM_ACCELERATED_HOST_MAJOR, *(
                            minimum_host_major(staged / name) for name, row in rows.items()
                            if row["kind"] != "data"))}
        if expected != original:
            descriptor = staged / "runtime-manifest.json"
            descriptor.chmod(0o644)
            descriptor.write_text(json.dumps(expected, indent=2, sort_keys=True) + "\n")
        if verified_manifest(staged) != expected:
            raise ValueError("Runtime changed between verification and copy")
        if current == expected:
            return
        staged.chmod(0o755)
        (staged / "runtime-manifest.json").chmod(0o444)
        previous = Path(staging) / "previous"
        if destination.exists():
            destination.rename(previous)
        try:
            staged.rename(destination)
        except OSError:
            if previous.exists():
                previous.rename(destination)
            raise


def expanded_bottle_path(path):
    if path.startswith("@@HOMEBREW_PREFIX@@/"):
        return "/opt/homebrew/" + path.removeprefix("@@HOMEBREW_PREFIX@@/")
    if path.startswith("@@HOMEBREW_CELLAR@@/"):
        return "/opt/homebrew/Cellar/" + path.removeprefix("@@HOMEBREW_CELLAR@@/")
    return path


def relocate(path, row, aliases, system_imports, entitlements):
    imports, rpaths, ids = macho(path)
    reviewed_imports = [expanded_bottle_path(name) for name in imports]
    if reviewed_imports != row["imports"] or len(ids) != (row["kind"] == "library"):
        raise ValueError(f"Unexpected load commands: {path.name}")
    expected = []
    changes = []
    for original, name in zip(imports, reviewed_imports, strict=True):
        if name in system_imports:
            expected.append(name)
        elif name in aliases:
            relative = LOADER_PREFIX + aliases[name]
            expected.append(relative)
            changes += ["-change", original, relative]
        else:
            raise ValueError(f"Unreviewed import in {path.name}: {name}")
    for value in dict.fromkeys(rpaths):
        changes += ["-delete_rpath", value]
    library_id = [LOADER_PREFIX + path.name] if ids else []
    if library_id:
        changes += ["-id", library_id[0]]
    if changes:
        run("/usr/bin/install_name_tool", *changes, path)
    signature = ["--entitlements", entitlements] if row["kind"] == "qemu" else []
    path.chmod(0o755 if row["kind"] != "library" else 0o644)
    run("/usr/bin/codesign", "--force", "--sign", "-", *signature, path)
    run("/usr/bin/codesign", "--verify", "--strict", path)
    if macho(path) != (expected, [], library_id):
        raise ValueError(f"Unexpected relocated load commands: {path.name}")
    return expected


def stage(cli, replacements, destination):
    if destination.exists() or destination.is_symlink():
        raise ValueError("Choose a new runtime package destination")
    plan = json.loads(run(cli, "windows-runtime-build-inputs"))
    if plan["schemaVersion"] != 1:
        raise ValueError("Unsupported runtime build inputs")
    rows = plan["files"]
    names = {row["name"] for row in rows}
    if not replacements.keys() <= names or len(names) != len(rows) or any(
        not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,95}", name) for name in names
    ):
        raise ValueError("Invalid runtime filename set")
    aliases = {alias: row["name"] for row in rows for alias in row["aliases"]}
    if len(aliases) != sum(len(row["aliases"]) for row in rows):
        raise ValueError("Runtime import aliases overlap")
    system_imports = set(plan["systemImports"])
    if any(not name.startswith(("/usr/lib/", "/System/Library/")) for name in system_imports):
        raise ValueError("Unexpected system library path")

    with tempfile.TemporaryDirectory(prefix=".runtime-stage-", dir=destination.parent) as staging:
        root = Path(staging) / "runtime"
        root.mkdir(mode=0o700)
        entitlements = Path(staging) / "hypervisor.plist"
        entitlements.write_bytes(plistlib.dumps({"com.apple.security.hypervisor": True}))
        records = {}
        required_host = MINIMUM_ACCELERATED_HOST_MAJOR
        for row in rows:
            source = Path(row["source"])
            target = root / row["name"]
            expected = row["sha256"]
            byte_count = row["byteCount"]
            if target.name in replacements:
                source, expected = replacements[target.name]
                byte_count = source.stat().st_size
            checked_copy(source, target, expected, byte_count)
            if target.name in ANGLE_LOADS:
                image = target.read_bytes()
                for name in ANGLE_LOADS[target.name]:
                    if (LOADER_PREFIX + name).encode() + b"\0" not in image:
                        raise ValueError(f"Apply the relocatable ANGLE loader patch for {target.name}")
            if row["kind"] == "data":
                imports = []
                target.chmod(0o444)
            else:
                imports = relocate(target, row, aliases, system_imports, entitlements)
                required_host = max(required_host, minimum_host_major(target))
                target.chmod(0o555 if row["kind"] != "library" else 0o444)
            records[target.name] = {
                "kind": row["kind"],
                "bytes": target.stat().st_size,
                "sha256": digest(target),
                "sourceSHA256": expected,
                "imports": imports,
            }
        manifest = {"schemaVersion": 1, "minimumHostMajorVersion": required_host, "files": records}
        descriptor = root / "runtime-manifest.json"
        descriptor.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        descriptor.chmod(0o444)
        root.chmod(0o755)
        if destination.exists() or destination.is_symlink():
            raise ValueError("Runtime destination appeared during assembly")
        root.rename(destination)
    print(f"Staged {len(records)} verified runtime assets in {destination}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_mutually_exclusive_group(required=True)
    actions.add_argument("--cli", type=Path, help="Stage from the current macopenvm CLI catalogue")
    actions.add_argument("--bundle-from", type=Path, help="Copy a staged and verified runtime")
    actions.add_argument("--verify", type=Path, help="Verify a staged or bundled runtime")
    parser.add_argument("--epoxy", type=Path, help="Patched native libepoxy build")
    parser.add_argument("--epoxy-sha256")
    parser.add_argument("--egl", type=Path, help="Patched ANGLE EGL build")
    parser.add_argument("--egl-sha256")
    parser.add_argument("--output", type=Path, help="Staging or bundle destination")
    parser.add_argument("--secure-boot-defaults", type=Path,
                        help="Include the pinned ARM64 LegacyFirmwareDefaults JSON in the bundle")
    parser.add_argument("--experimental-vulkan", type=Path,
                        help="Include the relocated Venus renderer, Vulkan loader and KosmicKrisp from this directory")
    parser.add_argument("--replacement", action="append", nargs=3, default=[],
                        metavar=("FILE", "SHA256", "INPUT"),
                        help="Stage a pinned replacement with the same reviewed imports")
    parser.add_argument("--print-host-major", action="store_true", help="Print the verified macOS requirement")
    arguments = parser.parse_args()
    if arguments.print_host_major and not arguments.verify:
        parser.error("--print-host-major requires --verify")
    if arguments.secure_boot_defaults and not arguments.bundle_from:
        parser.error("--secure-boot-defaults requires --bundle-from")
    if arguments.experimental_vulkan and not arguments.bundle_from:
        parser.error("--experimental-vulkan requires --bundle-from")
    try:
        if arguments.verify:
            manifest = verified_manifest(arguments.verify)
            if arguments.print_host_major:
                print(manifest.get("minimumHostMajorVersion", LEGACY_HOST_MAJOR))
        elif arguments.bundle_from and arguments.output:
            bundle(arguments.bundle_from, arguments.output, arguments.secure_boot_defaults,
                   arguments.experimental_vulkan)
        elif all((arguments.cli, arguments.output, arguments.egl, arguments.epoxy,
                  arguments.egl_sha256, arguments.epoxy_sha256)):
            replacements = {
                EGL: (arguments.egl.absolute(), arguments.egl_sha256),
                EPOXY: (arguments.epoxy.absolute(), arguments.epoxy_sha256),
            }
            for name, sha256, source in arguments.replacement:
                if name in replacements or not re.fullmatch("[a-f0-9]{64}", sha256):
                    raise ValueError(f"Invalid replacement for {name}")
                replacements[name] = (Path(source).absolute(), sha256)
            stage(arguments.cli.absolute(), replacements, arguments.output.absolute())
        else:
            parser.error("Staging requires both patched libraries, their hashes, and an output")
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Windows runtime packaging failed: {error}\n")


if __name__ == "__main__":
    main()
