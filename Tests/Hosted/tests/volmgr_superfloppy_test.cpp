#include <catch2/catch_test_macros.hpp>

#include <kernel/storage/partition.hpp>

#include <array.hpp>
#include <span.hpp>

using namespace volmgr;

namespace {

using Sector = kstd::array<uint8_t, 512>;

void PutLe16(kstd::span<uint8_t> p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>(v >> 8);
}

void PutLe32(kstd::span<uint8_t> p, uint32_t v) {
  PutLe16(p, static_cast<uint16_t>(v & 0xFFFF));
  PutLe16(p.subspan(2), static_cast<uint16_t>(v >> 16));
}

void SetMbrEntry(kstd::span<uint8_t> sector0, size_t index, uint8_t status, uint8_t type, uint32_t startLba, uint32_t sectors) {
  const kstd::span<uint8_t> e = sector0.subspan(446 + index * 16);
  e[0] = status;
  e[4] = type;
  PutLe32(e.subspan(8), startLba);
  PutLe32(e.subspan(12), sectors);
}

// A DOS-formatted 1.44M boot sector (mkfs.fat / FORMAT A: layout).
Sector Fat12Floppy144() {
  Sector s{};
  s[0] = 0xEB;
  s[1] = 0x3C;
  s[2] = 0x90;
  const char oem[8] = {'M', 'S', 'D', 'O', 'S', '5', '.', '0'};
  for (size_t i = 0; i < 8; i++) s[3 + i] = static_cast<uint8_t>(oem[i]);
  const kstd::span<uint8_t> v(s.data(), s.size());
  PutLe16(v.subspan(11), 512); // bytes per sector
  s[13] = 1;                   // sectors per cluster
  PutLe16(v.subspan(14), 1);   // reserved sectors
  s[16] = 2;                   // FATs
  PutLe16(v.subspan(17), 224); // root entries
  PutLe16(v.subspan(19), 2880);// total sectors
  s[21] = 0xF0;                // media
  PutLe16(v.subspan(22), 9);   // sectors per FAT
  PutLe16(v.subspan(24), 18);  // sectors per track
  PutLe16(v.subspan(26), 2);   // heads
  // Boot code bytes over the MBR table area, as on real floppies.
  for (size_t i = 62; i < 510; i++) s[i] = static_cast<uint8_t>(0x5A ^ i);
  s[510] = 0x55;
  s[511] = 0xAA;
  return s;
}

ByteView View(const Sector &s) { return ByteView(s.data(), s.size()); }

}// namespace

