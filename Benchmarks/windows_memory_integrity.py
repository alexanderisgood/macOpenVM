# SPDX-License-Identifier: Apache-2.0
"""Summarize completed WindowsMemoryIntegrity.ps1 trials from the same disposable VM."""
import argparse
import json
import re
import statistics
from pathlib import Path

PHASES = ("baseline", "nested", "hvci")
CPU_RECORD = re.compile(r"pixels=(\d+) frequency=(\d+) ticks=(\d+) checksum=(\d+)")
GPU_KEYS = ("primaryWidth", "primaryHeight", "primaryRefreshHz", "renderWidth",
            "renderHeight", "adapterVendor", "adapterDevice", "swapchainFormat")


def read(path):
    data = path.read_bytes()
    return data.decode("utf-16" if data.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig").strip()


def summary(values):
    return {"trials": values, "mean": statistics.mean(values), "sampleVariance": statistics.variance(values),
            "sampleSD": statistics.stdev(values)}


def measure(directory, repeats, driver_hash):
    phase = directory.name
    state = json.loads(read(directory / "state.json"))
    if (state["phase"] != phase or state["secureBoot"] is not True or state["driverSigned"] is not True
            or state["driverState"] != "Running" or state["deviceError"] != 0
            or state["driverSHA256"].lower() != driver_hash or set(state["architecture"]) != {12}):
        raise ValueError(f"{phase}: Secure Boot, ARM64 or the qualified graphics driver was not verified")
    if state["vbs"] not in (0, 1, 2) or not isinstance(state["running"], list):
        raise ValueError(f"{phase}: DeviceGuard state unavailable")
    if phase == "hvci":
        if state["vbs"] != 2 or 2 not in state["running"]:
            raise ValueError("DeviceGuard did not attest running HVCI")
    elif state["vbs"] != 0 or 2 in state["configured"] or 2 in state["running"]:
        raise ValueError(f"{phase}: the control requires both VBS and HVCI to be off")
    cpu_rate, fps, frame_ms = [], [], []
    settings = None
    for trial in range(repeats + 1):
        record = CPU_RECORD.fullmatch(read(directory / f"cpu-{trial}.txt"))
        if record is None:
            raise ValueError(f"{phase}: incomplete CPU output in trial {trial}")
        pixels, frequency, ticks, checksum = map(int, record.groups())
        if (pixels, checksum) != (3456 * 2234 * 50, 1654771679339254272) or min(frequency, ticks) < 1:
            raise ValueError(f"{phase}: invalid CPU timing or checksum in trial {trial}")
        output = read(directory / f"gpu-{trial}.txt")
        gpu = {key: int(val, 16) for key, val in re.findall(r"^(\w+)=(0x[\dA-Fa-f]+)\s*$", output, re.M)}
        mode = tuple(gpu[key] for key in GPU_KEYS)
        if (gpu["fixturePassed"] != 1 or gpu["flipPresent"] != 0 or gpu["requestedAdapter"] != 0
                or gpu["shaderDraw"] != 0 or (gpu["adapterVendor"], gpu["adapterDevice"]) != (0x1AF4, 0x1050)
                or gpu["presentElapsedMs"] < 8000 or gpu["successfulPresents"] < 1):
            raise ValueError(f"{phase}: failed GPU validation in trial {trial}")
        if settings is not None and settings != mode:
            raise ValueError(f"{phase}: display settings changed in trial {trial}")
        settings = mode
        if trial:
            cpu_rate.append(pixels * frequency / ticks / 1e6)
            frame_ms.append(gpu["presentElapsedMs"] / gpu["successfulPresents"])
            fps.append(1000 / frame_ms[-1])
    return {"state": state, "graphics": dict(zip(GPU_KEYS, settings)), "cpuMpixelPerSecond": summary(cpu_rate),
            "gpuFramesPerSecond": summary(fps), "gpuMeanMsPerPresent": summary(frame_ms)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="Directory with baseline, nested and hvci subdirectories")
    parser.add_argument("--repeats", type=int, default=5, choices=range(3, 31), metavar="3-30")
    args = parser.parse_args()
    manifest = Path(__file__).resolve().parents[1] / "build/guest-tools/manifest.json"
    profile = json.loads(manifest.read_text())
    driver_hash = profile["accelerated"]["files"]["drivers/graphics/viogpu3d.sys"]
    results = {p: measure(args.directory / p, args.repeats, driver_hash) for p in PHASES}
    control = results["baseline"]
    for phase in PHASES[1:]:
        result = results[phase]
        if (result["graphics"] != control["graphics"] or result["state"]["build"] != control["state"]["build"]):
            raise ValueError(f"{phase}: Windows build or graphics settings changed")
    if len({r["state"]["bootTimeUTC"] for r in results.values()}) != len(results):
        raise ValueError("Each phase must have a distinct Windows boot")
    changes = {}
    for reference, measured in (("baseline", "nested"), ("nested", "hvci"), ("baseline", "hvci")):
        changes[f"{measured}_vs_{reference}"] = {
            key: 100 * (results[measured][key]["mean"] / results[reference][key]["mean"] - 1)
            for key in ("cpuMpixelPerSecond", "gpuFramesPerSecond", "gpuMeanMsPerPresent")
        }
    print(json.dumps({"phases": results, "percentChangeOfMeans": changes}, indent=2))


if __name__ == "__main__":
    main()
