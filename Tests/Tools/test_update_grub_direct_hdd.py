import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "update_grub_direct_hdd", ROOT / "Tools/update-grub-direct-hdd.py"
)
HELPER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(HELPER)
PREPARE_SPEC = importlib.util.spec_from_file_location(
    "prepare_kernel_console_hdd", ROOT / "Tools/prepare-kernel-console-hdd.py"
)
PREPARE = importlib.util.module_from_spec(PREPARE_SPEC)
PREPARE_SPEC.loader.exec_module(PREPARE)
INSTALL_SPEC = importlib.util.spec_from_file_location(
    "install_grub_mbr", ROOT / "Tools/install-grub-mbr.py"
)
INSTALL = importlib.util.module_from_spec(INSTALL_SPEC)
INSTALL_SPEC.loader.exec_module(INSTALL)


def create_image(path, start_lba, fat_type):
    total_sectors = 8192
    partition_type = 0x06 if fat_type == 16 else 0x0C
    mbr = bytearray(512)
    struct.pack_into(
        "<B3sB3sII", mbr, 446, 0x80, b"\xfe\xff\xff", partition_type,
        b"\xfe\xff\xff", start_lba, total_sectors - start_lba,
    )
    mbr[510:512] = b"\x55\xaa"

    boot_sector = bytearray(512)
    struct.pack_into("<H", boot_sector, 11, 512)
    boot_sector[13] = 8
    struct.pack_into("<H", boot_sector, 14, 1)
    boot_sector[16] = 2
    if fat_type == 16:
        struct.pack_into("<H", boot_sector, 17, 512)
        struct.pack_into("<H", boot_sector, 22, 32)
        serial_offset = 39
    else:
        struct.pack_into("<I", boot_sector, 36, 32)
        serial_offset = 67
    struct.pack_into("<I", boot_sector, 28, start_lba)
    struct.pack_into("<I", boot_sector, serial_offset, 0x39374D14)
    boot_sector[510:512] = b"\x55\xaa"

    with path.open("wb") as image:
        image.truncate(total_sectors * 512)
        image.write(mbr)
        image.seek(start_lba * 512)
        image.write(boot_sector)


class DiskLayoutTests(unittest.TestCase):
    def test_initial_grub_config_uses_multiboot2_without_custom_modules(self):
        config = (ROOT / "Image/grub.cfg.in").read_bytes()
        self.assertIn(b"multiboot2 /boot/direct/undos_stage15.elf", config)
        self.assertIn(b"module2 /boot/direct/kernel.elf kernel", config)
        self.assertIn(b"module2 /boot/direct/hal_x86_old.elf hal", config)
        self.assertNotIn(b"undos_direct", config)

    def test_partition_offset_comes_from_mbr_for_supported_fat_layouts(self):
        with tempfile.TemporaryDirectory() as directory:
            for start_lba, fat_type in ((1008, 16), (2048, 16), (2048, 32)):
                with self.subTest(start_lba=start_lba, fat_type=fat_type):
                    image = Path(directory) / f"disk-{start_lba}-{fat_type}.img"
                    create_image(image, start_lba, fat_type)

                    identity = HELPER.disk_identity(image)

                    self.assertEqual(
                        HELPER.mtools_spec(image), f"{image}@@{start_lba * 512}"
                    )
                    self.assertEqual(identity["partition"]["start_lba"], start_lba)
                    self.assertEqual(identity["volume_id"], HELPER.EXPECTED_VOLUME_ID)


