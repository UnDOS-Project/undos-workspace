# UnDOS

UnDOS is a lightweight, modular operating system for Intel 386, 486, and
Pentium processors. It is written primarily in modern C++, with a focus on
simplicity, efficiency, and a familiar graphical environment inspired by
early Windows.

The project combines a Unix-style single root with an NT-inspired kernel. The
goal is a new system that still feels familiar to application and driver
authors. I am interested in retro hardware because it is constrained,
understandable, and useful for learning, even though a 386 with 8 MiB is not
intended to be a good daily machine. I would like a Pentium 4 to support more
work.

Clear boundaries should make the system maintainable over five or ten years.
Ordinary application developers should not need linker scripts or many
overrides, and implementation details should stay behind the interfaces that
own them.

The kernel and hardware abstraction layer (HAL) are separate components.
Native applications use ELF binaries and an UnDOS SDK with CMake integration,
compiler drivers, and an initial C library subset. Program Manager and a
windowed terminal provide the graphical desktop.

UnDOS is under active development. It does not provide complete ISO C/POSIX,
hosted C++, or Windows binary compatibility.

## Goals

- Build a modern, modular operating system for retro x86 hardware, from the
  386 onward.
- Keep the kernel platform-independent, with hardware-specific operations
  behind the HAL. Future architecture goals include ARM32, PPC, VAX, and MIPS.
- Make application development straightforward from macOS, Windows, and Linux,
  without requiring applications to supply startup code or linker scripts.
- Deliver a lightweight graphical environment with predictable keyboard and
  mouse interaction.
- Support classic DOS-era software through future compatibility layers; 
  16 bit DOS applications can run in v86 mode on an x86 compatible machine and
  32 bit DOS applications can run if UnDOS understands the extendender used and
  is able to extract the 32bit executable.
  

## Documentation

| Topic | Documentation |
|---|---|
| Build, run, and develop | [Build commands, repository layout, CLion/Docker setup, and bounded GUI workflow](Docs/Development.md) |
| System overview | [System overview](Docs/Overview.md) |
| Architecture | [Current GRUB direct boot, kernel/HAL boundaries, and startup order](Docs/Architecture.md) |
| Storage | [Storage and root mounts](Docs/Storage.md) |
| Serial file transfer | [Kermit receive through the shell connection](Docs/Kermit.md) |
| Plug and Play | [Device discovery and driver binding](Docs/PnP.md) |
| Process startup | [From process creation to `main()`](Docs/ProcessStartup.md) |
| Kernel drivers | [Write a kernel driver](Docs/WritingADriver.md) |
| Desktop | [Program Manager, terminal, display configuration, and font infrastructure](Docs/Desktop.md) |
| Graphics | [GDI-style USER, GFX, device contexts, painting, fonts, and display paths](Docs/Graphics.md) |
| Audio | [User-mode audio engine (`AUDIOEN.ELF`), `UnDOS::Audio`, and SB16 driver](Docs/Audio.md) |
| IPC | [Events, shared sections, named ports, and handle transfer](Docs/IPC.md) |
| Window manager split | [Proposed user-mode WM vs. kernel GFX split (design only)](Docs/WindowManagerSplit.md) |
| Application development | [SDK, Docker image, CMake package, and compiler drivers](Docs/SDK.md) |
| Application contract | [Application ABI v1](Docs/ApplicationABI.md) |
| C library | [Supported functions, limits, streams, and lifecycle](Docs/Libc.md) |
| Kernel subsystems | [Subsystem overview](Docs/SUBSYSTEMS.md) and [loadable subsystem design](Docs/DYNAMIC_SUBSYSTEM.md) |
| System calls | [Syscall IDL and generation](Docs/SYSCALLS_IDL.md) |
| Contribution constraints | [Development rules](Docs/Development.md#code-generation-invariant-rules), [application ABI](Docs/ApplicationABI.md), and [SDK contracts](Docs/SDK.md) |
