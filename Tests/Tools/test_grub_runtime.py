from pathlib import Path
import tempfile
import unittest

from Tools.grub_runtime import module_closure, verify_runtime


class GrubRuntimeTests(unittest.TestCase):
    def test_runtime_accepts_the_required_packaged_files_without_pinned_hash(self):
        with tempfile.TemporaryDirectory() as temporary:
            runtime = Path(temporary)
            for name in ("boot.img", "moddep.lst", "multiboot2.mod", "extra.mod"):
                (runtime / name).write_bytes(name.encode())

            self.assertEqual(verify_runtime(runtime), runtime)

    def test_module_closure_includes_transitive_dependencies(self):
        with tempfile.TemporaryDirectory() as temporary:
            runtime = Path(temporary)
            (runtime / "moddep.lst").write_text(
                "multiboot2: boot mmap\nboot: mmap\nmmap:\n"
            )
            for name in ("multiboot2", "boot", "mmap"):
                (runtime / f"{name}.mod").write_bytes(name.encode())

            self.assertEqual(
                module_closure(runtime, "multiboot2"),
                ("boot", "mmap", "multiboot2"),
            )

    def test_missing_dependency_fails_closed(self):
        with tempfile.TemporaryDirectory() as temporary:
            runtime = Path(temporary)
            (runtime / "moddep.lst").write_text("multiboot2: boot\n")
            (runtime / "multiboot2.mod").write_bytes(b"stage")

            with self.assertRaisesRegex(ValueError, "boot.mod"):
                module_closure(runtime, "multiboot2")


if __name__ == "__main__":
    unittest.main()