#!/usr/bin/env python3
"""Stage UnDOS files and sync them into the existing HDD image."""

import argparse
import fcntl
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_STAGING = ROOT / "build/Staging"
CONFIG_EDITOR = ROOT / "hive-editor/config.py"


def load_helper():
    spec = importlib.util.spec_from_file_location(
        "console_hdd_inputs", ROOT / "Tools/update-grub-direct-hdd.py"
    )
    helper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helper)
    return helper


def validate_existing_vga_menu(config):
    header_pattern = re.compile(
        rb'(?m)^[ \t]*menuentry[ \t]+"[^"\r\n]*"[ \t]+'
        rb'--id=undos-console-vga[ \t]*\{[ \t]*$'
    )
    headers = list(header_pattern.finditer(config))
    if len(headers) != 1 or config.count(b"--id=undos-console-vga") != 1:
        raise ValueError("Source must contain exactly one undos-console-vga entry")
    defaults = [
        line.strip()
        for line in re.findall(
            rb"(?m)^[ \t]*set[ \t]+default(?:[ \t]*=|[ \t]+)[^\r\n]*$",
            config,
        )
    ]
    if (not defaults
            or defaults[-1] != b'set default="undos-console-vga"'
            or defaults.count(b'set default="undos-console-vga"') != 1
            or defaults[:-1] not in ([], [b"set default=0"])):
        raise ValueError("Source must retain the undos-console-vga default")
    start = headers[0].end()
    closing = re.search(rb"(?m)^[ \t]*}[ \t]*$", config[start:])
    if closing is None:
        raise ValueError("The undos-console-vga entry is not closed")
    expected = [
        b"insmod /boot/grub/i386-pc/undos_direct.mod",
        b"undos_direct /boot/direct/kernel.elf /boot/direct/hal_x86_old.elf"
        b" -- CMDLINE=12 root=UUID=3937-4D14",
        b"boot",
    ]
    lines = [
        line.strip()
        for line in config[start:start + closing.start()].splitlines()
        if line.strip()
    ]
    if lines != expected:
        raise ValueError("The undos-console-vga entry differs from the expected payloads")


def staging_path(staging, destination):
    path = Path(destination.lstrip("/"))
    if path.is_absolute() or ".." in path.parts or not path.parts:
        raise ValueError(f"Invalid image destination: {destination}")
    return staging / path


def copy_staged(destination, source, staging):
    target = staging_path(staging, destination)
    if not source.is_file():
        raise ValueError(f"Missing staging input: {source}")
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)


def build_staging(helper, staging, kernel_manifest, direct_manifest,
                  direct_module, apps_manifest, loader_manifest):
    kernel_manifest = kernel_manifest.resolve(strict=True)
    kernel = json.loads(kernel_manifest.read_text())
    files = kernel["files"]
    loader = json.loads(loader_manifest.resolve(strict=True).read_text())["files"]
    if set(loader) != {"System/ELoader.elf"}:
        raise ValueError("Loader manifest must contain only System/ELoader.elf")
    if "System/ELoader.elf" in files:
        raise ValueError("Kernel manifest must not contain System/ELoader.elf")
    loader_source = helper.repo_path(loader["System/ELoader.elf"])
    if not loader_source.is_file():
        raise ValueError(f"Missing ELF loader artifact: {loader_source}")
    if apps_manifest is not None:
        apps = json.loads(apps_manifest.resolve(strict=True).read_text())
        if "System/ELoader.elf" in apps["files"]:
            raise ValueError("Application manifest must not contain System/ELoader.elf")
    if direct_manifest is not None:
        module, kernel_elf, hal, _ = helper.read_manifest_inputs(
            kernel_manifest, direct_manifest.resolve(strict=True)
        )
    else:
        if direct_module is None:
            raise ValueError("A direct module is required without a direct manifest")
        module = direct_module.resolve(strict=True)
        kernel_elf = helper.repo_path(files["boot/kernel.elf"])
        hal = helper.repo_path(files["boot/hal_x86_old.elf"])
        for label, source in (("module", module), ("kernel", kernel_elf),
                              ("hal", hal)):
            if not source.is_file():
                raise ValueError(f"Missing {label} artifact: {source}")

    staging = staging.resolve()
    if staging.parent != (ROOT / "build").resolve() or staging.name != "Staging":
        raise ValueError("Staging must be build/Staging")
    if staging.is_symlink():
        raise ValueError("Staging must not be a symlink")
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)

    for destination, source in zip(helper.DIRECT_PATHS, (module, kernel_elf, hal)):
        copy_staged(destination, source, staging)
    system_files = {
        destination: source
        for destination, source in files.items()
        if destination.startswith("System/")
    }
    if "System/Drivers/serial.elf" not in system_files:
        raise ValueError("Kernel manifest omits System/Drivers/serial.elf")
    for destination, source in system_files.items():
        copy_staged(destination, helper.repo_path(source), staging)
    copy_staged("System/ELoader.elf", loader_source, staging)

    hive = staging / "System/Config/MACHI"
    hive.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            sys.executable, str(CONFIG_EDITOR), str(hive),
            "author-localmachine", *kernel.get("subsystems", []),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    if apps_manifest is not None:
        for destination, source in apps["files"].items():
            copy_staged(destination, helper.repo_path(source), staging)
        for source in (
            ROOT / "userspace-apps/Progman/PROGMAN.INI",
            ROOT / "userspace-apps/Init/DISPLAY.CFG",
            ROOT / "userspace-apps/Init/FONTS.INI",
        ):
            copy_staged("System/" + source.name, source, staging)
        subprocess.run(
            [sys.executable, ROOT / "Tools/stage-fonts.py", staging / "System/Fonts"],
            check=True,
        )
    return staging


