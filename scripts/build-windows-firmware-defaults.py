#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepare QEMU variable-store fixtures from Microsoft's pinned ARM64 defaults."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import struct
import tempfile
from uuid import UUID
from zipfile import ZipFile


RELEASE = "v1.7.2"
ASSET = "edk2-aarch64-secureboot-binaries.zip"
SOURCE = f"https://github.com/microsoft/secureboot_objects/releases/download/{RELEASE}/{ASSET}"
ARCHIVE_BYTES = 116_972
ARCHIVE_SHA256 = "e90e2e1c10d9ffbf793561a07a255bceb2befcad4861fbd06c3ef25608d54891"
PROFILES = ("MicrosoftOnly", "LegacyFirmwareDefaults")
GLOBAL_VARIABLE = "8be4df61-93ca-11d2-aa0d-00e098032b8c"
IMAGE_SECURITY_DATABASE = "d719b2cb-3d3a-4596-a3bc-dad00e67656f"
CERT_X509 = UUID("a5c059a1-94e4-4aa7-87b5-ab155c2bf072")
VARIABLES = (
    ("PK", "DefaultPk", GLOBAL_VARIABLE),
    ("KEK", "DefaultKek", GLOBAL_VARIABLE),
    ("db", "DefaultDb", IMAGE_SECURITY_DATABASE),
    ("dbx", "DefaultDbx", IMAGE_SECURITY_DATABASE),
)
CERTIFICATE_THUMBPRINTS = {
    "KEK": "459AB6FB5E284D272D5E3E6ABC8ED663829D632B",
    "db": "45A0FA32604773C82433C3B7D59E7466B3AC0C67",
}
AUTHENTICATED_RUNTIME_ATTRIBUTES = 0x27  # NV, boot services, runtime and time-based authentication


def signature_entries(data):
    entries = []
    offset = 0
    while offset < len(data):
        if len(data) - offset < 28:
            raise ValueError("Incomplete EFI signature list header")
        kind = UUID(bytes_le=data[offset : offset + 16])
        size, header_bytes, entry_bytes = struct.unpack_from("<III", data, offset + 16)
        start = offset + 28 + header_bytes
        stop = offset + size
        entry_region = stop - start
        if stop > len(data) or entry_bytes <= 16 or entry_region < entry_bytes or entry_region % entry_bytes:
            raise ValueError("Invalid EFI signature list geometry")
        for position in range(start, stop, entry_bytes):
            entries.append((kind, data[position + 16 : position + entry_bytes]))
        offset = stop
    if not entries:
        raise ValueError("The EFI signature database must contain entries")
    return entries


def read_database(package, profile, name, basename):
    member = f"{profile}/Firmware/{basename}"
    objects = package.getinfo(member + ".bin"), package.getinfo(member + ".json")
    if any(not 1 <= info.file_size <= 65_536 for info in objects):
        raise ValueError(f"Invalid database size in {profile}: {name}")
    contents = package.read(objects[0])
    metadata = json.loads(package.read(objects[1]))
    digest = hashlib.sha256(contents).hexdigest()
    entries = signature_entries(contents)
    published = metadata["signatureDatabase"]
    if digest.upper() != metadata["fileHash"] or len(entries) != len(published):
        raise ValueError(f"Database differs from the published manifest: {profile}/{name}")
    if name != "dbx":
        if any(kind != CERT_X509 for kind, _ in entries):
            raise ValueError(f"Unexpected certificate type in {profile}: {name}")
        thumbprints = {hashlib.sha1(cert).hexdigest().upper() for _, cert in entries}
        if thumbprints != {row["thumbprint"] for row in published}:
            raise ValueError(f"Certificate thumbprint mismatch in {profile}: {name}")
        if name in CERTIFICATE_THUMBPRINTS and CERTIFICATE_THUMBPRINTS[name] not in thumbprints:
            raise ValueError(f"Microsoft 2023 certificate missing from {profile}: {name}")
        if name == "PK" and len(entries) != 1:
            raise ValueError(f"Expected one Microsoft platform key in {profile}")
    return contents, {"sha256": digest, "entries": len(entries), "bytes": len(contents)}


def build(archive_path, output):
    if output.exists() or output.is_symlink():
        raise ValueError("Select a new firmware defaults output directory")
    with archive_path.open("rb") as archive:
        archive_bytes = archive.read(ARCHIVE_BYTES + 1)
    if len(archive_bytes) != ARCHIVE_BYTES or hashlib.sha256(archive_bytes).hexdigest() != ARCHIVE_SHA256:
        raise ValueError(f"Archive differs from Microsoft's published {RELEASE} ARM64 asset")
    manifest = {
        "schemaVersion": 1,
        "source": {"release": RELEASE, "url": SOURCE, "bytes": ARCHIVE_BYTES, "sha256": ARCHIVE_SHA256},
        "profiles": {},
    }
    seeds = {}
    with ZipFile(io.BytesIO(archive_bytes)) as package:
        for profile in PROFILES:
            variables, databases = [], {}
            for name, basename, namespace in VARIABLES:
                contents, databases[name] = read_database(package, profile, name, basename)
                variables.append({
                    "name": name, "guid": namespace, "attr": AUTHENTICATED_RUNTIME_ATTRIBUTES,
                    "data": contents.hex(),
                })
            seed = (json.dumps({"version": 2, "variables": variables}, indent=2) + "\n").encode()
            filename = profile + "-variables.json"
            seeds[filename] = seed
            manifest["profiles"][profile] = {
                "file": filename, "bytes": len(seed), "sha256": hashlib.sha256(seed).hexdigest(),
                "variables": databases,
            }
    if len({row["variables"]["dbx"]["sha256"] for row in manifest["profiles"].values()}) != 1:
        raise ValueError("The Microsoft profiles must use the same ARM64 revocation database")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="firmware-defaults-", dir=output.parent) as directory:
        staged = Path(directory) / "prepared"
        staged.mkdir()
        for name, contents in seeds.items():
            (staged / name).write_bytes(contents)
        (staged / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
        staged.rename(output)
    return manifest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--output", type=Path, default=Path("build/windows-firmware-defaults"))
    arguments = parser.parse_args()
    try:
        print(json.dumps(build(arguments.archive, arguments.output), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
