# UnDOS Subsystems Overview

Here is a comprehensive overview of the core subsystems in the UnDOS project. This guide is designed to help new contributors and automated agents understand the architecture, internal mechanics, and primary APIs of each system.

---

## Object Manager

### Design rationale

The owner's rationale is to centralize identity, naming, lookup, and
reference-counted lifetime. This prevents each subsystem from reinventing
those services and supports clear ownership boundaries. The rationale is not
a claim of Windows NT compatibility.

### Current behavior

`KObject` is the base for the object types implemented by the kernel, and
`KObjectPtr<T>` retains and releases object references. The Object Manager
provides the root and standard directories, inserts objects, and resolves
namespace paths. The current source does not establish that every resource
shares one object type or that a particular tree representation is part of the
public contract; do not infer those guarantees.

**Primary implementation:** `kernel/Components/Executive/src/object_manager.cpp`
and its adjacent private interface.
- `KE_OB_InsertObject(parent, child)`: Inserts a child object into a directory object.
- `KE_OB_LookupObject(path)`: Resolves an absolute path (e.g., `\Device\Keyboard`) into its corresponding `KObjectPtr<KObject>`.
- `KE_OB_LookupObjectOfType<T>(path)`: Type-safe lookup that casts the result and returns `nullptr` if the type doesn't match.
- `KE_OB_GetRootDirectory()`, `KE_OB_GetDeviceDirectory()`, etc.: Global getters for standard system directories.

---

### VMM (Virtual Memory Manager)
The VMM subsystem handles platform-agnostic virtual address space allocation and tracking, along with the kernel heap.

**How it Works:**
- **Address Spaces:** Represented by the `AddressSpace` class (`kernel/API/include/kernel/virtual_memory.hpp`). Holds the architecture-specific translation root (e.g., `CR3`).
- **VADs (Virtual Address Descriptors):** Track reserved virtual memory regions. They act as nodes in an intrusive AVL tree (`VadTree`).
- **SLAB Allocator:** A high-performance SLAB allocator backs the kernel heap, providing fixed-size blocks (16 bytes up to 2048 bytes). It automatically backs the standard C++ `new` and `delete` operators for the kernel.
- **HAL Delegation:** The VMM manages virtual ranges, but delegates physical frame allocation and page table manipulation to the HAL.

**Primary API (`kernel/API/include/kernel/virtual_memory.hpp`):**
- `KE_VMM_AllocateRegion(as, size, flags)`: Reserves a contiguous virtual address region within a given `AddressSpace`.
- `KE_VMM_AllocateUserData(as, size)` / `KE_VMM_AllocateUserProcess(...)`: High-level routines that allocate physical frames, reserve a virtual region, and map the frames with appropriate protections.
- `KE_VMM_MapPhysical(as, virt, phys, flags)`: Directly maps a specific virtual address to a physical address. The caller can run under any translation root: if `as` is not the active address space, the call switches to `as.translation_root` with interrupts off, maps the page, and switches back. An address space without a root returns `InvalidState`.
- `KE_Malloc(size)` / `KE_Free(ptr)`: Dynamically allocates/frees memory from the kernel's SLAB caches.

**Translation root rule for kernel threads:** a thread with `translation_root = 0` (kernel threads, the idle thread and the bootstrap thread) runs under the kernel root. The scheduler loads the kernel root (`KE_VMM_GetKernelAddressSpace().translation_root`) on each switch to such a thread, and halts with a panic if that root is not set. It does not reload CR3 when the next thread's root is already active. VMM functions that target another address space still switch to it themselves, with interrupts off, and must not block while switched, as `KE_VMM_MapPhysical` and the internal allocation and fixed-mapping paths in `vmm.cpp` do.

---

### Scheduler and Threads
The Scheduler implements a platform-agnostic, priority-based, round-robin multitasking system.

**How it Works:**
- **`KThreadObject`:** Threads are represented as kernel objects (`KObject`). They store the execution state (`Ready`, `Running`, `Blocked`, `Terminated`), priority, remaining quantum, and stack boundaries.
- **Ready Queue:** An intrusive queue prioritizing higher priority values while maintaining FIFO order within the same priority level.
- **Preemption:** Driven by timer interrupts (`sched::tick()`). When a thread's time quantum exhausts, `schedule_next()` swaps context.
- **Context Switching:** CPU-specific saving and restoring of registers is deferred to the HAL (`HAL_CPU_SwitchContext`). The scheduler keeps the outgoing thread alive until its state is saved and the incoming thread runs on its own stack. The x86 HAL also preserves x87 state in its private stack frame when supported. Before the switch, the scheduler loads the incoming thread's translation root; root 0 resolves to the kernel root (see the VMM section).

**Primary API (`kernel/API/include/kernel/scheduler.hpp`):**
- `KE_SCHED_CreateThread(entry, arg, priority)`: Allocates a new thread, creates its stack, and places it into the ready queue.
- `KE_SCHED_Yield()`: Voluntarily yields the CPU.
- `KE_SCHED_Block()` / `KE_SCHED_Unblock(thread)`: Transitions threads in and out of the `Blocked` state.
- `KE_SCHED_GetCurrentThread()`: Retrieves the `KThreadObject` pointer to the executing thread.

---

