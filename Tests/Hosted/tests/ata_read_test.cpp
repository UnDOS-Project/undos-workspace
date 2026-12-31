#include <catch2/catch_test_macros.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <Kernel.hpp>
#include <kernel/device.hpp>
#include <kernel/hal_interface.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "ob_test_support.hpp"
#include "pnp_test_hooks.hpp"
#include "dispatch_test_hooks.hpp"
#include "pnp_enum_hive_fixture.hpp"

#include "../../../drivers/disk_ata/ata.cpp"

using namespace ata;

namespace test_time {
void SetSystemTime(kstd::chrono::nanoseconds now) noexcept;
}
namespace test_serial_ports {
std::atomic<size_t> accesses{0};
std::atomic<bool> present{true};
std::array<uint8_t, 8> registers{};
size_t Accesses() noexcept { return accesses.load(); }
void SetPresent(bool value) noexcept { present.store(value); }
}

namespace test_bus_master_ports {
std::atomic<size_t> accesses{0};
std::atomic<size_t> statusReads{0};
std::array<uint8_t, 16> registers{};
std::vector<char> writes;
std::vector<char> finishOrder;
std::vector<uint8_t> statusWrites;
std::vector<uint8_t> dmaWriteObserved;
ata::AtaChannelContext *activeChannel{};
bool completeOnStart{false};
bool deferDmaIsr{false};
bool failDmaCompletion{false};
unsigned failDmaOnStart{1};
unsigned dmaStarts{0};
bool failScatterGather{false};
bool failAdapterAcquire{false};
unsigned commonAllocations = 0;
unsigned commonFrees = 0;
unsigned adapterAcquires = 0;
unsigned adapterPuts = 0;
unsigned disconnectCountAtFirstFree = 0;
bool freeWhileStarted = false;
// Emulated bus-master slice; accesses to the other BAR4 slice are counted only.
uint16_t base = 0xc000;
size_t primarySliceAccesses = 0;
size_t secondarySliceAccesses = 0;

bool Decode(uint16_t port) {
  ++accesses;
  if (port < 0xc008) ++primarySliceAccesses;
  else ++secondarySliceAccesses;
  return port >= base;
}

void Reset() {
  accesses = 0;
  base = 0xc000;
  primarySliceAccesses = 0;
  secondarySliceAccesses = 0;
  statusReads = 0;
  registers.fill(0);
  writes.clear();
  finishOrder.clear();
  statusWrites.clear();
  dmaWriteObserved.clear();
  activeChannel = nullptr;
  completeOnStart = false;
  deferDmaIsr = false;
  failDmaCompletion = false;
  failDmaOnStart = 1;
  dmaStarts = 0;
  failScatterGather = false;
  failAdapterAcquire = false;
  commonAllocations = 0;
  commonFrees = 0;
  adapterAcquires = 0;
  adapterPuts = 0;
  disconnectCountAtFirstFree = 0;
  freeWhileStarted = false;
}

void OnStart();
}

namespace {
alignas(4096) std::array<uint8_t, kAtaDmaPrdBytes> g_fakePrdBuffer{};
alignas(4096) std::array<uint8_t, kAtaDmaBufferBytes> g_fakeBounceBuffer{};
kernel::DmaOperation g_fakeDmaAdapter{};

kstd::expected<kernel::VirtualAddress, kstd::error_code> FakeDmaAllocate(
    kernel::DmaOperation *, size_t size, kernel::PhysicalAddress *physical,
    kernel::DmaAllocationFlags flags) {
  if (flags != kernel::DmaAllocationFlags::None)
    return kstd::unexpected(kernel::KernelError::Unsupported);
  ++test_bus_master_ports::commonAllocations;
  if (size == kAtaDmaPrdBytes) {
    *physical = kernel::PhysicalAddress(0x200000);
    return kernel::VirtualAddress::from_ptr(g_fakePrdBuffer.data());
  }
  if (size == kAtaDmaBufferBytes) {
    *physical = kernel::PhysicalAddress(0x300000);
    return kernel::VirtualAddress::from_ptr(g_fakeBounceBuffer.data());
  }
  return kstd::unexpected(kernel::KernelError::InvalidSize);
}

void FakeDmaFree(kernel::DmaOperation *, size_t, kernel::PhysicalAddress,
                 kernel::VirtualAddress) {
  if (!test_bus_master_ports::commonFrees)
    test_bus_master_ports::disconnectCountAtFirstFree =
        test_dispatch::FakeHal().disconnectCount;
  if (test_bus_master_ports::registers[0] & ata::prd::kCommandStart)
    test_bus_master_ports::freeWhileStarted = true;
  ++test_bus_master_ports::commonFrees;
}

kstd::error_code FakeDmaGetScatterGather(
    kernel::DmaOperation *, const kernel::KDevicePtr<kernel::KDevice> &device,
    kernel::VirtualAddress virtualAddress, size_t length, kernel::DmaDirection,
    kernel::cfunc<void(const kernel::KDevicePtr<kernel::KDevice> &,
        kernel::VirtualAddress, kernel::ScatterGatherList *)> routine,
    kernel::VirtualAddress context) {
  if (test_bus_master_ports::failScatterGather)
    return kernel::KernelError::DeviceError;
  if (virtualAddress != kernel::VirtualAddress::from_ptr(g_fakeBounceBuffer.data()) ||
      length > g_fakeBounceBuffer.size() || !routine)
    return kernel::KernelError::InvalidArgument;
  auto *list = new (KE_Malloc(sizeof(kernel::ScatterGatherList))) kernel::ScatterGatherList();
  auto *element = new (KE_Malloc(sizeof(kernel::ScatterGatherElement)))
      kernel::ScatterGatherElement();
  if (!list || !element) {
    if (element) {
      element->~ScatterGatherElement();
      KE_Free(element);
    }
    if (list) {
      list->~ScatterGatherList();
      KE_Free(list);
    }
    return kernel::KernelError::OutOfMemory;
  }
  element->address = kernel::PhysicalAddress(0x300000);
  element->length = static_cast<uint32_t>(length);
  element->reserved = 0;
  list->elements.push_back(element);
  routine(device, context, list);
  return {};
}

void FakeDmaPutScatterGather(kernel::DmaOperation *,
                             kernel::ScatterGatherList *list,
                             kernel::DmaDirection) {
  while (!list->elements.empty()) {
    auto *element = &list->elements.front();
    list->elements.pop_front();
    element->~ScatterGatherElement();
    KE_Free(element);
  }
  list->~ScatterGatherList();
  KE_Free(list);
}

void FakeDmaFlush(kernel::DmaOperation *, kernel::VirtualAddress, size_t,
                  kernel::DmaDirection) {
  test_bus_master_ports::writes.push_back('F');
}

void FakeDmaPutAdapter(kernel::DmaOperation *) {
  ++test_bus_master_ports::adapterPuts;
}

kstd::expected<kernel::DmaOperation *, kstd::error_code> FakeDmaGetAdapter(
    const kernel::KDevicePtr<kernel::KDevice> &,
    const kernel::DmaDescription &description) {
  if (test_bus_master_ports::failAdapterAcquire)
    return kstd::unexpected(kernel::KernelError::DeviceNotReady);
  if (!description.isMaster || description.width != kernel::DmaWidth::Width32Bit)
    return kstd::unexpected(kernel::KernelError::InvalidArgument);
  ++test_bus_master_ports::adapterAcquires;
  return &g_fakeDmaAdapter;
}

void InitFakeDmaAdapter() {
  g_fakeDmaAdapter.AllocateCommonBuffer = FakeDmaAllocate;
  g_fakeDmaAdapter.FreeCommonBuffer = FakeDmaFree;
  g_fakeDmaAdapter.GetScatterGatherList = FakeDmaGetScatterGather;
  g_fakeDmaAdapter.PutScatterGatherList = FakeDmaPutScatterGather;
  g_fakeDmaAdapter.FlushAdapterBuffers = FakeDmaFlush;
  g_fakeDmaAdapter.PutAdapter = FakeDmaPutAdapter;
}

constexpr uint16_t kIoBase = 0x1f0;
constexpr uint16_t kControlBase = 0x3f6;
// Ports where the emulated drive decodes its command and control blocks.
uint16_t g_portIoBase = kIoBase;
uint16_t g_portControlBase = kControlBase;
constexpr uint8_t kStatus = 7;
constexpr uint8_t kData = 0;
constexpr uint8_t kTestChsHeads = 16;
constexpr uint8_t kTestChsSectorsPerTrack = 63;
constexpr kstd::chrono::nanoseconds kMockPitTick{10'000'000};
constexpr kstd::chrono::nanoseconds kMockMinimumSrstPulse{20'000'000};

struct AtaCommand {
  uint8_t command;
  uint8_t features;
  uint8_t count;
  uint32_t lba;
  uint8_t drive{0};
  uint8_t sectorNumber{0};
  uint8_t cylinderLow{0};
  uint8_t cylinderHigh{0};
};

enum class StatusMode {
  Normal,
  Busy,
  Absent,
};

struct MockAta {
  std::array<uint8_t, 8> registers{};
  std::vector<AtaCommand> commands;
  std::vector<uint16_t> writtenWords;
  StatusMode mode{StatusMode::Normal};
  uint8_t terminalStatus{0x50};
  int errorSector{-1};
  uint8_t errorStatus{0x01};
  uint8_t absentStatus{0};
  bool resetCompletes{true};
  bool resetAsserted{false};
  bool resetStatus{false};
  uint8_t postResetStatus{0x50};
  kstd::chrono::nanoseconds srstAssertedAt{};
  kstd::chrono::nanoseconds srstDeassertedAt{};
  bool sectorReady{false};
  bool terminalObserved{false};
  bool protocolViolation{false};
  unsigned resetCount{0};
  unsigned resetDelayPolls{0};
  unsigned resetClockAdvanceLimit{2};
  bool resetTornHighWord{false};
  unsigned postResetDelayPolls{0};
  unsigned postResetClockAdvanceLimit{2};
  kstd::chrono::nanoseconds postResetClockStart{};
  kstd::chrono::nanoseconds firstPostResetStatusAt{};
  bool postResetStatusSeen{false};
  unsigned readReadyPolls{0};
  unsigned completedReadCommands{0};
  unsigned completedWriteCommands{0};
  unsigned sectorIndex{0};
  unsigned wordIndex{0};
  unsigned busyPollsRemaining{0};
  uint16_t activeCount{0};
  uint32_t activeLba{0};
  uint8_t activeCommand{0};
  uint8_t idleStatus{0x50};
  uint8_t flushStatus{0x50};
  uint8_t flushError{0};
  std::vector<uint8_t> resetWrites;

  void Reset();
  void ResetState() {
    registers.fill(0);
    commands.clear();
    writtenWords.clear();
    mode = StatusMode::Normal;
    terminalStatus = 0x50;
    errorSector = -1;
    errorStatus = 0x01;
    absentStatus = 0;
    resetCompletes = true;
    resetAsserted = false;
    resetStatus = false;
    postResetStatus = 0x50;
    srstAssertedAt = kstd::chrono::nanoseconds{0};
    srstDeassertedAt = kstd::chrono::nanoseconds{0};
    sectorReady = false;
    terminalObserved = false;
    protocolViolation = false;
    resetCount = 0;
    resetDelayPolls = 0;
    resetClockAdvanceLimit = 2;
    resetTornHighWord = false;
    postResetDelayPolls = 0;
    postResetClockAdvanceLimit = 2;
    postResetClockStart = kstd::chrono::nanoseconds{0};
    firstPostResetStatusAt = kstd::chrono::nanoseconds{0};
    postResetStatusSeen = false;
    readReadyPolls = 0;
    completedReadCommands = 0;
    completedWriteCommands = 0;
    sectorIndex = 0;
    wordIndex = 0;
    busyPollsRemaining = 1;
    activeCount = 0;
    activeLba = 0;
    activeCommand = 0;
    idleStatus = 0x50;
    flushStatus = 0x50;
    flushError = 0;
    resetWrites.clear();
  }

  uint8_t ReadStatus() {
    if (resetStatus && !resetAsserted && !postResetStatusSeen) {
      postResetStatusSeen = true;
      firstPostResetStatusAt = KE_TIME_GetSystemTime();
    }
    if (resetStatus) return resetCompletes ? postResetStatus : 0x80;
    if (mode == StatusMode::Busy && activeCommand == 0x20) return 0x80;
    if (mode == StatusMode::Absent && activeCommand == 0x20) return absentStatus;
    if (activeCommand == 0x20) {
      if (errorSector >= 0 && sectorIndex == static_cast<unsigned>(errorSector)) return errorStatus;
      if (sectorIndex < activeCount) {
        if (!sectorReady && busyPollsRemaining) {
          --busyPollsRemaining;
          return 0x80;
        }
        sectorReady = true;
        ++readReadyPolls;
        return 0x48;
      }
      if (!terminalObserved) {
        terminalObserved = true;
        ++completedReadCommands;
      }
      return terminalStatus;
    }
    if (activeCommand == 0x30) {
      if (errorSector >= 0 && sectorIndex == static_cast<unsigned>(errorSector)) return errorStatus;
      if (sectorIndex < activeCount) {
        if (!sectorReady && busyPollsRemaining) {
          --busyPollsRemaining;
          return 0x80;
        }
        sectorReady = true;
        return 0x48;
      }
      if (!terminalObserved) {
        terminalObserved = true;
        if (!(terminalStatus & 0x21)) ++completedWriteCommands;
      }
      return terminalStatus;
    }
    if (activeCommand == 0xe7) return idleStatus;
    return idleStatus;
  }

  void WriteCommand(uint8_t command) {
    activeCommand = command;
    if (command == 0x20 || command == 0x30) {
      resetStatus = false;
      activeCount = registers[2] ? registers[2] : 256;
      if (registers[6] & 0x40) {
        activeLba = registers[3] |
                    (static_cast<uint32_t>(registers[4]) << 8) |
                    (static_cast<uint32_t>(registers[5]) << 16) |
                    (static_cast<uint32_t>(registers[6] & 0x0f) << 24);
      } else {
        const uint32_t cylinder = registers[4] |
                                  (static_cast<uint32_t>(registers[5]) << 8);
        const uint32_t head = registers[6] & 0x0f;
        const uint32_t sector = registers[3];
        if (!sector || sector > kTestChsSectorsPerTrack || head >= kTestChsHeads)
          protocolViolation = true;
        activeLba = ((cylinder * kTestChsHeads) + head) *
                        kTestChsSectorsPerTrack +
                    (sector ? sector - 1 : 0);
      }
      commands.push_back({command, registers[1], registers[2], activeLba,
                          registers[6], registers[3], registers[4], registers[5]});
      sectorIndex = 0;
      wordIndex = 0;
      sectorReady = false;
      terminalObserved = false;
      busyPollsRemaining = 1;
    } else if (command == 0xe7) {
      commands.push_back({command, registers[1], registers[2], activeLba});
      idleStatus = flushStatus;
      registers[1] = flushError;
      terminalObserved = false;
    } else if (command == 0xc8 || command == 0xca) {
      activeCount = registers[2];
      activeLba = registers[3] |
                  (static_cast<uint32_t>(registers[4]) << 8) |
                  (static_cast<uint32_t>(registers[5]) << 16) |
                  (static_cast<uint32_t>(registers[6] & 0x0f) << 24);
      commands.push_back({command, registers[1], registers[2], activeLba,
                          registers[6]});
      idleStatus = 0x50;
      activeCommand = 0;
    } else {
      commands.push_back({command, registers[1], registers[2], activeLba});
      idleStatus = 0x50;
      activeCommand = 0;
    }
  }

  uint16_t ReadWord() {
    if (activeCommand == 0x20 && !sectorReady) protocolViolation = true;
    const uint32_t lba = activeLba + sectorIndex;
    const uint8_t low = static_cast<uint8_t>(lba * 17 + wordIndex * 14);
    const uint8_t high = static_cast<uint8_t>(lba * 17 + wordIndex * 14 + 7);
    ++wordIndex;
    if (wordIndex == 256) {
      wordIndex = 0;
      ++sectorIndex;
      sectorReady = false;
      busyPollsRemaining = 1;
    }
    return static_cast<uint16_t>(low | (static_cast<uint16_t>(high) << 8));
  }

  void WriteWord(uint16_t value) {
    if (activeCommand == 0x30) {
      if (!sectorReady) protocolViolation = true;
      writtenWords.push_back(value);
      ++wordIndex;
      if (wordIndex == 256) {
        wordIndex = 0;
        ++sectorIndex;
        sectorReady = false;
        busyPollsRemaining = 1;
      }
      return;
    }
    writtenWords.push_back(value);
    ++wordIndex;
  }
};

MockAta g_mock;

// Drive emulator for probe, StartDevice and ATAPI cases. When active it
// replaces the legacy read/write mock above for command-block registers.
enum class EmuDevice {
  Absent,
  Ata,
  Atapi,
};

struct DeviceEmulator {
  bool active{false};
  EmuDevice master{EmuDevice::Absent};
  EmuDevice slave{EmuDevice::Absent};
  uint8_t absentStatus{0xff};
  uint32_t ataSectors{0x1234};
  uint16_t ataCylinders{1024};
  uint8_t ataHeads{16};
  uint8_t ataSectorsPerTrack{63};
  bool identifyCurrentGeometryValid{false};
  uint16_t ataCurrentCylinders{0};
  uint16_t ataCurrentHeads{0};
  uint16_t ataCurrentSectorsPerTrack{0};
  uint32_t ataCurrentSectors{0};
  bool identifyLbaSupported{true};
  uint32_t atapiLastLba{99};
  uint32_t atapiBlockLength{2048};
  bool atapiNoMedium{false};
  bool identifyDmaSupported{false};
  bool identifyUdmaValid{false};
  bool failSetTransferMode{false};
  // 1-based SET FEATURES number that leaves BSY set until a reset (0 = none).
  unsigned hangSetTransferModeAt{0};
  bool hangSurvivesReset{false};
  uint8_t identifyUdmaModes{0};
  uint8_t identifyMwdmaModes{0};
  uint8_t configuredTransferMode{0};
  unsigned setTransferModeCount{0};
  size_t atapiPhaseBytes{2048};
  int forcedByteCount{-1};
  std::array<uint8_t, 8> wregs{};
  std::vector<uint8_t> commands;
  std::vector<unsigned> commandResets;// g_mock.resetCount when each command was issued
  std::vector<std::array<uint8_t, 12>> cdbs;
  unsigned statusReads{0};
  enum class Phase { Idle, Aborted, Busy, Identify, Cdb, Data, CheckCondition } phase{Phase::Idle};
  std::vector<uint8_t> data;
  size_t dataPos{0};
  size_t phaseRemaining{0};
  std::array<uint8_t, 12> cdb{};
  size_t cdbPos{0};
  bool signature{false};
  bool overrun{false};

  void Reset() { *this = DeviceEmulator{}; active = true; }

  EmuDevice Selected() const { return (wregs[6] & 0x10) ? slave : master; }

  static uint8_t AtapiByte(uint32_t lba, size_t byte) {
    return static_cast<uint8_t>(lba * 29 + byte * 3 + (byte >> 8));
  }

  void StartData(std::vector<uint8_t> bytes) {
    data = std::move(bytes);
    dataPos = 0;
    phase = Phase::Data;
    NextPhase();
  }

  void NextPhase() {
    const size_t left = data.size() - dataPos;
    phaseRemaining = forcedByteCount >= 0 ? static_cast<size_t>(forcedByteCount) : std::min(left, atapiPhaseBytes);
  }

  uint8_t Status() {
    ++statusReads;
    if (Selected() == EmuDevice::Absent) return absentStatus;
    switch (phase) {
      case Phase::Idle: return 0x50;
      case Phase::Aborted: return 0x51;
      case Phase::Busy: return 0x80;
      case Phase::CheckCondition: return 0x51;
      case Phase::Identify:
      case Phase::Cdb:
      case Phase::Data: return 0x58;
    }
    return 0x50;
  }

  uint8_t Read(uint8_t reg) {
    if (reg == 7) return Status();
    if (reg == 1) return phase == Phase::CheckCondition ? 0x24 : (phase == Phase::Aborted ? 0x04 : 0);
    if (Selected() == EmuDevice::Atapi && (signature || phase == Phase::Idle) && phase != Phase::Data) {
      if (reg == 4) return 0x14;
      if (reg == 5) return 0xEB;
    }
    if (phase == Phase::Data) {
      if (reg == 4) return static_cast<uint8_t>(phaseRemaining);
      if (reg == 5) return static_cast<uint8_t>(phaseRemaining >> 8);
    }
    return 0;
  }

