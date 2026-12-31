#include <catch2/catch_test_macros.hpp>

#include "../../../kernel-hal-x86-old/v86_pic.hpp"
#include "../../../kernel-hal-x86-old/v86_native_pic.hpp"

namespace {
using namespace hal::x86;
struct Ports {
  struct Write { uint16_t port; uint8_t value; };
  Write writes[512]{};
  size_t count = 0;
  uint8_t master_isr = 0;
  uint8_t slave_isr = 0;
  uint8_t master_irr = 0;
  uint8_t slave_irr = 0;
  uint8_t master_mask = 0xfa;
  uint8_t slave_mask = 0xff;
  bool master_read_isr = false;
  bool slave_read_isr = false;
  bool ignore_master_mask = false;
  bool ignore_slave_mask = false;
  bool ignore_eoi = false;
  unsigned raw_reads = 0;
  unsigned raw_writes = 0;
  uint16_t last_raw_port = 0;
  unsigned last_raw_width = 0;
  uint32_t last_raw_value = 0;

  void write(uint16_t port, uint8_t value) noexcept {
    if (count < 512) writes[count++] = {port, value};
    if (port == 0x21 && !ignore_master_mask) master_mask = value;
    if (port == 0xa1 && !ignore_slave_mask) slave_mask = value;
    if (port == 0x20 && (value == 0x0a || value == 0x0b)) master_read_isr = value == 0x0b;
    if (port == 0xa0 && (value == 0x0a || value == 0x0b)) slave_read_isr = value == 0x0b;
    if (!ignore_eoi && port == 0x20 && value >= 0x60 && value <= 0x67)
      master_isr &= static_cast<uint8_t>(~(1u << (value & 7)));
    if (!ignore_eoi && port == 0xa0 && value >= 0x60 && value <= 0x67)
      slave_isr &= static_cast<uint8_t>(~(1u << (value & 7)));
  }
  uint8_t read(uint16_t port) noexcept {
    if (port == 0x21) return master_mask;
    if (port == 0xa1) return slave_mask;
    if (port == 0xa0) return slave_read_isr ? slave_isr : slave_irr;
    return master_read_isr ? master_isr : master_irr;
  }
  uint32_t read_width(uint16_t port, unsigned width) noexcept {
    ++raw_reads;
    last_raw_port = port;
    last_raw_width = width;
    return 0xabcdef12;
  }
  void write_width(uint16_t port, unsigned width, uint32_t value) noexcept {
    ++raw_writes;
    last_raw_port = port;
    last_raw_width = width;
    last_raw_value = value;
  }
  size_t eois() const noexcept {
    size_t n = 0;
    for (size_t i = 0; i < count; ++i)
      if ((writes[i].port == 0x20 || writes[i].port == 0xa0) &&
          writes[i].value >= 0x60 && writes[i].value <= 0x67) ++n;
    return n;
  }
};

struct Fixture {
  Ports ports;
  V86PhysicalPic<Ports> physical{ports};
  V86Pic<V86PhysicalPic<Ports>> pic{physical};
  V86InterruptWindow window{true, false};

  Fixture() { REQUIRE(pic.begin(true, 0xfa, 0xff) == V86PicBeginResult::Ready); }
};
constexpr V86PicFrame outer{0xff00, 0x1234, 0x5678};
constexpr V86PicFrame inner{0xfef0, 0xaaaa, 0xbbbb};
}// namespace

TEST_CASE("v86 PIC classifies all widths and neighboring aliases", "[v86-pic]") {
  REQUIRE(v86_classify_pic_port(0x20, 1) == V86PicPort::Pic);
  REQUIRE(v86_classify_pic_port(0xa1, 1) == V86PicPort::Pic);
  REQUIRE(v86_classify_pic_port(0x1f, 2) == V86PicPort::Unsupported);
  REQUIRE(v86_classify_pic_port(0x1d, 4) == V86PicPort::Unsupported);
  REQUIRE(v86_classify_pic_port(0x22, 1) == V86PicPort::Unsupported);
  REQUIRE(v86_classify_pic_port(0xbf, 1) == V86PicPort::Unsupported);
  REQUIRE(v86_classify_pic_port(0xffff, 2) == V86PicPort::Unsupported);
  REQUIRE(v86_classify_pic_port(0x80, 1) == V86PicPort::Other);
}

