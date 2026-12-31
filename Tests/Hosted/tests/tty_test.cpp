#include <catch2/catch_test_macros.hpp>
#include <kernel/tty/tty.hpp>
#include <kernel/tty/tty_device.hpp>
#include <kernel/kobject/KVttyObject.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/device.hpp>
#include <kernel/driver.hpp>
#include <kernel/io.hpp>
#include <kernel/io/adapters.hpp>
#include <kernel/kobject/KIOObject.hpp>
#include <kernel/object_manager.hpp>
#include "ob_test_support.hpp"
#include "../../../userspace-apps/Init/standard_handle_release.hpp"
#include <atomic>
#include <string.h>
#include <thread>
#include <vector>

TEST_CASE("Init releases distinct standard handles after all lookups",
          "[tty][standard-handles][init-stdio]") {
  std::vector<uint32_t> events;
  const uint32_t values[] = {7, 8, 7};
  bool failLookup = false;
  bool failClose = false;
  SECTION("all handles") {}
  SECTION("lookup failure") { failLookup = true; }
  SECTION("close failure") { failClose = true; }
  const bool result = init::release_standard_handles<uint32_t>(
      [&](unsigned i, uint32_t &handle) {
        events.push_back(i);
        handle = values[i];
        return failLookup && i == 1 ? 12u : 0u;
      },
      [&](uint32_t handle) {
        events.push_back(100 + handle);
        return failClose && handle == 8 ? 13u : 0u;
      },
      [&](unsigned i, uint32_t status, bool lookup) {
        events.push_back((lookup ? 200u : 300u) + i + status);
      });
  REQUIRE(result == !(failLookup || failClose));
  if (failLookup)
    REQUIRE((events == std::vector<uint32_t>{0, 1, 213, 2, 107}));
  else if (failClose)
    REQUIRE((events == std::vector<uint32_t>{0, 1, 2, 107, 108, 314}));
  else
    REQUIRE((events == std::vector<uint32_t>{0, 1, 2, 107, 108}));
}

TEST_CASE("Blocking TTY reads distinguish data and EOF", "[tty][blocking]") {
  kernel::tty::KVtty tty;
  uint8_t buffer[16]{};
  size_t transferred = 99;
  REQUIRE_FALSE(tty.sink_read_wait(buffer, 0, transferred));
  REQUIRE(transferred == 0);

  SECTION("Committed data is available without waiting") {
    const uint8_t input[] = {'o', 'k', '\n'};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));
    REQUIRE_FALSE(tty.sink_read_wait(buffer, 2, transferred));
    REQUIRE(transferred == 2);
    REQUIRE(memcmp(buffer, "ok", 2) == 0);
    REQUIRE_FALSE(tty.sink_read_wait(buffer, sizeof(buffer), transferred));
    REQUIRE(transferred == 1);
    REQUIRE(buffer[0] == '\n');
  }
  SECTION("Ctrl+D EOF is consumed without closing the next session") {
    const uint8_t eof = 4;
    REQUIRE(tty.source_write(&eof, 1).value() == 1);
    REQUIRE_FALSE(tty.sink_read_wait(buffer, sizeof(buffer), transferred));
    REQUIRE(transferred == 0);
    const uint8_t input[] = {'x', '\n'};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));
    REQUIRE_FALSE(tty.sink_read_wait(buffer, sizeof(buffer), transferred));
    REQUIRE(transferred == 2);
    REQUIRE(memcmp(buffer, input, transferred) == 0);
  }
  SECTION("Closing source produces EOF") {
    tty.close_source();
    REQUIRE_FALSE(tty.sink_read_wait(buffer, sizeof(buffer), transferred));
    REQUIRE(transferred == 0);
  }
  SECTION("Closing sink produces EOF") {
    tty.close_sink();
    REQUIRE_FALSE(tty.sink_read_wait(buffer, sizeof(buffer), transferred));
    REQUIRE(transferred == 0);
  }
  SECTION("A failed wait is not reported as EOF") {
    // The hosted scheduler cannot block and returns Timeout on an empty header.
    REQUIRE(tty.sink_read_wait(buffer, sizeof(buffer), transferred));
    REQUIRE(transferred == 0);
  }
}

TEST_CASE("RingBuffer basic push, pop, read, write semantics", "[tty][ringbuffer]") {
  kernel::tty::RingBuffer<uint8_t, 8> ring;
  REQUIRE(ring.empty());
  REQUIRE_FALSE(ring.full());
  REQUIRE(ring.size() == 0);
  REQUIRE(ring.capacity() == 8);
  REQUIRE(ring.available() == 8);

  // Push elements
  for (uint8_t i = 1; i <= 8; ++i) {
    REQUIRE(ring.push(i));
  }
  REQUIRE(ring.full());
  REQUIRE(ring.size() == 8);
  REQUIRE(ring.available() == 0);
  REQUIRE_FALSE(ring.push(9)); // Should fail when full

  // Pop elements
  uint8_t val = 0;
  for (uint8_t i = 1; i <= 4; ++i) {
    REQUIRE(ring.pop(val));
    REQUIRE(val == i);
  }
  REQUIRE(ring.size() == 4);
  REQUIRE(ring.available() == 4);

  // Bulk write that wraps around
  const uint8_t writeBuf[4] = {10, 11, 12, 13};
  REQUIRE(ring.write(writeBuf, 4) == 4);
  REQUIRE(ring.full());

  // Bulk read
  uint8_t readBuf[8] = {0};
  REQUIRE(ring.read(readBuf, 8) == 8);
  REQUIRE(ring.empty());

  const uint8_t expected[8] = {5, 6, 7, 8, 10, 11, 12, 13};
  REQUIRE(memcmp(readBuf, expected, 8) == 0);

  // Clear
  ring.push(42);
  REQUIRE(ring.size() == 1);
  ring.clear();
  REQUIRE(ring.empty());
}

