#!/usr/bin/env python3
"""Use an existing direct GRUB module, or build one from the Boot submodule."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

from grub_runtime import validate_module, verify_runtime

ROOT = Path(__file__).resolve().parent.parent
MODULE = ROOT / "build/grub-direct-loader/target/grub-core/undos_direct.mod"
BOOT_MODULE = ROOT / "Boot/build/undos_direct.mod"


def ensure_module(module=MODULE, boot_module=BOOT_MODULE):
    verify_runtime(ROOT / "Image/BootTools/grub/i386-pc")
    if module.exists():
        if not module.is_file():
            raise ValueError(f"Direct-loader module is not a file: {module}")
        validate_module(module)
        print(f"Using direct-loader module: {module}")
        return module

    module.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".grub-module-", dir=module.parent) as directory:
        candidate = Path(directory) / "undos_direct.mod"
        if boot_module.exists():
            if not boot_module.is_file():
                raise ValueError(f"Direct-loader module is not a file: {boot_module}")
            validate_module(boot_module)
            shutil.copyfile(boot_module, candidate)
            print(f"Using Boot module: {boot_module}")
        else:
            builder = ROOT / "Boot/build.sh"
            if not builder.is_file():
                raise FileNotFoundError(
                    "Boot submodule is not initialized; run git submodule update --init Boot"
                )
            print("Direct-loader module not found; building the Boot submodule.", flush=True)
            subprocess.run(["bash", builder, "--output", candidate], check=True)
        validate_module(candidate)
        candidate.replace(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    setup = parser.add_mutually_exclusive_group()
    setup.add_argument("--prepare-toolchain", action="store_true")
    setup.add_argument("--check-toolchain", action="store_true")
    parser.add_argument("--module-only", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.prepare_toolchain:
        subprocess.run(["bash", ROOT / "Boot/prepare-toolchain.sh"], check=True)
    elif args.check_toolchain:
        subprocess.run(["bash", ROOT / "Boot/check-toolchain.sh"], check=True)
    else:
        ensure_module()


if __name__ == "__main__":
    main()
