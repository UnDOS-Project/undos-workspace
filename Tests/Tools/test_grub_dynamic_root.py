import importlib.util
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
LAYOUT_SPEC = importlib.util.spec_from_file_location(
    "initial_hdd_layout", ROOT / "Tools/initial_hdd_layout.py"
)
LAYOUT = importlib.util.module_from_spec(LAYOUT_SPEC)
LAYOUT_SPEC.loader.exec_module(LAYOUT)
VOLUME_ID = f"{LAYOUT.VOLUME_SERIAL:08X}"
VOLUME_ID_TEXT = f"{VOLUME_ID[:4]}-{VOLUME_ID[4:]}"
VOLUME_SEARCH = f"search --no-floppy --fs-uuid --set=root {VOLUME_ID_TEXT}"


class GrubDynamicRootTests(unittest.TestCase):
    def test_early_config_finds_volume_sets_prefix_and_loads_menu(self):
        early_config = ROOT / "boot/grub-early.cfg"

        self.assertEqual(
            early_config.read_text().splitlines(),
            [
                VOLUME_SEARCH,
                "set prefix=($root)/boot/grub",
                "configfile $prefix/grub.cfg",
            ],
        )

    def test_image_toolchain_uses_packaged_grub_binaries(self):
        dockerfile = (ROOT / "toolchain/Dockerfile").read_text()
        assembler = (ROOT / "Image/assemble.py").read_text()

        self.assertIn("grub grub-bios xorriso", dockerfile)
        self.assertIn('run("grub-mkrescue"', assembler)
        self.assertIn('/usr/lib/grub/i386-pc', assembler)
        self.assertNotIn('Image/BootTools/grub/i386-pc', assembler)
        build_script = (ROOT / "Tools/build.py").read_text()
        self.assertNotIn('"--platform=linux/amd64"', build_script)
        boot_cmake = (ROOT / "boot/CMakeLists.txt").read_text()
        self.assertIn("add_subdirectory(Stage15)", boot_cmake)

    def test_menu_reselects_the_root_volume(self):
        config = (ROOT / "Image/grub.cfg.in").read_text()

        self.assertLess(config.index(VOLUME_SEARCH), config.index("menuentry"))
        self.assertIn(f"root=UUID={VOLUME_ID_TEXT}", config)


if __name__ == "__main__":
    unittest.main()