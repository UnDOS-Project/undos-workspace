# Storage

[Project overview](../README.md)

UnDOS uses two storage paths during startup. The early path reads files needed
to load boot drivers. After device discovery, the native disk stack exposes
volumes, and the kernel mounts the selected volume as the root filesystem.

## Read the early boot volume

Before loading boot drivers, the kernel uses `root=UUID=XXXX-XXXX` to select
one BIOS-visible FAT12, FAT16, or FAT32 volume. The HAL obtains the hard disk count from BIOS
INT 13h and reads the reported disks. The early reader checks primary MBR
partitions, GPT entries, and unpartitioned FAT volumes. The GPT entry array
must fit in 16 KiB, and partition sectors must fit in the 32-bit LBA range.
It stops on a missing or duplicate ID, a disk read failure, or an extended
MBR partition. It does not scan logical partitions. The selected volume must
use 512-byte sectors.

`init_boot_device_volume()` mounts a synthetic `BootDeviceVolume` at `/`.
The early FAT reader provides read-only 8.3-style paths through BIOS sector
reads. FAT32 volumes with an active FAT use the selected copy and must use
filesystem version 0. Directory chains are limited to 4096 clusters; long
filenames are not supported by this reader.
This early volume is not a PnP disk or a partition discovered by VolMgr.
After boot drivers load, the native root replaces its `/` mount.

The early filesystem accumulates paths as directory nodes during lookup.
Its `CreateHandle` callback validates and loads the complete file, then sets
the node type to `File` and its size to the loaded byte count. The callback
can update node metadata before VFS checks the type for reads and seeks.

## Follow disk I/O

A disk driver exposes a disk device. VolMgr registers interest in Disk
devices. When a disk appears, `VolMgr_AddDevice` attaches a filter and
`VolMgr_StartDevice` parses the disk's MBR or GPT partition table. It reports a
Volume PDO for each partition. Each volume carries its parent disk and a byte
range. Volume reads and writes translate the volume-relative offset into a
disk-relative offset and submit a child async flight to the disk. The child
completion completes the volume request. Cancelling the volume request
cancels the child. `disk_ata` queues each request to the worker thread of the
disk's channel, and `disk_fdc` to the worker of its controller
(`kernel::io::DriverRequestQueue`). The worker runs the existing transfer
routine. The two ATA channels transfer at the same time. The channel lock
still serializes the registers, and FIFO order keeps a flush behind earlier
writes. The controller `RemoveDevice` stops its workers after its disks are
removed. Completion is
still polled inside the transfer routine, not interrupt-driven.

`DriverEntry` in `fs_fat` registers the `FAT` filesystem and its
`FAT_MountVolume`, `FAT_ProbeVolumeId`, and VFS callbacks before root selection.
FAT is not PnP-bound to each Volume PDO. Root selection chooses a volume, then
the kernel asks FAT to mount it. VFS resolves paths through the longest
matching mount point.
`KE_VFS_OpenFile` delegates path lookup and handle creation to that mount's
filesystem; VFS read and write operations call the filesystem's callbacks.

```mermaid
flowchart LR
    subgraph Early[Early boot file path]
        BIOS[HAL BIOS boot-device reads] --> Mini[Early FAT reader]
        Mini --> Boot[BootDeviceVolume]
        Boot --> Temp[VFS temporary /]
    end
    subgraph Native[Native disk path]
        Disk[disk function device] --> VolMgr[VolMgr filter]
        VolMgr --> Vol[Volume PDO]
        Vol --> Select[root selector]
        Fat[FAT filesystem registration] --> Probe[FAT volume serial probe]
        UUID[root=UUID] --> Probe
        Probe --> Select
        Select --> Mount[VFS mount object]
        Mount --> Access[path lookup and read]
        Vol -. volume read/write: translated offset to parent disk .-> Disk
        Mount -. delegates to .-> Fat
    end
```

## ATA channels

`disk_ata` drives one ATA channel for legacy, ISA and PC Card channel PDOs;
one PCI IDE function can expose its primary and secondary channels in native
or compatibility mode. ATA disks use LBA28 when the drive advertises a usable
LBA28 sector count. If not, a valid current or default CHS geometry enables
PIO-only access; CHS PIO batches stop at each track boundary. A disk without
either usable LBA28 capacity or valid CHS geometry is reported as not ready.
Production MWDMA is enabled for LBA28 disks on a compatibility-mode channel of
the Intel PIIX3 IDE function (`8086:7010`); production UDMA is enabled on the
Intel PIIX4 IDE function (`8086:7111`). Both require a granted bus-master BAR4
channel, a safely assigned channel IRQ, a usable DMA mapping, and a
drive-advertised mode. The driver programs PIIX3 IDE timing registers for
MWDMA0-2 and PIIX4 UDMA timing registers for UDMA0-2, selecting the highest
common supported mode. Native-mode channels use PIO until their runtime timing
paths are validated. The PCI IDE programming-interface bus-master bit
advertises BM-DMA only; it is not a standard UDMA capability signal. Other PCI
IDE controllers, legacy, ISA, and PC Card channels use batched PIO unless a
compatible host path is implemented and validated. Setup failure leaves or
returns the disk to PIO; uncertain DMA batches are not retried.