TEST_CASE("native PIC history fences firmware and concurrent native writers", "[v86-pic]") {
  NativePicHistory history;
  uint32_t first = 0;
  REQUIRE_FALSE(history.snapshot(first));
  history.establish_boot_mode();
  REQUIRE(history.snapshot(first));
  REQUIRE(history.matches(first));
  history.note_native_write();
  REQUIRE_FALSE(history.matches(first));
  uint32_t second = 0;
  REQUIRE(history.snapshot(second));
  REQUIRE(history.matches(second));
  history.invalidate();
  REQUIRE_FALSE(history.matches(second));
  REQUIRE_FALSE(history.snapshot(second));
}

TEST_CASE("v86 PIC admission and guest initialization never remap hardware", "[v86-pic]") {
  Ports ports;
  V86PhysicalPic<Ports> hardware{ports};
  V86Pic<V86PhysicalPic<Ports>> pic{hardware};
  REQUIRE(pic.begin(false, 0xfa, 0xff) == V86PicBeginResult::Unavailable);
  REQUIRE(ports.count == 0);
  ports.master_isr = 1;
  REQUIRE(pic.begin(true, 0xfa, 0xff) == V86PicBeginResult::Busy);
  ports.master_isr = 0;
  REQUIRE(pic.begin(true, 0xfa, 0xff) == V86PicBeginResult::Ready);
  REQUIRE(ports.master_mask == 0xfa);
  REQUIRE(ports.slave_mask == 0x3f);

  REQUIRE(pic.write(0x20, 0x11) == V86PicResult::Ok);
  REQUIRE(ports.master_mask == 0xff);
  REQUIRE(ports.slave_mask == 0xff);
  REQUIRE(pic.write(0x21, 0x20) == V86PicResult::Ok);
  REQUIRE(pic.write(0x21, 0x04) == V86PicResult::Ok);
  REQUIRE(pic.write(0x21, 0x01) == V86PicResult::Ok);
  REQUIRE(pic.write(0xa0, 0x11) == V86PicResult::Ok);
  REQUIRE(pic.write(0xa1, 0x28) == V86PicResult::Ok);
  REQUIRE(pic.write(0xa1, 0x02) == V86PicResult::Ok);
  REQUIRE(pic.write(0xa1, 0x01) == V86PicResult::Ok);
  for (size_t i = 0; i < ports.count; ++i) {
    if (ports.writes[i].port == 0x20 || ports.writes[i].port == 0xa0)
      REQUIRE((ports.writes[i].value == 0x0a || ports.writes[i].value == 0x0b));
  }
  ports.master_isr = 1;
  REQUIRE(pic.accept_irq(0) == V86PicResult::Ok);
  V86InterruptWindow enabled{true, false};
  V86PicDelivery delivery;
  REQUIRE(pic.deliver(enabled, outer, delivery) == V86PicDeliveryResult::Delivered);
  REQUIRE(delivery.vector == 0x20);
  REQUIRE(pic.write(0x20, 0x20) == V86PicResult::Ok);
  REQUIRE(pic.complete_iret(outer));
  REQUIRE(pic.finish());
  REQUIRE(ports.master_mask == 0xfa);
  REQUIRE(ports.slave_mask == 0xff);
}

TEST_CASE("v86 PIC admission preserves unowned native requests", "[v86-pic]") {
  Ports ports;
  V86PhysicalPic<Ports> hardware{ports};
  V86Pic<V86PhysicalPic<Ports>> pic{hardware};

  ports.master_irr = 0x10;
  REQUIRE(pic.begin(true, 0xfa, 0xff) == V86PicBeginResult::Busy);
  REQUIRE(ports.master_irr == 0x10);
  REQUIRE(ports.master_mask == 0xfa);
  REQUIRE(ports.slave_mask == 0xff);
  REQUIRE(ports.eois() == 0);
  REQUIRE_FALSE(ports.master_read_isr);
  REQUIRE_FALSE(ports.slave_read_isr);

  ports.master_irr = 0;
  ports.slave_irr = 0x40;
  REQUIRE(pic.begin(true, 0xfa, 0xff) == V86PicBeginResult::Busy);
  REQUIRE(ports.slave_irr == 0x40);
  REQUIRE(ports.eois() == 0);
  REQUIRE_FALSE(ports.master_read_isr);
  REQUIRE_FALSE(ports.slave_read_isr);

  ports.slave_irr = 0;
  ports.master_mask = 0xfb;
  const size_t writes_before = ports.count;
  REQUIRE(pic.begin(true, 0xfa, 0xff) == V86PicBeginResult::Busy);
  REQUIRE(ports.count == writes_before);
  REQUIRE(ports.master_mask == 0xfb);
}

