# Desktop and graphical environment

[Project overview](../README.md)

Build and run instructions are in the [development guide](Development.md).
Repository commands below run from the repository root.

## Graphical User Interface

The GUI is heavily inspired by GDI and the classic Windows 3.1 / Workgroups environment. The detailed application-to-display path, device-context contract, painting lifecycle, fonts, and adapter behavior are documented in [Graphics](Graphics.md).

## Native Program Manager session

Normal startup uses `init.elf` as a small supervisor for
`/System/progman.elf`. Before starting the shell, init reads
`/System/FONTS.INI` and publishes the selected system-font backend. See
`userspace-apps/Init/FONTS.INI` for the shipped font configuration. A `Backend=bitmap`
setting selects the
built-in bitmap face without loading external files. If a configured regular
or bold font file is absent, or a kernel font upload runs out of memory, init
logs the reason and explicitly publishes the built-in bitmap default. Startup
continues only after bitmap publication succeeds. Malformed fonts, missing or
invalid configuration, I/O errors, failed cleanup, and failed publication remain
fatal and stop desktop startup with a serial diagnostic. The shell loads
`/System/PROGMAN.INI` and opens native program-group windows. This is a native
ELF shell, not Windows binary compatibility. The `demo.elf` notes/argument
exerciser and windowed `term.elf` are included in the initial disk image.

The strict ASCII `/System/FONTS.INI` profile accepts one `[Fonts]` section and
a required case-sensitive `Backend` key. `Backend=bitmap` selects the built-in
face and does not accept face paths or a size. Both `Backend=truetype` and
`Backend=pcf` require one each of the case-sensitive `Regular` and `Bold`
keys. TrueType requires `SizePt`; PCF requires `SizePx`.
The file is limited to 1023 bytes. Each absolute font path is 1–255 bytes;
quote paths that contain spaces. The parser rejects duplicate or unknown
sections and keys. It does not support escapes or inline comments. `SizePt`
is a base-10 integer from 1 through 192 and uses integer rounding at 96 DPI:
`ppem = (SizePt * 96 + 36) / 72`. PCF `SizePx` is a base-10 integer from 1
through 256 and directly specifies its ppem. The two size keys are
backend-specific and cannot be combined. Image assembly installs
the shipped `userspace-apps/Init/FONTS.INI` as `/System/FONTS.INI`; an image overlay may
replace it.

PCF configuration names explicit regular and bold files; the same path may be
used for both without synthesizing bold. PCF is decoded into fixed-strike
bitmap masks and is not scaled. The converted ppem must exactly match each
file's `PIXEL_SIZE`, or publication fails and leaves the current default active.
`SizePx` selects any supported fixed strike directly (for example,
`SizePx=30` selects 30 ppem); no scaling or point-size conversion occurs.
PCF accepts `ISO10646-1` and `ISO8859-1`; unsupported charsets and format flags
are rejected. Its bitmap, metrics, properties, and encoding tables are
validated before upload. `FONT_ASCENT` and `FONT_DESCENT` must either both be
present or both be absent; when absent, line extents are derived from glyph
metrics. Signed glyph ascent/descent values are accepted when their sum is a
valid nonnegative bitmap height; negative horizontal advances are rejected.
PCF's default character resolves unmapped codepoints for ordinary face fallback.
With `FallbackBitmapForUnmapped`, GFX instead tests actual cmap membership, so
an explicit glyph-zero mapping remains mapped while an unmapped codepoint uses
the built-in bitmap. See the [Font Loader](../userspace-apps/Fontloader/README.md) for
decoder limits.

Program Manager uses the classic gray MDI workspace, white group interiors,
32-pixel original program icons, and a compact File/Options/Window/Help menu
bar. Main opens at startup; the other configured groups appear as minimized
group icons. There is no taskbar or bottom status/help strip.