class GrubWorkflowTests(unittest.TestCase):
    def test_initial_hdd_uses_platform_native_tools_and_cross_build_fallback(self):
        script = (ROOT / "create-initial-hdd.sh").read_text()
        dockerfile = (ROOT / "toolchain/Dockerfile").read_text()
        grub_builder = ROOT / "Tools/grub-i386-pc"
        grub_dockerfile = (grub_builder / "Dockerfile").read_text()
        target_compiler = (grub_builder / "target-cc.sh").read_text()

        self.assertNotIn("boot/build.sh", script)
        self.assertIn("grub-mkimage", script)
        self.assertIn("--runtime-directory", script)
        self.assertIn("/usr/lib/grub/i386-pc", script)
        self.assertIn("grub-mkimage -O i386-pc", script)
        self.assertIn("from initial_hdd_layout import create_disk_image", script)
        self.assertIn("from initial_hdd_layout import configure_fat_volume", script)
        self.assertIn(
            'cp "$repo_root/boot/grub-early.cfg" "$work_dir/grub-early.cfg"',
            script,
        )
        self.assertIn("-c /work/grub-early.cfg", script)
        self.assertIn(
            "biosdisk part_msdos fat normal search search_fs_uuid configfile",
            script,
        )
        self.assertNotIn("Image/BootTools/grub/i386-pc", script)
        self.assertIn("--format '{{.Os}}/{{.Architecture}}'", script)
        self.assertNotIn("--platform=linux/amd64", script)
        self.assertIn("undos-grub-i386-pc:2.14", script)
        self.assertIn("FROM alpine:3.25", dockerfile)
        self.assertIn("grub-bios", dockerfile)
        self.assertIn("--target=i386 --with-platform=pc", grub_dockerfile)
        self.assertIn("ax_cv_check_ldflags___Wl___image_base_0x400000=no", grub_dockerfile)
        self.assertIn("TARGET_CC=/usr/local/bin/grub-target-cc", grub_dockerfile)
        self.assertIn("gawk", grub_dockerfile)
        self.assertIn("TARGET_CFLAGS='-Os -march=i386'", grub_dockerfile)
        self.assertIn("TARGET_CCASFLAGS='-march=i386'", grub_dockerfile)
        self.assertIn("-U__SIZE_TYPE__", target_compiler)
        self.assertIn('"-D__SIZE_TYPE__=unsigned int"', target_compiler)
        self.assertIn(
            "GRUB_SOURCE_SHA256=bc8d3c73535b8838d8c8e2654d73edc4e6ae8c8acdb45d5df5dc9a1547446d43",
            grub_dockerfile,
        )

    def test_build_hdd_only_refreshes_os_artifacts(self):
        script = (ROOT / "build-hdd.sh").read_text()
        helper = (ROOT / "Tools/prepare-kernel-console-hdd.py").read_text()

        self.assertIn("python3 Tools/build.py stage15", script)
        self.assertIn("python3 Tools/build.py kernel", script)
        self.assertIn("python3 Tools/build.py apps", script)
        self.assertNotIn("multiboot2.mod", script)
        self.assertNotIn("mdel", script)
        self.assertNotIn("stage_existing_grub_config", helper)
        self.assertNotIn("OBSOLETE_DIRECT_MODULE_PATH", helper)
        self.assertNotIn("/boot/grub/grub.cfg", helper)

    def test_refresh_sync_leaves_grub_files_and_config_untouched(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            image = root / "disk.img"
            image.write_bytes(b"disk image")
            staging = root / "staging"
            for path, content in (
                    ("boot/direct/undos_stage15.elf", b"stage"),
                    ("System/Drivers/ata.elf", b"driver")):
                target = staging / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(content)

            original_directories = {"/", "/boot", "/boot/grub", "/System"}
            original_files = {
                "/boot/grub/grub.cfg": {"sha256": "config"},
                "/boot/grub/i386-pc/multiboot2.mod": {"sha256": "module"},
            }
            staged = PREPARE.staged_files(staging)
            changed_files = {
                "/" + source.relative_to(staging).as_posix(): {
                    "sha256": HELPER.sha256_file(source)
                }
                for source in staged
            }
            expected_files = {**original_files, **changed_files}
            expected_directories = original_directories | {
                "/boot/direct", "/System/Drivers"
            }

            with (mock.patch.object(HELPER, "require_exclusive_image_access"),
                  mock.patch.object(HELPER, "disk_identity", return_value="disk"),
                  mock.patch.object(
                      HELPER, "inventory",
                      side_effect=[
                          (original_directories, original_files),
                          (expected_directories, expected_files),
                      ],
                  ),
                  mock.patch.object(HELPER, "mtools_spec", return_value="image-spec"),
                  mock.patch.object(PREPARE.subprocess, "run") as run):
                PREPARE.sync_staging(HELPER, image, staging)

            commands = [call.args[0] for call in run.call_args_list]
            self.assertFalse(any(command[0] == "mdel" for command in commands))
            self.assertFalse(any("/boot/grub" in " ".join(command) for command in commands))
            self.assertEqual(
                {command[4] for command in commands if command[0] == "mcopy"},
                {str(source) for source in staged},
            )

    def test_initial_installer_copies_every_packaged_runtime_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            image = root / "disk.img"
            runtime = root / "i386-pc"
            runtime.mkdir()
            config = root / "grub.cfg"
            config.write_text("menuentry 'test' {}\n")
            create_image(image, 2048, 16)
            runtime_files = ("boot.img", "moddep.lst", "multiboot2.mod", "fat.mod")
            for name in runtime_files:
                (runtime / name).write_bytes(name.encode())

            with (mock.patch.object(INSTALL, "verify_runtime") as verify,
                  mock.patch.object(INSTALL.subprocess, "run") as run):
                INSTALL.install_grub_files(image, runtime, config)

            verify.assert_called_once_with(runtime.resolve())
            copied_sources = {
                Path(call.args[0][4])
                for call in run.call_args_list
                if call.args[0][0] == "mcopy"
            }
            self.assertEqual(copied_sources, {
                config.resolve(),
                *((runtime / name).resolve() for name in runtime_files),
            })


if __name__ == "__main__":
    unittest.main()