TEST_CASE("v86 PIC restores masks without consuming new pending requests", "[v86-pic]") {
  Fixture f;
  REQUIRE(f.pic.write(0x21, 0xff) == V86PicResult::Ok);
  f.ports.master_irr = 0x10;
  f.ports.slave_irr = 0x40;
  const size_t eois_before = f.ports.eois();
  REQUIRE(f.pic.finish());
  REQUIRE(f.ports.master_mask == 0xfa);
  REQUIRE(f.ports.slave_mask == 0xff);
  REQUIRE(f.ports.master_irr == 0x10);
  REQUIRE(f.ports.slave_irr == 0x40);
  REQUIRE(f.ports.eois() == eois_before);
  REQUIRE_FALSE(f.ports.master_read_isr);
  REQUIRE_FALSE(f.ports.slave_read_isr);
}

TEST_CASE("v86 PIC never acknowledges an owned IRQ in a foreign ISR state", "[v86-pic]") {
  Fixture f;
  f.ports.master_isr = 1;
  REQUIRE(f.pic.accept_irq(0) == V86PicResult::Ok);
  V86PicDelivery delivery;
  REQUIRE(f.pic.deliver(f.window, outer, delivery) == V86PicDeliveryResult::Delivered);
  f.ports.master_isr |= 2;
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Unreconciled);
  REQUIRE(f.ports.eois() == 0);
  REQUIRE(f.ports.master_isr == 3);
  REQUIRE_FALSE(f.pic.finish());
}

TEST_CASE("v86 PIC detects lost masks without overwriting a foreign change", "[v86-pic]") {
  Fixture f;
  f.ports.master_mask = 0xff;
  const size_t writes_before = f.ports.count;
  REQUIRE(f.pic.write(0x21, 0xfe) == V86PicResult::Unreconciled);
  REQUIRE(f.ports.master_mask == 0xff);
  REQUIRE(f.ports.count == writes_before);
  REQUIRE_FALSE(f.pic.finish());
  REQUIRE(f.ports.eois() == 0);
}

TEST_CASE("v86 PIC reports failed mask programming as unreconciled", "[v86-pic]") {
  Ports ports;
  V86PhysicalPic<Ports> hardware{ports};
  V86Pic<V86PhysicalPic<Ports>> pic{hardware};
  ports.ignore_slave_mask = true;
  REQUIRE(pic.begin(true, 0xfa, 0xff) == V86PicBeginResult::Unreconciled);
  REQUIRE(ports.slave_mask == 0xff);
  REQUIRE_FALSE(pic.finish());

  Fixture f;
  f.ports.ignore_slave_mask = true;
  REQUIRE_FALSE(f.pic.finish());
  REQUIRE(f.ports.slave_mask == 0x3f);
  REQUIRE(f.ports.eois() == 0);
}

TEST_CASE("v86 PIC detects an EOI that did not retire the owned ISR", "[v86-pic]") {
  Fixture f;
  f.ports.master_isr = 1;
  REQUIRE(f.pic.accept_irq(0) == V86PicResult::Ok);
  V86PicDelivery delivery;
  REQUIRE(f.pic.deliver(f.window, outer, delivery) == V86PicDeliveryResult::Delivered);
  f.ports.ignore_eoi = true;
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Unreconciled);
  REQUIRE(f.ports.eois() == 1);
  REQUIRE(f.ports.master_isr == 1);
  REQUIRE_FALSE(f.pic.finish());
}