### Plug and Play (PnP) and Drivers
The PnP and Driver subsystems are responsible for loading driver executables, discovering hardware dynamically, and managing device lifecycles.

**How it Works:**
- **Driver Loader:** Dynamically loads ELF binaries (`KE_DRIVER_Load`). It parses headers, allocates executable memory, maps segments, applies relocations against the kernel symbol table, executes the driver entry point, and registers it.
- **Device Objects:** Hardware is modeled via `KDevice` nodes. Physical Device Objects (PDOs) represent raw hardware detected by a bus, while Functional Device Objects (FDOs) are created by a driver to actually control the device.
- **PnP Manager:** Coordinates the matching of drivers to hardware. When a bus enumerates a new PDO, the manager queries its Hardware ID, finds a matching driver, calls `driver->AddDevice(pdo)` to attach an FDO, assigns resources, and calls `StartDevice()`.

**Primary API (`kernel/API/include/kernel/pnp.hpp` and the driver object
interfaces):**
- `KE_DRIVER_Load(path)`: Loads, relocates, and starts a driver module.
- `KE_PNP_ReportNewDevice(parent, pdo)`: Reports a discovered device to the PnP manager.
- `KE_PNP_EnumerateBus(busDevice)`: Triggers enumeration of a bus controller by calling its driver's `EnumerateDevices` callback.
- `KE_PNP_RegisterDeviceInterest(type, driver)`: Registers a driver as an upper filter for specific device classes (e.g., Disk).

---

### VFS (Virtual File System)
The VFS abstracts file system operations and natively integrates with the Object Manager namespace.

**How it Works:**
- **Mount Points:** Represented as `KVolumeMountObject`s residing under the `\VFS` directory.
- **Lookup & Delegation:** When a file is requested, the VFS finds the longest matching volume mount via the Object Manager, extracts the localized path, creates a `KFileObject`, and delegates the actual handle creation (`CreateHandle`) to the file system driver. This allows file systems to populate driver-specific contexts (`driverExtension`) transparently.

**Primary API (`kernel/API/include/kernel/vfs.hpp`):**
- `KE_VFS_RegisterFilesystemDriver(driver, name)` / `KE_VFS_UnregisterFilesystemDriver(filesystem)`: Registers/unregisters volume mapping drivers.
- `KE_VFS_OpenFile(path, mode)`: Resolves the object manager path to an active mount point, creates a `KFileObject`, and binds a driver handle.
- `KE_VFS_ReadFile(file, buffer)` / `KE_VFS_WriteFile(file, buffer)`: Reads/writes bytes to a `kstd::span<uint8_t>` buffer sequentially.
- `KE_VFS_SeekFile(file, absolute_offset)`: Modifies the internal read/write cursor.
- `KE_VFS_CloseFile(file)`: Finalizes the handle and drops references.

---

### HAL (Hardware Abstraction Layer)
The HAL subsystem serves as the boundary interface between the platform-agnostic UnDOS kernel core and the underlying hardware architecture.

**How it Works:**
- **Isolation:** By delegating all CPU, platform, and memory-specific implementations to the HAL, the core kernel remains highly portable.
- **C-Style ABI:** Exposes a clean C-style ABI grouped by domain (`PLATFORM`, `CPU`, `IO`, `PMM`, `VMM`).
- **x86 Legacy Targeting:** The current `hal_x86_old` image targets 32-bit legacy x86 architectures without PAE, SMP, or ACPI.

**Primary API (`kernel/API/include/kernel/hal_interface.hpp`):**
- **Platform/CPU:** `HAL_PLATFORM_Init()`, `HAL_CPU_InitThreadContext()`, `HAL_CPU_SwitchContext()`, `HAL_CPU_EnableInterrupts()`.
- **I/O:** `HAL_IO_Out8/16/32()`, `HAL_IO_In8/16/32()`.
- **Physical Memory (PMM):** `HAL_PMM_AllocateFrames()`, `HAL_PMM_FreeFrames()`.
- **Virtual Memory (VMM):** `HAL_VMM_MapPage()`, `HAL_VMM_SwitchAddressSpace()`.

---

### libkcpp (Kernel C++ Standard Library)
`libkcpp` is a custom, freestanding C++ standard library implementation designed specifically for the UnDOS kernel environment.

**How it Works:**
- **No OS Dependencies:** Provides modern C++ core language features without relying on exceptions, RTTI, standard file I/O, or default OS heap allocators.
- **CMake Interface:** Structured as a CMake `INTERFACE` library, primarily utilizing headers and templates.
- **`kstd` Namespace:** Facilities are scoped under `kstd` instead of `std` to strictly separate them from standard hosted environments.

**Features & Primary API (`kernel/KStd/`, kernel space only):**
- **Memory:** `kstd::unique_ptr`, `kstd::allocator_traits`.
- **Data Views & Utilities:** `kstd::span`, `kstd::string_view`, `kstd::optional`, `kstd::expected`, `kstd::tuple`, `kstd::array`.
- **Kernel Strings:** Custom strings like `kstd::static_string` and `kstd::buffer_string` avoid dynamic heap allocations typically found in `std::string`.
- **Concepts & Type Traits:** `<concepts.hpp>` and `<type_traits.hpp>` support modern template metaprogramming.
- **Chrono:** Time utilities like `kstd::chrono::duration`.
