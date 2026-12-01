#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Move a staged runtime, boot a diskless offline VM, and verify its loaded images."""

import argparse
import ctypes
import json
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time


def wait_for(path, process):
    deadline = time.monotonic() + 8
    while not path.exists():
        if process.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError(f"Could not start {path.name}")
        time.sleep(0.02)


def monitor(path, image):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(8)
        connection.connect(str(path))
        with connection.makefile("rwb", buffering=0) as stream:
            def response():
                line = stream.readline()
                if not line:
                    raise RuntimeError("QEMU monitor closed early")
                return json.loads(line)

            def command(name, **arguments):
                stream.write(json.dumps({"execute": name, "arguments": arguments}).encode() + b"\n")
                while True:
                    result = response()
                    if "error" in result:
                        raise RuntimeError(f"{name}: {result['error']}")
                    if "return" in result:
                        return result["return"]

            if "QMP" not in response():
                raise RuntimeError("Missing QEMU monitor greeting")
            command("qmp_capabilities")
            status = command("query-status")
            tpm = command("query-tpm")
            if not status["running"] or [entry["id"] for entry in tpm] != ["tpm0"]:
                raise RuntimeError("HVF guest or virtual TPM failed to initialize")
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                command("screendump", filename=str(image), format="ppm")
                header = image.read_bytes().split(b"\n", 3)
                if len(header) == 4 and header[0] == b"P6" and any(header[3]):
                    break
                time.sleep(0.1)
            else:
                raise RuntimeError("EFI produced no readable graphics")
            command("quit")
            return {"qmp": status["status"], "tpm": tpm[0]["id"], "display": header[1].decode()}


def verify_loaded_images(log, runtime):
    images = set(re.findall(r"^dyld\[\d+\]:\s+<[^>]+> (.+)$", log, flags=re.MULTILINE))
    local = {path for path in images if path.startswith(str(runtime) + "/")}
    outside = images - local
    unexpected = [path for path in outside if not path.startswith(("/usr/lib/", "/System/Library/"))]
    required = {str(runtime / name) for name in (
        "qemu-system-aarch64", "swtpm", "libvirglrenderer.1.dylib",
        "libepoxy.0.dylib", "libEGL.dylib", "libGLESv2.dylib", "libtpms.0.dylib",
    )}
    if unexpected or not required <= local:
        raise RuntimeError(f"Unexpected loader tree or missing images: {unexpected}, {required - local}")
    return len(local)


def run(runtime, work):
    dxmt = str(runtime / "libdxmt-native.dylib")
    environment = {
        "PATH": "/usr/bin:/bin",
        "HOME": str(work),
        "TMPDIR": str(work),
        "RENDER_SERVER_EXEC_PATH": str(runtime / "virgl_render_server"),
        "NPT_BACKEND": "dxmt",
        "NPT_D3D11_LIBRARY_PATH": dxmt,
        "NPT_DXGI_LIBRARY_PATH": dxmt,
        "NPT_D3D12_LIBRARY_PATH": dxmt,
        "DYLD_PRINT_LIBRARIES": "1",
    }
    # Exercise the renderer's runtime-loaded dylib by an absolute path derived
    # from the relocated directory, just as the render helper will receive it.
    library = ctypes.CDLL(dxmt)
    if not library.D3D11CreateDevice or not library.CreateDXGIFactory1:
        raise RuntimeError("The relocated DXMT has no D3D11/DXGI entry points")
    qmp, tpm, state = (work / name for name in ("qmp.sock", "tpm.sock", "tpm-state"))
    state.mkdir(mode=0o700)
    with (work / "tpm.log").open("w+") as tpm_log, (work / "qemu.log").open("w+") as qemu_log:
        children = []
        try:
            emulator = subprocess.Popen([
                runtime / "swtpm", "socket", "--tpm2", "--tpmstate", f"dir={state},mode=0600,lock",
                "--ctrl", f"type=unixio,path={tpm},mode=0600,terminate",
                "--flags", "startup-none", "--log", "file=-",
            ], cwd=work, env=environment, stdin=subprocess.DEVNULL, stdout=tpm_log, stderr=tpm_log)
            children.append(emulator)
            wait_for(tpm, emulator)
            guest = subprocess.Popen([
                runtime / "qemu-system-aarch64", "-no-user-config", "-nodefaults", "-nic", "none",
                "-machine", "virt-11.1,acpi=on,gic-version=3,secure=off,virtualization=off",
                "-accel", "hvf,ipa-granule=4k", "-cpu", "host", "-smp", "2", "-m", "1024",
                "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={runtime / 'firmware-code-64m.fd'}",
                "-device", f"uefi-vars-sysbus,jsonfile={work / 'vars.json'},size=262144",
                "-chardev", f"socket,id=chrtpm,path={tpm}", "-tpmdev", "emulator,id=tpm0,chardev=chrtpm",
                "-device", "tpm-tis-device,tpmdev=tpm0,ppi=on", "-display", "egl-headless,gl=es,damage-readback=on",
                "-device", "virtio-ramfb-gl,id=display0,disable-legacy=on,disable-modern=off,neptune=on,"
                           "blob=on,hostmem=1G,edid=on,max_outputs=1,xres=1024,yres=768,romfile=",
                "-k", runtime / "en-us", "-monitor", "none", "-serial", "none",
                "-qmp", f"unix:{qmp},server=on,wait=off",
            ], cwd=work, env=environment, stdin=subprocess.DEVNULL, stdout=qemu_log, stderr=qemu_log)
            children.append(guest)
            wait_for(qmp, guest)
            result = monitor(qmp, work / "frame.ppm")
            if guest.wait(timeout=5) or emulator.wait(timeout=5):
                raise RuntimeError("Unexpected QEMU or TPM exit")
            qemu_log.seek(0)
            tpm_log.seek(0)
            graphics = qemu_log.read()
            if "ANGLE Metal Renderer" not in graphics:
                raise RuntimeError("QEMU did not initialize ANGLE Metal")
            result["localImages"] = verify_loaded_images(graphics + tpm_log.read(), runtime)
            result["graphics"] = "EGL through ANGLE Metal"
            result["dxmtExports"] = ["D3D11CreateDevice", "CreateDXGIFactory1"]
            return result
        except Exception:
            for child in reversed(children):
                if child.poll() is None:
                    child.terminate()
            for child in children:
                child.wait(timeout=5)
            for log in (tpm_log, qemu_log):
                log.seek(0)
                print(log.read()[-3000:], file=sys.stderr)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime", type=Path, help="Output of package-windows-runtime.py")
    source = parser.parse_args().runtime.resolve(strict=True)
    if not (source / "runtime-manifest.json").is_file():
        parser.error("Select a staged Windows runtime")
    # Use the same volume, a short socket directory and a path containing spaces.
    with tempfile.TemporaryDirectory(prefix="mvo-winrt-", dir="/private/tmp") as directory:
        work = Path(directory)
        moved = work / "Relocated Windows Runtime"
        source.rename(moved)
        try:
            print(json.dumps(run(moved, work), sort_keys=True))
        finally:
            moved.rename(source)


if __name__ == "__main__":
    main()
