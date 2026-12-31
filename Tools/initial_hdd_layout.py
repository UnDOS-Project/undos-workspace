"""Helpers for creating a partitioned initial HDD image."""

import struct
from pathlib import Path

SECTOR_SIZE = 512
PARTITION_TAIL_RESERVE_SECTORS = 256
VOLUME_SERIAL = 0x39374D14


def create_disk_image(image_path, size_bytes, fat_text, partition_start):
    if size_bytes <= 0 or size_bytes % SECTOR_SIZE:
        raise ValueError("disk image size must be a positive multiple of 512 bytes")
    if fat_text not in ("16", "32"):
        raise ValueError("FAT type must be 16 or 32")

    total_sectors = size_bytes // SECTOR_SIZE
    partition_sectors = (
        total_sectors - partition_start - PARTITION_TAIL_RESERVE_SECTORS
    )
    if (partition_start <= 0 or partition_sectors <= 0
            or partition_sectors > 0xFFFFFFFF):
        raise ValueError("image size does not fit an MBR partition with its tail reserve")

    mbr = bytearray(SECTOR_SIZE)
    partition_type = 0x06 if fat_text == "16" else 0x0C
    entry = struct.pack(
        "<B3sB3sII", 0x80, b"\xfe\xff\xff", partition_type,
        b"\xfe\xff\xff", partition_start, partition_sectors,
    )
    mbr[0x1BE:0x1CE] = entry
    mbr[510:512] = b"\x55\xaa"

    with Path(image_path).open("wb") as image:
        image.truncate(size_bytes)
        image.seek(0)
        image.write(mbr)
    return partition_sectors


def _set_total_sectors(boot_sector, fat_text, partition_sectors):
    total16 = struct.unpack_from("<H", boot_sector, 19)[0]
    if fat_text == "32":
        if total16 != 0:
            raise ValueError("FAT32 boot sector must use the 32-bit total-sector field")
        struct.pack_into("<I", boot_sector, 32, partition_sectors)
    elif total16:
        if partition_sectors > 0xFFFF:
            raise ValueError("FAT16 partition does not fit its 16-bit total-sector field")
        struct.pack_into("<H", boot_sector, 19, partition_sectors)
    else:
        struct.pack_into("<I", boot_sector, 32, partition_sectors)


def _patch_boot_sector(boot_sector, fat_text, partition_start, partition_sectors):
    if len(boot_sector) != SECTOR_SIZE or boot_sector[510:512] != b"\x55\xaa":
        raise ValueError("mformat did not create a valid FAT boot sector")
    if struct.unpack_from("<H", boot_sector, 11)[0] != SECTOR_SIZE:
        raise ValueError("FAT boot sector has an unsupported sector size")

    root_entries = struct.unpack_from("<H", boot_sector, 17)[0]
    fat16_size = struct.unpack_from("<H", boot_sector, 22)[0]
    fat32_size = struct.unpack_from("<I", boot_sector, 36)[0]
    if fat_text == "16" and (root_entries == 0 or fat16_size == 0):
        raise ValueError("requested FAT16 is not supported at this image size")
    if fat_text == "32" and (root_entries != 0 or fat16_size != 0 or fat32_size == 0):
        raise ValueError("mformat did not create the requested FAT32 filesystem")

    _set_total_sectors(boot_sector, fat_text, partition_sectors)
    struct.pack_into("<I", boot_sector, 28, partition_start)
    serial_offset = 67 if fat_text == "32" else 39
    struct.pack_into("<I", boot_sector, serial_offset, VOLUME_SERIAL)


def configure_fat_volume(image_path, fat_text, partition_start, partition_sectors):
    if fat_text not in ("16", "32"):
        raise ValueError("FAT type must be 16 or 32")
    image_path = Path(image_path)
    boot_offset = partition_start * SECTOR_SIZE
    with image_path.open("r+b") as image:
        image.seek(boot_offset)
        boot_sector = bytearray(image.read(SECTOR_SIZE))
        _patch_boot_sector(boot_sector, fat_text, partition_start, partition_sectors)
        image.seek(boot_offset)
        image.write(boot_sector)

        if fat_text == "32":
            backup_sector = struct.unpack_from("<H", boot_sector, 50)[0]
            reserved_sectors = struct.unpack_from("<H", boot_sector, 14)[0]
            if 0 < backup_sector < reserved_sectors:
                backup_offset = boot_offset + backup_sector * SECTOR_SIZE
                image.seek(backup_offset)
                backup_boot_sector = bytearray(image.read(SECTOR_SIZE))
                _patch_boot_sector(
                    backup_boot_sector, fat_text, partition_start, partition_sectors
                )
                image.seek(backup_offset)
                image.write(backup_boot_sector)
