# Application ABI

[Project overview](../README.md)

Repository commands in this reference run from the repository root.

## Application ABI v1

This is the application contract for the planned UnDOS SDK on macOS, Windows,
and Linux hosts. It is **not the kernel/HAL ABI**. The startup, loader, runtime
lifecycle, ABI identification, and capability queries are implemented in-tree.
The installable sysroot, external CMake package, Docker SDK, and compiler-driver
defaults are described in [the SDK guide](SDK.md). The initial standard
C library subset is described in [the C library reference](Libc.md).
This is not complete hosted ISO C/POSIX support.
When changing this ABI, keep this document, the loader, CRT, syscall IDL inputs,
and conformance probes consistent.

### CPU and C calling convention

Applications use little-endian i386 System V C conventions and ILP32:
`int`, `long`, and pointers are 32 bits, `long long` is 64 bits, and
`long double` uses the i386 12-byte storage representation. Use the i386
instruction baseline, not i686 instructions such as CMOV. At C function call
sites ESP is 16-byte aligned before CALL; the callee sees its return address
at ESP and arguments starting at ESP+4. EBX, ESI, EDI, EBP, and ESP are
callee-preserved, EAX/ECX/EDX are scratch, and the direction flag must be clear.
This does not imply Linux executable or syscall compatibility.

Floating-point operations use the x87 ABI, not a software-float calling
convention. `UD_SYS_QueryFpuV1` returns `FpuCapability_Unavailable`,
`FpuCapability_Native`, or `FpuCapability_Emulated`. Availability means usable,
per-thread managed support, not merely an installed coprocessor. On the x86
HAL, `Native` requires a CPUID-reported x87 unit on a 486-class or later CPU.
Machines without CPUID are currently unverified and report `Unavailable`.
The HAL preserves x87 state on each thread's kernel stack. It does not provide
an emulator or preserve MMX/SSE state. User x87 faults terminate the process;
kernel-mode faults are fatal. Do not execute floating-point code while
capability is unavailable.

### Executables, shared libraries, and ABI identification

The main application is an ELF32 little-endian `EM_386` `ET_EXEC`. Startup-loaded
shared libraries are `ET_DYN`, referenced by `DT_NEEDED`. ELoader performs eager
binding; no Linux interpreter or lazy-binding trampoline is used. `PT_INTERP`
and `PT_TLS` are rejected. TLS, `dlopen`/`dlclose`, exception unwinding, and a
complete C++ standard runtime are outside v1.

Every application and shared library must contain exactly one allocated
UnDOS ABI note covered by both a `PT_NOTE` and a `PT_LOAD` segment:

| ELF note field | Value |
|---|---|
| Name | `UnDOS` including its terminating NUL (`namesz = 6`, padded to 4 bytes) |
| Type | `1` |
| Descriptor | Two little-endian uint32 values: ABI version `1`, flags `0` |
| Descriptor size | `8` |

Missing, malformed, duplicate, or incompatible UnDOS notes reject before
application initialization. Unknown non-UnDOS notes are permitted.
All in-tree application/library images migrate together: **there is no legacy
binary allowlist**, because UnDOS has not shipped. ELoader itself is a kernel-
bootstrapped component, not a legacy application exemption; its private
kernel handoff is updated together with the CRT.

Dynamic objects use the System V hash table (`DT_HASH`) and ELF32 REL
relocations. Supported types are `R_386_NONE`, `R_386_32`, `R_386_PC32`,
`R_386_COPY`, `R_386_GLOB_DAT`, `R_386_JMP_SLOT`, and `R_386_RELATIVE`.
RELA relocation tables and unsupported relocation types reject.
RELR, symbol versioning, and indirect-function (IFUNC) symbols are unsupported
and reject rather than being interpreted as ordinary symbols.
Libraries are searched in the executable's directory, then `/System`;
dependency names cannot contain directory traversal. Dependency cycles reject.
Constructors run dependency-before-dependent, not merely reverse file
discovery order; finalization reverses initialization order.

Current loader limits are eight objects including the main executable,
32 direct dependencies per object, 16 program headers per object, and 4 MiB
of combined mapped image pages. Application mappings start at or above
`0x00010000`, below the `0xC0000000` kernel boundary, and cannot overlap ELoader
at `0x08000000` through its page-rounded linked end. Libraries occupy fixed
16 MiB virtual slots in the window starting at `0x10000000` (the first
dependency currently uses `0x11000000`). These are virtual ranges, not physical
RAM reservations. The initial stack allocation remains 16 KiB, including
startup data; no automatic growth, ASLR, or stack-guard guarantee is made.
**Image pages currently map user read/write/execute**; ELF segment flags
validate entry/callback addresses but do not yet establish W^X protections.
i386 also does not provide an NX bit.

