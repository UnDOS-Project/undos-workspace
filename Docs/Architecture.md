# Kernel architecture and boot

[Project overview](../README.md)

## Current boot path

The current image configuration starts the UnDOS Multiboot2 Stage 1.5 and
preloads the kernel and HAL as GRUB modules. GRUB still supplies disk and
filesystem access; the stage links the ELF images, constructs `BootInfo` and
paging state, then transfers to the kernel. This is an interim GRUB-loaded
stage, not the planned standalone BIOS bootloader. The old `undos_direct` GRUB
module remains only as inactive legacy source.

```mermaid
flowchart TB
    Firmware[Legacy BIOS] --> GRUB[GRUB]
    GRUB --> Stage[UnDOS Multiboot2 Stage 1.5]
    GRUB --> Modules[Preloaded kernel and HAL]
    Modules --> Stage
    Stage --> Handoff[ELF link, BootInfo, paging and transfer]
    Handoff --> Core[kernel_core_main]
    Core --> HAL[HAL_PLATFORM_Init]
    HAL --> Managers[VMM and Object Manager]
    Managers --> Services[PnP, resources, scheduler, dispatch, VFS]
    Services --> Early["Select root UUID and mount BootDeviceVolume at /"]
    Early --> Drivers[Configuration manager and Boot drivers]
    Drivers --> Root[HIVE selects bus drivers; bus_pci enumerates PCI when present]
    Root --> Drain[PnP worker drains: bus_pci or bus_isa, disk_ata, VolMgr, volume PDOs]
    Drain --> Select[root=UUID selection]
    Select --> Native[Unmount early /; mount native root]
    Native --> Auto[Automatic subsystems and drivers]
    Auto --> Loader[Register NativeElfLoader]
    Loader --> FinalDevices[Drain PnP; display fallback and raw-input setup]
    FinalDevices --> Init["KE_USER_CreateProcess(/System/init.elf)"]
    subgraph EarlyStorage[Early storage]
        BIOS[HAL BIOS boot-device reads] --> Mini[Early FAT reader]
        Mini --> BootVolume[BootDeviceVolume]
    end
    subgraph NativeStorage[Native storage]
        Disk[disk device] --> VM[VolMgr]
        VM --> Volume[Volume PDOs]
        Volume --> Select
        Fat[FAT filesystem registered by fs_fat] --> Probe[FAT serial probe]
        UUID[root=UUID] --> Probe
        Probe --> Select
    end
    BootVolume --> Early
```

`kernel_core_main` calls `HAL_PLATFORM_Init` and initializes the Object Manager
before device discovery. It uses `root=UUID` to select the early BIOS volume,
then calls `init_boot_device_volume` before loading Boot drivers. The same
UUID selects the native root after device discovery. The boot-start set includes `bus_pci`, `bus_isa`, `disk_ata`, `volmgr`, and
`fs_fat`. The HAL does not report a bus itself; the configuration hive selects
root bus drivers. When PCI is present, `bus_pci` enumerates PCI devices. When
no PCI bus is detected, the configured legacy ISA path can provide the root.
PnP processes reported devices asynchronously, and
`KE_PNP_WaitForQuiescence` drains the queue before `root_volume_selector` and
`KE_VFS_Mount` select and mount the real root. See [Storage](Storage.md) for
the two storage paths.

