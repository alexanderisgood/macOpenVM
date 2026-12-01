#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build the optional native DXIL compiler for the Direct3D 12 experiment."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import re
import shlex
import subprocess
import tarfile
import tempfile


REVISION = "647b0020ba5764e5593b12407afd76964fa11e20"
ARCHIVE_BYTES = 805758
ARCHIVE_SHA256 = "3424276c01a75faf2ebda50c3476ce6c98388f59b2acf033c1a82cc0077e5c33"
# The 64 headers in mingw-directx-headers at 9df86f2341616ef1888ae59919feaa6d4fad693d.
DIRECTX_HEADERS_SHA256 = "f679883dcf35e0d99df59cd8f2e50ae1792e72c62cdd88495e7ba2fb0188d81f"
OUTPUT_NAME = "libairconv-dxil.dylib"
EXPORT = "_mvo_compile_dxil_compute"
SOURCE_ROOTS = (("include",), ("libs", "DXBCParser"), ("src", "airconv"))


def sha(data):
    return hashlib.sha256(data).hexdigest()


def verified_sources(archive, target):
    with archive.open("rb") as stream:
        contents = stream.read(ARCHIVE_BYTES + 1)
    if len(contents) != ARCHIVE_BYTES or sha(contents) != ARCHIVE_SHA256:
        raise ValueError("The source archive does not match the pinned DXMT revision")
    with tarfile.open(fileobj=io.BytesIO(contents), mode="r:gz") as entries:
        for member in entries:
            path = PurePosixPath(member.name)
            relative = path.parts[1:]
            if not relative or not any(relative[:len(prefix)] == prefix for prefix in SOURCE_ROOTS):
                continue
            if path.parts[0] != "dxmt-" + REVISION or ".." in relative or not member.isfile():
                if member.isdir():
                    continue
                raise ValueError(f"Unexpected member in DXMT source: {member.name}")
            destination = target.joinpath(*relative)
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(entries.extractfile(member).read())


def checked_header_paths(source, canonical_source, build):
    directx = canonical_source / "include/native/directx"
    headers = sorted(path for path in directx.rglob("*")
                     if path.is_file() and path.suffix in (".h", ".inl"))
    receipt = "".join(f"{path.relative_to(directx).as_posix()} {sha(path.read_bytes())}\n"
                      for path in headers)
    if len(headers) != 64 or sha(receipt.encode()) != DIRECTX_HEADERS_SHA256:
        raise ValueError("The DirectX headers differ from the compiler's locked submodule")
    generated = build / "src/airconv/darwin/libairconv.a.p"
    for name in ("air_msad", "air_samplepos", "air_tessellation"):
        relative = Path("src/airconv/shaders") / (name + ".metal")
        if ((source / relative).read_bytes() != (canonical_source / relative).read_bytes()
                or not (generated / (name + ".h")).is_file()):
            raise ValueError(f"Rebuild the missing or mismatched Metal helper {name}")
    options = json.loads((build / "meson-info/intro-buildoptions.json").read_text())
    llvm = next(Path(row["value"]) for row in options if row["name"] == "native_llvm_path")
    return (
        source / "include", source / "include/native/windows", directx, source / "libs",
        source / "src/airconv", generated, llvm / "include",
    )


def cpp_sources(source, relative):
    directory = source / relative
    source_list = (directory / "meson.build").read_text().split("])", 1)[0]
    return [directory / name for name in re.findall(r"'([A-Za-z0-9_./-]+\.cpp)'", source_list)]