### Versioned process entry and arguments

The SDK-owned `_start` receives ESP aligned to 16 bytes, a zero reserved word
at ESP, and a pointer to `UnDOSStartupInfoV1` at ESP+4. There is no return
address to a caller and no Linux auxiliary vector. `_start` clears DF and
calls the CRT; normal applications implement `main(int argc, char **argv)`.
Other entry registers are unspecified.

`undos-abi/include/undos/abi.h` defines the public 48-byte
structure. Every field is a fixed-width uint32; address fields are process
virtual addresses, not host-sized pointers:

| Offset | Field | Contract |
|---|---|---|
| 0 | `size` | Exactly 48 for v1 |
| 4 | `version` | `1` |
| 8 | `argc` | Argument count, including argv[0] |
| 12 | `argv` | Address of argc+1 pointers, ending in NULL |
| 16 | `envp` | Address of an empty, NULL-terminated environment |
| 20 | `initialize_shared` | Loader callback, invoked once by the CRT |
| 24 | `finalize_shared` | Loader callback for normal-exit library cleanup |
| 28 | `flags` | Zero |
| 32 | `launch_handle_count` | Number of transferred handles, at most 16 |
| 36 | `launch_handles` | Address of ordered child-local handles, or zero |
| 40 | `reserved[2]` | All zero |

Callbacks take no arguments and use the same C calling convention. The
startup-event handle is private loader bookkeeping, cleared from the entry
frame before application entry, and is not part of this public structure.
Startup strings and pointer arrays remain valid for the process lifetime.
The environment is exposed as `environ` but contains no inherited variables;
working-directory and relative-path API guarantees are deferred.

`argv[0]` preserves the executable path verbatim. Paths are nonempty and at
most 255 bytes; the command argument string is at most 1023 bytes. At most
32 arguments, including argv[0], are accepted. ASCII whitespace separates
arguments except inside double quotes; quotes are removed and adjacent quoted
and unquoted fragments concatenate. `""` is an empty argument. Backslashes
are literal: there is no escaping or shell expansion. Unmatched quotes,
embedded NULs, and overflow reject rather than truncate.

### File management extensions

`SeekV1` (225) and `TellV1` (226) operate on a regular VFS file handle in
the current process with read or write access. They reject directories and
device/TTY streams. `SeekV1` accepts a signed 64-bit offset from the start,
current cursor, or end; positions are unsigned 64-bit values. Negative
results, invalid origins, and arithmetic overflow fail without moving the
cursor. A position beyond EOF is allowed, but does not extend the file or
relax the filesystem's write restrictions. Cursor changes are serialized with
VFS reads and writes. Duplicated handles to the same open object share its
cursor; separately opened handles have independent cursors.

The normal syscall status reports the failure. There is no separate
file-position detail result. Position is valid only on success. `SEEK_END`
uses the size cached in that open VFS node; concurrent ordinary writes through
a separate open handle are not guaranteed to be visible.

`SetEndOfFileByHandleV1` (228) sets the absolute end boundary of a writable
regular VFS file. The 64-bit value is zero-based and names the first byte
outside the file, immediately after the last valid byte. It does not move any
cursor. If the new end is below a cursor, that cursor remains beyond EOF.
Extension reserves readable storage in the file; truncation removes access to
bytes beyond the new boundary. FAT has no sparse-file form, so extension
allocates and zeroes the required clusters. FAT file sizes are limited to
`UINT32_MAX`.

A file-size failure can leave FAT mutation state uncertain. The syscall
reports failure, and the implementation disables later mutation when it cannot
establish a safe writable state. VFS does propagate a size commit that occurred
before a cleanup failure to the other open nodes for the same file.

VFS paths have a maximum of 255 bytes, excluding the terminating NUL.
Mount points have a separate 63-byte limit from kernel object names.
For filesystem output, `OpenV1` accepts `Write | Create | Exclusive` to
create a new regular file without replacement. Missing parent directories
are not created. FAT12/16/32 support sequential writes to newly created files. Append and
arbitrary-offset overwrite remain unsupported. `OpenV1`'s `Append` and
`Truncate` flags remain unsupported; use `SetEndOfFileByHandleV1` to resize an
already open writable file. Sync before close
when the application requires a flush; a successful sync does not guarantee
crash durability. See [Kermit receive](Kermit.md).

