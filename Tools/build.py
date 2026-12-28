#!/usr/bin/env python3
"""Build independent UnDOS projects without using the root IDE launcher."""
import argparse
import hashlib
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def run(*command):
    subprocess.run([str(arg) for arg in command], cwd=ROOT, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=(
        "sdk", "kernel", "hal-x86-old", "subsystem-network", "loader-elfundos",
        "apps", "image", "grub-direct", "hosted",
        "docker-toolchain", "docker-sdk"))
    parser.add_argument("--docker", action="store_true", help="Run in the cross-toolchain container")
    parser.add_argument("--toolchain-image", default="gcc-standalone:i686-elf")
    parser.add_argument("--sdk-image", default="undos-sdk:dev")
    parser.add_argument("--build-root", type=Path, default=ROOT / "build")
    parser.add_argument("--config", default="Debug")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--cmake-arg", action="append", default=[])
    parser.add_argument("--system-files", action="append", type=Path, default=[],
                        help="Explicit directory of extra files to stage under /System")
    parser.add_argument("--direct-module", type=Path,
                        help="Existing undos_direct.mod for image assembly")
    parser.add_argument(
        "--module-only", action="store_true",
        help=argparse.SUPPRESS,
    )
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.docker and args.command not in (
            "sdk", "kernel", "hal-x86-old", "subsystem-network",
            "loader-elfundos", "apps", "image", "grub-direct"):
        parser.error("--docker applies only to build commands")
    if args.module_only and args.command != "grub-direct":
        parser.error("--module-only applies only to grub-direct")
    build_root = args.build_root.resolve()
    default_module = ROOT / "build/grub-direct-loader/target/grub-core/undos_direct.mod"
    if args.command == "image" and args.direct_module is None:
        run(sys.executable, ROOT / "Tools/build-grub-direct.py")
        args.direct_module = default_module
    if args.docker:
        if args.command == "grub-direct":
            relative_build = build_root.relative_to(ROOT)
            (build_root / "tmp").mkdir(parents=True, exist_ok=True)
            run("docker", "run", "--rm", "--pull=never", "--network=none", "-e",
                f"TMPDIR=/src/{relative_build / 'tmp'}",
                "-v", f"{ROOT}:/src", "-w", "/src",
                args.toolchain_image, "python3", "Tools/build.py", "kernel",
                "--build-root", str(Path("/src") / relative_build),
                "--config", args.config, "--jobs", args.jobs,
                *(("--cmake-arg=" + argument) for argument in args.cmake_arg))
            run(sys.executable, ROOT / "Tools/build-grub-direct.py")
            return
        relative_build = build_root.relative_to(ROOT)
        (build_root / "tmp").mkdir(parents=True, exist_ok=True)
        command = ["python3", "Tools/build.py", args.command,
                   "--build-root", str(Path("/src") / relative_build),
                   "--config", args.config, "--jobs", str(args.jobs)]
        for argument in args.cmake_arg:
            command.append("--cmake-arg=" + argument)
        for directory in args.system_files:
            command.extend(("--system-files", str(Path("/src") / directory.resolve().relative_to(ROOT))))
        if args.direct_module:
            command.extend(("--direct-module",
                            str(Path("/src") / args.direct_module.resolve().relative_to(ROOT))))
        run("docker", "run", "--rm", "--pull=never", "--network=none", "-e",
            f"TMPDIR=/src/{relative_build / 'tmp'}",
            "-v", f"{ROOT}:/src", "-w", "/src",
            args.toolchain_image, *command)
        return
    if args.command.startswith("docker-"):
        sdk = args.command == "docker-sdk"
        run("docker", "build", "-f",
            ROOT / ("userspace-base/Dockerfile" if sdk else "toolchain/Dockerfile"),
            "-t", args.sdk_image if sdk else args.toolchain_image,
            *(["--build-arg", f"TOOLCHAIN_IMAGE={args.toolchain_image}"] if sdk else []),
            ROOT if sdk else ROOT / "toolchain")
        return

    sdk_prefix = build_root / "sdk" / args.config

    def cmake(source, name, *options, target=None, cross=True):
        directory = build_root / name / args.config
        configure = ["cmake", "-S", ROOT / source, "-B", directory,
                     f"-DCMAKE_BUILD_TYPE={args.config}", *options]
        if cross:
            if source in ("kernel", "drivers", "kernel-hal-x86-old"):
                toolchain = ROOT / "kernel/cmake/i686-toolchain.cmake"
            elif source.startswith("userspace-apps/") or source == "Tests/ABI":
                toolchain = sdk_prefix / "share/cmake/UnDOS/UnDOS-toolchain.cmake"
            else:
                toolchain = ROOT / "userspace-base/SDK/UnDOS-toolchain.cmake"
            configure.append(f"-DCMAKE_TOOLCHAIN_FILE={toolchain}")
        run(*configure, *args.cmake_arg)
        run("cmake", "--build", directory, "--config", args.config,
            "--parallel", args.jobs, *(["--target", target] if target else []))
        return directory

    def sdk():
        cmake("userspace-base/SDK", "sdk-components", f"-DUNDOS_SDK_PREFIX={sdk_prefix}", target="sdk")

    def kernel(name="kernel-components", *options):
        directory = cmake("kernel", name, *options)
        hal_directory = cmake("kernel-hal-x86-old", "hal-x86-old")
        driver_directory = cmake("drivers", "driver-components")
        manifest = json.loads((directory / f"artifacts-{args.config}.json").read_text())
        for component, component_directory in (("HAL", hal_directory),
                                               ("drivers", driver_directory)):
            component_manifest = json.loads(
                (component_directory / f"artifacts-{args.config}.json").read_text()
            )
            files = component_manifest["files"]
            duplicates = manifest["files"].keys() & files.keys()
            if duplicates:
                raise ValueError(f"Duplicate {component} destinations: {sorted(duplicates)}")
            manifest["files"].update(files)
            existing_names = {entry.split(":", 1)[0] for entry in manifest["subsystems"]}
            for entry in component_manifest.get("subsystems", []):
                name = entry.split(":", 1)[0]
                if name in existing_names:
                    raise ValueError(f"Duplicate subsystem registration: {name}")
                existing_names.add(name)
                manifest["subsystems"].append(entry)
        (directory / f"workspace-artifacts-{args.config}.json").write_text(
            json.dumps(manifest, indent=2) + "\n")
        return directory

    def apps():
        sdk()
        manifest = build_root / "apps" / f"artifacts-{args.config}.json"
        app_manifest = build_root / "apps" / f"application-artifacts-{args.config}.json"
        run(sys.executable, ROOT / "userspace-apps/build.py",
            "--sdk", sdk_prefix, "--build-root", build_root / "apps-sdk",
            "--manifest", app_manifest, "--config", args.config, "--jobs", args.jobs,
            *(("--cmake-arg=" + argument) for argument in args.cmake_arg))
        files = json.loads(app_manifest.read_text())["files"]
        output = build_root / "apps-sdk" / "ABI" / args.config
        directory = cmake("Tests/ABI", "apps-sdk/ABI",
                          f"-DUnDOS_DIR={sdk_prefix / 'share/cmake/UnDOS'}",
                          f"-DUNDOS_SDK_ROOT={sdk_prefix}",
                          f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=$<1:{output}>",
                          f"-DCMAKE_LIBRARY_OUTPUT_DIRECTORY=$<1:{output}>")
        for filename in ("abitest.elf", "abitest.so", "abinext.so", "abimiss.elf"):
            path = directory / filename
            if not path.is_file():
                raise RuntimeError(f"Missing application artifact: {path}")
            destination = "System/" + filename
            if destination in files:
                raise RuntimeError(f"Duplicate application artifact: {destination}")
            files[destination] = str(path)
        manifest.write_text(json.dumps({"files": files}, indent=2) + "\n")

    if args.command == "sdk":
        sdk()
    elif args.command == "kernel":
        kernel()
    elif args.command == "hal-x86-old":
        cmake("kernel-hal-x86-old", "hal-x86-old")
    elif args.command == "subsystem-network":
        cmake("kernel", "kernel-components", target="network")
    elif args.command == "loader-elfundos":
        cmake("kernel", "kernel-components", target="native_elf_loader")
    elif args.command == "apps":
        apps()
    elif args.command == "hosted":
        directory = cmake("Tests/Hosted", "hosted", cross=False)
        run("ctest", "--test-dir", directory, "--build-config", args.config,
            "--output-on-failure", "--parallel", args.jobs)
    elif args.command == "grub-direct":
        kernel()
        run(sys.executable, ROOT / "Tools/build-grub-direct.py")
    elif args.command == "image":
        directory = kernel()
        apps()
        run(sys.executable, ROOT / "Image/assemble.py",
            "--kernel-manifest", directory / f"workspace-artifacts-{args.config}.json",
            "--direct-module", args.direct_module.resolve(),
            "--apps-manifest", build_root / "apps" / f"artifacts-{args.config}.json",
            "--loader-manifest", directory / f"loader-artifacts-{args.config}.json",
            "--output", build_root / "image",
            *(value for directory in args.system_files
              for value in ("--system-files", directory.resolve())))


if __name__ == "__main__":
    main()