TEST_CASE("v86 PIC frame overflow is an unreconciled failure", "[v86-pic]") {
  Fixture f;
  V86PicDelivery d;
  for (unsigned i = 0; i < 32; ++i) {
    f.ports.master_isr = 1;
    REQUIRE(f.pic.accept_irq(0) == V86PicResult::Ok);
    f.window.restore(true);
    REQUIRE(f.pic.deliver(f.window, outer, d) == V86PicDeliveryResult::Delivered);
    REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Ok);
  }
  f.ports.master_isr = 1;
  REQUIRE(f.pic.accept_irq(0) == V86PicResult::Ok);
  f.window.restore(true);
  REQUIRE(f.pic.deliver(f.window, outer, d) == V86PicDeliveryResult::Unreconciled);
  REQUIRE_FALSE(f.pic.finish());
}

TEST_CASE("v86 PIC defers masked IRQs and respects the STI shadow", "[v86-pic]") {
  Fixture f;
  REQUIRE(f.pic.write(0x21, 0xff) == V86PicResult::Ok);
  f.ports.master_isr = 1;
  REQUIRE(f.pic.accept_irq(0) == V86PicResult::Ok);
  V86PicDelivery delivery;
  REQUIRE(f.pic.deliver(f.window, outer, delivery) == V86PicDeliveryResult::None);
  uint8_t irr = 0;
  REQUIRE(f.pic.read(0x20, irr) == V86PicResult::Ok);
  REQUIRE((irr & 1) != 0);
  REQUIRE(f.pic.write(0x21, 0xfe) == V86PicResult::Ok);
  f.window.cli();
  f.window.sti();
  REQUIRE(f.pic.deliver(f.window, outer, delivery) == V86PicDeliveryResult::None);
  f.window.instruction_completed();
  REQUIRE(f.pic.deliver(f.window, outer, delivery) == V86PicDeliveryResult::Delivered);
  REQUIRE(delivery.vector == 0x08);
  REQUIRE_FALSE(f.window.enabled);
  REQUIRE_FALSE(f.pic.finish());
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Ok);
  REQUIRE(f.pic.complete_iret(outer));
  REQUIRE(f.pic.finish());
}

TEST_CASE("v86 STI delays interrupts only when enabling IF", "[v86-pic]") {
  V86InterruptWindow window{true, false};
  window.sti();
  REQUIRE(window.permits_irq());
  window.cli();
  window.sti();
  REQUIRE_FALSE(window.permits_irq());
  window.instruction_completed();
  REQUIRE(window.permits_irq());
}

TEST_CASE("v86 single-step refuses delayed debug and repeated instructions", "[v86-pic]") {
  const auto supported = [](const uint8_t (&code)[16]) {
    return v86_sti_next_step_supported([&](uint8_t offset) { return code[offset]; });
  };
  const uint8_t nop[16] = {0x90};
  const uint8_t pop_ss[16] = {0x17};
  const uint8_t mov_ss[16] = {0x66, 0x8e, 0xd0};
  const uint8_t mov_ds[16] = {0x8e, 0xd8};
  const uint8_t lss[16] = {0x0f, 0xb2};
  const uint8_t rep[16] = {0x67, 0xf3, 0xa5};
  const uint8_t long_prefix[16] = {0x66, 0x66, 0x66, 0x66, 0x66,
                                   0x66, 0x66, 0x66, 0x66, 0x66,
                                   0x66, 0x66, 0x66, 0x66, 0x8e};
  REQUIRE(supported(nop));
  REQUIRE_FALSE(supported(pop_ss));
  REQUIRE_FALSE(supported(mov_ss));
  REQUIRE(supported(mov_ds));
  REQUIRE_FALSE(supported(lss));
  REQUIRE_FALSE(supported(rep));
  REQUIRE_FALSE(supported(long_prefix));
}

TEST_CASE("v86 PIC detects an owner lost before EOI", "[v86-pic]") {
  Fixture f;
  f.ports.master_isr = 1;
  REQUIRE(f.pic.accept_irq(0) == V86PicResult::Ok);
  V86PicDelivery d;
  REQUIRE(f.pic.deliver(f.window, outer, d) == V86PicDeliveryResult::Delivered);
  f.ports.master_isr = 0;
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Unreconciled);
  REQUIRE(f.ports.eois() == 0);
  REQUIRE_FALSE(f.pic.finish());
}