The Main group includes Task Manager. Its Processes view lists process names,
PIDs, CPU percentages, and uniquely owned physical-frame memory. Its
Performance view shows aggregate and per-online-CPU execution utilization,
plus total, used, and free firmware-usable RAM. Kernel activity appears as
`System (kernel)`, and idle execution appears as `System Idle`; these are
synthetic rows, not process-directory entries. Task Manager refreshes at
approximately one-second intervals and reports first-sample, stale, and
unavailable metrics explicitly. The current HAL supports one CPU; Task Manager
does not invent additional CPUs. Routine process samples repaint changed visible
rows; the Performance view redraws its changing graph panels and status strip.
Structural list or layout changes request broader repainting.

Init establishes the active display path before starting the shell. Program
Manager starts maximized; restoring it uses its 600×400 default frame at
(30, 30). Both Cirrus and the planar VGA fallback use the configured system
font and the classic palette.
The VGA target advertises one 640x480 nominal-60-Hz mode with four one-bit
planes. It does not advertise packed-pixel depths or other VGA timings.
Paint DC operations and requested background erasure update the system-memory
shadow. EndPaint sends the accumulated damage through one logical Present; this
does not guarantee tear-free scanout. The planar VGA backend keeps palette
indices in a 640-byte-stride shadow and converts presented damage to its four
planes while retaining the public 80-byte hardware pitch.
Program Manager icon labels, File Manager panes and toolbars, dialogs, and
Terminal use the published font through the SDK font-object API. Text-dependent
row, control, and cell geometry uses font metrics and measured runs. Editing
fields show a measured suffix so newly typed text remains visible. Font-change
notifications reflow application-owned layouts without blocking publication.
Shared window decorations follow the NT 3.51 style: centered captions,
dark-blue active title bars, beveled gray frames, a system-menu box, and
triangle minimize/maximize controls. Maximized windows show paired restore
arrows; closing remains available through the system menu or Alt+F4.

File Manager uses its default 680-pixel width at (30, 30), with a font-derived
height for twelve initial list rows. Neither application queries display
topology to choose startup geometry. Resizing File Manager to a narrow client
area wraps its toolbar into two rows. The compact toolbar shifts the path field
and list down by one button row. Painting, list hit testing, and scrolling use
the same client-area layout.
Text that does not fit a narrower column is shortened with an ellipsis.

Use arrow keys and Enter to select/run a program, Tab to open the next group,
and Page Up/Page Down to reach additional icons. F10 opens the menu; F1 opens
About. The File menu provides Run, group/program creation, properties, and
deletion. The Window menu reopens groups and arranges their windows.

**Settings are session-only.** The shipped configuration is read-only; editing
does not write FAT or claim to persist across reboot. Closing a group hides its
view without deleting its entries. Terminal starts `/System/sh.elf`, the same
shell that Agetty uses for serial login. Each terminal has its own shell session and virtual
TTY. The shell supports `help`, `clear`, `echo`, `run`, and `exit`.
`run /System/APP.elf [ARGS]` passes the shell's standard streams to the child
and waits for it. Enter commits a line; Ctrl+D sends EOF (or commits a partially
typed line). The shell prompt returns when the child exits. Exiting the shell
closes the window. Closing the window closes its TTY source, releasing a shell
or child waiting for input with EOF; it does not forcibly terminate them.
The shell uses a blocking TTY reader. Keep terminal source/output reads
nonblocking for the GUI loop. Keep the i8042 decoding worker above idle
priority so polling applications cannot starve keyboard delivery.
From a serial shell, [KRECV.ELF](Kermit.md) receives files on the same
connection with `run /System/krecv.elf [ABSOLUTE-DIRECTORY]`. The default boot
does not start a serial shell: init starts `serlog`, which streams the kernel
log to `/Device/Serial0`.

Configuration records are bounded and versioned. Groups must precede their
items; IDs must be nonzero and unique across both kinds of record:

```text
version=1
group|1|Main
item|10|1|Terminal|/System/term.elf||0
item|11|1|Welcome|/System/demo.elf|"two words" second|1
```

