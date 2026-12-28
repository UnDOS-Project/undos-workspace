# Audio

[Project overview](../README.md) · [IPC and shared sections](IPC.md) · [SDK](SDK.md)

UnDOS uses a user-mode audio engine (`AUDIOEN.ELF`) for shared-mode PCM
playback. Applications connect to `\Ports\Audio` through `UnDOS::Audio`, write
PCM samples into a per-session shared ring section, and wait on an event when
the ring is full. `AUDIOEN.ELF` mixes active sessions into one 16-bit stereo
stream and writes each period to the kernel audio driver.

## Architecture

```mermaid
flowchart LR
    App["Application"] -->|"UnDOS::Audio"| Lib["userspace-base/SDK/Audio (audio.c)"]
    Lib -->|"CallPort \Ports\Audio"| AE["AUDIOEN.ELF"]
    AE -->|"Reply: section + space event"| Lib
    Lib -->|"Write PCM"| Ring["Shared ring section"]
    AE -->|"Read + mix"| Ring
    AE -->|"SetEvent (space)"| Lib
    AE -->|"Blocking Write / DeviceControl"| Drv["audio_sb16 or audio_es1887"]
    Drv -->|"Auto-init DMA"| DMA["dma_isa (assigned channel)"]
    Drv -->|"Assigned IRQ"| Drv
    Init["init.elf"] -->|"CreateProcess"| AE
```

### Startup behavior

`init.elf` starts `/System/audioen.elf` before display setup and before
`progman.elf`, without waiting for it or supervising it.

`AUDIOEN.ELF` tries to open `\Device\AudioSB160` through `\Device\AudioSB163`,
then `\Device\AudioES18870` through `\Device\AudioES18873`
(device enumeration from user mode is un-verified), and configures the mix
format (`44100` Hz, 2 channels, 16-bit signed PCM) with
`IoControlCode_AudioSetFormat`.

If no audio device opens or accepts the mix format, `AUDIOEN.ELF` logs one line
and exits with a non-zero code. `init.elf` continues and starts Program
Manager. Clients that call `UndosAudioConnect` receive `NOT_FOUND`.

## Wire protocol (`\Ports\Audio`)

The shared wire contract is in `userspace-base/SDK/Audio/include/undosaudio/protocol.h`
(`AUDIO_PORT_NAME = "Audio"`, `AUDIO_PROTOCOL_VERSION = 1`). All status codes
are `SyscallReturnCode` values (`0` = `OKAY`).

### Connection handshake

1. The client calls `ConnectPort("Audio")` with `AudioConnectRequest { version }`.
2. `AUDIOEN.ELF` checks `version == 1` and client-table capacity (`16` clients).
   On success it accepts with `AudioConnectReply { version, deviceFormat, maxSessions }`.
   A version mismatch rejects with `INVALID_ARGUMENT`; a full client table
   rejects with `OUT_OF_MEMORY`.
3. Closing the client connection triggers `PortMessageTypeV1_ConnectionClosed`,
   and `AUDIOEN.ELF` closes every session owned by that connection.

### Requests (`CallPort`)

Every request payload starts with a `uint32_t` `AudioOp`:

| Op | Value | Request payload | Reply payload / handles |
|---|---:|---|---|
| `AudioOp_CreateSession` | `1` | `AudioCreateSessionRequest { op, version, format, bufferFrames }` | `AudioCreateSessionReply { sessionId, ringOffset, capacityBytes, frameBytes }`, `handles[0]` = ring section (`Read\|Write`), `handles[1]` = space event (`Read`) |
| `AudioOp_Start` | `2` | `AudioControlRequest { op, sessionId, 0 }` | Empty (`OKAY` or `NOT_FOUND`) |
| `AudioOp_Stop` | `3` | `AudioControlRequest { op, sessionId, 0 }` | Empty (`OKAY` or `NOT_FOUND`) |
| `AudioOp_SetVolume` | `4` | `AudioControlRequest { op, sessionId, volume }` (`0..65535`) | Empty (`OKAY`, `INVALID_ARGUMENT`, or `NOT_FOUND`) |
| `AudioOp_CloseSession` | `5` | `AudioControlRequest { op, sessionId, 0 }` | Empty (`OKAY` or `NOT_FOUND`) |

Unsupported formats return `INVALID_ARGUMENT`. A full session table returns
`OUT_OF_MEMORY` (the syscall ABI has no separate resource-limit status code).

## Shared ring layout

Each session has an anonymous section (`AUDIO_RING_DATA_OFFSET + capacityBytes`).
The ring header starts at offset `0` and PCM data starts at
`AUDIO_RING_DATA_OFFSET` (`64` bytes):