TEST_CASE("v86 PIC nested EOIs acknowledge their physical owners once", "[v86-pic]") {
  Fixture f;
  REQUIRE(f.pic.write(0x21, 0) == V86PicResult::Ok);
  f.ports.master_isr = 1u << 4;
  REQUIRE(f.pic.accept_irq(4) == V86PicResult::Ok);
  V86PicDelivery d;
  REQUIRE(f.pic.deliver(f.window, outer, d) == V86PicDeliveryResult::Delivered);
  REQUIRE(d.vector == 0x0c);
  f.ports.master_isr |= 1u << 1;
  REQUIRE(f.pic.accept_irq(1) == V86PicResult::Ok);
  f.window.restore(true);
  REQUIRE(f.pic.deliver(f.window, inner, d) == V86PicDeliveryResult::Delivered);
  REQUIRE(d.vector == 0x09);
  REQUIRE(f.pic.write(0x20, 0x64) == V86PicResult::Unsupported);
  REQUIRE(f.ports.eois() == 0);
  REQUIRE(f.pic.write(0x20, 0x61) == V86PicResult::Ok);
  REQUIRE_FALSE(f.pic.complete_iret(outer));
  REQUIRE(f.pic.complete_iret(inner));
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Ok);
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Unsupported);
  REQUIRE(f.ports.eois() == 2);
  REQUIRE(f.pic.complete_iret(outer));
  REQUIRE(f.pic.finish());
}

TEST_CASE("v86 slave IRQ requires slave then master EOI", "[v86-pic]") {
  Fixture f;
  f.ports.master_isr = 4;
  f.ports.slave_isr = 0x40;
  REQUIRE(f.pic.accept_irq(14) == V86PicResult::Ok);
  V86PicDelivery d;
  REQUIRE(f.pic.deliver(f.window, outer, d) == V86PicDeliveryResult::Delivered);
  REQUIRE(d.vector == 0x76);
  uint8_t isr = 0;
  REQUIRE(f.pic.write(0xa0, 0x0b) == V86PicResult::Ok);
  REQUIRE(f.pic.read(0xa0, isr) == V86PicResult::Ok);
  REQUIRE(isr == 0x40);
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Unsupported);
  REQUIRE(f.pic.write(0xa0, 0x66) == V86PicResult::Ok);
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Ok);
  REQUIRE(f.ports.eois() == 2);
  REQUIRE(f.pic.complete_iret(outer));
  REQUIRE(f.pic.finish());
}

TEST_CASE("v86 PIC refuses foreign in-service IRQs and missing owners", "[v86-pic]") {
  Fixture f;
  f.ports.master_isr = 0x03;
  REQUIRE(f.pic.accept_irq(0) == V86PicResult::Unreconciled);
  REQUIRE(f.ports.eois() == 0);
  REQUIRE_FALSE(f.pic.finish());
}

TEST_CASE("v86 PIC spurious IRQ7 and IRQ15 never acknowledge another line", "[v86-pic]") {
  Fixture f;
  REQUIRE(f.pic.write(0x21, 0) == V86PicResult::Ok);
  REQUIRE(f.pic.write(0xa1, 0) == V86PicResult::Ok);
  V86PicDelivery d;
  REQUIRE(f.pic.accept_irq(7) == V86PicResult::Ok);
  REQUIRE(f.pic.deliver(f.window, outer, d) == V86PicDeliveryResult::Delivered);
  REQUIRE(d.spurious);
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Ok);
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Unsupported);
  REQUIRE(f.ports.eois() == 0);
  REQUIRE(f.pic.complete_iret(outer));
  f.ports.master_isr = 4;
  REQUIRE(f.pic.accept_irq(15) == V86PicResult::Ok);
  f.window.restore(true);
  REQUIRE(f.pic.deliver(f.window, inner, d) == V86PicDeliveryResult::Delivered);
  REQUIRE(d.spurious);
  REQUIRE(f.pic.write(0xa0, 0x20) == V86PicResult::Ok);
  REQUIRE(f.pic.write(0x20, 0x20) == V86PicResult::Ok);
  REQUIRE(f.ports.eois() == 1);
  REQUIRE(f.pic.complete_iret(inner));
  REQUIRE(f.pic.finish());
}