There are at most six groups and 32 programs. Titles occupy at most 31
characters, executable paths 95, and argument strings 127. `|`, CR, and LF are
reserved delimiters. Use absolute executable paths and 8.3-compatible image
filenames. An invalid configuration is reported and opens an explicitly empty
recovery session rather than silently substituting successful-looking data.

Run `/System/init.elf --diagnostic` to select the preserved subsystem probes
instead of normal session supervision.

## User-controlled display mode

`init` reads `/System/DISPLAY.CFG` before starting the shell. The file contains
`width height bpp refreshHz`, initially `800 600 16 60`; refresh zero prefers
60 Hz. Machines that have only the last-resort `gfx_vga` driver (QEMU `isapc`
with its ISA Cirrus card, plain VGA, or ISA Cirrus cards) must set
`640 480 4 60`, the one `gfx_vga` mode. `gfx_cirrus` binds only through PCI;
ISA Cirrus binding is not supported. Missing, unreadable, malformed, or
unsupported preferences are explicit startup errors. Init does not silently
select a different mode or refresh rate.

The current desktop presents through one logical source and one active display
path. Cloning, extended-desktop presentation, and variable-refresh programming
are not implemented. See [Graphics](Graphics.md) for the rendering path, display
mode contract, acceleration, and current adapter limits.

## Font configuration

The font subsystem and rendering path are documented in [Graphics](Graphics.md). Default-font publication measures printable ASCII and replacement
outlines and prepares font-metric summaries without rasterizing masks. `UiGlyphs`
fills each per-generation mask on first use and retains it. USER chrome
prewarms current titles and menu labels outside the scene lock. If any slot for
a string is unready, chrome draws that whole string with the bitmap font. Each
realization serializes glyph loading under its mutex and rasterizes only
nonempty outlines; repeated glyph IDs in one text call reuse the first mask.
The shared glyph-cache implementation remains on the `glyph-cache` branch. The
kernel independently validates uploaded UFT1 resources.
Process tables hold handles; the published default retains both faces after
Font Loader exits. No FreeType dependency is used.

Run `/System/fontload.elf` with argument `/System/Fonts/FTEST.TTF` from the
Program Manager Run dialog to exercise decoding, registration and cleanup.
FTEST is original geometric test data, not the startup font. That one-file
command tests registration only. `/System/fontload.elf --preview` republishes
the packaged font pair at 12 ppem and displays both weights.

Use `python3 Tools/progman-smoke.py --output build/font-default --scenario
font-desktop` to capture the default 11-pt startup with Program Manager and
File Manager. The following configuration scenarios require a separate test
image selected with `UNDOS_IMAGE_DIR` and prepared for the stated condition:

- `font-config` verifies an overridden TrueType configuration;
  `font-config-bitmap` verifies explicit bitmap startup.
- `font-config-missing-face` and `font-config-missing-bold` verify logged bitmap
  fallback for an absent regular or bold file. Missing bold also requires
  closure of the already uploaded regular face.
- `font-upload-oom-safe` uses the normal TrueType image with
  `UNDOS_QEMU_MEMORY=8` to verify safe kernel upload OOM and logged bitmap
  selection. It does not establish full 8 MiB desktop workload readiness.
- `font-config-missing` and `font-config-invalid` verify fatal configuration
  failures. `font-config-malformed` verifies that malformed font data remains
  fatal rather than selecting bitmap fallback.

Use `UNDOS_QEMU_MEMORY=32` for the other scenarios. Run scenarios sequentially;
they share writable image state.

Menu bars, popup rows, captions, and minimized-window labels use the published
font's measured ink and metrics. Font publication prepares geometry before
commit. USER rejects a candidate with `OutOfRange` if cumulative descendant
shifts exceed its signed 16-bit window-coordinate range, and retains the old
font and geometry. Oversized menus retain their logical row heights, clip to
the display viewport, and scroll keyboard selection into view. Applications
use the same SDK font-object contract for layout and drawing.
