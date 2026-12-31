#!/usr/bin/env python3
"""Shared HDD image and boot-payload utilities."""

import hashlib
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parent.parent

EXPECTED_VOLUME_ID = "3937-4D14"
STAGE15_PATHS = (
    "/boot/direct/undos_stage15.elf",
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


def _read_active_fat_partition(image):
    if image.is_symlink() or not image.is_file():
        raise ValueError(f"Image must be a regular non-symlink file: {image}")
    size = image.stat().st_size
    if size == 0 or size % 512:
        raise ValueError("Image size must be a nonzero multiple of 512 bytes")
    with image.open("rb") as source:
        mbr = source.read(512)
    if len(mbr) != 512 or mbr[510:512] != b"\x55\xaa":
        raise ValueError("Image has no valid MBR signature")

    partitions = []
    for index in range(4):
        entry = mbr[446 + index * 16:462 + index * 16]
        if entry[4] != 0:
            partitions.append(entry)
        elif any(entry):
            raise ValueError("MBR contains a partition entry without a type")
    if len(partitions) != 1:
        raise ValueError("Image must contain exactly one MBR partition")

    partition = partitions[0]
    partition_type = partition[4]
    start_sector, sector_count = struct.unpack_from("<II", partition, 8)
    if partition[0] != 0x80 or partition_type not in (0x06, 0x0C):
        raise ValueError("The MBR partition must be active FAT16 or FAT32")
    total_sectors = size // 512
    if (start_sector == 0 or sector_count == 0
            or start_sector + sector_count > total_sectors):
        raise ValueError("The MBR partition is outside the disk image")
    return size, mbr, partition_type, start_sector, sector_count


def disk_identity(image):
    size, mbr, partition_type, start_sector, sector_count = \
        _read_active_fat_partition(image)
    partition_offset = start_sector * 512
    with image.open("rb") as source:
        source.seek(partition_offset)
        boot_sector = source.read(512)
        source.seek(0)
        boot_area = source.read(partition_offset)
    if len(boot_sector) != 512 or boot_sector[510:512] != b"\x55\xaa":
        raise ValueError("Image or partition boot sector is truncated")
    if (struct.unpack_from("<H", boot_sector, 11)[0] != 512
            or struct.unpack_from("<I", boot_sector, 28)[0] != start_sector):
        raise ValueError("FAT BPB does not match the MBR partition geometry")
    root_entries = struct.unpack_from("<H", boot_sector, 17)[0]
    fat16_size = struct.unpack_from("<H", boot_sector, 22)[0]
    fat32_size = struct.unpack_from("<I", boot_sector, 36)[0]
    if partition_type == 0x06:
        if root_entries == 0 or fat16_size == 0:
            raise ValueError("The MBR partition is not formatted as FAT16")
        serial_offset = 39
    else:
        if root_entries != 0 or fat16_size != 0 or fat32_size == 0:
            raise ValueError("The MBR partition is not formatted as FAT32")
        serial_offset = 67
    serial = struct.unpack_from("<I", boot_sector, serial_offset)[0]
    volume_id = f"{serial >> 16:04X}-{serial & 0xffff:04X}"
    if volume_id != EXPECTED_VOLUME_ID:
        raise ValueError(f"Unexpected FAT volume ID: {volume_id}")
    return {
        "image_size": size,
        "mbr_sha256": sha256_bytes(mbr),
        "boot_area_sha256": sha256_bytes(boot_area),
        "partition_offset": partition_offset,
        "partition": {
            "type": partition_type,
            "start_lba": start_sector,
            "sectors": sector_count,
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
    _, _, _, start_sector, _ = _read_active_fat_partition(image)
    return f"{image}@@{start_sector * 512}"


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


__all__ = (
    "EXPECTED_VOLUME_ID",
    "STAGE15_PATHS",
    "disk_identity",
    "inventory",
    "mtools_spec",
    "repo_path",
    "require_exclusive_image_access",
    "run_bytes",
    "sha256_bytes",
    "sha256_file",
)
# Imported by the HDD refresh tool; this module has no standalone command.


