# Initial standard C library

[Project overview](../README.md)

For installation and compiler setup, see the [SDK guide](SDK.md).
Repository test commands run from the repository root.

## Initial standard C library (Phase 4)

The SDK extends the existing CRT rather than importing a separate libc. This
keeps one allocator, stream state and exit lifecycle per process, with no new
third-party dependency or additional upstream license/distribution obligations.
The SDK installs the public C headers. Do not add the libc header directory to
kernel or hosted-test include paths.
The libc implementation, allocator and memory/string primitives are C sources
compiled by the C compiler, including the legacy `crt_*` stdio helpers.
Core library code uses C11; syscall-facing code uses GNU C23 to consume the
existing generated syscall declarations and inline
assembly. Its private backend interface has C linkage, including when used by
the existing C++ CRT lifecycle/constructor support.
New code remains part of the repository under its existing project terms;
this is not a vendored or separately licensed libc port.

An ordinary hello-world source now builds through either the driver or the
CMake package, with no extra link flags:

```c
#include <stdio.h>

int main(void) {
    return puts("Hello from UnDOS!") == EOF ? 1 : 0;
}
```

```sh
i686-undos-gcc hello.c -o hello.elf
```

### Supported-function matrix

| Header | Initial implementation |
|---|---|
| `math.h` | `fabs`, `fabsf`, `sqrt`, `sqrtf`, `floor`, `ceil`, `trunc`, `round`, `fmod` |
| `stdio.h` | `FILE`, `stdin`, `stdout`, `stderr`, `EOF`; `fopen` (`r`, `w`, `a`, update modes, optional `b`), `fclose`; `fread`, `fwrite`, `fgetc`/`getc`/`getchar`, one-byte `ungetc`, `fgets`, `fputc`/`putc`/`putchar`, `fputs`, `puts`; `fseek`, `ftell`; `feof`, `ferror`, `clearerr`; `fflush`, `setvbuf`, `setbuf`; `printf`, `fprintf`, `vprintf`, `vfprintf`, `snprintf`, `vsnprintf`, `perror` |
| `stdlib.h` | `malloc`, `calloc`, `realloc`, `free`; `abs`, `labs`, `llabs`; `atoi`, `atol`, `strtol`, `strtoul`; `atexit`, `exit`, `_Exit`; `EXIT_SUCCESS`, `EXIT_FAILURE`; limited `abort`, `getenv`, `system` as described below |
| `string.h` | `memcpy`, `memmove`, `memset`, `memcmp`, `memchr`; `strlen`, `strcmp`, `strncmp`, `strcpy`, `strncpy`, `strcat`, `strncat`, `strchr`, `strrchr`, `strstr`, `strspn`, `strcspn`, `strpbrk`, `strtok`, `strerror`, `strdup` |
| `ctype.h` | `isdigit`, `isprint`, `isspace`, `tolower`, `toupper` in the C locale |
| `strings.h` | `strcasecmp`, `strncasecmp` |
| `dirent.h` | `DIR`, `struct dirent`, `opendir`, `readdir`, `closedir` |
| `sys/stat.h`, `stdio.h` | Narrow `stat`/`mkdir`; `remove`/`rename` |
| `termios.h` | `tcgetattr`, `tcsetattr`, `cfgetispeed`, `cfgetospeed`, `cfsetispeed`, `cfsetospeed`, `cfmakeraw`, `isatty`, `tcdrain`, `tcflush` |
| `errno.h` | Process-global `errno`; `EIO`, `EBADF`, `ENOMEM`, `ENOENT`, `EACCES`, `EFAULT`, `EEXIST`, `EBUSY`, `EXDEV`, `EINVAL`, `EMFILE`, `ENOTDIR`, `EISDIR`, `ENOTEMPTY`, `ENOTTY`, `ERANGE`, `ENAMETOOLONG`, `ENOSYS`, `EOVERFLOW` |
| `stdint.h`, `stddef.h`, `stdarg.h`, `limits.h` | Reused from the selected cross-GCC's freestanding builtin headers; the probe checks i386 ILP32, fixed-width integers, 8-bit bytes, and size limits |

Keep this matrix aligned with the implemented and tested function set. This
table is an explicit subset, **not full ISO C or POSIX conformance**.
Unlisted facilities such as `scanf`, `sprintf`, floating conversions,
trigonometric/transcendental functions, locale/wide-character I/O, signals,
time, threads/TLS, and hosted C++ libraries are not supplied. `abort`
terminates unsuccessfully without cleanup, but has
no SIGABRT delivery. ABI v1's environment is empty: valid `getenv` queries
return null. `system(NULL)` reports no command processor; non-null commands
fail with `ENOSYS`.

