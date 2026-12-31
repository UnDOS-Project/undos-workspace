import struct
import unittest

from Tools.multiboot2_stage import validate_stage_bytes


def make_stage(header_offset=0x80, executable=True):
    data = bytearray(max(0x200, header_offset + 48))
    data[:7] = b"\x7fELF\x01\x01\x01"
    struct.pack_into(
        "<HHIIIIIHHHHHH", data, 16,
        2, 3, 1, 0x00100000, 52, 0, 0, 52, 32, 1, 40, 0, 0,
    )
    struct.pack_into(
        "<IIIIIIII", data, 52,
        1, 0, 0x00100000, 0x00100000, len(data), 0x20000,
        5 if executable else 4, 0x1000,
    )
    magic = 0xE85250D6
    header_length = 48
    checksum = (-magic - header_length) & 0xFFFFFFFF
    struct.pack_into("<IIII", data, header_offset,
                     magic, 0, header_length, checksum)
    struct.pack_into("<HHI", data, header_offset + 16, 1, 0, 20)
    struct.pack_into("<III", data, header_offset + 24, 1, 3, 6)
    struct.pack_into("<HHI", data, header_offset + 40, 0, 0, 8)
    return data


class Multiboot2StageTests(unittest.TestCase):
    def test_valid_stage_has_expected_header_and_load_boundary(self):
        result = validate_stage_bytes(make_stage())
        self.assertEqual(result["entry"], 0x00100000)
        self.assertEqual(result["header_offset"], 0x80)
        self.assertEqual(result["header_length"], 48)
        self.assertEqual(result["load_end"], 0x00120000)

    def test_bad_checksum_is_rejected(self):
        stage = make_stage()
        stage[0x8c] ^= 1
        with self.assertRaisesRegex(ValueError, "Multiboot2 header"):
            validate_stage_bytes(stage)

    def test_header_after_first_32_kib_is_rejected(self):
        stage = make_stage(header_offset=0x8000)
        with self.assertRaisesRegex(ValueError, "Multiboot2 header"):
            validate_stage_bytes(stage)

    def test_entry_must_be_in_executable_load_segment(self):
        with self.assertRaisesRegex(ValueError, "entry point"):
            validate_stage_bytes(make_stage(executable=False))

    def test_load_segments_must_fit_the_managed_physical_range(self):
        stage = make_stage()
        struct.pack_into("<I", stage, 52 + 8, 0x1FFF0000)
        struct.pack_into("<I", stage, 52 + 12, 0x1FFF0000)
        struct.pack_into("<I", stage, 52 + 20, 0x20000)
        with self.assertRaisesRegex(ValueError, "load segment"):
            validate_stage_bytes(stage)

    def test_stage_must_fit_the_bootstrap_identity_window(self):
        stage = make_stage()
        struct.pack_into("<I", stage, 52 + 20, 0xF00001)
        with self.assertRaisesRegex(ValueError, "load segment"):
            validate_stage_bytes(stage)


if __name__ == "__main__":
    unittest.main()