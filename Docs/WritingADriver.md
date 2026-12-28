# Write a driver

[Project overview](../README.md)

This guide describes the current source-level contract for a kernel PnP driver.
Drivers are not yet stable; the example remains **TODO** and this document is
an orientation, not a ready-to-copy driver template.

## Minimal contract

Build the image with the `add_driver` CMake helper. Define the `DriverEntry`
function with `UNDOS_DRIVER_ENTRY`. For a PnP driver, install an `AddDevice`
callback during entry for devices it handles. `StartDevice` is called after the
resource grant when a matched device needs start-time initialization. The
registered driver's name must exactly match the device hardware ID supplied by
the PDO or its enumerator.

`AddDevice` normally creates a device object, attaches it above the PDO, and
stores per-device state in its device extension. `AddDevice` must not access
hardware: detect the device in `StartDevice`, after PnP has granted the
resources (see [Legacy probe contract](PnP.md#legacy-probe-contract)). Provide read, write, or other
I/O callbacks only when the device requires them. The file-system driver is a
different service: `fs_fat` registers filesystem callbacks and does not bind to
each Volume PDO as a PnP driver.

## Async IO manager contract

Current state (`Kernel/Components/IO/src/io_async.cpp`):

- Device I/O has one dispatch path: async. `KDriverObject` has only the
  `ReadAsync`, `WriteAsync`, `GetMediaInfoAsync`, `FlushAsync`,
  `DeviceControlAsync`, `CancelIo`, and `QuiesceIo` I/O handlers. The old
  synchronous `Read`, `Write`, `GetMediaInfo`, `Flush`, and `DeviceControl`
  fields are removed.
- `KE_IO_ReadDevice`, `KE_IO_WriteDevice`, `KE_IO_GetMediaInfo`,
  `KE_IO_FlushMedia`, and `KE_IO_ControlDevice` are blocking adapters. Each
  submits an async flight and waits for its notification. They return
  `InvalidState` on the completion worker thread, because a wait there
  deadlocks all notifications. Without a completion worker (hosted tests), the
  waiter drains notifications inline.
- `IoCompletionFn` receives a caller cookie as its first argument. Every
  `KE_IO_*Async` call takes the cookie as its last argument. The IO manager
  keeps the cookie in the flight slot and does not read it.
- Submission, `KE_IO_Complete`, notification, and slot recycling are
  implemented for read, write, media information, flush, and control.
- The flight table starts with 64 built-in slots. During boot, after the
  configuration manager opens `LocalMachine` and before boot drivers load,
  `kernel::io::ConfigureFlightTable()` reads the UInt32 value
  `CurrentControlSet/System/IO/FlightSlots`. If the value is present, the
  table is replaced once with that number of slots (16 to 1024). A missing
  value keeps 64. A value out of range, or a table that stays busy, keeps the
  current table and is logged. The size does not change after this point.
  The new slots start after the highest old generation, so an old handle
  stays stale. A full table rejects submission with `ResourceLimitExceeded`.
  A slot whose generation reaches its limit is retired and is not used again.
  A forwarded request uses two slots (parent and child).
- `kernel::io::InitFlights()` starts one completion worker thread. The kernel
  calls it from `main.cpp` before PnP starts. Before that call, a valid
  submission returns `NotInitialized`. An initialization failure panics.
- The completion worker calls all caller callbacks, one at a time. A callback
  must not block on I/O. A callback that blocks on another flight blocks all
  notifications (deadlock).
- `KE_IO_Complete` clamps a byte count above the request buffer size. If the
  status is success, it changes the status to `DeviceError`.
- `KE_IO_CancelAsync` on a flight that is not yet dispatched, or whose
  dispatch call has not returned, returns `Deferred`. The IO manager records
  the request and calls `CancelIo` when the dispatch call returns, if the
  flight is still not complete. A driver without `CancelIo` returns
  `Uncancellable`; the flight completes naturally.
- `CancelIo` receives the request (`BaseAsyncIoRequest&`), not only its
  handle. The request stays valid for the duration of the call. A forwarding
  driver can keep the child handle in `BaseAsyncIoRequest::forwardedTo`.
- `KE_IO_QuiesceDeviceAsync` is implemented. See
  [Cancel, quiesce, and remove](#cancel-quiesce-and-remove).
- Media information and optional control byte-count outputs are cleared
  before device acquisition.
- Bus configuration access (for example PCI configuration space) is not device
  I/O. It uses `KDriverObject::BusControl`, which is not gated by device
  admission. A child `RemoveDevice` can still use its bus interface. This is
  similar to the Windows `BUS_INTERFACE_STANDARD`.

### Driver helpers

`kernel/io.hpp` provides inline adapters for a driver whose transfer routine
is short and does not need a queue. `kernel::io::ReadInline<Fn>`,
`WriteInline<Fn>`, `GetMediaInfoInline<Fn>`, `FlushInline<Fn>`, and
`ControlInline<Fn>` call a routine with the old synchronous signature, then
call `KE_IO_Complete`. The dispatch call blocks for the duration of the
routine, so cancellation of that flight stays `Deferred` until it returns.

`kernel/io/request_queue.hpp` provides `kernel::io::DriverRequestQueue`. It
is a FIFO with one worker thread. The driver keeps one queue for each unit
that can transfer by itself: `disk_ata` has one queue per channel, so the two
channels transfer at the same time; `disk_fdc` has one queue per controller,
because the controller runs one drive at a time. Dispatch only queues the
request (`QueueRequest<Resolve, ReqT>`, where `Resolve` finds the queue of the
device); the worker runs the existing blocking transfer routine and calls
`KE_IO_Complete`. The worker is separate from the completion worker. FIFO
order keeps a flush behind the writes before it.

- `Start(owner, process)` registers the worker as a producer of `owner` (see
  [Producers](#producers)) and starts the thread. Call it before the child
  devices that use the queue are reported. If no thread can start (hosted
  tests), the queue stays inline and requests run on the dispatching thread.
- `Stop()` runs the queued requests, stops the thread, and waits for its
  exit. After `Stop`, a submission completes with `DeviceNotReady`. A bus
  driver calls `Stop` in its `RemoveDevice`, after its children are removed.

### Producers

A producer is driver work that runs outside device I/O admission: a worker
thread, a timer, or a DPC. `KE_IO_RegisterProducer(device, producer)`
records a `KDeviceProducer` against its device. `producer.stop` must stop the
work and wait until no code of the producer runs. The driver should stop and
unregister (`KE_IO_UnregisterProducer`) its producers in `RemoveDevice`.
Registration fails with `DeviceNotReady` after the device rundown starts.

`KE_IO_ConnectInterrupt(device, ...)` records the interrupt against `device`
without a separate call. `KE_IO_DisconnectInterrupt` removes the record.

After a successful removal of a stack, PnP calls
`kernel::io::RundownProducers` for each device, before it releases the
resources. It stops each producer still registered and disconnects each
interrupt still connected, and logs each one as a driver defect. This runs
after `RemoveDevice`, not before: a bus driver removes its children inside
its own `RemoveDevice`, and their I/O still needs the bus workers. After a
failed removal, nothing is stopped and the resources stay reserved.

Only the `DriverRequestQueue` workers and interrupts are registered today.
Other driver threads and timers (i8042 pump, gameport poll, pcmcia, apm,
FDC motor timer) do not register yet (un-verified that each one stops in its
`RemoveDevice`). Generic `KE_DPC_Register` is not used by any driver.

Status: hosted tests cover inline completion, delayed completion, stale
handles, deferred cancel, scoped quiesce, removal quiesce, blocking adapters,
VolMgr forwarding and cancel, flight table resize, producer rundown, and the
inline and stopped queue states. A QEMU boot (PIIX3 and PIIX4 IDE) reads
through the ATA channel workers. The worker `Stop` path, FDC, serial, and
audio dispatch on real hardware are un-verified.

### Contract

`BaseAsyncIoRequest` contains the request kind, full generation-checked
`IoFlightHandle`, target device, and request flags. It contains no caller
callback. Only the IO manager stores `onComplete` in its flight record.
The handle's context is an optional grouping key; an invalid context does not
make a flight invalid. This design does not yet provide context allocation,
late waits, or a result-retention API.

### Submit read, write, media, flush, and control

`KE_IO_ReadDeviceAsync`, `KE_IO_WriteDeviceAsync`,
`KE_IO_GetMediaInfoAsync`, `KE_IO_FlushMediaAsync`, and
`KE_IO_ControlDeviceAsync` use the same internal submission sequence:

1. Validate the arguments and flags, acquire the device through the admission
   gate, and check the driver's matching async handler.
2. Reserve a stable slot and construct the typed payload. Transfer the device
   acquisition into the flight. Store the caller callback only in the slot.
3. Assign the full handle, retain a dispatch reference, then publish the
   initialized flight under the flight-table lock.
4. Release the lock and call the driver. Release the dispatch reference when
   the call returns. Never use the payload after dropping that reference.

An error before publication rejects submission without a callback. After
publication, submission returns a valid handle even if the operation fails
inline. Driver dispatch returns `void`; every result, including validation and
queue errors, goes through `KE_IO_Complete(request.handle, status, bytes, flags)`.
Drivers must copy the handle before completion and must not use the payload
after an asynchronous completion call.

A zero-length read or write is still an accepted flight with a valid handle.
The IO manager completes it without driver dispatch; an empty span can have a
null data pointer. A missing flush handler also completes an accepted flight
with success after device admission. Other missing handlers reject submission
with `Unsupported`. Neither special case bypasses the completion machinery.
Flush ordering must include preceding writes in the driver's serialized queue;
priority must not move a flush ahead of those writes.

### Complete and notify

`KE_IO_Complete` checks the full handle and claims completion once under the
flight-table lock. It records status, bytes, and flags, then schedules thread
context notification without allocation or blocking in an ISR/DPC completion.
Duplicate completions are diagnosed; stale handles cannot affect a reused slot.
All slot access needs a lock or retained reference; the atomic state alone
does not protect payload lifetime.

Notification waits for dispatch and cancellation calls on the flight to exit.
It writes control `outTransferred` from the recorded byte count, then invokes
the caller callback outside IO locks. The callback can run before submit
returns. Caller buffers and output structures remain valid until notification;
the driver must finish all access to them before calling `KE_IO_Complete`.
The IO manager validates byte counts against the request's buffer size before
notification. ISR/DPC origin flags describe the completion source, not the
callback execution context.

Keep the slot, device acquisition, and callback record until notification
returns. Only then destroy the payload, release the acquisition, and recycle
the slot with a new generation. Do not reuse an identity on generation wrap.
A callback must not wait for removal or quiescence of its own device.

The callback receives the result; a reusable slot is not a late-wait result
store. A blocking adapter must register its completion state before submission
and keep that state alive until the callback finishes. An inline callback must
not depend on a handle assignment performed after submit returns.

### Cancel, quiesce, and remove

`KE_IO_CancelAsync` finds the full handle and retains a cancellation-call
reference before invoking optional `CancelIo` outside the table lock.
Cancellation is advisory. Without a handler, return `Uncancellable` and wait
for natural completion. `CancelledNow` requires completion through
`KE_IO_Complete`; `CancellationSent` leaves completion pending. Cancellation
does not release a buffer still used by DMA. A cancel request that arrives
before the dispatch call returns gives `Deferred`; the IO manager calls
`CancelIo` after dispatch has established driver ownership.

`KE_IO_QuiesceDeviceAsync` closes admission for the specified device/context
scope, invokes optional `QuiesceIo` with an `IOQuiesce` payload, requests
cancellation of matching flights, then drains flights and their notifications.
`IOQuiesce::scope` is separate from its own completion handle. The driver
completes quiesce when its scoped producers stop; the IO manager separately
waits for other flights. The quiesce flight and its retention are excluded
from its drain. Admission remains closed; reopening for resume is outside
this v1 design. Scoped draining alone does not permit device removal.
The IO manager keeps up to 32 closed scopes; a full table returns
`ResourceLimitExceeded`. Closed scopes are cleared only by removal quiesce.
Closure is checked when a flight is published under the flight-table lock, so
a submission that acquired the device before closure cannot publish after the
drain observes zero.

PnP removal closes the whole device gate, then uses an internal retained
removal transaction to dispatch quiesce without ordinary reacquisition.
The order is close gate, quiesce/cancel, drain flights, `RemoveDevice`,
producer rundown, then resource release. PnP implements this order in
`CompleteStackRemoval` (`kernel::io::QuiesceForRemoval`, top of the stack
first). Missing cancel support does not block
v1 migration, but missing quiesce support is safe only when the driver has no
producers that need stopping before the drain. A timeout never permits forced
resource release.

Forwarding uses a child flight with its own target acquisition and parent
handle. Child notification completes the parent after translation of results.
Cancel the child when parent cancellation is requested. If the lower device's
gate closes before child admission, complete the parent with the admission
error; do not bypass the lower gate. VolMgr forwards this way: the parent
request is the child cookie, and `forwardedTo` keeps the child handle.
`VolMgr_CancelIo` cancels the child and returns `CancellationSent`; the child
completion then completes the parent with the `Cancelled` flag. If the child
already finished, it returns `NotFound`.

## Match and attach

`FindDriverForHardwareId` matches the registered driver name exactly, and
`ProcessDevice` calls `AddDevice` with the PDO after the Resource Manager has
granted the PDO's resources. If arbitration fails, PnP does not call
`AddDevice`. The callback may create an FDO
and attach it to the device stack. The `KDevice` object and its extension
provide the current device state. Keep mutable state per device when one driver
can own more than one device.

Use `KObjectPtr<KDriverObject>` for retained driver-object ownership.
`KDevicePtr<T>` is currently non-owning and does not keep a device alive.
Use `VirtualAddress` and `PhysicalAddress` to distinguish address spaces;
neither owns memory. See
[kernel memory and ownership](Development.md#kernel-memory-and-ownership)
before retaining a device reference or converting an address to a raw pointer.

## Resources and per-device state

An enumerating driver may provide resource requirements through
`QueryResourceRequirements` before binding. PnP passes those requirements to
the Resource Manager, which arbitrates fixed grants, aligned ranges, choice
groups, and alternative lists for port, memory, interrupt, and DMA resources
while rejecting conflicts. If the enumerating bus driver provides
`ApplyChildResources`, PnP calls it after `AddDevice` so the bus can program
the granted resources into hardware before `StartDevice` runs. A bus that
provides `ApplyChildResources` should also provide `ReleaseChildResources`. PnP
calls it when `StartDevice` fails, before it releases the grant; without it, PnP
keeps the grant reserved. `StartDevice` reads the assigned descriptors, checks
that they cover every register block it uses (for example with
`kernel::resource::IsAssignedRange`), and only then detects and initializes the
hardware. If detection fails, return an error: PnP releases the grant so a
fallback device can use it. For
example, `serial_uart` stores its I/O base and IRQ in an extension and reads
assigned resources, with defaults in this implementation. For PCI devices,
resource descriptors do not identify their BAR number: match a grant's base
and length against live PCI device information instead of assuming that a
descriptor index equals a BAR index. See
[PCI BAR ownership and subranges](PnP.md#pci-bar-ownership-and-subranges).
ATA's legacy channel descriptors have a fixed order; see
[ATA channel resources](Storage.md#ata-channel-resources).

### DMA adapter contract

Use `KE_DMA_GetAdapter` with a `DmaDescription` that matches the device. Set
`isMaster` when the device owns its DMA engine; set `width` to the engine's
address width and `maximumLength` to its largest single mapping. Bus-master
requests do not fall back to the system ISA 8237 adapter. A bus driver must
provide a matching adapter or the request fails.

The PCI bus-master provider in this tree supports 32-bit engines and uncached
common buffers. Its mappings and scatter/gather lists accept only ranges
within those adapter-owned common buffers, not ordinary cached or caller
memory. It owns Bus Master Enable only when it sets the bit, then restores it
when the last adapter reference is released. PCI cache coherence remains
un-verified on target hardware; do not enable a transfer mode until the
controller and device negotiation have been validated.

For PCI IDE bus mastering, use the driver's granted BAR4 view only when the
live PCI BAR and granted range match and PCI I/O decode is enabled. Build PRDs
only from adapter-owned common buffers, keep the table four-byte aligned
within a single 64 KiB boundary, split data entries at 64 KiB boundaries, and
place EOT on the final entry. Connect and acknowledge the device interrupt
before clearing `nIEN`; restore `nIEN` on every completion and recovery path.
See the PCI IDE lifecycle and validated modes in
[ATA channel resources](Storage.md#ata-channel-resources).

## Build registration

Add the driver directory to `drivers/CMakeLists.txt` and call
`add_driver(target sources...)` from that directory's `CMakeLists.txt`. The
helper embeds the `.driver_name` metadata used by the loader. It links the
image with `drivers/driver.ld`, which sets `DriverEntry` as the entry
point and places the driver image in the kernel virtual range. This is a kernel
driver layout, not an application linker script. The driver artifact manifest
controls which driver images are staged into the system image.

```mermaid
flowchart LR
    CMake[add_driver target] --> Entry[DriverEntry]
    Entry --> Callbacks[Install DriverObject callbacks]
    Report[Reported PDO and hardware ID] --> Match[PnP exact match]
    Match --> Assign[Resource assignment]
    Assign --> Add[AddDevice creates or attaches FDO]
    Add --> Apply[Bus ApplyChildResources]
    Apply --> Start[StartDevice checks grant, then detects]
    Start --> State[Per-device context and I/O]
    Callbacks --> Match
```

## Example (TODO)

A stable end-to-end example is **TODO**. For current patterns, inspect
`disk_fake` for an attached disk device with context, `bus_isa` for child
enumeration and resource requirements, and `serial_uart` for assigned-resource
lookup in `StartDevice`. These files illustrate current implementation, not a
stable public driver ABI.

## See also

- [Driver entry declaration](../kernel/API/include/kernel/__core.hpp)
- [Driver object callbacks](../kernel/API/include/kernel/kobject/KDriverObject.hpp)
- [Device definitions](../kernel/API/include/kernel/device.hpp)
- [Resource definitions](../kernel/API/include/kernel/resource.hpp)
- [Driver CMake helper](../kernel/cmake/AddDriver.cmake)
- [Driver linker layout](../drivers/driver.ld)
- [Fake disk driver](../drivers/disk_fake/fake_disk.cpp)
- [ISA bus driver](../drivers/bus_isa/isa.cpp)
- [Serial driver](../drivers/serial_uart/serial.cpp)