```c
typedef struct AudioRingHeader {
  uint32_t magic;         /* 0x52445541 ("AUDR") */
  uint32_t version;       /* AUDIO_PROTOCOL_VERSION (1) */
  uint32_t frameBytes;    /* channels * (bits / 8) */
  uint32_t capacityBytes; /* power of two */
  volatile uint32_t writeIndex;
  volatile uint32_t readIndex;
  volatile uint32_t state;     /* 0=Stopped, 1=Started, 2=Closed */
  volatile uint32_t underruns;
} AudioRingHeader;
```

- **Ownership:** the client writes only `writeIndex`. `AUDIOEN.ELF` writes only
  `readIndex`, `state`, and `underruns`.
- **Counters:** `writeIndex` and `readIndex` are free-running `uint32_t` byte
  counters. Because `capacityBytes` is a power of two, the data offset is
  `index & (capacityBytes - 1)` and queued bytes are `writeIndex - readIndex`.
- **Consistency:** a ring is consistent when `(uint32_t)(writeIndex - readIndex) <= capacityBytes`.
  If a client corrupts `writeIndex`, `AUDIOEN.ELF` resets `readIndex = writeIndex`,
  increments `underruns`, and resets the session resampler.
- **Ordering:** current builds target one x86 CPU (TSO) using `volatile`
  accesses and compiler barriers (`AUDIO_RING_BARRIER()`). SMP memory ordering
  is **un-verified**.
- **Space event:** auto-reset. After each mixed period, `AUDIOEN.ELF` signals a
  session's space event when free space is at least one source period (or the
  ring is completely empty). On close, `AUDIOEN.ELF` sets `state = Closed` and
  signals the space event so blocked writers wake up and return `NOT_FOUND`.

## Mixing and limits

`AUDIOEN.ELF` runs a single loop: while idle it blocks in
`UndosReceivePortMessage` with an infinite timeout; while at least one session
is `Started`, it polls the port (`timeout = 0`), mixes one 20 ms period
(`kPeriodsPerSecond = 50`), writes that period to the device, and signals space
events. The blocking device `Write` paces the loop.

For each started session, `AUDIOEN.ELF` reads interleaved little-endian PCM
(8-bit unsigned or 16-bit signed, mono or stereo), applies linear resampling to
the device rate, scales by session volume (`0` = silent, `65535` = unity), and
accumulates into a 32-bit stereo buffer before saturating to signed 16-bit. A
session that runs dry adds silence and increments `underruns`.

| Limit | Value | Where defined |
|---|---:|---|
| Maximum concurrent sessions | `8` | `AUDIO_MAX_SESSIONS` (`protocol.h`) |
| Maximum concurrent client connections | `16` | `kMaxClients` (`userspace-apps/AudioEngine/sessions.hpp`) |
| Ring data capacity | `1024`–`65536` bytes (power of two) | `AUDIO_MIN_RING_BYTES`, `AUDIO_MAX_RING_BYTES` |
| Supported client sample rates | `5000`–`48000` Hz | `AUDIO_MIN_RATE`, `AUDIO_MAX_RATE` |
| Supported client formats | 1 or 2 channels; 8-bit unsigned or 16-bit signed | `IsSupportedFormat` |
| Mix period | `20` ms (`50` periods/s) | `kPeriodsPerSecond` |

## Kernel driver (`audio_sb16`)

`drivers/audio_sb16` (`/System/Drivers/sb16.elf`) drives a Sound Blaster
16 card and creates `\Device\AudioSB160` (`device_type::Audio`,
`CreateDeviceFlags::MultipleAllowed`).

- **Discovery and resources:** binds on demand (`StartType = Demand`) via
  `CriticalDeviceDatabase` (`CTL0001`, `CTL0025`, `CTL0031`, `CTL0041`–`CTL0045`)
  to an ISA PnP PDO or to the `/ControlSet001/Enum/Root/SB16` HIVE entry
  (`HardwareId CTL0001`, `IoPorts 0x220-0x22F`, `Irq 5`, `Dma 5`,
  `ProbePort 0x22C`). `StartDevice` reads the
  assigned I/O port base, IRQ, and 16-bit DMA channel (`5`–`7`), resets the DSP,
  requires DSP version `4.00` or newer, and programs mixer registers `0x80` and
  `0x81`.
- **DMA and interrupts:** allocates one common buffer below 16 MiB through
  `KE_DMA_GetAdapter` (`Width16Bit`, auto-init) sized for two 20 ms halves
  (`kMaxBufferBytes` for 44100 Hz stereo 16-bit). The ISA DMA adapter maps the
  buffer into the kernel address space; this works from any thread context
  (see `KE_VMM_MapPhysical` in [SUBSYSTEMS.md](SUBSYSTEMS.md)). If the
  allocation fails, the driver logs
  `sb16: cannot allocate the DMA buffer below 16 MB: <error>`. The DSP plays auto-init
  16-bit PCM (`0xB6`) and raises one IRQ per half. The ISR acknowledges
  `base + 0xF`, marks the finished half free, and pauses the DSP (`0xD5`) if the
  other half was not queued yet.