### Software math subset

The math algorithms use integer bit manipulation and integer square-root
logic, but the SDK uses the x87 calling convention. Do not call these public
functions while the kernel reports floating-point support as unavailable.
`fabs`/`fabsf`, the rounding
functions, and finite `fmod` results are exact. `sqrt`/`sqrtf` return the
correctly rounded binary result (round-to-nearest, ties-to-even), with an
error no greater than 0.5 ulp from the exact square root.

Signed zero is preserved by `fabs`, `sqrt`, `floor`, `ceil`, `trunc`, `round`,
and `fmod`; `round` rounds halfway cases away from zero. `floor`, `ceil`,
`trunc`, and `round` return infinities unchanged and quiet NaNs while retaining
their payload and sign. `fabs` clears only the sign bit, including for NaNs.
`sqrt` preserves either signed zero, returns positive infinity unchanged,
quiets NaNs, and returns a quiet NaN with `errno = EDOM` for negative
nonzero inputs (including negative infinity). `fmod` propagates a quieted NaN,
returns finite `x` unchanged when `y` is infinite, and gives a result with
`x`'s sign and magnitude less than `|y|`. Infinite `x` or zero `y` is a
domain error: it returns a quiet NaN and sets `errno = EDOM`. No function in
this subset reports `ERANGE`; operations preserve subnormal inputs/results.
The implementation does not expose IEEE exception flags.

The character functions and case-insensitive comparisons use ASCII C-locale
rules only. As in C, character function inputs must be `EOF` or representable
as `unsigned char`. The character classification functions return nonzero for
matches; case conversion preserves `EOF` and bytes outside the ASCII letters.
`strdup` allocates a separate copy and sets `ENOMEM` if
allocation fails.

### Formatting, streams and errors

Formatting supports `%s`, `%c`, `%%`, `%d`/`%i`, `%u`, `%o`, `%x`/`%X`, and
`%p` (hexadecimal with `0x`, including null). Integer length modifiers
`hh`, `h`, `l`, `ll`, `z`, `t`, `j`, flags `-+ #0`, decimal width/precision,
and `*` width/precision are supported. String precision limits bytes.
Wide strings/characters, floating conversions, and `%n` fail with `ENOSYS`;
unknown or incomplete conversions fail with `EINVAL`. Formatting can emit a
prefix before an error. Success returns the number of bytes produced;
`snprintf` returns the length that would have been written, terminates whenever
capacity is nonzero, and allows `(NULL, 0)` length queries. Output-count overflow
fails with `EOVERFLOW`. There is no legacy `crt_printf` 512-byte limit.

`puts` adds a newline; `fputs` does not. Streams start unbuffered. Output
supports full/line buffering selected before the first I/O; a supplied buffer
must remain valid until close/exit. A null buffer selects up to `BUFSIZ` bytes
of internal storage. Input is unbuffered; requesting buffered input fails with
`ENOSYS`. `fflush(NULL)` flushes all open output streams. Normal return/`exit`
runs callbacks/destructors then flushes output, while `_Exit` bypasses both.
Flush errors set the stream error flag and `errno`; they do not replace the
requested process exit status. `fclose` attempts flush and closes even on error.

**Unverified design:** The rename and safe-save extensions described below
are not present in the current CRT.

`<undoscrt/stdio.h>` provides the UnDOS extensions `undos_fopen_rename`,
`undos_open_rename`, `undos_sync_stream`, and `undos_rename_stream`.
`undos_fopen_rename(path, mode)` uses the supported `fopen` modes and requests
rename access in addition to the mode's data access. `wx` creates an
exclusive write-only file; `w+x` or `wx+` creates an exclusive read/write file.
When used with `undos_fopen_rename`, these exclusive modes include create and
rename access. The path must be absolute. `undos_open_rename(path)` opens an
existing file with rename access only. Ordinary `fopen` does not grant rename
access.

`undos_sync_stream` flushes pending output and calls native `SyncV1` while the
stream stays open. Check all write and validation results before calling it.
`undos_rename_stream(stream, absolute_destination, replace)` uses that
stream's live handle; `replace` must be 0 for no-replace or 1 to permit
replacement. The native syscall rejects devices, directories, missing rename
access, cross-volume moves, and unsupported filesystem operations. Rename does
not flush or sync output and does not close the stream. Check sync before
rename and report a later `fclose` error separately; it does not undo a
successful rename. An I/O error can leave the namespace outcome uncertain.
These operations are not transactions and do not guarantee crash durability.

