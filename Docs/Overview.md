# UnDOS system overview

[Project overview](../README.md)

UnDOS is a modular x86 operating system for the 386, 486, and early Pentium.
Its kernel owns portable services; the Hardware Abstraction Layer (HAL) and
hardware drivers handle platform-specific operations. Applications use the
UnDOS SDK and a familiar `main()` entry point. CMake consumers can use
`find_package(UnDOS)`; ordinary applications do not supply linker scripts or
special flags. See the [SDK guide](SDK.md) for the application build path.

The development goal is a short, predictable edit-build-test loop. This matters
on the priority CPUs, where moving files to the machine for a long test cycle is
slow. Keep boundaries clear and complexity inside the kernel, SDK, and build
tools rather than requiring application authors to manage kernel details.

The project combines a Unix-style single root with an NT-influenced kernel. It
aims to give application and driver authors a familiar development experience
while keeping implementation details behind maintainable boundaries. Interest
in retro hardware is a design motivation, not evidence that every target is
supported: a 386 with 8 MiB is not expected to be a good daily machine, while
the owner hopes a Pentium 4 can support more work.

## Personality and goals

A personality is the application-facing view of the world. The kernel owns
processes and services underneath it. Native ELF applications are the current
application path. DOS16 through VM86, DOS32 or extender handling, executable
patching, and other DOS compatibility layers are exploratory ideas, not
implemented behavior or compatibility promises.

Future goals include a pageable kernel, an ACPI HAL, and PCIe bus support. SMP
is considered in the design but is **NOT_YET_VERIFIED**. Root bus discovery is
configured by the HIVE; the HAL reports no bus itself. The configured ROOT list
includes `bus_pci` followed by `bus_isa`, and the PCI driver contains the
enumeration path. Runtime enumeration on physical PCI hardware is
**NOT_YET_VERIFIED**. See [Architecture](Architecture.md) and
[PnP](PnP.md) for current boot and device behavior.

Kernel development uses C++ ownership wrappers and distinct virtual and
physical address types to reduce lifetime and address-space mistakes. See
[kernel memory and ownership](Development.md#kernel-memory-and-ownership) for
`VirtualAddress`, `PhysicalAddress`, `KObjectPtr`, and the currently non-owning
`KDevicePtr`.

## Follow one boot to an application

The current image uses GRUB to load the UnDOS Multiboot2 Stage 1.5 and preload
the kernel and HAL images as modules. The stage links them and constructs the
kernel handoff; GRUB still performs disk and filesystem access. `kernel_core_main`
initializes the HAL and kernel managers, mounts an early read-only boot volume,
starts boot drivers, discovers native volumes, and mounts the selected root. It
registers `NativeElfLoader` before starting `/System/init.elf`. See
[current boot order](Architecture.md#current-boot-path).

```mermaid
flowchart LR
    G[GRUB] --> S[Multiboot2 Stage 1.5]
    G --> Modules[Preloaded kernel and HAL]
    Modules --> S
    S --> K[Kernel entry]
    K --> H[HAL]
    H --> M[Kernel managers]
    M --> P[PnP and drivers]
    P --> V[Volumes and VFS]
    V --> R[Register NativeElfLoader]
    R --> E[ELoader starts init]
    E --> A[Application and CRT]
```

## Component responsibilities

| Component | Responsibility |
|---|---|
| HAL | Provides the hardware-specific CPU, memory, interrupt, timer, and I/O boundary. |
| Object Manager | Owns typed kernel objects and the system namespace used to find them. |
| Resource Manager | Arbitrates device resource grants (fixed, ranges, and alternatives), detects conflicts, and lets drivers query grants. |
| VolMgr | Turns disk partition ranges into Volume devices and forwards bounded I/O to the parent disk. |
| Subsystem | Loads resident relocatable kernel modules, their dependencies and exports, and configured automatic starts. |
| ELoader | Loads a user executable and its shared objects, relocates them, then transfers control to the executable entry. |

These names describe UnDOS responsibilities, not Windows compatibility. UnDOS
uses familiar Win32-style application concepts, but it does not promise Windows
binary compatibility. For PnP's NT-inspired vocabulary and its implementation
differences, see [Plug and Play](PnP.md).

## See also

- [Architecture and boot order](Architecture.md)
- [Storage and root mounts](Storage.md)
- [Plug and Play](PnP.md)
- [Process startup](ProcessStartup.md)
- [Application SDK](SDK.md)
- [Kernel object definitions](../kernel/API/include/kernel/device.hpp)