TEST_CASE("KVtty canonical mode line editing and echo", "[tty][canonical]") {
  kernel::tty::KVtty tty;
  // Default config: TTY_ECHO | TTY_CANONICAL | TTY_CR_TO_NL | TTY_NL_TO_CRNL

  SECTION("Scenario 1: Backspace editing and visual erase sequences") {
    // Source writes abc\b\bde\n
    const uint8_t input[] = {'a', 'b', 'c', '\b', '\b', 'd', 'e', '\n'};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

    // Sink reads committed line: expects "ade\n"
    uint8_t sinkBuf[32] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == 4);
    REQUIRE(memcmp(sinkBuf, "ade\n", 4) == 0);

    // Source reads echo: 'a', 'b', 'c', '\b \b', '\b \b', 'd', 'e', '\r\n'
    uint8_t sourceBuf[64] = {0};
    size_t nEcho = tty.source_read(sourceBuf, sizeof(sourceBuf));
    const uint8_t expectedEcho[] = {
      'a', 'b', 'c',
      '\b', ' ', '\b',
      '\b', ' ', '\b',
      'd', 'e',
      '\r', '\n'
    };
    REQUIRE(nEcho == sizeof(expectedEcho));
    REQUIRE(memcmp(sourceBuf, expectedEcho, sizeof(expectedEcho)) == 0);
  }

  SECTION("DEL (0x7F) backspace behaves identically") {
    const uint8_t input[] = {'x', 'y', 0x7F, 'z', '\n'};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

    uint8_t sinkBuf[32] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == 3);
    REQUIRE(memcmp(sinkBuf, "xz\n", 3) == 0);
  }

  SECTION("Backspace on empty line is a harmless no-op") {
    const uint8_t input[] = {'\b', '\b', 'o', 'k', '\n'};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

    uint8_t sinkBuf[32] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == 3);
    REQUIRE(memcmp(sinkBuf, "ok\n", 3) == 0);

    // Echo should only contain 'o', 'k', '\r\n' (no stray erase sequences for the initial backspaces)
    uint8_t sourceBuf[32] = {0};
    size_t nEcho = tty.source_read(sourceBuf, sizeof(sourceBuf));
    const uint8_t expectedEcho[] = {'o', 'k', '\r', '\n'};
    REQUIRE(nEcho == sizeof(expectedEcho));
    REQUIRE(memcmp(sourceBuf, expectedEcho, sizeof(expectedEcho)) == 0);
  }

  SECTION("Ctrl+U clears the entire line edit buffer") {
    const uint8_t input[] = {'w', 'r', 'o', 'n', 'g', 0x15, 'r', 'i', 'g', 'h', 't', '\n'};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

    uint8_t sinkBuf[32] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == 6);
    REQUIRE(memcmp(sinkBuf, "right\n", 6) == 0);
  }

  SECTION("Ctrl+D on non-empty buffer commits line without newline") {
    const uint8_t input[] = {'h', 'e', 'l', 'l', 'o', 0x04};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

    uint8_t sinkBuf[32] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == 5);
    REQUIRE(memcmp(sinkBuf, "hello", 5) == 0);
  }

  SECTION("Ctrl+D on empty buffer signals EOF") {
    const uint8_t input[] = {0x04};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

    uint8_t sinkBuf[32] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == 0);
  }

  SECTION("CR to NL input translation (\\r -> \\n)") {
    const uint8_t input[] = {'t', 'e', 's', 't', '\r'};
    REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

    uint8_t sinkBuf[32] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == 5);
    REQUIRE(memcmp(sinkBuf, "test\n", 5) == 0);
  }

  SECTION("Line longer than canonical edit buffer capacity does not corrupt memory") {
    // Write 1100 'A's followed by '\n'
    uint8_t longInput[1101];
    memset(longInput, 'A', 1100);
    longInput[1100] = '\n';
    REQUIRE(tty.source_write(longInput, sizeof(longInput)).value() == sizeof(longInput));

    // Edit buffer max is 1024, so it should safely hold at most 1024 bytes (1023 'A's + '\n')
    uint8_t sinkBuf[1101] = {0};
    size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
    REQUIRE(nRead == kernel::tty::kMaxEditBufferSize);
    REQUIRE(sinkBuf[nRead - 1] == '\n');
    REQUIRE(sinkBuf[0] == 'A');
  }
}

TEST_CASE("KVtty raw mode pass-through", "[tty][raw]") {
  kernel::tty::KVtty tty;
  tty.set_flags(0); // Raw mode: no canonical, no echo, no translations

  const uint8_t input[] = {'a', 'b', 'c', 0x03, 0x04, '\b'};
  REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));

  // In raw mode, data is immediately available to sink without waiting for \n
  REQUIRE(tty.sink_has_data());
  uint8_t sinkBuf[32] = {0};
  size_t nRead = tty.sink_read(sinkBuf, sizeof(sinkBuf));
  REQUIRE(nRead == sizeof(input));
  REQUIRE(memcmp(sinkBuf, input, sizeof(input)) == 0);

  // With echo disabled, source read buffer should be empty
  REQUIRE_FALSE(tty.source_has_data());
}

TEST_CASE("KVtty sink write output translations", "[tty][sink_write]") {
  kernel::tty::KVtty tty;

  SECTION("Newline to CRLF translation enabled (default)") {
    const uint8_t msg[] = "Line 1\nLine 2\n";
    constexpr size_t msgLen = sizeof(msg) - 1;
    REQUIRE(tty.sink_write(msg, msgLen).value() == msgLen);

    uint8_t outBuf[64] = {0};
    size_t nRead = tty.source_read(outBuf, sizeof(outBuf));
    const char *expected = "Line 1\r\nLine 2\r\n";
    REQUIRE(nRead == strlen(expected));
    REQUIRE(memcmp(outBuf, expected, nRead) == 0);
  }

  SECTION("Newline to CRLF translation disabled") {
    tty.set_flags(kernel::tty::TTY_CANONICAL);
    const uint8_t msg[] = "Raw\nOutput\n";
    constexpr size_t msgLen = sizeof(msg) - 1;
    REQUIRE(tty.sink_write(msg, msgLen).value() == msgLen);

    uint8_t outBuf[64] = {0};
    size_t nRead = tty.source_read(outBuf, sizeof(outBuf));
    REQUIRE(nRead == msgLen);
    REQUIRE(memcmp(outBuf, msg, nRead) == 0);
  }
}

TEST_CASE("KVtty window size configuration and querying", "[tty][winsize]") {
  kernel::tty::KVtty tty;
  auto ws = tty.get_winsize();
  REQUIRE(ws.ws_row == 25);
  REQUIRE(ws.ws_col == 80);

  kernel::tty::WinSize newWs{.ws_row = 40, .ws_col = 120, .ws_xpixel = 1024, .ws_ypixel = 768};
  tty.set_winsize(newWs);

  auto queried = tty.get_winsize();
  REQUIRE(queried.ws_row == 40);
  REQUIRE(queried.ws_col == 120);
  REQUIRE(queried.ws_xpixel == 1024);
  REQUIRE(queried.ws_ypixel == 768);
}