  void Command(uint8_t command) {
    commands.push_back(command);
    commandResets.push_back(g_mock.resetCount);
    const auto dev = Selected();
    if (dev == EmuDevice::Absent) return;
    if (command == 0xEC) {
      if (dev == EmuDevice::Atapi) {
        phase = Phase::Aborted;
        signature = true;
        return;
      }
      std::vector<uint8_t> id(512, 0);
      const char serial[] = "SERIAL42            ";
      for (size_t i = 0; i < 20; i += 2) {
        id[20 + i] = static_cast<uint8_t>(serial[i + 1]);
        id[20 + i + 1] = static_cast<uint8_t>(serial[i]);
      }
      id[2] = static_cast<uint8_t>(ataCylinders);
      id[3] = static_cast<uint8_t>(ataCylinders >> 8);
      id[6] = ataHeads;
      id[12] = ataSectorsPerTrack;
      id[120] = static_cast<uint8_t>(ataSectors);
      id[121] = static_cast<uint8_t>(ataSectors >> 8);
      id[122] = static_cast<uint8_t>(ataSectors >> 16);
      id[123] = static_cast<uint8_t>(ataSectors >> 24);
      id[99] = identifyLbaSupported ? 0x02 : 0;
      if (identifyCurrentGeometryValid) {
        id[106] |= 0x01;
        id[108] = static_cast<uint8_t>(ataCurrentCylinders);
        id[109] = static_cast<uint8_t>(ataCurrentCylinders >> 8);
        id[110] = static_cast<uint8_t>(ataCurrentHeads);
        id[111] = static_cast<uint8_t>(ataCurrentHeads >> 8);
        id[112] = static_cast<uint8_t>(ataCurrentSectorsPerTrack);
        id[113] = static_cast<uint8_t>(ataCurrentSectorsPerTrack >> 8);
        id[114] = static_cast<uint8_t>(ataCurrentSectors);
        id[115] = static_cast<uint8_t>(ataCurrentSectors >> 8);
        id[116] = static_cast<uint8_t>(ataCurrentSectors >> 16);
        id[117] = static_cast<uint8_t>(ataCurrentSectors >> 24);
      }
      if (identifyDmaSupported) {
        id[99] |= 0x01;
      }
      if (identifyUdmaValid) {
        id[106] |= 0x04;
        id[176] = identifyUdmaModes;
      }
      id[126] = identifyMwdmaModes;
      data = std::move(id);
      dataPos = 0;
      phase = Phase::Identify;
    } else if (command == 0xA1 && dev == EmuDevice::Atapi) {
      data.assign(512, 0);
      dataPos = 0;
      phase = Phase::Identify;
    } else if (command == 0xA0 && dev == EmuDevice::Atapi) {
      cdbPos = 0;
      phase = Phase::Cdb;
    } else if (command == 0xef && dev == EmuDevice::Ata) {
      configuredTransferMode = wregs[2];
      ++setTransferModeCount;
      phase = setTransferModeCount == hangSetTransferModeAt
                  ? Phase::Busy
                  : (failSetTransferMode ? Phase::Aborted : Phase::Idle);
    } else {
      phase = Phase::Idle;
    }
  }

  void WriteWord(uint16_t value) {
    if (phase != Phase::Cdb) return;
    cdb[cdbPos++] = static_cast<uint8_t>(value);
    cdb[cdbPos++] = static_cast<uint8_t>(value >> 8);
    if (cdbPos < 12) return;
    cdbs.push_back(cdb);
    if (atapiNoMedium) {
      phase = Phase::CheckCondition;
      return;
    }
    if (cdb[0] == 0x25) {
      std::vector<uint8_t> cap(8);
      for (unsigned i = 0; i < 4; ++i) cap[i] = static_cast<uint8_t>(atapiLastLba >> (24 - 8 * i));
      for (unsigned i = 0; i < 4; ++i) cap[4 + i] = static_cast<uint8_t>(atapiBlockLength >> (24 - 8 * i));
      const auto saved = atapiPhaseBytes;
      atapiPhaseBytes = 8;
      StartData(std::move(cap));
      atapiPhaseBytes = saved;
    } else if (cdb[0] == 0x28) {
      const uint32_t lba = (uint32_t{cdb[2]} << 24) | (uint32_t{cdb[3]} << 16) | (uint32_t{cdb[4]} << 8) | cdb[5];
      const uint32_t count = (uint32_t{cdb[7]} << 8) | cdb[8];
      std::vector<uint8_t> bytes(static_cast<size_t>(count) * 2048);
      for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = AtapiByte(lba + static_cast<uint32_t>(i / 2048), i % 2048);
      StartData(std::move(bytes));
    } else {
      phase = Phase::Idle;
    }
  }

  uint16_t ReadWord() {
    if (phase == Phase::Identify) {
      const uint16_t w = static_cast<uint16_t>(data[dataPos] | (data[dataPos + 1] << 8));
      dataPos += 2;
      if (dataPos >= data.size()) phase = Phase::Idle;
      return w;
    }
    if (phase != Phase::Data) return 0;
    if (dataPos + 1 >= data.size()) {
      overrun = true;
      return 0;
    }
    const uint16_t w = static_cast<uint16_t>(data[dataPos] | (data[dataPos + 1] << 8));
    dataPos += 2;
    if (phaseRemaining >= 2) phaseRemaining -= 2;
    if (dataPos >= data.size()) {
      phase = Phase::Idle;
    } else if (phaseRemaining == 0) {
      NextPhase();
    }
    return w;
  }
};

DeviceEmulator g_emu;

void MockAta::Reset() {
  g_emu.active = false;
  ResetState();
}

uint8_t ExpectedByte(uint32_t lba, size_t byte) {
  return static_cast<uint8_t>(lba * 17 + (byte / 2) * 14 + (byte % 2 ? 7 : 0));
}

struct AtaFixture {
  // The controller FDO must sit above the PDO in IO's topology table, so both
  // are created through IO; the master and slave disks share that PDO.
  kernel::KDevicePtr<kernel::KDevice> physicalDevice =
      (EnsureObjectManagerInitialized(), KE_IO_CreateDevice(nullptr, 0, {}, kernel::device_type::DiskController).value());
  kernel::KDevicePtr<kernel::KDeviceBus> busDevice = KE_IO_CreateBus(nullptr, 0, {}).value();
  kernel::KDeviceBus &bus = *busDevice;
  kernel::KDevice disk{};
  kernel::KDevice peerDisk{};

  explicit AtaFixture(uint32_t sectorCount = 4096, uint16_t controlBase = kControlBase) {
    EnsureObjectManagerInitialized();
    bus.deviceExtension = kernel::DataBuffer::Create<BusContext>();
    auto *busContext = KE_IO_GetDeviceContext<BusContext>(&(bus));
    busContext->ioBase = kIoBase;
    busContext->ctrlBase = controlBase;

    REQUIRE(KE_IO_AttachFilterDevice(busDevice, physicalDevice));
    disk.deviceType = kernel::device_type::Disk;
    disk.deviceExtension = kernel::DataBuffer::Create<AtaContext>();
    auto *diskContext = KE_IO_GetDeviceContext<AtaContext>(&(disk));
    diskContext->pdo = physicalDevice;
    diskContext->isAtapi = false;
    diskContext->isMaster = true;
    diskContext->sectorCount = sectorCount;
    diskContext->sectorSize = kAtaSectorSize;

    peerDisk.deviceType = kernel::device_type::Disk;
    peerDisk.deviceExtension = kernel::DataBuffer::Create<AtaContext>();
    auto *peerContext = KE_IO_GetDeviceContext<AtaContext>(&(peerDisk));
    peerContext->pdo = physicalDevice;
    peerContext->isAtapi = false;
    peerContext->isMaster = false;
    peerContext->sectorCount = sectorCount;
    peerContext->sectorSize = kAtaSectorSize;
  }

  kernel::KDevicePtr<kernel::KDevice> Device() {
    return kernel::KDevicePtr<kernel::KDevice>(&disk);
  }

  kernel::KDevicePtr<kernel::KDevice> PeerDevice() {
    return kernel::KDevicePtr<kernel::KDevice>(&peerDisk);
  }
};

void RequireReadBytes(const std::vector<uint8_t> &buffer, uint64_t offset) {
  for (size_t i = 0; i < buffer.size(); ++i) {
    const uint64_t position = offset + i;
    const auto lba = static_cast<uint32_t>(position / kAtaSectorSize);
    const auto byte = static_cast<size_t>(position % kAtaSectorSize);
    CHECK(buffer[i] == ExpectedByte(lba, byte));
  }
}

} // namespace

void test_bus_master_ports::OnStart() {
  if (!completeOnStart || !activeChannel || g_mock.commands.empty()) return;
  ++dmaStarts;
  const bool failed = failDmaCompletion && dmaStarts >= failDmaOnStart;
  const auto &command = g_mock.commands.back();
  const size_t bytes = activeChannel->dma.transferBytes;
  auto *bounce = g_fakeBounceBuffer.data();
  if (command.command == 0xc8) {
    for (size_t i = 0; i < bytes; ++i)
      bounce[i] = ExpectedByte(command.lba + static_cast<uint32_t>(i / kAtaSectorSize),
                               i % kAtaSectorSize);
  } else if (command.command == 0xca) {
    dmaWriteObserved.insert(dmaWriteObserved.end(), bounce, bounce + bytes);
  }
  registers[prd::kStatusOffset] = static_cast<uint8_t>(
      prd::kStatusInterrupt | (failed ? prd::kStatusError : 0));
  if (!deferDmaIsr && activeChannel->dma.isr) {
    activeChannel->dma.isr->service_routine(
        activeChannel->dma.isr, activeChannel->dma.isr->service_context);
  }
}

std::array<const kernel::CmPartialResourceDescriptor *, 8> g_assignedPorts{};
const kernel::CmPartialResourceDescriptor *g_assignedIrq{};
std::array<const kernel::CmPartialResourceDescriptor *, 8> g_assignedInterrupts{};
kernel::pci::DeviceInfo g_pciDeviceInfo{};
uint16_t g_pciCommand{1};
std::array<uint8_t, 256> g_pciConfig{};
bool g_pciConfigWriteFails{false};

kstd::error_code MockPciDeviceControl(const kernel::KDevicePtr<kernel::KDevice> &, uint32_t code,
                                      kstd::span<const uint8_t> input, kstd::span<uint8_t> out, size_t &transferred) {
  transferred = 0;
  if (code == kernel::pci::IOCTL_PCI_GET_DEVICE_INFO) {
    if (out.size() < sizeof(g_pciDeviceInfo)) return kernel::KernelError::InvalidArgument;
    __builtin_memcpy(out.data(), &g_pciDeviceInfo, sizeof(g_pciDeviceInfo));
    transferred = sizeof(g_pciDeviceInfo);
    return {};
  }
  if (code == kernel::pci::IOCTL_PCI_CONFIG_READ) {
    if (input.size() < sizeof(kernel::pci::ConfigRequest))
      return kernel::KernelError::InvalidArgument;
    if (out.size() < sizeof(uint32_t)) return kernel::KernelError::InvalidArgument;
    kernel::pci::ConfigRequest request{};
    __builtin_memcpy(&request, input.data(), sizeof(request));
    if (!request.width ||
        request.width > g_pciConfig.size() - request.offset)
      return kernel::KernelError::OutOfRange;
    uint32_t value = 0;
    if (request.offset == 0x04 && request.width == 2) {
      value = g_pciCommand;
    } else {
      for (uint8_t byte = 0; byte < request.width; ++byte)
        value |= static_cast<uint32_t>(g_pciConfig[request.offset + byte]) << (8 * byte);
    }
    __builtin_memcpy(out.data(), &value, sizeof(value));
    transferred = sizeof(value);
    return {};
  }
  if (code == kernel::pci::IOCTL_PCI_CONFIG_WRITE) {
    if (input.size() < sizeof(kernel::pci::ConfigRequest))
      return kernel::KernelError::InvalidArgument;
    if (g_pciConfigWriteFails) return kernel::KernelError::DeviceError;
    kernel::pci::ConfigRequest request{};
    __builtin_memcpy(&request, input.data(), sizeof(request));
    if (!request.width ||
        request.width > g_pciConfig.size() - request.offset)
      return kernel::KernelError::OutOfRange;
    for (uint8_t byte = 0; byte < request.width; ++byte)
      g_pciConfig[request.offset + byte] =
          static_cast<uint8_t>(request.value >> (8 * byte));
    if (request.offset == 0x04 && request.width == 2)
      g_pciCommand = static_cast<uint16_t>(request.value);
    return {};
  }
  return kernel::KernelError::Unsupported;
}

UNDOS_HAL_API_DEF void HAL_IO_Out8(uint16_t port, uint8_t value) noexcept {
  if (port >= 0xc000 && port <= 0xc00f) {
    if (!test_bus_master_ports::Decode(port)) return;
    const auto offset = static_cast<size_t>(port - test_bus_master_ports::base);
    if (offset == ata::prd::kCommandOffset) {
      test_bus_master_ports::writes.push_back('C');
      if (!(value & ata::prd::kCommandStart))
        test_bus_master_ports::finishOrder.push_back('C');
      test_bus_master_ports::registers[offset] = value;
      if (value & ata::prd::kCommandStart)
        test_bus_master_ports::OnStart();
    } else if (offset == ata::prd::kStatusOffset) {
      test_bus_master_ports::writes.push_back('S');
      test_bus_master_ports::finishOrder.push_back('S');
      test_bus_master_ports::statusWrites.push_back(value);
      test_bus_master_ports::registers[offset] &= static_cast<uint8_t>(~(value & 0x06));
    } else {
      test_bus_master_ports::registers[offset] = value;
    }
    return;
  }
  if (port >= 0x3f8 && port <= 0x3ff) {
    ++test_serial_ports::accesses;
    const auto reg = static_cast<size_t>(port - 0x3f8);
    if (reg != 2 && (reg != 0 || (test_serial_ports::registers[3] & 0x80)))
      test_serial_ports::registers[reg] = value;
    return;
  }
  if (port == g_portControlBase) {
    g_mock.resetWrites.push_back(value);
    if (value == 0x02) test_bus_master_ports::finishOrder.push_back('N');
    if (value & 0x04) {
      g_mock.srstAssertedAt = KE_TIME_GetSystemTime();
      g_mock.resetAsserted = true;
      g_mock.resetDelayPolls = 0;
      ++g_mock.resetCount;
    } else if (g_mock.resetAsserted) {
      if (g_emu.active && !(g_emu.hangSurvivesReset &&
                            g_emu.phase == DeviceEmulator::Phase::Busy))
        g_emu.phase = DeviceEmulator::Phase::Idle;
      g_mock.srstDeassertedAt = KE_TIME_GetSystemTime();
      test_time::SetSystemTime(g_mock.srstAssertedAt);
      g_mock.postResetClockStart = g_mock.srstAssertedAt;
      g_mock.postResetDelayPolls = 0;
      g_mock.postResetStatusSeen = false;
      g_mock.resetAsserted = false;
      g_mock.resetStatus = true;
      if (g_mock.resetCompletes) {
        g_mock.mode = StatusMode::Normal;
        g_mock.activeCommand = 0;
      }
    }
    return;
  }
  if (port < g_portIoBase || port > g_portIoBase + kStatus) return;
  const auto reg = static_cast<uint8_t>(port - g_portIoBase);
  if (g_emu.active) {
    if (reg == kStatus) g_emu.Command(value);
    else g_emu.wregs[reg] = value;
    return;
  }
  if (reg == kStatus) {
    g_mock.WriteCommand(value);
  } else {
    if (reg == 6 && g_mock.activeCommand == 0x20 &&
        g_mock.sectorIndex == g_mock.activeCount &&
        !g_mock.terminalObserved) {
      g_mock.protocolViolation = true;
    }
    g_mock.registers[reg] = value;
  }
}

UNDOS_HAL_API_DEF uint8_t HAL_IO_In8(uint16_t port) noexcept {
  if (port >= 0xc000 && port <= 0xc00f) {
    if (!test_bus_master_ports::Decode(port)) return 0;
    const auto offset = static_cast<size_t>(port - test_bus_master_ports::base);
    if (offset == ata::prd::kStatusOffset) ++test_bus_master_ports::statusReads;
    return test_bus_master_ports::registers[offset];
  }
  if (port >= 0x3f8 && port <= 0x3ff) {
    ++test_serial_ports::accesses;
    const auto reg = static_cast<size_t>(port - 0x3f8);
    if (reg == 5) return test_serial_ports::present.load() ? 0x20 : 0xFF;
    return test_serial_ports::registers[reg];
  }
  if (port == g_portControlBase) {
    if (g_emu.active) return g_emu.Read(kStatus);
    return g_mock.ReadStatus();
  }
  if (g_emu.active && port >= g_portIoBase && port <= g_portIoBase + kStatus) {
    if (port == g_portIoBase + kStatus && g_mock.resetStatus && !g_mock.postResetStatusSeen) {
      g_mock.postResetStatusSeen = true;
      g_mock.firstPostResetStatusAt = KE_TIME_GetSystemTime();
    }
    return g_emu.Read(static_cast<uint8_t>(port - g_portIoBase));
  }
  if (port == g_portIoBase + 1) return g_mock.registers[1];
  if (port == g_portIoBase + kStatus) {
    test_bus_master_ports::finishOrder.push_back('A');
    return g_mock.ReadStatus();
  }
  return 0;
}

UNDOS_HAL_API_DEF void HAL_IO_Out32(uint16_t port, uint32_t value) noexcept {
  if (port >= 0xc000 && port <= 0xc00f) {
    if (!test_bus_master_ports::Decode(port)) return;
    test_bus_master_ports::writes.push_back('P');
    const auto offset = static_cast<size_t>(port - test_bus_master_ports::base);
    for (size_t byte = 0; byte < sizeof(value) && offset + byte < test_bus_master_ports::registers.size(); ++byte)
      test_bus_master_ports::registers[offset + byte] = static_cast<uint8_t>(value >> (byte * 8));
  }
}

UNDOS_HAL_API_DEF void HAL_IO_Out16(uint16_t port, uint16_t value) noexcept {
  if (g_emu.active) {
    if (port == g_portIoBase + kData) g_emu.WriteWord(value);
    return;
  }
  if (port == g_portIoBase + kData) g_mock.WriteWord(value);
}

UNDOS_HAL_API_DEF uint16_t HAL_IO_In16(uint16_t port) noexcept {
  if (g_emu.active) return port == g_portIoBase + kData ? g_emu.ReadWord() : 0;
  return port == g_portIoBase + kData ? g_mock.ReadWord() : 0;
}

UNDOS_HAL_API_DEF void HAL_IO_Delay() noexcept {
  if (g_mock.resetAsserted) {
    ++g_mock.resetDelayPolls;
    if (g_mock.resetTornHighWord) {
      // Poll 1: torn sample with only the high word advanced. Poll 2: the
      // completed value after the single real tick. No further ticks.
      constexpr int64_t kHighWordStep = int64_t{1} << 32;
      const auto now = KE_TIME_GetSystemTime();
      if (g_mock.resetDelayPolls == 1) {
        test_time::SetSystemTime(now + kstd::chrono::nanoseconds(kHighWordStep));
      } else if (g_mock.resetDelayPolls == 2) {
        test_time::SetSystemTime(now + kMockPitTick);
      }
      return;
    }
    if (g_mock.resetDelayPolls <= g_mock.resetClockAdvanceLimit) {
      test_time::SetSystemTime(KE_TIME_GetSystemTime() + kMockPitTick);
    }
  } else if (g_mock.resetStatus && !g_mock.postResetStatusSeen) {
    // Post-deassert settle wait before the first status poll.
    ++g_mock.postResetDelayPolls;
    if (g_mock.postResetDelayPolls <= g_mock.postResetClockAdvanceLimit) {
      test_time::SetSystemTime(KE_TIME_GetSystemTime() + kMockPitTick);
    }
  }
}

UNDOS_KERNEL_API_DEF const kernel::CmPartialResourceDescriptor *KE_RES_FindAssigned(
    const kernel::KDevicePtr<kernel::KDevice> &device, kernel::ResourceType type, size_t index) noexcept {
  (void) device;
  if (type == kernel::ResourceType::Port && index < g_assignedPorts.size()) return g_assignedPorts[index];
  if (type == kernel::ResourceType::Interrupt && index < g_assignedInterrupts.size()) {
    if (g_assignedInterrupts[index]) return g_assignedInterrupts[index];
    if (index == 0) return g_assignedIrq;
  }
  return nullptr;
}

TEST_CASE("ATA CHS PIO transfers stay within track boundaries") {
  SECTION("read") {
    g_mock.Reset();
    AtaFixture fixture(1024u * kTestChsHeads * kTestChsSectorsPerTrack);
    auto *disk = KE_IO_GetDeviceContext<AtaContext>(&fixture.disk);
    disk->addressingMode = AtaAddressingMode::Chs;
    disk->cylinders = 1024;
    disk->heads = kTestChsHeads;
    disk->sectorsPerTrack = kTestChsSectorsPerTrack;
    std::array<uint8_t, 2 * kAtaSectorSize> output{};
    size_t transferred = 0;

    const auto status = Ata_Read(fixture.Device(), 62 * kAtaSectorSize,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);

    REQUIRE_FALSE(status);
    REQUIRE(transferred == output.size());
    RequireReadBytes(std::vector<uint8_t>(output.begin(), output.end()),
                     62 * kAtaSectorSize);
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE(g_mock.commands[0].lba == 62);
    REQUIRE(g_mock.commands[0].drive == 0xa0);
    REQUIRE(g_mock.commands[0].sectorNumber == 63);
    REQUIRE(g_mock.commands[0].cylinderLow == 0);
    REQUIRE(g_mock.commands[0].cylinderHigh == 0);
    REQUIRE(g_mock.commands[1].lba == 63);
    REQUIRE(g_mock.commands[1].drive == 0xa1);
    REQUIRE(g_mock.commands[1].sectorNumber == 1);
    REQUIRE_FALSE(g_mock.protocolViolation);
  }

  SECTION("write") {
    g_mock.Reset();
    AtaFixture fixture(1024u * kTestChsHeads * kTestChsSectorsPerTrack);
    auto *disk = KE_IO_GetDeviceContext<AtaContext>(&fixture.disk);
    disk->addressingMode = AtaAddressingMode::Chs;
    disk->cylinders = 1024;
    disk->heads = kTestChsHeads;
    disk->sectorsPerTrack = kTestChsSectorsPerTrack;
    std::array<uint8_t, 2 * kAtaSectorSize> input{};
    input.fill(0x5a);
    size_t transferred = 0;

    const auto status = Ata_Write(fixture.Device(), 62 * kAtaSectorSize,
        kstd::span<const uint8_t>(input.data(), input.size()), transferred);

    REQUIRE_FALSE(status);
    REQUIRE(transferred == input.size());
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE(g_mock.commands[0].lba == 62);
    REQUIRE(g_mock.commands[0].drive == 0xa0);
    REQUIRE(g_mock.commands[0].sectorNumber == 63);
    REQUIRE(g_mock.commands[1].lba == 63);
    REQUIRE(g_mock.commands[1].drive == 0xa1);
    REQUIRE(g_mock.commands[1].sectorNumber == 1);
    REQUIRE(g_mock.writtenWords.size() == input.size() / sizeof(uint16_t));
    REQUIRE(g_mock.completedWriteCommands == 2);
    REQUIRE_FALSE(g_mock.protocolViolation);
  }
}

