# Process startup

[Project overview](../README.md)

`CreateProcessV1` (syscall 200) creates a process and waits for ELoader to
finish mapping and relocating the program. It does not wait for constructors,
`main()`, or process exit.

## Create a process

`handle_CreateProcess_V1` transfers the explicitly requested generic handles
and passes the request to `KE_USER_CreateProcessWithHandles`. The
kernel's `create_process` routine creates a process address space, maps ELoader at its
linked address `0x08000000`, builds a startup stack, and creates the process's
ring-3 main thread at ELoader's entry point. The kernel starts ELoader first;
ELoader then loads the requested application into that process.

## Load the program

`loader_main` opens the executable through VFS, validates and maps its ELF
image, then discovers and loads transitive `DT_NEEDED` shared libraries. It
applies standard relocations to the loaded images, then COPY relocations to the main
executable. After validating startup metadata, ELoader signals the creator's
readiness event and transfers control to the executable entry. A loader failure
exits before readiness, so process creation reports failure instead of
returning a successful handle to an uninitialized child.

```mermaid
sequenceDiagram
    participant Caller
    participant Syscall as CreateProcessV1
    participant Kernel as Kernel process setup
    participant AS as Address space
    participant EL as ELoader at 0x08000000
    participant Images as Executable and shared libraries
    participant CRT as CRT _start
    participant Main as main()
    Caller->>Syscall: path, arguments, flags, launch handles
    Syscall->>Kernel: validate and reserve process handle
    Kernel->>AS: create address space
    Kernel->>EL: map loader and startup stack
    Kernel->>EL: create ring-3 main thread at loader entry
    EL->>Images: map executable and dependencies
    EL->>Images: apply relocations
    EL->>Syscall: signal loader readiness event
    Syscall-->>Caller: return process handle
    EL->>CRT: jump to executable entry
    CRT->>Main: initialize runtime, call main(argc, argv)
```

## Reach main

The application's `_start` trampoline calls `crt_start` in `userspace-base/CRT/process.cpp`.
The CRT validates the startup block, runs preinitializers, initializes shared
libraries, runs executable constructors, and calls `main(argc, argv)`. Returning
from `main` starts the CRT's normal exit path.

On process exit, the last thread releases the process address space. If that
address space is active, the kernel switches the thread to the kernel
translation root before it frees the process root. Interrupts stay disabled
through this switch and root destruction, so the scheduler cannot resume the
thread with a freed root.

The longer-term loader direction is one loader per executable environment.
DOS/16, DOS/32 with common-extender detection and 32-bit code extraction, and
possibly Win32 remain plans. They are not current process-startup paths.

## See also

- [CreateProcess syscall contract](../undos-abi/IDL/syscalls.txt)
- [Kernel process setup](../kernel/Components/Executive/src/user_process.cpp)
- [ELoader](../kernel/ELoader/loader.cpp)
- [ELoader link address](../kernel/ELoader/linker.ld)
- [CRT entry](../userspace-base/CRT/start.S)
- [CRT lifecycle](../userspace-base/CRT/process.cpp)
- [Application ABI](ApplicationABI.md)