MWDMA and UDMA commands are bounded to 128 sectors per batch by the DMA buffer
and PRD limits. LBA28 PIO reads and writes use ordered multi-sector commands, up to 256
sectors; CHS PIO batches stop at track boundaries. Partial-sector writes use
read-modify-write. A successful write means
that the ATA command completed; it does not mean that cached data is durable.
The driver does not flush after each write. An explicit device `Flush`, used by
`SyncFile` or `Sync`, sends `FLUSH CACHE` while serialized with other channel
I/O. A drive that aborts this command is treated as having no write cache;
other flush errors are returned. This explicit sync is the driver's durability
boundary, but it does not make FAT operations atomic or crash-safe.

### ATA channel resources

Legacy, ISA and PC Card channel PDOs report resources in this order.
`Ata_StartDevice` refuses the channel, without probing, if the order or
lengths are wrong. PCI IDE controllers use their assigned BAR grants matched
against PCI device information instead of this two-port ordering.

| Descriptor | Contents | Length |
|---|---|---|
| Port 0 | Command block (data through status/command) | at least 8 |
| Port 1 | Control block (device control / alternate status); in PCI native mode, BAR1+2 or BAR3+2 | at least 1 |
| Interrupt 0 | Channel IRQ | optional for PIO, because I/O is polled; necessary for MWDMA and UDMA |

A port range must not extend past 0xFFFF. A channel without a control block is
refused, because the driver needs SRST to reset it. On ISA, `bus_isa` reports
Port(cmd, 8), Port(ctrl, 1) and a Shared IRQ. The Resource Manager refuses a
second exclusive claim on the same ranges with `ResourceConflict`.

At start, the driver resets the channel. It holds SRST for two observed
timer ticks, writes 0x02 to the control register (nIEN set, drive interrupts
off), and waits two more ticks before it polls status. If the clock is stopped,
the driver marks the channel unusable instead of trusting an unproven reset.
Error recovery uses the same reset. If the status register reads 0xFF
(floating bus) or 0x00 after drive select, the probe reports "No device"
without issuing IDENTIFY.

For PCI IDE, `disk_ata` identifies each granted BAR by matching its base and
length to live PCI device information. It does not use a resource index as a
BAR number. A native channel uses its command/control BAR grants; a
compatibility channel uses the remaining port grants as ordered command and
control pairs from the per-instance `LogConf`. The control register is at the
control BAR+2 in native mode.

PnP grants do not carry a channel identity, and `disk_ata` does not infer the
channel from a port address. The compatibility pairs go to the channels that
`Device Parameters/CompatibilityChannels` names, in ascending channel order.
If the value is absent, the pairs go to every channel that the PCI Programming
Interface reports in compatibility mode. Thus, a mixed-mode function needs no
value. When only one of two compatibility-mode channels has a pair, the value
is necessary. For example, a function with both channels in compatibility mode
and only the secondary pair granted must set `CompatibilityChannels=Secondary`.
That channel then keeps index 1, its compatibility IRQ, the BAR4+8 view, and the
secondary-channel PIIX3 or PIIX4 timing registers. The driver does not use the
primary channel resources or timing for it.

IRQ grants also carry no channel identity, and `disk_ata` does not infer the
owner from an IRQ number. The PCI function IRQ (INTx) belongs to the native-mode
channels; each native channel uses the grant that equals it. Compatibility IRQs
come only from the `LogConf/Irq` order: one IRQ for each listed compatibility
pair, in the same order. The driver never gives a grant equal to the PCI
function IRQ to a compatibility channel, because it cannot tell that grant from
the bus INTx grant. After it removes those grants, the remaining count must equal
the compatibility pair count. If the count is different (a partial or a surplus
list), the IRQs are ambiguous. The driver logs the reason and assigns no IRQ to
any compatibility channel. Such a channel keeps its ports and uses PIO, and the
driver does not acquire a DMA adapter for it. A `LogConf/Irq` value that equals
the PCI interrupt line is thus refused (fail closed).

The driver fails closed on these identity conditions:

- The value is absent and the pair count does not match the
  compatibility-mode channels.
- The value is not exactly `Primary`, `Secondary`, or `Both`.
- The value names a native-mode channel.
- The pair count does not match the named channels.