TEST_CASE("KVtty honors termios control characters and mappings",
          "[tty][termios]") {
  kernel::tty::KVtty tty;
  auto config = tty.get_config();
  config.inputFlags |= kernel::tty::TTY_INLCR;
  config.inputFlags &= ~kernel::tty::TTY_ICRNL;
  config.eraseChar = '#';
  config.killChar = '@';
  config.eofChar = '!';
  config.eolChar = ';';
  tty.set_config(config);

  const uint8_t input[] = {'a', '#', 'b', '@', 'c', ';'};
  REQUIRE(tty.source_write(input, sizeof(input)).value() == sizeof(input));
  uint8_t line[16]{};
  REQUIRE(tty.sink_read(line, sizeof(line)) == 2);
  REQUIRE(memcmp(line, "c\n", 2) == 0);

  const uint8_t eof[] = {'!'};
  REQUIRE(tty.source_write(eof, sizeof(eof)).value() == sizeof(eof));
  REQUIRE(tty.sink_read(line, sizeof(line)) == 0);

  const uint8_t translated[] = {'x', '\n'};
  REQUIRE(tty.source_write(translated, sizeof(translated)).value() ==
          sizeof(translated));
  REQUIRE(tty.sink_read(line, sizeof(line)) == 0);
}

TEST_CASE("KVtty closing endpoints", "[tty][close]") {
  SECTION("Closing source causes sink read to return EOF (0 bytes)") {
    kernel::tty::KVtty tty;
    REQUIRE_FALSE(tty.is_source_closed());
    tty.close_source();
    REQUIRE(tty.is_source_closed());

    uint8_t buf[16] = {0};
    REQUIRE(tty.sink_read(buf, sizeof(buf)) == 0);
  }

  SECTION("Closing sink stops writes") {
    kernel::tty::KVtty tty;
    REQUIRE_FALSE(tty.is_sink_closed());
    tty.close_sink();
    REQUIRE(tty.is_sink_closed());

    uint8_t buf[4] = {'a', 'b', 'c', '\n'};
    REQUIRE(tty.source_write(buf, sizeof(buf)) == kstd::unexpected(kernel::KernelError::InvalidState));
    REQUIRE(tty.sink_write(buf, sizeof(buf)) == kstd::unexpected(kernel::KernelError::InvalidState));
  }
}

TEST_CASE("Multiple KVtty instances are isolated", "[tty][isolation]") {
  kernel::tty::KVtty tty1;
  kernel::tty::KVtty tty2;

  const uint8_t msg1[] = "Hello TTY1\n";
  const uint8_t msg2[] = "Hello TTY2\n";

  REQUIRE(tty1.source_write(msg1, sizeof(msg1) - 1).value() == sizeof(msg1) - 1);
  REQUIRE(tty2.source_write(msg2, sizeof(msg2) - 1).value() == sizeof(msg2) - 1);

  uint8_t buf1[32] = {0};
  uint8_t buf2[32] = {0};

  size_t r1 = tty1.sink_read(buf1, sizeof(buf1));
  size_t r2 = tty2.sink_read(buf2, sizeof(buf2));

  REQUIRE(r1 == sizeof(msg1) - 1);
  REQUIRE(r2 == sizeof(msg2) - 1);
  REQUIRE(memcmp(buf1, msg1, r1) == 0);
  REQUIRE(memcmp(buf2, msg2, r2) == 0);
}

TEST_CASE("KVttySourceObject and KVttySinkObject lifecycle and pairing", "[tty][kobject]") {
  EnsureObjectManagerInitialized();

  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE(vtty != nullptr);
  REQUIRE(vtty->ref_count() == 1);

  auto source = kernel::CreateKObject<kernel::KVttySourceObject>("TestSource").value_or(nullptr);
  auto sink = kernel::CreateKObject<kernel::KVttySinkObject>("TestSink").value_or(nullptr);
  REQUIRE(source != nullptr);
  REQUIRE(sink != nullptr);

  source->vtty = vtty;
  sink->vtty = vtty;
  REQUIRE(vtty->ref_count() == 3);

  // Write via source, read via sink
  const uint8_t input[] = "Hello Object TTY\n";
  constexpr size_t inputLen = sizeof(input) - 1;
  REQUIRE(source->vtty->source_write(input, inputLen).value() == inputLen);

  uint8_t readBuf[32] = {0};
  size_t nRead = sink->vtty->sink_read(readBuf, sizeof(readBuf));
  REQUIRE(nRead == inputLen);
  REQUIRE(memcmp(readBuf, input, inputLen) == 0);

  // Close source through source object destruction/close
  source->vtty->close_source();
  REQUIRE(sink->vtty->is_source_closed());
  // Reading from sink when source is closed returns 0 (EOF)
  REQUIRE(sink->vtty->sink_read(readBuf, sizeof(readBuf)) == 0);
}

TEST_CASE("KProcessObject handle allocation and inheritance", "[tty][handles]") {
  EnsureObjectManagerInitialized();

  auto parent = kernel::CreateKObject<kernel::KProcessObject>("TestParentProc").value_or(nullptr);
  auto child = kernel::CreateKObject<kernel::KProcessObject>("TestChildProc").value_or(nullptr);
  auto sink = kernel::CreateKObject<kernel::KVttySinkObject>("TestSinkStream").value_or(nullptr);
  REQUIRE(parent != nullptr);
  REQUIRE(child != nullptr);
  REQUIRE(sink != nullptr);

  const auto access = kernel::ProcessHandleTable::HandleAccess::Read;
  const auto flags = kernel::ProcessHandleTable::HandleFlags::Inheritable;
  REQUIRE(parent->handles.Allocate(sink, access, flags));
  REQUIRE(parent->handles.Allocate(sink, access, flags));
  REQUIRE(parent->handles.Allocate(sink, access, flags));

  // Handles 0, 1, 2 must exist
  auto h0 = parent->handles.Lookup(static_cast<kernel::KHandle>(0));
  auto h1 = parent->handles.Lookup(static_cast<kernel::KHandle>(1));
  auto h2 = parent->handles.Lookup(static_cast<kernel::KHandle>(2));

  REQUIRE(h0 != nullptr);
  REQUIRE(h1 != nullptr);
  REQUIRE(h2 != nullptr);

  REQUIRE(h0->object.get() == sink.get());
  REQUIRE(h1->object.get() == sink.get());
  REQUIRE(h2->object.get() == sink.get());

  REQUIRE(static_cast<uint32_t>(h0->access) == static_cast<uint32_t>(kernel::ProcessHandleTable::HandleAccess::Read));
  REQUIRE(static_cast<uint32_t>(h1->access) == static_cast<uint32_t>(kernel::ProcessHandleTable::HandleAccess::Read));
  REQUIRE(static_cast<uint32_t>(h2->access) == static_cast<uint32_t>(kernel::ProcessHandleTable::HandleAccess::Read));

  // Child inherits from parent
  child->InheritHandlesFrom(parent->handles);

  auto ch0 = child->handles.Lookup(static_cast<kernel::KHandle>(0));
  auto ch1 = child->handles.Lookup(static_cast<kernel::KHandle>(1));
  auto ch2 = child->handles.Lookup(static_cast<kernel::KHandle>(2));

  REQUIRE(ch0 != nullptr);
  REQUIRE(ch1 != nullptr);
  REQUIRE(ch2 != nullptr);

  REQUIRE(ch0->object.get() == sink.get());
  REQUIRE(ch1->object.get() == sink.get());
  REQUIRE(ch2->object.get() == sink.get());
}