TEST_CASE("ATA multi-sector reads") {
  SECTION("batches 1, 2, 255, 256, and 257 sectors") {
    for (const size_t sectors : {1u, 2u, 255u, 256u, 257u}) {
      g_mock.Reset();
      AtaFixture fixture;
      std::vector<uint8_t> output(sectors * kAtaSectorSize);
      size_t transferred = 0;
      const auto status = Ata_Read(fixture.Device(), 7 * kAtaSectorSize,
          kstd::span<uint8_t>(output.data(), output.size()), transferred);

      REQUIRE_FALSE(status);
      REQUIRE(transferred == output.size());
      RequireReadBytes(output, 7 * kAtaSectorSize);
      const size_t expectedCommands = sectors == 257 ? 2 : 1;
      REQUIRE(g_mock.commands.size() == expectedCommands);
      REQUIRE(g_mock.commands[0].command == 0x20);
      REQUIRE(g_mock.commands[0].features == 0);
      REQUIRE(g_mock.commands[0].lba == 7);
      REQUIRE(g_mock.commands[0].count == (sectors >= 256 ? 0 : sectors));
      REQUIRE(g_mock.readReadyPolls == sectors);
      REQUIRE(g_mock.completedReadCommands == expectedCommands);
      REQUIRE_FALSE(g_mock.protocolViolation);
      if (sectors == 257) {
        REQUIRE(g_mock.commands[1].command == 0x20);
        REQUIRE(g_mock.commands[1].features == 0);
        REQUIRE(g_mock.commands[1].lba == 263);
        REQUIRE(g_mock.commands[1].count == 1);
      }
    }
  }

  SECTION("unaligned byte range and destination preserve surrounding bytes") {
    g_mock.Reset();
    AtaFixture fixture;
    constexpr uint64_t offset = 19 * kAtaSectorSize + 13;
    constexpr size_t size = 1024 + 31;
    std::vector<uint8_t> guarded(size + 3, 0xa5);
    const size_t outputOffset =
        reinterpret_cast<uintptr_t>(guarded.data()) % alignof(uint16_t) == 0 ? 1 : 2;
    size_t transferred = 0;

    const auto status = Ata_Read(fixture.Device(), offset,
        kstd::span<uint8_t>(guarded.data() + outputOffset, size), transferred);

    REQUIRE_FALSE(status);
    REQUIRE(transferred == size);
    REQUIRE(reinterpret_cast<uintptr_t>(guarded.data() + outputOffset) % alignof(uint16_t) != 0);
    REQUIRE(guarded[outputOffset - 1] == 0xa5);
    REQUIRE(guarded[outputOffset + size] == 0xa5);
    REQUIRE_FALSE(g_mock.protocolViolation);
    REQUIRE(g_mock.readReadyPolls == 3);
    REQUIRE(g_mock.completedReadCommands == 3);
    RequireReadBytes(std::vector<uint8_t>(guarded.data() + outputOffset,
        guarded.data() + outputOffset + size), offset);

    g_mock.Reset();
    constexpr size_t fullReadSize = 2 * kAtaSectorSize;
    std::vector<uint8_t> unalignedFullRead(fullReadSize + 3, 0xa5);
    const size_t fullReadOffset =
        reinterpret_cast<uintptr_t>(unalignedFullRead.data()) % alignof(uint16_t) == 0 ? 1 : 2;
    transferred = 0;
    const auto fullReadStatus = Ata_Read(fixture.Device(), 12 * kAtaSectorSize,
        kstd::span<uint8_t>(unalignedFullRead.data() + fullReadOffset, fullReadSize), transferred);
    REQUIRE_FALSE(fullReadStatus);
    REQUIRE(transferred == fullReadSize);
    REQUIRE(reinterpret_cast<uintptr_t>(unalignedFullRead.data() + fullReadOffset) %
        alignof(uint16_t) != 0);
    REQUIRE(unalignedFullRead[fullReadOffset - 1] == 0xa5);
    REQUIRE(unalignedFullRead[fullReadOffset + fullReadSize] == 0xa5);
    REQUIRE_FALSE(g_mock.protocolViolation);
    RequireReadBytes(std::vector<uint8_t>(unalignedFullRead.data() + fullReadOffset,
        unalignedFullRead.data() + fullReadOffset + fullReadSize), 12 * kAtaSectorSize);
  }

  SECTION("capacity boundaries, highest LBA28, and zero-length reads") {
    g_mock.Reset();
    AtaFixture smallDisk(100);
    std::array<uint8_t, kAtaSectorSize> sector{};
    size_t transferred = 0;
    auto status = Ata_Read(smallDisk.Device(), 99 * kAtaSectorSize,
        kstd::span<uint8_t>(sector.data(), sector.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].lba == 99);
    REQUIRE_FALSE(g_mock.protocolViolation);

    g_mock.Reset();
    std::array<uint8_t, 2 * kAtaSectorSize> twoSectors{};
    transferred = 0;
    status = Ata_Read(smallDisk.Device(), 99 * kAtaSectorSize,
        kstd::span<uint8_t>(twoSectors.data(), twoSectors.size()), transferred);
    REQUIRE(status == kernel::KernelError::OutOfRange);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.empty());

    g_mock.Reset();
    transferred = 0;
    status = Ata_Read(smallDisk.Device(), 0, kstd::span<uint8_t>(), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.empty());
    status = Ata_Read(smallDisk.Device(), 101 * kAtaSectorSize, kstd::span<uint8_t>(), transferred);
    REQUIRE(status == kernel::KernelError::OutOfRange);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.empty());

    g_mock.Reset();
    AtaFixture lba28Disk(0xffffffffu);
    transferred = 0;
    status = Ata_Read(lba28Disk.Device(), (0x0ffffffeu * static_cast<uint64_t>(kAtaSectorSize)),
        kstd::span<uint8_t>(twoSectors.data(), twoSectors.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == twoSectors.size());
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].lba == 0x0ffffffeu);
    REQUIRE(g_mock.commands[0].count == 2);
    REQUIRE(g_mock.commands[0].lba + 1 == 0x0fffffffu);
    REQUIRE_FALSE(g_mock.protocolViolation);
  }

  SECTION("mid-batch and terminal errors preserve transferred counts") {
    g_mock.Reset();
    AtaFixture fixture;
    g_mock.errorSector = 1;
    std::array<uint8_t, 3 * kAtaSectorSize> output{};
    size_t transferred = 0;

    auto status = Ata_Read(fixture.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceError);
    REQUIRE(transferred == kAtaSectorSize);
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.resetCount == 0);
    REQUIRE_FALSE(g_mock.protocolViolation);
    RequireReadBytes(std::vector<uint8_t>(output.begin(), output.begin() + kAtaSectorSize), 0);

    g_mock.Reset();
    AtaFixture terminalFixture;
    g_mock.terminalStatus = 0x70;
    std::array<uint8_t, kAtaSectorSize> oneSector{};
    transferred = 0;
    status = Ata_Read(terminalFixture.Device(), 0,
        kstd::span<uint8_t>(oneSector.data(), oneSector.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceError);
    REQUIRE(transferred == oneSector.size());
    REQUIRE(g_mock.resetCount == 0);
  }

  SECTION("timeout recovery and poisoned-channel rejection") {
    g_mock.Reset();
    AtaFixture recoverable;
    g_mock.mode = StatusMode::Busy;
    std::array<uint8_t, kAtaSectorSize> output{};
    size_t transferred = 0;
    auto status = Ata_Read(recoverable.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::Timeout);
    REQUIRE(g_mock.resetCount == 1);
    REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
    REQUIRE_FALSE(KE_IO_GetDeviceContext<BusContext>(&(recoverable.bus))->unusable);
    g_mock.mode = StatusMode::Normal;
    transferred = 0;
    status = Ata_Read(recoverable.PeerDevice(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == output.size());
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE((g_mock.registers[6] & 0xf0) == 0xf0);
    REQUIRE_FALSE(g_mock.protocolViolation);

    std::array<uint8_t, 1> writeData{0x5a};
    for (const uint8_t absentStatus : {uint8_t{0}, uint8_t{0xff}}) {
      g_mock.Reset();
      AtaFixture noControl(4096, 0);
      g_mock.mode = StatusMode::Absent;
      g_mock.absentStatus = absentStatus;
      transferred = 0;
      status = Ata_Read(noControl.PeerDevice(), 0,
          kstd::span<uint8_t>(output.data(), output.size()), transferred);
      REQUIRE(status == kernel::KernelError::DeviceNotReady);
      REQUIRE(KE_IO_GetDeviceContext<BusContext>(&(noControl.bus))->unusable);
      REQUIRE(g_mock.resetCount == 0);
      const size_t commandsAfterFailure = g_mock.commands.size();
      transferred = 0;
      status = Ata_Read(noControl.Device(), 0,
          kstd::span<uint8_t>(output.data(), output.size()), transferred);
      REQUIRE(status == kernel::KernelError::DeviceNotReady);
      REQUIRE(g_mock.commands.size() == commandsAfterFailure);
      transferred = 0;
      status = Ata_Write(noControl.PeerDevice(), 0,
          kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred);
      REQUIRE(status == kernel::KernelError::DeviceNotReady);
      REQUIRE(g_mock.commands.size() == commandsAfterFailure);
    }

    g_mock.Reset();
    AtaFixture failedReset;
    g_mock.mode = StatusMode::Busy;
    g_mock.resetCompletes = false;
    transferred = 0;
    status = Ata_Read(failedReset.PeerDevice(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::Timeout);
    REQUIRE(g_mock.resetCount == 1);
    REQUIRE(KE_IO_GetDeviceContext<BusContext>(&(failedReset.bus))->unusable);
    const size_t commandsBeforeRejectedWrite = g_mock.commands.size();
    transferred = 0;
    status = Ata_Read(failedReset.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceNotReady);
    REQUIRE(g_mock.commands.size() == commandsBeforeRejectedWrite);
    transferred = 0;
    status = Ata_Write(failedReset.PeerDevice(), 0,
        kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceNotReady);
    REQUIRE(g_mock.commands.size() == commandsBeforeRejectedWrite);

    g_mock.Reset();
    AtaFixture lingeringDrq;
    g_mock.terminalStatus = 0x58;
    transferred = 0;
    status = Ata_Read(lingeringDrq.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::Timeout);
    REQUIRE(transferred == output.size());
    REQUIRE(g_mock.resetCount == 1);
    REQUIRE_FALSE(KE_IO_GetDeviceContext<BusContext>(&(lingeringDrq.bus))->unusable);
  }

  SECTION("recovery enforces SRST timing and requires a clean post-reset status") {
    std::array<uint8_t, kAtaSectorSize> output{};
    std::array<uint8_t, 1> writeData{0x5a};

    for (const uint8_t postResetStatus : {uint8_t{0x58}, uint8_t{0x51}, uint8_t{0x60}}) {
      g_mock.Reset();
      AtaFixture fixture;
      g_mock.mode = StatusMode::Busy;
      g_mock.postResetStatus = postResetStatus;
      size_t transferred = 0;

      const auto status = Ata_Read(fixture.Device(), 0,
          kstd::span<uint8_t>(output.data(), output.size()), transferred);

      REQUIRE(status == kernel::KernelError::Timeout);
      REQUIRE(transferred == 0);
      REQUIRE(g_mock.resetCount == 1);
      REQUIRE(g_mock.srstDeassertedAt - g_mock.srstAssertedAt >=
          kMockMinimumSrstPulse);
      REQUIRE(KE_IO_GetDeviceContext<BusContext>(&(fixture.bus))->unusable);
      const size_t commandsAfterRecovery = g_mock.commands.size();

      transferred = 99;
      const auto peerReadStatus = Ata_Read(fixture.PeerDevice(), 0,
          kstd::span<uint8_t>(output.data(), output.size()), transferred);
      REQUIRE(peerReadStatus == kernel::KernelError::DeviceNotReady);
      REQUIRE(transferred == 0);
      REQUIRE(g_mock.commands.size() == commandsAfterRecovery);

      transferred = 99;
      const auto peerWriteStatus = Ata_Write(fixture.PeerDevice(), 0,
          kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred);
      REQUIRE(peerWriteStatus == kernel::KernelError::DeviceNotReady);
      REQUIRE(transferred == 0);
      REQUIRE(g_mock.commands.size() == commandsAfterRecovery);
    }

    g_mock.Reset();
    AtaFixture dirtyDrq;
    g_mock.terminalStatus = 0x58;
    g_mock.postResetStatus = 0x58;
    size_t transferred = 0;
    const auto status = Ata_Read(dirtyDrq.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::Timeout);
    REQUIRE(transferred == output.size());
    REQUIRE(g_mock.resetCount == 1);
    REQUIRE(g_mock.srstDeassertedAt - g_mock.srstAssertedAt >=
        kMockMinimumSrstPulse);
    REQUIRE(KE_IO_GetDeviceContext<BusContext>(&(dirtyDrq.bus))->unusable);
    const size_t commandsAfterRecovery = g_mock.commands.size();

    transferred = 99;
    const auto peerReadStatus = Ata_Read(dirtyDrq.PeerDevice(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(peerReadStatus == kernel::KernelError::DeviceNotReady);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.size() == commandsAfterRecovery);

    transferred = 99;
    const auto peerWriteStatus = Ata_Write(dirtyDrq.PeerDevice(), 0,
        kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred);
    REQUIRE(peerWriteStatus == kernel::KernelError::DeviceNotReady);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.size() == commandsAfterRecovery);
  }

  SECTION("stalled reset clock returns boundedly and poisons the shared channel") {
    for (const unsigned clockAdvances : {0u, 1u}) {
      g_mock.Reset();
      AtaFixture fixture;
      g_mock.mode = StatusMode::Busy;
      g_mock.resetClockAdvanceLimit = clockAdvances;
      std::array<uint8_t, kAtaSectorSize> output{};
      std::array<uint8_t, 1> writeData{0x5a};
      size_t transferred = 99;

      const auto status = Ata_Read(fixture.Device(), 0,
          kstd::span<uint8_t>(output.data(), output.size()), transferred);

      REQUIRE(status == kernel::KernelError::Timeout);
      REQUIRE(transferred == 0);
      REQUIRE(g_mock.resetDelayPolls > 0);
      REQUIRE(g_mock.resetDelayPolls <= 1000000);
      REQUIRE(g_mock.resetCount == 1);
      REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
      REQUIRE_FALSE(g_mock.resetAsserted);
      REQUIRE(g_mock.srstDeassertedAt - g_mock.srstAssertedAt ==
          kMockPitTick * clockAdvances);
      REQUIRE(KE_IO_GetDeviceContext<BusContext>(&(fixture.bus))->unusable);
      REQUIRE(g_mock.commands.size() == 1);
      REQUIRE(g_mock.commands[0].command == 0x20);

      transferred = 99;
      const auto peerReadStatus = Ata_Read(fixture.PeerDevice(), 0,
          kstd::span<uint8_t>(output.data(), output.size()), transferred);
      REQUIRE(peerReadStatus == kernel::KernelError::DeviceNotReady);
      REQUIRE(transferred == 0);
      REQUIRE(g_mock.commands.size() == 1);

      transferred = 99;
      const auto peerWriteStatus = Ata_Write(fixture.PeerDevice(), 0,
          kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred);
      REQUIRE(peerWriteStatus == kernel::KernelError::DeviceNotReady);
      REQUIRE(transferred == 0);
      REQUIRE(g_mock.commands.size() == 1);
    }
  }

  SECTION("high-word-only change plus one low-word tick cannot satisfy the pulse") {
    g_mock.Reset();
    AtaFixture fixture;
    g_mock.mode = StatusMode::Busy;
    g_mock.resetTornHighWord = true;
    g_mock.postResetStatus = 0x50;
    test_time::SetSystemTime(kstd::chrono::nanoseconds{
        (int64_t{1} << 32) - (kMockPitTick.count() / 2)});
    std::array<uint8_t, kAtaSectorSize> output{};
    std::array<uint8_t, 1> writeData{0x5a};
    size_t transferred = 99;

    const auto status = Ata_Read(fixture.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);

    REQUIRE(status == kernel::KernelError::Timeout);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.resetCount == 1);
    REQUIRE(g_mock.resetDelayPolls == 1000000);
    REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
    REQUIRE_FALSE(g_mock.resetAsserted);
    REQUIRE(KE_IO_GetDeviceContext<BusContext>(&(fixture.bus))->unusable);
    const size_t commandsAfterRecovery = g_mock.commands.size();

    transferred = 99;
    const auto peerReadStatus = Ata_Read(fixture.PeerDevice(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(peerReadStatus == kernel::KernelError::DeviceNotReady);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.size() == commandsAfterRecovery);

    transferred = 99;
    const auto peerWriteStatus = Ata_Write(fixture.PeerDevice(), 0,
        kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred);
    REQUIRE(peerWriteStatus == kernel::KernelError::DeviceNotReady);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.size() == commandsAfterRecovery);
  }

  SECTION("two clock ticks across the low-word wrap permit recovery") {
    g_mock.Reset();
    AtaFixture fixture;
    g_mock.mode = StatusMode::Busy;
    test_time::SetSystemTime(kstd::chrono::nanoseconds{
        (int64_t{1} << 32) - (kMockPitTick.count() / 2)});
    std::array<uint8_t, kAtaSectorSize> output{};
    size_t transferred = 99;

    const auto status = Ata_Read(fixture.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);

    REQUIRE(status == kernel::KernelError::Timeout);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.resetCount == 1);
    REQUIRE(g_mock.resetDelayPolls == 2);
    REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
    REQUIRE_FALSE(KE_IO_GetDeviceContext<BusContext>(&(fixture.bus))->unusable);
    REQUIRE(g_mock.srstDeassertedAt - g_mock.srstAssertedAt == 2 * kMockPitTick);

    transferred = 0;
    const auto peerReadStatus = Ata_Read(fixture.PeerDevice(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE_FALSE(peerReadStatus);
    REQUIRE(transferred == output.size());
    REQUIRE(g_mock.commands.size() == 2);
    RequireReadBytes(std::vector<uint8_t>(output.begin(), output.end()), 0);
  }

  SECTION("writes batch full sectors up to the ATA count and LBA28 limits") {
    g_mock.Reset();
    AtaFixture fixture;
    for (const size_t sectors : {1u, 2u, 255u, 256u, 257u}) {
      g_mock.Reset();
      std::vector<uint8_t> data(sectors * kAtaSectorSize, 0x3c);
      size_t transferred = 0;
      const auto status = Ata_Write(fixture.Device(), 4 * kAtaSectorSize,
          kstd::span<const uint8_t>(data.data(), data.size()), transferred);
      REQUIRE_FALSE(status);
      REQUIRE(transferred == data.size());
      const size_t expectedCommands = sectors == 257 ? 2 : 1;
      REQUIRE(g_mock.commands.size() == expectedCommands);
      REQUIRE(g_mock.completedWriteCommands == expectedCommands);
      REQUIRE(g_mock.commands[0].command == 0x30);
      REQUIRE(g_mock.commands[0].lba == 4);
      REQUIRE(g_mock.commands[0].count == (sectors >= 256 ? 0 : sectors));
      REQUIRE(g_mock.writtenWords.size() == sectors * 256);
      REQUIRE(g_mock.writtenWords.front() == 0x3c3c);
      REQUIRE(g_mock.writtenWords.back() == 0x3c3c);
      REQUIRE_FALSE(g_mock.protocolViolation);
      REQUIRE(std::none_of(g_mock.commands.begin(), g_mock.commands.end(),
          [](const AtaCommand &command) { return command.command == 0xe7; }));
      if (sectors == 257) {
        REQUIRE(g_mock.commands[1].command == 0x30);
        REQUIRE(g_mock.commands[1].lba == 260);
        REQUIRE(g_mock.commands[1].count == 1);
      }
    }

    g_mock.Reset();
    AtaFixture lba28Disk(0xffffffffu);
    std::array<uint8_t, 2 * kAtaSectorSize> endWrite{};
    size_t transferred = 0;
    auto status = Ata_Write(lba28Disk.Device(), 0x0ffffffeu * static_cast<uint64_t>(kAtaSectorSize),
        kstd::span<const uint8_t>(endWrite.data(), endWrite.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == endWrite.size());
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].lba == 0x0ffffffeu);
    REQUIRE(g_mock.commands[0].count == 2);
    REQUIRE_FALSE(g_mock.protocolViolation);
  }

  SECTION("write errors report only completed sectors") {
    g_mock.Reset();
    AtaFixture fixture;
    g_mock.errorSector = 2;
    std::array<uint8_t, 3 * kAtaSectorSize> data{};
    size_t transferred = 0;
    auto status = Ata_Write(fixture.Device(), 0,
        kstd::span<const uint8_t>(data.data(), data.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceError);
    REQUIRE(transferred == kAtaSectorSize);
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].count == 3);
    REQUIRE(g_mock.writtenWords.size() == 2 * 256);
    REQUIRE_FALSE(g_mock.protocolViolation);

    g_mock.Reset();
    AtaFixture terminalFixture;
    g_mock.terminalStatus = 0x70;
    std::array<uint8_t, 2 * kAtaSectorSize> terminalData{};
    transferred = 0;
    status = Ata_Write(terminalFixture.Device(), 0,
        kstd::span<const uint8_t>(terminalData.data(), terminalData.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceError);
    REQUIRE(transferred == kAtaSectorSize);
    REQUIRE(g_mock.completedWriteCommands == 0);
    REQUIRE_FALSE(g_mock.protocolViolation);
  }

  SECTION("partial writes retain read-modify-write and explicit flush semantics") {
    g_mock.Reset();
    AtaFixture partialFixture;
    std::array<uint8_t, 7> partial{1, 2, 3, 4, 5, 6, 7};
    size_t transferred = 0;
    auto status = Ata_Write(partialFixture.Device(), 5 * kAtaSectorSize + 10,
        kstd::span<const uint8_t>(partial.data(), partial.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == partial.size());
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE(g_mock.commands[0].command == 0x20);
    REQUIRE(g_mock.commands[0].lba == 5);
    REQUIRE(g_mock.commands[0].count == 1);
    REQUIRE(g_mock.commands[1].command == 0x30);
    REQUIRE(g_mock.commands[1].lba == 5);
    REQUIRE(g_mock.commands[1].count == 1);
    REQUIRE(g_mock.writtenWords.size() == 256);
    REQUIRE(g_mock.writtenWords[0] == static_cast<uint16_t>(ExpectedByte(5, 0) |
        (static_cast<uint16_t>(ExpectedByte(5, 1)) << 8)));
    REQUIRE(g_mock.writtenWords[5] == 0x0201);
    REQUIRE(g_mock.writtenWords[8] == static_cast<uint16_t>(7 |
        (static_cast<uint16_t>(ExpectedByte(5, 17)) << 8)));

    g_mock.Reset();
    AtaFixture flushFixture;
    std::array<uint8_t, 2 * kAtaSectorSize> fullWrite{};
    fullWrite.fill(0x3c);
    transferred = 0;
    status = Ata_Write(flushFixture.Device(), 4 * kAtaSectorSize,
        kstd::span<const uint8_t>(fullWrite.data(), fullWrite.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == fullWrite.size());
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0x30);
    REQUIRE_FALSE(Ata_Flush(flushFixture.Device()));
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE(g_mock.commands[1].command == 0xe7);

    g_mock.Reset();
    AtaFixture noCache;
    g_mock.flushStatus = 0x51;
    g_mock.flushError = 0x04;
    REQUIRE_FALSE(Ata_Flush(noCache.Device()));
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0xe7);

    g_mock.Reset();
    AtaFixture flushError;
    g_mock.flushStatus = 0x51;
    g_mock.flushError = 0x40;
    REQUIRE(Ata_Flush(flushError.Device()) == kernel::KernelError::DeviceError);
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0xe7);
  }
}

