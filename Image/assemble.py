#!/usr/bin/env python3
"""Assemble the boot image from explicit kernel and SDK application manifests."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent

spec = importlib.util.spec_from_file_location("grub_runtime", ROOT / "Tools/grub_runtime.py")
grub_runtime = importlib.util.module_from_spec(spec)
spec.loader.exec_module(grub_runtime)
stage_spec = importlib.util.spec_from_file_location(
    "multiboot2_stage", ROOT / "Tools/multiboot2_stage.py"
)
multiboot2_stage = importlib.util.module_from_spec(stage_spec)
stage_spec.loader.exec_module(multiboot2_stage)

GRUB_RUNTIME_DIRECTORY = Path("/usr/lib/grub/i386-pc")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel-manifest", type=Path, required=True)
    parser.add_argument("--stage15", type=Path, required=True)
    parser.add_argument("--apps-manifest", type=Path, required=True)
    parser.add_argument("--loader-manifest", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--staging", type=Path, default=ROOT / "build/Staging")
    parser.add_argument("--system-files", action="append", type=Path, default=[])
    args = parser.parse_args()
    output = args.output.resolve()
    for obsolete in (output / "isofiles", output / "filesystem"):
        if obsolete.is_symlink():
            raise ValueError(f"Obsolete staging path must not be a symlink: {obsolete}")
        if obsolete.exists():
            shutil.rmtree(obsolete)
    staging = args.staging.resolve()
    expected_staging = (ROOT / "build/Staging").resolve()
    if staging != expected_staging or staging.is_symlink():
        raise ValueError("Staging must be build/Staging")
    kernel = json.loads(args.kernel_manifest.read_text())
    if kernel.get("kernel_entry_stop") is True:
        raise ValueError(
            "Image assembly rejects the isolated kernel-entry diagnostic build"
        )
    apps = json.loads(args.apps_manifest.read_text())
    loader = json.loads(args.loader_manifest.read_text())["files"]
    if set(loader) != {"System/ELoader.elf"}:
        raise ValueError("Loader manifest must contain only System/ELoader.elf")
    if "System/ELoader.elf" in kernel["files"] or "System/ELoader.elf" in apps["files"]:
        raise ValueError("ELoader.elf must come only from the loader manifest")
    if not Path(loader["System/ELoader.elf"]).is_file():
        raise ValueError("Missing ELF loader artifact")
    def sha256(path):
        digest = hashlib.sha256()
        with path.open("rb") as source:
            for block in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(block)
        return digest.hexdigest()

    stage_source = args.stage15.resolve(strict=True)
    if not stage_source.is_file():
        raise ValueError(f"Missing Multiboot2 Stage 1.5 ELF: {stage_source}")
    multiboot2_stage.validate_stage(stage_source)
    grub_directory = GRUB_RUNTIME_DIRECTORY
    grub_runtime.verify_runtime(grub_directory)
    multiboot2_modules = grub_runtime.module_closure(grub_directory, "multiboot2")
    kernel_source = Path(kernel["files"]["boot/kernel.elf"])
    hal_source = Path(kernel["files"]["boot/hal_x86_old.elf"])
    kernel_hash = sha256(kernel_source)
    hal_hash = sha256(hal_source)
    stage_hash = sha256(stage_source)
    if any("undos-boot" in key or "boot_x86_old" in key for key in kernel["files"]):
        raise ValueError("Fresh images must not require the archived boot target")
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    for destination, source in (kernel["files"] | apps["files"] | loader).items():
        path = Path(destination)
        if path.is_absolute() or ".." in path.parts:
            raise ValueError(f"Invalid image destination: {destination}")
        target = staging / path
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    config = staging / "System/Config"
    config.mkdir(parents=True, exist_ok=True)
    fonts = staging / "System/Fonts"
    fonts.mkdir(parents=True, exist_ok=True)
    shutil.copy2(ROOT / "userspace-apps/Progman/PROGMAN.INI", staging / "System")
    shutil.copy2(ROOT / "userspace-apps/Init/DISPLAY.CFG", staging / "System")
    shutil.copy2(ROOT / "userspace-apps/Init/FONTS.INI", staging / "System")
    for directory in args.system_files:
        for source in directory.iterdir():
            if not source.is_file():
                raise ValueError(f"Extra System inputs must be files: {source}")
            shutil.copy2(source, staging / "System" / source.name)
    grub = staging / "boot/grub"
    grub.mkdir(parents=True, exist_ok=True)
    grub_config = (ROOT / "Image/grub.cfg.in").read_text()
    (grub / "grub.cfg").write_text(grub_config)
    direct_boot = staging / "boot/direct"
    direct_boot.mkdir(parents=True, exist_ok=True)
    shutil.copy2(stage_source, direct_boot / "undos_stage15.elf")
    shutil.copy2(kernel_source, direct_boot / "kernel.elf")
    shutil.copy2(hal_source, direct_boot / "hal_x86_old.elf")
    grub_modules = grub / "i386-pc"
    grub_modules.mkdir(parents=True, exist_ok=True)
    for module_name in multiboot2_modules:
        shutil.copy2(grub_directory / f"{module_name}.mod",
                     grub_modules / f"{module_name}.mod")
    shutil.copy2(grub_directory / "moddep.lst", grub_modules / "moddep.lst")
    if (sha256(direct_boot / "undos_stage15.elf") != stage_hash
            or sha256(direct_boot / "kernel.elf") != kernel_hash
            or sha256(direct_boot / "hal_x86_old.elf") != hal_hash):
        raise ValueError("Staged Stage 1.5 image files failed hash verification")
    for module_name in multiboot2_modules:
        if (sha256(grub_directory / f"{module_name}.mod")
                != sha256(grub_modules / f"{module_name}.mod")):
            raise ValueError(f"Staged GRUB module failed hash verification: {module_name}")
    if (sha256(grub_directory / "moddep.lst")
            != sha256(grub_modules / "moddep.lst")):
        raise ValueError("Staged GRUB module dependency list failed hash verification")
    if (staging / "boot/undos-boot").exists():
        raise ValueError("Fresh images must not contain an undos-boot artifact")

    def run(*command):
        subprocess.run([str(value) for value in command], cwd=ROOT, check=True)

    run(sys.executable, ROOT / "Tools/stage-fonts.py", fonts)
    run(sys.executable, ROOT / "hive-editor/config.py",
        config / "MACHI", "author-localmachine",
        *kernel["subsystems"])
    output.mkdir(parents=True, exist_ok=True)
    run(sys.executable, ROOT / "Tools/make-initial-disk.py",
        output / "fat32.img", staging)
    run("grub-mkrescue", f"--directory={GRUB_RUNTIME_DIRECTORY}",
        "-o", output / "os.iso", staging)


if __name__ == "__main__":
    main()
