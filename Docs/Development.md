# Building and developing UnDOS

[Project overview](../README.md)

Repository commands in this guide run from the repository root.
For external applications, use the [SDK guide](SDK.md).

## Repository layout and build entry points

The repository has independent CMake projects and a thin root IDE launcher.
Python 3 commands orchestrate builds on macOS, Windows, and Linux. Docker
supplies the cross-toolchain and image utilities; native cross-builds require
equivalent tools on PATH. Native hosted tests use the host compiler.

| Directory | Ownership |
|---|---|
| `toolchain/` | Cross-toolchain image |
| `kernel/` | Kernel source |
| `kernel/cmake/` | Kernel-side CMake helpers, `i686-toolchain.cmake`, `add_hal`, `add_subsystem` |
| `kernel-hal-x86-old/` | Legacy x86 HAL |
| `kernel/Subsystems/Network/` | Loadable network subsystem |
| `kernel/ELoader/` | Native ELF userspace bootstrap loader |
| `kernel/API/` | Kernel and driver interface headers |
| `kernel/KStd/` | Kernel-space C++ support headers and tests |
| `drivers/` | Driver source, build files, and standalone `add_driver` helper |
| `boot/Stage15/` | GRUB-loaded Multiboot2 stage and preloaded kernel/HAL handoff |
| `userspace-base/CRT/` | Application startup, lifecycle and C library |
| `userspace-apps/` | Independent SDK-consuming applications |
| `userspace-base/SDK/` | SDK producer, CMake package, compiler drivers and GUI |
| `userspace-base/cmake/` | CMake helpers for the SDK and CRT builds |
| `undos-abi/` | Public shared headers, ABI note and syscall IDL inputs |
| `Tests/Hosted`, `Tests/ABI` | Native tests and SDK-built ABI fixtures |
| `Image/` | Manifest-based image assembly, GRUB template and boot tools |
| `Tools/` | Development tools and orchestration |
| `hive-editor/` | Configuration hive editor |

From the repository root:

```sh
python3 Tools/build.py docker-toolchain
python3 Tools/build.py docker-sdk
python3 Tools/build.py sdk --docker
python3 Tools/build.py kernel --docker
python3 Tools/build.py hal-x86-old --docker
python3 Tools/build.py subsystem-network --docker
python3 Tools/build.py loader-elfundos --docker
python3 Tools/build.py apps --docker
python3 Tools/build.py stage15 --docker
python3 Tools/build.py image --docker
python3 Tools/build.py hosted
```

Use `Tools/build.py` for orchestration, not compiler dependency management.
The application set includes `KRECV.ELF` for
[Kermit file receive over the serial-shell connection](Kermit.md).

`apps` stages the SDK, then calls `userspace-apps/build.py`. That script also
builds the applications with an installed SDK and no kernel checkout. `image`
builds the kernel, HAL, network subsystem, drivers, ELF loader, SDK, applications, and Multiboot2 Stage 1.5, then assembles `build/image/os.iso` and
`build/image/fat32.img`. Kernel and SDK builds remain independent.
Keep component dependencies within their ownership boundaries. Do not add
application dependencies to the kernel or kernel dependencies to the SDK
producer. `kernel/cmake/` owns the kernel-side CMake helpers, `userspace-base/cmake/`
owns the userspace CMake helpers, and `undos-abi/IDL/` owns syscall
inputs. The `kernel` command builds the kernel, network subsystem, and ELF
loader together, then builds the HAL and drivers as separate projects and
combines their manifests for image assembly. `hal-x86-old` builds the HAL
independently. `subsystem-network` and `loader-elfundos` build their respective
kernel targets without building the other targets.
Use `--config Release`, `--jobs N`, or `--build-root PATH` as needed.
Repeated `--cmake-arg=-DNAME=VALUE` arguments reach CMake configuration.
With `--docker`, build roots and extra input directories must be inside the
repository bind mount. Omit `--docker` to use tools installed on the host.

HAL CI uses the public ABI checkout, the latest kernel release headers, and
`ghcr.io/undos-project/toolchain:latest`. The HAL repository needs Actions read
access if the image is private; pull requests from forks require a public image.
Tag pushes publish `hal_x86_old.elf`. Compatibility with kernel revisions
other than the headers used for the build is not yet verified.

