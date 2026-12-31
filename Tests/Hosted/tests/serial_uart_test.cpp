#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <string>

#include "../../../drivers/serial_uart/uart_io.hpp"

namespace {
struct FakeUart {
  std::array<uint8_t, 8> registers{};
  std::string output;
  std::string input;
  size_t input_offset = 0;
  uint8_t divisor_low = 0;
  uint8_t divisor_high = 0;
  size_t fifo_writes = 0;
  uint8_t fifo_value = 0;
  size_t writes = 0;
  bool present = true;
  bool transmitter_ready = true;
  bool fail_divisor_write = false;
  bool interrupts_enabled = true;
  size_t irq_saves = 0;
  size_t irq_restores = 0;
};

FakeUart fake;
constexpr uint16_t Base = 0x2F8;

uint8_t ReadPort(void *, uint16_t port) noexcept {
  const uint16_t reg = port & 7;
  if (reg == 5) {
    if (!fake.present) return 0xFF;
    return static_cast<uint8_t>((fake.input_offset < fake.input.size() ? 0x01 : 0) |
                                (fake.transmitter_ready ? 0x20 : 0));
  }
  if (reg == 0 && (fake.registers[3] & 0x80)) return fake.divisor_low;
  if (reg == 1 && (fake.registers[3] & 0x80)) return fake.divisor_high;
  if (reg == 0) {
    return fake.input_offset < fake.input.size()
        ? static_cast<uint8_t>(fake.input[fake.input_offset++])
        : 0;
  }
  return fake.registers[reg];
}

void WritePort(void *, uint16_t port, uint8_t value) noexcept {
  ++fake.writes;
  const uint16_t reg = port & 7;
  if (reg == 2) {
    ++fake.fifo_writes;
    fake.fifo_value = value;
    return;
  }
  if (reg == 0 && !(fake.registers[3] & 0x80)) {
    fake.output.push_back(static_cast<char>(value));
    return;
  }
  if ((fake.registers[3] & 0x80) && reg == 0) {
    if (!fake.fail_divisor_write) fake.divisor_low = value;
    return;
  }
  if ((fake.registers[3] & 0x80) && reg == 1) {
    fake.divisor_high = value;
    return;
  }
  fake.registers[reg] = value;
}

uintptr_t SaveAndDisable(void *) noexcept {
  ++fake.irq_saves;
  const uintptr_t state = fake.interrupts_enabled ? 1 : 0;
  fake.interrupts_enabled = false;
  return state;
}

void RestoreInterrupts(void *, uintptr_t state) noexcept {
  ++fake.irq_restores;
  fake.interrupts_enabled = state != 0;
}

serial_uart::detail::Uart uart(
    {nullptr, ReadPort, WritePort},
    {nullptr, SaveAndDisable, RestoreInterrupts});

struct Fixture {
  Fixture() {
    fake = {};
    fake.registers[3] = 0x03;
    uart = serial_uart::detail::Uart(
        {nullptr, ReadPort, WritePort},
        {nullptr, SaveAndDisable, RestoreInterrupts});
  }
};
}

TEST_CASE_METHOD(Fixture, "UART startup preserves the existing line settings",
                 "[serial][uart]") {
  uint16_t base = 0;
  SECTION("COM1") { base = 0x3F8; }
  SECTION("another assigned UART") { base = Base; }
  fake.divisor_low = 12;
  fake.divisor_high = 1;
  fake.registers[3] = 0x1e;
  REQUIRE(uart.Start(base));
  REQUIRE(fake.divisor_low == 12);
  REQUIRE(fake.divisor_high == 1);
  REQUIRE(fake.registers[1] == 0);
  REQUIRE(fake.registers[3] == 0x1e);
  REQUIRE(fake.registers[4] == 0x0b);
  REQUIRE(fake.fifo_writes == 1);
  REQUIRE(fake.fifo_value == 0xC7);
  REQUIRE(fake.irq_saves == 1);
  REQUIRE(fake.irq_restores == 1);
  REQUIRE(fake.interrupts_enabled);
}