TEST_CASE("Handle permissions and shared stream lifetime", "[tty][handles]") {
  EnsureObjectManagerInitialized();

  auto parent = kernel::CreateKObject<kernel::KProcessObject>("AccessParent").value_or(nullptr);
  auto child = kernel::CreateKObject<kernel::KProcessObject>("AccessChild").value_or(nullptr);
  auto stream = kernel::CreateAnonymousKObject<kernel::KIOObject>().value_or(nullptr);
  REQUIRE(parent != nullptr);
  REQUIRE(child != nullptr);
  REQUIRE(stream != nullptr);

  const auto read = parent->handles.Allocate(stream, kernel::ProcessHandleTable::HandleAccess::Read,
                                              kernel::ProcessHandleTable::HandleFlags::Inheritable).value();
  const auto write = parent->handles.Allocate(stream, kernel::ProcessHandleTable::HandleAccess::Write,
                                               kernel::ProcessHandleTable::HandleFlags::None).value();
  REQUIRE(parent->handles.HasAccess(read, kernel::ProcessHandleTable::HandleAccess::Read));
  REQUIRE_FALSE(parent->handles.HasAccess(read, kernel::ProcessHandleTable::HandleAccess::Write));
  REQUIRE(parent->handles.HasAccess(write, kernel::ProcessHandleTable::HandleAccess::Write));
  REQUIRE_FALSE(parent->handles.HasAccess(write, kernel::ProcessHandleTable::HandleAccess::Read));

  child->InheritHandlesFrom(parent->handles);
  REQUIRE(child->handles.HasAccess(static_cast<kernel::KHandle>(0), kernel::ProcessHandleTable::HandleAccess::Read));
  REQUIRE_FALSE(child->handles.HasAccess(static_cast<kernel::KHandle>(0), kernel::ProcessHandleTable::HandleAccess::Write));
  REQUIRE(child->handles.Lookup(static_cast<kernel::KHandle>(1)) == nullptr);

  REQUIRE_FALSE(parent->handles.Close(read));
  REQUIRE_FALSE(parent->handles.HasAccess(read, kernel::ProcessHandleTable::HandleAccess::Read));
  REQUIRE_FALSE(stream->isClosed);
  REQUIRE_FALSE(parent->handles.Close(write));
  REQUIRE_FALSE(stream->isClosed);
  REQUIRE_FALSE(child->handles.Close(static_cast<kernel::KHandle>(0)));

  const auto protectedHandle = parent->handles.Allocate(stream, kernel::ProcessHandleTable::HandleAccess::Read,
      static_cast<kernel::ProcessHandleTable::HandleFlags>(
          static_cast<uint32_t>(kernel::ProcessHandleTable::HandleFlags::Inheritable) |
          static_cast<uint32_t>(kernel::ProcessHandleTable::HandleFlags::ProtectFromClose))).value();
  REQUIRE(parent->handles.Close(protectedHandle));
  REQUIRE(parent->handles.Lookup(protectedHandle) != nullptr);
}

namespace {

struct MockDeviceExtension {
  char rxBuffer[64]{};
  size_t rxLen{0};
  char txBuffer[512]{};
  size_t txLen{0};
  size_t writeLimit{SIZE_MAX};
  size_t failAfterBytes{SIZE_MAX};
  bool writeError{false};
  size_t controlCalls{0};
  size_t bytesAtControl{0};
  uint32_t lastControl{0};
};

static kstd::error_code MockRead(const kernel::KDevicePtr<kernel::KDevice> &device,
                                 uint64_t,
                                 kstd::span<uint8_t> buffer,
                                 size_t &transferred) {
  transferred = 0;
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  if (!ext || ext->rxLen == 0) return kernel::KernelError::Success;

  const size_t toCopy = buffer.size() < ext->rxLen ? buffer.size() : ext->rxLen;
  memcpy(buffer.data(), ext->rxBuffer, toCopy);
  transferred = toCopy;
  ext->rxLen -= toCopy;
  return kernel::KernelError::Success;
}

static kstd::error_code MockWrite(const kernel::KDevicePtr<kernel::KDevice> &device,
                                  uint64_t,
                                  kstd::span<const uint8_t> buffer,
                                  size_t &transferred) {
  transferred = 0;
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  if (!ext) return kernel::KernelError::DeviceError;
  if (ext->writeError) return kernel::KernelError::DeviceError;

  const size_t space = sizeof(ext->txBuffer) - ext->txLen;
  size_t toCopy = buffer.size() < space ? buffer.size() : space;
  if (toCopy > ext->writeLimit) toCopy = ext->writeLimit;
  memcpy(ext->txBuffer + ext->txLen, buffer.data(), toCopy);
  ext->txLen += toCopy;
  transferred = toCopy;
  return ext->failAfterBytes != SIZE_MAX &&
                 ext->txLen >= ext->failAfterBytes
             ? kernel::KernelError::DeviceError
             : kernel::KernelError::Success;
}

static kstd::error_code MockControl(
    const kernel::KDevicePtr<kernel::KDevice> &device, uint32_t code,
    kstd::span<const uint8_t>, kstd::span<uint8_t>, size_t &transferred) {
  transferred = 0;
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  if (!ext) return kernel::KernelError::DeviceError;
  ++ext->controlCalls;
  ext->bytesAtControl = ext->txLen;
  ext->lastControl = code;
  return kernel::KernelError::Success;
}

kstd::error_code ConcurrentClaimControl(
    const kernel::KDevicePtr<kernel::KDevice> &, uint32_t,
    kstd::span<const uint8_t>, kstd::span<uint8_t>, size_t &transferred) {
  transferred = 0;
  return {};
}

std::atomic<bool> consoleReadEntered{false};
std::atomic<bool> consoleReadContinue{false};
kstd::error_code BlockingConsoleRead(const kernel::KDevicePtr<kernel::KDevice> &,
                                     uint64_t, kstd::span<uint8_t> buffer,
                                     size_t &transferred) {
  consoleReadEntered = true;
  while (!consoleReadContinue.load()) std::this_thread::yield();
  transferred = buffer.empty() ? 0 : 1;
  if (transferred) buffer[0] = 'x';
  return {};
}

} // namespace