- **No mixing in kernel:** `Write` requires whole frames of the configured
  format and blocks until a DMA half is free (200 ms timeout per wait →
  `TIMEOUT`).
- **Power and removal:** `Suspend` stops playback and holds the I/O mutex until
  `Resume`. `RemoveDevice` stops playback, disconnects the ISR, and frees the
  DMA common buffer.

## Kernel driver (`audio_es1887`)

`drivers/audio_es1887` (`/System/Drivers/es1887.elf`) provides
16-bit signed PCM playback through Audio 1 extended mode. It uses an assigned
8-bit ISA DMA channel for the 16-bit samples, an auto-initialize double
buffer, and one interrupt per 20 ms half. The sample clock uses the nearest
ES1887 divider, so its physical rate is approximate. Capture, Audio 2, MIDI
and FM are not implemented. Playback on the OmniBook 800CT is un-verified.

The driver reads its port range, IRQ and DMA channel from the PDO resource
assignment. It accepts IRQ 2/9, 5, 7 or 10 and DMA 0, 1 or 3. It programs the
chip's IRQ and DMA pins using the datasheet's recommended ISA pin mapping;
the OmniBook's pin wiring is un-verified. The driver checks the ES1887
identification sequence before it enables playback. The BIOS must have enabled
the chip's audio ports before UnDOS starts; BIOS PnP address configuration is
not the same as the ISA PnP protocol.

For a manually configured machine, add an automatic root device under
`LocalMachine/CurrentControlSet/Enum/Root`, with `HardwareId` set to
`ROOT\ES1887`, `ProbePort` set to `none`, and `LogConf/IoPorts`,
`LogConf/Irq` and `LogConf/Dma` set to the machine's resources. The I/O range
must cover at least 16 ports. The default hive contains the service and ID
mapping, but does not contain a machine-specific ES1887 root entry. Disable
`Enum/Root/SB16` on this machine if it conflicts or incorrectly claims the
ES1887. The driver is loaded automatically before automatic root device
enumeration.

## Direct device access (`DeviceControl`)

Power users or diagnostic tools can open `\Device\AudioSB160` or
`\Device\AudioES18870` directly (when
`AUDIOEN.ELF` is not using it) and configure it through `IoControlCode` values
declared in `undos-abi/IDL/iosyscall.txt`:

| IOCTL | Code | Input / Output | Behavior |
|---|---:|---|---|
| `IoControlCode_AudioSetFormat` | `0x0600` | In: `IoctlAudioFormat { sampleRate, channels, bits }` | Stops playback and sets the 16-bit signed PCM format (`5000`–`44100` Hz, 1 or 2 channels, 16-bit). |
| `IoControlCode_AudioQueryFormat` | `0x0601` | Out: `IoctlAudioFormat` | Returns the active device format. |
| `IoControlCode_AudioStop` | `0x0602` | None | Stops DMA/DSP playback and drops queued PCM. |

Direct device access does not mix streams or arbitrate between multiple openers.

## Testing

`userspace-apps/AudioTest` installs as `/System/audtest.elf`:

- `run /System/audtest.elf`: connects to `\Ports\Audio`, creates a 22050 Hz
  mono 16-bit session, plays a 440 Hz tone for 1 second, and prints
  `audtest: PASS (underruns <N>)`.
- `run /System/audtest.elf --two`: launches a second `audtest.elf` process
  playing 554 Hz concurrently with 440 Hz so `AUDIOEN.ELF` mixes two active
  sessions.
- Running `audtest.elf` when QEMU starts with `UNDOS_SB16=0` reports
  `NOT_FOUND`.

Hosted tests in `Tests/Hosted/tests/audio_ring_test.cpp` and
`Tests/Hosted/tests/audio_mixer_test.cpp` verify ring wrap/clamping, format
conversion, resampling, volume scaling, and saturation without hardware.

## Future work (not implemented)

The items below are design notes only and are **not implemented**:

- **MIDI and FM synth:** separate device nodes (`\Device\MidiOut0` for MPU-401
  UART, `\Device\OPL0` for OPL2/OPL3) with short-message IOCTLs such as
  `MidiSendShortMessage`. MIDI sequencing and SoundFont synthesis stay out of
  the PCM mixer path.
- **Additional PCM drivers:** AC97 and Intel HDA drivers exposing the same
  `device_type::Audio` and `IoControlCode_Audio*` contract so `AUDIOEN.ELF` can
  open them without protocol changes.
- **Exclusive mode, capture, and multi-device routing:** recording sessions,
  per-device selection, and user-mode device enumeration.

## See also

- [IPC and shared sections](IPC.md)
- [Application SDK (`UnDOS::Audio`)](SDK.md)
- [Building and QEMU audio options](Development.md)