namespace {

kernel::CmPartialResourceDescriptor MakePorts(uint32_t start, uint32_t length) {
  kernel::CmPartialResourceDescriptor d{};
  d.type = kernel::ResourceType::Port;
  d.share = kernel::ResourceShare::DeviceExclusive;
  d.start = start;
  d.length = length;
  return d;
}

kernel::CmPartialResourceDescriptor MakeIrq(uint32_t irq) {
  kernel::CmPartialResourceDescriptor d{};
  d.type = kernel::ResourceType::Interrupt;
  d.share = kernel::ResourceShare::Shared;
  d.start = irq;
  d.length = 1;
  return d;
}

// LocalMachine hive with Enum/<pdo instance>/Device Parameters for one PCI
// IDE function. A null identity leaves CompatibilityChannels absent.
struct AtaIdentityHive {
  static kstd::static_string<32> NextTag() {
    static unsigned counter = 0;
    kstd::static_string<32> tag;
    kstd::format(tag, "ata_ide_{}", counter++);
    return tag;
  }

  AtaIdentityHive(const kernel::KDevicePtr<kernel::KDevice> &pdo, const char *identity)
      : tag(NextTag()), hive(tag.data()) {
    pdo->instanceId = "PCI/VEN_8086#DEV_7111/00_01_1";
    auto pci = KE_CM_CreateKey(hive.enumKey, "PCI", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto device = KE_CM_CreateKey(pci, "VEN_8086#DEV_7111", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto instance = KE_CM_CreateKey(device, "00_01_1", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto parameters = KE_CM_CreateKey(instance, "Device Parameters", kernel::KConfigurationKeyAccess::ReadWrite).value();
    if (identity) hive.SetString(parameters, "CompatibilityChannels", identity);
  }

  kstd::static_string<32> tag;
  PnpEnumHiveFixture hive;
};

struct ChannelFixture {
  kernel::KObjectPtr<kernel::KDriverObject> driver;
  kernel::KDevicePtr<kernel::KDevice> pdo;
  kernel::KDevicePtr<kernel::KDeviceBus> fdo;
  kstd::static_string<32> name;
  std::unique_ptr<AtaIdentityHive> identity;
  ~ChannelFixture() {
    g_assignedPorts = {};
    g_assignedIrq = nullptr;
    g_assignedInterrupts = {};
  }

  ChannelFixture() {
    EnsureObjectManagerInitialized();
    static unsigned counter = 0;
    kstd::format(name, "ATAT{}", counter++);
    driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value_or(nullptr);
    pdo = KE_IO_CreateDevice(driver, 0, kstd::string_view{name.data(), name.size()}, kernel::device_type::Bus).value_or(nullptr);
    fdo = KE_IO_CreateBusWithContext<BusContext>(driver).value_or(nullptr);
    REQUIRE(KE_IO_AttachFilterDevice(fdo, pdo));
    g_lastReportedPdo = nullptr;
  }

  BusContext *Context() { return KE_IO_GetDeviceContext<BusContext>(fdo); }

  kstd::static_string<40> DiskName(int position) const {
    kstd::static_string<40> out;
    kstd::format(out, "{}-{}", kstd::string_view{name.data(), name.size()}, position);
    return out;
  }
};

// Restores this file's port, PCI, and grant fakes to their defaults and
// leaves the emulator inactive.
void ResetAtaMocks() {
  g_mock.Reset();
  g_portIoBase = kIoBase;
  g_portControlBase = kControlBase;
  g_assignedPorts = {};
  g_assignedIrq = nullptr;
  g_assignedInterrupts = {};
  g_pciDeviceInfo = {};
  g_pciCommand = 1;
  g_pciConfig.fill(0);
  g_pciConfigWriteFails = false;
  g_pciConfig[0x04] = 1;
  test_bus_master_ports::Reset();
}

void ResetEmulator() {
  ResetAtaMocks();
  g_emu.Reset();
  test_dispatch::Reset();
}

// Catch2 runs test cases in random order. Some ATA test cases only call
// g_mock.Reset() and expect the default port bases, so state that a PIIX4
// secondary-channel test case leaves (g_portIoBase = 0x170) must not leak.
struct AtaMockResetListener : Catch::EventListenerBase {
  using EventListenerBase::EventListenerBase;
  void testCaseStarting(Catch::TestCaseInfo const &) override { ResetAtaMocks(); }
};
CATCH_REGISTER_LISTENER(AtaMockResetListener)

// Grants one compatibility channel's command/control pair. The emulated
// drive decodes the granted ports; `identity` is CompatibilityChannels.
void ConfigurePiix4(ChannelFixture &channel, uint8_t udmaModes = 0x07,
                    bool slavePresent = false, uint8_t grantedChannel = 0,
                    const char *identity = "Primary") {
  InitFakeDmaAdapter();
  channel.driver->BusControl = MockPciDeviceControl;
  channel.driver->GetDmaAdapter = FakeDmaGetAdapter;
  g_pciDeviceInfo.classCode = 0x01;
  g_pciDeviceInfo.subClass = 0x01;
  g_pciDeviceInfo.progIf = 0x80;
  g_pciDeviceInfo.vendorId = 0x8086;
  g_pciDeviceInfo.deviceId = 0x7111;
  g_pciDeviceInfo.barCount = 5;
  g_pciDeviceInfo.irq = 10;
  g_pciDeviceInfo.bars[4] = {0xc000, 16, true};
  static auto bar4 = MakePorts(0xc000, 16);
  static kernel::CmPartialResourceDescriptor command{};
  static kernel::CmPartialResourceDescriptor control{};
  static kernel::CmPartialResourceDescriptor channelIrq{};
  static auto pciIrq = MakeIrq(10);
  command = MakePorts(grantedChannel ? 0x170 : 0x1f0, 8);
  control = MakePorts(grantedChannel ? 0x376 : 0x3f6, 1);
  channelIrq = MakeIrq(grantedChannel ? 15 : 14);
  g_portIoBase = static_cast<uint16_t>(command.start);
  g_portControlBase = static_cast<uint16_t>(control.start);
  test_bus_master_ports::base = static_cast<uint16_t>(0xc000 + 8 * grantedChannel);
  g_assignedPorts = {&bar4, &command, &control};
  g_assignedInterrupts = {&pciIrq, &channelIrq};
  // Destroy any previous hive first; its teardown unregisters LocalMachine.
  channel.identity.reset();
  channel.identity = std::make_unique<AtaIdentityHive>(channel.pdo, identity);
  g_emu.master = EmuDevice::Ata;
  g_emu.identifyDmaSupported = true;
  g_emu.identifyUdmaValid = true;
  g_emu.identifyUdmaModes = udmaModes;
  if (slavePresent) {
    g_emu.slave = EmuDevice::Ata;
    g_emu.identifyDmaSupported = true;
  }
}

void ConfigurePiix3(ChannelFixture &channel, uint8_t mwdmaModes = 0x07,
                    bool slavePresent = false, uint8_t grantedChannel = 0,
                    const char *identity = "Primary") {
  ConfigurePiix4(channel, 0, slavePresent, grantedChannel, identity);
  g_pciDeviceInfo.deviceId = 0x7010;
  g_emu.identifyUdmaValid = false;
  g_emu.identifyMwdmaModes = mwdmaModes;
}

} // namespace

TEST_CASE("ATA probe rejects a floating or empty bus promptly") {
  for (const uint8_t floating : {uint8_t{0xff}, uint8_t{0x00}}) {
    ResetEmulator();
    g_emu.absentStatus = floating;
    ChannelFixture channel;
    auto *ctx = channel.Context();
    ctx->ioBase = kIoBase;
    ctx->ctrlBase = kControlBase;
    const auto status = Ata_ProbeDevice(channel.pdo, channel.fdo, *ctx, 0, true, false, false);
    REQUIRE(status == kernel::KernelError::NotFound);
    REQUIRE(g_emu.commands.empty());
    REQUIRE(g_emu.statusReads <= 8);
    REQUIRE(g_lastReportedPdo == nullptr);
  }
}

TEST_CASE("ATA StartDevice validates the channel resource contract") {
  struct Case {
    uint32_t ioStart, ioLength;
    bool hasControl;
    uint32_t ctrlStart, ctrlLength;
  };
  for (const Case c : {Case{kIoBase, 7, true, kControlBase, 1},
                       Case{kIoBase, 8, false, 0, 0},
                       Case{kIoBase, 8, true, kControlBase, 0},
                       Case{0xfffc, 8, true, kControlBase, 1},
                       Case{kIoBase, 8, true, 0x10000, 1}}) {
    ResetEmulator();
    g_emu.master = EmuDevice::Ata;
    ChannelFixture channel;
    auto io = MakePorts(c.ioStart, c.ioLength);
    auto ctrl = MakePorts(c.ctrlStart, c.ctrlLength);
    g_assignedPorts = {&io, c.hasControl ? &ctrl : nullptr};
    REQUIRE(Ata_StartDevice(channel.fdo) == kernel::KernelError::InvalidResource);
    REQUIRE(channel.Context()->unusable);
    REQUIRE(channel.Context()->ioBase == 0);
    REQUIRE(g_mock.resetWrites.empty());
    REQUIRE(g_emu.commands.empty());
    REQUIRE(g_lastReportedPdo == nullptr);
  }
}

TEST_CASE("ATA accepts only chipset-validated PIIX3 MWDMA and PIIX4 UDMA") {
  kernel::pci::DeviceInfo info{};
  info.classCode = 0x01;
  info.subClass = 0x01;
  info.vendorId = 0x8086;
  info.deviceId = 0x7010;
  REQUIRE(Ata_PciIdeMwdmaLimit(info) == 2);
  REQUIRE(Ata_PciIdeUdmaLimit(info) == kAtaNoUdmaMode);

  info.deviceId = 0x7111;
  REQUIRE(Ata_PciIdeMwdmaLimit(info) == kAtaNoUdmaMode);
  REQUIRE(Ata_PciIdeUdmaLimit(info) == 2);

  info.subVendorId = 0x15ad;
  info.subDeviceId = 0x1976;
  REQUIRE(Ata_PciIdeUdmaLimit(info) == kAtaNoUdmaMode);
}

TEST_CASE("ATA PCI bus-master resources require a complete compatible BAR4 grant") {
  kernel::pci::DeviceInfo info{};
  info.classCode = 0x01;
  info.subClass = 0x01;
  info.progIf = 0x85;
  info.barCount = 5;
  info.bars[0] = {0x1f0, 8, true};
  info.bars[1] = {0x3f4, 4, true};
  info.bars[2] = {0x1000, 0x1000, false};
  info.bars[4] = {0xc000, 16, true};

  BusMasterIdeChannelResource primary{};
  REQUIRE(Ata_ResolveBusMasterIdeChannel(info, 0xc000, 16, 0, primary));
  REQUIRE(primary.barBase == 0xc000);
  REQUIRE(primary.barLength == 16);
  REQUIRE(primary.registerBase == 0xc000);

  BusMasterIdeChannelResource secondary{};
  REQUIRE(Ata_ResolveBusMasterIdeChannel(info, 0xc000, 16, 1, secondary));
  REQUIRE(secondary.registerBase == 0xc008);
  REQUIRE(secondary.registerBase - primary.registerBase == 8);

  SECTION("rejects unsupported, native-mode, and incomplete grants") {
    auto invalid = info;
    invalid.progIf = 0x05;
    REQUIRE_FALSE(Ata_ResolveBusMasterIdeChannel(invalid, 0xc000, 16, 0, primary));

    invalid = info;
    invalid.progIf = 0x04;
    REQUIRE_FALSE(Ata_ResolveBusMasterIdeChannel(invalid, 0xc000, 16, 0, primary));

    invalid = info;
    invalid.classCode = 0x02;
    REQUIRE_FALSE(Ata_ResolveBusMasterIdeChannel(invalid, 0xc000, 16, 0, primary));

    REQUIRE_FALSE(Ata_ResolveBusMasterIdeChannel(info, 0xc008, 16, 0, primary));
    REQUIRE_FALSE(Ata_ResolveBusMasterIdeChannel(info, 0xc000, 8, 0, primary));
    REQUIRE_FALSE(Ata_ResolveBusMasterIdeChannel(info, 0xc000, 16, 2, primary));
  }

  SECTION("rejects BAR ranges outside the I/O address space") {
    auto invalid = info;
    invalid.bars[4] = {0xfff0, 32, true};
    REQUIRE_FALSE(Ata_ResolveBusMasterIdeChannel(invalid, 0xfff0, 32, 0, primary));
  }
}

TEST_CASE("ATA PCI IDE grants are classified by BAR address and compatibility pairs") {
  kernel::pci::DeviceInfo info{};
  info.classCode = 0x01;
  info.subClass = 0x01;
  info.progIf = 0x80;
  info.barCount = 5;
  info.irq = 10;
  info.bars[4] = {0xc000, 16, true};
  auto bar4 = MakePorts(0xc000, 16);
  auto primaryCommand = MakePorts(0x1f0, 8);
  auto primaryControl = MakePorts(0x3f6, 1);
  auto primaryNativeControl = MakePorts(0x3f4, 4);
  auto secondaryCommand = MakePorts(0x170, 8);
  auto secondaryControl = MakePorts(0x376, 1);
  auto secondaryNativeControl = MakePorts(0x374, 4);
  auto irq10 = MakePorts(10, 1);
  auto irq14 = MakePorts(14, 1);
  auto irq15 = MakePorts(15, 1);
  const std::array irqList{&irq10, &irq14, &irq15};

  SECTION("BAR4 before compatibility pairs") {
    const std::array ports{&bar4, &primaryCommand, &primaryControl,
                           &secondaryCommand, &secondaryControl};
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  ports.data(), ports.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            irqList.data(), irqList.size()));
    REQUIRE(layout.bar4GrantIndex == 0);
    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[0].controlBase == 0x3f6);
    REQUIRE(layout.channels[0].irq == 14);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[1].commandBase == 0x170);
    REQUIRE(layout.channels[1].controlBase == 0x376);
    REQUIRE(layout.channels[1].irq == 15);
  }

  SECTION("BAR4 after compatibility pairs and stale BAR4") {
    const std::array ports{&primaryCommand, &primaryControl, &secondaryCommand,
                           &secondaryControl, &bar4};
    auto layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  ports.data(), ports.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            irqList.data(), irqList.size()));
    REQUIRE(layout.bar4GrantIndex == 4);
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[1].commandBase == 0x170);

    auto staleBar4 = MakePorts(0xc010, 16);
    const std::array stalePorts{&staleBar4, &primaryCommand, &primaryControl,
                                &secondaryCommand, &secondaryControl};
    layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  stalePorts.data(), stalePorts.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            irqList.data(), irqList.size()));
    REQUIRE(layout.bar4GrantIndex == kInvalidPciPortBarIndex);
    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[1].commandBase == 0x170);
  }

  SECTION("native, mixed and incomplete layouts") {
    info.progIf = 0x8f;
    info.bars[0] = {0x1f0, 8, true};
    info.bars[1] = {0x3f4, 4, true};
    info.bars[2] = {0x170, 8, true};
    info.bars[3] = {0x374, 4, true};
    const std::array nativePorts{&bar4, &secondaryNativeControl, &primaryCommand,
                                 &secondaryCommand, &primaryNativeControl};
    const std::array nativeIrqs{&irq10};
    auto layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  nativePorts.data(), nativePorts.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            nativeIrqs.data(), nativeIrqs.size()));
    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[0].controlBase == 0x3f6);
    REQUIRE(layout.channels[0].irq == 10);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[1].commandBase == 0x170);
    REQUIRE(layout.channels[1].controlBase == 0x376);

    info.progIf = 0x81;
    info.bars[2] = {};
    info.bars[3] = {};
    const std::array mixedPorts{&bar4, &primaryCommand, &primaryNativeControl,
                                &secondaryCommand, &secondaryControl};
    layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  mixedPorts.data(), mixedPorts.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            irqList.data(), irqList.size()));
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[1].commandBase == 0x170);

    info.progIf = 0x84;
    info.bars[0] = {};
    info.bars[1] = {};
    info.bars[2] = {0x170, 8, true};
    info.bars[3] = {0x374, 4, true};
    const std::array mixedPortsSecondaryNative{
        &bar4, &primaryCommand, &primaryControl, &secondaryCommand,
        &secondaryNativeControl};
    layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  mixedPortsSecondaryNative.data(), mixedPortsSecondaryNative.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            irqList.data(), irqList.size()));
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[1].commandBase == 0x170);

    info.progIf = 0x80;
    auto shortCommand = MakePorts(0x1f0, 7);
    const std::array shortPorts{&bar4, &shortCommand, &primaryControl};
    layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  shortPorts.data(), shortPorts.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            irqList.data(), irqList.size()));
    REQUIRE_FALSE(layout.channels[0].available);
    REQUIRE_FALSE(layout.channels[1].available);
  }
}

TEST_CASE("ATA PCI IDE secondary compatibility grants retain channel identity") {
  kernel::pci::DeviceInfo info{};
  info.classCode = 0x01;
  info.subClass = 0x01;
  info.progIf = 0x81;
  info.barCount = 5;
  info.irq = 10;
  info.bars[0] = {0x1f0, 8, true};
  info.bars[1] = {0x3f4, 4, true};
  info.bars[2] = {0x170, 8, true};
  info.bars[3] = {0x374, 4, true};
  info.bars[4] = {0xc000, 16, true};
  auto bar4 = MakePorts(0xc000, 16);
  auto primaryCommand = MakePorts(0x1f0, 8);
  auto primaryControl = MakePorts(0x3f4, 4);
  auto secondaryCommand = MakePorts(0x170, 8);
  auto secondaryControl = MakePorts(0x374, 4);
  auto pciIrq = MakeIrq(10);
  auto secondaryIrq = MakeIrq(15);
  const std::array ports{&bar4, &secondaryCommand, &primaryControl,
                         &secondaryControl, &primaryCommand};
  const std::array interrupts{&pciIrq, &secondaryIrq};

  const auto layout = Ata_ClassifyPciIdeGrants(
      info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                ports.data(), ports.size()),
      kstd::span<const kernel::CmPartialResourceDescriptor *const>(
          interrupts.data(), interrupts.size()));

  REQUIRE(layout.channels[0].available);
  REQUIRE(layout.channels[0].commandBase == 0x1f0);
  REQUIRE(layout.channels[0].controlBase == 0x3f6);
  REQUIRE(layout.channels[1].available);
  REQUIRE(layout.channels[1].commandBase == 0x170);
  REQUIRE(layout.channels[1].controlBase == 0x374);
  REQUIRE(layout.channels[1].irq == 15);

  BusMasterIdeChannelResource primary{};
  BusMasterIdeChannelResource secondary{};
  REQUIRE(Ata_ResolveBusMasterIdeChannel(info, bar4.start, bar4.length, 0, primary));
  REQUIRE(Ata_ResolveBusMasterIdeChannel(info, bar4.start, bar4.length, 1, secondary));
  REQUIRE(primary.registerBase == 0xc000);
  REQUIRE(secondary.registerBase == 0xc008);
}

