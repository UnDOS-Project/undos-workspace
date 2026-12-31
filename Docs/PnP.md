# Plug and Play

[Project overview](../README.md)

The owner's design rationale is that the NT model solved a real problem:
developers do not want ad-hoc device enumeration or manual IRQ and I/O conflict
handling, and its vocabulary is familiar to developers. This is the intent
behind the NT-inspired Plug and Play (PnP) model, not an implementation
guarantee or a claim of Windows NT compatibility.

The broader design goal is to centralize discovery, resource arbitration,
conflict handling, hotplug, and lifetime plumbing. Drivers should describe
devices and use assigned resources instead of each managing the whole problem.
The current implementation does not provide all of those goals.

## Report and bind a device

A bus or the HAL reports a Physical Device Object (PDO) with
`KE_PNP_ReportNewDevice`. Reporting attaches it to the parent device tree and
queues work; `PnPThread` calls `ProcessDevice` to perform identification and
binding asynchronously. The worker uses the PDO's explicit hardware ID or
asks its enumerating driver's `GetHardwareId` callback. Before matching, it
checks for an optional per-instance hive key under
`LocalMachine/CurrentControlSet/Enum/<instanceId>` (using `PDO->instanceId` or the enumerator's
`GetInstanceId` callback, for example `Root/COM1`,
`ISAPNP/CTL0025/12345678_00`, or `PCI/VEN_1013#DEV_00B8/00_02_0`):

- If `Disabled` is set (`"1"`, `"true"`, `"yes"`, boolean `true`, or non-zero
  `uint32`), PnP marks the PDO `Stopped` and skips binding and demand loading.
- If `Service` is set, PnP binds directly to that service (or queues a demand
  load for it) instead of consulting `CriticalDeviceDatabase`.
- If `IoPorts`, `Memory`, `Irq`, or `Dma` values are present under `LogConf`
  (or directly on the instance key), PnP builds a fixed requirements list from
  them and overrides the bus enumerator's `QueryResourceRequirements`.
- Drivers can open their device's per-instance `Device Parameters` key with
  `KE_PNP_OpenDeviceParametersKey(device)`.

When no per-instance `Service` override is set, the worker matches the hardware
ID list from most specific to least specific against registered driver names,
then falls back to `LocalMachine/CriticalDeviceDatabase` to map a hardware ID
to a service name and request a demand load.