TEST_CASE_METHOD(Fixture, "UART configuration applies termios format",
                 "[serial][uart][termios]") {
  REQUIRE(uart.Configure(Base, 9600, 7, 2, 2));
  REQUIRE(fake.divisor_low == 12);
  REQUIRE(fake.divisor_high == 0);
  REQUIRE(fake.registers[3] == 0x0e);
  REQUIRE_FALSE(uart.Configure(Base, 0, 8, 1, 0));
  REQUIRE_FALSE(uart.Configure(Base, 115200, 4, 1, 0));
  REQUIRE_FALSE(uart.Configure(Base, 115200, 8, 1, 3));
  REQUIRE(fake.interrupts_enabled);
}

TEST_CASE_METHOD(Fixture, "Polled driver transfers are nonblocking and exact",
                 "[serial][uart]") {
  size_t transferred = 99;
  const uint8_t output_bytes[] = {'a', '\r', '\n'};
  REQUIRE_FALSE(uart.Write(0x3F8, output_bytes, sizeof(output_bytes), transferred));
  REQUIRE(transferred == sizeof(output_bytes));
  REQUIRE(fake.output == "a\r\n");
  REQUIRE(fake.irq_saves == 1);
  REQUIRE(fake.irq_restores == 1);

  fake.transmitter_ready = false;
  REQUIRE_FALSE(uart.Write(0x3F8, output_bytes, sizeof(output_bytes), transferred));
  REQUIRE(transferred == 0);
  REQUIRE(fake.output == "a\r\n");

  fake.transmitter_ready = true;
  const std::string long_output(serial_uart::detail::Uart::kTxFifoDepth + 1, 'z');
  REQUIRE_FALSE(uart.Write(Base, reinterpret_cast<const uint8_t *>(long_output.data()),
                           long_output.size(), transferred));
  REQUIRE(transferred == serial_uart::detail::Uart::kTxFifoDepth);
  REQUIRE(fake.output == "a\r\n" + long_output.substr(0, transferred));

  fake.input = "xy";
  std::array<uint8_t, 4> input{};
  REQUIRE_FALSE(uart.Read(0x3F8, input.data(), input.size(), transferred));
  REQUIRE(transferred == 2);
  REQUIRE(std::string(input.begin(), input.begin() + transferred) == "xy");
}

TEST_CASE_METHOD(Fixture, "Floating ports return unavailable without spinning",
                 "[serial][uart]") {
  size_t transferred = 0;
  const uint8_t byte = 'x';
  fake.present = false;
  REQUIRE(uart.Write(0x3F8, &byte, 1, transferred) ==
          kernel::KernelError::DeviceNotReady);
  REQUIRE(transferred == 0);

  std::array<uint8_t, 1> input{};
  REQUIRE(uart.Read(0x3F8, input.data(), input.size(), transferred) ==
          kernel::KernelError::DeviceNotReady);
  REQUIRE(transferred == 0);
  REQUIRE(fake.irq_saves == 2);
  REQUIRE(fake.irq_restores == 2);
  REQUIRE(fake.interrupts_enabled);
}

TEST_CASE_METHOD(Fixture, "Unavailable assigned UART is rejected at start",
                 "[serial][uart]") {
  fake.present = false;
  REQUIRE_FALSE(uart.Start(Base));
  REQUIRE(fake.writes == 0);
  REQUIRE(fake.interrupts_enabled);
  REQUIRE(fake.irq_saves == fake.irq_restores);
}

TEST_CASE_METHOD(Fixture, "UART configuration rejects failed divisor readback",
                 "[serial][uart]") {
  fake.fail_divisor_write = true;
  fake.interrupts_enabled = false;
  REQUIRE_FALSE(uart.Configure(0x3F8, 9600, 8, 1, 0));
  REQUIRE_FALSE(fake.interrupts_enabled);
  REQUIRE(fake.irq_saves == fake.irq_restores);
  REQUIRE(fake.registers[3] == 0x03);
}