TEST_CASE("TTY attachment permits generic direct and endpoint streams",
          "[tty][console-registry]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "ConsoleRegistryDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "ConsoleRegistryDevice", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  kernel::tty::VttyPtr virtualTty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto direct = KE_IO_CreateDeviceStream(device).value();
  auto sink = KE_IO_CreateTtySinkStream(vtty).value();
  auto source = KE_IO_CreateTtySourceStream(vtty).value();
  auto unassociated = KE_IO_CreateTtySinkStream(virtualTty).value();
  REQUIRE(direct);
  REQUIRE(sink);
  REQUIRE(source);
  REQUIRE(unassociated);
  size_t transferred = 123;
  auto *extension = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  const auto initialControls = extension->controlCalls;
  REQUIRE_FALSE(direct->Control(0x1234, {}, {}, transferred));
  REQUIRE(extension->controlCalls == initialControls + 1);
  uint8_t byte = 0;
  REQUIRE_FALSE(direct->Read({&byte, 1}, transferred));
  REQUIRE(transferred == 0);
  REQUIRE_FALSE(sink->Read({&byte, 1}, transferred));
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("Console detach permits an admitted direct read to finish",
          "[tty][console-registry][handle-rundown]") {
  EnsureObjectManagerInitialized();
  consoleReadEntered = false;
  consoleReadContinue = false;
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "ConsoleActiveReadDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<BlockingConsoleRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "ConsoleActiveReadDevice", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto direct = KE_IO_CreateDeviceStream(device).value();
  auto sink = KE_IO_CreateTtySinkStream(vtty).value();
  kernel::ProcessHandleTable handles;
  const auto handle = handles.Allocate(
      direct, kernel::ProcessHandleTable::HandleAccess::Read,
      kernel::ProcessHandleTable::HandleFlags::None).value();
  uint8_t readByte = 0;
  size_t readTransferred = 0;
  kstd::error_code readStatus{};
  std::thread reader([&] {
    auto pin = handles.Lookup(handle);
    auto stream = pin->object.As<kernel::KIOObject>();
    readStatus = stream->Read({&readByte, 1}, readTransferred);
  });
  while (!consoleReadEntered.load()) std::this_thread::yield();
  const auto closeStatus = handles.Close(handle);
  const auto status = KE_TTY_TryDetachDevice(vtty);
  consoleReadContinue = true;
  reader.join();
  REQUIRE_FALSE(closeStatus);
  REQUIRE_FALSE(handles.Lookup(handle));
  REQUIRE_FALSE(status);
  REQUIRE_FALSE(readStatus);
  REQUIRE(readTransferred == 1);
  REQUIRE(readByte == 'x');
  uint8_t byte = 0;
  size_t transferred = 99;
  REQUIRE_FALSE(direct->Read({&byte, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(sink->Read({&byte, 1}, transferred) == kernel::KernelError::InvalidState);
}

TEST_CASE("Generic attachment replacement preserves direct device streams",
          "[tty][console-registry]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "ConsoleReplacementDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto oldDevice = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "ConsoleReplacementOld", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  auto newDevice = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "ConsoleReplacementNew", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, oldDevice));
  auto oldStream = KE_IO_CreateDeviceStream(oldDevice).value();
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, newDevice));
  REQUIRE(KE_TTY_GetAttachedDevice(vtty) == newDevice->id);
  auto newStream = KE_IO_CreateDeviceStream(newDevice).value();
  uint8_t byte = 0;
  size_t transferred = 99;
  REQUIRE_FALSE(oldStream->Read({&byte, 1}, transferred));
  REQUIRE(transferred == 0);
  const uint8_t output[] = {'n'};
  REQUIRE_FALSE(newStream->Write({output, sizeof(output)}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(KE_IO_GetDeviceContext<MockDeviceExtension>(newDevice)->txLen == 1);
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("A device accepts only one attached TTY", "[tty][console-registry]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "ExclusiveTtyDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "ExclusiveTtyDevice", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr first(new kernel::tty::KVtty());
  kernel::tty::VttyPtr second(new kernel::tty::KVtty());

  REQUIRE_FALSE(KE_TTY_AttachDevice(first, device));
  REQUIRE(KE_TTY_AttachDevice(second, device) ==
          kernel::KernelError::ResourceConflict);
  REQUIRE(KE_TTY_GetAttachedDevice(first) == device->id);
  REQUIRE_FALSE(KE_TTY_GetAttachedDevice(second));
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(first));
}

TEST_CASE("Closing the attachment owner releases the device",
          "[tty][console-registry]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "OwnedTtyDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "OwnedTtyDevice", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto owner = KE_IO_CreateTtySourceStream(vtty).value();
  owner->ownsTtyAttachment = true;

  REQUIRE_FALSE(owner->Close());
  REQUIRE_FALSE(KE_TTY_GetAttachedDevice(vtty));
  REQUIRE(vtty->is_source_closed());
}

TEST_CASE("TTY operations do not request serial console controls",
          "[tty][device][console-ownership]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "ExplicitConsoleClaimDriver").value_or(nullptr);
  REQUIRE(driver);
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "ExplicitConsoleClaimDevice", kernel::device_type::Serial,
      CreateDeviceFlags::None).value_or(nullptr);
  REQUIRE(device);
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto sink = KE_IO_CreateTtySinkStream(vtty, "ExplicitConsoleClaimSink")
                  .value_or(nullptr);
  REQUIRE(sink);
  for (int i = 0; i < 3; ++i) REQUIRE(KE_TTY_PumpDevice(vtty) == 0);
  REQUIRE(ext->controlCalls == 0);

  const uint8_t output[] = {'x'};
  size_t written = 0;
  REQUIRE_FALSE(sink->Write(kstd::span<const uint8_t>(output, 1), written));
  REQUIRE(written == 1);
  REQUIRE(ext->controlCalls == 0);
  REQUIRE(ext->txLen == 1);
  REQUIRE(ext->txBuffer[0] == 'x');
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  REQUIRE(ext->controlCalls == 0);
}

TEST_CASE("Generic I/O device linking and pumping with KVtty", "[tty][device]") {
  EnsureObjectManagerInitialized();

  static uint32_t s_mockDevCounter = 0;
  char driverName[32];
  char devName[32];
  snprintf(driverName, sizeof(driverName), "MockDriver%u", ++s_mockDevCounter);
  snprintf(devName, sizeof(devName), "MockIoDevice%u", s_mockDevCounter);

  auto mockDriver = kernel::CreateKObject<kernel::KDriverObject>(driverName).value_or(nullptr);
  REQUIRE(mockDriver != nullptr);
  mockDriver->ReadAsync = kernel::io::ReadInline<MockRead>;
  mockDriver->WriteAsync = kernel::io::WriteInline<MockWrite>;

  auto mockDev = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      mockDriver, devName, kernel::device_type::Serial, CreateDeviceFlags::None).value_or(nullptr);
  REQUIRE(mockDev != nullptr);

  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE(vtty != nullptr);

  // Attach generic device to VTTY
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, mockDev));
  REQUIRE(KE_TTY_GetAttachedDevice(vtty) == mockDev->id);
  REQUIRE(KE_TTY_GetDeviceVtty(mockDev) == vtty);

  // 1. Data produced by mock device should pump into VTTY source input and become readable by sink
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(mockDev);
  const char *msgFromDev = "HelloFromDevice\n";
  size_t msgLen = strlen(msgFromDev);
  memcpy(ext->rxBuffer, msgFromDev, msgLen);
  ext->rxLen = msgLen;

  size_t pumped = KE_TTY_PumpDevice(vtty);
  REQUIRE(pumped > 0);

  uint8_t sinkBuf[32] = {0};
  size_t nRead = vtty->sink_read(sinkBuf, sizeof(sinkBuf));
  REQUIRE(nRead == msgLen);
  REQUIRE(memcmp(sinkBuf, msgFromDev, msgLen) == 0);

  // 2. Data written by sink should pump into mock device
  ext->txLen = 0;
  memset(ext->txBuffer, 0, sizeof(ext->txBuffer));
  const uint8_t msgToDev[] = "OutToDevice\n";
  constexpr size_t toDevLen = sizeof(msgToDev) - 1;
  vtty->set_flags(kernel::tty::TTY_CANONICAL); // Without NL_TO_CRNL for exact byte match
  REQUIRE(vtty->sink_write(msgToDev, toDevLen).value() == toDevLen);

  KE_TTY_PumpDevice(vtty);
  REQUIRE(ext->txLen == toDevLen);
  REQUIRE(memcmp(ext->txBuffer, msgToDev, toDevLen) == 0);

  // Detach device
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  REQUIRE_FALSE(KE_TTY_GetAttachedDevice(vtty));
}

