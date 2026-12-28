# Window Manager Split (Design Only)

[Project overview](../README.md) · [Graphics](Graphics.md) · [Desktop](Desktop.md) · [IPC and shared sections](IPC.md)

**Status: design only — not implemented.** No USER, GFX, or SDK GUI code has
been changed for this split.

## Motivation

Today both **USER** (syscalls `400`–`434` in `undos-abi/IDL/usersyscall.txt`) and
**GFX** (syscalls `300`–`362` in `undos-abi/IDL/gfxsyscall.txt`) run inside the
kernel. USER owns window hierarchy, Z-order, focus, capture, menus, input
routing, and non-client decorations, while GFX owns device contexts, surfaces,
drawing primitives, fonts, and display presentation.

Moving window-management policy into a user-mode service (`WM.ELF`) over
kernel IPC (`Docs/IPC.md`) keeps policy, menus, chrome, and routing out of
ring 0, while keeping hardware presentation, clipping enforcement, and
low-level drawing in the kernel.

## Current boundary vs. target split

| Responsibility | Current location | Target location |
|---|---|---|
| Desktop, window tree, Z-order, parent/child tracking | Kernel USER (`400`–`405`, `412`–`413`, `416`) | User-mode `WM.ELF` |
| Focus, mouse capture, activation, keyboard/pointer routing, cursor position/clip/visibility | Kernel USER (`414`–`415`, `417`, `430`–`434`) | User-mode `WM.ELF` |
| Menus, menu state, accelerators, non-client chrome | Kernel USER (`418`–`426`) | User-mode `WM.ELF` |
| Window message queues (`GetMessage`, `PeekMessage`, `PostMessage`, `WaitMessage`) | Kernel USER (`409`–`411`, `427`) | User-mode `WM.ELF` + per-client port/event |
| Update regions and `BeginPaint`/`EndPaint` coordination | Kernel USER (`406`–`408`) | User-mode `WM.ELF` computes visible/dirty regions; kernel GFX enforces clip |
| Surfaces, bitmaps, DCs, `BitBlt`, `StretchBlt`, `MoveTo`/`LineTo`, `Rectangle`, `Ellipse` | Kernel GFX (`300`–`322`, `330`–`344`) | Kernel GFX |
| Font storage, glyph masks, `MeasureText`, `DrawText`, font text format | Kernel GFX (`346`–`349`, `357`–`364`) | Kernel GFX |
| Display topology, shadow surface, hardware `Present` | Kernel GFX (`350`–`356`) + display drivers | Kernel GFX + display drivers |
| Raw keyboard and pointer input delivery | Kernel raw input → USER | Kernel raw input → `WM.ELF` (exclusive input consumer) |

```mermaid
flowchart LR
    App["Application (UnDOS::GUI)"] -->|"Control: \Ports\WindowManager"| WM["WM.ELF (user mode)"]
    App -->|"Drawing: GFX syscalls"| GFX["Kernel GFX"]
    WM -->|"Surface, clip region, chrome draw, Present"| GFX
    Input["Raw keyboard / mouse"] -->|"Event / device read"| WM
    WM -->|"Input & paint notifications"| App
    GFX --> Adapter["Display driver (VGA / Cirrus)"]
```

## Proposed `\Ports\WindowManager` protocol

Following the IPC rules in [IPC and shared sections](IPC.md), port payloads are
limited to `256` bytes and carry control messages only. Larger payloads (for
example, clip-rect lists, menu templates, or shared backing surfaces if
compositing is added later) use shared sections.

### Connection and event delivery

1. Each GUI process connects to `\Ports\WindowManager` with a protocol version
   payload (`WM_PROTOCOL_VERSION`).
2. `WM.ELF` accepts the connection and returns an auto-reset wakeup event handle
   (and optionally a shared message-ring section) in the accept reply or an
   initial handshake `CallPort`.
3. Synchronous state queries and mutations (`CreateWindow`, `DestroyWindow`,
   `ShowWindow`, `MoveWindow`, `GetWindowRect`, `SetWindowText`, `SetFocus`,
   `SetCapture`, `CreateMenu`, `BeginPaint`, `EndPaint`) use `CallPort`.
4. Asynchronous notifications from `WM.ELF` to a client (`WM_PAINT`, input
   events, `WM_SIZE`, `WM_CLOSE`, `WM_COMMAND`, font-change notifications) are
   queued in a per-client shared message ring (or sent as port datagrams when
   within the 32-message queue limit) and wake the client's event.
   - *Un-verified:* whether a shared message ring per client is preferable to
     port datagrams for high-rate mouse-move coalescing. Coalescing in a shared
     ring avoids filling the 32-message port queue.