TEST_CASE("v86 PIC rejects unsupported commands without false reconciliation", "[v86-pic]") {
  Fixture f;
  REQUIRE(f.pic.write(0x20, 0x68) == V86PicResult::Unsupported);
  REQUIRE(f.pic.write(0x20, 0x0c) == V86PicResult::Unsupported);
  REQUIRE(f.pic.write(0x20, 0x11) == V86PicResult::Ok);
  REQUIRE(f.pic.write(0x21, 0x21) == V86PicResult::Unsupported);
  REQUIRE_FALSE(f.pic.reconciled());
  REQUIRE_FALSE(f.pic.finish());
  REQUIRE(f.ports.master_mask == 0xff);
  REQUIRE(f.ports.slave_mask == 0xff);
}

TEST_CASE("v86 mediated port routing isolates hardware and retains partial effects", "[v86-pic]") {
  Fixture f;
  auto out = [&](uint16_t port, unsigned width, uint32_t value) {
    return v86_port_write(true, f.pic, f.ports, port, width, value);
  };
  auto in = [&](uint16_t port, unsigned width, uint32_t &value) {
    return v86_port_read(true, f.pic, f.ports, port, width, value);
  };
  REQUIRE(out(0x20, 1, 0x11) == V86IoResult::Ok);
  REQUIRE(out(0x21, 1, 0x20) == V86IoResult::Ok);
  REQUIRE(out(0x21, 1, 0x04) == V86IoResult::Ok);
  REQUIRE(out(0x21, 1, 0x01) == V86IoResult::Ok);
  REQUIRE(out(0x21, 1, 0xfe) == V86IoResult::Ok);
  uint32_t value = 0;
  REQUIRE(in(0x21, 1, value) == V86IoResult::Ok);
  REQUIRE(value == 0xfe);
  REQUIRE(f.ports.raw_reads == 0);
  REQUIRE(f.ports.raw_writes == 0);

  REQUIRE(out(0x80, 4, 0x87654321) == V86IoResult::Ok);
  REQUIRE(f.ports.raw_writes == 1);
  REQUIRE(f.ports.last_raw_value == 0x87654321);
  REQUIRE(in(0x80, 2, value) == V86IoResult::Ok);
  REQUIRE(value == 0xabcdef12);
  REQUIRE(f.ports.raw_reads == 1);
  REQUIRE(out(0x1f, 2, 0xaaaa) == V86IoResult::Unsupported);
  REQUIRE(in(0xa0, 4, value) == V86IoResult::Unsupported);
  REQUIRE(out(0x22, 1, 0x11) == V86IoResult::Unsupported);
  REQUIRE(f.ports.raw_writes == 1);
  REQUIRE(f.ports.raw_reads == 1);
  REQUIRE(in(0x21, 1, value) == V86IoResult::Ok);
  REQUIRE(value == 0xfe);

  f.ports.master_isr = 1;
  REQUIRE(f.pic.accept_irq(0) == V86PicResult::Ok);
  V86PicDelivery delivery;
  REQUIRE(f.pic.deliver(f.window, outer, delivery) == V86PicDeliveryResult::Delivered);
  REQUIRE(delivery.vector == 0x20);
  REQUIRE(out(0x20, 1, 0x20) == V86IoResult::Ok);
  REQUIRE(f.ports.eois() == 1);
  REQUIRE(out(0x20, 1, 0x20) == V86IoResult::Unsupported);
  REQUIRE(f.ports.eois() == 1);
  REQUIRE(f.pic.complete_iret(outer));
  REQUIRE(f.pic.finish());
}

TEST_CASE("legacy port routing retains its direct I/O behavior", "[v86-pic]") {
  Fixture f;
  uint32_t value = 0;
  REQUIRE(v86_port_write(false, f.pic, f.ports, 0x20, 4, 123) == V86IoResult::Ok);
  REQUIRE(f.ports.raw_writes == 1);
  REQUIRE(f.ports.last_raw_width == 4);
  REQUIRE(v86_port_read(false, f.pic, f.ports, 0xa0, 2, value) == V86IoResult::Ok);
  REQUIRE(f.ports.raw_reads == 1);
}