Userspace-apps CI builds with `ghcr.io/undos-project/userspace-base:latest` and
publishes `userspace-apps.zip` on tag pushes. The archive contains applications,
their configuration files, and licenses under `System/`; image-owned fonts are
not included. If the SDK package is private, grant the userspace-apps repository
Actions read access. Pull requests from forks require a public package.

Build trees are separated by component and configuration:
`build/kernel-components/Debug`, `build/hal-x86-old/Debug`,
`build/driver-components/Debug`, `build/stage15/Debug`,
`build/sdk-components/Debug`, `build/sdk/Debug`,
`build/apps-sdk/<name>/Debug`, and `build/hosted/Debug`. Image assembly consumes
generated artifact manifests and rebuilds `build/Staging/` from scratch. It never
reuses files from an earlier build. The image layout is visible at
`build/Staging/`; its `boot/` and `System/` paths match the paths on the ISO and
FAT disk. Supply additional runtime probes explicitly with
`--system-files build/probe`; each file in that directory is staged under
`/System`.

Syscall bindings and dispatch code are generated under
`<component-build-dir>/generated/syscalls/`, not in the source tree. Each
component builds its own copy and the SDK installs its generated public headers.
See [Syscall IDL](SYSCALLS_IDL.md) for regeneration commands.

## Kernel and module global constructors

Prefer constant initialization: use a `constexpr` constructor and `constinit`
where applicable. A dynamic kernel or module initializer must only store values
in its own object. It must not allocate, log, lock, call the HAL, or read or
call another global. Put stateful setup in explicit initialization functions.

The kernel runs its retained constructor table before HAL initialization.
Kernel-loaded drivers and subsystems run their `.ctors` and `.init_array`
constructors after relocation and dependency loading, before the module entry
point. User images use their own startup path. Destructors do not run for the
kernel or resident modules: `.dtors` and `.fini_array` are ignored, and
`__cxa_atexit` is a no-op.

See the [kernel constructor startup code](../kernel/Source/src/crt_init.cpp),
[linker script](../kernel/Source/linker.ld), and
[module initializer validation](../kernel/Components/Loader/src/elf_init.hpp).

For CLion, use the [container toolchains and standalone presets](CLion.md).
Each component can be opened on its own; CMake downloads pinned dependencies
when sibling checkouts are absent. The root CMake launcher still adds one
component selected with `-DUNDOS_COMPONENT=Kernel` (the default), `SDK`, `CRT`,
or `Hosted`. Use a separate build directory and profile for each.
Do not exchange the kernel and SDK toolchain files or reuse native caches.
For `Hosted`, select native host compilers, not the i386 cross-compiler.

SDK and kernel source builds need the public ABI and the cross-toolchain.
HAL and driver builds also need the kernel headers and CMake helpers.
Sibling checkouts are used when present; standalone CMake builds download
locked GitHub revisions when they are absent.
The kernel build produces `kernel-headers.zip` with `API/`, `KStd/`, and
`cmake/`; tag releases include this archive, `kernel.elf`, `ELoader.elf`, and
`network.elf`. Extract the archive into `kernel/` for HAL or driver builds
without the kernel source. Use the archive from the target kernel build and a compatible
`undos-abi/` checkout; compatibility between revisions is not yet verified.
The driver interface is not yet a stable SDK. Applications can build against
an installed SDK without any sibling source directories.

## Kernel error conventions

Stage 1.5 exports only default/protected global or weak ELF symbols, excluding
image-private hidden/internal definitions. Duplicate exports retain the first
definition, matching boot relocation lookup. Boot handoff and driver lookup
preserve symbol names up to 255 bytes; longer names fail explicitly rather than
being truncated into false duplicates.

Kernel operations report status with `kstd::error_code`; operations producing a
value use `kstd::expected<T, kstd::error_code>`. `kernel::KernelError` names the
kernel category's values and converts implicitly to an error code; other
subsystems can use their own categories. Check status codes with their boolean
conversion (zero means success), and compare specific failures with their
category-aware error codes. Propagate the original error
instead of replacing it with `false`, `nullptr`, a negative integer, or a
successful zero-byte transfer. Predicates and optional lookup results still
represent ordinary false/absent outcomes, and EOF remains a successful empty read.
Subsystems own their domain validation, including size and format limits; syscall
handlers adapt ABI arguments and resolve the caller's handles.