`ReadDirectoryV1` (227) enumerates short-name directory entries through a readable
VFS directory handle. Its output name uses query-length-then-fill, including the
terminating NUL. `GetFileInformationV1` (229) returns the byte size, FAT
attribute bits and FAT creation, last-access and last-write times for an open
file or directory. Both report times as packed DOS stamps,
`(date << 16) | time`, with 0 for unknown. `QueryMountV1`
(237) enumerates public mount points by index, skipping internal `//` mounts,
and returns paths that can be opened with `Read | Mount`.
`GetVolumeInformationV1` (238) accepts that handle and reports the mount path,
label, file-system name, serial number, name limit and read-only/case-preserving
flags. `SyncV1` on a mount handle syncs the whole filesystem. A handle remains
bound to its original mount: removal or unmount makes subsequent information
and sync calls return `MEDIA_CHANGED`, even if a new volume uses the same path.
These operations verify the medium through the device's media-information
hook; they return `UNSUPPORTED` if the device cannot perform that check.
Mount handles do not prevent unmount. File handles still require write access
for `SyncV1`; mount handles require read access.

`OpenV1` with `Write | CreateDirectory` exclusively creates a directory.
Add `Read`, `SetBasicInformation`, `Rename` and `Delete` to use those
operations on the returned handle. The parent must exist. `Append` and
`Truncate` are unsupported. A failure after publication can leave the
directory present; device failures can also leave its state uncertain.

Syscall slots 230, 233, 236 and 240 are unused. `MoveFileV1` (231) and
`DeleteFileByHandleV1` (232) provide file-management operations.
Deletion requires a handle with `Delete` access and unlinks the entry immediately.
After deletion, the handle and its duplicates cannot perform I/O and must be
closed. Other open handles for the entry or its descendants block deletion.
Device errors can leave the outcome uncertain and invalidate the handle.
Deletion supports only empty directories. Paths are absolute and at most 255
bytes. Cross-volume and recursive operations are unsupported. Open source
entries and open directory handles can block mutations. File copying is done
in user space with open, read, write, sync and close; it can cross mounts when
both filesystems support the necessary operations.

`MoveFileV1` (231) takes a source handle, destination-directory handle,
new single-component name and flags. Both handles need `Rename` access.
Moves across mounts return `UNSUPPORTED`. A conflicting open entry returns
`RESOURCE_CONFLICT`. `ReplaceExisting` is a driver request; FAT returns
`UNSUPPORTED` for replacement of a different entry. `SetBasicFileInformationByHandleV1`
(241) uses a `SetBasicInformation` handle and an explicit field mask to
change attributes or creation, access and write timestamps in 100 ns units
since 1601-01-01. Zero clears a timestamp. These
rights are independent of data read and write.
VFS permission hooks are not implemented; this is not a complete access or
share-mode model. Future namespace permission checks must also check source
and destination-parent rights without bypassing the handle right.

The operation keeps the source handle open and does not flush it. Sync before
rename when needed and inspect close separately. An I/O error can leave the
outcome unknown. FAT12/16/32 have no journal: successful rename and flush do
not promise crash atomicity or durability.