TEST_CASE("ATA PCI IDE compatibility channel identity names the owner of each pair") {
  kernel::pci::DeviceInfo info{};
  info.classCode = 0x01;
  info.subClass = 0x01;
  info.progIf = 0x80;
  info.barCount = 5;
  info.irq = 10;
  info.bars[4] = {0xc000, 16, true};
  auto bar4 = MakePorts(0xc000, 16);
  auto primaryCommand = MakePorts(0x1f0, 8);
  auto primaryControl = MakePorts(0x3f6, 1);
  auto secondaryCommand = MakePorts(0x170, 8);
  auto secondaryControl = MakePorts(0x376, 1);
  auto irq10 = MakeIrq(10);
  auto irq14 = MakeIrq(14);
  auto irq15 = MakeIrq(15);
  using Ports = kstd::span<const kernel::CmPartialResourceDescriptor *const>;
  const std::array secondaryPorts{&bar4, &secondaryCommand, &secondaryControl};
  const std::array secondaryIrqs{&irq10, &irq15};

  SECTION("the hive value parser accepts only the documented names") {
    auto parse = [](const char *value) {
      return Ata_ParsePciIdeCompatibilityChannels(value, __builtin_strlen(value));
    };
    REQUIRE(parse("Primary") == AtaPciCompatibilityChannels::Primary);
    REQUIRE(parse("Secondary") == AtaPciCompatibilityChannels::Secondary);
    REQUIRE(parse("Both") == AtaPciCompatibilityChannels::Both);
    REQUIRE(parse("") == AtaPciCompatibilityChannels::Invalid);
    REQUIRE(parse("primary") == AtaPciCompatibilityChannels::Invalid);
    REQUIRE(parse("Prim") == AtaPciCompatibilityChannels::Invalid);
    REQUIRE(parse("BothX") == AtaPciCompatibilityChannels::Invalid);
    REQUIRE(Ata_ParsePciIdeCompatibilityChannels(nullptr, 0) ==
            AtaPciCompatibilityChannels::Invalid);
  }

  SECTION("a secondary-only grant stays on the secondary channel") {
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, Ports(secondaryPorts.data(), secondaryPorts.size()),
        Ports(secondaryIrqs.data(), secondaryIrqs.size()),
        AtaPciCompatibilityChannels::Secondary);
    REQUIRE(layout.compatibilityIdentityError == nullptr);
    REQUIRE(layout.bar4GrantIndex == 0);
    REQUIRE_FALSE(layout.channels[0].available);
    REQUIRE(layout.channels[0].commandBase == 0);
    REQUIRE(layout.channels[0].irq == 0);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[1].commandBase == 0x170);
    REQUIRE(layout.channels[1].controlBase == 0x376);
    REQUIRE(layout.channels[1].irq == 15);

    BusMasterIdeChannelResource secondary{};
    REQUIRE(Ata_ResolveBusMasterIdeChannel(info, bar4.start, bar4.length, 1, secondary));
    REQUIRE(secondary.registerBase == 0xc008);
  }

  SECTION("a primary-only grant stays on the primary channel") {
    const std::array ports{&bar4, &primaryCommand, &primaryControl};
    const std::array irqs{&irq10, &irq14};
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, Ports(ports.data(), ports.size()), Ports(irqs.data(), irqs.size()),
        AtaPciCompatibilityChannels::Primary);
    REQUIRE(layout.compatibilityIdentityError == nullptr);
    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[0].irq == 14);
    REQUIRE_FALSE(layout.channels[1].available);
  }

  SECTION("both pairs are assigned in channel order with or without the value") {
    const std::array ports{&bar4, &primaryCommand, &primaryControl,
                           &secondaryCommand, &secondaryControl};
    const std::array irqs{&irq10, &irq14, &irq15};
    for (const auto identity : {AtaPciCompatibilityChannels::Both,
                                AtaPciCompatibilityChannels::Unspecified}) {
      const auto layout = Ata_ClassifyPciIdeGrants(
          info, Ports(ports.data(), ports.size()), Ports(irqs.data(), irqs.size()), identity);
      REQUIRE(layout.compatibilityIdentityError == nullptr);
      REQUIRE(layout.channels[0].commandBase == 0x1f0);
      REQUIRE(layout.channels[0].irq == 14);
      REQUIRE(layout.channels[1].commandBase == 0x170);
      REQUIRE(layout.channels[1].irq == 15);
    }
  }

  SECTION("a lone pair without identity is ambiguous and assigns nothing") {
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, Ports(secondaryPorts.data(), secondaryPorts.size()),
        Ports(secondaryIrqs.data(), secondaryIrqs.size()));
    REQUIRE(layout.compatibilityIdentityError != nullptr);
    for (const auto &channel : layout.channels) {
      REQUIRE_FALSE(channel.available);
      REQUIRE(channel.commandBase == 0);
      REQUIRE(channel.irq == 0);
    }
  }

  SECTION("invalid or conflicting identity assigns no compatibility channel") {
    const std::array bothPorts{&bar4, &primaryCommand, &primaryControl,
                               &secondaryCommand, &secondaryControl};
    struct Case {
      AtaPciCompatibilityChannels identity;
      bool twoPairs;
    };
    for (const auto &c : {Case{AtaPciCompatibilityChannels::Invalid, true},
                          Case{AtaPciCompatibilityChannels::Both, false},
                          Case{AtaPciCompatibilityChannels::Secondary, true},
                          Case{AtaPciCompatibilityChannels::Primary, true}}) {
      const auto layout = c.twoPairs
          ? Ata_ClassifyPciIdeGrants(info, Ports(bothPorts.data(), bothPorts.size()),
                                     Ports(secondaryIrqs.data(), secondaryIrqs.size()), c.identity)
          : Ata_ClassifyPciIdeGrants(info, Ports(secondaryPorts.data(), secondaryPorts.size()),
                                     Ports(secondaryIrqs.data(), secondaryIrqs.size()), c.identity);
      REQUIRE(layout.compatibilityIdentityError != nullptr);
      REQUIRE_FALSE(layout.channels[0].available);
      REQUIRE_FALSE(layout.channels[1].available);
      REQUIRE(layout.channels[0].irq == 0);
      REQUIRE(layout.channels[1].irq == 0);
    }
  }

  SECTION("naming a native channel is rejected but native grants remain") {
    info.progIf = 0x81;
    info.bars[0] = {0x1f0, 8, true};
    info.bars[1] = {0x3f4, 4, true};
    auto nativeControl = MakePorts(0x3f4, 4);
    const std::array ports{&bar4, &primaryCommand, &nativeControl,
                           &secondaryCommand, &secondaryControl};
    const std::array irqs{&irq10, &irq15};
    auto layout = Ata_ClassifyPciIdeGrants(
        info, Ports(ports.data(), ports.size()), Ports(irqs.data(), irqs.size()),
        AtaPciCompatibilityChannels::Primary);
    REQUIRE(layout.compatibilityIdentityError != nullptr);
    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE_FALSE(layout.channels[1].available);

    layout = Ata_ClassifyPciIdeGrants(
        info, Ports(ports.data(), ports.size()), Ports(irqs.data(), irqs.size()),
        AtaPciCompatibilityChannels::Secondary);
    REQUIRE(layout.compatibilityIdentityError == nullptr);
    REQUIRE(layout.channels[0].commandBase == 0x1f0);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[1].commandBase == 0x170);
    REQUIRE(layout.channels[1].irq == 15);
  }
}

TEST_CASE("ATA PCI IDE compatibility IRQ grants preserve ambiguous and matching roles") {
  kernel::pci::DeviceInfo info{};
  info.classCode = 0x01;
  info.subClass = 0x01;
  info.progIf = 0x80;
  info.barCount = 5;
  info.irq = 10;
  info.bars[4] = {0xc000, 16, true};
  auto bar4 = MakePorts(0xc000, 16);
  auto primaryCommand = MakePorts(0x1f0, 8);
  auto primaryControl = MakePorts(0x3f6, 1);
  auto secondaryCommand = MakePorts(0x170, 8);
  auto secondaryControl = MakePorts(0x376, 1);
  auto irq10 = MakeIrq(10);
  auto irq14 = MakeIrq(14);
  auto irq15 = MakeIrq(15);
  auto irq16 = MakeIrq(16);

  using Span = kstd::span<const kernel::CmPartialResourceDescriptor *const>;

  SECTION("the PCI function IRQ is never given to a compatibility channel") {
    const std::array ports{&bar4, &primaryCommand, &primaryControl};
    const std::array interrupts{&irq10};
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, Span(ports.data(), ports.size()),
        Span(interrupts.data(), interrupts.size()),
        AtaPciCompatibilityChannels::Primary);

    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].irq == 0);
    REQUIRE(layout.compatibilityIrqError != nullptr);
  }

  SECTION("a partial IRQ list for two compatibility pairs assigns no IRQ") {
    const std::array ports{&bar4, &primaryCommand, &primaryControl,
                           &secondaryCommand, &secondaryControl};
    for (const auto &interrupts : {std::array{&irq14}, std::array{&irq15}}) {
      const auto layout = Ata_ClassifyPciIdeGrants(
          info, Span(ports.data(), ports.size()),
          Span(interrupts.data(), interrupts.size()));
      REQUIRE(layout.channels[0].available);
      REQUIRE(layout.channels[1].available);
      REQUIRE(layout.channels[0].irq == 0);
      REQUIRE(layout.channels[1].irq == 0);
      REQUIRE(layout.compatibilityIrqError != nullptr);
    }
    const std::array partialWithPci{&irq10, &irq14};
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, Span(ports.data(), ports.size()),
        Span(partialWithPci.data(), partialWithPci.size()));
    REQUIRE(layout.channels[0].irq == 0);
    REQUIRE(layout.channels[1].irq == 0);
    REQUIRE(layout.compatibilityIrqError != nullptr);
  }

  SECTION("mixed mode keeps the PCI IRQ on the native channel only") {
    info.progIf = 0x81;
    info.bars[0] = {0x1f0, 8, true};
    info.bars[1] = {0x3f4, 4, true};
    auto nativeControl = MakePorts(0x3f4, 4);
    const std::array ports{&bar4, &primaryCommand, &nativeControl,
                           &secondaryCommand, &secondaryControl};

    const std::array pciOnly{&irq10};
    auto layout = Ata_ClassifyPciIdeGrants(
        info, Span(ports.data(), ports.size()), Span(pciOnly.data(), pciOnly.size()));
    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].irq == 10);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[1].irq == 0);
    REQUIRE(layout.compatibilityIrqError != nullptr);

    const std::array both{&irq10, &irq15};
    layout = Ata_ClassifyPciIdeGrants(
        info, Span(ports.data(), ports.size()), Span(both.data(), both.size()));
    REQUIRE(layout.channels[0].irq == 10);
    REQUIRE(layout.channels[1].irq == 15);
    REQUIRE(layout.compatibilityIrqError == nullptr);

    // Secondary native: the compatibility primary must not take the PCI IRQ.
    info.progIf = 0x84;
    info.bars[0] = {};
    info.bars[1] = {};
    info.bars[2] = {0x170, 8, true};
    info.bars[3] = {0x374, 4, true};
    auto secondaryNativeControl = MakePorts(0x374, 4);
    const std::array secondaryNativePorts{&bar4, &primaryCommand, &primaryControl,
                                          &secondaryCommand, &secondaryNativeControl};
    layout = Ata_ClassifyPciIdeGrants(
        info, Span(secondaryNativePorts.data(), secondaryNativePorts.size()),
        Span(pciOnly.data(), pciOnly.size()));
    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[0].irq == 0);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[1].irq == 10);
  }

  SECTION("without a PCI function IRQ, positional compatibility grants are kept") {
    info.irq = -1;
    const std::array ports{&bar4, &primaryCommand, &primaryControl,
                           &secondaryCommand, &secondaryControl};
    const std::array interrupts{&irq14, &irq15};
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, Span(ports.data(), ports.size()),
        Span(interrupts.data(), interrupts.size()));
    REQUIRE(layout.channels[0].irq == 14);
    REQUIRE(layout.channels[1].irq == 15);
    REQUIRE(layout.compatibilityIrqError == nullptr);
  }

  SECTION("unmatched extra IRQ grants leave compatibility channels on PIO") {
    const std::array ports{&bar4, &primaryCommand, &primaryControl,
                           &secondaryCommand, &secondaryControl};
    const std::array interrupts{&irq14, &irq15, &irq16};
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  ports.data(), ports.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            interrupts.data(), interrupts.size()));

    REQUIRE(layout.channels[0].available);
    REQUIRE(layout.channels[1].available);
    REQUIRE(layout.channels[0].irq == 0);
    REQUIRE(layout.channels[1].irq == 0);
  }

  SECTION("an incomplete secondary pair is not assigned") {
    info.progIf = 0x81;
    info.bars[0] = {0x1f0, 8, true};
    info.bars[1] = {0x3f4, 4, true};
    info.bars[2] = {0x170, 8, true};
    auto nativeControl = MakePorts(0x3f4, 4);
    const std::array ports{&bar4, &primaryCommand, &nativeControl,
                           &secondaryCommand};
    const std::array interrupts{&irq15};
    const auto layout = Ata_ClassifyPciIdeGrants(
        info, kstd::span<const kernel::CmPartialResourceDescriptor *const>(
                  ports.data(), ports.size()),
        kstd::span<const kernel::CmPartialResourceDescriptor *const>(
            interrupts.data(), interrupts.size()));

    REQUIRE(layout.channels[0].available);
    REQUIRE_FALSE(layout.channels[1].available);
  }
}

TEST_CASE("ATA maps a granted PCI BAR4 slice without starting the bus-master engine") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  ChannelFixture channel;
  channel.driver->BusControl = MockPciDeviceControl;

  g_pciDeviceInfo.classCode = 0x01;
  g_pciDeviceInfo.subClass = 0x01;
  g_pciDeviceInfo.progIf = 0x81;
  g_pciDeviceInfo.barCount = 5;
  g_pciDeviceInfo.bars[0] = {kIoBase, 8, true};
  g_pciDeviceInfo.bars[1] = {0x3f4, 4, true};
  g_pciDeviceInfo.bars[4] = {0xc000, 16, true};
  g_pciDeviceInfo.irq = 10;
  auto command = MakePorts(kIoBase, 8);
  auto control = MakePorts(0x3f4, 4);
  auto busMaster = MakePorts(0xc000, 16);
  channel.driver->GetDmaAdapter = FakeDmaGetAdapter;
  g_assignedPorts = {&command, &control, &busMaster};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  REQUIRE(channel.Context()->ioBase == kIoBase);
  REQUIRE(channel.Context()->ctrlBase == kControlBase);
  REQUIRE(channel.Context()->busMasterIdeResource.registerBase == 0xc000);
  REQUIRE(channel.Context()->busMasterIdeResource.barLength == 16);
  REQUIRE(test_bus_master_ports::adapterAcquires == 0);
  REQUIRE(test_bus_master_ports::accesses == 0);
}

TEST_CASE("ATA starts PCI compatibility channels from LogConf grants") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  ChannelFixture channel;
  channel.identity = std::make_unique<AtaIdentityHive>(channel.pdo, "Primary");
  channel.driver->BusControl = MockPciDeviceControl;
  channel.driver->GetDmaAdapter = FakeDmaGetAdapter;

  g_pciDeviceInfo.classCode = 0x01;
  g_pciDeviceInfo.subClass = 0x01;
  g_pciDeviceInfo.progIf = 0x80;
  g_pciDeviceInfo.barCount = 5;
  g_pciDeviceInfo.irq = 10;
  g_pciDeviceInfo.bars[4] = {0xc000, 16, true};
  auto bar4 = MakePorts(0xc000, 16);
  auto command = MakePorts(kIoBase, 8);
  auto control = MakePorts(kControlBase, 1);
  auto pciIrq = MakeIrq(10);
  auto primaryIrq = MakeIrq(14);
  g_assignedPorts = {&bar4, &command, &control};
  g_assignedInterrupts = {&pciIrq, &primaryIrq};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  REQUIRE(channel.Context()->ioBase == kIoBase);
  REQUIRE(channel.Context()->ctrlBase == kControlBase);
  REQUIRE(channel.Context()->irq == 14);
  REQUIRE(channel.Context()->busMasterIdeResource.registerBase == 0xc000);
  REQUIRE(channel.Context()->secondary.ioBase == 0);
  REQUIRE(test_bus_master_ports::adapterAcquires == 0);
  REQUIRE(test_bus_master_ports::accesses == 0);
}

TEST_CASE("ATA starts a secondary-only PCI compatibility grant on the secondary channel") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel, 0x07, false, 1, "Secondary");

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  auto *ctx = channel.Context();
  REQUIRE(ctx->ioBase == 0);
  REQUIRE(ctx->ctrlBase == 0);
  REQUIRE(ctx->busMasterIdeResource.registerBase == 0);
  REQUIRE(ctx->secondary.ioBase == 0x170);
  REQUIRE(ctx->secondary.ctrlBase == 0x376);
  REQUIRE(ctx->secondary.irq == 15);
  REQUIRE(ctx->secondary.busMasterIdeResource.barBase == 0xc000);
  REQUIRE(ctx->secondary.busMasterIdeResource.registerBase == 0xc008);
  REQUIRE(ctx->secondary.hostController == AtaHostController::IntelPiix4);
  REQUIRE(ctx->secondary.dma.state == AtaDmaState::Prepared);

  REQUIRE(g_lastReportedPdo != nullptr);
  auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
  REQUIRE(disk->channelIndex == 1);
  REQUIRE(disk->transferMode == AtaTransferMode::Udma);
  REQUIRE(disk->udmaMode == 2);
  // PIIX4 secondary master: UDMA enable bit 2 and timing bits 9:8.
  REQUIRE(g_pciConfig[0x48] == 0x04);
  REQUIRE(g_pciConfig[0x4a] == 0x00);
  REQUIRE((g_pciConfig[0x4b] & 0x03) == 2);

  g_emu.active = false;
  g_mock.Reset();
  test_bus_master_ports::completeOnStart = true;
  test_bus_master_ports::activeChannel = &ctx->secondary;
  std::array<uint8_t, 2 * kAtaSectorSize> output{};
  size_t transferred = 0;
  REQUIRE_FALSE(Ata_Read(g_lastReportedPdo, 4 * kAtaSectorSize,
      kstd::span<uint8_t>(output.data(), output.size()), transferred));
  REQUIRE(transferred == output.size());
  REQUIRE(test_bus_master_ports::dmaStarts == 1);
  REQUIRE(test_bus_master_ports::secondarySliceAccesses > 0);
  REQUIRE(test_bus_master_ports::primarySliceAccesses == 0);
}

TEST_CASE("ATA starts a primary-only PCI compatibility grant on the primary channel") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel, 0x07, false, 0, "Primary");

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  auto *ctx = channel.Context();
  REQUIRE(ctx->ioBase == 0x1f0);
  REQUIRE(ctx->irq == 14);
  REQUIRE(ctx->busMasterIdeResource.registerBase == 0xc000);
  REQUIRE(ctx->secondary.ioBase == 0);
  REQUIRE(ctx->secondary.busMasterIdeResource.registerBase == 0);
  REQUIRE(KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo)->channelIndex == 0);
  REQUIRE(g_pciConfig[0x48] == 0x01);
  REQUIRE(g_pciConfig[0x4b] == 0x00);
  REQUIRE(test_bus_master_ports::secondarySliceAccesses == 0);
}

TEST_CASE("ATA starts both PCI compatibility channels from two ordered pairs") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel, 0x07, false, 0, "Both");
  auto secondaryCommand = MakePorts(0x170, 8);
  auto secondaryControl = MakePorts(0x376, 1);
  auto secondaryIrq = MakeIrq(15);
  g_assignedPorts[3] = &secondaryCommand;
  g_assignedPorts[4] = &secondaryControl;
  g_assignedInterrupts[2] = &secondaryIrq;

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  auto *ctx = channel.Context();
  REQUIRE(ctx->ioBase == 0x1f0);
  REQUIRE(ctx->irq == 14);
  REQUIRE(ctx->busMasterIdeResource.registerBase == 0xc000);
  REQUIRE(ctx->secondary.ioBase == 0x170);
  REQUIRE(ctx->secondary.ctrlBase == 0x376);
  REQUIRE(ctx->secondary.irq == 15);
  REQUIRE(ctx->secondary.busMasterIdeResource.registerBase == 0xc008);
}