The kernel error category has permanent, allocation-free storage: error codes
may retain its reference for the kernel's lifetime. It does not register a
static destructor or depend on the application's `atexit` runtime.
The `kstd` generic and system categories also use permanent, allocation-free
storage without destructor registration, including when default-constructing
or clearing an error code.
Cross-image callers use the exported C-linkage `KE_ERROR_GetCategory` entry
point through the existing inline C++ helpers, so LTO cannot discard the category
accessor required by the HAL or drivers. It returns a non-null pointer at the
linkage boundary; C++ callers retain the reference-based category interface.
Freestanding library contract violations use the C-linkage `KE_RUNTIME_Panic`
hook, including pure-virtual calls; HAL and driver images do not depend on a
mangled C++ panic export.

Handwritten syscall handlers and generated internal dispatch functions return
`kstd::error_code`. Only the public dispatch boundary converts errors to the unchanged
`SyscallReturnCode` ABI through `kernel::KErrorToSysReturnCode`. The
mapper checks the category before interpreting its value;
unrecognized categories or errors without a truthful ABI equivalent return
`UNKNOWN`.

## Kernel log formatting

`KE_Print(message)` sends plain text directly to `KE_PrintBuffer`, without parsing
braces or using a formatting buffer. String literals and fixed arrays use a
bounded string view; dynamic strings and explicit views are also supported.

`KE_Print("Device {} at {x}", name, address)` packages arguments into a stack
array for a shared parser and integer conversion routine. Named output sinks
keep the formatter independent of the variadic argument pack. Formatting remains
allocation-free for early boot. The default 256-byte output buffer can be changed
with `KE_Print<Size>`; overflowing output ends in `...`, while an exact fit is
not truncated. Each call submits its message to `KE_PrintBuffer` once.

## How to build the OS

Build the toolchain once with `python3 Tools/build.py docker-toolchain`.
Build the OS with `python3 Tools/build.py image --docker`.
Use `run-qemu.sh` to run it, or `debug-and-run-for-15-seconds.sh` to build a
debug image and run it. Both wrappers bound QEMU execution to 15 seconds.

The QEMU scripts (`run-qemu.sh`, `run-qemu-fg.sh`) add a Sound Blaster 16
(`-device sb16`: port 0x220, IRQ 5, DMA 1/5). Set `UNDOS_SB16=0` to remove
the card. Set `UNDOS_AUDIODEV` to select the host audio backend: the default
is `none` for `run-qemu.sh`, and `coreaudio` on macOS for `run-qemu-fg.sh`.
At boot, `audio_sb16` logs `sb16: DSP 4.05 at 0x220 IRQ 5 DMA 5, self-test 2 IRQs`
(verified with `-machine pc -cpu 486 -vga cirrus` at `-m 32` and `-m 16`).
`StartDevice` holds the device I/O mutex during the self-test, so
`AUDIOEN.ELF` waits until the self-test ends.

## Selecting the root volume

The generated GRUB configuration selects the root volume with
`root=UUID=3937-4D14`. The UUID is the FAT volume serial number written as
eight hexadecimal digits, with a hyphen after the fourth digit. Hexadecimal
letters can use either case. For example, serial `0x39374D14` is
`3937-4D14`. `Tools/make-initial-disk.py` and `create-initial-hdd.sh` write
this serial into the image.

UUID selection probes native Volume devices after Plug and Play discovery has
settled. It supports FAT12, FAT16, and FAT32 volumes with a valid serial field.
The kernel requires exactly one matching volume. A malformed UUID, no match,
multiple matches, or a volume read failure stops boot before the early boot
volume is unmounted. Cloned disks can have the same serial, so booting with
more than one clone connected is ambiguous.

