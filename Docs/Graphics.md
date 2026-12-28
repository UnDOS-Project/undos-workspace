# Graphics

[Project overview](../README.md)

UnDOS provides a partial GDI-style interface. It uses familiar concepts, but
it is not full Windows GDI and does not provide Windows binary compatibility.

## Responsibilities

| Layer | Responsibility |
|---|---|
| SDK GUI | Provides application-facing windows, painting calls, font objects, and drawing helpers. |
| USER | Owns windows, invalidation, update regions, paint lifecycle, clipping, and window device-context binding. |
| GFX | Owns device contexts, drawing operations, surfaces, fonts, display topology, and presentation coordination. |
| Display adapter driver | Reports supported hardware paths and performs the adapter operations exposed by GFX. |

## Device contexts and painting

A device context (DC) identifies a drawing target, its clipping information,
and the lifetime of the associated binding. `CreateDC(Primary)` opens the
active root drawing surface; it does not select a display mode. It returns
`UNSUPPORTED` before activation. Memory and offscreen DCs start without a
target; `SelectObject` must select a bitmap before drawing. Existing screen DC
handles survive a mode change, but their pixels are lost while USER refreshes
clipping and desktop state.

Use `GetDC` and `ReleaseDC` for ordinary access to a window DC. Use
`BeginPaint` and `EndPaint` for a paint cycle:

1. Invalidation adds damage to the window update region.
2. `BeginPaint` consumes the update region and returns the one allowed paint
   DC for that window.
3. The application draws through that DC.
4. `EndPaint` closes the paint DC and flushes the accumulated damage.

Paint damage is a list of up to 8 rectangles (`UDamage`), not one bounding
box. When a new rectangle is added, it merges with an entry if the union is not
more than 1.25 times the covered area. When the list is full, the new rectangle
joins the entry that grows least. `EndPaint` presents each rectangle, so two
small, distant changes do not copy the area between them.

The USER and GFX syscall IDL is the contract for DC ownership, clipping,
release, and failure behavior. A paint DC must be closed by `EndPaint`; the
ordinary `GetDC` path must use `ReleaseDC`.