In each case, the driver logs the reason. It assigns no compatibility channel,
compatibility IRQ, BAR4 view, or PIIX4 timing. Native-mode grants are not
affected. If no channel stays usable, the controller start fails with
`InvalidResource`. The driver cannot detect a value that names the wrong
channel for a pair with the correct count. Setup must write the value from the
same grant data as `LogConf`. (Un-verified: no target machine with a lone
secondary compatibility grant was tested. Only hosted tests cover this case.) The PCI Programming Interface bus-master bit and
a valid, exactly matching I/O BAR4 grant provide two non-overlapping channel
views: BAR4+0 for primary and BAR4+8 for secondary. The driver also checks PCI
Command I/O Space Enable before it accesses BAR4. Missing, stale, or
unaddressable BAR4 grants leave the channel on PIO. PnP owns the full BAR4
grant; `disk_ata` clears its borrowed channel views after it removes disk
children.

Compatibility-mode PCI IDE setup uses
`ControlSet001/Enum/PCI/VEN_vvvv#DEV_dddd/bb_dd_f`:

| Key | Value | Meaning |
|---|---|---|
| `Service` | `disk_ata` | Bind the PCI function directly to `disk_ata`. |
| `LogConf/IoPorts` | `<live BAR4 range>,<primary command>,<primary control>,<secondary command>,<secondary control>` | Repeat the firmware-assigned BAR4 range exactly. List legacy port pairs in channel order. To omit a pair, set `CompatibilityChannels` to the channels that keep a pair. |
| `LogConf/Irq` | `14,15` | One shared IRQ per listed compatibility pair, in the same order. A value equal to the PCI function IRQ, or a count that does not match the pairs, leaves the compatibility channels without an IRQ, on PIO. |
| `Device Parameters/CompatibilityChannels` | `Primary`, `Secondary`, or `Both` | Names the channels that own the listed compatibility pairs. Necessary when a compatibility-mode channel has no pair. Any other value, a native-mode channel, or a pair-count mismatch makes all compatibility channels unavailable. |
| `LogConf/IrqShare` | `Shared` | Use the same sharing policy as the legacy Root ATA entries. |
| `Device Parameters/BusMasterDma` | `Enabled` or `Disabled` | `Disabled` blocks DMA acquisition and keeps production transfers on PIO. If absent, eligible PIIX3 channels may negotiate MWDMA and PIIX4 channels may negotiate UDMA. |
| `Device Parameters/DmaSelfTest` | `1` | Run the validation-only DMA self-test at successful start. This suppresses production MWDMA/UDMA for that validation boot so the self-test can own and release the channel. Absent or zero disables the self-test. |
| `Device Parameters/DmaSelfTestScratch` | `1:0` | Optional secondary-channel/master selector for the guarded scratch write. |