TEST_CASE("TTY drain retains failed, zero-progress, and partial write suffixes", "[tty][device]") {
  EnsureObjectManagerInitialized();
  static uint32_t s_mockDevCounter = 1000;
  char driverName[32];
  char devName[32];
  snprintf(driverName, sizeof(driverName), "MockDrainDriver%u", ++s_mockDevCounter);
  snprintf(devName, sizeof(devName), "MockDrainDevice%u", s_mockDevCounter);
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(driverName).value_or(nullptr);
  REQUIRE(driver);
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, devName, kernel::device_type::Serial, CreateDeviceFlags::None).value_or(nullptr);
  REQUIRE(device);
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE(vtty);
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));

  const auto queueOutput = [&](const char *text, size_t size) {
    vtty->set_flags(kernel::tty::TTY_CANONICAL);
    REQUIRE(vtty->sink_write(reinterpret_cast<const uint8_t *>(text), size).value() == size);
  };
  const auto queueInput = [&](const char *text, size_t size) {
    memcpy(ext->rxBuffer, text, size);
    ext->rxLen = size;
  };
  const auto resetWrites = [&] {
    ext->txLen = 0;
    ext->writeLimit = SIZE_MAX;
    ext->failAfterBytes = SIZE_MAX;
    ext->writeError = false;
  };

  queueOutput("E", 1);
  ext->writeError = true;
  REQUIRE(KE_TTY_PumpDevice(vtty) == 0);
  REQUIRE(ext->txLen == 0);
  REQUIRE_FALSE(vtty->source_has_data());

  resetWrites();
  ext->writeLimit = 0;
  REQUIRE(KE_TTY_PumpDevice(vtty) == 0);
  REQUIRE(ext->txLen == 0);

  resetWrites();
  REQUIRE(KE_TTY_PumpDevice(vtty) == 1);
  REQUIRE(ext->txLen == 1);
  REQUIRE(ext->txBuffer[0] == 'E');

  queueOutput("PART", 4);
  resetWrites();
  ext->writeLimit = 2;
  ext->failAfterBytes = 2;
  REQUIRE(KE_TTY_PumpDevice(vtty) == 2);
  REQUIRE(ext->txLen == 2);
  REQUIRE(memcmp(ext->txBuffer, "PA", 2) == 0);

  resetWrites();
  REQUIRE(KE_TTY_PumpDevice(vtty) == 2);
  REQUIRE(ext->txLen == 2);
  REQUIRE(memcmp(ext->txBuffer, "RT", 2) == 0);

  resetWrites();
  vtty->set_flags(kernel::tty::TTY_ECHO | kernel::tty::TTY_CANONICAL |
      kernel::tty::TTY_CR_TO_NL | kernel::tty::TTY_NL_TO_CRNL);
  queueInput("x\n", 2);
  REQUIRE(KE_TTY_PumpDevice(vtty) == 5);
  REQUIRE(ext->txLen == 3);
  REQUIRE(memcmp(ext->txBuffer, "x\r\n", 3) == 0);

  REQUIRE(KE_TTY_TryDetachDevice(vtty) == kernel::KernelError::DeviceError);
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("TTY detach drains the pending output suffix before release",
          "[tty][device][console-ownership]") {
  EnsureObjectManagerInitialized();
  static uint32_t s_mockDevCounter = 2000;
  char driverName[32];
  char devName[32];
  snprintf(driverName, sizeof(driverName), "MockDetachDriver%u",
           ++s_mockDevCounter);
  snprintf(devName, sizeof(devName), "MockDetachDevice%u", s_mockDevCounter);
  auto driver =
      kernel::CreateKObject<kernel::KDriverObject>(driverName).value_or(nullptr);
  REQUIRE(driver);
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
                    driver, devName, kernel::device_type::Serial,
                    CreateDeviceFlags::None)
                    .value_or(nullptr);
  REQUIRE(device);
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE(vtty);
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  vtty->set_flags(kernel::tty::TTY_CANONICAL);
  REQUIRE(vtty->sink_write(
              reinterpret_cast<const uint8_t *>("PART"), 4)
              .value() == 4);

  ext->writeLimit = 2;
  ext->failAfterBytes = 2;
  REQUIRE(KE_TTY_PumpDevice(vtty) == 2);
  REQUIRE(ext->txLen == 2);
  REQUIRE(memcmp(ext->txBuffer, "PA", 2) == 0);

  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  REQUIRE(ext->txLen == 2);
  ext->writeLimit = 0;
  REQUIRE(KE_TTY_TryDetachDevice(vtty) == kernel::KernelError::DeviceError);
  REQUIRE(KE_TTY_GetAttachedDevice(vtty) == device->id);
  REQUIRE(ext->txLen == 2);
  REQUIRE(ext->controlCalls == 0);

  ext->writeLimit = SIZE_MAX;
  ext->failAfterBytes = SIZE_MAX;
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  REQUIRE_FALSE(KE_TTY_GetAttachedDevice(vtty));
  REQUIRE(ext->controlCalls == 0);
  REQUIRE(ext->txLen == 4);
  REQUIRE(memcmp(ext->txBuffer, "PART", 4) == 0);
}

