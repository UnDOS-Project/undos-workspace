# Application SDK and compiler drivers

[Project overview](../README.md)

## Application SDK and Docker image (Phase 2)

The published application build image is
`ghcr.io/undos-project/userspace-base:latest`. Use the
[CLion presets](CLion.md) to build each repository application without building
the SDK first. Native host compiler archives are not an implemented capability.

The `sdk` CMake target builds and stages an application-only SDK. It can be
built without compiling the kernel, HAL, drivers, ELoader, or disk images.
Applications outside this repository use its installed CMake package; they
do not supply startup code, linker scripts, syscall glue, or freestanding
compiler/linker flags.

**This is not a full libc distribution.** Normal C and C++ application and
shared-library builds use GCC's i386 floating-point ABI. Hardware support is
conditional; query it before using floating-point operations. See the
[application ABI](ApplicationABI.md#cpu-and-c-calling-convention).
The explicit `--undos-raw` driver escape hatch bypasses the SDK defaults.

The Phase 4 libc subset supports
`<stdio.h>`, `puts`, integer `printf`, allocation and strings. See the
[supported-function matrix](Libc.md#supported-function-matrix).
The CRT's user-space safe-save workflow and its recovery limits are described
in [Storage](Storage.md#user-space-safe-save-workflow).
C++ constructors and cleanup work,
but a hosted C++ standard library, exceptions, and threading/TLS are not
supplied. The documented software-only C `math.h` subset is listed in
[Libc](Libc.md#software-math-subset). Missing stdout is an explicit I/O failure, not
debug-console output. Launch a console application with the terminal's `run`
command to provide its standard streams.

### Build the Docker SDK

From the repository root, build the existing cross-toolchain image if it is
not already installed, then build the SDK image:

```sh
python3 Tools/build.py docker-toolchain
python3 Tools/build.py docker-sdk
```

The first command builds GCC/binutils and can take substantially longer.
`userspace-base/Dockerfile` is a multi-stage build: its build stage compiles and installs
the SDK and checks relocated external examples; the final image contains the
base toolchain plus `/opt/undos-sdk`, without the UnDOS source tree or SDK
build directories. It currently reuses the full toolchain image, including
that image's OS-image utilities, rather than claiming to be a minimal runtime.
Override the prerequisite with `--build-arg TOOLCHAIN_IMAGE=YOUR_IMAGE`
when using a compatible image. For reproducible release builds, use a pinned
base-image digest instead of a mutable development tag.

Docker uses Linux containers on all supported hosts. Build both prerequisite
and SDK images for the same host/container architecture: Linux amd64 for
Intel/AMD hosts or Linux arm64 for Apple Silicon/ARM hosts. Both cross-compile
to **the same i386 UnDOS target**. Native macOS/Windows compiler executables are not produced by this target.
Published multi-architecture image availability is **unverified**; use the
platform supplied by the registry image.
No image is automatically pushed to a registry.

### Build an external application

Create a directory containing just these two files:

```cmake
# CMakeLists.txt
cmake_minimum_required(VERSION 3.27)
project(HelloUnDOS LANGUAGES C)

find_package(UnDOS CONFIG REQUIRED)
add_executable(hello main.c)
target_link_libraries(hello PRIVATE UnDOS::Application)
```

```c
/* main.c */
#include <stdio.h>

int main(void) {
    return puts("Hello from UnDOS!") == EOF ? 1 : 0;
}
```

From that application directory, the following commands work in POSIX shells
and PowerShell (Windows Docker must be in Linux-container mode):

```sh
docker run --rm --mount "type=bind,source=${PWD},target=/work" undos-sdk:dev cmake -S . -B build-undos
docker run --rm --mount "type=bind,source=${PWD},target=/work" undos-sdk:dev cmake --build build-undos
```

The output is `build-undos/hello.elf`. The image sets `CMAKE_TOOLCHAIN_FILE`
to the installed SDK toolchain, which selects `i686-elf-gcc/g++`, the SDK
sysroot, and the UnDOS CMake platform. Do not execute the resulting ELF on
the host; deploy it to UnDOS. Keep container and native build directories
separate. On Linux, add `--user "$(id -u):$(id -g)"` to Docker invocations to
avoid root-owned files in bind mounts; this option is POSIX-shell-specific.

The installed package provides:

| CMake target | Purpose |
|---|---|
| `UnDOS::Application` | Application CRT, ABI note, entry object, default layout and compile/link defaults |
| `UnDOS::GUI` | GUI library plus application defaults |
| `UnDOS::Audio` | Audio client library (`<undosaudio/audio.h>`) for AUDIOEN.ELF sessions, plus application defaults |
| `UnDOS::Shared` | PIC shared-library defaults, ABI note and DSO cleanup object; no application entry point |
| `UnDOS::CRT` | Low-level runtime archive; normally use Application or GUI |
| `UnDOS::FontResource` | Shared UFT1 font-resource validation helpers; link alongside Application/GUI |

For a shared library, use `add_library(message SHARED message.cpp)` and link it
to `UnDOS::Shared`; link the executable to `message` and `UnDOS::Application`.
ELoader's startup-only shared-library rules still apply. CMake gives the
library a basename-only SONAME; use an 8.3-compatible output filename for the
current FAT driver. Do not set Linux runtime paths or install a Linux ELF
interpreter. The package supplies the bare-metal GCC-specific linker options
needed to produce real `ET_DYN` objects.

The image includes C, C++/shared-library, GUI, and runtime-probe examples under
`/opt/undos-sdk/share/undos/examples`. The GUI example uses the C `windows.h`
surface. Copy an example into a mounted application directory or configure it
directly inside the container.

### C GUI API

The installed `UnDOS::GUI` target provides a C11 API in `<windows.h>` and
UnDOS-specific operations in `<undosgui/extensions.h>`. Both headers are
self-contained and do not include generated syscall declarations. C++ callers
can include them before or after the public native headers. The library exports
unsuffixed C symbols. It does not provide A/W variants or a `UNICODE`-selected
UTF-16 interface. Native applications still use the UnDOS i386 cdecl ABI; this
surface does not provide Windows binary compatibility.

The current supported-feature matrix is:

| Area | S1 behavior |
|---|---|
| Classes and windows | Class registration, creation, destruction, metadata, title, child-parent tracking and callback replacement for windows registered through this C API. Class names allow 31 UTF-8 bytes; titles allow 63. |
| Styles and show commands | Explicit translation for `GWLP_WNDPROC`, `GWLP_USERDATA`, `GWL_STYLE`, and `SW_*`. Only documented child/visible/border/caption styles and the `WS_OVERLAPPEDWINDOW` decoration combination are accepted. Native USER does not preserve independent resize/menu policy bits. |
| Messages | `GetMessage`, `PeekMessage`, `PostMessage`, callback dispatch and `WM_QUIT`. `SendMessage` calls the window procedure synchronously. `GetKeyState` tracks keys as messages leave the queue. Queue filtering is unsupported. `TranslateMessage` returns `FALSE`; native input already supplies `WM_CHAR`. |
| Menus | Menu bars, popups, separators, check marks, and disabled and grayed items. `CheckMenuItem`, `EnableMenuItem`, `GetMenuState`, `GetSubMenu`, `RemoveMenu`, `DeleteMenu` and accelerator tables (`CreateAcceleratorTable`, `LoadAccelerators`, `TranslateAccelerator`). Native limits are 32 items and 63 label bytes. |
| Paint and GDI | `BeginPaint`/`EndPaint`, then `TextOut`, `ExtTextOut`, `DrawText`, `GetTextExtentPoint32`, `GetTextMetrics`, pens, solid brushes, `MoveToEx`/`LineTo`, `FillRect`, `PatBlt`, `SelectObject`, `DeleteObject` and `GetStockObject`. Memory DCs, bitmaps, indexed `CreateDIBSection`, `GetObject`, `SetDIBColorTable`, `SetDIBits`, `BitBlt` and indexed-DIB `StretchBlt` (`SRCCOPY`, `COLORONCOLOR`). Logical palettes: `CreatePalette`, `SetPaletteEntries`, `GetPaletteEntries`, `SelectPalette`, `RealizePalette`, `SetSystemPaletteUse`, `GetSystemPaletteUse` and `DEFAULT_PALETTE`. The system palette follows the active top-level window on 16-color and 256-color displays, and USER posts `WM_PALETTECHANGED` (see `Graphics.md`). `GetDeviceCaps` supports `HORZRES`, `VERTRES`, `BITSPIXEL`, `PLANES`, `NUMCOLORS`, `RASTERCAPS` (`RC_PALETTE`), `SIZEPALETTE`, `NUMRESERVED`, `COLORRES` and `LOGPIXELSX`/`LOGPIXELSY` (always 96). Ordinary GDI colors are sent to GFX as `COLORREF` values and mapped to the target surface at draw time; DIB color tables retain all 256 RGB entries. Dashed pens draw solid, and unsupported raster operations and stretch modes fail with `ERROR_CALL_NOT_IMPLEMENTED`. |
| Resources | Apps register in-memory tables with `UndosRegisterResources`. `FindResource`, `LoadResource`, `LoadBitmap`, `LoadString`, `LoadAccelerators` and `RT_DIALOG` templates read from them. There is no PE or `.rc` loader. |
| Controls and dialogs | `BUTTON`, single-line `EDIT`, `STATIC`, `LISTBOX` (including owner-draw) and `SCROLLBAR` classes, declared in `<winuser.h>`. The dialog manager reads `DLGTEMPLATE`/`DLGTEMPLATEEX` data and provides `DialogBoxParam`, `CreateDialogParam`, `EndDialog`, `IsDialogMessage` and the `*DlgItem*` helpers. `MessageBox` wraps its text at words and at newlines, limits the box width to 5/8 of the screen, and makes the box taller to fit the text (the box stays on the screen; text past 255 bytes is cut). Not provided: combo boxes, multi-line edit boxes and `WM_CTLCOLOR*`. |
| Input and MDI | `SetTimer`/`KillTimer` (10 ms resolution), `SetCapture`/`ReleaseCapture`, monochrome `CreateCursor`/`DestroyCursor`/`SetCursor`, stock `LoadCursor` IDs, `SetCursorPos`/`GetCursorPos`, `ClipCursor`/`GetClipCursor`, `ShowCursor`, `DragDetect`, and `GetSystemMetrics` (`SM_CXSCREEN`/`SM_CYSCREEN` read the primary display size and return 0 when the display cannot be read). The `MDIClient` class, `DefFrameProc`, `DefMDIChildProc`, the `WM_MDI*` messages and the Window menu list. |
| Files and shell | See [File and shell API](#file-and-shell-api). |
| Other Win32 areas | Clipboard, common dialogs, the profile API, printing and Unicode (`W`) entry points are not implemented. |

`CreateDIBSection` accepts only `BI_RGB`, one plane, 8 bits per pixel, and
`DIB_RGB_COLORS`. The section handle must be zero and the offset must be zero.
Width must be positive; height must be nonzero and not `LONG_MIN`. A positive
height is bottom-up, and a negative height is top-down. The writable `bits`
pointer uses a DWORD-aligned stride of `((width + 3) & ~3)` bytes. The
computed pixel size cannot exceed 16 MiB. The kernel stores the pixels in
shared system RAM, not video memory. The pointer remains valid until a
successful `DeleteObject` or process exit.

Use `GetObject(bitmap, sizeof(DIBSECTION), &section)` to get DIB metadata.
`section.dsBm.bmBits` is the same pointer returned by `CreateDIBSection`;
`bmWidthBytes` is the row stride and `bmBitsPixel` is 8. `SetDIBColorTable`
changes entries on the DIB selected into the memory DC. It accepts a start
index and up to `256 - start` entries. The table keeps exact RGB values.
`SetDIBits` is not supported for DIB sections. A bitmap can be selected into
only one memory DC at a time, and `DeleteObject` fails while it is selected.
See [Graphics: indexed DIB sections](Graphics.md#indexed-dib-sections) for
orientation, allocation, and lifecycle details.

`SetStretchBltMode` accepts `COLORONCOLOR` and returns the previous mode; new
DCs start at `BLACKONWHITE`, so set `COLORONCOLOR` before calling `StretchBlt`.
Other modes are unsupported. `StretchBlt` accepts `SRCCOPY` from an indexed DIB
selected into a memory DC to a window DC. It requires positive source and
destination extents and an in-bounds source rectangle. The software path reads
the DIB's RAM pixels and color table, uses integer nearest-neighbor sampling,
and clips the output to the window surface and active DC clip without changing
the sampling phase. Destination surfaces without supported CPU-addressable
backing, other ROPs, and other stretch modes fail explicitly. Invalid DC
handles report `ERROR_INVALID_HANDLE`; invalid extents report
`ERROR_INVALID_PARAMETER`. Hardware acceleration and frame rate are
**NOT_YET_VERIFIED**.

The bounded `GfxDibProbe` passed under QEMU 11.1.3 with a Cirrus GD5446 on the
PC machine, configured for 800x600x16 at 60 Hz. Its 640x480 window presented
a synthetic 320x200x8 DIB and exercised direct pointer writes, palette
replacement, clipping, scaling, limits, and cleanup. An earlier run reported
a 0 ms `GetTickCount` delta for both blits because `GetTickCount` always
returned 0 (task #75). After the fix, one QEMU run measured 60 ms for both
`StretchBlt` calls. This is one emulated sample at 10 ms clock granularity;
performance and real-hardware behavior remain
**NOT_YET_VERIFIED**. See [Graphics](Graphics.md#indexed-dib-presentation)
for the hosted pixel-output and RAM-backing evidence.

All strings use validated UTF-8 `char` sequences. S1 rejects malformed,
truncated, overlong, surrogate, and out-of-range encodings before a supported
text mutation or font call reaches the native service. Class and window titles,
menu labels, and font text use byte limits; capacities include the NUL
terminator where applicable. Text measurement and rendering accept at most
1024 bytes. The renderer uses Unicode scalar fallback but does not promise
normalization, grapheme-aware editing, bidirectional layout, shaping, kerning,
or an input method. `WM_CHAR.wParam` represents one Unicode scalar. Filesystem
path encoding and file-save behavior are unchanged.

`COLORREF` is an unsigned `0x00BBGGRR` RGB value: the low byte is red, then
green, then blue. Bits 24..31 are reserved, must be zero, and are not alpha;
SDK color operations reject nonzero reserved bits. The SDK sends the
`COLORREF` to GFX draw state unchanged. GFX maps it at draw time to the
native pixel of the target: the RGB value on 15 bpp and above, or the nearest
table entry (squared RGB distance, lowest index on a tie) on an indexed
surface. `UndosPaletteColor(index)` converts a Windows 3.1 VGA palette index
to a `COLORREF` and accepts only indices 0 through 15. For class
backgrounds, `NULL` retains palette index 7 and `UNDOS_PALETTE_BRUSH(index)` is
a class-background token, not a general brush. Indexed-DIB color-table entries
use a separate numeric `0x00RRGGBB` contract; their high reserved byte is
discarded and their 256 entries are not quantized to the 16 VGA colors.

Use the `Undos*` API for the native font and drawing extensions. `UNDOS_FONT`
is a 32-bit native token and is distinct from a future `HFONT`. A successful
`UndosAcquireFont` makes every token value valid, including zero.
`UNDOS_FONT_NONE` means no font and is never allocated. A successful
`UndosSelectFont` reports `hadPrevious` from the kernel result; when false,
`*previous` is `UNDOS_FONT_NONE`. When true, the returned previous token is
owned and must be closed with `UndosCloseFont`. Use the API result for success;
generation zero is valid. `BeginPaint` selects and retains its default font
until paint cleanup. `UndosGetFontDescriptor` reads a font's source, fallback,
format, and generation. `UndosCreateFontIndirect` creates an owned font with
an independent format; close it with `UndosCloseFont`. Pass a valid basis,
including token zero, to retain its snapshot, or `UNDOS_FONT_NO_BASIS` to use
the current source. `UNDOS_FONT_ANY_GENERATION` disables the generation check;
zero is a valid generation. `UndosCloneFont` copies the descriptor and keeps
the basis snapshot and generation. A previous token from `UndosSelectFont`
instead aliases the same object and shares its format.

Text-fitting helpers, button drawing, dialog layout, and
the system menu use private font objects for temporary text formats; they do
not change the format of the caller's font. They accept valid font tokens from
`UndosAcquireFont` and owned previous-font tokens returned by
`UndosSelectFont`. They retain the supplied font snapshot even if the current
source generation has changed. The dialog and the system menu keep the private
font from their most recent layout and select it into the `BeginPaint` DC to
draw. Layout and painting thus use one snapshot and one text format. If the
system font changes, they continue to use the old snapshot until
`WM_FONTCHANGED` refreshes the attached context and lays out again. The
`BeginPaint` default font is not used for their text. Application code must
also measure and draw with the same font token: select the measured token into
the paint DC. Do not measure with one token and draw with the DC default font,
because a newer default font can clip or misalign the text.
`UndosFillRectangle` is the current half-open,
solid-filled operation. `UndosMoveTo` and `UndosLineTo` are native cursor and
one-pixel line operations. These names do not claim Windows GDI object,
selection, brush, pen, or text-flag semantics.

`GetLastError` reports Windows-facing error values. It maps the native
`SyscallReturnCode` while `UndosGetLastStatus` preserves the raw native status.
Success does not clear either value. Empty `PeekMessage` returns `FALSE`
without changing the message or either error slot. `GetMessage` returns a
positive value for a message, zero for `WM_QUIT`, and -1 for an error.
`ShowWindow` returns the pre-call visibility state, so `FALSE` can indicate a
successful transition from hidden. Use `UndosShowWindow` when operation
success is required. `SetLastError(0)` before a zero-valued metadata call
disambiguates a valid zero result from failure.

### File and shell API

`<winbase.h>`, which `<windows.h>` includes, provides a kernel32-style file layer
over the UnDOS IO syscalls. UnDOS has a single Unix-style root, so paths
are absolute (`/DIR/FILE`); `\` is accepted as a separator, names containing `:`
fail with `ERROR_INVALID_NAME`, and paths are
limited to 255 bytes with FAT short names. `HANDLE` is the same 32-bit type as
in the native syscall headers, so both can be included together.

| Call | Behavior |
|---|---|
| `FindFirstFile`, `FindNextFile`, `FindClose` | DOS wildcards (`*`, `?`, `*.*` also matches names without an extension), case-insensitive. At most 8 searches can be open at once. `WIN32_FIND_DATA` carries the FAT creation, last-access (date only) and last-write times. |
| `GetFileAttributes` | Returns the FAT attribute bits, or `FILE_ATTRIBUTE_NORMAL` when none are set. |
| `GetFileAttributesEx` | `GetFileExInfoStandard` only: attributes, size and the three FAT times. |
| `SetFileAttributes` | Sets the read-only, hidden, system and archive bits through a metadata handle; other bits are ignored. Roots and unsupported filesystems reject the operation. |
| `CopyFile` | Copies one file in user space. Replacing an existing target deletes it first; directory copies are unsupported. |
| `MoveFile`, `MoveFileEx` | Move a file or directory within one volume using source and destination-directory handles. `MoveFile` does not replace. `MOVEFILE_REPLACE_EXISTING` requests filesystem-owned replacement; FAT does not support replacement of a different entry. |
| `FileRenameByHandle` | Move an open file or directory into an open destination directory using one new name. Both handles need native `Rename` access. |
| `DeleteFileByHandle` | Unlink an open file or empty directory with native `Delete` access. The handle must then be closed. |
| `SetBasicFileInformationByHandle` | Set selected attributes or 100 ns creation/access/write times on a handle with native `SetBasicInformation` access. |
| `DeleteFile`, `CreateDirectory`, `RemoveDirectory` | Report `ERROR_FILE_NOT_FOUND`/`ERROR_PATH_NOT_FOUND`, `ERROR_ACCESS_DENIED` for read-only entries, `ERROR_ALREADY_EXISTS` and `ERROR_DIR_NOT_EMPTY`, checked before the syscall. |
| `GetLogicalDriveStrings` | Lists the mount points, such as `/` and `/MNT/CD`, as a double-NUL-terminated list. `GetLogicalDrives` is not provided. |
| `GetDriveType` | Takes a mount point, not a drive root: `DRIVE_FIXED` for a mount point, otherwise `DRIVE_NO_ROOT_DIR`. The kernel does not report the device kind, so removable media also report `DRIVE_FIXED`. |
| `GetVolumeInformation` | Takes a mount point. Reports the boot-sector label, serial number, file-system name (`FAT12`, `FAT16`, `FAT32`), a 255-byte name limit, `FILE_CASE_PRESERVED_NAMES` and `FILE_READ_ONLY_VOLUME`. A buffer that is too small fails with `ERROR_BAD_LENGTH`. |
| `FileTimeToSystemTime`, `SystemTimeToFileTime`, `FileTimeToLocalFileTime`, `CompareFileTime`, `DosDateTimeToFileTime`, `FileTimeToDosDateTime` | Full Gregorian conversion. Local time equals UTC, so FAT's local times pass through unchanged. |
| `ShellExecute`, `FindExecutable` | Only the `open` verb (or `NULL`). `.ELF` files start directly; other extensions start the program registered with `UndosSetAssociation`, which receives the file path as its first argument. Codes of 32 or below are the `SE_ERR_*` errors. |

These calls use the IO syscalls `ReadDirectoryV1` (227),
`GetFileInformationV1` (229), `DeleteFileByHandleV1` (232), `QueryMountV1` (237),
`GetVolumeInformationV1` (238) through a `Read | Mount` handle, and
`SetBasicFileInformationByHandleV1` (241).
The handle metadata API can set file times
on filesystems that support them. Setting volume labels is not supported.

`CopyFile` can copy across mounts that support the required reads and writes.
It syncs the output and copies the supported file attributes, but does not
preserve timestamps. Replacement is not atomic: an error can leave the old
target deleted or the new file incomplete. Concurrent namespace changes are
not protected by a copy transaction. A successful sync does not guarantee
crash durability. The syscall ABI maps some errors to generic failure.

The move API is Windows-inspired, not Windows-compatible. Relative paths use
the SDK current directory, which is not a kernel working-directory contract.
`MoveFileV1` takes source and destination-directory handles and a single new
name. `MOVEFILE_COPY_ALLOWED` does not enable cross-volume copying.
Unsupported operations map to `ERROR_CALL_NOT_IMPLEMENTED`. Unknown flags map
to `ERROR_INVALID_PARAMETER`, existing targets to `ERROR_ALREADY_EXISTS`,
denied access to `ERROR_ACCESS_DENIED`, and open-object conflicts to
`ERROR_SHARING_VIOLATION`. Other kernel failures may map to generic failure.
The native status remains available through `UndosGetLastStatus`; the ABI
cannot distinguish all missing-parent, stale-source, and unsupported cases.
The source handle is closed after the rename. If close fails after a successful
rename, the call reports failure even though the move took effect. An I/O
error during rename can leave the outcome unknown. FAT rename is not
crash-atomic, and neither rename nor sync guarantees durability. A concurrent
destination change can make no-replace fail; do not delete the new destination.
Use the [user-space save workflow](Storage.md#user-space-safe-save-workflow)
for backup, recovery and uncertain-I/O handling. These calls do not implement
a complete Windows access or share-mode model.

### Threads and window DCs

| Call | Behavior |
|---|---|
| `CreateThread`, `ExitThread`, `GetExitCodeThread`, `GetCurrentThreadId` | A user thread in the calling process (PROC CreateThread 208, ExitThread 214, GetExitCodeThread 215, GetCurrentThreadId 217). Default stack 64 KiB, at most 4 MiB, 32 threads per process. `CREATE_SUSPENDED` fails with `ERROR_CALL_NOT_IMPLEMENTED`. The last thread to exit ends the process with its code. |
| `GetTickCount` | Milliseconds since boot (PROC GetTickCount 218). It uses the kernel system clock, the same clock as `MSG.time`, `Sleep`, wait timeouts, and `SetTimer`. The value advances in 10 ms steps (100 Hz PIT) and wraps after 2^32 ms. Any process can call it. |
| `WaitForSingleObject`, `CloseHandle` | Work on thread, event and process handles. A thread handle is signalled when the thread exits. Waits use IPC `WaitForObject [703]` and end early when the process exits. |
| `CreateEvent`, `SetEvent`, `ResetEvent` | Unnamed events only. The IPC syscalls are `CreateEvent [700]`, `SetEvent [701]`, and `ResetEvent [702]`; created event handles support read, write, and duplicate access. |
| `*CriticalSection`, `Interlocked*` | Critical sections are recursive and sleep on an auto-reset event when contended. The event implementation uses the IPC event syscalls; the SDK behavior is unchanged. |
| `GetDC`, `ReleaseDC` | A client-area DC outside `WM_PAINT` (USER GetDC 428, ReleaseDC 429), clipped to the visible client area; drawing reaches the screen at `ReleaseDC`. One per window at a time; `GetDC(NULL)` is not supported. |

### Cursor position, clip, visibility and shape

These are USER32 functions in Windows 2000. In UnDOS they use USER syscalls
`430`–`434` (`undos-abi/IDL/usersyscall.txt`). Kernel USER (`rawinput.cpp`) owns
the state. All coordinates are screen coordinates.

| Call | Behavior |
|---|---|
| `SetCursorPos(x, y)` | USER SetCursorPos 430. Clamps the point to the screen and to the active clip rectangle (right and bottom edges are exclusive), then moves the on-screen pointer. When the position changes, USER posts one `WM_MOUSEMOVE` at the clamped point to the window under the pointer (or the capture window), with the same rules as a real mouse move. It posts no message when the clamped point is the current position, and it never posts button messages. To tell a warp from real movement, compare the `WM_MOUSEMOVE` point with the point that you asked for. During a frame move or resize drag, the warp moves the drag. Fails with `ERROR_GEN_FAILURE` when no display is active. Any process can call it. |
| `GetCursorPos(POINT*)` | USER GetCursorPos 431. `NULL` fails with `ERROR_INVALID_PARAMETER`. |
| `ClipCursor(const RECT*)` | USER ClipCursor 432. `NULL` releases the clip; any process can release it. Otherwise the caller must own the active window, or the call fails with `ERROR_ACCESS_DENIED`. An empty or inverted rectangle, or one with no part on the screen, fails with `ERROR_INVALID_PARAMETER`. The clip is the rectangle intersected with the screen, and the pointer moves into it at once. Real mouse input and `SetCursorPos` stay in the clip. |
| `GetClipCursor(RECT*)` | USER GetClipCursor 433. Returns the clip, or the screen rectangle when there is no clip. `NULL` fails with `ERROR_INVALID_PARAMETER`. |
| `ShowCursor(BOOL)` | USER ShowCursor 434. Adds 1 or subtracts 1 from the display count of the calling thread and returns the new count. The count starts at 0. The pointer is hidden while it is over a window of a thread with a negative count, or while such a window has the mouse capture. Over other windows and over the desktop the pointer stays visible, unless the active queue selected `SetCursor(NULL)`. If the syscall fails, `ShowCursor` returns the last count that the kernel returned to this process. |
| `CreateCursor` / `DestroyCursor` | `CreateCursor` copies a monochrome Windows AND plane and XOR plane into a cursor handle. Width and height must be 1..32 pixels; the zero-based hot spot must be inside the image. Each row is padded to a 16-bit boundary, and pixels use most-significant-bit first order. `DestroyCursor` frees the SDK record; if it is current, the kernel keeps the copied shape until another `SetCursor` call. |
| `SetCursor(HCURSOR)` | USER SetCursor 438. A custom cursor selects its copied shape. `NULL` hides the pointer; a stock cursor ID selects the default arrow (other stock IDs currently use the same arrow). The SDK's initial cursor handle is `IDC_ARROW`, which selects the monochrome System 7-style arrow. Class `hCursor` and `WM_SETCURSOR` behavior is not implemented. |

Cursor AND/XOR pixels follow the Win32 truth table: `AND=1/XOR=0` is
transparent, `AND=0/XOR=0` is black, `AND=0/XOR=1` is white, and
`AND=1/XOR=1` inverts the destination in packed-pixel mode. The adapter-readback
path draws black for invert because the adapter does not expose a safe pixel
invert operation. Color cursors are not supported. Resource-backed `LoadCursor`
is not implemented yet; only predefined stock IDs are usable. The exact visual
match of the default arrow and cursor behavior on all display adapters are
`NOT_YET_VERIFIED`.

Decisions and automatic release:

- The position and the clip are global to the single desktop. The kernel
  records the process that set the clip.
- The kernel releases the clip automatically when a window of another
  process, or no window, becomes active (for example Alt+Tab or a click on
  the desktop), when the owner process exits (also after a crash), and when a
  display change leaves no part of the clip on the screen. After a display
  change, the clip is intersected with the new screen.
- The display count is per thread, as in Windows 2000. It is kept on the
  thread's USER message queue and is freed when the thread's queue is freed.
- `SetCursor` does not change the on-screen shape. Kernel GFX draws one fixed
  9x9 crosshair and has no cursor-shape interface yet.

Verified on QEMU (PC machine, Cirrus, 800x600) with `userspace-apps/CursorProbe`
(`/System/cursprob.elf`) and the `cursor` scenario of
`Tools/progman-smoke.py` (see [Development](Development.md)). The scenario
sends real PS/2 mouse motion through QMP and finds the drawn pointer in each
screenshot. The probe logs its own checks to the kernel log. Verified:
`SetCursorPos` moves the drawn pointer and posts one `WM_MOUSEMOVE` at the
target; a second call to the same point posts none; `GetClipCursor` returns
the screen rectangle when there is no clip; `GetCursorPos(NULL)` and
`GetClipCursor(NULL)` fail with `ERROR_INVALID_PARAMETER`; `ClipCursor` moves
the pointer into the clip, and rejects an empty or inverted rectangle with
`ERROR_INVALID_PARAMETER`; `SetCursorPos` and real mouse motion stay in the
clip (half-open right and bottom edges); `ShowCursor(FALSE)` returns `-1` and
hides the pointer over the application window; the pointer is visible over
another process's window while the count is negative; `ShowCursor(TRUE)`
returns `0` and shows it again; Alt+Tab to another process releases the clip
before the application gets `WM_ACTIVATE`, and a background `ClipCursor`
fails with `ERROR_ACCESS_DENIED`; exit of the owner without `ClipCursor(NULL)`
releases the clip. The `std` VGA adapter and real hardware are
**NOT_YET_VERIFIED**.

**NOT_YET_VERIFIED** against Windows 2000: the result of `ClipCursor` with an
empty or inverted rectangle, and whether Windows 2000 posts `WM_MOUSEMOVE`
when `SetCursorPos` targets the current position. The release when a display
change removes the clip from the screen is **NOT_YET_VERIFIED** on QEMU.

Known limit: USER checks the visibility again only on mouse input, on cursor
syscalls and at process exit. If a hiding window is destroyed or moved and
the mouse does not move, the pointer can stay hidden until the next mouse
event.

Process exit uses a deferred kill: `ExitProcess` marks the process exiting,
and each other thread retires itself the next time it makes a syscall, is
preempted in user mode, or wakes from an alertable wait such as
`WaitForSingleObject` or the message queue. The last thread out releases the
process's memory. The SDK's window, GDI and error state are not locked and
`GetLastError` is per process:
use windows only from the thread that created them and post messages from the
others. The CRT heap is locked.

### Failed window creation recovery

`CreateWindow` and `CreateWindowEx` return `NULL` when initial showing or menu
attachment fails. They preserve that setup failure in `GetLastError` and
`UndosGetLastStatus`. The SDK makes one native destroy attempt. If that attempt
also fails, the native window remains in a bounded recovery-only record and
creation still returns `NULL`. A visible residual may remain visible until
cleanup succeeds or the process exits.

Use `UndosGetWindowCreationRecovery` to inspect the first retained recovery
record in SDK table order; the order is not chronological. The record contains
the real `HWND`, the original setup error/status, and the latest cleanup
error/status. The query does not consume the record, call native services, or
change either global error value. A null output is an invalid parameter. If no
record remains, the query returns `FALSE` without changing the output or error
values. A null output sets `ERROR_INVALID_PARAMETER` and the matching raw
invalid-argument status.

Recovery-only handles are valid only for this query and `DestroyWindow`.
Ordinary window operations, including `PostMessage`, and callback dispatch
reject them before native calls. `DestroyWindow` makes one cleanup attempt
without delivering `WM_DESTROY`; a failed attempt updates the cleanup
diagnostic pair and global error slots, then retains the record. A successful
attempt removes it. Normal parent destruction also removes retained child
recovery records.

After failed creation, query and explicitly destroy retained windows. Drain at
most 64 records per pass. Stop the pass if cleanup fails; query again only
after a later controlled recovery decision. The GUI example and Task Manager
use this bounded cleanup path and report both setup and cleanup diagnostics
when cleanup remains unsuccessful. A caller may instead take its controlled
process-exit path. Recovery does not transfer menu ownership and does not
guarantee that a failed creation left no visible window.

All GUI windows use the public C callback registry and `DispatchMessage`.
Callbacks use `LRESULT CALLBACK(HWND, UINT, WPARAM, LPARAM)` and return
`DefWindowProc` for messages they do not handle. The SDK keeps bounded
process-local records, rejects unsupported class fields, and retains callback
records during reentrant dispatch and destruction. It does not provide Windows
`WM_NCCREATE`/`WM_NCDESTROY` ordering, synchronous creation data, `WM_CREATE`
veto, filtered queues, thread-local errors, or full nested-loop semantics.
`MSG.pt` is zero because the native message ABI does not provide a point.

`UNDOS_UI_CONTEXT` is zero-initialized caller-owned state. Initialize it with
`UndosInitUi`, attach it to each window that uses shared UI behavior, then
detach or destroy those windows before `UndosCloseUi`. A context owns its font
and optional display-query DC. Its presence flags are authoritative because
font and DC token zero can be valid. Do not copy an initialized context or
close it while a window or helper borrows it. `UndosRefreshUi` publishes a
new font snapshot only after its queries and resource transition succeed.

`UndosRunDialog` supports a message and up to four editable UTF-8 fields. The
title is limited to 63 bytes, the message to 4096 bytes, each label to 1024
bytes, and each value capacity to 1025 bytes including NUL. The total copied
storage is limited to 16384 bytes. It returns 1 for acceptance, 0 for cancel,
and -1 for an error; callers must treat only 1 as acceptance. Field values are
copied back only after acceptance and successful helper cleanup. The helper
uses the shared unfiltered message pump and restores owner focus.

Attached windows use the default system menu and keyboard geometry path from
`DefWindowProc`. The supported menu subset is Restore, Move, Size, Minimize,
Maximize, and Close. Close sends `WM_CLOSE` through the application callback.
Context-less windows retain the no-op default behavior. This support does not
add general controls, clipboard, or Windows GDI object semantics.

`UndosGetUiCleanupRecovery` reports retained UI-helper cleanup records without
consuming them. A retained recovery-only window accepts only the recovery query
and `DestroyWindow`; ordinary operations and dispatch are rejected. After a
failed helper operation, callers must query and explicitly retry cleanup. Drain
at most 64 records per pass and stop when one cleanup attempt fails. The
cleanup record preserves the primary operation error/status separately from
the latest cleanup error/status.

`InvalidateRect` forwards its erase request through USER InvalidateRect V1.
A false request skips background erasure unless an earlier true request remains
pending; V1 callers retain erase=true behavior. The installed `examples/gui`
project is a strict C11 consumer with UTF-8 text, explicit font ownership, and
the public C callback route. Task Manager uses the same unsuffixed API and the
UnDOS drawing extensions. Progman, File Manager, Terminal, Demo, and Fontloader
also use this single C route. The SDK does not install or build a parallel
C++ GUI callback helper.

### In-repository programs as SDK applications

The application projects below are standalone SDK consumers.
Their CMake projects do not supply a linker script,
startup objects, or freestanding flags, and do not link source-tree libraries.
Application sources still use public `undoscrt` and syscall interfaces;
this migration changes their build boundary, not their behavior.

| Application | Standalone source directory | SDK dependencies | Output |
|---|---|---|---|
| `progman` | `userspace-apps/Progman` | `UnDOS::GUI` | `progman.elf` |
| `term` | `userspace-apps/Terminal` | `UnDOS::GUI` | `term.elf` |
| `demo` | `userspace-apps/Demo` | `UnDOS::GUI` | `demo.elf` |
| `winfile` | `userspace-apps/FileManager` | `UnDOS::GUI` | `winfile.elf` |
| `taskmgr` | `userspace-apps/TaskManager` | `UnDOS::GUI`, `UnDOS::Application` | `taskmgr.elf`, `taskprobe.elf` |
| `scrnshot` | `userspace-apps/Screenshot` | `UnDOS::Application` | `scrnshot.elf` |
| `init` | `userspace-apps/Init` | `UnDOS::Application`, `UnDOS::Shared` | `init.elf`, `initlib.so` |
| `audioen` | `userspace-apps/AudioEngine` | `UnDOS::Application` | `audioen.elf` |
| `audtest` | `userspace-apps/AudioTest` | `UnDOS::Audio` | `audtest.elf` |
| `abi_test` | `Tests/ABI` | `UnDOS::Application`, `UnDOS::Shared` | `abitest.elf`, `abitest.so`, `abinext.so`, `abimiss.elf` |
| `fontloader` | `userspace-apps/Fontloader` | `UnDOS::GUI`, `UnDOS::FontResource` | `fontload.elf` |

`python3 Tools/build.py apps --docker` first stages the SDK, then configures
and builds each application in `<build>/apps-sdk/<name>/<configuration>/`.
The `image` command stages their manifest outputs under `/System`.
The application manifest includes configuration files; the OS image build also
stages font fixtures.
The ABI project retains its deliberately unmarked `abimiss.elf` rejection
fixture and dependent-library lifecycle checks.

To build the application set with only an application checkout and SDK image,
run this command from the `userspace-apps` directory:

```sh
docker run --rm --mount "type=bind,source=${PWD},target=/work" undos-sdk:dev \
  python3 /work/build.py --sdk /opt/undos-sdk --build-root /work/build \
  --manifest /work/build/artifacts.json --config Release
```

This builds the system applications, not the workspace ABI integration fixtures.

`userspace-apps/TaskManager` is a standalone C++ SDK project. It uses the public
`userspace.h` syscall bindings and the C `<windows.h>` GUI surface. It does not
include kernel-private headers. The `apps` command builds it with the other
applications and includes `taskmgr.elf` and its `taskprobe.elf` accounting
probe in the application artifact manifest. The probe checks the public task snapshot
syscall, process execution accounting, blocking waits, and owned-page
allocation/free behavior. It is a diagnostic utility, not a Program Manager
launcher. FAT image paths use 8.3 names, so image assembly installs the probe
as `/System/taskprob.elf`; its build artifact remains `taskprobe.elf`.
Program Manager's Main group provides the app launcher.

Syscall 209 V1 retains its binary layout and `*Cycles` field names, but CPU
counters now count **serviced PIT0 interrupts**, not PIT2 oscillator cycles.
`sampleCycles`, CPU `totalCycles`/`idleCycles`/`systemCycles`, and process
`cpuCycles` are cumulative ticks. `clockHz` is 100 (rounded); the programmed
rate is exactly 1,193,182 / 11,931 Hz and `clockResolutionCycles` is one tick.
Tick elapsed time is `ticks * 11931 / 1193182` seconds. Executive wait-time
increments are unchanged. Masked timer periods can coalesce or be lost;
these counters do not reconstruct wall time.

IRQ0 charges the interrupted process (including its synchronous kernel work),
the exact idle thread, or unowned system work before scheduling can switch.
Task Manager divides process/system/idle tick deltas by the total tick delta;
busy is total minus idle. Approximately one-second samples have roughly
one-percentage-point quantization, regardless of displayed decimal formatting.
Process baselines use PID/incarnation and CPU baselines use CPU ID. A new
baseline, zero denominator, decreased counter or changed reset epoch shows
collecting rather than retaining stale percentages. Delayed refresh alone
does not invalidate the clock. V1 `CpuCounterDiscontinuity` is retained for
invalid/reset counters, not ordinary sampling. Current CPU accounting supports
the single-CPU HAL; it does not establish SMP safety.

The opt-in `UNDOS_TASK_MEMORY_DIAGNOSTICS` build emits `TMMEM R4` and
`TMMEMPROC` serial records at most once per five seconds after successful
snapshots, outside process/PMM locks and IRQ0. Records contain sample/tick,
PMM total/used/free/System bytes and PID-owned frames/bytes, never names or
paths. Heap live-byte statistics are unavailable. In this build, pressing
`o` in Task Manager requests at most six `TMR4` numeric CPU observations;
ordinary builds do not emit them. Serial output can perturb performance.

Run the bounded QEMU scenario with
`python3 Tools/progman-smoke.py --scenario task-manager --output build/taskmgr/runtime`.
It launches the probe, checks its serial markers, then launches Task Manager
and captures its Processes, Performance, and keyboard-navigation views. It
uses the image selected by `run-qemu.sh`; set `UNDOS_IMAGE_DIR` to an isolated
prepared image when the default image is not the intended test artifact.

The font decoder remains app-local and uses its own allocation helpers.
ELoader remains an in-tree bootstrap image because it starts applications
before the application CRT runs. Kernel, HAL, drivers and loadable subsystems
also retain their separate kernel contracts.

To build Program Manager without the OS project, copy its directory outside the
repository and run these commands from the copied directory:

```sh
docker run --rm --mount "type=bind,source=${PWD},target=/work" undos-sdk:dev cmake -S . -B build-undos -DCMAKE_BUILD_TYPE=Debug
docker run --rm --mount "type=bind,source=${PWD},target=/work" undos-sdk:dev cmake --build build-undos
```

The result is `build-undos/progman.elf`. Deploy it with `PROGMAN.INI` to
`/System`; building it alone does not create an OS image.
The installed SDK checker accepts repeated
`--application-source /path/to/application` arguments to copy and build these
projects outside the source tree with the SDK relocated to a path containing
spaces. `--progman-source` remains a compatible shorthand. With `--output`,
the checker exports the application binaries and runtime probes.
After staging the binaries and rebuilding the image, use the bounded
`launch`, `abi`, `font`, `terminal-stdio`, and `terminal-close` scenarios in
`Tools/progman-smoke.py`. Run image consumers sequentially.

### Stage or install the SDK without building an image

With a host-compatible `i686-elf` GCC/binutils toolchain on PATH, CMake 3.27+,
Python 3, and a build tool:

```sh
cmake -S SDK -B build-sdk --toolchain "$PWD/userspace-base/SDK/UnDOS-toolchain.cmake" -DCMAKE_BUILD_TYPE=Release
cmake --build build-sdk --target sdk --parallel
```

The result is `build-sdk/sdk/`. Set `-DUNDOS_SDK_PREFIX=/destination` when
configuring to change the staging destination. After building, a separate
installation is also supported:

```sh
cmake --install build-sdk --component SDK --prefix /destination
```

The independent SDK project replaces the old root `UNDOS_SDK_ONLY` option.
It does not download hosted-test dependencies or require GRUB/QEMU.
IDE configurations that select `i686-elf-gcc/g++` directly are also accepted:
SDK validation checks the compiler's target, not just CMake's cross-compiling
flag. Hosted tests must instead use native compilers in a separate build
directory configured from `Tests/Hosted/`, not with the old `TESTING_ONLY` switch.

The relocatable directory contains:

```text
sysroot/usr/include/       Public ABI, generated syscalls, CRT and GUI headers
sysroot/usr/lib/           Runtime/GUI archives, crt0.o, abi/DSO objects, application.ld
bin/                      i686-undos-gcc and i686-undos-g++ SDK drivers
share/cmake/UnDOS/         Toolchain, platform module and find_package configuration
share/undos/              Examples and installed-SDK checks
```

Public headers come from the shared ABI, CRT, and GUI include trees. Do not
export kernel-private headers or source-tree include paths. Kernel-private
headers and the compiler binaries are not part of this staged directory.
Moving it is supported, provided a compatible cross-compiler stays on PATH.
For non-container applications, explicitly configure with
`--toolchain /destination/share/cmake/UnDOS/UnDOS-toolchain.cmake`.
The Docker image is the ready-to-use compiler-plus-SDK distribution.

### SDK verification

The Docker build compiles all installed examples after relocating the SDK to
a path containing spaces and checks ELF type, i386 architecture, ABI notes,
absence of Linux interpreters/TLS, shared dependency names, and exported
lifecycle symbols. Repeat from the final source-free image with:

```sh
docker run --rm undos-sdk:dev python3 /opt/undos-sdk/share/undos/check-sdk.py
```

Build external consumers outside the source tree. The installed check must also
cover the relocated SDK path containing spaces; run it in the final Docker image
after building `userspace-base/Dockerfile`.

For the runtime probe, create a host `build-sdk` directory and export the
probe binaries through a bind mount:

```sh
docker run --rm --mount "type=bind,source=${PWD}/build-sdk,target=/output" undos-sdk:dev python3 /opt/undos-sdk/share/undos/check-sdk.py --output /output/probe
```

Stage the exported probe directory explicitly when assembling the image, then run:

```sh
python3 Tools/build.py image --docker --system-files build-sdk/probe
python3 Tools/progman-smoke.py --output build/sdk-smoke --scenario sdk
```

This launches an externally built SDK application and verifies heap/string
runtime functions, standard C file input and unavailable-output failures,
unoptimized C syscall bindings, shared-library initialization,
C++ destruction, atexit and
finalization using explicit debug diagnostics. Terminal stdio has a separate
`terminal-stdio` scenario. Existing image-page RWX permissions and
bare-metal toolchain executable-stack warnings are not fixed by SDK packaging.

## Compiler-driver defaults (Phase 3)

The installed SDK now includes `i686-undos-gcc` and `i686-undos-g++`. These
are relocatable Python 3 drivers over `i686-elf-gcc/g++`, not a new patched
GCC target. Put the SDK's `bin` directory and a compatible cross-toolchain on
PATH; the Docker SDK already sets both. The driver locates its sysroot relative
to its own installed location, not the current directory or source checkout.

For a source file using `<stdio.h>` and `puts`:

```sh
docker run --rm --mount "type=bind,source=${PWD},target=/work" undos-sdk:dev i686-undos-gcc hello.c -o hello.elf
```

No CMake project, linker script, CRT entry point, or freestanding flags are
required. `i686-undos-g++` likewise supports ordinary `main` and C++
construction/destruction without enabling hosted libstdc++, RTTI, or exceptions.
The [initial standard C subset](Libc.md) is documented separately; C++ standard-library headers
are not provided. The C math subset is documented in
[Libc](Libc.md#software-math-subset). Standard output must actually be available;
missing streams continue to fail explicitly.

The drivers select the i386 baseline,
target-only headers plus GCC's freestanding builtin headers, the ABI note,
startup/runtime objects, compiler support library, and default application
layout. They never search hosted libc/libstdc++ headers implicitly. The CMake
package and drivers implement the same application ABI; CMake consumers may
continue to use the Phase 2 toolchain and imported targets.

Compile-only, preprocessing, assembly output, dependency generation, and
syntax checks do not add startup/link inputs. Partial links omit startup and
default libraries. Build archives with the cross-toolchain's `i686-elf-ar`:

```sh
i686-undos-gcc -c helper.c -o helper.o
i686-elf-ar rcs libhelper.a helper.o
i686-undos-gcc main.c libhelper.a -o application.elf
i686-undos-g++ -shared message.cpp -o message.so
i686-undos-g++ main.cpp ./message.so -o application.elf
```

Shared builds select PIC and DSO cleanup, omit application CRT startup, and
receive a basename-only SONAME derived from `-o` unless explicitly supplied.
Shared libraries resolve public runtime functions from the main executable;
they do not get independent copies of the process CRT. Both driver names
accept GCC-style response files, including quoted paths containing spaces.
For separately compiled shared-library objects, request `-fPIC` during their
compile step.

Low-level escape hatches deliberately allow creating nonconforming binaries:

| Option | Behavior |
|---|---|
| `-nostartfiles` | Omit ABI note and entry/DSO objects; retain default runtime libraries |
| `-nodefaultlibs` | Omit userspace-base/CRT/compiler support libraries; retain entry/ABI objects |
| `-nostdlib` | Omit both startup objects and default libraries |
| `-T` / `--script` through linker arguments | Replace the default application layout |
| `--undos-raw` | Pass arguments to the underlying compiler without SDK defaults |

These switches are for userspace-base/SDK/runtime work, not normal applications; callers
must supply a valid entry/lifecycle/note contract if they expect ELoader to
accept the resulting image. Compiler information queries such as `-dumpmachine`
describe the underlying `i686-elf` compiler rather than claiming a patched
UnDOS target.

The installed `check-sdk.py` also covers driver C/C++ compilation, compile-only
and partial-link modes, archives, response-file paths, shared SONAMEs, ABI
notes, failure propagation, and explicit startup suppression. Its exported
runtime probe is built with the drivers, so the `--scenario sdk` emulator check
exercises the command-line path as well as installed runtime objects.

### C IPC wrappers

`<undoscrt/ipc.h>` provides C wrappers for the existing event, section, and port
syscalls. The `Undos*` prefix avoids collisions with names in `<windows.h>`.
Each call returns the syscall status (`0` means success); use output values only
after a successful return. These wrappers add no hidden state and allocate no
memory. `UndosPortMessage` contains a `PortMessageHeaderV1` and a 256-byte
payload, matching the IPC limit.

| Area | Functions |
|---|---|
| Events | `UndosCreateEvent`, `UndosSetEvent`, `UndosResetEvent`, `UndosWaitForObject` |
| Sections | `UndosCreateSection`, `UndosOpenSection`, `UndosMapSection`, `UndosUnmapSection` |
| Ports | `UndosCreatePort`, `UndosConnectPort`, `UndosAcceptPortConnection`, `UndosRejectPortConnection`, `UndosSendPortMessage`, `UndosReceivePortMessage`, `UndosCallPort`, `UndosReplyPort` |

`UndosCreateSection(NULL, ...)` creates an anonymous section. Use
`UNDOS_HANDLE_READ`, `UNDOS_HANDLE_WRITE`, and `UNDOS_HANDLE_DUPLICATE` to set
section-handle access, and use `UNDOS_READ_ONLY` or `UNDOS_READ_WRITE` when
mapping a section. Port payloads are limited to 256 bytes; use a section for
larger data. A successful `UndosConnectPort` call returns the connection handle
in `reply.header.connectionHandle`; a server rejection is reported in
`reply.header.status`.

### C audio client (`UnDOS::Audio`)

Link `UnDOS::Audio` to play PCM through the user-mode audio engine
`AUDIOEN.ELF` on `\Ports\Audio`. The headers are C11 and do not include the
generated syscall headers; handles are `uintptr_t` kernel handle values. Each
call returns a syscall status (`0` means success).

| Header | Contents |
|---|---|
| `<undosaudio/audio.h>` | `UndosAudioConnect`, `UndosAudioDisconnect`, `UndosAudioCreateSession`, `UndosAudioWrite`, `UndosAudioQueuedBytes`, `UndosAudioStart`, `UndosAudioStop`, `UndosAudioSetVolume`, `UndosAudioCloseSession` |
| `<undosaudio/protocol.h>` | Wire protocol shared with AUDIOEN: operations, `AudioFormat`, request/reply payloads, `AudioRingHeader`, limits (8 sessions, ring of 1–64 KiB) |
| `<undosaudio/ring.h>` | Header-only single-producer/single-consumer ring rules (free space, wrap copy, index check) |

`UndosAudioCreateSession` returns a stopped session. AUDIOEN shares a ring
section and an auto-reset space event. The client maps the ring read-write.
`UndosAudioWrite` copies whole frames into the ring and waits on the space
event while the ring is full. When the timeout expires, it returns `TIMEOUT`
and the number of bytes that it wrote. A full session table returns
`OUT_OF_MEMORY`, because the ABI has no resource-limit status.

`AUDIOEN.ELF` provides the audio service when a supported device starts.
`UndosAudioConnect` returns `NOT_FOUND` when the service is unavailable.

### C syscall wrapper linkage

Header-defined C syscall wrappers must retain `static inline` linkage through
`undos/__shared_core.h`. Plain C `inline` can leave unresolved calls at `-O0`.
Keep both C and C++ callers in the installed-SDK probe so the wrapper is
checked through both language interfaces.