The Root ATA entries (`Start=BootFallback`) are processed only after the PCI
function is arbitrated. The PCI instance therefore owns the compatibility ports
that it lists, and the Root entries for those pairs become `StoppedConflicting`.
When the PCI function is absent, is disabled, or fails to start, the Root
entries bind the legacy channels as before. Do not disable them unless no
fallback is wanted. `LogConf` replaces the bus
requirements. If firmware moves BAR4 after the key is written, the driver
rejects the BAR4 view and uses PIO; it does not correct a stale hive range.
Native-mode channels use the bus grants and need no IDE-specific `LogConf`.
See [PnP PCI IDE setup](PnP.md#pci-ide-compatibility-mode-setup) for the full
example and grant rules.

The PCI DMA provider is bus-owned and only accepts 32-bit bus-master requests.
It supplies page-aligned, contiguous, uncached common buffers and limits
mappings to those buffers. The PRD table is four-byte aligned, lies within one
64 KiB boundary, and has an address below 4 GiB. Each PRD entry is four-byte
aligned, does not cross a 64 KiB boundary, encodes an exact 64 KiB length as
zero, and sets EOT only on the final entry. Bus-master requests do not fall
back to the ISA 8237 provider.

The per-channel lifecycle connects an acknowledging ISR before enabling DMA
interrupts. `nIEN` stays set except between Arm and Finish/Stop/Recover. The
ISR claims a shared interrupt only when the bus-master Interrupt bit is set,
then reads the ATA Status register to acknowledge it. Completion remains
polled through alternate status and bus-master status; it does not wait for
deferred ISR dispatch. ATA ERR and DF are evaluated only after BSY clears,
because they can be stale while BSY is set. The bus-master Error bit is
independent of BSY and stops the batch at once. Both errors stop the engine
and recover the channel to PIO. Finish stops the bus-master engine, reads the ATA Status
register to acknowledge INTRQ, clears bus-master status, and sets `nIEN`.
A deferred ISR that runs after this acknowledgement sees no bus-master
Interrupt bit and returns without action. The DMA self-test waits for the ISR
after hardware completion so it still checks IRQ delivery; production I/O does
not wait for the ISR.
Reset stops the bus-master engine before SRST and leaves `nIEN` set.
Removal removes disk children, stops each channel, disconnects its ISR, frees
common buffers, releases the adapter, and then clears borrowed BAR4 views.
The PCI provider restores Bus Master Enable only if it enabled that bit.

Normal ATA start uses DMA only when the compatibility-mode PIIX3 MWDMA or PIIX4
UDMA host path and the drive negotiate a supported mode. The self-test is a
validation hook only; it does not send SET FEATURES or change DMA timing. When
enabled, production DMA is suppressed during that boot so the self-test can
acquire, test, and release the channel without taking resources away from live
I/O. It compares DMA reads
against PIO, checks PRD alignment, tests a guarded scratch write and a
short-PRD fault, and checks release state.

If SET FEATURES (set transfer mode) does not complete in a known state, the
driver does not send another command on that channel until a reset makes the
channel idle. This includes BSY that stays set, a floating status (0x00 or
0xFF), or an unexpected DRQ. The driver first disables host DMA timing for
that disk. Then it resets the channel and waits for an idle status. A reset can
also change the other drive's mode, so the driver moves every disk on the
channel to PIO. Only then does the probe continue to the slave device. Resume
and post-reset DMA restore use the same recovery. If the reset cannot be timed
or the channel does not become idle, the driver marks the channel unusable. It
skips the slave probe, and reads, writes, and flushes on that channel return
`DeviceNotReady`. A clean ABRT (ERR without DRQ) needs no reset; the driver
disables host UDMA for that disk and uses PIO. On a slave-only channel, the
post-reset idle check reads the absent master's status. Thus recovery can fail
and the channel can become unusable (un-verified on hardware).

### Supported PCI IDE modes and validation

| Source or mode | Resource source | DMA status |
|---|---|---|
| PCI IDE PIIX3 (`8086:7010`) compatibility mode | PCI instance `Service` plus `LogConf` and `Device Parameters` | Production QEMU selected MWDMA2 on both channels and mounted the root volume. Physical-controller behavior remains un-verified. |
| PCI IDE PIIX4 (`8086:7111`) compatibility mode | PCI instance `Service` plus `LogConf` and `Device Parameters` | Production UDMA0-2 is negotiated per disk when both sides, the channel IRQ, and DMA resources are ready. QEMU selected UDMA2 and mounted the root volume; target-controller behavior remains un-verified. |
| Other PCI IDE compatibility controllers | PCI instance `Service` plus `LogConf` and `Device Parameters` | Production DMA is not implemented; PIO fallback. The optional bus-master self-test is validation-only. |
| PCI IDE native mode, including PIIX3 and PIIX4 | `bus_pci` BAR grants and INTx | PIO. Production MWDMA/UDMA is disabled for native-mode channels until the runtime path is validated; the driver logs the fallback reason. Runtime native-mode PIO behavior is un-verified. |
| ISA legacy, ISA PnP, PC Card | Root hive, ISA PnP, or socket resources | PIO only; no compatible PCI IDE bus-master engine. |

Run `./run-qemu-pci-ide.sh` to edit only image copies and validate both
controllers. Set `QEMU_PCI_IDE_VARIANT=piix3` or `piix4` to run only one
controller variant. By default it runs the DMA self-test; set
`QEMU_PCI_IDE_SELFTEST=0` to check production MWDMA/UDMA selection and root-volume
mounting instead. The script first discovers the live BAR4 from the serial PCI
log, then uses `config.py` and mtools to write the per-instance hive contract
to a copy.
The launcher creates a 16 MiB scratch image and attaches it as the secondary
master. The source `HDD_IMG.IMG`, default hive, `run-qemu.sh`, and
`config.py` defaults are not changed. Set `QEMU_PCI_IDE_SCRATCH_MAGIC=` to
omit the scratch marker and check that the write case reports `SKIP`.
To compare production PIIX4 UDMA and PIO screenshot output and timing, run
`python3 Tools/validate-piix4-udma-capture.py [HDD_IMG.IMG]`. It boots a
disposable image copy to discover BAR4 from the PCI log, then configures
separate PIO and UDMA copies. It waits for the known 800x600 Program Manager
title and menu image and a stable QMP screen before it runs `scrnshot.elf`.
The reference header is specific to the current desktop; an intentional UI
change can require a new reference. It checks the complete serial log through
capture for UDMA fallback and DMA failures, then compares the full BMP bytes
and SHA-256 values. It records boot-to-init and screenshot elapsed time.
UDMA must stay within twice the PIO time plus five seconds for each measure;
this is an emulator-only relative bound, not a target-hardware limit.

**Validation evidence:** QEMU 11.1.3, `pc-i440fx-9.2` (built-in PIIX3 IDE,
8086:7010), and `pc-i440fx-9.2,x-south-bridge=piix4-isa` (PIIX4 IDE,
8086:7111), on 2026-12-14. Both discovery boots found BAR4 at `0xc000`,
size `0x10`, with PCI I/O decode enabled. The unmodified image booted and
mounted the root volume through Root ATA1F0 PIO, with no DMA self-test output.
The configured image bound `disk_ata` to the PCI function and mounted the root
volume through `PCI0:1.1-0`.

The PIIX3 self-test log included:

```text
PCI: 0:1.1 8086:7010 ... BAR4 io 0xc000 size 0x10
ATA DMA selftest PCI/VEN_8086#DEV_7010/00_01_1 ch0 read-128-sectors-lba32 PASS PIO and DMA data match
ATA DMA selftest PCI/VEN_8086#DEV_7010/00_01_1 ch0 prd-128 PASS boundary-split phys=0x132b000 entries=2
ATA DMA selftest PCI/VEN_8086#DEV_7010/00_01_1 ch1 scratch-write PASS guarded DMA write verified by PIO
ATA DMA selftest PCI/VEN_8086#DEV_7010/00_01_1 ch1 fault-short-prd PASS short PRD failed with zero bytes; PIO recovered
ATA DMA selftest PCI/VEN_8086#DEV_7010/00_01_1 ch1 release PASS Start=0 status=0x0 nIEN=1 IRQs=4 disconnected
VolMgr: Volume PCI0:1.1-0Volume0 uses disk 'PCI0:1.1-0'
```

PIIX4 (`8086:7111`) passed the same read sizes, boundary-split PRD, guarded
scratch write, short-PRD recovery, and release cases; its release line reported
`IRQs=4`. The observed bounce address was not 64 KiB-aligned on either
emulator, so both runtime PRD cases used two entries. Hosted tests cover both
the aligned one-entry and boundary-split two-entry cases. With the scratch
marker omitted, both controllers reported `scratch-write SKIP`; the source
image checksum stayed
`677c6cf13c7822a0c3249a9063a0261d89d584f54ad6fb73ebdd5fe366718e5f`.

With `QEMU_PCI_IDE_SELFTEST=0`, the production-mode boot selected UDMA2 for
both PIIX4 channels and VolMgr mounted the root volume from the primary disk.
Before production PIIX3 MWDMA support was added, the PIIX3 boot logged PIO
fallback on both channels and mounted the same root volume. Both QEMU controller paths also passed their DMA self-test cases for
1-, 8-, and 128-sector reads, PRD boundary splitting, short-PRD recovery, and
channel release. The guarded secondary-channel DMA write was read back through
PIO.

On 2026-12-30, QEMU 11.2.0 `pc-i440fx-9.2` with `DmaSelfTest=1` passed PIIX3
1-, 8-, and 128-sector DMA reads, PRD boundary splitting, short-PRD recovery,
and release on both channels; the guarded secondary-channel scratch write
passed, while the unselected primary scratch write was skipped. Since the
self-test suppresses production DMA negotiation, this run does not validate
PIIX3 MWDMA mode selection. With `DmaSelfTest=0`, the same QEMU version selected
MWDMA2 on both PIIX3 channels and mounted the root volume from the primary disk.
Physical PIIX3 hardware remains un-verified.

A first-prompt capture on QEMU 11.1.3 with PIIX4 (`8086:7111`) reported PIO
completion in 2.572 seconds and UDMA2 completion in 156.118 seconds. Both
files were 1,440,054 bytes. The PIO BMP SHA-256 was
`f86bc9d0c9ddd97e34f79c85eeef07656b83afd6d888dac0cce2b43ca81635e8`; the
UDMA2 BMP SHA-256 was
`e4e02a89b54f1249de1f952451f5bf5a5ae4af33c6ce1f1a229332635566aee9`. The PIO
image showed Program Manager, while all UDMA2 pixels had the same desktop
color `(173, 170, 0)`. This was a capture-timing mismatch, not evidence of
damaged DMA bytes: the UDMA2 boot had not drawn Program Manager before the
screenshot ran.

The pre-fix comparison waited until QMP showed a non-uniform desktop, then
captured both modes on the same PIIX4 machine. PIO boot-to-init took 2.708
seconds and its screenshot took 2.350 seconds. UDMA2 boot-to-init took 19.430
seconds and its screenshot took 151.758 seconds. Both full BMP files had SHA-256
`f86bc9d0c9ddd97e34f79c85eeef07656b83afd6d888dac0cce2b43ca81635e8` and were
byte-identical. This confirms that the earlier uniform UDMA2 file captured the
bare desktop while disk I/O delayed later startup work; it does not show a
buffer, mapping, or transfer defect in that screenshot workload.

The old wait loop required `interruptCount` to advance even after the
bus-master and drive status reported completion. The interrupt gate only queued
a deferred dispatch callback and readied its worker; it did not preempt the
polling thread. The thread therefore kept polling until the scheduler ran that
worker. The repeated delay slowed display and font setup, so the first-prompt
capture ran before Program Manager drew.

For a separate QEMU 11.1.3 pre-fix measurement, temporary instrumentation
restored the ISR gate and sampled 300 boot-time DMA commands. All 300 took
five 10 ms clock ticks from Start to accepted completion (minimum, median,
and maximum: 50 ms at that clock resolution). The bus-master Interrupt bit
was observed before the ISR count changed in all 300 samples. The thread made
39,986,556 polls while waiting for the ISR; the mean interval from first
observing the bit to accepted completion was also five ticks. The measurement
instrumentation was removed. These results apply to QEMU, not target hardware.

After the completion fix, `build-hdd.sh` rebuilt the image and the PIIX3 and
PIIX4 DMA self-test matrix passed. PIIX4 passed the 1-, 8-, and 128-sector DMA
reads, PRD checks, short-PRD recovery, guarded secondary-channel scratch write,
and release checks; the release logs reported IRQ counts of 3 and 4. The
production comparison then selected UDMA2 without a PIO fallback. PIO
boot-to-init took 2.553 seconds and its screenshot took 2.433 seconds; UDMA2
boot-to-init took 2.490 seconds and its screenshot took 2.119 seconds. Both
full BMP files had SHA-256
`f86bc9d0c9ddd97e34f79c85eeef07656b83afd6d888dac0cce2b43ca81635e8` and were
byte-identical. These QEMU timings pass the script's relative bounds; they do
not set a target-hardware performance requirement.

The complete boot-and-capture QEMU traces counted 1,206 write commands in each
run: PIO `WRITE SECTORS` (`0x30`) or UDMA `WRITE DMA` (`0xCA`). Neither trace
contained a `FLUSH CACHE` command. The screenshot app closes its file without
calling `SyncFile`, so these capture runs do not test explicit sync durability.
A separate serial-driven FileManager probe passed on PIIX4 QEMU in both PIO and
UDMA2 modes. It called explicit volume and file `Sync` operations, then
reopened and compared the copied file byte-for-byte. Each probe trace contained
three `FLUSH CACHE` commands. This validates the emulator path only; it does
not establish real-hardware durability. The focused hosted ATA flush tests and
VFS sync/flush tests also passed. The reported historical baseline was
approximately 922 KB with 4,123 sector writes and flushes, but its BMP, exact
timing, and command trace were unavailable. No exact comparison to that
baseline is claimed.

One human-reported real-machine run saved an 800x600 BMP with
`ATA1F0-0` selecting PIO (`fallback: host UDMA timing is not implemented and
validated`). The operator reports the baseline and current BMP files are
identical and the save took a few seconds. The controller identity, BMP
artifacts or hashes, exact elapsed time, ATA transfer/flush counts, and
explicit Sync/readback result were not supplied. This is one reported PIO
capture, not a measured speedup or a durability test.

PCI IDE BAR placement and I/O decode on target firmware, real-target
Sync/readback behavior, real-chipset cache coherency,
real-hardware `nIEN` and IRQ behavior, runtime removal, and target-controller
UDMA support remain **un-verified**. The emulator tests confirm QEMU IRQ
handling only. QEMU does not model chipset cache behavior. The provider uses
uncached memory because the HAL has no cache-maintenance API; that alone does
not prove real-hardware coherency.

ISA legacy and ISA PnP ATA paths do not expose a compatible ATA bus-master
engine. Any ISA DMA resources are not treated as a PCI IDE bus-master engine;
the ISA 8237 adapter is not a substitute. PC Card ATA receives socket-routed
I/O windows through the ExCA controller; the current path does not expose a
compatible ATA bus-master engine or DMA mapping provider. These sources
remain PIO. Production UDMA is limited to the PIIX4 path and is not enabled on
the other sources. The PCI controller inventory, real-controller UDMA timing,
and target hardware behavior are **un-verified**.

The supplied 86Box `OSDev 2` VM (machine `prosignias31x_bx`) booted this image
and mounted its root volume through the legacy ATA channel at `0x1F0`. Its
serial log showed no PCI IDE function, BAR4 channel grant, or bus-master
activity, so this is a PIO smoke test only and does not verify the PCI DMA
provider or PRD lifecycle.

The QEMU `isapc` smoke test also booted the built emulator image and mounted
the root through Root ATA1F0 PIO. It reported `PCI: no host bridge, bus not
present` and emitted no `ATA DMA selftest` line.

### Disk naming

Each disk PDO is named after its channel PDO plus the drive position:
`{channel}-0` for the master and `{channel}-1` for the slave. A secondary
native PCI channel adds `-ch1-` before the drive position to keep its names
unique on the shared function PDO. On ISA these names are `ATA1F0-0`,
`ATA1F0-1`, `ATA170-0` and `ATA170-1`. If the channel PDO has no name, the
driver uses `ATA{ioBase hex}-{n}` for primary/legacy channels and
`ATA{ioBase hex}-ch1-{n}` for the secondary PCI channel. The drive serial
number is not part of the name; it is kept in the driver's context
(`AtaContext::serial`) and logged.

### ATAPI devices

ATAPI devices, such as CD-ROM drives, get device type `Optical`; ATA disks
stay `Disk`. The driver issues IDENTIFY PACKET and READ CAPACITY(10). It
accepts only 2048-byte blocks. With no medium, or with another block size,
the PDO is created with a capacity of zero. Reads use PACKET READ(10), up to
32 sectors per command, and every DRQ byte count must be a non-zero multiple
of 2048 that fits in the remaining request. Any other count fails the read
with `DeviceError` and resets the channel. CHECK CONDITION with sense key
NOT READY returns `DeviceNotReady`. ATAPI writes return `Unsupported`.

VolMgr registers interest only in `Disk`, so no filter, partition scan or
Volume binds above an Optical PDO, and a CD never becomes root.

## Select and mount root

Set `root=UUID=XXXX-XXXX` to select by the 32-bit FAT volume serial number in
the volume boot record. This value is not a GPT partition UUID. The early
reader supports FAT12, FAT16, and FAT32 with the partition formats listed
above. Both selection stages
require exactly one match. A malformed selector, no match, duplicate serial,
or probe error stops boot. Cloned volumes can make UUID selection ambiguous.
The early reader cannot resolve a native device name, so `root=<device-name>`
is no longer supported.

`kernel_core_main` performs selection, unmounts the early `/`, and mounts the
selected volume at `/` with `rootfs` (default `FAT`) and `rootops`, using
`KE_VFS_Unmount` and `KE_VFS_Mount`. It then rebinds the boot configuration
hive to the writable root. See the [full boot order](Architecture.md#current-boot-path)
for when these steps occur.

## Receive-file output

`OpenV1` with `Write | Create | Exclusive` creates a regular file only when
the final entry does not exist. VFS holds the volume lock across lookup,
creation, and filesystem handle setup. The optional filesystem `CreateFile`
callback receives the existing parent and final name; a filesystem without
that callback reports `Unsupported`.

The native FAT driver creates short-name files and supports sequential writes
to files created by the same open handle on writable FAT12/16/32 volumes.
Existing-file arbitrary writes and append remain unsupported. Random reads can
cross cluster boundaries and can move backward or forward because reads are
based on an absolute file offset. A cursor may move beyond EOF; reads there
return zero bytes and this does not extend the file.

`SetEndOfFileByHandleV1` extends or truncates an open writable FAT file.
Extension allocates and zeroes real data clusters, so the reserved range reads
as zero. Truncation updates the visible boundary and releases surplus clusters.
The operation does not move file cursors. It does not add random-position
overwrite support. FAT file sizes are limited to `UINT32_MAX`. New clusters are
zeroed before they are linked. The driver updates all FAT copies. The volume
lock serializes each file operation on one mount.

ExFAT file operations and early boot FAT writes remain unsupported.
Native FAT32 volumes with mirroring disabled use the selected FAT and remain
read-only.
Creation combined with append or truncation fails before an entry is created.
Device errors can leave part of the data or metadata changed; FAT writes are
not atomic and the filesystem has no journal. A write failure during
allocation or data mutation disables further writes through that handle.
If a device write is incomplete, the volume rejects further mutations until
it is remounted. A failed extension can leave allocated clusters beyond the
reported file size. `Close` does not flush the device. A write can complete
before its data is durable; `SyncFile` or `Sync` asks the device to flush its
cache and returns flush errors. A failed sync does not undo writes that
already reached the device.

`MoveFileV1` (231) takes source and destination-directory handles with
`Rename` access, a single new name and flags. FAT12/16/32 support short-name
files and directories on the same mount. FAT does not replace a different
existing destination; it returns `Unsupported`. Open conflicts return
`ResourceConflict`. Open descendants also block directory moves. VFAT
long-name moves and ExFAT moves are unsupported.
The destination check and mutation share the volume lock. VFS namespace
permissions and a complete share-mode model are not yet implemented.

`SetBasicFileInformationByHandleV1` (241) changes selected attribute and
creation/access/write timestamp fields through a handle with
`SetBasicInformation` access. Input timestamps use 100 ns units since
1601-01-01; zero clears the timestamp. FAT stores DOS local time without a
timezone conversion. Creation and write times must have two-second precision;
access time must be midnight. Invalid or unrepresentable values fail.

An I/O error can leave the rename outcome uncertain. Do not retry
destructively. An incomplete device write disables volume mutations until
remount. FAT has no
journal: power loss can leave duplicate entries, missing namespace updates
or leaked clusters. A successful rename or sync does not guarantee crash
atomicity or durability.

`DeleteFileByHandleV1` (232) unlinks an open file or empty directory through
a handle with `Delete` access. Other opens of the entry or its descendants
block deletion. The deleted handle and its duplicates must be closed; they
cannot be used for further I/O. A device error may leave the result uncertain
and invalidate the handle. FAT rejects read-only entries, read-only parents,
and entries with VFAT long names. Directory creation remains path-based.
File copying uses user-space reads and writes, not a filesystem copy operation.

For the FAT handle-operation probe, build `fmprobe.elf` with
`FILEMANAGER_BUILD_PROBE=ON`, then run:

```sh
python3 userspace-apps/FileManager/tests/serial_probe.py --image HDD_IMG.IMG --probe PATH/TO/fmprobe.elf
```

The probe boots a temporary copy of the HDD and does not change the source image.

Free-cluster allocation scans FAT sectors from a per-mount hint and wraps
around the volume. The hint is not stored on disk and does not change the
on-disk free-space metadata.

This path supports [Kermit receive](Kermit.md). Each received file is synced
and closed before its EOF ACK. No filesystem journal or crash-consistency
guarantee is implied; an I/O failure can leave partial metadata changes.

## User-space safe-save workflow

**Unverified design:** The helper described in this section is not present in
the current CRT.

The CRT `undos_save_file` helper owns temporary and backup names, writes,
validation, sync, promotion, recovery and error reporting. It does not add
save policy to the kernel. The caller supplies a writer and a format
validator. The helper requires an absolute final path. A caller with a
relative path must resolve it against its own absolute base first; there is
no kernel working-directory contract.

The helper tries sibling names `UDT0000.TMP` through `UDTFFFF.TMP` with
exclusive creation. It opens the temporary file with write, read, create,
exclusive and rename access. The read right lets it validate the temporary
file through its retained handle before publication; its CRT mode is `w+x`.
It measures the complete
file size at end-of-file, not at the writer's current stream position.
Every temporary-name collision is preserved. It flushes stream buffers,
checks the complete byte count and application validator, calls `SyncFile`,
and keeps the source handle open through rename. After promotion it opens the
final path by name and validates that object before it deletes a backup; the
retained source handle alone does not prove that the final name still refers
to the published data.
The helper skips names that match the final path, including ASCII case
variants and FAT-style padding spaces before the extension. Other filesystem
name equivalences are **un-verified**. If exclusive creation returns an I/O error, it reports and inspects
the attempted name because creation may have taken effect.

Callers select one policy:

- `UNDOS_SAVE_REPLACE_EXISTING` promotes directly with `ReplaceExisting`.
  This accepts the mounted filesystem's replacement semantics and does not
  retain the old file.
- `UNDOS_SAVE_BACKUP_AND_PROMOTE` moves an existing destination to the first
  free sibling backup name `UDR0000.BAK` through `UDRFFFF.BAK`, then promotes
  the temporary file with no-replace. A backup-name collision is observed as
  `AlreadyExists`; the helper tries another name and never deletes a collision.

Backup promotion syncs the volume and validates the installed file before it
deletes the backup. It syncs the volume again after backup deletion. If
promotion reports `AlreadyExists`, the helper does not delete the new
destination. It tries to restore the backup only with no-replace. A conflict
keeps the backup and temporary paths and reports both. For other definite
promotion errors it may attempt the same no-replace restoration. It does not
attempt restoration after an uncertain I/O error. A successful restoration is
followed by a volume sync; a sync failure is reported as a restoration error.
An I/O error can leave the
namespace outcome unknown; the helper inspects the final, temporary and backup
names with rename-only handles, reports each path as present, absent or
unknown, and does not retry destructively. Keep the reported recovery paths
for user review or filesystem repair. Backup deletion or its final sync can
fail after the new file is installed; the new file remains, and the cleanup
error and backup path are reported. A source-handle close error is reported
separately and does not change the rename result.

Backup cleanup uses path-based deletion. If another actor moves or replaces the
backup before cleanup, the helper can delete that actor's file instead. The
current interface cannot condition deletion on the retained file identity.
Callers must prevent concurrent changes to the backup name during cleanup.

This sequence is not a transaction. FAT has no journal; a power loss can leave
the old file, new file, backup, duplicate links, or leaked clusters. Successful
rename and sync calls do not guarantee crash durability. See
[Libc](Libc.md#formatting-streams-and-errors) for the CRT API and its limits.

## See also

- [Boot-device volume](../kernel/Components/Initial/src/initial/boot_device_vfs.cpp)
- [Early FAT reader](../kernel/Components/Initial/src/initial/mini_fat16.cpp)
- [Volume manager](../drivers/volmgr/volmgr.cpp)
- [FAT filesystem](../drivers/fs_fat/fat.cpp)
- [Root selector](../kernel/Components/Initial/src/initial/root_volume_selector.cpp)
- [VFS interfaces](../kernel/API/include/kernel/vfs.hpp)
