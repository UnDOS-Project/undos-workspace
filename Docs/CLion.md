# CLion setup

Use CLion with CMake 3.27 or later and a running Docker engine in Linux-container
mode. No local cross-compiler or SDK build is required.

## One-time toolchain setup

Pull the published images:

```sh
docker pull ghcr.io/undos-project/toolchain:latest
docker pull ghcr.io/undos-project/userspace-base:latest
```

If a package is private, first use `docker login ghcr.io` with an account that has
package read access. Do not put credentials in presets. Use the platform supplied
by the image; an amd64 image needs Docker emulation on an ARM host.

In **Settings > Build, Execution, Deployment > Toolchains**, add these Docker
toolchains. Use the exact names, because the presets select them by name:

| Name | Image | C / C++ compiler |
|---|---|---|
| `UnDOS Toolchain` | `ghcr.io/undos-project/toolchain:latest` | `i686-elf-gcc` / `i686-elf-g++` |
| `UnDOS SDK` | `ghcr.io/undos-project/userspace-base:latest` | `i686-elf-gcc` / `i686-elf-g++` |

Use the container's `cmake` and `make`. The Alpine-based toolchain image also
installs the prebuilt GRUB binaries used for image assembly; project builds do
not compile GRUB from source or build the retired `undos_direct` module.

CMake presets cannot create CLion Docker toolchains. CLion also imports new
preset profiles disabled by default. These are one-time IDE steps, not automatic
project configuration. See [CLion's preset documentation](https://www.jetbrains.com/help/clion/cmake-presets.html).

## Open and build

Open `boot/`, `drivers/`, `kernel/`, `kernel-hal-x86-old/`, `userspace-base/`, or
any application directory with a `CMakeLists.txt` under `userspace-apps/`.
Enable `debug` or `release` in the CMake settings, then build its preset.
Each project uses separate `build/clion-debug` and `build/clion-release` trees.
Do not reuse host-compiler or root-workspace caches.

The kernel, HAL, and `boot/` Stage 1.5 select the kernel toolchain. Userspace-base
selects its source SDK toolchain and its build preset stages the SDK at
`build/clion-<config>/sdk`. Applications use the installed SDK at `/opt/undos-sdk`
in the published userspace-base image. `boot/` builds the Multiboot2 Stage 1.5
ELF; it does not build a GRUB module. Build it from the workspace root with
`python3 Tools/build.py stage15 --docker` or use the `boot/` CMake preset.
The generated ELFs cannot run on the host. Deploy them to UnDOS; CLion host
Run/Debug is not an OS boot configuration.

The root CMake launcher remains available for Kernel, SDK, CRT, and native Hosted
profiles. Use a native toolchain for Hosted, not one of the Docker cross-toolchains.

## Dependencies and updates

CMake downloads pinned GitHub source archives into each build tree when a local
sibling checkout is absent. Kernel and userspace-base use `UnDOS-Project/abi`.
Drivers and HAL also use `UnDOS-Project/kernel`, but build only its API and KStd
targets, not the kernel. Init downloads the Fontloader headers from a pinned
`UnDOS-Project/userspace-initial-apps` archive if its sibling directory is absent.
No dependency is downloaded into the source tree. Initial standalone configuration
needs network access to GitHub; later builds reuse the downloads.

In the root of kernel, drivers, HAL, userspace-base, or Init, update the lock:

```sh
cmake -P cmake/UpdateDependencies.cmake
```

This writes the current `main` commit IDs to `cmake/DependenciesLock.cmake`.
Review the change and reload CMake. To select a release or another known commit,
edit the lock's revision explicitly. Keep kernel and ABI revisions compatible;
compatibility across arbitrary revisions is **unverified**.
The script does not update a local checkout. The full UnDOS repository continues
to use its sibling submodules; update their revisions with Git instead.
Set `UNDOS_ABI_SOURCE_DIR`, `UNDOS_KERNEL_SOURCE_DIR`, or
`UNDOS_FONTLOADER_SOURCE_DIR` to use an explicit checkout. An absent default
directory triggers the pinned download.

To update the compiler or application SDK, pull the two published images again.
Rebuild the Boot image after a toolchain update. For reproducible builds, select
image digests in the named CLion toolchains and supply
`--build-arg TOOLCHAIN_IMAGE=ghcr.io/undos-project/toolchain@sha256:...`
for Boot. The SDK image itself is the application's dependency; applications do
not rebuild userspace-base.

The Alpine toolchain installs the prebuilt GRUB utilities and BIOS runtime
(`grub` and `grub-bios`). Image assembly reads the runtime from the package
installation; no GRUB binaries or modules need to be copied into the workspace.
Validate Alpine package updates against the Multiboot2 image tests.

For a complete OS image, use `./build-hdd.sh` from the repository root.