An HDC is valid only in the process that created it. The 32-bit handle holds a
16-bit slot index and a 16-bit generation. GFX also checks the slot owner, the
`{pid, incarnation}` of the creating process. A forged, stale, or foreign HDC
gives `INVALID_HANDLE`. A foreign HDC gives the same error as a forged one, so
a process cannot find out if a guessed HDC is live in another process. A new
process with the same pid has a different incarnation and cannot use old DCs.
There is no grant mechanism: no process can hand a DC to another process. The
window-manager split must add one; see
[Window manager split](WindowManagerSplit.md#surface-and-clipping-handoff-with-kernel-gfx).

```mermaid
flowchart LR
    App["SDK GUI application"]
    USER["USER: windows and paint lifecycle"]
    GFX["GFX: device contexts and drawing"]
    Shadow["Shadow surface and accumulated damage"]
    Adapter["Display adapter callbacks"]
    Display["Active display path"]

    App -->|"window and BeginPaint / EndPaint"| USER
    App -->|"GDI-style drawing"| GFX
    USER -->|"bind, clip, close, present damage"| GFX
    GFX --> Shadow
    Shadow -->|"Present where supported"| Adapter
    Adapter --> Display

    classDef app fill:#1e40af,stroke:#bfdbfe,color:#ffffff
    classDef kernel fill:#374151,stroke:#d1d5db,color:#ffffff
    classDef device fill:#0f766e,stroke:#99f6e4,color:#ffffff
    class App app
    class USER,GFX,Shadow kernel
    class Adapter,Display device
```

This is a simplified current relationship. Not every drawing operation is
proved to use the shadow surface, and adapter acceleration is optional.
`EndPaint` does not guarantee tear-free scanout.

## Indexed DIB sections

`CreateDIBSection` supports one format: `BI_RGB`, one plane, 8 bits per pixel,
and `DIB_RGB_COLORS`. A file mapping is not supported; the section handle must
be null and the offset must be zero. The kernel allocates the pixels in shared,
CPU-accessible system RAM and maps them writable into the creating process.
The returned pointer is a user virtual address, never a device or VRAM address.
The first access zero-fills each backing page.

Width must be positive. Height must be nonzero and cannot be `LONG_MIN`; its
sign selects row order. The DWORD-aligned stride is
`((width + 3) & ~3)` bytes, and the pixel allocation is limited to 16 MiB.
Positive `biHeight` is bottom-up: the pointer starts at the bottom row.
Negative `biHeight` is top-down: the pointer starts at the top row. Each row
includes any stride padding. `biSizeImage` may be zero or at least the computed
size. Unsupported formats, invalid dimensions, overflow, and allocation
failure return an error.

`GetObject` returns a `BITMAP` for a bitmap-sized request and a `DIBSECTION`
when the buffer is large enough. Its `dsBm.bmBits` is the same writable pointer
returned at creation; `bmWidthBytes` is the aligned stride, `bmBitsPixel` is 8,
and `bmHeight` is positive. `dsBmih.biHeight` retains the requested orientation.
These values do not change when the bitmap is selected or deselected.

Select the bitmap into one compatible memory DC before drawing or calling
`SetDIBColorTable`. It cannot be selected into another DC at the same time.
`SetDIBColorTable` updates up to 256 RGB entries on the selected DIB; it does
not quantize those entries to the 16-color VGA palette. Software conversion
from an indexed DIB uses its table. Each table entry is a 32-bit numeric
`0x00RRGGBB` value: red is bits 16..23, green is bits 8..15, and blue is bits
0..7. The high byte is reserved, not alpha; the SDK writes it as zero and GFX
discards it. This contract is distinct from `COLORREF` (`0x00BBGGRR`) and from
the palette16 indices used for drawing. `SetDIBits` is not supported for DIB
sections; write through `bmBits` instead.

For software `BitBlt`, indexed DIB pixels use their source table RGB values
when the destination uses a different indexed color representation. An
indexed destination with a color table (a DIB, or a palette-device display;
see below) uses its nearest table entry by squared RGB distance, with ties
going to the lowest index. A planar 4 bpp VGA display searches only its 16
entries. A plain indexed RAM bitmap (not a DIB) uses palette16.
Matching tables of the same size copy indices directly, including duplicate
colors; the reserved table byte is ignored. This applies to a DIB and an 8 bpp
display that hold the same table. A 256-entry DIB table never copies indices
to the 16-entry VGA table, because VGA has no index 16 or higher.

## COLORREF and draw colors

`COLORREF` is an unsigned `0x00BBGGRR` value: red is in the low byte, then
green, then blue. Bits 24..31 must be zero and are not alpha; SDK color
operations reject nonzero reserved bits, and GFX `SetDrawColors` (syscall
344) rejects them with `InvalidArgument`.

The SDK sends the `COLORREF` to GFX `SetDrawColors` unchanged. GFX stores it
as an RGB draw color and maps it to a pixel of the target surface at draw
time:

| Target | Pixel |
| --- | --- |
| 15, 16, 24, 32 bpp | The RGB value in the native format |
| DIB section, palette-device display | Nearest entry of the surface table (squared RGB distance, lowest index on a tie) |
| Plain indexed RAM bitmap | Nearest palette16 color |

Because the mapping is done at draw time, a draw after a system palette
change uses the new table. USER and the kernel window chrome still draw with
palette16 indices 0..15. On a table surface, a palette16 index is used as is
when the table holds the same color at that index; otherwise GFX maps its RGB
value.

palette16 is the Windows 3.1 VGA color order: black, dark blue, dark green,
dark cyan, dark red, dark magenta, dark yellow (0x808000), light gray
(0xC0C0C0), dark gray (0x808080), blue, green, cyan, red, magenta, yellow,
white. The table is `KDefaultPalette()` in
`kernel/API/include/kernel/gfx/palette.hpp`. The SDK `UndosPaletteColor`
table and the File Manager stub table use the same colors.

## System palette (indexed displays)

A palette-device display is a Framebuffer INDEX8 surface with 4 bpp (planar
VGA, 16 entries) or 8 bpp (packed, Cirrus, 256 entries). It has a system
palette in `KSurface::palette`. Displays with 15 bpp and above have no system
palette. `GetDeviceCaps` reports `RC_PALETTE` in `RASTERCAPS`, `SIZEPALETTE`
(16 or 256) and `NUMRESERVED` (16 or 20) only for a palette-device display.

Default tables (`KDefaultSystemPalette(entries)`):

| Display | Entries | Content |
| --- | --- | --- |
| 16 colors | 0..15 | palette16 (all static) |
| 256 colors | 0..9, 246..255 | The 20 Win32 static colors |
| 256 colors | 10..225 | A 6x6x6 color cube; each channel level is a multiple of 51 |
| 256 colors | 226..245 | 20 grays, `12 * i` for `i` = 1..20 |

The fixed 3:3:2 encoding is removed. Each display mode commit loads the
default table.

### Foreground palette

The system palette follows Win32: the logical palette of the active
top-level window is loaded. A logical palette lives in the SDK. USER keeps
one realized copy for each top-level window (`palette.cpp`).

SDK interface (`windows.h`): `CreatePalette`, `SetPaletteEntries`,
`GetPaletteEntries`, `SelectPalette`, `RealizePalette`, `SetSystemPaletteUse`,
`GetSystemPaletteUse`, `GetDeviceCaps`, and the `DEFAULT_PALETTE` stock
object.

- `RealizePalette` on a window DC sends the selected entries to USER
  `RealizePalette` (syscall 435). USER stores them for the top-level window
  of the DC. A realize from a child window stores the palette for its
  top-level window; the last realize wins.
- When that top-level window is active, USER builds the system palette from
  the default table and the logical palette, and loads it through GFX. GFX
  calls the adapter `SetPalette` hook, which loads the DAC. GFX skips the
  load when the table did not change.
- `RealizePalette` returns the number of logical entries that are in the
  system palette. It returns 0 for a memory DC, a DC with no window, a
  background realize (`SelectPalette(..., TRUE)`), or when the window is not
  the active one. Selecting `DEFAULT_PALETTE` and realizing it removes the
  window's palette.
- Logical entries that equal a static color use that entry. Other entries
  fill the free range in order. Entries that do not fit are not loaded.
- When the active window changes, USER loads the palette of the new active
  window, or the default table if it has none. USER also loads it again
  after a display change and when a window is destroyed.

`SetSystemPaletteUse` (USER syscall 436) changes the free range on a
256-entry display:

| Use | Free entries |
| --- | --- |
| `SYSPAL_STATIC` (default) | 10..245 (236) |
| `SYSPAL_NOSTATIC` | 1..254 (254) |
| `SYSPAL_NOSTATIC256` | 0..255 (256) |

On a 16-color display all entries are static for every use, and
`RealizePalette` does not change the table. Only the active top-level window
can change the use (`ERROR_ACCESS_DENIED` otherwise). It returns
`SYSPAL_ERROR` on a display with no system palette.

Deviation from Win32: when the window that set a non-static use stops being
active, or is destroyed, USER restores `SYSPAL_STATIC`. Win32 leaves this to
the application.

Repaint policy:

- After a system palette load, USER posts `WM_PALETTECHANGED` (`wParam` is
  the active window) to every top-level window. A window that uses a
  palette must handle it and repaint. Other windows show their old pixels
  through the new table until they paint again (Win32 behavior).
- USER repaints the full screen only when the use changes, because then the
  static colors of the window chrome move. A palette change alone does not
  repaint the screen: Doom changes its palette often, and a full repaint each
  time is too slow on a 486.
- `WM_QUERYNEWPALETTE` is defined in `windows.h` but USER does not send it.

Adapter support:

| Adapter | Palette device | `SetPalette` hook |
| --- | --- | --- |
| Cirrus GD54xx | 256 colors (packed 8 bpp) | Loads the DAC from the table; the mode program loads it again |
| VGA | 16 colors (planar 4 bpp) | Loads the 16 entries; the mode program loads them again |
| WD90C24, NeoMagic | No (15/16 bpp only) | None |

Applications:

- Program Manager realizes the 16 Windows 3.1 colors after its frame is
  created. With the default tables these colors are all static, so the
  table does not change.
- Doom creates a 256-entry logical palette and changes it with each
  `I_SetPalette`. On the next `WM_PAINT`, when `SIZEPALETTE` is 256 or more,
  it sets `SYSPAL_NOSTATIC256` (after a new palette or an activation), then
  selects and realizes the palette on the paint DC. On an 8 bpp display the
  DIB table and the system palette are then the same, so `StretchBlt` copies
  indices with no color search. On a 16-color display Doom does not realize
  its palette, so the desktop colors stay.
- While Doom is active with `SYSPAL_NOSTATIC256`, other windows and the
  window chrome show wrong colors. Win32 has the same behavior.

Status:

- Hosted tests: verified (`gfx_bitmap_test.cpp`, `font_face_test.cpp`,
  `sdk_gui_test.cpp`, `userspace-apps/Doom/tests/test_video.c`).
- USER foreground switching: no hosted test. **NOT_YET_VERIFIED**.
- The Windows 3.1 VGA driver index order of palette16: **NOT_YET_VERIFIED**.
- On QEMU and real Cirrus and VGA hardware: **NOT_YET_VERIFIED**.

`DeleteObject` fails while the bitmap is selected. Deselect it first. A
successful delete invalidates the pixel pointer and unmaps the process view;
process exit also releases the view. Deleting the DC releases its selection,
but does not delete the bitmap.

## Indexed DIB presentation

`SetStretchBltMode` accepts `COLORONCOLOR`. A new DC starts in
`BLACKONWHITE`; call `SetStretchBltMode(dc, COLORONCOLOR)` before presenting.
The setter returns the previous mode. Other modes fail with
`ERROR_CALL_NOT_IMPLEMENTED`.

`StretchBlt` supports `SRCCOPY` from an indexed DIB selected into a memory DC to
a window DC. The source rectangle must be in bounds, and source and destination
widths and heights must be positive. The kernel reads the indexed pixels and
the current DIB color table from the DIB's CPU-accessible system-RAM backing.
It scales in software with deterministic nearest-neighbor sampling:
`source = sourceOrigin + floor(destinationOffset * sourceExtent / destinationExtent)`.
The original destination rectangle defines the sampling phase, so screen and
window clipping do not change which source pixels are selected. The DIB stays
in system RAM; this operation does not use a device or VRAM address for source
pixels and does not require adapter acceleration.

`KE_GFX_SoftwareStretchBlt` converts the 256 color-table entries to the
destination pixel format one time for each call. It uses the same conversion
rules as the other software paths (`DestinationPixel`). It gets the source and
destination base addresses one time, and uses the signed pitches, so
bottom-up DIBs keep their row order. Rows and columns use an exact integer
DDA. The start values use 64-bit math one time, so the clipped sampling phase
is the same as `floor(destinationOffset * sourceExtent / destinationExtent)`.
The source column offsets go into a stack table of 256 entries (one strip).
When the next destination row uses the same source row, the function copies
the previous destination row. When source and destination use the same
backing, the function writes rows in order and does not copy rows, so the
output is the same as a per-pixel loop. Hosted tests compare clipped
upscale, downscale, bottom-up, strip-edge and same-backing cases with the
per-pixel reference for RGB16, ARGB32 and INDEX8 DIB destinations.

Destination drawing is clipped to the window surface and its active DC clip.
The window surface must have a supported CPU-addressable backing; otherwise the
call fails with `ERROR_CALL_NOT_IMPLEMENTED`. Unsupported ROPs and stretch
modes also fail explicitly. Invalid DC handles return `ERROR_INVALID_HANDLE`;
zero, negative, or out-of-bounds source extents return
`ERROR_INVALID_PARAMETER`. Adapter-specific performance and frame rate are
**NOT_YET_VERIFIED**.

The bounded `GfxDibProbe` passed under QEMU 11.1.3 using the PC machine and
Cirrus GD5446 adapter. The configured and captured display mode was
800x600x16 at 60 Hz; the probe used a 640x480 window and a 320x200x8 DIB.
It verified application pointer writes, palette replacement, clipped
upscaling and downscaling, invalid handles, the allocation limit, and cleanup.
The hosted syscall test verifies expected output pixels and shared
CPU-accessible system-RAM backing. An earlier run reported a 0 ms
`GetTickCount` delta for both `StretchBlt` calls because `GetTickCount`
always returned 0 (task #75). After the fix, one QEMU run measured 60 ms for
both calls (10 ms clock granularity, one emulated sample); presentation
timings and frame rate remain **NOT_YET_VERIFIED**. Real hardware is
**NOT_YET_VERIFIED**.

## Screen-to-memory copy (read-back)

`BitBlt` with a Primary DC as source and a Memory DC as destination copies
screen pixels into a bitmap. This is the supported way to read the screen.

| Rule | Behavior |
|---|---|
| Operation | `SRCCOPY` only. Source and destination are clipped in lockstep. |
| Destination | A memory bitmap of any supported pixel format. The kernel converts each pixel. |
| Readable source | A primary surface with a CPU-readable backing. The VGA shadow surface is readable. |
| Unreadable source | Adapter-memory surfaces (for example Cirrus VRAM) return an error. The result on real hardware is **NOT_YET_VERIFIED**. |
| Colors | Palette16 sources convert with the canonical VGA colors. The conversion does not use the programmed DAC palette, so a changed palette gives wrong colors. |

The read-back reflects the shadow surface, not the scanout. It can differ from
what the display shows when the adapter has not presented pending damage.

## Screen capture

`scrnshot.elf [path]` saves the whole desktop as an uncompressed 24-bit BMP
file. The default path is `/SHOT.BMP`. Use a new FAT 8.3 filename for each
capture; the program cannot overwrite an existing file. The program creates a Primary DC
and a memory DC with an `RGB24` bitmap. It copies the screen in bands of 16
rows with `BitBlt` (`SRCCOPY`), then writes the rows bottom-up. It reports an
error if no desktop is active.

The read-back works only when the primary surface has a CPU-readable backing.
The VGA shadow surface is readable: it holds indices into the 16-entry
system palette, and the software blit converts them to RGB with that table.
GFX loads the same table into the DAC, so the capture shows the screen
colors. Adapter-memory surfaces
(for example Cirrus VRAM) are not CPU-readable, and `BitBlt` returns an error
for them. Capture on that hardware is **NOT_YET_VERIFIED**.

## Fonts

The desktop can publish either the built-in bitmap face or a configured
TrueType pair. The user-facing configuration is documented in
[Desktop](Desktop.md#font-configuration). The kernel font subsystem owns
realizations, glyph masks, and face registration; it does not depend on an
external FreeType library. USER chrome prepares its strings before taking the
scene lock and falls back to the bitmap font for a whole string when a glyph
slot is not ready.

Font realization creation requires a preemptible context. Do not create a
realization while holding USER's scene lock or a DC lock.

Each acquired font starts with regular style, proportional layout, and the
basic repertoire. `SetFontTextFormat` changes this policy on the font object.
`GetFontMetrics`, `MeasureText`, and `DrawText` use the selected format; drawing
uses the format of the font selected into its DC. Set the format before using
the font for metrics, measurement, or drawing. A font's fallback policy is
selected separately when the font is acquired: face `.notdef` or the built-in
bitmap glyph for unmapped characters.

The format belongs to the font object. DCs that select the same font object
share its format. `FONT_HANDLE` value `0xFFFFFFFF` means no font; all other
values, including zero, can be valid handles. `SelectFont` returns
`0xFFFFFFFF` as `previousFont` when the DC had no font. Otherwise it returns a
caller-owned alias of the previous object, which shares its format and must be
closed with `CloseFont`. `AcquireFont` returns a valid handle on success. Its
handler initializes failure outputs to `font = 0xFFFFFFFF` and `generation =
0`; generation zero is valid, so use the syscall status to determine success.
OUT fields are meaningful only when status is `OKAY`, and dispatcher failures
may not copy them out. If the dispatcher fails before the handler runs, `font`
reads `0` (a possibly valid value), not `0xFFFFFFFF`; see
[OUT fields and failures](SYSCALLS_IDL.md#out-fields-and-failures). Passing
`0xFFFFFFFF` as a font input does not deselect a font; it resolves as an
invalid handle.

`GetFontDescriptor` reads a font's source, fallback, format, and generation.
`CreateFontIndirect` creates a separately owned font with an independent
format. A basis handle retains that font's snapshot, bitmap state, and
generation, even after the current source changes. The descriptor source must
match the basis. Without a basis, the current source is used; a descriptor
alone cannot retain an older snapshot. Use `UINT32_MAX` for no basis: handle
zero is valid. In the descriptor, generation `UINT32_MAX` disables the
generation check; zero is a valid generation. A mismatch returns
`InvalidArgument` with a basis and `Retry` without one. Close the new handle
with `CloseFont`. Built-in fonts retain the system-default generation recorded
at acquisition.

`GetFontMetrics` uses the selected style and repertoire. Layout does not change
face metrics; it changes text advances and glyph placement in measurement and
drawing.

The basic and terminal repertoires select different metric-summary envelopes;
they do not reject text outside a character set. Terminal metrics include the
replacement character U+FFFD, while basic metrics do not. Unmapped input still
uses the font's selected glyph-fallback policy in either repertoire. Proportional
layout uses glyph advances; uniform-grid layout advances by the font's cell
width. Style selects the regular or bold face realization. The format is one
atomic font state, so each text syscall uses one consistent format snapshot.

## Display paths and acceleration

The current model has one logical desktop source and one active display path.
Applications can query and request modes through the generation-tagged GFX
topology API. Enumeration uses query-then-fill counts; stale generations
return `RETRY`, and unsupported preferences are explicit startup errors.
Mirrored and extended desktop presentation, variable-refresh programming, and
hardware-backed 3D are not implemented. Software 3D rendering is undecided.

The VGA target currently advertises one 640x480 nominal-60-Hz planar mode. Its
fill, line, and blit callbacks are CPU implementations. Cirrus provides
hardware acceleration for `FillRect` and eligible `SRCCOPY` `BitBlt` operations
on supported VRAM surfaces; its line operation is software. Unsupported
operations, unsupported surface layouts, and `NoAccel` use the software
fallback where the current path implements one. Unknown hardware does not
acquire support from an API field or a design goal.

Software fast paths on packed surfaces:

- Fills write aligned dwords (`rep stosd`) for 8, 16, and 32 bpp. 24 bpp
  writes bytes.
- Horizontal and vertical `LineTo` is one inclusive rectangle fill. Other lines
  and text glyph runs write their spans directly; a span longer than 256 pixels
  on a DC without `noAccel` goes to the adapter fill.
- A converting `BitBlt` from an INDEX8 source caches the destination value for
  each source index. A blit to an INDEX8 DIB caches the last RGB nearest-entry
  result.
- Copies and fills use dword moves (`rep movsd`/`rep stosd`). The x86 build
  options in `kernel/cmake/Project.cmake` select this expansion for
  `memcpy` and `memset`, so kernel code stays free of CPU-specific code.
  `kstd::memmove` copies words in C, and `kstd::memset32` stores 32-bit
  patterns. `memcpy` must not get overlapping areas.

Drivers report changes through the GFX refresh or PnP notification paths.
The graphics callback gate requires a schedulable context. Removal handling
runs outside USER and topology locks; the removal report occurs before hardware
teardown. Font realization creation requires a preemptible context and must not
run while holding USER's scene lock or a DC lock. The GFX lock order is USER
window lock, then scene lock, then the per-DC, driver, or topology lock.
Presentation transactions additionally take the drawing hold before the driver
gate and topology lock. Other thread, interrupt, or arbitrary-lock rules are
**NOT_YET_VERIFIED**.

### Cirrus register access and linear VRAM

On a PCI binding, the Cirrus driver maps only BAR0 (the linear framebuffer).
It does not map BAR1 and does not change SR17. The BitBLT registers
(GR20–GR33) use port I/O at `0x3CE`/`0x3CF`. With SR17 bits 2 and 6 set,
QEMU 11.1.3 stops mapping linear VRAM as RAM, and each LFB write becomes an
emulated MMIO access. The driver boot log shows
`gfx_cirrus: BitBLT registers: port I/O`.

Status:

- QEMU 11.1.3: linear VRAM writes no longer trap (measured below).
- No application in `userspace-apps/` reaches `Cirrus_BitBlt` or `Cirrus_FillRect`
  at this time. Window DCs are `noAccel` (see the next item), and the
  primary surface is a packed shadow, so desktop fills, window moves, text and Terminal
  scrolling go through the shadow and `Present`. A Program Manager session
  (Terminal scroll with `dmesg`, window drag, repaint of the uncovered
  area) gave no `vga_cirrus_bitblt_start` event, before and after the
  change, and the screens were correct.
- Why window DCs are `noAccel`: `BindWindowDC` in
  `kernel/Components/GFX/src/gfx/process_state.cpp` sets it. Commits
  3fb6b6a and 5bf9bf5 give no reason; the original intent is
  **NOT_YET_VERIFIED**. Code review shows these facts:
  - Shadow consistency is not the reason. The Cirrus, WD and NeoMagic
    fills also write the shadow and report `VisibleFill`.
  - The cursor is not the reason. The cursor is removed while a window
    paints.
  - Paint and window DCs defer presentation. `EndPaint` presents from the
    shadow. A hardware fill would write VRAM two times and show the
    background before the content (flicker). In the current model,
    acceleration on window DCs is a loss.
  - `noAccel` changes only fills, span writes and text. `BitBlt` ignores it.
  - Acceleration on window DCs is useful only after VRAM can be the
    authoritative copy (a direct or VRAM-first DC).
- BitBLT through port I/O at run time on QEMU 11.1.3: verified with a
  throwaway probe (not in the repository or the image). The probe used a
  `DCInitFlags_Primary` DC for a 200x150 `Rectangle` fill, and an adapter
  `CreateCompatibleBitmap` (64x48) with fills and two offscreen-to-screen
  `BitBlt` calls. All calls returned status 0 (no `Timeout`). The QEMU trace
  showed 6 `vga_cirrus_bitblt_start` events with the expected destination
  addresses and 0 `vga_cirrus_write_blt` (MMIO) events. The screendump
  pixels were exact, and identical to the same probe on the old BAR1 MMIO
  build (6 starts, 120 MMIO register writes).
- BitBLT timeout log: when `Cirrus_WaitForBlitter` times out, `Cirrus_FillRect`
  or `Cirrus_BitBlt` writes `gfx_cirrus: BitBLT timeout in <FillRect|BitBlt>,
  engine reset` to the kernel log, resets the engine and returns `Timeout`.
  The GFX layer then decides what to do: `fill.cpp` uses the software fill,
  while the `BitBlt` syscall returns the error. The line is in `dmesg`, and
  `/System/serlog.elf` copies it to the serial port about 1 s later.
  Verified on QEMU 11.1.3 with a temporary build in which the wait always
  fails: `dmesg` showed the line twice (both `FillRect`). The `BitBlt`
  timeout line was not reached in that test, because the offscreen bitmap
  could not be created (**NOT_YET_VERIFIED**). On the normal build, the
  probe plus the Program Manager session (Terminal scroll, window drag) gave
  no `timeout` text in the serial log or in `dmesg` (2026-12-17, before
  serlog). With serlog, a Program Manager session on the port I/O build
  (Terminal scroll with `run /System/dmesg.elf`, Terminal drag and drag
  back, Notes and Task Manager windows) showed correct screens. The serial
  capture, read more than 3 s after the last action, has no `timeout` text,
  and has `BitBLT registers: port I/O` and `PCI linear framebuffer: BAR0
  mapped` (2026-12-17). This session does not reach the BitBLT engine (see
  above), so it shows no regression but does not test BitBLT.
- A GD5446 on real hardware with SR17 at its reset value is
  **NOT_YET_VERIFIED**.

Measurement, 2026-12-17, on one arm64 macOS host. QEMU 11.1.3
`-machine pc -cpu 486 -m 32 -vga cirrus` (TCG, SB16 with no audio backend),
registered `DOOM.WAD` v1.9 (local file `1_9_DOOM.WAD`, MD5
`1cd63c5ddff1bf8ce844237f580e9cf3`, copied as `/DOOM/DOOM.WAD` into private
image copies only). Both images were built with `build-hdd.sh` from the same
tree; only the three `gfx_cirrus` files differ (the kernel is byte for byte
the same). The same `DOOM.ELF` was used in both runs. It was started from a
Terminal window with
`run /DOOM/DOOM.ELF -iwad /DOOM/DOOM.WAD -nogui -nosound -timedemo demo3`,
and the result line was read from the Terminal window. serlog ran in both
runs. Desktop mode 800x600x16 in both runs (boot log
`gfx_cirrus: programmed 800x600x16 @ 60Hz, pitch 1600 bytes`). 1000 QMP
`info registers` EIP samples per run, taken evenly while the DOOM window was
on the screen (380 s before, 236 s after). The symbols were resolved against
the kernel, HAL and driver files of the same build, with the load addresses
from the boot log.

| | Before (BAR1 MMIO, SR17 \| 0x44) | After (port I/O, SR17 unchanged) |
| --- | --- | --- |
| `-timedemo demo3` | 3863 tics in 13470 realtics, 10.0 fps | 3863 tics in 8402 realtics, 16.0 fps |
| Kernel (CPL0) / user (CPL3) | 98.4% / 1.6% | 98.0% / 2.0% |
| `Cirrus_WriteVram` | 35.9% | 0.6% |
| `SurfaceBase` | 14.2% | 20.7% |
| `PixelAddress` | 13.8% | 19.9% |
| `KE_GFX_SoftwareStretchBlt` | 10.5% | 16.7% |
| `WriteRgbPixel` | 9.9% | 20.3% |
| `__udivdi3` | 6.1% | 7.9% |
| `__x86.get_pc_thunk.si` / `.bx` | 2.9% / 1.6% | 3.5% / 2.8% |
| `KE_GFX_SoftwareFillRect` | 1.9% | 1.9% |
| HAL `pit_irq_handler` | 0.9% | 2.4% |
| User mode, processes other than DOOM (includes serlog) | 0.2% | 0.4% |

The kernel time of serlog cannot be separated from these samples.

An earlier pair of runs on 2026-12-17, before serlog, with the shareware
`DOOM1.WAD` v1.9 (MD5 `f0cefca49926d00903cf57551d901abe`, a different
`demo3`) gave 9.9 fps before and 16.0 fps after (`Cirrus_WriteVram` 38.8%
and 1.1%). Other hosts, other desktop depths and real hardware are
**NOT_YET_VERIFIED**.

### Software StretchBlt fast path measurement

Measurement, 2026-12-17, with the same host, QEMU command, WAD, `DOOM.ELF`,
command line and serlog as the "After" column above. Images built with
`build-hdd.sh`; only `gfx_software_fallback.cpp` differs from the "After"
column. Desktop mode 800x600x16 (boot log
`gfx_cirrus: programmed 800x600x16 @ 60Hz, pitch 1600 bytes`,
`BitBLT registers: port I/O`, no BitBLT timeout lines). The EIP samples were
taken at 80 Hz while the DOOM window was on the screen; the run is short, so
each run has fewer than 1000 samples.

| Variant | `-timedemo demo3` |
| --- | --- |
| Before (per-pixel division, from the table above) | 3863 tics in 8402 realtics, 16.0 fps |
| Palette map, exact DDA, column DDA in each row | 1145 and 1106 realtics, 118.0 and 122.2 fps |
| Same, with the repeated-row copy | 783 and 777 realtics, 172.6 and 174.0 fps |
| Same, with the 256-column table (shipped) | 627 and 633 realtics, 215.6 and 213.5 fps |

EIP split for the shipped version (two runs, 899 and 895 samples):

| | Run 1 | Run 2 |
| --- | --- | --- |
| Kernel (CPL0) / user (CPL3) | 75.0% / 25.0% | 72.5% / 27.5% |
| `KE_GFX_SoftwareFillRect` | 31.9% | 27.5% |
| `KE_GFX_SoftwareStretchBlt` (strip loop) | 23.2% | 22.6% |
| `Cirrus_WriteVram` | 8.9% | 11.5% |
| `R_DrawColumn` (DOOM) | 8.7% | 8.7% |
| `R_DrawSpan` (DOOM) | 4.3% | 3.5% |
| HAL `HAL_IO_In8` / `HAL_IO_In16` | 3.1% / 2.0% | 2.9% / 1.8% |
| HAL `pit_irq_handler` | 2.4% | 3.5% |

`SurfaceBase`, `PixelAddress`, `WriteRgbPixel` and `__udivdi3` do not show
in the samples. The samples have no call stack. The next measurement shows
that most of the `FillRect` time came from the DOOM `WM_PAINT` fill of the
full paint rectangle: when only that fill changes, the `FillRect` share
drops from 31–35% to 3–5%. Other hosts, other desktop depths and real
hardware are **NOT_YET_VERIFIED**.

### DOOM letterbox paint measurement

DOOM `WM_PAINT` now fills only the letterbox bars around the play rectangle,
and then draws the `StretchBlt` (see [DOOM](../userspace-apps/Doom/README.md),
"Video"). Before, it filled the full `rcPaint`.

Window geometry (screen capture in QEMU, 2026-12-17): the 640x480
`WS_OVERLAPPEDWINDOW` size is the outer window rectangle. The frame border
is 3 pixels on each side and the caption is 24 pixels high, so the client
area is 634x450. `make_play_rect` gives a 634x396 play rectangle at client
y 27. The two bars are 634x27 each, above and below the play rectangle.
There are no side bars. The capture shows black rows at client y 0-26 and
423-449, and the frame between them. The caption height comes from the
menu font at run time (`caption_height_locked`), so another font gives
other sizes. The hosted Doom test checks the 634x450 client.

Measurement, 2026-12-17, on the same host, QEMU 11.1.3
`-machine pc -cpu 486 -m 32 -vga cirrus` (TCG), command line
`-nogui -nosound -timedemo demo3` from a Terminal window, serlog running.
One `build-hdd.sh` image was used for all runs (the kernel and drivers are
the same, with the port I/O Cirrus driver and the software `StretchBlt`
fast path). Only `DOOM.ELF` differs: "Before" is built from `video.c` with
the full `rcPaint` fill, "After" with the letterbox fill. Both were built
with the same toolchain and copied with the WAD into private image copies
only. Two WADs: registered `DOOM.WAD` v1.9 (MD5
`1cd63c5ddff1bf8ce844237f580e9cf3`) and shareware `DOOM1.WAD` v1.9 (MD5
`f0cefca49926d00903cf57551d901abe`). The runs alternated between the two
versions. Desktop mode 800x600x16 in all runs (boot log `gfx_cirrus:
programmed 800x600x16 @ 60Hz, pitch 1600 bytes`, `BitBLT registers: port
I/O`, no `timeout` text in the serial log). The fps values come from the
`I_Error` result line in the Terminal window.

EIP samples: QMP `info registers` as fast as possible (about 250 samples
each second; the fps did not decrease compared with the earlier 80 Hz
runs). The analysis uses 1000 samples spaced evenly between the first and
the last screen poll that shows the DOOM frame. All samples resolved to a
symbol. The `KE_GFX_SoftwareStretchBlt` row is the strip loop (the
lambda); the outer function adds 0.6% or less.

Registered `DOOM.WAD` (3863 gametics, 1000 samples for each run):

| | Before, run 1 | After, run 1 | Before, run 2 | After, run 2 |
| --- | --- | --- | --- | --- |
| `-timedemo demo3` | 622 realtics, 217.3 fps | 514 realtics, 263.0 fps | 610 realtics, 221.6 fps | 517 realtics, 261.5 fps |
| Kernel (CPL0) / user (CPL3) | 76.1% / 23.9% | 55.7% / 44.3% | 74.9% / 25.1% | 57.1% / 42.9% |
| `KE_GFX_SoftwareFillRect` | 33.7% | 5.2% | 32.4% | 4.4% |
| `KE_GFX_SoftwareStretchBlt` | 22.0% | 27.6% | 21.3% | 29.3% |
| `Cirrus_WriteVram` | 9.0% | 12.5% | 10.5% | 11.4% |
| `R_DrawColumn` (DOOM) | 9.6% | 22.2% | 8.1% | 23.0% |
| `R_DrawSpan` (DOOM) | 4.1% | 6.1% | 5.3% | 5.4% |
| HAL `pit_irq_handler` | 4.4% | 4.6% | 5.2% | 4.6% |
| HAL `HAL_IO_In8` | 1.9% | 1.4% | 1.1% | 1.3% |

Shareware `DOOM1.WAD` (2134 gametics, 1000 samples for each run):

| | Before, run 1 | After, run 1 | Before, run 2 | After, run 2 |
| --- | --- | --- | --- | --- |
| `-timedemo demo3` | 376 realtics, 198.6 fps | 318 realtics, 234.8 fps | 377 realtics, 198.1 fps | 321 realtics, 232.6 fps |
| Kernel (CPL0) / user (CPL3) | 75.1% / 24.9% | 57.7% / 42.3% | 70.7% / 29.3% | 58.3% / 41.7% |
| `KE_GFX_SoftwareFillRect` | 28.7% | 3.8% | 24.0% | 3.8% |
| `KE_GFX_SoftwareStretchBlt` | 20.2% | 25.3% | 21.1% | 26.6% |
| `Cirrus_WriteVram` | 10.1% | 10.6% | 8.8% | 10.4% |
| `R_DrawColumn` (DOOM) | 6.4% | 19.1% | 9.2% | 19.0% |
| `R_DrawSpan` (DOOM) | 4.9% | 5.5% | 4.1% | 5.0% |
| HAL `pit_irq_handler` | 4.8% | 5.2% | 6.6% | 4.7% |
| HAL `HAL_IO_In8` | 3.4% | 5.7% | 4.0% | 6.0% |

The shareware "Before" columns are the first shareware measurement of the
state after the software `StretchBlt` fast path.

An earlier pair of runs (2026-12-17, registered WAD, EIP samples at 80 Hz:
892 samples before, 634 and 636 after) gave 216.6 and 219.1 fps before,
and 262.0, 264.0 and 262.5 fps after. The time split was within about 4
points of the tables above.

The capture of a shareware "After" run shows the frame with black bars
above and below it, and a correct picture. The source of the remaining
`FillRect` time is probably the two bars, but the samples have no call
stack, so this is **NOT_YET_VERIFIED**. Other hosts, other desktop depths,
other caption fonts and real hardware are **NOT_YET_VERIFIED**.

## See also

- [Desktop behavior and configuration](Desktop.md)
- [Application ABI graphics contract](ApplicationABI.md)
- [GFX syscall IDL](../undos-abi/IDL/gfxsyscall.txt)
- [USER syscall IDL](../undos-abi/IDL/usersyscall.txt)
- [VGA driver](../drivers/gfx_vga/vga.cpp)
- [Cirrus driver](../drivers/gfx_cirrus/cirrus.cpp)