5. Client exit triggers `PortMessageTypeV1_ConnectionClosed`, allowing `WM.ELF`
   to destroy orphaned windows, release capture, restore focus, and reclaim
   clip regions without kernel USER rundown hooks.

### Surface and clipping handoff with kernel GFX

To keep applications from drawing outside their visible window area without
copying every GDI call through `WM.ELF`:

- Current constraint (verified): GFX binds each HDC to the `{pid,
  incarnation}` of the process that created it. An HDC from another process
  gives `INVALID_HANDLE` (see [Graphics](Graphics.md)). So `WM.ELF` cannot
  give a raw HDC to a client. The hand-off below must add an explicit,
  kernel-validated grant or token on top of the owner check. It must not
  remove the check. *Un-verified:* the shape of that grant (HDC grant, surface
  token, or port handle transfer) is not decided yet.
- `WM.ELF` owns the desktop surface and requests kernel GFX to create or bind a
  clipped window DC handle (or updates a kernel-held clip region attached to a
  window surface token) when window geometry or Z-order changes.
- `BeginPaint` calls `WM.ELF`, which returns the dirty rectangle and a
  kernel-validated DC/surface token (transferred via port handle transfer or
  bound by an explicit GFX capability).
- The application draws directly through kernel GFX syscalls (`300`–`362`),
  which clip against the `WM.ELF`-assigned region.
- `EndPaint` notifies `WM.ELF` (or flushes damage directly through GFX) so
  accumulated damage is presented to the display adapter.
- *Un-verified:* whether the first iteration should use direct clipped screen
  DCs (matching today's memory footprint on 8–32 MiB machines) or per-window
  offscreen backing sections. Direct clipped DCs are simpler for low-RAM x86
  targets; offscreen backing sections avoid redrawing uncovered windows at the
  cost of RAM.

## Migration phases

### Phase 1: Decouple GFX from USER internals
- Separate GFX lock ordering and DC clipping from USER's internal window structs
  so GFX can accept an explicit clip region and damage flush without calling
  back into USER.
- Expose a raw input stream/device that a single user-mode consumer (`WM.ELF`)
  can open.
- Expose the GFX cursor mechanism (`gfx::SetCursorPosition`,
  `gfx::SetCursorVisible`; kernel-internal today) through a GFX capability
  that only `WM.ELF` holds. The cursor clamp, clip, clip owner and per-thread
  display count (USER `430`–`434`) are policy and move to `WM.ELF` with raw
  input. The release of the clip when the owner process exits maps to the
  owner's `ConnectionClosed`.

### Phase 2: Introduce `WM.ELF` and `\Ports\WindowManager`
- Implement `WM.ELF` as a standalone SDK application started by `init.elf`
  before `progman.elf`.
- Implement window lifecycle, Z-order, focus, capture, non-client chrome
  rendering (via GFX), menus, and per-client message delivery over
  `\Ports\WindowManager`.
- Add a hosted test suite for Z-order, hit-testing, and clip-region math.

### Phase 3: Re-target `UnDOS::GUI`
- Switch `userspace-base/SDK/GUI` (`<windows.h>`) from USER syscalls (`400`–`434`) to
  `\Ports\WindowManager` calls while keeping the public C GUI API unchanged.
- Validate `progman.elf`, `term.elf`, `winfile.elf`, `taskmgr.elf`, `demo.elf`,
  and `fontload.elf` against `WM.ELF`.

### Phase 4: Retire kernel USER policy syscalls
- Remove kernel USER window-management state and syscalls `400`–`434` once no
  in-tree consumer depends on them.
- Keep GFX (`300`–`362`) and display drivers in the kernel.

## Risks and open questions

- **Latency on 386/486 hardware:** adding an IPC round-trip to `BeginPaint` /
  `EndPaint` and `MoveWindow` must be measured in QEMU (`-cpu 486`).
  (*Un-verified.*)
- **Crash recovery:** if `WM.ELF` exits, `init.elf` must be able to restart it
  and applications must handle a closed `\Ports\WindowManager` connection
  cleanly. (*Un-verified.*)
- **Memory budget:** per-client message rings and `WM.ELF` working set must fit
  within the 8–32 MiB target memory configurations. (*Un-verified.*)
- **System font publication:** `USER SetSystemFont [363]` currently lives in
  `usersyscall.txt`; it should move to GFX or be coordinated by `WM.ELF` during
  Phase 1/2.