**Unverified design:** The following `undos_save_file` workflow is not present
in the current CRT. It is not a description of a shipped interface.
Save policy remains in user space. The proposed helper requires an
absolute final path, creates a sibling temporary file with exclusive creation,
calls application writer and validator callbacks, reads back the complete
output, flushes and syncs the file, and keeps its rename-capable handle open
through promotion. Callers may request direct `ReplaceExisting` or a backup
and no-replace promotion. `AlreadyExists` never permits deleting the
destination; recovery uses no-replace and reports retained temporary/backup
paths and separate close, restore and cleanup errors. Relative paths must be
resolved by the caller against an explicit absolute base. This sequence is not
a transaction and does not improve FAT crash consistency; see
[Storage](Storage.md#user-space-safe-save-workflow) and
[Libc](Libc.md#formatting-streams-and-errors).

The exact field and failure contracts are in `undos-abi/IDL/iosyscall.txt`; application
behavior and filesystem limits are described in
[File Manager](../userspace-apps/FileManager/README.md).

### Runtime initialization, exit, and standard streams

The CRT validates startup size/version/reserved fields, caches standard
handles, exposes the empty environment, runs executable preinitializers,
invokes shared-library initializers, runs executable constructors, then calls
`main`. Static executable arrays are owned by the CRT; the loader owns
shared-library `DT_INIT`/`DT_INIT_ARRAY` and `DT_FINI_ARRAY`/`DT_FINI`.
Linker scripts retain initialization/finalization arrays and accommodate
the cross-compiler's `.ctors`/`.dtors` sections.

Returning from main calls `crt_exit` (`exit` is also supplied). Normal exit
runs registered `atexit`/`__cxa_atexit` callbacks in reverse registration
order, executable finalizers in reverse array order, then library finalizers
in reverse dependency order. `__cxa_finalize` prevents repeated callbacks and
supports DSO-specific selection. Registration is bounded to 128 pending
callbacks and returns failure when full; threading/TLS runtime guarantees
are not implied. Streams start unbuffered but can use output buffering; normal
exit flushes pending output. `_Exit`/`crt_immediate_exit` and the Exit syscall
bypass cleanup. Reentrant normal exit takes the immediate path.

Zero means success. All 32 exit-status bits are preserved through
`UD_SYS_WaitProcessV1`; there is no implicit POSIX low-eight-bit truncation.
Loader failure exits with status 255 and is reported as process-creation
failure when it occurs before the readiness handshake. Readiness covers
mapping, relocation, dependency ordering, and loader lifecycle validation,
not completion of constructors or main.

Object-manager APIs use `HANDLE`, a C-compatible typedef of `uint32_t`, for
process, event, I/O and TTY handles. It is an opaque process-local token, not a
pointer; zero remains a valid handle. This naming does not change syscall wire
layouts or make integers and handles distinct compiler types. Graphics, window
and font-resource identifiers remain separate APIs.

**Never assume that handles 0/1/2 are standard streams.** The CRT interprets
the first three launch-list entries as stdin, stdout, and stderr and exposes
them through `crt_get_std_handle`. Missing entries remain unavailable. The
kernel does not assign default streams or track their roles.

`CreateProcessV1` (200) transfers an explicit list of up to 16 caller-local
handles, preserving their access rights in independently allocated child
handles. With an empty list, inheritable handles can still be copied without
assigning stream roles. Terminal starts `/System/sh.elf` with a blocking TTY
reader and its sink as the first three entries. The shell passes these streams
to programs started with `run`. Closing a cached standard handle
does not update the CRT cache. CRT output functions return `-1` on missing
streams, write failures, or formatting overflow; explicit diagnostic output
can use the debug syscall. TTY input waits for committed input or EOF.

`TTY AttachDeviceV1` (254) creates a fresh virtual TTY and attaches it to a
caller-opened read/write device stream. It returns source and sink endpoints;
the source endpoint owns attachment lifetime and must remain open while the
terminal is active. `agetty.elf` uses this contract to connect `/Device/Serial0`
to a TTY, closes the raw device handle, creates a blocking sink reader for
standard input, and launches a shell with the sink as standard output and
standard error. `agetty.elf` remains in the image, but init does not start it;
init starts `serlog.elf`, which writes the kernel log to `/Device/Serial0`
without a TTY.

`TTY SetConfigV1` (251) and `TTY GetConfigV1` (252) expose termios-style input,
output, control and local flags, equal input/output speeds, control characters,
read minimum/timeout values, and window dimensions. Set supports `Now`, `Drain`,
and `Flush`; flushing clears pending input/output and partial canonical edits.
An attached serial device receives the selected baud, data bits, parity and
stop bits. The SDK's `termios.h` supplies `tcgetattr`, `tcsetattr`, speed
helpers, `cfmakeraw`, `isatty`, `tcdrain`, and `tcflush`.
`krecv.elf` uses the inherited TTY reader in raw timed-read mode for Kermit
file transfers, then restores the saved terminal configuration.

### Graphics and text rendering

The application graphics ABI exposes the GDI-style drawing and font-object
contracts used by the SDK. USER owns windows and paint lifecycle operations;
GFX owns device contexts, drawing, surfaces, and display coordination. The
implementation path, clipping and DC lifecycle, font realization behavior, and
current display limits are documented in [Graphics](Graphics.md). This ABI
does not imply full Windows GDI or Windows binary compatibility.

### ABI conformance workflow

Build the image with `python3 Tools/build.py image --docker`. Then run the
hosted `[application-abi]`, `[process-startup]`, and `[standard-handles]` tests.
The real startup assembly has an additional bounded opcode/alignment check:

```sh
python3 Tests/Hosted/tests/process_startup_trampoline_test.py --build-dir build/abi-trampoline
python3 Tools/progman-smoke.py --output build/abi-smoke --scenario abi
```

The smoke test uses the bounded `run-qemu.sh` wrapper and launches
`init --abi-test` through Program Manager. Its child checks quoted/empty arguments, initialized data
and BSS, empty environment, standard-handle queries, FPU capability reporting,
cross-library symbol resolution, dependency initialization, C++ destruction,
atexit, reverse finalization, immediate exit without cleanup, full-width exit
codes, and rejection of an unmarked executable. On supported CPUs, it also
checks x87 register and control-word isolation between threads. From a serial
shell, `run /System/abitest.elf --fpu-probe` checks the reported capability and
state isolation. `run /System/abitest.elf --fpu-fault` checks that an x87 fault
terminates the probe without terminating the shell.
The dependency fixture deliberately places a dependent
after its dependency in discovery order, so reverse-discovery initialization
would fail. Run emulator scenarios sequentially because they share the disk.