def build_compiler(archive, canonical_source, canonical_build, output, graphics=False):
    if output.name != OUTPUT_NAME or output.exists() or output.is_symlink():
        raise ValueError(f"Choose a new path ending in {OUTPUT_NAME}")
    output.parent.mkdir(parents=True, exist_ok=True)
    compiler = subprocess.check_output(["/usr/bin/xcrun", "--find", "clang++"], text=True).strip()
    sdk = subprocess.check_output(
        ["/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    ninja = (canonical_build / "build.ninja").read_text()
    target = ninja.partition("build src/airconv/darwin/airconv:")[2]
    link_recipe = re.search(r"\n LINK_ARGS = (.*)", target)
    if not link_recipe:
        raise ValueError("Build the baseline native DXMT AIR converter first")
    link = [flag for flag in shlex.split(link_recipe[1]) if flag != "libs/DXBCParser/libDXBCParser.a"]
    benchmarks = Path(__file__).resolve().parents[1] / "Benchmarks"
    bridges = [benchmarks / "DxilComputeCompiler.cpp"]
    exports = [EXPORT]
    if graphics:
        bridges.append(benchmarks / "DxilGraphicsCompiler.cpp")
        exports.append("_mvo_compile_dxil_graphics")

    with tempfile.TemporaryDirectory(prefix="macopenvm-dxil-", dir=output.parent) as directory:
        stage = Path(directory)
        source = stage / "dxmt"
        verified_sources(archive, source)
        flags = [
            "-std=c++20", "-O1", "-DNDEBUG", "-fblocks", "-fno-exceptions", "-fno-rtti",
            "-DDXMT_NATIVE=1", "-DDXMT_PAGE_SIZE=4096", "-DNOMINMAX", "-D_WIN32_WINNT=0xa00",
            "-Wno-extern-c-compat", "-Wno-deprecated-declarations", "-Wno-unknown-pragmas",
            "-mmacos-version-min=26.0", "-isysroot", sdk, f"-ffile-prefix-map={source}=DXMT/{REVISION}",
        ]
        for header in checked_header_paths(source, canonical_source, canonical_build):
            flags.extend(("-I", header))

        def compile_object(path):
            destination = stage / (path.relative_to(source).as_posix().replace("/", "__") + ".o")
            parser_flags = ["-fexceptions"] if path.parent.name == "DXBCParser" else []
            subprocess.run([compiler, *flags, *parser_flags, "-c", path, "-o", destination], check=True)
            return destination

        translation = cpp_sources(source, "src/airconv") + cpp_sources(source, "libs/DXBCParser")
        with ThreadPoolExecutor(max_workers=2) as workers:
            objects = list(workers.map(compile_object, translation))
        product = stage / OUTPUT_NAME
        subprocess.run([
            compiler, "-isysroot", sdk, "-std=c++20", "-Wall", "-Wextra", "-Werror",
            "-I", source / "src/airconv", "-dynamiclib",
            *(f"-Wl,-exported_symbol,{name}" for name in exports),
            "-install_name", "@loader_path/" + OUTPUT_NAME, *bridges, *objects, *link, "-o", product,
        ], check=True)
        subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", product], check=True)
        subprocess.run(["/usr/bin/codesign", "--verify", "--strict", product], check=True)
        actual_exports = subprocess.check_output(["/usr/bin/nm", "-gUj", product], text=True).splitlines()
        if sorted(actual_exports) != exports:
            raise ValueError("Unexpected native DXIL compiler exports")
        product.rename(output)
    return {"upstreamRevision": REVISION, "sha256": sha(output.read_bytes()),
            "compiledSourceFiles": len(translation), "exports": exports}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--dxmt-source", type=Path, required=True, help="Baseline native DXMT source directory")
    parser.add_argument("--dxmt-build", type=Path, required=True, help="Existing baseline native DXMT Meson build")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--graphics", action="store_true", help="Include the optional vertex and pixel compiler")
    arguments = parser.parse_args()
    try:
        result = build_compiler(arguments.archive.resolve(), arguments.dxmt_source.resolve(),
                                arguments.dxmt_build.resolve(), arguments.output.absolute(), graphics=arguments.graphics)
    except (OSError, ValueError, StopIteration, subprocess.CalledProcessError) as error:
        parser.exit(1, f"DXIL compiler build failed: {error}\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