def staged_files(staging):
    return sorted(path for path in staging.rglob("*") if path.is_file())


def stage_existing_grub_config(helper, image, staging):
    config = helper.run_bytes(
        "mtype", "-i", helper.mtools_spec(image),
        "::/boot/grub/grub.cfg",
    )
    validate_existing_vga_menu(config)
    target = staging / "boot/grub/grub.cfg"
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(config)


def sync_staging(helper, image, staging):
    image = image.resolve(strict=True)
    helper.require_exclusive_image_access(image)
    original_identity = helper.disk_identity(image)
    original_directories, original_files = helper.inventory(image)
    config_path = "/boot/grub/grub.cfg"
    original_config = helper.run_bytes(
        "mtype", "-i", helper.mtools_spec(image), f"::{config_path}"
    )
    validate_existing_vga_menu(original_config)

    files = staged_files(staging)
    if not files:
        raise ValueError("Staging contains no files")
    destinations = {
        path: "/" + path.relative_to(staging).as_posix()
        for path in files
    }
    known_directories = set(original_directories)
    for source in files:
        destination = destinations[source]
        for parent in reversed(Path(destination).parents):
            directory = parent.as_posix()
            if directory == "/" or directory in known_directories:
                continue
            subprocess.run(
                ["mmd", "-i", helper.mtools_spec(image), f"::{directory}"],
                check=True,
            )
            known_directories.add(directory)
        subprocess.run(
            ["mcopy", "-o", "-i", helper.mtools_spec(image),
             str(source), f"::{destination}"],
            check=True,
        )

    current_directories, current_files = helper.inventory(image)
    changed = set(destinations.values())
    if (set(current_files) != set(original_files) | changed
            or current_directories != original_directories | known_directories):
        raise ValueError("HDD filesystem inventory differs from staged paths")
    for path, record in original_files.items():
        if path not in changed and current_files[path] != record:
            raise ValueError(f"Unrelated HDD file changed: {path}")
    for source, destination in destinations.items():
        record = current_files[destination]
        if record["sha256"] != helper.sha256_file(source):
            raise ValueError(f"Staged file differs after sync: {destination}")
    if helper.run_bytes(
            "mtype", "-i", helper.mtools_spec(image), f"::{config_path}"
    ) != original_config:
        raise ValueError("HDD GRUB menu changed during sync")
    if helper.disk_identity(image) != original_identity:
        raise ValueError("HDD identity changed during sync")
    with image.open("rb") as synchronized:
        os.fsync(synchronized.fileno())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "HDD_IMG.IMG")
    parser.add_argument("--kernel-manifest", type=Path, required=True)
    direct = parser.add_mutually_exclusive_group(required=True)
    direct.add_argument("--direct-manifest", type=Path)
    direct.add_argument("--direct-module", type=Path)
    parser.add_argument("--apps-manifest", type=Path)
    parser.add_argument("--loader-manifest", type=Path, required=True)
    parser.add_argument("--staging", type=Path, default=DEFAULT_STAGING)
    args = parser.parse_args()

    image = args.image.resolve(strict=True)
    if image != (ROOT / "HDD_IMG.IMG").resolve() or image.is_symlink():
        raise ValueError("Target must be this worktree's HDD_IMG.IMG")
    lock_root = ROOT / "build"
    lock_root.mkdir(parents=True, exist_ok=True)
    with (lock_root / "hdd-publish.lock").open("a+b") as lock:
        fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        helper = load_helper()
        staging = build_staging(
            helper,
            args.staging,
            args.kernel_manifest,
            args.direct_manifest,
            args.direct_module,
            args.apps_manifest,
            args.loader_manifest,
        )
        stage_existing_grub_config(helper, image, staging)
        sync_staging(helper, image, staging)
    print(f"Published {len(staged_files(staging))} staged files to {image}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, subprocess.CalledProcessError, ValueError, KeyError,
            RuntimeError) as error:
        print(f"error: {error}", file=sys.stderr)
        sys.exit(1)