TEST_CASE("ATA fails closed when PCI compatibility channel identity is ambiguous") {
  struct Case {
    const char *identity;
    bool secondaryPair;
  };
  for (const auto &c : {Case{nullptr, true}, Case{nullptr, false},
                        Case{"Middle", true}, Case{"Both", true}}) {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel, 0x07, false, c.secondaryPair ? 1 : 0, c.identity);
    test_bus_master_ports::base = 0xc000;

    REQUIRE(Ata_StartDevice(channel.fdo) == kernel::KernelError::InvalidResource);
    auto *ctx = channel.Context();
    REQUIRE(ctx->unusable);
    REQUIRE(ctx->ioBase == 0);
    REQUIRE(ctx->secondary.ioBase == 0);
    REQUIRE(ctx->irq == 0);
    REQUIRE(ctx->secondary.irq == 0);
    REQUIRE(ctx->busMasterIdeResource.registerBase == 0);
    REQUIRE(ctx->secondary.busMasterIdeResource.registerBase == 0);
    REQUIRE(g_lastReportedPdo == nullptr);
    REQUIRE(g_emu.setTransferModeCount == 0);
    REQUIRE(g_pciConfig[0x48] == 0);
    REQUIRE(g_pciConfig[0x4a] == 0);
    REQUIRE(g_pciConfig[0x4b] == 0);
    REQUIRE(test_bus_master_ports::adapterAcquires == 0);
    REQUIRE(test_bus_master_ports::accesses == 0);
  }
}

TEST_CASE("ATA does not access BAR4 when PCI I/O decode is disabled") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  g_pciCommand = 0;
  ChannelFixture channel;
  channel.driver->BusControl = MockPciDeviceControl;
  channel.driver->GetDmaAdapter = FakeDmaGetAdapter;

  g_pciDeviceInfo.classCode = 0x01;
  g_pciDeviceInfo.subClass = 0x01;
  g_pciDeviceInfo.progIf = 0x81;
  g_pciDeviceInfo.barCount = 5;
  g_pciDeviceInfo.bars[0] = {kIoBase, 8, true};
  g_pciDeviceInfo.bars[1] = {0x3f4, 4, true};
  g_pciDeviceInfo.bars[4] = {0xc000, 16, true};
  auto command = MakePorts(kIoBase, 8);
  auto control = MakePorts(0x3f4, 4);
  auto busMaster = MakePorts(0xc000, 16);
  g_assignedPorts = {&command, &control, &busMaster};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  REQUIRE(channel.Context()->ioBase == kIoBase);
  REQUIRE(channel.Context()->busMasterIdeResource.registerBase == 0);
  REQUIRE(test_bus_master_ports::accesses == 0);
  REQUIRE(test_bus_master_ports::adapterAcquires == 0);
}

TEST_CASE("ATA keeps PCI native PIO available when the BAR4 grant is missing") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  ChannelFixture channel;
  channel.driver->BusControl = MockPciDeviceControl;

  g_pciDeviceInfo.classCode = 0x01;
  g_pciDeviceInfo.subClass = 0x01;
  g_pciDeviceInfo.progIf = 0x81;
  g_pciDeviceInfo.barCount = 5;
  g_pciDeviceInfo.bars[0] = {kIoBase, 8, true};
  g_pciDeviceInfo.bars[1] = {0x3f4, 4, true};
  auto command = MakePorts(kIoBase, 8);
  auto control = MakePorts(0x3f4, 4);
  g_assignedPorts = {&command, &control};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  REQUIRE(channel.Context()->ioBase == kIoBase);
  REQUIRE(channel.Context()->busMasterIdeResource.registerBase == 0);
  REQUIRE(test_bus_master_ports::accesses == 0);
}

TEST_CASE("ATA startup maps the secondary native PCI channel's shared BAR4 slice") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  ChannelFixture channel;
  channel.driver->BusControl = MockPciDeviceControl;

  g_pciDeviceInfo.classCode = 0x01;
  g_pciDeviceInfo.subClass = 0x01;
  g_pciDeviceInfo.progIf = 0x84;
  g_pciDeviceInfo.barCount = 5;
  g_pciDeviceInfo.bars[2] = {kIoBase, 8, true};
  g_pciDeviceInfo.bars[3] = {0x3f4, 4, true};
  g_pciDeviceInfo.bars[4] = {0xc000, 16, true};
  auto command = MakePorts(kIoBase, 8);
  auto control = MakePorts(0x3f4, 4);
  auto busMaster = MakePorts(0xc000, 16);
  g_assignedPorts = {&command, &control, &busMaster};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  REQUIRE(channel.Context()->ioBase == 0);
  REQUIRE(channel.Context()->secondary.ioBase == kIoBase);
  REQUIRE(channel.Context()->secondary.ctrlBase == kControlBase);
  REQUIRE(channel.Context()->secondary.busMasterIdeResource.barBase == 0xc000);
  REQUIRE(channel.Context()->secondary.busMasterIdeResource.registerBase == 0xc008);
  REQUIRE(g_lastReportedPdo != nullptr);
  REQUIRE(KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo)->channelIndex == 1);
  REQUIRE(test_bus_master_ports::accesses == 0);
}

TEST_CASE("ATA I/O uses the disk's selected channel context") {
  g_mock.Reset();
  AtaFixture fixture;
  auto *bus = KE_IO_GetDeviceContext<BusContext>(&fixture.bus);
  auto *disk = KE_IO_GetDeviceContext<AtaContext>(&fixture.disk);
  bus->ioBase = 0x170;
  bus->secondary.ioBase = kIoBase;
  bus->secondary.ctrlBase = kControlBase;
  disk->channelIndex = 1;
  REQUIRE(bus->secondary.ioBase == kIoBase);
  REQUIRE_FALSE(bus->secondary.unusable);
  REQUIRE(disk->channelIndex == 1);
  const auto upper = KE_IO_AcquireUpperDevice(fixture.physicalDevice->id);
  REQUIRE(upper);
  const auto upperBus = upper.As<kernel::KDeviceBus>();
  REQUIRE(upperBus);
  const auto *upperContext = KE_IO_GetDeviceContext<BusContext>(upperBus);
  REQUIRE(upperContext->secondary.ioBase == kIoBase);

  std::array<uint8_t, kAtaSectorSize> output{};
  size_t transferred = 0;
  const auto status = Ata_Read(fixture.Device(), 0, kstd::span<uint8_t>(output.data(), output.size()), transferred);
  REQUIRE(g_mock.commands.size() == 1);
  REQUIRE_FALSE(status);
  REQUIRE(transferred == output.size());
  RequireReadBytes(std::vector<uint8_t>(output.begin(), output.end()), 0);
  REQUIRE(g_mock.completedReadCommands == 1);
}

TEST_CASE("ATA secondary channel retains its bus-master view across suspend and resume") {
  g_mock.Reset();
  ChannelFixture channel;
  auto *ctx = channel.Context();
  ctx->secondary.ioBase = kIoBase;
  ctx->secondary.ctrlBase = kControlBase;
  ctx->secondary.busMasterIdeResource = {0xc000, 16, 0xc008};

  REQUIRE_FALSE(Ata_Suspend(channel.fdo));
  REQUIRE_FALSE(Ata_Resume(channel.fdo));
  REQUIRE(ctx->secondary.busMasterIdeResource.registerBase == 0xc008);
  REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
}

TEST_CASE("ATA releases its PCI bus-master channel view after removal") {
  ChannelFixture channel;
  auto *ctx = channel.Context();
  ctx->busMasterIdeResource = {0xc000, 16, 0xc000};
  ctx->secondary.busMasterIdeResource = {0xc000, 16, 0xc008};

  REQUIRE_FALSE(Ata_RemoveDevice(channel.fdo));
  REQUIRE(ctx->busMasterIdeResource.barBase == 0);
  REQUIRE(ctx->busMasterIdeResource.barLength == 0);
  REQUIRE(ctx->busMasterIdeResource.registerBase == 0);
  REQUIRE(ctx->secondary.busMasterIdeResource.barBase == 0);
  REQUIRE(ctx->secondary.busMasterIdeResource.barLength == 0);
  REQUIRE(ctx->secondary.busMasterIdeResource.registerBase == 0);
}

TEST_CASE("ATA StartDevice times the soft reset and names disks by channel") {
  SECTION("master ATA disk") {
    ResetEmulator();
    g_emu.master = EmuDevice::Ata;
    ChannelFixture channel;
    auto io = MakePorts(kIoBase, 8);
    auto ctrl = MakePorts(kControlBase, 1);
    g_assignedPorts = {&io, &ctrl};
    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));

    REQUIRE_FALSE(channel.Context()->unusable);
    REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
    REQUIRE(g_mock.srstDeassertedAt - g_mock.srstAssertedAt >= kMockMinimumSrstPulse);
    REQUIRE(g_mock.postResetStatusSeen);
    REQUIRE(g_mock.firstPostResetStatusAt - g_mock.postResetClockStart >= 2 * kMockPitTick);
    REQUIRE(g_lastReportedPdo != nullptr);
    const auto expected = channel.DiskName(0);
    REQUIRE(g_lastReportedPdo->Name() == kstd::string_view{expected.data(), expected.size()});
    REQUIRE(g_lastReportedPdo->deviceType == kernel::device_type::Disk);
    const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    REQUIRE(disk->serial == "SERIAL42");
    REQUIRE(disk->sectorCount == 0x1234);
    REQUIRE(disk->sectorSize == kAtaSectorSize);
    REQUIRE_FALSE(disk->isAtapi);
    REQUIRE(disk->isMaster);
  }

  SECTION("slave-only channel") {
    ResetEmulator();
    g_emu.slave = EmuDevice::Ata;
    ChannelFixture channel;
    auto io = MakePorts(kIoBase, 8);
    auto ctrl = MakePorts(kControlBase, 1);
    g_assignedPorts = {&io, &ctrl};
    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    REQUIRE(g_lastReportedPdo != nullptr);
    const auto expected = channel.DiskName(1);
    REQUIRE(g_lastReportedPdo->Name() == kstd::string_view{expected.data(), expected.size()});
    REQUIRE_FALSE(KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo)->isMaster);
  }

  SECTION("a stopped clock poisons the channel before any probe") {
    for (const bool stallAssert : {true, false}) {
      ResetEmulator();
      g_emu.master = EmuDevice::Ata;
      if (stallAssert) g_mock.resetClockAdvanceLimit = 1;
      else g_mock.postResetClockAdvanceLimit = 1;
      ChannelFixture channel;
      auto io = MakePorts(kIoBase, 8);
      auto ctrl = MakePorts(kControlBase, 1);
      g_assignedPorts = {&io, &ctrl};
      REQUIRE(Ata_StartDevice(channel.fdo) == kernel::KernelError::Timeout);
      REQUIRE(channel.Context()->unusable);
      REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
      REQUIRE(g_emu.commands.empty());
      REQUIRE(g_lastReportedPdo == nullptr);
    }
  }
}

TEST_CASE("ATA exposes a CHS-only disk as usable media") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  g_emu.ataSectors = 0;
  g_emu.identifyLbaSupported = false;
  ChannelFixture channel;
  auto io = MakePorts(kIoBase, 8);
  auto ctrl = MakePorts(kControlBase, 1);
  g_assignedPorts = {&io, &ctrl};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  REQUIRE(g_lastReportedPdo != nullptr);
  const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
  REQUIRE(disk != nullptr);
  REQUIRE(disk->sectorCount == 1024u * 16u * 63u);

  kernel::KDiskMediaInfo media{};
  REQUIRE_FALSE(Ata_GetMediaInfo(g_lastReportedPdo, media));
  REQUIRE(media.sectorCount == 1024u * 16u * 63u);
}

TEST_CASE("ATA uses valid current CHS geometry when LBA28 is unavailable") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  g_emu.ataSectors = 0;
  g_emu.identifyLbaSupported = false;
  g_emu.identifyCurrentGeometryValid = true;
  g_emu.ataCurrentCylinders = 100;
  g_emu.ataCurrentHeads = 4;
  g_emu.ataCurrentSectorsPerTrack = 17;
  g_emu.ataCurrentSectors = 6790;
  ChannelFixture channel;
  auto io = MakePorts(kIoBase, 8);
  auto ctrl = MakePorts(kControlBase, 1);
  g_assignedPorts = {&io, &ctrl};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
  REQUIRE(disk != nullptr);
  REQUIRE(disk->addressingMode == AtaAddressingMode::Chs);
  REQUIRE(disk->cylinders == 100);
  REQUIRE(disk->heads == 4);
  REQUIRE(disk->sectorsPerTrack == 17);
  REQUIRE(disk->sectorCount == 6790);
}

TEST_CASE("ATA leaves a CHS-only disk without valid geometry not ready") {
  ResetEmulator();
  g_emu.master = EmuDevice::Ata;
  g_emu.ataSectors = 0;
  g_emu.ataCylinders = 0;
  g_emu.ataHeads = 0;
  g_emu.ataSectorsPerTrack = 0;
  g_emu.identifyLbaSupported = false;
  ChannelFixture channel;
  auto io = MakePorts(kIoBase, 8);
  auto ctrl = MakePorts(kControlBase, 1);
  g_assignedPorts = {&io, &ctrl};

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  REQUIRE(g_lastReportedPdo != nullptr);
  kernel::KDiskMediaInfo media{};
  REQUIRE(Ata_GetMediaInfo(g_lastReportedPdo, media) ==
          kernel::KernelError::DeviceNotReady);
}

TEST_CASE("ATA negotiates the highest shared validated UDMA mode") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel, 0x05);

  const auto startStatus = Ata_StartDevice(channel.fdo);
  REQUIRE_FALSE(startStatus);
  auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
  REQUIRE(disk != nullptr);
  REQUIRE(disk->supportedUdmaModes == 0x05);
  REQUIRE(disk->transferMode == AtaTransferMode::Udma);
  REQUIRE(disk->udmaMode == 2);
  REQUIRE(disk->transferModeLogged);
  REQUIRE(channel.Context()->hostController == AtaHostController::IntelPiix4);
  REQUIRE(channel.Context()->hostMaxUdmaMode == 2);
  REQUIRE(channel.Context()->dma.state == AtaDmaState::Prepared);
  REQUIRE(g_emu.setTransferModeCount == 1);
  REQUIRE(g_emu.configuredTransferMode == 0x42);
  REQUIRE((g_pciConfig[0x48] & 0x01) != 0);
  REQUIRE((g_pciConfig[0x4a] & 0x03) == 2);

  g_emu.active = false;
  REQUIRE_FALSE(Ata_Suspend(channel.fdo));
  const auto resumeStatus = Ata_Resume(channel.fdo);
  REQUIRE_FALSE(resumeStatus);
  REQUIRE(disk->transferMode == AtaTransferMode::Udma);
  REQUIRE(disk->udmaMode == 2);
  REQUIRE(g_pciConfig[0x48] & 0x01);
  REQUIRE(g_emu.setTransferModeCount == 1);
  REQUIRE(std::count_if(g_mock.commands.begin(), g_mock.commands.end(),
      [](const AtaCommand &command) { return command.command == 0xef; }) == 1);

  REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  REQUIRE((g_pciConfig[0x48] & 0x01) == 0);
  REQUIRE(disk->transferMode == AtaTransferMode::Pio);
}

TEST_CASE("ATA negotiates PIIX3 MWDMA and uses PIIX3 timing registers") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix3(channel, 0x05, true);

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  auto *context = channel.Context();
  auto *master = KE_IO_GetDeviceContext<AtaContext>(context->disks[0]);
  auto *slave = KE_IO_GetDeviceContext<AtaContext>(context->disks[1]);
  REQUIRE(context->hostController == AtaHostController::IntelPiix3);
  REQUIRE(context->hostMaxMwdmaMode == 2);
  REQUIRE(master != nullptr);
  REQUIRE(slave != nullptr);
  REQUIRE(master->supportedMwdmaModes == 0x05);
  REQUIRE(master->transferMode == AtaTransferMode::Mwdma);
  REQUIRE(master->mwdmaMode == 2);
  REQUIRE(master->udmaMode == kAtaNoUdmaMode);
  REQUIRE(slave->transferMode == AtaTransferMode::Mwdma);
  REQUIRE(slave->mwdmaMode == 2);
  REQUIRE(g_emu.setTransferModeCount == 2);
  REQUIRE(g_emu.configuredTransferMode == 0x22);
  REQUIRE((g_pciConfig[0x40] & 0x8d) == 0x0d);
  REQUIRE((g_pciConfig[0x41] & 0x23) == 0x23);
  REQUIRE((g_pciConfig[0x40] & 0xd0) == 0xd0);
  REQUIRE((g_pciConfig[0x41] & 0x40) != 0);
  REQUIRE((g_pciConfig[0x44] & 0x23) == 0x23);

  g_emu.active = false;
  REQUIRE_FALSE(Ata_Suspend(channel.fdo));
  REQUIRE_FALSE(Ata_Resume(channel.fdo));
  REQUIRE(master->transferMode == AtaTransferMode::Mwdma);
  REQUIRE(slave->transferMode == AtaTransferMode::Mwdma);
  REQUIRE((g_pciConfig[0x40] & 0x8d) == 0x0d);
  REQUIRE((g_pciConfig[0x40] & 0xd0) == 0xd0);

  g_mock.Reset();
  test_bus_master_ports::completeOnStart = true;
  test_bus_master_ports::activeChannel = context;
  std::array<uint8_t, kAtaSectorSize> output{};
  size_t transferred = 0;
  REQUIRE_FALSE(Ata_Read(context->disks[0], 4 * kAtaSectorSize,
      kstd::span<uint8_t>(output.data(), output.size()), transferred));
  REQUIRE(transferred == output.size());
  REQUIRE(test_bus_master_ports::dmaStarts == 1);

  REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  REQUIRE((g_pciConfig[0x40] & 0x0d) == 0);
  REQUIRE((g_pciConfig[0x40] & 0xd0) == 0);
}

TEST_CASE("ATA falls back to PIO when PIIX3 MWDMA negotiation fails") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix3(channel);
  g_emu.failSetTransferMode = true;

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
  REQUIRE(disk != nullptr);
  REQUIRE(disk->transferMode == AtaTransferMode::Pio);
  REQUIRE(disk->mwdmaMode == kAtaNoMwdmaMode);
  REQUIRE(g_emu.configuredTransferMode == 0x22);
  REQUIRE((g_pciConfig[0x40] & 0x0d) == 0);
  REQUIRE(test_bus_master_ports::adapterAcquires == 1);
  REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
}

TEST_CASE("ATA serializes master and slave DMA on one prepared channel") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel, 0x07, true);

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  auto *master = KE_IO_GetDeviceContext<AtaContext>(channel.Context()->disks[0]);
  auto *slave = KE_IO_GetDeviceContext<AtaContext>(channel.Context()->disks[1]);
  REQUIRE(master != nullptr);
  REQUIRE(slave != nullptr);
  REQUIRE(master->transferMode == AtaTransferMode::Udma);
  REQUIRE(slave->transferMode == AtaTransferMode::Udma);
  REQUIRE(test_bus_master_ports::adapterAcquires == 1);
  REQUIRE(channel.Context()->dmaReferences == 1);
  REQUIRE((g_pciConfig[0x48] & 0x03) == 0x03);
  REQUIRE((g_pciConfig[0x4a] & 0x33) == 0x22);

  g_emu.active = false;
  g_mock.Reset();
  test_bus_master_ports::completeOnStart = true;
  test_bus_master_ports::activeChannel = channel.Context();
  std::array<uint8_t, kAtaSectorSize> output{};
  size_t transferred = 0;
  REQUIRE_FALSE(Ata_Read(channel.Context()->disks[0], 4 * kAtaSectorSize,
      kstd::span<uint8_t>(output.data(), output.size()), transferred));
  REQUIRE(transferred == output.size());
  transferred = 0;
  REQUIRE_FALSE(Ata_Read(channel.Context()->disks[1], 9 * kAtaSectorSize,
      kstd::span<uint8_t>(output.data(), output.size()), transferred));
  REQUIRE(transferred == output.size());
  REQUIRE(g_mock.commands.size() == 2);
  REQUIRE(g_mock.commands[0].command == 0xc8);
  REQUIRE(g_mock.commands[0].drive == 0xe0);
  REQUIRE(g_mock.commands[0].lba == 4);
  REQUIRE(g_mock.commands[1].command == 0xc8);
  REQUIRE(g_mock.commands[1].drive == 0xf0);
  REQUIRE(g_mock.commands[1].lba == 9);
  REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
}

TEST_CASE("ATA self-test policy suppresses production UDMA during startup") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel);
  auto *context = channel.Context();
  context->ioBase = kIoBase;
  context->ctrlBase = kControlBase;
  context->irq = 14;
  context->hostController = AtaHostController::IntelPiix4;
  context->hostMaxUdmaMode = 2;
  context->busMasterIdeResource = {0xc000, 16, 0xc000};

  REQUIRE_FALSE(Ata_ProbeDevice(channel.pdo, channel.fdo, *context, 0,
                                true, false, true));
  const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
  REQUIRE(disk->transferMode == AtaTransferMode::Pio);
  REQUIRE(disk->transferModeLogged);
  REQUIRE(g_emu.setTransferModeCount == 0);
  REQUIRE(test_bus_master_ports::adapterAcquires == 0);
}