TEST_CASE("Superfloppy detection", "[volmgr][superfloppy]") {
  SECTION("A FAT12 1.44M boot sector is a superfloppy, not an MBR") {
    const auto s = Fat12Floppy144();
    REQUIRE(IsFatBootSector(View(s)));
    REQUIRE(DetectScheme(View(s), ByteView{}, 2880) == PartitionScheme::SuperFloppy);
    REQUIRE(DetectScheme(View(s), ByteView{}) == PartitionScheme::SuperFloppy);
    const auto vol = SuperFloppyVolume(View(s), 2880);
    REQUIRE(vol.baseOffsetBytes == 0);
    REQUIRE(vol.lengthBytes == 2880ull * 512);
  }

  SECTION("A boot sector with zeroed table area is still a superfloppy") {
    auto s = Fat12Floppy144();
    for (size_t i = 446; i < 510; i++) s[i] = 0;
    REQUIRE(DetectScheme(View(s), ByteView{}, 2880) == PartitionScheme::SuperFloppy);
  }

  SECTION("The volume is bounded by the disk size") {
    const auto s = Fat12Floppy144();
    REQUIRE(SuperFloppyVolume(View(s), 1440).lengthBytes == 1440ull * 512);
  }

  SECTION("A 32-bit total sector count is used when the 16-bit one is zero") {
    auto s = Fat12Floppy144();
    const kstd::span<uint8_t> v(s.data(), s.size());
    PutLe16(v.subspan(19), 0);
    PutLe32(v.subspan(32), 70000);
    REQUIRE(FatTotalSectors(View(s)) == 70000);
  }

  SECTION("A classic MBR (no jump opcode) stays an MBR") {
    Sector s{};
    s[0] = 0xFA;// cli
    SetMbrEntry(kstd::span<uint8_t>(s.data(), s.size()), 0, 0x80, 0x06, 63, 1000);
    s[510] = 0x55;
    s[511] = 0xAA;
    REQUIRE_FALSE(IsFatBootSector(View(s)));
    REQUIRE(DetectScheme(View(s), ByteView{}, 2048) == PartitionScheme::Mbr);
  }

  SECTION("An MBR starting with a jump but holding a valid table stays an MBR") {
    auto s = Fat12Floppy144();
    for (size_t i = 446; i < 510; i++) s[i] = 0;
    SetMbrEntry(kstd::span<uint8_t>(s.data(), s.size()), 0, 0x80, 0x06, 63, 1000);
    SetMbrEntry(kstd::span<uint8_t>(s.data(), s.size()), 1, 0x00, 0x0B, 1063, 500);
    REQUIRE(DetectScheme(View(s), ByteView{}, 4096) == PartitionScheme::Mbr);
  }

  SECTION("Overlapping or out-of-disk entries do not count as a real MBR") {
    auto s = Fat12Floppy144();
    for (size_t i = 446; i < 510; i++) s[i] = 0;
    const kstd::span<uint8_t> v(s.data(), s.size());
    SetMbrEntry(v, 0, 0x00, 0x06, 63, 1000);
    SetMbrEntry(v, 1, 0x00, 0x06, 500, 1000);
    REQUIRE(DetectScheme(View(s), ByteView{}, 4096) == PartitionScheme::SuperFloppy);
    for (size_t i = 446; i < 510; i++) s[i] = 0;
    SetMbrEntry(v, 0, 0x00, 0x06, 63, 1000);
    REQUIRE(DetectScheme(View(s), ByteView{}, 2880) == PartitionScheme::Mbr);
    REQUIRE(DetectScheme(View(s), ByteView{}, 500) == PartitionScheme::SuperFloppy);
  }

  SECTION("Garbage is neither") {
    Sector s{};
    for (size_t i = 0; i < s.size(); i++) s[i] = static_cast<uint8_t>(i * 37 + 11);
    s[0] = 0x12;
    REQUIRE_FALSE(IsFatBootSector(View(s)));
    REQUIRE(DetectScheme(View(s), ByteView{}, 2880) == PartitionScheme::None);
  }

  SECTION("Invalid BPB fields reject the boot sector") {
    auto s = Fat12Floppy144();
    s[13] = 3;// sectors per cluster not a power of two
    REQUIRE_FALSE(IsFatBootSector(View(s)));
    s = Fat12Floppy144();
    s[16] = 0;// no FAT
    REQUIRE_FALSE(IsFatBootSector(View(s)));
    s = Fat12Floppy144();
    s[21] = 0x12;// media descriptor
    REQUIRE_FALSE(IsFatBootSector(View(s)));
    s = Fat12Floppy144();
    PutLe16(kstd::span<uint8_t>(s.data(), s.size()).subspan(11), 500);
    REQUIRE_FALSE(IsFatBootSector(View(s)));
  }
}

TEST_CASE("Partition size validation", "[volmgr][validate]") {
  SECTION("Unknown disk size accepts everything") {
    REQUIRE_FALSE(ValidatePartition(PartitionInfo{1ull << 40, 1ull << 40}, 0));
  }
  SECTION("A partition inside the disk is accepted") {
    REQUIRE_FALSE(ValidatePartition(PartitionInfo{63 * 512, 937 * 512}, 1000));
  }
  SECTION("A partition ending past the disk is an error") {
    REQUIRE(ValidatePartition(PartitionInfo{63 * 512, 938 * 512}, 1000) == kernel::KernelError::OutOfRange);
  }
  SECTION("A partition starting past the disk is an error") {
    REQUIRE(ValidatePartition(PartitionInfo{1000 * 512, 512}, 1000) == kernel::KernelError::OutOfRange);
  }
}
