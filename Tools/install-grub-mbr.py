#!/usr/bin/env python3
"""Install the prebuilt GRUB BIOS boot area and complete i386-pc runtime."""

import argparse
import importlib.util
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parent.parent
SECTOR_SIZE = 512
PARTITION_START = 2048
MBR_PARTITION_TABLE = 0x1BE
GRUB_BOOT_KERNEL_SECTOR = 0x5C
GRUB_BOOT_DRIVE = 0x64
GRUB_BOOT_DRIVE_CHECK = 0x66
GRUB_BLOCKLIST_OFFSET = SECTOR_SIZE - 12
GRUB_KERNEL_SEGMENT = 0x820

runtime_spec = importlib.util.spec_from_file_location(
    "grub_runtime", ROOT / "Tools/grub_runtime.py"
)
grub_runtime = importlib.util.module_from_spec(runtime_spec)
runtime_spec.loader.exec_module(grub_runtime)


def verify_runtime(directory):
    return grub_runtime.verify_runtime(directory)


def install_grub_mbr(image_path, boot_image_path, core_image_path):
    boot_image = bytearray(Path(boot_image_path).read_bytes())
    core_image = bytearray(Path(core_image_path).read_bytes())
    if len(boot_image) != SECTOR_SIZE or boot_image[510:512] != b"\x55\xaa":
        raise ValueError("GRUB boot image must be one 512-byte MBR sector")
    if len(core_image) <= SECTOR_SIZE:
        raise ValueError("GRUB core image must be larger than one sector")

    core_sectors = (len(core_image) + SECTOR_SIZE - 1) // SECTOR_SIZE
    if core_sectors > 0xFFFF:
        raise ValueError("GRUB core image exceeds the BIOS blocklist sector limit")

    with Path(image_path).open("r+b") as image:
        image_size = image.seek(0, 2)
        if image_size == 0 or image_size % SECTOR_SIZE:
            raise ValueError("disk image size must be a nonzero multiple of 512 bytes")
        total_sectors = image_size // SECTOR_SIZE
        image.seek(0)
        mbr = bytearray(image.read(SECTOR_SIZE))
        if len(mbr) != SECTOR_SIZE or mbr[510:512] != b"\x55\xaa":
            raise ValueError("disk image does not have a valid MBR signature")

        partitions = []
        for index in range(4):
            offset = MBR_PARTITION_TABLE + index * 16
            entry = mbr[offset:offset + 16]
            if entry[4]:
                start, length = struct.unpack_from("<II", entry, 8)
                partitions.append((entry, start, length))
        if len(partitions) != 1:
            raise ValueError("disk image must contain exactly one MBR partition")
        entry, partition_start, partition_sectors = partitions[0]
        if entry[0] != 0x80 or entry[4] not in (0x06, 0x0C):
            raise ValueError("the MBR partition must be active FAT16 or FAT32")
        if partition_start != PARTITION_START:
            raise ValueError(f"the FAT partition must start at LBA {PARTITION_START}")
        if partition_start + partition_sectors > total_sectors:
            raise ValueError("the MBR partition extends beyond the disk image")
        if core_sectors + 1 > partition_start:
            raise ValueError("GRUB core image does not fit before the FAT partition")

        # These offsets match GRUB 2.14's i386-pc boot.h and setup.c layout.
        boot_image[3:0x5A] = mbr[3:0x5A]
        struct.pack_into("<Q", boot_image, GRUB_BOOT_KERNEL_SECTOR, 1)
        boot_image[GRUB_BOOT_DRIVE] = 0xFF
        boot_image[GRUB_BOOT_DRIVE_CHECK:GRUB_BOOT_DRIVE_CHECK + 2] = b"\x90\x90"
        boot_image[0x1B8:] = mbr[0x1B8:]

        core_image.extend(b"\0" * (core_sectors * SECTOR_SIZE - len(core_image)))
        struct.pack_into(
            "<QHH", core_image, GRUB_BLOCKLIST_OFFSET,
            2, core_sectors - 1, GRUB_KERNEL_SEGMENT,
        )
        struct.pack_into("<QHH", core_image, GRUB_BLOCKLIST_OFFSET - 12, 0, 0, 0)

        image.seek(0)
        image.write(boot_image)
        image.seek(SECTOR_SIZE)
        image.write(core_image)


def install_grub_files(image_path, runtime_directory, grub_config_path):
    image_path = Path(image_path)
    runtime_directory = Path(runtime_directory)
    grub_config_path = Path(grub_config_path)
    if runtime_directory.is_symlink() or grub_config_path.is_symlink():
        raise ValueError("GRUB runtime and configuration must not be symlinks")
    image_path = image_path.resolve(strict=True)
    runtime_directory = runtime_directory.resolve(strict=True)
    grub_config_path = grub_config_path.resolve(strict=True)
    verify_runtime(runtime_directory)
    if not grub_config_path.is_file():
        raise ValueError(f"GRUB configuration is not a file: {grub_config_path}")

    runtime_files = sorted(runtime_directory.iterdir(), key=lambda path: path.name)
    required = {"boot.img", "moddep.lst", "multiboot2.mod"}
    if not required.issubset({path.name for path in runtime_files}):
        raise ValueError("The packaged GRUB runtime is incomplete")
    image_spec = f"{image_path}@@{PARTITION_START * SECTOR_SIZE}"
    for directory in ("::/boot", "::/boot/grub", "::/boot/grub/i386-pc"):
        subprocess.run(["mmd", "-i", image_spec, directory], check=True)
    subprocess.run(
        ["mcopy", "-o", "-i", image_spec, str(grub_config_path),
         "::/boot/grub/grub.cfg"],
        check=True,
    )
    for source in runtime_files:
        subprocess.run(
            ["mcopy", "-o", "-i", image_spec, str(source),
             f"::/boot/grub/i386-pc/{source.name}"],
            check=True,
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--boot-image", required=True, type=Path)
    parser.add_argument("--core-image", required=True, type=Path)
    parser.add_argument("--runtime-directory", required=True, type=Path)
    parser.add_argument("--grub-config", required=True, type=Path)
    args = parser.parse_args()
    try:
        install_grub_mbr(args.image, args.boot_image, args.core_image)
        install_grub_files(args.image, args.runtime_directory, args.grub_config)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()