Before user mode starts, the kernel's x86 HAL writes diagnostics to COM1 at
115200 baud, 8N1. Kernel log messages continue to enter the log store after
firmware serial output stops. The kernel does not write logs to VGA memory.
After device discovery and display fallback, the kernel creates
`/System/init.elf` and continues desktop startup. Init then starts
`/System/serlog.elf` on `/Device/Serial0`. It copies new kernel-log records to
serial about once a second, so user-mode log lines also reach COM1. See
[Development](Development.md#serial-log-stream-serlog).

On x86, the syscall interrupt gate disables interrupts on entry. The entry
stub saves the user state and enables interrupts before dispatch, so blocking
syscalls can receive timer and device interrupts. It disables interrupts
again before restoring the user registers and segments; `iret` restores the
user interrupt state.

## Kernel and HAL interface

The x86 HAL is a separate project in `kernel-hal-x86-old/`. Its interface uses
kernel C++ types, and the HAL calls kernel services. It compiles with the
kernel API and KStd without other kernel sources. Ownership, initialization,
and compatibility requirements need more documentation. Independent runtime
compatibility remains **NOT_YET_VERIFIED**.

## Executive IPC and shared sections

The Executive provides events, shared sections, and named ports for process
communication. Events synchronize work; sections carry shared bulk data; ports
carry control messages. Named ports are under `\Ports`, and named shared
sections are under `\Sections`. Ports use an explicit connection request,
accept, or reject path. UnDOS has no port ACLs or user identities: a process
that can open a port name can request a connection, and the service decides
whether to accept it.

The Executive's `src/ipc/` implementation owns the event, section, port, and
handle-transfer syscalls. Its object-handle count is separate from the
`KObject` reference count. Kernel references, such as a directory or queued
message, do not count as process handles. When the last process handle closes,
the handle table calls `OnLastHandleClosed()` outside its mutex so the object
can remove its name and run down pending IPC work. See [IPC](IPC.md) for the
message contract and close behavior.

## User memory access

The kernel accesses user memory only through `KE_VMM_CopyFromUser`,
`KE_VMM_CopyToUser` and `KE_VMM_MapBorrowed`
(`kernel/API/include/kernel/virtual_memory.hpp`). One set of checks applies to
all of them:

- `detail::check_user_range` rejects a null pointer, a zero size, a range that
  wraps, and a range that is not below `as.limit`. An address space without a
  limit is rejected. A user address space has the limit `0xC0000000`, below
  the shared kernel half.
- `detail::check_user_page` checks one page with `as.lock` held and the source
  root active. If a VAD covers the page, the VAD must be `Ordinary` and have
  `USER` and `READ` (read) or `WRITE` (write). The page entry must be present
  and have `USER`, and also `WRITE` for a write.

A copy into the active address space checks and copies each page under the
shared lock. A copy into another address space, and every `MAP` field of a
generated syscall dispatcher, use `KE_VMM_MapBorrowed(addr, size, as,
UserAccess)`. In one shared-locked walk with the source root active, it checks
each page and pins its frame (`HAL_PMM_PinFrame`). Then it maps a kernel alias:
read-only for `Read`, writable for `Write`. The source must be a user address
space.

`KE_VMM_UnmapBorrowed` removes each alias entry, shoots down the TLB entry, and
then unpins the frame. If the user frees the page while the alias exists, the
PMM keeps the pinned frame and frees it at the last unpin. A pin needs the
lookup and the removal of a page to be serialized: `FreePages`, `FreeRegion`
and address-space teardown hold `as.lock` exclusively. The lock order is
`as.lock`, then the arena mutex, then the PMM spinlock.

Open limits:

- No demand paging and no copy-on-write: a page must be present when it is
  checked.
- A page that no VAD covers is judged by its page entry alone.
- x86_old does not set `CR0.WP`, so the kernel can write through a read-only
  alias. The software checks are the real protection. **NOT_YET_VERIFIED** on
  other CPU start paths.
- A frame that the PMM cannot pin (for example unmanaged device memory) makes
  the map fail with `INVALID_ADDRESS`.
- If an alias entry cannot be removed, the alias is quarantined and its frames
  stay pinned (a logged leak, not a reuse).
- `IN` data in a borrowed alias can change while a handler runs.
- Whether every other path that removes a present user page holds `as.lock`
  exclusively is **NOT_YET_VERIFIED**.

## Component dependency history

The component split identified dependencies among I/O, memory management,
Object Manager, PnP, and process services. The 2026-11-18 analysis reported no
include cycles or direct mutual pairs after the recorded untangling work, and
removing those cycles supports independent component boundaries. Its symbol-level
pass was not rerun, so a current complete dependency graph is
**NOT_YET_VERIFIED**. See the [subsystem reference](SUBSYSTEMS.md) for current
ownership.

## Stage responsibilities

| Component | Responsibility |
|---|---|
| GRUB | Provides boot services, filesystem access, and preloads the stage and kernel/HAL modules. |
| Multiboot2 Stage 1.5 | Validates modules and memory-map tags, links ELF images, builds `BootInfo` and paging state, and transfers to the kernel. |
| HAL | Initializes hardware-specific CPU, memory, interrupt, timer, and I/O support. |
| Kernel managers | Provide memory, objects, scheduling, resources, PnP, and VFS services. |
| Drivers | Discover devices, implement device I/O, and expose partition volumes or filesystem services. |
| ELoader | Loads a user executable and its shared objects before transferring control to the program. |

ELoader is linked at `0x08000000`. Native applications and shared libraries
use separate address ranges, as described in the [Application ABI](ApplicationABI.md).

## See also

- [System overview](Overview.md)
- [Storage and root mounts](Storage.md)
- [IPC and shared sections](IPC.md)
- [Plug and Play](PnP.md)
- [Process startup](ProcessStartup.md)
- [GRUB image configuration](../Image/grub.cfg.in)
- [Kernel entry and startup order](../kernel/Source/src/main.cpp)
- [Archived stage 1.5 sources](../kernel-hal-x86-old/boot/trampoline.cpp)
- [Legacy direct loader](../boot/GrubDirect/grub_adapter.c)