`<undoscrt/storage.h>` provides `undos_resolve_path` and `undos_save_file`.
Resolve relative paths only against an explicit absolute base owned by the
caller. `undos_save_file` rejects relative final paths, creates an exclusive
sibling temporary file, invokes the caller's writer, reads back and validates
the complete output, syncs the open file, then promotes it with either direct
`ReplaceExisting` or a no-replace backup-and-promote policy. It keeps the
source handle open through rename. Generated names that match the final path
under ASCII case folding or FAT-style padding are skipped. Other filesystem
name equivalences are unverified. The writer and validator must establish
format completeness; the helper's byte-count check alone cannot do that.
Its report contains the final, temporary
and backup paths plus primary, restoration, cleanup and close errors. An I/O
error can leave a namespace outcome uncertain; the report includes path
presence checks and preserves named recovery files. It does not restore a
backup after an uncertain promotion or delete a destination after
`AlreadyExists`. FAT power-loss behavior remains
non-transactional; see
[Storage](Storage.md#user-space-safe-save-workflow).

Standard handles come from the startup runtime queries, never assumed handles
0/1/2. Missing handles fail with `EBADF`; errors returned by the current
kernel read/write API generally map to `EIO` because it does not distinguish
all filesystem failure reasons. File-management status maps missing paths to
`ENOENT`, existing destinations to `EEXIST`, access denial to `EACCES`,
resource conflicts to `EBUSY`, invalid arguments to `EINVAL`, unsupported
operations to `ENOSYS`, and invalid user addresses to `EFAULT`. Paths longer
than 255 bytes fail locally with `ENAMETOOLONG`; the ABI does not distinguish
every filesystem failure (for example, a non-directory path component may
report `EINVAL`). `WriteV1` (syscall 223)
reports actual bytes accepted, so stdio retries short writes and fails on
zero-progress writes. The dispatcher accepts `WriteV1` buffers up to
`UNDOS_MAX_MAPPED_BUFFER_SIZE` (64 MiB); the target may accept fewer bytes.
Bulk stdio still splits transfers into requests of at most 4096 bytes.
The original `crt_*` APIs remain available and unchanged.

`fread`/`fwrite` return complete element counts and reject multiplication
overflow. EOF and error flags are distinct and sticky until `clearerr`;
successful `ungetc` clears EOF. A successful zero-byte backend read marks EOF.
The current stream API cannot distinguish temporarily empty device queues
from EOF, so interactive readiness/blocking is not a libc guarantee.
Use filesystem streams or a controlled input provider for deterministic input.

`fopen` supports `r`, `w`, and `a`, the update form of each mode (`r+`, `w+`,
and `a+`), and optional `b` in either supported position after the first
character, such as `rb+` and `r+b`. Binary mode is currently identical to text
mode. `w` opens or creates a file and truncates it to zero. `a` opens or creates
a file, positions writes at its end, and forces later writes to seek to the
current end. The update forms permit both reads and writes. Malformed modes fail
with `EINVAL`.

Writable mode support is bounded by the filesystem's write model. FAT permits
sequential writes at EOF after creation, truncation, or append preparation.
It does not permit an arbitrary-position overwrite. A C update stream can seek
and read anywhere, but a write away from EOF returns the filesystem failure.
Open failures map through the file-management status table. Create-only output
is also available through `OpenV1` with `Write | Create | Exclusive` and
`WriteV1`, as used by [Kermit receive](Kermit.md).
`fseek` supports `SEEK_SET`, `SEEK_CUR` and `SEEK_END` on an open file stream.
It clears EOF and discards one-byte `ungetc` state after success. A pending
buffered write fails with `ENOSYS` until writable stdio provides a flushable
seek path. Invalid streams or origins fail explicitly. `ftell` returns the
logical native file position through the 32-bit `long` API; a position greater
than `LONG_MAX` fails with `EOVERFLOW` and does not truncate the result. Seek
positions can be beyond EOF, but this does not extend the file or enable
random-position writes. File size visibility and native failure behavior are
described in [Application ABI](ApplicationABI.md).
`sync()` enumerates public mounts and syncs each through a mount handle. It
tries the remaining mounts after an error and sets `errno` to the first error.
Mount-list changes during enumeration can affect which mounts it visits.


General POSIX file-descriptor and process APIs are not promised. Paths follow
the existing VFS rules (including short filenames); the libc does not create a
working-directory abstraction. VFS read failures propagate through the syscall
status separately from successful EOF or short reads.

The inventory-backed POSIX subset is limited to the following retained
callers and signatures in the dependency ledger: `int stat(const char *path,
struct stat *buffer)` and `int mkdir(const char *path, mode_t mode)` in
`src/m_misc.c`; `int remove(const char *path)` and `int rename(const char
*oldpath, const char *newpath)` in `src/m_misc.c`; and `DIR *opendir(const
char *path)`, `struct dirent *readdir(DIR *directory)`, and `int
closedir(DIR *directory)` in `src/i_glob.c`. `stat` reports only `st_mode`,
with regular-file/directory type and FAT read-only-derived permissions:
files use `0666` or `0444`, directories use `0777` or `0555`;
timestamps, ownership, links, special files, and the rest of `struct stat`
are not supplied. Metadata is obtained through a read-open handle, so paths
that deny reads may also make `stat` or the `rename` preflight fail.
`mkdir` ignores its mode because the current
filesystem does not provide POSIX permission bits. Directory iteration returns
short names only, excludes `.` and `..`, returns zero for unavailable `d_ino`, and
does not provide `d_type`, seeking, or snapshot semantics. `remove` deletes a
file or an empty directory.
`rename` replaces regular files only where the native filesystem supports
safe replacement; directory moves are limited to the same parent and an
absent destination, except that renaming a path to itself succeeds.
Destination checks do not lock the namespace; concurrent
changes can cause an operation to fail, and the filesystem must enforce safe
replacement. Parent paths for directory moves must match exactly after path
normalization, including case. Repeated separators and `.` components are
removed; `..`, backslashes, and control characters are rejected. These
operations require absolute paths of at most 255 bytes and the current
filesystem's supported short-name rules. A failed operation or close can leave
the outcome of a filesystem mutation uncertain. They do not
provide a general POSIX filesystem or descriptor layer.

The allocator reuses the CRT page arenas/free list, now with 16-byte alignment.
Zero-size allocation returns null; failed growth preserves the original
allocation. Size overflow/allocation failure sets `ENOMEM`. Arenas grow in
at least 64 KiB chunks and remain mapped until process teardown. Stream storage
is a fixed `FOPEN_MAX` (16) slot table with a 256-byte internal buffer per slot;
formatting uses bounded stack buffers rather than allocating a formatted copy.
The initial library is not thread-safe (`errno`, allocator, streams, `strtok`,
and callback tables have process-global state).

### Coverage and terminal integration

`python3 userspace-base/SDK/tests/check-libc.py` compiles the actual library and CRT lifecycle
with controlled I/O/page providers at `-O0` and `-O2`, using an ordinary C test
caller. The library and controlled backend are compiled separately by the C
compiler as strict C11 with pedantic errors; only the existing C++ lifecycle
module uses the C++ compiler. It verifies exact hello-style output/newlines, input/EOF/errors, short
and zero-progress writes, partial flush recovery, truncation and integer limits,
allocation failure/overflow, narrow file metadata/directory/mutation behavior,
stream exhaustion, normal-exit callback/flush ordering, and `_Exit` bypass. It
is also registered as hosted CTest
`libc_streams`. Test symbols are renamed to avoid interposing the host libc.
Run the registered test with
`ctest --test-dir <host-build> -R libc_streams --output-on-failure`.

The installed SDK checker builds the standard hello example and a C runtime
probe. Export its input fixture as `libcin.txt`, a supported short filename.
`--scenario sdk` exercises formatting, allocation, file input, the real
versioned write syscall and unavailable stdout in UnDOS. **Valid stdout output
is verified in the controlled-stream harness**, not inferred from debug output.
Program Manager children may lack stdout. The `terminal-stdio` scenario runs the
installed SDK's `terminal` example (`ttytest.elf`) through `run` and exercises
real terminal stdout/stderr, line input, Ctrl+D, and repeated launches.
The separate `terminal-close` scenario closes the terminal while a child waits
for input, keeping each emulator run within 15 seconds. Stage `ttytest.elf` from the SDK
checker alongside the other probe binaries with `--system-files`, then run:

```sh
python3 Tools/progman-smoke.py --output build/terminal-stdio --scenario terminal-stdio
python3 Tools/progman-smoke.py --output build/terminal-close --scenario terminal-close
```

Inspect the captured child-output/response screenshots as well as the serial
markers. No debug-console fallback is used to make `puts` appear successful.