TEST_CASE("TTY release retains queued bytes after a full chunk with an error",
          "[tty][device][console-ownership]") {
  EnsureObjectManagerInitialized();
  static unsigned counter = 0;
  char driverName[48], deviceName[48], replacementName[48];
  ++counter;
  snprintf(driverName, sizeof(driverName), "FullChunkErrorDriver%u", counter);
  snprintf(deviceName, sizeof(deviceName), "FullChunkErrorDevice%u", counter);
  snprintf(replacementName, sizeof(replacementName), "FullChunkReplacement%u", counter);
  auto driver =
      kernel::CreateKObject<kernel::KDriverObject>(driverName).value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
                    driver, deviceName,
                    kernel::device_type::Serial, CreateDeviceFlags::None).value();
  auto replacement = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
                         driver, replacementName,
                         kernel::device_type::Serial, CreateDeviceFlags::None).value();
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  vtty->set_flags(0);
  uint8_t bytes[200];
  memset(bytes, 'x', sizeof(bytes));
  REQUIRE(vtty->sink_write(bytes, sizeof(bytes)).value() == sizeof(bytes));
  ext->failAfterBytes = 128;
  SECTION("detach") {
    REQUIRE(KE_TTY_TryDetachDevice(vtty) == kernel::KernelError::DeviceError);
  }
  SECTION("replace") {
    REQUIRE(KE_TTY_AttachDevice(vtty, replacement) ==
            kernel::KernelError::DeviceError);
  }
  SECTION("background pump reports its error during detach") {
    REQUIRE(KE_TTY_PumpDevice(vtty) == 128);
    REQUIRE(KE_TTY_TryDetachDevice(vtty) == kernel::KernelError::DeviceError);
  }
  REQUIRE(ext->txLen == 128);
  REQUIRE(ext->controlCalls == 0);
  REQUIRE(KE_TTY_GetAttachedDevice(vtty) == device->id);
  ext->failAfterBytes = SIZE_MAX;
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  REQUIRE(ext->txLen == sizeof(bytes));
  REQUIRE(memcmp(ext->txBuffer, bytes, sizeof(bytes)) == 0);
  REQUIRE(ext->controlCalls == 0);
}

