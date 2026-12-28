#!/usr/bin/env python3
"""Shared direct-loader HDD image and manifest utilities."""

import hashlib
import json
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parent.parent

PARTITION_OFFSET = 516096
EXPECTED_IMAGE_SIZE = 528482304
EXPECTED_PARTITION = (6, 1008, 1031184)
EXPECTED_VOLUME_ID = "3937-4D14"
DIRECT_PATHS = (
    "/boot/grub/i386-pc/undos_direct.mod",
    "/boot/direct/kernel.elf",
    "/boot/direct/hal_x86_old.elf",
)


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def run_bytes(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE).stdout


def repo_path(value):
    path = Path(value)
    if path.is_absolute() and path.parts[:2] == ("/", "src"):
        path = ROOT.joinpath(*path.parts[2:])
    elif not path.is_absolute():
        path = ROOT / path
    path = path.resolve(strict=True)
    if ROOT not in path.parents:
        raise ValueError(f"Input path is outside the task worktree: {path}")
    return path


def disk_identity(image):
    if image.is_symlink() or not image.is_file():
        raise ValueError(f"Image must be a regular non-symlink file: {image}")
    size = image.stat().st_size
    if size != EXPECTED_IMAGE_SIZE:
        raise ValueError(f"Unexpected image size: {size}")
    with image.open("rb") as source:
        mbr = source.read(512)
        source.seek(PARTITION_OFFSET)
        boot_sector = source.read(512)
        source.seek(0)
        boot_area = source.read(PARTITION_OFFSET)
    if len(mbr) != 512 or len(boot_sector) != 512:
        raise ValueError("Image or partition boot sector is truncated")
    partition = mbr[446:462]
    actual_partition = (
        partition[4],
        *struct.unpack_from("<II", partition, 8),
    )
    if partition[0] != 0x80 or actual_partition != EXPECTED_PARTITION:
        raise ValueError(f"Unexpected active partition geometry: {actual_partition}")
    if struct.unpack_from("<H", mbr, 510)[0] != 0xaa55:
        raise ValueError("Image has no valid MBR signature")
    serial = struct.unpack_from("<I", boot_sector, 39)[0]
    volume_id = f"{serial >> 16:04X}-{serial & 0xffff:04X}"
    if volume_id != EXPECTED_VOLUME_ID:
        raise ValueError(f"Unexpected FAT volume ID: {volume_id}")
    return {
        "image_size": size,
        "mbr_sha256": sha256_bytes(mbr),
        "boot_area_sha256": sha256_bytes(boot_area),
        "partition": {
            "type": actual_partition[0],
            "start_lba": actual_partition[1],
            "sectors": actual_partition[2],
        },
        "volume_id": volume_id,
    }


def require_exclusive_image_access(image):
    result = subprocess.run(
        ["lsof", "-t", "--", str(image)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if result.returncode == 0 and result.stdout.strip():
        raise ValueError(f"Image is open by another process: {image}")
    if result.returncode not in (0, 1):
        raise ValueError(f"Could not check for concurrent image use: {result.stderr}")


def mtools_spec(image):
    return f"{image}@@{PARTITION_OFFSET}"


def list_files(image):
    pending = ["/"]
    directories = set()
    files = set()
    while pending:
        directory = pending.pop()
        listing = run_bytes(
            "mdir", "-b", "-i", mtools_spec(image), f"::{directory}"
        )
        for raw in listing.decode("utf-8", "strict").splitlines():
            item = raw.strip()
            if not item.startswith("::/"):
                raise ValueError(f"Unexpected mtools path: {item!r}")
            path = item[2:]
            if path.endswith("/"):
                path = path.rstrip("/")
                if path not in directories:
                    directories.add(path)
                    pending.append(path)
            else:
                files.add(path)
    return directories, files


def inventory(image):
    directories, files = list_files(image)
    hashes = {}
    for path in sorted(files):
        data = run_bytes("mtype", "-i", mtools_spec(image), f"::{path}")
        hashes[path] = {"sha256": sha256_bytes(data), "size": len(data)}
    return directories, hashes


def read_manifest_inputs(kernel_manifest_path, direct_manifest_path):
    kernel_manifest = json.loads(kernel_manifest_path.read_text())
    direct_manifest = json.loads(direct_manifest_path.read_text())
    if (direct_manifest.get("schema_version") not in (1, 2)
            or direct_manifest.get("target") != "i386-pc"
            or direct_manifest.get("grub_version") != "2.14"
            or not direct_manifest.get("verified")):
        raise ValueError("Direct-loader manifest is not verified for GRUB 2.14")
    module = repo_path(direct_manifest["artifact"]["path"])
    kernel = repo_path(kernel_manifest["files"]["boot/kernel.elf"])
    hal = repo_path(kernel_manifest["files"]["boot/hal_x86_old.elf"])
    for path, expected in (
        (module, direct_manifest["artifact"]["sha256"]),
        (kernel, direct_manifest["inputs"]["kernel_sha256"]),
        (hal, direct_manifest["inputs"]["hal_sha256"]),
    ):
        if sha256_file(path) != expected:
            raise ValueError(f"Manifest hash mismatch: {path}")
    return module, kernel, hal, {
        "module": direct_manifest["artifact"]["sha256"],
        "kernel": direct_manifest["inputs"]["kernel_sha256"],
        "hal": direct_manifest["inputs"]["hal_sha256"],
        "build_manifests": {
            "kernel": {
                "path": kernel_manifest_path.resolve().relative_to(ROOT).as_posix(),
                "sha256": sha256_file(kernel_manifest_path),
            },
            "direct": {
                "path": direct_manifest_path.resolve().relative_to(ROOT).as_posix(),
                "sha256": sha256_file(direct_manifest_path),
            },
        },
    }