TEST_CASE("ATA retains PIO when drive, host, or setup cannot negotiate UDMA") {
  SECTION("host controller is not an implemented UDMA host") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    g_pciDeviceInfo.deviceId = 0x7010;

    const auto startStatus = Ata_StartDevice(channel.fdo);
    REQUIRE_FALSE(startStatus);
    const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->transferModeLogged);
    REQUIRE(disk->udmaMode == kAtaNoUdmaMode);
    REQUIRE(g_emu.setTransferModeCount == 0);
    REQUIRE(test_bus_master_ports::adapterAcquires == 0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("drive advertises no usable UDMA mode") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel, 0);

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->supportedUdmaModes == 0);
    REQUIRE(disk->transferModeLogged);
    REQUIRE(test_bus_master_ports::adapterAcquires == 0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("host timing write failure leaves PIO selected") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    g_pciConfigWriteFails = true;

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->udmaMode == kAtaNoUdmaMode);
    REQUIRE(disk->transferModeLogged);
    REQUIRE(g_emu.configuredTransferMode == 0);
    REQUIRE((g_pciConfig[0x48] & 0x01) == 0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("DMA adapter acquisition failure leaves PIO selected") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    test_bus_master_ports::failAdapterAcquire = true;

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->transferModeLogged);
    REQUIRE(test_bus_master_ports::commonAllocations == 0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("drive SET FEATURES failure disables host UDMA") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    g_emu.failSetTransferMode = true;

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->transferModeLogged);
    REQUIRE(g_emu.setTransferModeCount == 1);
    REQUIRE((g_pciConfig[0x48] & 0x01) == 0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("a compatibility channel without a safely owned IRQ uses PIO") {
    auto pciIrq = MakeIrq(10);
    for (const bool pciIrqOnly : {true, false}) {
      ResetEmulator();
      ChannelFixture channel;
      ConfigurePiix4(channel);
      if (pciIrqOnly) g_assignedInterrupts = {&pciIrq};
      else g_assignedInterrupts = {};

      REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
      auto *ctx = channel.Context();
      REQUIRE(ctx->ioBase == 0x1f0);
      REQUIRE(ctx->irq == 0);
      REQUIRE_FALSE(ctx->pciNativeMode);
      REQUIRE(ctx->busMasterIdeResource.registerBase == 0xc000);
      const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
      REQUIRE(disk->transferMode == AtaTransferMode::Pio);
      REQUIRE(disk->transferModeLogged);
      REQUIRE(g_emu.setTransferModeCount == 0);
      REQUIRE(test_bus_master_ports::adapterAcquires == 0);
      REQUIRE((g_pciConfig[0x48] & 0x01) == 0);
      REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
    }
  }

  SECTION("a native-mode PIIX4 channel stays on PIO in mixed mode") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel, 0x07, false, 0, "Secondary");
    g_pciDeviceInfo.progIf = 0x81;
    g_pciDeviceInfo.bars[0] = {0x1f0, 8, true};
    g_pciDeviceInfo.bars[1] = {0x3f4, 4, true};
    auto bar4 = MakePorts(0xc000, 16);
    auto nativeCommand = MakePorts(0x1f0, 8);
    auto nativeControl = MakePorts(0x3f4, 4);
    auto secondaryCommand = MakePorts(0x170, 8);
    auto secondaryControl = MakePorts(0x376, 1);
    auto pciIrq = MakeIrq(10);
    auto secondaryIrq = MakeIrq(15);
    g_assignedPorts = {&bar4, &nativeCommand, &nativeControl,
                       &secondaryCommand, &secondaryControl};
    g_assignedInterrupts = {&pciIrq, &secondaryIrq};

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *ctx = channel.Context();
    REQUIRE(ctx->ioBase == 0x1f0);
    REQUIRE(ctx->ctrlBase == 0x3f6);
    REQUIRE(ctx->irq == 10);
    REQUIRE(ctx->pciNativeMode);
    REQUIRE(ctx->hostController == AtaHostController::IntelPiix4);
    REQUIRE(ctx->busMasterIdeResource.registerBase == 0xc000);
    REQUIRE(ctx->secondary.ioBase == 0x170);
    REQUIRE(ctx->secondary.irq == 15);
    REQUIRE_FALSE(ctx->secondary.pciNativeMode);

    auto *disk = KE_IO_GetDeviceContext<AtaContext>(ctx->disks[0]);
    REQUIRE(disk != nullptr);
    REQUIRE(disk->supportedUdmaModes == 0x07);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->udmaMode == kAtaNoUdmaMode);
    REQUIRE(disk->transferModeLogged);
    REQUIRE(g_emu.setTransferModeCount == 0);
    REQUIRE(test_bus_master_ports::adapterAcquires == 0);
    REQUIRE((g_pciConfig[0x48] & 0x01) == 0);

    bool reset = true;
    REQUIRE(Ata_ConfigureUdmaMode(*ctx, *ctx, *disk, 2, &reset) ==
            kernel::KernelError::Unsupported);
    REQUIRE_FALSE(reset);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }
}

TEST_CASE("ATA recovers the channel after a SET FEATURES timeout") {
  auto identifyIndexes = [] {
    std::vector<size_t> indexes;
    for (size_t i = 0; i < g_emu.commands.size(); ++i)
      if (g_emu.commands[i] == 0xEC) indexes.push_back(i);
    return indexes;
  };

  SECTION("master timeout resets before PIO fallback and the slave probe") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel, 0x07, true);
    g_emu.hangSetTransferModeAt = 1;

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *context = channel.Context();
    REQUIRE_FALSE(context->unusable);
    REQUIRE(g_mock.resetCount == 2);
    const auto identifies = identifyIndexes();
    REQUIRE(identifies.size() == 2);
    REQUIRE(g_emu.commandResets[identifies[1]] == 2);

    auto *master = KE_IO_GetDeviceContext<AtaContext>(context->disks[0]);
    auto *slave = KE_IO_GetDeviceContext<AtaContext>(context->disks[1]);
    REQUIRE(master != nullptr);
    REQUIRE(slave != nullptr);
    REQUIRE(master->transferMode == AtaTransferMode::Pio);
    REQUIRE(master->udmaMode == kAtaNoUdmaMode);
    REQUIRE(master->transferModeLogged);
    REQUIRE((g_pciConfig[0x48] & 0x01) == 0);
    REQUIRE(slave->transferMode == AtaTransferMode::Udma);
    REQUIRE(g_emu.setTransferModeCount == 2);

    g_mock.Reset();
    std::array<uint8_t, kAtaSectorSize> output{};
    size_t transferred = 0;
    REQUIRE_FALSE(Ata_Read(context->disks[0], 4 * kAtaSectorSize,
        kstd::span<uint8_t>(output.data(), output.size()), transferred));
    REQUIRE(transferred == output.size());
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0x20);
    REQUIRE(g_mock.commands[0].drive == 0xe0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("slave timeout resets and forces the shared channel to PIO") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel, 0x07, true);
    g_emu.hangSetTransferModeAt = 2;

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *context = channel.Context();
    REQUIRE_FALSE(context->unusable);
    REQUIRE(g_mock.resetCount == 2);
    REQUIRE(g_emu.commands.back() == 0xef);
    auto *master = KE_IO_GetDeviceContext<AtaContext>(context->disks[0]);
    auto *slave = KE_IO_GetDeviceContext<AtaContext>(context->disks[1]);
    REQUIRE(master->transferMode == AtaTransferMode::Pio);
    REQUIRE(slave->transferMode == AtaTransferMode::Pio);
    REQUIRE((g_pciConfig[0x48] & 0x03) == 0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("failed recovery keeps the channel unavailable and skips the slave") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel, 0x07, true);
    g_emu.hangSetTransferModeAt = 1;
    g_emu.hangSurvivesReset = true;

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *context = channel.Context();
    REQUIRE(context->unusable);
    REQUIRE(g_mock.resetCount == 2);
    REQUIRE(identifyIndexes().size() == 1);
    REQUIRE(g_emu.commands.back() == 0xef);
    REQUIRE(context->disks[1] == nullptr);
    auto *master = KE_IO_GetDeviceContext<AtaContext>(context->disks[0]);
    REQUIRE(master->transferMode == AtaTransferMode::Pio);
    REQUIRE((g_pciConfig[0x48] & 0x01) == 0);

    const auto commandsBefore = g_emu.commands.size();
    std::array<uint8_t, kAtaSectorSize> output{};
    size_t transferred = 0;
    REQUIRE(Ata_Read(context->disks[0], 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred) ==
            kernel::KernelError::DeviceNotReady);
    REQUIRE(transferred == 0);
    REQUIRE(g_emu.commands.size() == commandsBefore);
    REQUIRE(g_mock.resetCount == 2);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("resume restore timeout resets before PIO fallback") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);

    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *context = channel.Context();
    auto *master = KE_IO_GetDeviceContext<AtaContext>(context->disks[0]);
    REQUIRE(master->transferMode == AtaTransferMode::Udma);
    g_emu.hangSetTransferModeAt = 2;

    REQUIRE_FALSE(Ata_Suspend(channel.fdo));
    REQUIRE(Ata_Resume(channel.fdo) == kernel::KernelError::Timeout);
    REQUIRE_FALSE(context->unusable);
    REQUIRE(g_mock.resetCount == 3);
    REQUIRE(master->transferMode == AtaTransferMode::Pio);
    REQUIRE((g_pciConfig[0x48] & 0x01) == 0);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }
}

TEST_CASE("ATA PIO fallback survives reset and suspend resume and serializes writes") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel, 0, true);

  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  auto *context = channel.Context();
  auto *master = KE_IO_GetDeviceContext<AtaContext>(context->disks[0]);
  auto *slave = KE_IO_GetDeviceContext<AtaContext>(context->disks[1]);
  REQUIRE(master != nullptr);
  REQUIRE(slave != nullptr);
  REQUIRE(master->transferMode == AtaTransferMode::Pio);
  REQUIRE(slave->transferMode == AtaTransferMode::Pio);
  REQUIRE(test_bus_master_ports::adapterAcquires == 0);
  REQUIRE(g_mock.resetWrites == (std::vector<uint8_t>{0x06, 0x02}));
  g_emu.active = false;
  REQUIRE_FALSE(Ata_Suspend(channel.fdo));
  REQUIRE_FALSE(Ata_Resume(channel.fdo));
  REQUIRE(master->transferMode == AtaTransferMode::Pio);
  REQUIRE(slave->transferMode == AtaTransferMode::Pio);

  g_mock.Reset();
  std::array<uint8_t, kAtaSectorSize> writeData{};
  size_t transferred = 0;
  REQUIRE_FALSE(Ata_Write(context->disks[0], 4 * kAtaSectorSize,
      kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred));
  REQUIRE(transferred == writeData.size());
  transferred = 0;
  REQUIRE_FALSE(Ata_Write(context->disks[1], 9 * kAtaSectorSize,
      kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred));
  REQUIRE(transferred == writeData.size());
  REQUIRE(g_mock.commands.size() == 2);
  REQUIRE(g_mock.commands[0].command == 0x30);
  REQUIRE(g_mock.commands[0].drive == 0xe0);
  REQUIRE(g_mock.commands[0].lba == 4);
  REQUIRE(g_mock.commands[1].command == 0x30);
  REQUIRE(g_mock.commands[1].drive == 0xf0);
  REQUIRE(g_mock.commands[1].lba == 9);
  REQUIRE(std::none_of(g_mock.commands.begin(), g_mock.commands.end(),
      [](const AtaCommand &command) { return command.command == 0xe7; }));

  REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
}

TEST_CASE("ATA uses bounded UDMA batches and reports uncertain failures once") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel);
  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
  auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
  REQUIRE(disk->transferMode == AtaTransferMode::Udma);

  g_emu.active = false;
  g_mock.Reset();
  test_bus_master_ports::completeOnStart = true;
  test_bus_master_ports::activeChannel = channel.Context();

  constexpr size_t sectors = 129;
  std::vector<uint8_t> output(sectors * kAtaSectorSize);
  size_t transferred = 0;
  auto status = Ata_Read(g_lastReportedPdo, 12 * kAtaSectorSize,
      kstd::span<uint8_t>(output.data(), output.size()), transferred);
  REQUIRE_FALSE(status);
  REQUIRE(transferred == output.size());
  RequireReadBytes(output, 12 * kAtaSectorSize);
  REQUIRE(g_mock.commands.size() == 2);
  REQUIRE(g_mock.commands[0].command == 0xc8);
  REQUIRE(g_mock.commands[0].count == 128);
  REQUIRE(g_mock.commands[0].lba == 12);
  REQUIRE(g_mock.commands[1].command == 0xc8);
  REQUIRE(g_mock.commands[1].count == 1);
  REQUIRE(g_mock.commands[1].lba == 140);
  REQUIRE(channel.Context()->dma.state == AtaDmaState::Prepared);

  g_mock.Reset();
  test_bus_master_ports::dmaWriteObserved.clear();
  std::vector<uint8_t> writeData(129 * kAtaSectorSize, 0x6d);
  transferred = 0;
  status = Ata_Write(g_lastReportedPdo, 300 * kAtaSectorSize,
      kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred);
  REQUIRE_FALSE(status);
  REQUIRE(transferred == writeData.size());
  REQUIRE(g_mock.commands.size() == 2);
  REQUIRE(g_mock.commands[0].command == 0xca);
  REQUIRE(g_mock.commands[0].count == 128);
  REQUIRE(g_mock.commands[0].lba == 300);
  REQUIRE(g_mock.commands[1].command == 0xca);
  REQUIRE(g_mock.commands[1].count == 1);
  REQUIRE(g_mock.commands[1].lba == 428);
  REQUIRE(test_bus_master_ports::dmaWriteObserved == writeData);
  REQUIRE(std::none_of(g_mock.commands.begin(), g_mock.commands.end(),
      [](const AtaCommand &command) { return command.command == 0xe7; }));

  g_mock.Reset();
  test_bus_master_ports::dmaWriteObserved.clear();
  std::array<uint8_t, 7> partial{1, 2, 3, 4, 5, 6, 7};
  transferred = 0;
  status = Ata_Write(g_lastReportedPdo, 400 * kAtaSectorSize + 10,
      kstd::span<const uint8_t>(partial.data(), partial.size()), transferred);
  REQUIRE_FALSE(status);
  REQUIRE(transferred == partial.size());
  REQUIRE(g_mock.commands.size() == 2);
  REQUIRE(g_mock.commands[0].command == 0xc8);
  REQUIRE(g_mock.commands[0].lba == 400);
  REQUIRE(g_mock.commands[1].command == 0xca);
  REQUIRE(g_mock.commands[1].lba == 400);
  REQUIRE(test_bus_master_ports::dmaWriteObserved.size() == kAtaSectorSize);
  for (size_t byte = 0; byte < kAtaSectorSize; ++byte) {
    const uint8_t expected = byte < 10
        ? ExpectedByte(400, byte)
        : byte < 17 ? partial[byte - 10] : ExpectedByte(400, byte);
    REQUIRE(test_bus_master_ports::dmaWriteObserved[byte] == expected);
  }

  g_mock.Reset();
  REQUIRE_FALSE(Ata_Flush(g_lastReportedPdo));
  REQUIRE(g_mock.commands.back().command == 0xe7);

  REQUIRE_FALSE(Ata_FallbackToPio(*channel.Context(), *channel.Context(), *disk));
  test_bus_master_ports::completeOnStart = false;
  REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
}

TEST_CASE("ATA DMA completion does not wait for deferred ISR dispatch") {
  ResetEmulator();
  ChannelFixture channel;
  ConfigurePiix4(channel);
  REQUIRE_FALSE(Ata_StartDevice(channel.fdo));

  g_emu.active = false;
  g_mock.Reset();
  test_bus_master_ports::completeOnStart = true;
  test_bus_master_ports::deferDmaIsr = true;
  test_bus_master_ports::activeChannel = channel.Context();

  constexpr size_t sectors = 129;
  const size_t bytes = sectors * kAtaSectorSize;
  SECTION("read") {
    std::vector<uint8_t> readData(bytes);
    size_t transferred = 0;
    test_bus_master_ports::statusReads = 0;
    REQUIRE_FALSE(Ata_Read(g_lastReportedPdo, 12 * kAtaSectorSize,
        kstd::span<uint8_t>(readData.data(), readData.size()), transferred));
    REQUIRE(transferred == bytes);
    RequireReadBytes(readData, 12 * kAtaSectorSize);
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE(test_bus_master_ports::statusReads <= 8);
  }
  SECTION("write") {
    std::vector<uint8_t> writeData(bytes);
    for (size_t i = 0; i < bytes; ++i)
      writeData[i] = static_cast<uint8_t>((i * 37 + i / kAtaSectorSize * 11 + 0x53) & 0xff);
    test_bus_master_ports::dmaWriteObserved.clear();
    size_t transferred = 0;
    test_bus_master_ports::statusReads = 0;
    REQUIRE_FALSE(Ata_Write(g_lastReportedPdo, 300 * kAtaSectorSize,
        kstd::span<const uint8_t>(writeData.data(), writeData.size()), transferred));
    REQUIRE(transferred == bytes);
    REQUIRE(test_bus_master_ports::dmaWriteObserved == writeData);
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE(test_bus_master_ports::statusReads <= 8);
  }
  REQUIRE(channel.Context()->dma.interruptCount == 0);

  const auto isr = channel.Context()->dma.isr;
  REQUIRE(isr);
  isr->service_routine(isr, isr->service_context);
  REQUIRE(channel.Context()->dma.interruptCount == 0);
  REQUIRE((test_bus_master_ports::registers[prd::kStatusOffset] &
           prd::kStatusInterrupt) == 0);
  REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
}

TEST_CASE("ATA retries only a DMA setup failure and never retries uncertain DMA") {
  SECTION("scatter-gather setup failure safely falls back to PIO") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    g_emu.active = false;
    g_mock.Reset();
    test_bus_master_ports::failScatterGather = true;

    std::array<uint8_t, kAtaSectorSize> output{};
    size_t transferred = 0;
    const auto status = Ata_Read(g_lastReportedPdo, 9 * kAtaSectorSize,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == output.size());
    RequireReadBytes(std::vector<uint8_t>(output.begin(), output.end()),
                     9 * kAtaSectorSize);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0x20);
    REQUIRE(g_mock.commands[0].lba == 9);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("DMA completion error returns zero bytes without retry") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    g_emu.active = false;
    g_mock.Reset();
    test_bus_master_ports::completeOnStart = true;
    test_bus_master_ports::failDmaCompletion = true;
    test_bus_master_ports::activeChannel = channel.Context();

    std::array<uint8_t, kAtaSectorSize> output{};
    size_t transferred = 99;
    const auto status = Ata_Read(g_lastReportedPdo, 17 * kAtaSectorSize,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceError);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0xc8);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->transferFallbackLogged);

    test_bus_master_ports::failDmaCompletion = false;
    g_mock.Reset();
    transferred = 0;
    const auto fallbackStatus = Ata_Read(g_lastReportedPdo,
        18 * kAtaSectorSize, kstd::span<uint8_t>(output.data(), output.size()),
        transferred);
    REQUIRE_FALSE(fallbackStatus);
    REQUIRE(transferred == output.size());
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0x20);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("failure after a completed batch preserves only prior progress") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    g_emu.active = false;
    g_mock.Reset();
    test_bus_master_ports::completeOnStart = true;
    test_bus_master_ports::failDmaCompletion = true;
    test_bus_master_ports::failDmaOnStart = 2;
    test_bus_master_ports::activeChannel = channel.Context();

    std::vector<uint8_t> output(129 * kAtaSectorSize);
    size_t transferred = 0;
    const auto status = Ata_Read(g_lastReportedPdo, 31 * kAtaSectorSize,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceError);
    REQUIRE(transferred == 128 * kAtaSectorSize);
    REQUIRE(g_mock.commands.size() == 2);
    REQUIRE(g_mock.commands[0].command == 0xc8);
    REQUIRE(g_mock.commands[0].count == 128);
    REQUIRE(g_mock.commands[1].command == 0xc8);
    REQUIRE(g_mock.commands[1].count == 1);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }

  SECTION("uncertain DMA write completion is not reported or retried") {
    ResetEmulator();
    ChannelFixture channel;
    ConfigurePiix4(channel);
    REQUIRE_FALSE(Ata_StartDevice(channel.fdo));
    auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    g_emu.active = false;
    g_mock.Reset();
    test_bus_master_ports::completeOnStart = true;
    test_bus_master_ports::failDmaCompletion = true;
    test_bus_master_ports::activeChannel = channel.Context();

    std::array<uint8_t, 2 * kAtaSectorSize> input{};
    size_t transferred = 99;
    const auto status = Ata_Write(g_lastReportedPdo, 23 * kAtaSectorSize,
        kstd::span<const uint8_t>(input.data(), input.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceError);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.commands.size() == 1);
    REQUIRE(g_mock.commands[0].command == 0xca);
    REQUIRE(disk->transferMode == AtaTransferMode::Pio);
    REQUIRE(disk->transferFallbackLogged);
    REQUIRE_FALSE(Ata_StopDevice(channel.fdo));
  }
}

