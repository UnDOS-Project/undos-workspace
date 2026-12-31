import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "initial_hdd_layout", ROOT / "Tools/initial_hdd_layout.py"
)
LAYOUT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(LAYOUT)


class InitialHddLayoutTests(unittest.TestCase):
    def test_partition_ends_at_reported_ata_capacity(self):
        total_sectors = 1_048_576
        reported_disk_sectors = 1_048_320
        with tempfile.TemporaryDirectory() as directory:
            image = Path(directory) / "disk.img"
            partition_sectors = LAYOUT.create_disk_image(
                image, total_sectors * LAYOUT.SECTOR_SIZE, "32", 2048
            )
            mbr = image.read_bytes()[:LAYOUT.SECTOR_SIZE]

        start, length = struct.unpack_from("<II", mbr, 0x1BE + 8)
        self.assertEqual(start, 2048)
        self.assertEqual(length, partition_sectors)
        self.assertEqual(start + length, reported_disk_sectors)
        self.assertEqual(
            LAYOUT.PARTITION_TAIL_RESERVE_SECTORS,
            total_sectors - reported_disk_sectors,
        )

    def test_fat_volume_size_and_serial_match_partition(self):
        partition_start = 2048
        cases = (("16", 7696, 8000), ("16", 100000, 0), ("32", 7696, 0))
        for fat_text, partition_sectors, initial_total16 in cases:
            with self.subTest(fat=fat_text, sectors=partition_sectors), \
                    tempfile.TemporaryDirectory() as directory:
                image = Path(directory) / "disk.img"
                image_size = (partition_start + partition_sectors + 256) * 512
                boot_sector = bytearray(512)
                struct.pack_into("<H", boot_sector, 11, 512)
                struct.pack_into("<H", boot_sector, 14, 32 if fat_text == "32" else 1)
                boot_sector[510:512] = b"\x55\xaa"
                if fat_text == "16":
                    struct.pack_into("<H", boot_sector, 17, 512)
                    struct.pack_into("<H", boot_sector, 22, 40)
                    struct.pack_into("<H", boot_sector, 19, initial_total16)
                    serial_offset = 39
                else:
                    struct.pack_into("<I", boot_sector, 36, 40)
                    struct.pack_into("<H", boot_sector, 50, 6)
                    serial_offset = 67

                with image.open("wb") as stream:
                    stream.truncate(image_size)
                    stream.seek(partition_start * 512)
                    stream.write(boot_sector)
                    if fat_text == "32":
                        stream.seek((partition_start + 6) * 512)
                        stream.write(boot_sector)

                LAYOUT.configure_fat_volume(
                    image, fat_text, partition_start, partition_sectors
                )

                with image.open("rb") as stream:
                    stream.seek(partition_start * 512)
                    primary = stream.read(512)
                    if fat_text == "32":
                        stream.seek((partition_start + 6) * 512)
                        backup = stream.read(512)

                total16 = struct.unpack_from("<H", primary, 19)[0]
                total = total16 or struct.unpack_from("<I", primary, 32)[0]
                self.assertEqual(total, partition_sectors)
                self.assertEqual(struct.unpack_from("<I", primary, 28)[0], partition_start)
                self.assertEqual(
                    struct.unpack_from("<I", primary, serial_offset)[0],
                    LAYOUT.VOLUME_SERIAL,
                )
                if fat_text == "32":
                    self.assertEqual(backup, primary)


if __name__ == "__main__":
    unittest.main()