The early BIOS reader uses the same UUID before native drivers load. The
selected volume must be FAT12, FAT16, or FAT32 on a supported BIOS-visible disk; see
[Storage](Storage.md#read-the-early-boot-volume). Native device-name selectors
are not supported. A UUID selector requires `rootfs=FAT`.

## GRUB-loaded Multiboot2 Stage 1.5

Fresh images load `boot/Stage15/undos_stage15.elf` with GRUB's `multiboot2`
command and preload `kernel.elf` and `hal_x86_old.elf` with `module2`. The stage
validates the Multiboot2 information tags, links both ELF32 images, constructs
the existing `BootInfo` ABI and paging state, and transfers to the kernel. GRUB
still performs disk/filesystem access and reads all three ELF files; this stage
does not replace GRUB or implement a disk reader. `boot/GrubDirect/` remains as
inactive legacy source and is not built by the root image workflow.

Run the commands from the repository root:

```sh
python3 Tools/build.py stage15 --docker --build-root build/stage15
python3 Tools/build.py image --docker --build-root build/stage15
```

The image command builds the kernel, HAL, drivers, applications, and Stage 1.5,
then assembles `build/stage15/image/os.iso` and `fat32.img`. The Alpine
toolchain image supplies `grub-mkrescue`, `xorriso`, and, on supported Alpine
architectures, the BIOS module runtime as prebuilt packages. Image assembly
uses that package runtime directly rather than a workspace copy. Project builds
do not build `undos_direct`; the initial-HDD workflow has a separate pinned
GRUB cross-build fallback for cached images without the `i386-pc` package
runtime. Assembly validates the Stage 1.5 ELF32/Multiboot2 header and stages
`multiboot2.mod`, its declared module dependencies, and the dependency list
alongside the new boot payloads.

Create or replace the initial HDD image with `./create-initial-hdd.sh`. This
formats the disk, installs the MBR/core using the toolchain image's native
`grub-mkimage`, copies the complete `i386-pc` runtime—including all built
modules—and installs `Image/grub.cfg.in`. It uses Alpine's packaged runtime
when present. If the cached toolchain image lacks BIOS modules (as on Alpine
ARM64), it builds a separate `undos-grub-i386-pc:2.14` image from the pinned
upstream GRUB 2.14 source with the existing `i686-elf` cross-compiler; this
does not rebuild the general toolchain image or build `undos_direct`. Docker
uses the cached toolchain image's own platform for both paths. This workflow
requires that image, network access for the one-time GRUB source/dependency
download when the fallback is needed, and host `mformat`, `mmd`, and `mcopy`
utilities. The cross-build explicitly targets the i386 instruction set so the
BIOS core can start on 486-class CPUs. It is the only HDD workflow that
installs GRUB; `build-hdd.sh` intentionally leaves an already-installed GRUB
core unchanged. The generated core embeds `boot/grub-early.cfg`: it searches
for the FAT volume by UUID, sets GRUB's `root` and `prefix`, and loads
`/boot/grub/grub.cfg` automatically. The `configfile` command is included in
the core, so no prompt commands or manually loaded module are needed. Initial
HDD images reserve the final 256 sectors for compatibility with ATA devices
that report a slightly smaller capacity; the MBR partition length and FAT BPB
volume size are set to that same reserved boundary.

To rebuild and publish OS artifacts to the existing HDD image, run
`./build-hdd.sh` intentionally. It builds Stage 1.5, kernel, HAL, drivers, and
applications, then syncs their managed `boot/` and `System/` payloads through
`build/Staging/`. It does not install or update GRUB, rewrite `grub.cfg`, touch
the disk's boot area, or remove GRUB modules; the image must already have been
initialized with `create-initial-hdd.sh`. It performs no QEMU boot test and
requires Python 3, Docker with an available daemon, mtools (`mdir`, `mtype`,
`mcopy`, and `mmd`), and `lsof`. It checks disk identity and file inventories
before and after the sync. Do not run it unless you intend to change
`HDD_IMG.IMG`.

The stage expects GRUB's 32-bit protected-mode handoff with paging disabled,
uses the shared loader core's ELF32 and 512 MiB memory-map constraints, and
retains the existing kernel/HAL `BootInfo` contract. CPU preflight and the final
transition are reused from the direct-loader implementation, but QEMU success
does not establish physical 386/486 compatibility. Hardware compatibility
remains `NOT_YET_VERIFIED`.

Run the hosted Multiboot2 parser and shared loader-core checks:

```sh
cmake -S Tests/Hosted -B build/stage15/hosted
cmake --build build/stage15/hosted --target Multiboot2InfoTests GrubDirectTests
build/stage15/hosted/tests/Multiboot2InfoTests
```

`GrubDirectTests` still covers shared loader-core behavior; it does not activate
the legacy GRUB module. On Apple Silicon, hosted tests use the host compiler and
do not need the cross-toolchain container.

## Bounded GUI development workflow

Use the wrapper scripts rather than invoking QEMU directly:

```sh
./debug-and-run-for-15-seconds.sh
```

`run-qemu.sh` defaults to headless display plus serial output. For visual
inspection set `UNDOS_DISPLAY` to an available QEMU backend, for example
`UNDOS_DISPLAY=cocoa ./run-qemu.sh` on macOS. `UNDOS_VGA=std` selects the VGA
fallback instead of Cirrus. `UNDOS_QMP_SOCKET=/absolute/path/to/socket` enables
a local QMP socket for screenshot capture and input injection. All modes retain
the 15-second runtime bound. `UNDOS_SERIAL_STDIN=1` connects the standard input
of `run-qemu.sh` to the guest serial port. The default boot has no serial
shell (init starts `serlog`, not Agetty), so nothing reads that input unless
another program opens the port. Without it, the background QEMU process reads
`/dev/null`, as before.
`UNDOS_QEMU_CPU=486` is the default; set it to
`pentium` to test the other emulated CPU profile. `UNDOS_QEMU_BOOT=c` boots
the task-local `fat32.img` as a hard disk without attaching the ISO;
`UNDOS_QEMU_BOOT=d` preserves the default ISO boot. A serial-only boot is not a
visual GUI check. `UNDOS_QEMU_MEMORY` accepts `8`, `16`, or `32` MiB for
bounded low-memory scenarios and defaults to `32`. `UNDOS_QEMU_MACHINE`
accepts `pc` (the default) or `isapc`. On `pc`, QEMU gives a PCI Cirrus
GD5446 (1013:00B8), so `gfx_cirrus` loads through the CriticalDeviceDatabase
and 800x600x16 is available. The default `run-qemu.sh` path uses the legacy
Root ATA PIO binding; the PCI IDE validation runner opts into PIIX3 MWDMA. On
`isapc`, there is no PCI bus: the Cirrus card is ISA, `gfx_cirrus` does not
bind, and only `gfx_vga` 640x480x4 registers. With the shipped `DISPLAY.CFG`
(`800 600 16 60`), init then stops with a display setup error by design.

`python3 Tools/progman-smoke.py --output build/stage15/smoke --vga cirrus`
uses that wrapper to capture shell/menu/application checkpoints and verify a
quoted argument reaches the demo; use `--vga std` for the fallback path. Inspect
the generated PPM captures as well as the serial log.
Additional `--scenario` choices are `editing` (create and launch a program),
`failure` (missing executable and recovery), `windows` (system menu and group
states), `terminal` (help and exit), `terminal-stdio` (foreground child streams
and input/EOF), `terminal-close` (closing with blocked child input), `multiple` (mouse double-click,
independent instances, and closing one instance), and `font` (user-mode
TrueType decode, kernel registration, and private-face release). Run these sequentially:
they share the same writable disk image and must not run concurrently.

The `cursor` scenario checks the USER cursor APIs (`SetCursorPos`,
`ClipCursor`, `ShowCursor`; USER `430`–`434`) with `userspace-apps/CursorProbe`. Init
starts `serlog`, which copies user-mode log lines to raw serial about 1 s after
they are logged. This scenario detects the desktop from screenshots and, at the
end, waits for the probe results in the serial stream. It drives real mouse motion
through QMP and checks the 9x9 pointer in each screenshot after QEMU exits.
It needs the ISO image, and it is verified only with `--vga cirrus`:

```sh
./build-hdd.sh
python3 Tools/build.py image --docker --build-root build/build-hddimg --config Release
UNDOS_IMAGE_DIR="$PWD/build/build-hddimg/image" python3 Tools/progman-smoke.py \
  --scenario cursor --vga cirrus --output build/CursorSmoke/cirrus
```

The other scenarios wait for `progman: session ready` on raw serial. `serlog`
now streams that line there, but these scenarios are **NOT_YET_VERIFIED** with
the current init.

For the cacheless font-rendering contract, use a separate hosted build root
and run the full suite:

```sh
cmake -S Tests/Hosted -B build/remove-glyph-cache/hosted/Debug
cmake --build build/remove-glyph-cache/hosted/Debug -j4
ctest --test-dir build/remove-glyph-cache/hosted/Debug --output-on-failure
ctest --test-dir build/remove-glyph-cache/hosted/Debug -R 'font|USER|menu|GFX|chrome text' --output-on-failure
python3 Tools/build.py kernel --docker --build-root build/remove-glyph-cache --jobs 4
python3 Tools/build.py apps --docker --build-root build/remove-glyph-cache --jobs 4
python3 Tools/build.py image --docker --build-root build/remove-glyph-cache --jobs 4
```

Then run `menu-font` and `launch` sequentially on each VGA adapter. These
scenarios share writable image state and must not overlap. Each command uses
the bounded QEMU wrapper through `Tools/progman-smoke.py`:

```sh
UNDOS_IMAGE_DIR="$PWD/build/remove-glyph-cache/image" python3 Tools/progman-smoke.py --scenario menu-font --vga cirrus --output build/remove-glyph-cache/smoke/menu-font-cirrus
UNDOS_IMAGE_DIR="$PWD/build/remove-glyph-cache/image" python3 Tools/progman-smoke.py --scenario menu-font --vga std --output build/remove-glyph-cache/smoke/menu-font-std
UNDOS_IMAGE_DIR="$PWD/build/remove-glyph-cache/image" python3 Tools/progman-smoke.py --scenario launch --vga cirrus --output build/remove-glyph-cache/smoke/launch-cirrus
UNDOS_IMAGE_DIR="$PWD/build/remove-glyph-cache/image" python3 Tools/progman-smoke.py --scenario launch --vga std --output build/remove-glyph-cache/smoke/launch-std
```

Inspect the PPM captures and serial logs. On macOS, convert captures for
viewing with `sips -s format png <capture.ppm> --out <capture.png>`. Smoke
results are functional checks, not performance evidence. The 386/486 cost of
repeated non-pinned rendering remains `NOT_YET_VERIFIED`.

For terminal input or standard-handle changes, run the hosted `[tty]` and
`[standard-handles]` selectors. Also run the SDK terminal example with
`--scenario terminal-stdio` and `--scenario terminal-close` in separate
invocations. These image checks share writable state and each uses the bounded
15-second QEMU wrapper.
`terminal-stdio` requires the bitmap font and the SDK terminal probe in the
test image. It checks the shared shell's help and clear commands, and the
child's stdout, stderr, input response, and EOF
response in framebuffer captures rather than relying on kernel serial output.

Hosted tests can be configured independently:

```sh
cmake -S Tests/Hosted -B build-hosted
cmake --build build-hosted --target KernelTests -j4
build-hosted/tests/KernelTests '[progman],[user],[gfx]'
```

KStd, HAL-free driver rules, several kernel components, SDK GUI, and
application tests have separate targets. CTest labels select the separated
groups: `kstd`, `driver`, `kernel`, `sdk`, `application`, and `integration`.
The remaining `KernelTests` target still includes cross-component tests. Configure with
`-DUNDOS_SDK_TESTS_ONLY=ON` to build SDK and CRT tests without kernel or
application sources. See [hosted test instructions](../Tests/Hosted/README.md)
for the optional log diagnostic.

Program Manager work-package contracts and release gates are maintained with
the application sources and are not part of this development reference.

## Adding a New Cross-Binary Function

1. Declare the function interface prototype in a header inside `kernel_headers` using either `UNDOS_KERNEL_API` or `UNDOS_HAL_API`.
2. Implement the function inside its native project target normally.
3. You can reference and call this function instantly from the alternate target module. Stage 1.5 will automatically cross-stitch the references when parsing the
   `.symtab` layouts during boot.

## Kernel memory and ownership

UnDOS uses C++ types and Resource Acquisition Is Initialization (RAII) to make
ownership explicit and reduce leaks and use-after-free errors. Avoid raw owning
pointers. Prefer references for borrowed objects; use pointers when absence
(`nullptr`) is valid. Raw pointers still exist at low-level boundaries, so this
is a development rule, not a claim that the kernel is raw-pointer-free or that
C++ guarantees memory safety.

### Addresses are not ownership

Use `VirtualAddress` for an address in a virtual address space and
`PhysicalAddress` for a physical memory address. These are distinct tagged
types, defined in [address.hpp](../kernel/API/include/kernel/memory/address.hpp),
so APIs can distinguish the two instead of accepting an unclassified integer
or pointer. Neither type owns memory, frees an allocation, validates access,
or keeps a mapping alive.

Converting with `from_ptr()` or `as_ptr<T>()` changes the representation, not
the mapping or lifetime. A physical address must have an appropriate virtual
mapping before CPU code can dereference the memory. A `VirtualAddress` is not
necessarily accessible in the current address space.

Kernel APIs and kernel code must use `VirtualAddress` or `PhysicalAddress` for
addresses, not `void *`. Convert to a pointer only at the point where code needs
to access memory through an existing virtual mapping.

### Kernel object ownership: `KObjectPtr<T>`

`KObjectPtr<T>` is a reference-counted handle to an Object Manager object.
Constructing it from a raw pointer or copying it retains the object through
`KE_OB_Retain`; moving it transfers the reference. Destruction or replacement
releases the reference through `KE_OB_Release`. The Object Manager frees the
object when its last reference is released.

Keep a `KObjectPtr<T>` when retaining an object beyond a borrow. For example,
driver objects use `KObjectPtr<KDriverObject>`. Pass handles as `const &` when
the callee only borrows them, to avoid unnecessary atomic reference-count
updates. `get()` returns a borrowed raw pointer; do not keep that pointer after
the owning reference is gone. `release()` transfers responsibility for the
held reference without decrementing it; use it only for an explicit ownership
handoff.

Reference counting manages participating object references. It does not make
borrowed pointers safe after release, prevent reference cycles, or synchronize
access to the object's mutable state.

See [KObjectPtr](../kernel/API/include/kernel/fwd/KObjectPtr.hpp),
[the shared pointer wrapper](../kernel/API/include/kernel/fwd/KPtr.hpp), and
[Object Manager retain/release](../kernel/Components/Executive/src/object_manager.cpp).

### Device references: `KDevicePtr<T>`

`KDevicePtr<T>` provides typed access to device objects through the same
wrapper, but its retain and release hooks are currently no-ops. It is
**non-owning**: copying it does not extend device lifetime, and destroying it
does not free a device. The device must remain alive for every use of the
handle; do not infer ownership from the pointer-like syntax.

See [KDevicePtr](../kernel/API/include/kernel/fwd/KDevicePtr.hpp) and
[the driver guide](WritingADriver.md).

## Code Generation Invariant Rules

> [!IMPORTANT]
> When generating code modifications or additions for the UnDOS codebase, you must adhere strictly to these constraints:

* **No hosted standard library headers:** Do not include `<iostream>`, `<string>`, `<vector>`, or another hosted standard header. Use the header-only equivalents provided by `<strfmt.hpp>` or `kernel/KStd` in the `kstd` namespace (kernel space only).
* **PMM Initialization Placement:** Any allocation arrays, tracking structures, or page frame bitmaps generated for memory subsystem design must calculate their initial
  position pointers starting exactly at `boot_info->kernel_virtual_end`. Do not use hardcoded markers.
* **C-linkage exports:** Functions with API visibility must use `extern "C"` so the Stage 1.5 symbol map can match their names exactly.
* **Exported API names:** Use `<Module>_<SYSTEM>_<Name>` with `KE` or `HAL` as the module prefix, an uppercase system name, and a camel-case function name. For example, `KE_VMM_AllocateRegion`, `HAL_IO_Out8`, or `KE_OB_InsertObject`. Do not wrap exported functions in C++ namespaces.
* **References and pointers:** Prefer references. Use a pointer only when `nullptr` is a valid and expected argument or result.
* **Smart pointers:** Pass `KObjectPtr<T>` as `const &` when possible to avoid unnecessary atomic reference-count updates.
* **Driver state:** Do not store mutable driver state in global variables. Put it in a context structure, register it with `KE_IO_CreateDeviceWithContext<CONTEXT_STRUCT_NAME>` when creating the FDO, and access it through `pdo->deviceExtension.as<CONTEXT_STRUCT_NAME>()`.

## Minimal kernel text output

`KE_PrintBuffer` normalizes line breaks, adds one timestamp and CRLF per line,
and appends complete records to a statically initialized kernel log store.
The store retains up to 65,536 payload bytes and 256 descriptors. Each record
is at most 256 bytes. When output is truncated, the record includes
`[...truncated]`. The commit path uses bounded, non-blocking synchronization.
It does not allocate, yield, or call a device while the store or producer gate
is held. A contending or recursive producer drops its record.
Kernel-log records remain in the store. The kernel has no ordinary serial or
VGA mirror, route argument, opt-in path, or early firmware-print fallback. In
user mode, `/System/serlog.elf` copies the log to serial (see below).

The existing generated `DEBUG GetKernelLogSnapshot` syscall is not accepted as
safe. Its user-copy boundary remains **NOT_YET_VERIFIED**. The current source
describes `dataLength` as the buffer capacity; a zero-capacity call queries
size. A fill returns up to 256 bytes from `startByte`, relative
to the currently retained log. Each call captures its own cut, so eviction can
shift offsets between reads. `userspace-apps/TaskManager/probe.cpp` remains an existing test
caller. Do not treat this syscall or the probe as a safe log-retrieval path.
`/System/serlog.elf` calls this syscall about once a second in every default
boot. This use does not accept the syscall as safe; continuous use remains
**NOT_YET_VERIFIED**.

The serial driver configures COM1 at startup. HAL configures it lazily for
ordinary debug output. TTY and debug output can interleave; configuration can
clear queued UART data. The HAL detach fence prevents ordinary debug writes
while the port is being removed. TTY operations check attachment rundown and
detachment before nonempty transfers, but that check does not pin the
attachment for the whole operation. Program Manager and init report readiness
through `UD_SYS_PrintV1`, which writes to the kernel log store only.

The terminal panic path is HAL-owned. It claims a one-shot latch before it
formats output and attempts emergency serial output first. After v86 readiness,
the first panic makes a best-effort BIOS call only if the nonblocking BIOS claim
is available. It requests text mode 3, then sends at most 512 bytes through
BIOS teletype. A nested panic skips BIOS. Firmware can hang; visible text and
return to normal are not guaranteed. VGA drivers do not participate in panic
takeover. Normal graphics mode and presentation paths remain driver-owned,
without a shared VGA arbiter.
These paths do not add a graphical log viewer, a named log stream, or a new
shell/getty.

Hosted tests exercise the production store, timestamp helper, absence of
ordinary log-device callbacks, panic sequencing and BIOS call registers,
COM1 configuration, port-lifetime fencing, TTY rundown, and the existing
syscall boundary. They do not establish snapshot user-copy safety, BIOS
execution on target, physical-device behavior, or real SMP safety. The current
x86 HAL does not start application processors. Target lock-hold latency and
hardware behavior remain `NOT_YET_VERIFIED`; no latency acceptance threshold
has been set.

`kernel_core_main` creates `/System/init.elf` after device and display setup.
The kernel copies log records to COM1 only until `UsermodeWillStart()`, just
after `Loading init...`. After that, `serlog` copies user log lines to serial
about 1 s after they are logged. Earlier QEMU validation used a `pc` machine,
486, 32 MiB, and PCI Cirrus at 800x600x16@60. It did not cover the ISA-only
`isapc` display path (`gfx_vga` only) or a physical 486.

A platform-capability console may need additional routing beyond the current
serial and VGA consumers.

### Serial log stream (`serlog`)

Init starts `/System/serlog.elf "/Device/Serial0"` instead of Agetty. Init
gives the device path; `serlog` has no hardcoded device. `serlog` opens the
device for raw writing (no TTY, no termios) and relies on the serial driver's
startup COM1 configuration. Each second it reads the full retained log in
chunks of at most 256 bytes into a 64 KiB static buffer. It restarts the read
at most three times when `requiredBytes` changes, and skips a cycle whose
snapshot does not fit. It finds the longest record-aligned suffix of the
previous snapshot that matches the start of the new one and writes only the
bytes after it. The first cycle writes the whole retained log, so the kernel
lines that went to COM1 before init appear twice. If a wait or a write fails,
`serlog` logs one line and exits; init does not restart it.

Agetty stays in the source and in the image (`/System/agetty.elf`), but the
default boot has no serial shell. Kermit receive over serial
([Kermit](Kermit.md)) is therefore not available in the default boot.

Known limitations:

- Each 256-byte read takes its own cut. When the store is full, an append plus
  an eviction can leave `requiredBytes` unchanged, so a torn snapshot is not
  detected and lines can be duplicated or skipped.
- Content diffing cannot tell identical records apart. If identical trailing
  records are evicted and appended again, `serlog` can drop a repeated line.
- `dmesg -f` uses a byte-offset cursor that becomes wrong after the log wraps.
  This is a known design flaw and is not fixed.

Verification status:

- In QEMU (`pc`, 486, 32 MiB), raw writes to `/Device/Serial0` reach COM1 as
  readable text. Lines logged after boot appeared on serial within about 1 s,
  once each. After the 256-record store limit was passed (eviction), new lines
  continued with no full re-dump. The 64 KiB byte limit was not reached in this
  check. The 115200 8N1 setting on a real UART without termios is
  **NOT_YET_VERIFIED**.
- Continuous snapshot syscall safety is **NOT_YET_VERIFIED** (see above).
- QEMU does not throttle the serial port. At real 115200 baud, a 64 KiB dump
  takes about 5-6 s; timing on hardware is **NOT_YET_VERIFIED**.
- CPU cost on a 486 has not been measured.