TEST_CASE("TTY rundown and retained streams follow reattachment",
          "[tty][device][console-ownership]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "RundownFenceDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  driver->DeviceControlAsync = kernel::io::ControlInline<MockControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "RundownFenceDevice", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto sink = KE_IO_CreateTtySinkStream(vtty, "RundownFenceSink").value();
  size_t transferred = 0;
  const uint8_t byte = 'a';
  REQUIRE_FALSE(sink->Write(kstd::span<const uint8_t>(&byte, 1), transferred));
  REQUIRE(transferred == 1);

  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  ext->writeLimit = 0;
  REQUIRE(vtty->sink_write(&byte, 1).value() == 1);
  REQUIRE(KE_TTY_TryDetachDevice(vtty) == kernel::KernelError::WouldBlock);
  uint8_t input = 0;
  REQUIRE(vtty->sink_read_wait(&input, 1, transferred) ==
          kernel::KernelError::InvalidState);
  REQUIRE(sink->Write(kstd::span<const uint8_t>(&byte, 1), transferred) ==
          kernel::KernelError::WouldBlock);
  REQUIRE(transferred == 0);
  ext->writeLimit = SIZE_MAX;
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  REQUIRE(sink->Write(kstd::span<const uint8_t>(&byte, 1), transferred) ==
          kernel::KernelError::InvalidState);
  auto detached = KE_IO_CreateTtySinkStream(vtty, "RundownFenceDetached").value();
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  REQUIRE_FALSE(sink->Write(kstd::span<const uint8_t>(&byte, 1), transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(detached->Write(kstd::span<const uint8_t>(&byte, 1), transferred));
  REQUIRE(transferred == 1);
  auto fresh = KE_IO_CreateTtySinkStream(vtty, "RundownFenceFresh").value();
  REQUIRE_FALSE(fresh->Write(kstd::span<const uint8_t>(&byte, 1), transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("TTY stream admission preserves both rings through rundown and detach",
          "[tty][device]") {
  enum class Operation { SinkRead, SinkWrite, SourceRead, SourceWrite };
  Operation operation = Operation::SinkRead;
  SECTION("sink read") {}
  SECTION("sink write") { operation = Operation::SinkWrite; }
  SECTION("source read") { operation = Operation::SourceRead; }
  SECTION("source write") { operation = Operation::SourceWrite; }
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, {}, kernel::device_type::Serial, CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  vtty->set_flags(0);
  auto sink = KE_IO_CreateTtySinkStream(vtty).value();
  auto source = KE_IO_CreateTtySourceStream(vtty).value();
  auto stream = operation == Operation::SinkRead || operation == Operation::SinkWrite
                    ? sink : source;
  uint8_t input = 'i', output = 'o';
  size_t transferred = 99;
  REQUIRE_FALSE(source->Write({&input, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(sink->Read({&input, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  ext->writeLimit = 0;
  REQUIRE(vtty->sink_write(&output, 1).value() == 1);
  REQUIRE(KE_TTY_TryDetachDevice(vtty) == kernel::KernelError::WouldBlock);

  const auto check = [&](kernel::KernelError expected) {
    uint8_t in = 'i', out = 'o', read[2]{};
    REQUIRE(vtty->source_write(&in, 1).value() == 1);
    REQUIRE(vtty->sink_write(&out, 1).value() == 1);
    const auto offset = stream->offset;
    transferred = 99;
    const auto status = operation == Operation::SinkRead || operation == Operation::SourceRead
                            ? stream->Read({read, 1}, transferred)
                            : stream->Write({&in, 1}, transferred);
    REQUIRE(status == expected);
    REQUIRE(transferred == 0);
    REQUIRE(stream->offset == offset);
    REQUIRE(vtty->sink_read(read, 2) == 1);
    REQUIRE(read[0] == 'i');
    REQUIRE(vtty->source_read(read, 2) == 1);
    REQUIRE(read[0] == 'o');
  };
  check(kernel::KernelError::WouldBlock);
  ext->writeLimit = SIZE_MAX;
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  check(kernel::KernelError::InvalidState);
  auto fresh = KE_IO_CreateTtySinkStream(vtty).value();
  auto freshSource = KE_IO_CreateTtySourceStream(vtty).value();
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  REQUIRE_FALSE(sink->Write({&output, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(fresh->Write({&output, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(source->Write({&input, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(fresh->Read({&output, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(output == input);
  REQUIRE_FALSE(freshSource->Write({&input, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE_FALSE(sink->Read({&output, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(output == input);
  REQUIRE(vtty->sink_write(&input, 1).value() == 1);
  REQUIRE_FALSE(source->Read({&output, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(output == input);
  REQUIRE(vtty->sink_write(&input, 1).value() == 1);
  REQUIRE_FALSE(freshSource->Read({&output, 1}, transferred));
  REQUIRE(transferred == 1);
  REQUIRE(output == input);
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("Empty TTY stream operations retain endpoint behavior during detach",
          "[tty][device]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateAnonymousKObject<kernel::KDriverObject>().value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->WriteAsync = kernel::io::WriteInline<MockWrite>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, {}, kernel::device_type::Serial, CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  auto sink = KE_IO_CreateTtySinkStream(vtty).value();
  auto source = KE_IO_CreateTtySourceStream(vtty).value();
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto *ext = KE_IO_GetDeviceContext<MockDeviceExtension>(device);
  ext->writeLimit = 0;
  const uint8_t byte = 'x';
  REQUIRE(vtty->sink_write(&byte, 1).value() == 1);
  REQUIRE(KE_TTY_TryDetachDevice(vtty) == kernel::KernelError::WouldBlock);
  const auto empty = [&] {
    size_t transferred = 99;
    REQUIRE_FALSE(sink->Read({}, transferred));
    REQUIRE(transferred == 0);
    REQUIRE_FALSE(sink->Write({}, transferred));
    REQUIRE(transferred == 0);
    REQUIRE_FALSE(source->Read({}, transferred));
    REQUIRE(transferred == 0);
    REQUIRE_FALSE(source->Write({}, transferred));
    REQUIRE(transferred == 0);
  };
  empty();
  ext->writeLimit = SIZE_MAX;
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
  empty();
  vtty->close_source();
  size_t transferred = 99;
  REQUIRE_FALSE(sink->Read({}, transferred));
  REQUIRE(transferred == 0);
  REQUIRE_FALSE(source->Read({}, transferred));
  REQUIRE(transferred == 0);
  REQUIRE(sink->Write({}, transferred) == kernel::KernelError::InvalidState);
  REQUIRE(source->Write({}, transferred) == kernel::KernelError::InvalidState);
}

TEST_CASE("Shared TTY stream permits concurrent admitted reads",
          "[tty][console-ownership][shared-binding]") {
  EnsureObjectManagerInitialized();
  auto driver = kernel::CreateKObject<kernel::KDriverObject>(
      "ConcurrentSinkReadDriver").value();
  driver->ReadAsync = kernel::io::ReadInline<MockRead>;
  driver->DeviceControlAsync = kernel::io::ControlInline<ConcurrentClaimControl>;
  auto device = KE_IO_CreateDeviceWithContext<MockDeviceExtension>(
      driver, "ConcurrentSinkReadDevice", kernel::device_type::Serial,
      CreateDeviceFlags::None).value();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  REQUIRE_FALSE(KE_TTY_AttachDevice(vtty, device));
  auto sink = KE_IO_CreateTtySinkStream(vtty).value();
  std::atomic<bool> start{false};
  bool succeeded[2] = {true, true};
  auto read = [&](size_t index) {
    while (!start.load()) std::this_thread::yield();
    for (size_t i = 0; i < 1000; ++i) {
      uint8_t byte = 0;
      size_t transferred = 99;
      if (sink->Read({&byte, 1}, transferred) || transferred != 0)
        succeeded[index] = false;
    }
  };
  std::thread first(read, 0), second(read, 1);
  start = true;
  first.join();
  second.join();
  REQUIRE(succeeded[0]);
  REQUIRE(succeeded[1]);
  REQUIRE(sink->offset == 0);
  REQUIRE_FALSE(KE_TTY_TryDetachDevice(vtty));
}

TEST_CASE("Concurrent source stream writes retain both ring payloads",
          "[tty][console-ownership]") {
  EnsureObjectManagerInitialized();
  kernel::tty::VttyPtr vtty(new kernel::tty::KVtty());
  vtty->set_flags(0);
  auto source = KE_IO_CreateTtySourceStream(vtty).value();
  std::atomic<bool> start{false};
  bool succeeded[2] = {true, true};
  auto write = [&](size_t index, uint8_t byte) {
    while (!start.load()) std::this_thread::yield();
    for (size_t i = 0; i < 200; ++i) {
      size_t transferred = 0;
      if (source->Write({&byte, 1}, transferred) || transferred != 1)
        succeeded[index] = false;
    }
  };
  std::thread first(write, 0, 'A'), second(write, 1, 'B');
  start = true;
  first.join();
  second.join();
  REQUIRE(succeeded[0]);
  REQUIRE(succeeded[1]);
  REQUIRE(source->offset == 400);
  uint8_t bytes[400]{};
  REQUIRE(vtty->sink_read(bytes, sizeof(bytes)) == sizeof(bytes));
  size_t countA = 0, countB = 0;
  for (auto byte : bytes) {
    if (byte == 'A') ++countA;
    if (byte == 'B') ++countB;
  }
  REQUIRE(countA == 200);
  REQUIRE(countB == 200);
}