`LocalMachine/CurrentControlSet/Enum/Root` holds all root-enumerated devices across four phases
(`Boot`, `BootFallback`, `Automatic`, `LastResort`): boot bus drivers (`bus_pci`, `bus_isa`,
`apm`, `bus_pcmcia_82365sl`) and boot legacy controllers (`DMA8237`, `FDC3F0`)
run during `Boot`, the legacy ATA channels (`ATA1F0`..`ATA168`) run during
`BootFallback`, post-boot legacy ISA devices
(`WD90C24`, `i8042`, `GAMEPORT`, `COM1`) run during `Automatic` after PnP
buses settle, and fallback entries (`VGA`) run during `LastResort`.
Boot reports the `BootFallback` entries only after the `Boot` pass is
quiescent: every boot bus and every child it enumerated (for example a PCI IDE
function) has been arbitrated, started or failed. A device that a bus enumerated
therefore gets its ranges before a Root fallback for the same hardware, and the
fallback binds only to ranges that no device owns. Both passes complete before
root-volume lookup. Each enabled
entry with a `HardwareId` becomes a PDO. PnP does the presence probe later, on
the worker, after it reserves the entry's resources (see
[Legacy probe contract](#legacy-probe-contract)). An absent entry stays as a
`Stopped` PDO.

Root bus drivers get their controller ranges from `LogConf` like other root
entries. PnP reserves the ranges before `AddDevice` and `StartDevice`, and each
driver checks its grant before it touches hardware. These entries set
`ProbePort=none`, so PnP does not read their ports for a presence probe. The defaults are below; per-machine MACHI
setup can change them.

| Entry | Driver | `LogConf` defaults |
|---|---|---|
| `0001` | `bus_isa` | `IoPorts=0x203-0x203,0x279-0x279,0xA79-0xA79` (ISA PnP read-data, address, write-data) |
| `0003` | `bus_pcmcia_82365sl` | `IoPorts=0x3E0-0x3E1` (ExCA index/data), `Memory=0xD0000-0xD0FFF` (CIS window) |

`bus_pcmcia_82365sl` reads the controller Identification register only at the
granted index port. If no 82365SL-compatible controller answers, it releases
its grant and does not start. A missing or unusable grant makes either driver
return `InvalidResource` from `StartDevice` with no hardware access. An older
hive without these `LogConf` values therefore leaves both buses stopped.

For a match, `ProcessDevice` builds the resource requirements: the per-instance
`LogConf`, or else the enumerator's `QueryResourceRequirements`. It then assigns
them through `KE_RES_AssignResources`, which handles fixed grants, aligned
ranges, `Preferred`/`Alternative` choice groups, and ordered alternative
requirement lists. Arbitration comes before any driver code. If the arbiter
refuses, the PDO becomes `StoppedConflicting` (or `Stopped` for other errors)
and PnP does not call `AddDevice`. With the grant held, PnP calls the driver's
`AddDevice` callback. If the enumerating driver provides an
`ApplyChildResources` callback, PnP calls it next so the bus can program the
granted resources into hardware (for example, `bus_isa` programs ISA PnP
logical-device configuration registers and activates the function). PnP then
calls the matched driver's `StartDevice` directly with the device object that
driver attached. The PDO retains its enumerator as `driverObject`; any FDO or
filter belongs to the driver that created it.
If the driver attaches a bus device, PnP enumerates its children. A PDO with no
matching driver remains `NotStarted`; class/device-type triggers run only when
there is no pending demand load. A pending demand load parks the PDO until the
service registers and the device is retried.

### ISA 10-bit port aliases

Many ISA cards decode only address bits 9:0. Such a card also responds at
every alias `port + n * 0x400`. A port descriptor can carry flags from
`kernel::resource_flags`. Set them with `KE_RES_SetLastDescriptorFlags` after
the `KE_RES_Add*` call. The grant keeps them in
`CmPartialResourceDescriptor::flags`.

| Flag | Set by | Meaning |
|---|---|---|
| `kPortDecode10Bit` | `bus_isa` (ISA PnP I/O descriptor with information bit 0 clear, and all Fixed I/O descriptors); `LogConf/IoDecode = 10` | The device decodes only bits 9:0. |
| `kPortPositiveDecode` | `bus_pci` (I/O BARs) | The PCI function claims the cycle before the ISA bridge, so ISA aliases do not reach it. |

Two port ranges conflict when they overlap. They also conflict when either
range has `kPortDecode10Bit`, neither range has `kPortPositiveDecode`, and the
ranges overlap modulo 0x400. The check is symmetric. Ranges without flags keep
the exact-overlap rule, and two `Shared` ranges still coexist. The flags do not
change memory, IRQ or DMA arbitration.

`LogConf/IoDecode` applies to all `IoPorts` ranges of that entry. The values
are `10` and `16`; `16` is the default. Any other value makes the `LogConf`
invalid, and PnP does not bind the device. Root entries do not set
`IoDecode` yet; the decode width of each legacy card is un-verified. The alias
behavior on physical ISA cards is un-verified until tested on target hardware.

### PCI BAR ownership and subranges

`bus_pci` reports implemented BARs as fixed, device-exclusive resources on the
PCI function PDO. I/O BARs carry `kPortPositiveDecode` (see
[ISA 10-bit port aliases](#isa-10-bit-port-aliases)). The resource descriptors retain type and range but do not
carry a BAR number. BAR-derived grants follow BAR order within each resource
type (after any synthesized legacy resources); a consumer that needs a
particular BAR must match the granted base and length against PCI device
information. A shared BAR is granted once as a whole range. A function driver
can derive channel-specific offsets within that grant, but must not reserve
overlapping subranges as independent resources. The grant remains owned by
the PDO until PnP drains the stack and releases resources after removal.
For PCI IDE bus mastering, `disk_ata` retains per-channel views into the
assigned BAR4 grant: the primary window starts at BAR4+0 and the secondary at
BAR4+8. These views do not own or release the BAR; the driver clears them when
its ATA disk children are removed, while PnP retains the full-range grant until
the PCI function stack is removed.

### PCI IDE compatibility-mode setup

The PCI IDE function is bound through its per-instance Enum key; do not add
IDE-specific layout rules to `bus_pci` or the kernel API. For example, on a
PIIX3 function at 00:01.1, setup writes:

```text
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/Service = disk_ata
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/LogConf/IoPorts =
  <live BAR4 range>,0x1F0-0x1F7,0x3F6-0x3F6,0x170-0x177,0x376-0x376
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/LogConf/Irq = 14,15
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/LogConf/IrqShare = Shared
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/Device Parameters/CompatibilityChannels = Both
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/Device Parameters/BusMasterDma = Enabled
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/Device Parameters/DmaSelfTest = 1
ControlSet001/Enum/PCI/VEN_8086#DEV_7010/00_01_1/Device Parameters/DmaSelfTestScratch = 1:0
```

Replace the example instance ID and BAR4 range with the values discovered for
the current machine. The primary and secondary compatibility port pairs and
IRQs must stay in the same order. A `LogConf` override replaces all
bus-enumerator requirements, so it must include the complete live BAR4 range
as well as each legacy channel pair to be used. `CompatibilityChannels`
(`Primary`, `Secondary`, or `Both`) names the channels that own the listed
pairs, because a port grant has no channel identity. Set it from the same data
as `IoPorts`. If only the secondary pair is listed, the value must be
`Secondary`. A missing value with a lone pair, an unknown value, or a count
mismatch makes the compatibility channels unavailable; `disk_ata` does not
guess. Compatibility IRQs are assigned only by their `LogConf/Irq` order. An
IRQ equal to the PCI function interrupt belongs to the native-mode channels
and is never given to a compatibility channel. If the remaining IRQ count does
not match the listed pairs, no compatibility channel gets an IRQ; those
channels use PIO. See [ATA channel resources](Storage.md#ata-channel-resources) for the
full rules. `disk_ata` matches grants to live BARs by base and length, not by
descriptor index. A BAR4 mismatch or
disabled PCI I/O decode prevents all BAR4 access and leaves the channels on
PIO.

The Root ATA entries (`ATA1F0`, `ATA170`) stay enabled as the fallback. They
are in the `BootFallback` phase, so the PCI function arbitrates first and owns
each listed compatibility pair. The Root entry for a pair that the PCI function
owns becomes `StoppedConflicting`; PnP does not call its driver and does not
read its probe port. The Root entry binds the channel when the PCI function is
absent, is `Disabled`, does not list that pair, or fails `StartDevice` (`bus_pci`
has no `ApplyChildResources`, so PnP releases the failed grant first). This
precedence needs the PCI function's driver (`disk_ata`) to be a `Boot` driver.
A driver that is demand-loaded later finds the ports taken by the fallback.
Set `Disabled=true` on a Root ATA entry only to remove that fallback.

`BusMasterDma` accepts only the strings `Enabled` and `Disabled`. When the
value is absent or `Enabled`, the recognized PIIX3 path can negotiate MWDMA and
the PIIX4 path can negotiate UDMA when the drive, host timing, and DMA resources
are ready. `Disabled`, any other
string, or a value that is not a string of at most 15 characters prevents
adapter acquisition and keeps production I/O on PIO. If the `Device Parameters`
key or the `BusMasterDma` value exists but cannot be opened, the controller
start fails. `DmaSelfTest=1` suppresses production DMA modes for that validation
boot and runs the DMA self-test instead.
Other controllers remain on PIO. The scratch
selector names `<channel>:<drive>` and the self-test writes only after the
selected drive's LBA 0 begins with `UNDOSDMA`. See
[ATA channel resources and modes](Storage.md#ata-channel-resources) for PRD
constraints, lifecycle behavior, validation evidence, and un-verified hardware
behavior.

## DMA adapter selection

`DmaDescription::isMaster` identifies a device that owns its DMA engine;
`width` is that engine's address width (PCI IDE uses `Width32Bit`) and
`maximumLength` is the largest single mapping. `KE_DMA_GetAdapter` searches
the device stack and parent buses first. A bus-master request never falls
back to the system ISA 8237 provider: if no bus adapter accepts it, the result
is `NotFound`. A PCI bus-master provider accepts only PCI function PDOs with
`isMaster` and 32-bit addressing.

The PCI provider returns uncached common buffers only. Its scatter/gather and
single-transfer mappings are valid only for ranges inside buffers allocated
from that adapter; arbitrary or cached caller memory is not pinned and returns
`Unsupported`. The provider enables PCI Bus Master Enable on its first adapter
reference only if it was initially clear, and clears it on the last reference
only when it enabled the bit. It releases remaining buffers and restores that
ownership state when the PCI PDO is removed.

`disk_ata` uses this provider for production I/O on compatibility-mode channels
of recognized Intel PIIX3 (`8086:7010`) and PIIX4 (`8086:7111`) IDE functions.
A channel acquires an adapter when a disk start can negotiate PIIX3 MWDMA or
PIIX4 UDMA: the drive advertises a supported mode, the channel is in
compatibility mode and has a granted bus-master BAR4 view and a safely assigned
IRQ, `BusMasterDma` is absent or `Enabled`, and `DmaSelfTest` is not set.
Native-mode channels do not acquire an adapter for production I/O and use PIO
until their runtime timing paths are validated. The channel keeps one adapter for all of its
disks. If adapter acquisition or PRD/buffer preparation fails during that disk
start, the driver releases the adapter at once. If a later step fails (host
timing or drive `SET FEATURES`), or a disk falls back to PIO after a DMA setup
failure, a channel reset, or a failed resume restore, the disk uses PIO but the
channel keeps its adapter. The driver releases channel adapters only on
controller stop, on controller start or restart, on a failed controller start,
and on controller removal after all disk children are removed. The DMA
self-test releases its own adapter when the test ends.
ATAPI devices, other PCI IDE controllers, and ISA, ISA PnP, and PC Card
channels do not acquire an adapter for production I/O and use PIO.
Each disk logs its selected mode once. A failed negotiation falls back to PIO.
See [ATA channel resources and modes](Storage.md#ata-channel-resources) for
the per-source support table and validation status. Real PIIX3 and PIIX4
hardware behavior is un-verified.

## ISA PnP resource setup

`bus_isa` isolates ISA PnP cards, reads each card's ISA PnP 1.0a Resource Data
stream, and creates one child PDO per logical device (`ISAPNP<csn>_<ldn>`). The
address port (0x279) and write-data port (0xA79) are fixed by the
specification, but `bus_isa` uses them only when both are in its PDO grant.
The read-data port comes from the grant: exactly one other granted port in
0x203..0x3FF with the low two bits set. `Isa_StartDevice` checks the grant;
without a valid grant the bus does not start, isolation does not run, and
`Isa_ApplyChildResources` refuses to program cards. Each
PDO reports its logical device EISA ID followed by any compatible EISA IDs
separated by newlines. `Isa_QueryResourceRequirements` translates the parsed
independent and dependent functions into priority-ordered alternatives for I/O
ports, IRQs, DMAs, and 24-bit/32-bit memory windows. When a driver binds to a
logical device, `Isa_ApplyChildResources` writes the granted resources to the
card's PnP configuration registers and activates that logical device. Unmatched
logical devices stay untouched. Behavior on physical ISA PnP cards remains
un-verified until tested on target hardware.

**LPT2 policy.** `bus_isa` owns 0x279 and 0xA79 as `DeviceExclusive`
full-decode ports. 0x279 is inside the LPT2 range 0x278-0x27F, and 0xA79 is
the 10-bit alias of 0x279. The ISA PnP design puts the address port on the
LPT2 read-only status port, so a legacy LPT2 card can ignore these writes
(un-verified against the specification text). UnDOS does
not use this coexistence: an LPT2 `LogConf` at 0x278-0x27F conflicts with
`bus_isa`, and the device that PnP processes second becomes
`StoppedConflicting`. On a machine with `bus_isa`, configure parallel ports at
0x378 or 0x3BC. No parallel-port driver or `Enum/Root` entry exists yet. (Linux
`isapnp` does not reserve 0x279; it reserves only 0xA79 and the read-data
port.)

## Legacy probe contract

A driver or PnP accesses a device's I/O ports, memory, IRQ or DMA only inside a
grant that PnP gave to that device's PDO, after arbitration. These rules apply:

- **Root presence probe.** For a `Root/<entry>` PDO, PnP selects a probe port:
  `ProbePort` when it is set, or else the start of the first `LogConf/IoPorts`
  range. `ProbePort=none` (or `false`) means no probe. PnP first reserves the
  entry's `LogConf` resources. Then it reads one byte from the probe port, only
  if the port is inside a granted I/O range. A read of `0xFF` means absent.
- **No access without ownership.** If the reservation conflicts, the PDO
  becomes `StoppedConflicting` and PnP does not read the port. If `ProbePort` is
  invalid, or is not inside the granted `IoPorts` (for example, the entry has no
  `IoPorts`), PnP does not read it. The device is then `Stopped`, like an absent
  device. An absent device releases its reservation. PnP does not match,
  demand-load, or bind it.
- **No driver yet.** If a present root device has no loaded driver, PnP releases
  the reservation before it parks the PDO. When the driver registers, PnP
  reserves and probes again.
- **`AddDevice` only attaches.** `AddDevice` creates and attaches device
  objects. It must not access hardware. It may query the bus interface for
  data that the bus driver keeps (for example, `kernel::pci::GetDeviceInfo`).
- **Detection belongs in `StartDevice`.** `StartDevice` runs after
  `ApplyChildResources`. A driver for a legacy register block first checks that
  the PDO grant covers that block (`kernel::resource::IsAssignedRange`), and
  returns `InvalidResource` if not. Then it detects the hardware. If detection
  fails, it returns an error (usually `NotFound`). Every other range that the
  driver accesses must also be in its `LogConf` and be checked before use. If
  an optional range is not granted, the driver must not access it. For example,
  `gfx_wd90c24` requires `0x3C0-0x3DF` and uses the BitBLT ports
  `0x23C0-0x23C3` only when the grant covers them. Otherwise it logs the
  missing range and starts without acceleration.
- **PnP unwinds failures.** PnP owns the release of the grant:
  - `AddDevice` fails: PnP releases the grant and marks the PDO `Stopped`.
  - `AddDevice` attaches no device of its own: PnP releases the grant and marks
    the stack `StoppedStartFailed`.
  - `ApplyChildResources` fails: PnP releases the grant and marks the PDO
    `Stopped`.
  - `StartDevice` fails: PnP marks the stack `StoppedStartFailed`. If the
    enumerator applied resources, PnP calls its `ReleaseChildResources`
    callback, then releases the grant. If the enumerator has no such callback,
    or the callback fails, PnP keeps the grant, because the hardware can still
    decode it. Without an apply step (root PDOs), PnP releases the grant.
  - A driver can also call `KE_RES_ReleaseResources(pdo)` on failure. The call
    is idempotent.
- **Fallback.** A released grant lets a later device take the range, for
  example the `VGA` `LastResort` entry after `WD90C24` detection fails.
- **Retry after a conflict.** PnP keeps a list of `StoppedConflicting`
  devices with their requirement windows: every value each descriptor of each
  alternative can take. When the resource manager drops a grant that existed
  (`KE_RES_ReleaseResources`, or a re-assignment in `KE_RES_AssignResources`),
  it gives the released ranges to PnP after it drops its lock. PnP queues a
  listed device once on the PnP worker only if a released range collides with
  one of its windows, with the arbiter rules: same type, an overlap or an ISA
  10-bit alias, and not both `Shared`. A release of an unrelated range does not
  retry the device. PnP drops a device that is gone, that removal has claimed,
  or that is no longer `StoppedConflicting`. The retry sets the device to
  `NotStarted` and runs the full `ProcessDevice` path again: the `Disabled`
  check, the root probe, and arbitration. A device that is now `Disabled`
  becomes `Stopped`. A device that still conflicts goes back on the list and
  waits for the next colliding release, so a persistent conflict does not cause
  a loop. If two contenders wait for the same range, the first one that PnP
  processes gets it. PnP records the releases that occur while an arbitration
  is in progress, so a colliding release between a failed arbitration and the
  park is not lost: PnP queues the device at once.
- **Removal.** If removal claims the stack before `Starting`, PnP does not call
  `StartDevice`. Removal releases the grant after the stack drains.

`bus_isa` implements `ReleaseChildResources` by writing `Activate=0` for the
logical device. `bus_pcmcia_82365sl` disables the child's I/O windows and IRQ
routing. Both are un-verified on physical hardware.

Known limits (not fixed):

- The default probe (first `IoPorts` start) can have side effects on some
  devices (for example, a read of `0x60` or `0x3F8` can consume a pending
  byte). The probe now only runs on an owned range. Its effect on physical
  hardware is un-verified.

## Stack and start devices

PDO and Functional Device Object (FDO) describe roles in the current device
stack. Both use `KDevice`; `attachedDevice` and `lowerDevice` link devices in
the stack. `KDeviceBus` adds child enumeration. `AddDevice` commonly creates an
FDO and attaches it above the PDO. Device extensions hold per-device state.

```mermaid
sequenceDiagram
    participant Reporter as Bus or HAL reporter
    participant Queue as PnP queue
    participant Worker as PnP worker
    participant Driver as Matched driver
    participant Enumerator as Enumerating driver
    participant RM as Resource Manager
    participant PDO
    participant FDO as FDO or filter
    participant Interest as Interested driver
    Reporter->>Queue: attach PDO to parent and enqueue work
    Queue->>Worker: wake and dequeue
    Worker->>PDO: read hardware ID, check Disabled
    opt Root PDO with a presence probe
        Worker->>RM: reserve LogConf resources
        alt conflict
            Worker->>PDO: StoppedConflicting, no probe
        else granted
            Worker->>PDO: read probe port only if inside the grant
            opt absent or port not granted
                Worker->>RM: release grant
                Worker->>PDO: Stopped
            end
        end
    end
    Worker->>Driver: exact registered-name match
    alt matched driver
        Worker->>Enumerator: QueryResourceRequirements(PDO) (no LogConf)
        Worker->>RM: assign resources to PDO (fixed, ranges, alternatives)
        alt conflict
            Worker->>PDO: StoppedConflicting, AddDevice not called
        else granted
            Worker->>Driver: AddDevice(PDO), attach only
            Driver->>FDO: create and attach device object
            opt enumerator implements ApplyChildResources
                Worker->>Enumerator: ApplyChildResources(PDO)
            end
            Worker->>Driver: StartDevice(FDO), check grant then detect
            alt start failed
                opt resources were applied
                    Worker->>Enumerator: ReleaseChildResources(PDO)
                end
                Worker->>RM: release grant (kept if routing cannot be reverted)
                Worker->>PDO: StoppedStartFailed
            else started
                opt FDO is a bus
                    Worker->>Queue: enumerate and queue child PDOs
                end
                Worker->>Interest: Started notification and device-type trigger
            end
        end
    else no direct match
        Worker->>Worker: CriticalDeviceDatabase lookup
        alt service mapping found
            Worker->>Queue: park PDO and request service load
            Worker->>PDO: keep NotStarted
        else no service mapping
            Worker->>PDO: keep NotStarted
            Worker->>Interest: run class/device-type triggers
        end
    end
```

## Device-type interests and limits

A driver can register interest in a device type. When a device starts,
`TriggerDeviceInterest` attaches each interested driver as an upper filter
with its `AddDevice` callback and starts it. VolMgr uses
`KE_PNP_RegisterDeviceInterest` to attach to Disk devices and produce Volume
PDOs.

The current implementation uses direct callbacks rather than an IRP dispatch
pipeline. Its Resource Manager arbitrates fixed grants, aligned ranges, choice
groups, and ordered alternatives while detecting conflicts, but it does not
rebalance already-assigned devices or establish hotplug and compatibility
guarantees. PnP matching uses an exact string comparison, and device-type
interests are simple upper-filter triggers. These are implementation contrasts,
not a complete comparison with Windows NT.

## Device lifetime and removal rundown (proposed)

`KDevicePtr` remains a borrowed pointer. Copying it does not keep a device
alive, and a topology snapshot made of `KDevicePtr`s does not protect its
members after the topology lock is released. Device identity is not a
substitute for either ownership or removal synchronization.

The lifetime model should add a separate owning `KDeviceRef` backed by a
stable control block. Strong references keep the device record alive; weak
references can only be promoted through the control block, never by
dereferencing a possibly freed `KDevice`. Device creation returns an owning
reference, and PnP retains one for each published devnode. Open device streams,
queued PnP work, and removal transactions retain strong references as well.
Parent/child and filter-stack edges remain weak to avoid ownership cycles.
Topology snapshots that are used after unlocking must promote their members
while holding the topology lock. Existing borrowed APIs remain valid only
where the caller independently guarantees device lifetime.

A retained record may become a tombstone after removal: it preserves enough
identity and name data for existing streams to close safely, but it no longer
has a driver callback association, extension, or usable hardware resources.
Streams opened before removal retain this record; their next operation fails
with `DeviceNotReady`. A namespace object is only a weak link. Opening it must
promote a strong reference and confirm live admission atomically with removal.

Device lifecycle is independent of `KPnpState` and is monotonic:
`Starting -> Live -> Removing -> Removed`. A callback lease pins its device and
increments an atomic closed-bit/in-flight-count gate only while admission is
open. Closing the gate prevents new leases; existing leases keep the callback
and its device record valid until they leave. All synchronous driver callbacks
(`Read`, `Write`, media query, flush, and device control) used this path;
they are now removed. Async flights retain their device acquisition until
notification.
Forwarding to another stack device requires a separate lease for that target.

Removal is a two-phase transaction. An authorized PnP or scoped enumerating
bus caller begins it; there is no user-mode removal capability. Under the IO
topology mutex, the transaction captures owning references for the target
stack and descendant subtrees, closes admission for all affected devices,
blocks new attachments/enumeration into the retiring subtree, and unpublishes
their names. It then releases the topology mutex before calling drivers or
waiting. Teardown runs on a passive-context worker and returns a waitable
completion handle. Descendants quiesce before their bus parent; stack layers
are removed in reverse recorded successful-start order, not an inferred
current traversal order. The existing synchronous removal entry point can
remain only as a wrapper for a known-preemptible caller outside locks needed
by callbacks. ISR, callback, and lock-held contexts must not block; they may
initiate asynchronous removal only when initiation is safe.

After admission closes, `QuiesceForRemoval` asks the driver to stop workers,
mask or disconnect producers, and wake or cancel its driver-owned work.
Removal then drains admitted I/O and every registered device-owned producer
before calling `RemoveDevice` to release extensions and hardware state. This
includes interrupt registrations, DPCs, event callbacks, and workers. Interrupt
registrations must be associated with their device, and asynchronous
driver-owned producers must register against a device rundown scope. A stuck
callback leaves completion pending; timeout never authorizes forced freeing.
The [async IO manager contract](WritingADriver.md#async-io-manager-contract)
defines flight retention and optional cancellation. `CompleteStackRemoval`
implements the I/O part of this order: close admission, then
`kernel::io::QuiesceForRemoval` for each stack device (top first), then the
rundown wait, then `RemoveDevice`. If every `RemoveDevice` of the stack
succeeded, `kernel::io::RundownProducers` then stops the registered producers
and disconnects the interrupts that the drivers left, and the resources are
released. Producer rundown runs after `RemoveDevice`, not before it as the
text above proposes: a bus driver removes its children inside its own
`RemoveDevice`, and the children's I/O still needs the bus workers. See
[Producers](WritingADriver.md#producers). It is covered by hosted tests;
behavior on real hardware is un-verified. Only interrupts and
`DriverRequestQueue` workers are registered; other driver threads and timers
are not yet. Drivers without cancel support must complete naturally; this
does not permit forced retirement.

Removable-device owners must wait for removal completion before releasing
shared bus resources. Resource release occurs exactly once, after producer and
callback rundown. Driver-image leases are separate from device references;
image unloading remains disabled until every callback and producer source is
proven drained. In particular, inventory and migrate existing producers such
as the i8042 worker before claiming safe removal.

This is a proposed contract, not behavior currently provided by the kernel.
The implementation must first verify atomic ordering and wait legality at each
callback/IRQL context, and inventory all device-owned asynchronous producers.
Validation should exercise stream-open versus unpublish, lease admission versus
gate close, retained streams, snapshot promotion versus detach, child-first
and reverse-start teardown, concurrent attach/rescan, producer rundown,
exactly-once resource release, and removal during media changes.

## See also

- [PnP manager](../kernel/Components/PnP/src/pnp_manager.cpp)
- [PnP interfaces](../kernel/API/include/kernel/pnp.hpp)
- [Device definitions](../kernel/API/include/kernel/device.hpp)
- [Driver callbacks](../kernel/API/include/kernel/kobject/KDriverObject.hpp)
- [Resource definitions](../kernel/API/include/kernel/resource.hpp)