TEST_CASE("ATAPI probe creates an Optical PDO with READ CAPACITY geometry") {
  SECTION("medium present") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    ChannelFixture channel;
    auto io = MakePorts(kIoBase, 8);
    auto ctrl = MakePorts(kControlBase, 1);
    g_assignedPorts = {&io, &ctrl};
    Ata_StartDevice(channel.fdo);
    REQUIRE(g_lastReportedPdo != nullptr);
    REQUIRE(g_lastReportedPdo->deviceType == kernel::device_type::Optical);
    const auto expected = channel.DiskName(0);
    REQUIRE(g_lastReportedPdo->Name() == kstd::string_view{expected.data(), expected.size()});
    const auto *disk = KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo);
    REQUIRE(disk->isAtapi);
    REQUIRE(disk->sectorSize == kAtapiSectorSize);
    REQUIRE(disk->sectorCount == 100);
    REQUIRE(std::find(g_emu.commands.begin(), g_emu.commands.end(), 0xA1) != g_emu.commands.end());
    REQUIRE(g_emu.cdbs.size() == 1);
    REQUIRE(g_emu.cdbs[0][0] == 0x25);
  }

  SECTION("no medium keeps the PDO with zero capacity") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    g_emu.atapiNoMedium = true;
    ChannelFixture channel;
    auto io = MakePorts(kIoBase, 8);
    auto ctrl = MakePorts(kControlBase, 1);
    g_assignedPorts = {&io, &ctrl};
    Ata_StartDevice(channel.fdo);
    REQUIRE(g_lastReportedPdo != nullptr);
    REQUIRE(g_lastReportedPdo->deviceType == kernel::device_type::Optical);
    REQUIRE(KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo)->sectorCount == 0);
    REQUIRE_FALSE(channel.Context()->unusable);
  }

  SECTION("non-2048 block length leaves the device without capacity") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    g_emu.atapiBlockLength = 512;
    ChannelFixture channel;
    auto io = MakePorts(kIoBase, 8);
    auto ctrl = MakePorts(kControlBase, 1);
    g_assignedPorts = {&io, &ctrl};
    Ata_StartDevice(channel.fdo);
    REQUIRE(g_lastReportedPdo != nullptr);
    REQUIRE(KE_IO_GetDeviceContext<AtaContext>(g_lastReportedPdo)->sectorCount == 0);
  }
}

namespace {

struct AtapiFixture : AtaFixture {
  explicit AtapiFixture(uint32_t sectors = 100) : AtaFixture(sectors) {
    disk.deviceType = kernel::device_type::Optical;
    auto *ctx = KE_IO_GetDeviceContext<AtaContext>(&(disk));
    ctx->isAtapi = true;
    ctx->sectorSize = kAtapiSectorSize;
  }
};

void RequireAtapiBytes(const uint8_t *buffer, size_t size, uint64_t offset) {
  for (size_t i = 0; i < size; ++i) {
    const uint64_t position = offset + i;
    CHECK(buffer[i] == DeviceEmulator::AtapiByte(static_cast<uint32_t>(position / kAtapiSectorSize),
                                                 static_cast<size_t>(position % kAtapiSectorSize)));
  }
}

} // namespace

TEST_CASE("ATAPI reads use PACKET READ(10) with 2048-byte sectors") {
  SECTION("multi-sector read is split into batches of at most 32") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    AtapiFixture fixture;
    std::vector<uint8_t> output(40 * kAtapiSectorSize);
    size_t transferred = 0;
    const auto status = Ata_Read(fixture.Device(), 3 * kAtapiSectorSize,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == output.size());
    REQUIRE(g_emu.cdbs.size() == 2);
    REQUIRE(g_emu.cdbs[0][0] == 0x28);
    REQUIRE(g_emu.cdbs[0][5] == 3);
    REQUIRE(g_emu.cdbs[0][8] == 32);
    REQUIRE(g_emu.cdbs[1][5] == 35);
    REQUIRE(g_emu.cdbs[1][8] == 8);
    REQUIRE(g_emu.wregs[4] == 0x00);
    REQUIRE(g_emu.wregs[5] == 0x08);
    REQUIRE_FALSE(g_emu.overrun);
    RequireAtapiBytes(output.data(), output.size(), 3 * kAtapiSectorSize);
  }

  SECTION("unaligned range preserves surrounding bytes") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    AtapiFixture fixture;
    constexpr uint64_t offset = 16 * kAtapiSectorSize + 100;
    constexpr size_t size = 2 * kAtapiSectorSize + 77;
    std::vector<uint8_t> guarded(size + 2, 0xa5);
    size_t transferred = 0;
    const auto status = Ata_Read(fixture.Device(), offset,
        kstd::span<uint8_t>(guarded.data() + 1, size), transferred);
    REQUIRE_FALSE(status);
    REQUIRE(transferred == size);
    REQUIRE(guarded.front() == 0xa5);
    REQUIRE(guarded.back() == 0xa5);
    RequireAtapiBytes(guarded.data() + 1, size, offset);
  }

  SECTION("capacity is enforced and writes are rejected before any I/O") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    AtapiFixture fixture(100);
    std::vector<uint8_t> output(2 * kAtapiSectorSize);
    size_t transferred = 0;
    auto status = Ata_Read(fixture.Device(), 99 * kAtapiSectorSize,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::OutOfRange);
    REQUIRE(g_emu.commands.empty());

    std::array<uint8_t, 4> data{1, 2, 3, 4};
    transferred = 99;
    status = Ata_Write(fixture.Device(), 0, kstd::span<const uint8_t>(data.data(), data.size()), transferred);
    REQUIRE(status == kernel::KernelError::Unsupported);
    REQUIRE(transferred == 0);
    REQUIRE(g_emu.commands.empty());
  }

  SECTION("an Optical PDO without ATAPI context, or a Disk PDO with one, is rejected") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    AtapiFixture fixture;
    fixture.disk.deviceType = kernel::device_type::Disk;
    std::vector<uint8_t> output(kAtapiSectorSize);
    size_t transferred = 0;
    REQUIRE(Ata_Read(fixture.Device(), 0, kstd::span<uint8_t>(output.data(), output.size()), transferred) ==
            kernel::KernelError::Unsupported);
    AtaFixture ata;
    ata.disk.deviceType = kernel::device_type::Optical;
    REQUIRE(Ata_Read(ata.Device(), 0, kstd::span<uint8_t>(output.data(), kAtaSectorSize), transferred) ==
            kernel::KernelError::Unsupported);
    REQUIRE(g_emu.commands.empty());
  }

  SECTION("device byte counts that are too large or misaligned are rejected") {
    for (const int forced : {4096, 1000, 0}) {
      ResetEmulator();
      g_emu.master = EmuDevice::Atapi;
      g_emu.forcedByteCount = forced;
      AtapiFixture fixture;
      std::vector<uint8_t> guarded(kAtapiSectorSize + 1, 0xa5);
      size_t transferred = 99;
      const auto status = Ata_Read(fixture.Device(), 0,
          kstd::span<uint8_t>(guarded.data(), kAtapiSectorSize), transferred);
      REQUIRE(status == kernel::KernelError::DeviceError);
      REQUIRE(transferred == 0);
      REQUIRE(guarded.back() == 0xa5);
      REQUIRE(guarded.front() == 0xa5);
      REQUIRE(g_mock.resetCount == 1);
    }
  }

  SECTION("no medium reports DeviceNotReady") {
    ResetEmulator();
    g_emu.master = EmuDevice::Atapi;
    g_emu.atapiNoMedium = true;
    AtapiFixture fixture;
    std::vector<uint8_t> output(kAtapiSectorSize);
    size_t transferred = 99;
    const auto status = Ata_Read(fixture.Device(), 0,
        kstd::span<uint8_t>(output.data(), output.size()), transferred);
    REQUIRE(status == kernel::KernelError::DeviceNotReady);
    REQUIRE(transferred == 0);
    REQUIRE(g_mock.resetCount == 0);
  }
}

  TEST_CASE("ATA bus-master DMA arms PRDs before start and reports completed bytes") {
    ResetEmulator();
    g_emu.active = false;
    InitFakeDmaAdapter();
    test_bus_master_ports::Reset();
    ChannelFixture fixture;
    auto *function = fixture.Context();
    function->ioBase = kIoBase;
    function->ctrlBase = kControlBase;
    function->irq = 14;
    function->busMasterIdeResource = {0xc000, 16, 0xc000};
    test_bus_master_ports::registers[prd::kStatusOffset] = 0x60;
    fixture.driver->GetDmaAdapter = FakeDmaGetAdapter;

    REQUIRE_FALSE(AtaDma_Acquire(*function, *function, fixture.fdo));
    REQUIRE(function->dmaAdapter == &g_fakeDmaAdapter);
    REQUIRE(function->dmaReferences == 1);
    REQUIRE_FALSE(AtaDma_Prepare(*function, *function));
    REQUIRE(function->dma.state == AtaDmaState::Prepared);
    REQUIRE_FALSE(AtaDma_Arm(*function, fixture.fdo,
                             kernel::DmaDirection::DeviceToSystem, 128));
    auto *table = function->dma.prdBuffer.as_ptr<prd::PrdEntry>();
    REQUIRE(table[0].base == 0x300000);
    REQUIRE(table[0].countFlags == prd::kEot);
    REQUIRE(function->dma.state == AtaDmaState::Armed);
    REQUIRE(test_bus_master_ports::registers[0] == prd::kCommandReadFromDevice);
    REQUIRE(test_bus_master_ports::statusWrites.front() == 0x66);
    REQUIRE_FALSE(AtaDma_Start(*function));
    REQUIRE((test_bus_master_ports::registers[0] & prd::kCommandStart) != 0);
    REQUIRE(test_bus_master_ports::writes ==
            (std::vector<char>{'F', 'P', 'S', 'C', 'C'}));

    test_bus_master_ports::registers[prd::kStatusOffset] |= prd::kStatusInterrupt;
    const auto driveStatus = HAL_IO_In8(kIoBase + kStatus);
    function->dma.isr->service_routine(
        function->dma.isr, function->dma.isr->service_context);
    const auto completion = AtaDma_Wait(*function, 1);
    CAPTURE(static_cast<unsigned>(test_bus_master_ports::registers[prd::kStatusOffset]),
            static_cast<unsigned>(driveStatus), static_cast<unsigned>(completion));
    REQUIRE(completion == prd::Completion::Complete);
    size_t transferred = 99;
    test_bus_master_ports::finishOrder.clear();
    REQUIRE_FALSE(AtaDma_Finish(*function, prd::Completion::Complete, transferred));
    REQUIRE(test_bus_master_ports::finishOrder ==
            (std::vector<char>{'C', 'A', 'S', 'N'}));
    REQUIRE(transferred == kAtaDmaBufferBytes);
    REQUIRE(function->dma.state == AtaDmaState::Prepared);
    REQUIRE((test_bus_master_ports::registers[0] & prd::kCommandStart) == 0);

    AtaDma_Release(*function, *function);
    REQUIRE(function->dma.state == AtaDmaState::Unavailable);
    REQUIRE(function->dmaAdapter == nullptr);
    REQUIRE(function->dmaReferences == 0);
    REQUIRE(test_bus_master_ports::commonAllocations == 2);
    REQUIRE(test_bus_master_ports::commonFrees == 2);
    REQUIRE(test_bus_master_ports::adapterPuts == 1);
    REQUIRE(test_dispatch::FakeHal().connectCount == 1);
    REQUIRE(test_dispatch::FakeHal().disconnectCount == 1);
    REQUIRE(test_bus_master_ports::disconnectCountAtFirstFree == 1);
    REQUIRE(std::all_of(test_bus_master_ports::statusWrites.begin(),
                        test_bus_master_ports::statusWrites.end(),
                        [](uint8_t value) { return value == 0x66; }));
    REQUIRE_FALSE(test_bus_master_ports::freeWhileStarted);
    REQUIRE(test_bus_master_ports::writes[0] == 'F');
    REQUIRE(test_bus_master_ports::writes[1] == 'P');
    REQUIRE(test_bus_master_ports::writes[2] == 'S');
    REQUIRE(test_bus_master_ports::writes[3] == 'C');
  }

  TEST_CASE("ATA bus-master DMA faults report no bytes and release only after stop") {
    ResetEmulator();
    g_emu.active = false;
    InitFakeDmaAdapter();
    test_bus_master_ports::Reset();
    ChannelFixture fixture;
    auto *function = fixture.Context();
    function->ioBase = kIoBase;
    function->ctrlBase = kControlBase;
    function->irq = 14;
    function->busMasterIdeResource = {0xc000, 16, 0xc000};
    fixture.driver->GetDmaAdapter = FakeDmaGetAdapter;

    REQUIRE_FALSE(AtaDma_Acquire(*function, *function, fixture.fdo));
    REQUIRE_FALSE(AtaDma_Prepare(*function, *function));
    REQUIRE_FALSE(AtaDma_Arm(*function, fixture.fdo,
                             kernel::DmaDirection::SystemToDevice, 2));
    REQUIRE((test_bus_master_ports::registers[0] & prd::kCommandReadFromDevice) == 0);
    REQUIRE_FALSE(AtaDma_Start(*function));

    size_t transferred = 99;
    REQUIRE(AtaDma_Finish(*function, prd::Completion::BusError, transferred) ==
            kernel::KernelError::DeviceError);
    REQUIRE(transferred == 0);
    REQUIRE(function->dma.state == AtaDmaState::Faulted);
    REQUIRE((test_bus_master_ports::registers[0] & prd::kCommandStart) == 0);
    AtaDma_Release(*function, *function);
    AtaDma_Release(*function, *function);
    REQUIRE(function->dma.state == AtaDmaState::Unavailable);
    REQUIRE(test_bus_master_ports::commonFrees == 2);
    REQUIRE(test_bus_master_ports::adapterPuts == 1);
    REQUIRE_FALSE(test_bus_master_ports::freeWhileStarted);

    REQUIRE_FALSE(AtaDma_Acquire(*function, *function, fixture.fdo));
    REQUIRE_FALSE(AtaDma_Prepare(*function, *function));
    REQUIRE_FALSE(AtaDma_Arm(*function, fixture.fdo,
                             kernel::DmaDirection::SystemToDevice, 2));
    REQUIRE_FALSE(AtaDma_Start(*function));
    AtaDma_Release(*function, *function);
    AtaDma_Release(*function, *function);
    REQUIRE(function->dma.state == AtaDmaState::Unavailable);
    REQUIRE(test_bus_master_ports::commonFrees == 4);
    REQUIRE(test_bus_master_ports::adapterPuts == 2);
    REQUIRE_FALSE(test_bus_master_ports::freeWhileStarted);
  }

  TEST_CASE("ATA bus-master DMA finish clears and reports every non-complete outcome") {
    struct Outcome {
      prd::Completion completion;
      kernel::KernelError error;
    };
    constexpr Outcome outcomes[] = {
        {prd::Completion::DeviceError, kernel::KernelError::DeviceError},
        {prd::Completion::BusError, kernel::KernelError::DeviceError},
        {prd::Completion::PrdShorterThanTransfer, kernel::KernelError::InvalidData},
        {prd::Completion::PrdLongerThanTransfer, kernel::KernelError::InvalidData},
        {prd::Completion::Timeout, kernel::KernelError::Timeout},
    };

    for (const auto &outcome: outcomes) {
      ResetEmulator();
      g_emu.active = false;
      InitFakeDmaAdapter();
      ChannelFixture fixture;
      auto *function = fixture.Context();
      function->ioBase = kIoBase;
      function->ctrlBase = kControlBase;
      function->irq = 14;
      function->busMasterIdeResource = {0xc000, 16, 0xc000};
      fixture.driver->GetDmaAdapter = FakeDmaGetAdapter;

      REQUIRE_FALSE(AtaDma_Acquire(*function, *function, fixture.fdo));
      REQUIRE_FALSE(AtaDma_Prepare(*function, *function));
      REQUIRE_FALSE(AtaDma_Arm(*function, fixture.fdo,
                               kernel::DmaDirection::DeviceToSystem, 2));
      REQUIRE_FALSE(AtaDma_Start(*function));
      if (outcome.completion == prd::Completion::Timeout) {
        test_bus_master_ports::registers[prd::kStatusOffset] = prd::kStatusActive;
        REQUIRE(AtaDma_Wait(*function, 0) == prd::Completion::Timeout);
      }

      size_t transferred = 99;
      REQUIRE(AtaDma_Finish(*function, outcome.completion, transferred) == outcome.error);
      REQUIRE(transferred == 0);
      REQUIRE(function->dma.state == AtaDmaState::Faulted);
      REQUIRE((test_bus_master_ports::registers[0] & prd::kCommandStart) == 0);
      REQUIRE((test_bus_master_ports::registers[prd::kStatusOffset] &
               (prd::kStatusError | prd::kStatusInterrupt)) == 0);
      REQUIRE(test_bus_master_ports::writes[
                  test_bus_master_ports::writes.size() - 3] == 'C');
      REQUIRE(test_bus_master_ports::writes[
                  test_bus_master_ports::writes.size() - 2] == 'S');
      REQUIRE(test_bus_master_ports::writes.back() == 'F');

      AtaDma_Release(*function, *function);
      REQUIRE(test_bus_master_ports::commonFrees == 2);
      REQUIRE(test_bus_master_ports::adapterPuts == 1);
      REQUIRE_FALSE(test_bus_master_ports::freeWhileStarted);
    }
  }

  TEST_CASE("ATA bus-master simplex permits only one prepared channel") {
    ResetEmulator();
    g_emu.active = false;
    InitFakeDmaAdapter();
    test_bus_master_ports::Reset();
    test_bus_master_ports::registers[prd::kStatusOffset] = prd::kStatusSimplex;
    test_bus_master_ports::registers[8 + prd::kStatusOffset] = prd::kStatusSimplex;
    ChannelFixture fixture;
    auto *function = fixture.Context();
    function->irq = 14;
    function->secondary.irq = 15;
    function->busMasterIdeResource = {0xc000, 16, 0xc000};
    function->secondary.busMasterIdeResource = {0xc000, 16, 0xc008};
    fixture.driver->GetDmaAdapter = FakeDmaGetAdapter;

    REQUIRE_FALSE(AtaDma_Acquire(*function, *function, fixture.fdo));
    REQUIRE_FALSE(AtaDma_Acquire(*function, function->secondary, fixture.fdo));
    REQUIRE_FALSE(AtaDma_Prepare(*function, *function));
    REQUIRE(AtaDma_Prepare(*function, function->secondary) ==
            kernel::KernelError::ResourceConflict);
    REQUIRE(function->simplexChannelPrepared);
    AtaDma_Release(*function, *function);
    AtaDma_Release(*function, function->secondary);
    REQUIRE_FALSE(function->simplexChannelPrepared);
    REQUIRE(test_bus_master_ports::adapterPuts == 1);
  }

  TEST_CASE("ATA DMA requires and acknowledges only its bus-master IRQ") {
    ResetEmulator();
    InitFakeDmaAdapter();
    ChannelFixture fixture;
    auto *function = fixture.Context();
    function->ioBase = kIoBase;
    function->ctrlBase = kControlBase;
    function->irq = 14;
    function->busMasterIdeResource = {0xc000, 16, 0xc000};
    fixture.driver->GetDmaAdapter = FakeDmaGetAdapter;

    REQUIRE_FALSE(AtaDma_Acquire(*function, *function, fixture.fdo));
    REQUIRE_FALSE(AtaDma_Prepare(*function, *function));
    REQUIRE(function->dma.isr);
    const auto isr = function->dma.isr;
    const auto statusReads = g_emu.statusReads;
    isr->service_routine(function->dma.isr, function->dma.isr->service_context);
    REQUIRE(function->dma.interruptCount == 0);
    REQUIRE(g_emu.statusReads == statusReads);

    test_bus_master_ports::registers[prd::kStatusOffset] = prd::kStatusInterrupt;
    isr->service_routine(function->dma.isr, function->dma.isr->service_context);
    REQUIRE(function->dma.interruptCount == 1);
    REQUIRE(g_emu.statusReads == statusReads + 1);
    REQUIRE(function->dma.state == AtaDmaState::Prepared);
    AtaDma_Release(*function, *function);
    REQUIRE(test_dispatch::FakeHal().connectCount == 1);
    REQUIRE(test_dispatch::FakeHal().disconnectCount == 1);

    ResetEmulator();
    InitFakeDmaAdapter();
    ChannelFixture noIrqFixture;
    auto *noIrq = noIrqFixture.Context();
    noIrq->busMasterIdeResource = {0xc000, 16, 0xc000};
    noIrqFixture.driver->GetDmaAdapter = FakeDmaGetAdapter;
    REQUIRE_FALSE(AtaDma_Acquire(*noIrq, *noIrq, noIrqFixture.fdo));
    REQUIRE(AtaDma_Prepare(*noIrq, *noIrq) == kernel::KernelError::InvalidResource);
    REQUIRE(test_bus_master_ports::commonAllocations == 0);
    REQUIRE(test_dispatch::FakeHal().connectCount == 0);
    AtaDma_Release(*noIrq, *noIrq);
  }

  TEST_CASE("ATA DMA self-test disabled policy never acquires the adapter") {
    ResetEmulator();
    InitFakeDmaAdapter();
    ChannelFixture fixture;
    auto *function = fixture.Context();
    function->ioBase = kIoBase;
    function->ctrlBase = kControlBase;
    function->irq = 14;
    function->busMasterIdeResource = {0xc000, 16, 0xc000};
    fixture.driver->GetDmaAdapter = FakeDmaGetAdapter;

    kernel::pci::DeviceInfo info{};
    info.classCode = 0x01;
    info.subClass = 0x01;
    info.progIf = 0x80;
    AtaDma_SelfTest(*function, fixture.fdo, info, false, nullptr, 0);

    REQUIRE(test_bus_master_ports::adapterAcquires == 0);
    REQUIRE(test_bus_master_ports::commonAllocations == 0);
    REQUIRE(test_bus_master_ports::accesses == 0);
  }
