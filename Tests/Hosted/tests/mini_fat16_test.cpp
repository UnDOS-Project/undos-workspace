#include <catch2/catch_test_macros.hpp>

#include <kernel/hal/x86/bootdev.hpp>
#include <kernel/initial/boot_device_vfs.hpp>
#include <kernel/vfs.hpp>

#include "initial/mini_fat16.hpp"
#include "configuration_manager_io.hpp"
#include "ob_test_support.hpp"

#include <array>
#include <cstring>
#include <map>

namespace {
constexpr uint32_t kSectorSize = 512;
constexpr uint32_t kPartitionStart = 16;
constexpr uint32_t kVolumeId = 0x39374d14;
std::array<uint8_t, 64 * kSectorSize> g_disk{};
std::array<uint8_t, 64 * kSectorSize> g_disk2{};
std::array<uint8_t, 64 * kSectorSize> g_secondPartition{};
std::array<uint8_t, kSectorSize> g_gptHeader{};
std::array<uint8_t, kSectorSize> g_gptEntries{};
std::map<uint32_t, std::array<uint8_t, kSectorSize>> g_sparseSectors;
bool g_gptPresent = false;
uint16_t g_diskCount = 1;
bool g_secondPartitionPresent = false;
bool g_failSecondDisk = false;
uint32_t g_partitionStart = kPartitionStart;
uint32_t g_partitionSectors = 4200;
size_t g_readCalls = 0;
bool g_outsideRead = false;

void put16(uint8_t *p, uint16_t value) {
  p[0] = static_cast<uint8_t>(value);
  p[1] = static_cast<uint8_t>(value >> 8);
}

void put32(uint8_t *p, uint32_t value) {
  p[0] = static_cast<uint8_t>(value);
  p[1] = static_cast<uint8_t>(value >> 8);
  p[2] = static_cast<uint8_t>(value >> 16);
  p[3] = static_cast<uint8_t>(value >> 24);
}

void put64(uint8_t *p, uint64_t value) {
  put32(p, static_cast<uint32_t>(value));
  put32(p + 4, static_cast<uint32_t>(value >> 32));
}

void set_root_entry(size_t index, const std::array<uint8_t, 11> &name) {
  auto *entry = g_disk.data() + 19 * kSectorSize + index * 32;
  std::memcpy(entry, name.data(), name.size());
  entry[11] = 0x20;
  put16(entry + 26, 2);
  put32(entry + 28, 4);
}

std::array<uint8_t, 11> short_name(const char *base, const char *extension) {
  std::array<uint8_t, 11> name{};
  name.fill(' ');
  for (size_t i = 0; i < 8 && base[i]; ++i) name[i] = static_cast<uint8_t>(base[i]);
  for (size_t i = 0; i < 3 && extension[i]; ++i) name[8 + i] = static_cast<uint8_t>(extension[i]);
  return name;
}

void prepare_image(uint32_t partitionSectors = 4200, uint8_t sectorsPerCluster = 1,
                   uint16_t fileCluster = 2, uint32_t partitionStart = kPartitionStart) {
  g_disk.fill(0);
  g_disk2.fill(0);
  g_secondPartition.fill(0);
  g_gptHeader.fill(0);
  g_gptEntries.fill(0);
  g_sparseSectors.clear();
  g_gptPresent = false;
  g_diskCount = 1;
  g_secondPartitionPresent = false;
  g_failSecondDisk = false;
  g_partitionStart = partitionStart;
  g_partitionSectors = partitionSectors;
  g_readCalls = 0;
  g_outsideRead = false;

  auto *mbr = g_disk.data();
  mbr[510] = 0x55;
  mbr[511] = 0xAA;
  mbr[446 + 4] = 0x06;
  put32(mbr + 446 + 8, partitionStart);
  put32(mbr + 446 + 12, partitionSectors);

  auto *bpb = g_disk.data() + kSectorSize;
  bpb[0] = 0xeb;
  bpb[2] = 0x90;
  put16(bpb + 11, kSectorSize);
  bpb[13] = sectorsPerCluster;
  put16(bpb + 14, 1);
  bpb[16] = 1;
  put16(bpb + 17, 16);
  put16(bpb + 19, static_cast<uint16_t>(partitionSectors));
  bpb[21] = 0xF8;
  put16(bpb + 22, 17);
  bpb[38] = 0x29;
  put32(bpb + 39, kVolumeId);
  bpb[510] = 0x55;
  bpb[511] = 0xAA;

  auto *root = g_disk.data() + 19 * kSectorSize;
  constexpr char diskName[11] = {'M','I','X','E','D',' ',' ',' ','T','X','T'};
  for (size_t i = 0; i < sizeof(diskName); ++i) root[i] = static_cast<uint8_t>(diskName[i]);
  root[11] = 0x20;
  put16(root + 26, fileCluster);
  put32(root + 28, 4);

  auto *data = g_disk.data() + 20 * kSectorSize;
  data[0] = 'd'; data[1] = 'a'; data[2] = 't'; data[3] = 'a';
}

std::array<uint8_t, kSectorSize> &partition_sector(uint32_t relative) {
  return g_sparseSectors[g_partitionStart + relative];
}

void set_entry(uint8_t *entry, const char *base, const char *extension,
               uint8_t attributes, uint32_t cluster, uint32_t size) {
  const auto name = short_name(base, extension);
  std::memcpy(entry, name.data(), name.size());
  entry[11] = attributes;
  put16(entry + 20, static_cast<uint16_t>(cluster >> 16));
  put16(entry + 26, static_cast<uint16_t>(cluster));
  put32(entry + 28, size);
}

void prepare_fat32(bool activeSecondFat) {
  prepare_image(70000);
  auto *bpb = g_disk.data() + kSectorSize;
  bpb[16] = activeSecondFat ? 2 : 1;
  put16(bpb + 17, 0);
  put16(bpb + 19, 0);
  put16(bpb + 22, 0);
  put32(bpb + 32, 70000);
  put32(bpb + 36, 600);
  put16(bpb + 40, activeSecondFat ? 0x81 : 0);
  put16(bpb + 42, 0);
  put32(bpb + 44, 2);
  bpb[66] = 0x29;
  put32(bpb + 67, kVolumeId);
  const uint32_t fatStart = activeSecondFat ? 601 : 1;
  const uint32_t dataStart = activeSecondFat ? 1201 : 601;
  auto &fatLow = partition_sector(fatStart);
  put32(fatLow.data() + 2 * 4, 3);
  put32(fatLow.data() + 3 * 4, 0xffffffff);
  auto &fatHigh = partition_sector(fatStart + 512);
  put32(fatHigh.data() + 4 * 4, 0xffffffff);
  put32(fatHigh.data() + 5 * 4, 0xf0010006);
  auto &rootFirst = partition_sector(dataStart);
  rootFirst.fill(0xe5);
  auto &rootSecond = partition_sector(dataStart + 1);
  set_entry(rootSecond.data(), "SYSTEM", "", 0x10, 65540, 0);
  auto &subdir = partition_sector(dataStart + 65538);
  set_entry(subdir.data(), "MACHI", "", 0x20, 65541, 700);
  partition_sector(dataStart + 65539).fill(0xa5);
  partition_sector(dataStart + 65540).fill(0x5a);
}
}

UNDOS_HAL_API_DEF bool HAL_BOOTDEV_GetHardDiskCount(uint16_t &count) noexcept {
  count = g_diskCount;
  return true;
}

UNDOS_HAL_API_DEF bool HAL_BOOTDEV_ReadSectors(uint8_t drive, uint32_t lba, uint32_t count,
                                               kstd::span<uint8_t> buffer) noexcept {
  ++g_readCalls;
  if (drive < 0x80 || drive >= 0x80 + g_diskCount || (drive == 0x81 && g_failSecondDisk))
    return false;
  const auto &disk = drive == 0x81 ? g_disk2 : g_disk;
  if (lba == 1 && count == 1) {
    __builtin_memcpy(buffer.data(), g_gptHeader.data(), kSectorSize);
    return true;
  }
  if (g_gptPresent && lba == 2 && count == 1) {
    __builtin_memcpy(buffer.data(), g_gptEntries.data(), kSectorSize);
    return true;
  }
  if (drive == 0x80 && g_secondPartitionPresent && lba >= 8192 && lba < 8192 + g_partitionSectors) {
    if (count > 8192 + g_partitionSectors - lba ||
        lba - 8192 + count + 1 > g_secondPartition.size() / kSectorSize ||
        buffer.size() != static_cast<size_t>(count) * kSectorSize) return false;
    __builtin_memcpy(buffer.data(), g_secondPartition.data() + (lba - 8192 + 1) * kSectorSize, buffer.size());
    return true;
  }
  if (lba >= g_partitionStart &&
      (static_cast<uint64_t>(lba) + count > static_cast<uint64_t>(g_partitionStart) + g_partitionSectors)) {
    g_outsideRead = true;
  }
  if (buffer.size() != static_cast<size_t>(count) * kSectorSize) return false;
  if (lba == 0) {
    if (count != 1) return false;
    __builtin_memcpy(buffer.data(), disk.data(), buffer.size());
    return true;
  }
  if (lba < g_partitionStart) return false;
  const uint64_t relative = static_cast<uint64_t>(lba) - g_partitionStart;
  if (relative + count > g_partitionSectors) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const auto sparse = g_sparseSectors.find(lba + i);
    if (drive == 0x80 && sparse != g_sparseSectors.end()) {
      __builtin_memcpy(buffer.data() + i * kSectorSize, sparse->second.data(), kSectorSize);
    } else {
      if (relative + i + 1 >= disk.size() / kSectorSize) return false;
      __builtin_memcpy(buffer.data() + i * kSectorSize,
                       disk.data() + (relative + i + 1) * kSectorSize, kSectorSize);
    }
  }
  return true;
}

TEST_CASE("Mini FAT16 accepts reads from the final partition sector and uppercases both name parts", "[fat][mini-fat16]") {
  prepare_image();
  REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
  g_readCalls = 0;
  kstd::vector<uint8_t> contents;
  REQUIRE_FALSE(kernel::initial::minifat::ReadFile("mIxEd.tXt", contents));
  REQUIRE(contents.size() == 4);
  REQUIRE(contents[0] == 'd');
  REQUIRE(contents[1] == 'a');
  REQUIRE(contents[2] == 't');
  REQUIRE(contents[3] == 'a');
  REQUIRE_FALSE(g_outsideRead);
  REQUIRE(g_readCalls == 3);
}

TEST_CASE("Boot volume finalizes hive file nodes for VFS reads and seeks", "[vfs][mini-fat16][cm]") {
  EnsureObjectManagerInitialized();
  prepare_image();
  std::memcpy(g_disk.data() + 22 * kSectorSize, g_disk.data() + 20 * kSectorSize, kSectorSize);
  const auto setEntry = [](uint8_t *entry, const char *name, uint8_t attributes,
                           uint16_t cluster, uint32_t size) {
    std::memset(entry, 0, kSectorSize);
    const auto shortName = short_name(name, "");
    std::memcpy(entry, shortName.data(), shortName.size());
    entry[11] = attributes;
    put16(entry + 26, cluster);
    put32(entry + 28, size);
  };
  setEntry(g_disk.data() + 19 * kSectorSize, "SYSTEM", 0x10, 2, 0);
  setEntry(g_disk.data() + 20 * kSectorSize, "CONFIG", 0x10, 3, 0);
  setEntry(g_disk.data() + 21 * kSectorSize, "MACHI", 0x20, 4, 4);
  put16(g_disk.data() + 2 * kSectorSize + 2 * 2, 0xFFFF);
  put16(g_disk.data() + 2 * kSectorSize + 3 * 2, 0xFFFF);

  kernel::initial::init_boot_device_volume(kVolumeId);
  auto opened = KE_VFS_OpenFile("/System/Config/MACHI", kernel::KIOObject::OpenMode::ReadWrite);
  REQUIRE(opened);
  const auto &file = *opened;
  REQUIRE(file->vfsNode->type == kernel::VFSNodeType::File);
  REQUIRE(file->vfsNode->size == 4);
  uint8_t bytes[4]{};
  REQUIRE_FALSE(kernel::configuration_manager_io::ReadRawAt(file, 0, kstd::span<uint8_t>(bytes, 4)));
  REQUIRE(std::memcmp(bytes, "data", 4) == 0);
  REQUIRE_FALSE(kernel::configuration_manager_io::ReadRawAt(file, 2, kstd::span<uint8_t>(bytes, 2)));
  REQUIRE(bytes[0] == 't');
  REQUIRE(bytes[1] == 'a');
  auto end = KE_VFS_SeekFileRelative(file, -1, kernel::VFSSeekOrigin::End);
  REQUIRE(end);
  REQUIRE(*end == 3);
  auto read = KE_VFS_ReadFile(file, kstd::span<uint8_t>(bytes, 4));
  REQUIRE(read);
  REQUIRE(*read == 1);
  REQUIRE(bytes[0] == 'a');
  read = KE_VFS_ReadFile(file, kstd::span<uint8_t>(bytes, 4));
  REQUIRE(read);
  REQUIRE(*read == 0);
  auto written = KE_VFS_WriteFile(file, kstd::span<const uint8_t>(bytes, 1));
  REQUIRE_FALSE(written);
  REQUIRE(written.error() == kernel::KernelError::Unsupported);
  REQUIRE_FALSE(KE_VFS_CloseFile(file));

  auto missing = KE_VFS_OpenFile("/System/Config/MISSING", kernel::KIOObject::OpenMode::Read);
  REQUIRE_FALSE(missing);
  REQUIRE(missing.error() == kernel::KernelError::NotFound);
  REQUIRE_FALSE(KE_VFS_Unmount("/"));
}

TEST_CASE("Mini FAT16 preserves final-dot, 8.3 truncation, padding, and non-ASCII name bytes", "[fat][mini-fat16]") {
  prepare_image();
  REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
  const uint8_t highByteName[11] = {0xe1, ' ', ' ', ' ', ' ', ' ', ' ', ' ', 'T', ' ', ' '};
  set_root_entry(0, short_name("ALPHA.BE", "TXT"));
  set_root_entry(1, short_name("LONGFILE", "EXT"));
  set_root_entry(2, short_name("A", "B"));
  std::array<uint8_t, 11> nonAscii{};
  std::memcpy(nonAscii.data(), highByteName, sizeof(highByteName));
  set_root_entry(3, nonAscii);

  const auto expectFile = [](kstd::string_view name) {
    kstd::vector<uint8_t> contents;
    REQUIRE_FALSE(kernel::initial::minifat::ReadFile(name, contents));
    REQUIRE(contents.size() == 4);
    REQUIRE(contents[0] == 'd');
    REQUIRE(contents[1] == 'a');
    REQUIRE(contents[2] == 't');
    REQUIRE(contents[3] == 'a');
  };
  expectFile("alpha.beta.txt");
  expectFile("LongFilename.extension");
  expectFile("a.b");
  const char nonAsciiPath[] = {static_cast<char>(0xe1), '.', 't', '\0'};
  expectFile(kstd::string_view(nonAsciiPath, 3));
}

TEST_CASE("Mini FAT16 rejects an out-of-range or partition-crossing cluster read before HAL I/O", "[fat][mini-fat16]") {
  SECTION("first sector beyond the partition") {
    prepare_image(4200, 1, 4183);
    REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
    g_readCalls = 0;
    kstd::vector<uint8_t> contents;
    REQUIRE(kernel::initial::minifat::ReadFile("mixed.txt", contents) == kernel::KernelError::OutOfRange);
    REQUIRE_FALSE(g_outsideRead);
    REQUIRE(g_readCalls == 2);
  }

  SECTION("cluster read crossing the partition end") {
    prepare_image(8400, 2, 4192);
    REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
    g_readCalls = 0;
    kstd::vector<uint8_t> contents;
    REQUIRE(kernel::initial::minifat::ReadFile("mixed.txt", contents) == kernel::KernelError::OutOfRange);
    REQUIRE_FALSE(g_outsideRead);
    REQUIRE(g_readCalls == 2);
  }
}

TEST_CASE("Mini FAT16 rejects absolute LBA overflow without issuing the overflowing read", "[fat][mini-fat16]") {
  prepare_image(4200, 1, 2, UINT32_MAX - 1);
  REQUIRE(kernel::initial::minifat::SelectVolume(kVolumeId) == kernel::KernelError::OutOfRange);
  REQUIRE_FALSE(g_outsideRead);
  REQUIRE(g_readCalls == 2);
}

TEST_CASE("Early root UUID selects a unique BIOS disk and partition", "[fat][mini-fat16]") {
  SECTION("the second BIOS disk") {
    prepare_image();
    g_disk2 = g_disk;
    put32(g_disk.data() + kSectorSize + 39, 0x11111111);
    g_diskCount = 2;
    REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
    kstd::vector<uint8_t> contents;
    REQUIRE_FALSE(kernel::initial::minifat::ReadFile("mixed.txt", contents));
    REQUIRE(contents.size() == 4);
    REQUIRE(contents[0] == 'd');
  }

  SECTION("the second primary partition") {
    prepare_image();
    g_secondPartition = g_disk;
    g_secondPartitionPresent = true;
    put32(g_disk.data() + kSectorSize + 39, 0x11111111);
    g_disk[462 + 4] = 0x06;
    put32(g_disk.data() + 462 + 8, 8192);
    put32(g_disk.data() + 462 + 12, 4200);
    REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
    kstd::vector<uint8_t> contents;
    REQUIRE_FALSE(kernel::initial::minifat::ReadFile("mixed.txt", contents));
    REQUIRE(contents.size() == 4);
  }
  SECTION("a GPT partition") {
    prepare_image();
    g_gptPresent = true;
    g_disk[446 + 4] = 0xee;
    std::memcpy(g_gptHeader.data(), "EFI PART", 8);
    put64(g_gptHeader.data() + 72, 2);
    put32(g_gptHeader.data() + 80, 4);
    put32(g_gptHeader.data() + 84, 128);
    g_gptEntries[0] = 1;
    put64(g_gptEntries.data() + 32, kPartitionStart);
    put64(g_gptEntries.data() + 40, kPartitionStart + 4199);
    REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
    kstd::vector<uint8_t> contents;
    REQUIRE_FALSE(kernel::initial::minifat::ReadFile("mixed.txt", contents));
    REQUIRE(contents.size() == 4);
  }
  SECTION("missing and duplicate IDs fail closed") {
    prepare_image();
    REQUIRE(kernel::initial::minifat::SelectVolume(0x12345678) == kernel::KernelError::NotFound);
    g_disk2 = g_disk;
    g_diskCount = 2;
    REQUIRE(kernel::initial::minifat::SelectVolume(kVolumeId) == kernel::KernelError::AlreadyExists);
    kstd::vector<uint8_t> contents;
    REQUIRE(kernel::initial::minifat::ReadFile("mixed.txt", contents) == kernel::KernelError::DeviceNotReady);
  }
  SECTION("a disk read error is not ignored") {
    prepare_image();
    g_diskCount = 2;
    g_failSecondDisk = true;
    REQUIRE(kernel::initial::minifat::SelectVolume(kVolumeId) == kernel::KernelError::IoError);
  }
  SECTION("a matching FAT32 volume still makes the ID ambiguous") {
    prepare_image();
    g_disk2 = g_disk;
    g_diskCount = 2;
    auto *bpb = g_disk2.data() + kSectorSize;
    put16(bpb + 17, 0);
    put16(bpb + 19, 0);
    put16(bpb + 22, 0);
    put32(bpb + 32, 70000);
    put32(bpb + 36, 600);
    put32(bpb + 44, 2);
    bpb[66] = 0x29;
    put32(bpb + 67, kVolumeId);
    REQUIRE(kernel::initial::minifat::SelectVolume(kVolumeId) == kernel::KernelError::AlreadyExists);
  }
  SECTION("an extended partition is not silently skipped") {
    prepare_image();
    g_disk[462 + 4] = 0x0f;
    REQUIRE(kernel::initial::minifat::SelectVolume(kVolumeId) == kernel::KernelError::Unsupported);
  }
  SECTION("an oversized GPT table is not silently truncated") {
    prepare_image();
    g_disk[446 + 4] = 0xee;
    std::memcpy(g_gptHeader.data(), "EFI PART", 8);
    put64(g_gptHeader.data() + 72, 2);
    put32(g_gptHeader.data() + 80, 129);
    put32(g_gptHeader.data() + 84, 128);
    REQUIRE(kernel::initial::minifat::SelectVolume(kVolumeId) == kernel::KernelError::Unsupported);
  }
}

TEST_CASE("Early FAT12 follows packed entries across a sector boundary", "[fat][mini-fat16]") {
  prepare_image(1000);
  set_entry(g_disk.data() + 19 * kSectorSize, "SYSTEM", "", 0x10, 341, 0);
  set_entry(g_disk.data() + 19 * kSectorSize + 32, "DATA", "BIN", 0x20, 340, 700);
  auto *fat = g_disk.data() + 2 * kSectorSize;
  fat[510] = 0x55;
  fat[511] = 0x61;
  fat[512] = 0x15;
  fat[513] = 0xf8;
  fat[514] = 0x0f;
  partition_sector(19 + 338).fill(0xa5);
  partition_sector(19 + 339).fill(0xe5);
  auto &second = partition_sector(19 + 340);
  set_entry(second.data(), "MACHI", "", 0x20, 343, 4);
  auto &data = partition_sector(19 + 341);
  std::memcpy(data.data(), "data", 4);
  REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
  kstd::vector<uint8_t> contents;
  REQUIRE_FALSE(kernel::initial::minifat::ReadFile("SYSTEM/MACHI", contents));
  REQUIRE(contents.size() == 4);
  REQUIRE(std::memcmp(contents.data(), "data", 4) == 0);
  REQUIRE_FALSE(kernel::initial::minifat::ReadFile("DATA.BIN", contents));
  REQUIRE(contents.size() == 700);
  REQUIRE(contents[511] == 0xa5);
  REQUIRE(contents[512] == 0xe5);
}

TEST_CASE("Early FAT32 reads root and file chains with 28-bit cluster numbers", "[fat][mini-fat16]") {
  bool activeSecondFat = false;
  SECTION("mirrored FAT") {}
  SECTION("selected second FAT") { activeSecondFat = true; }
  prepare_fat32(activeSecondFat);
  REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
  kstd::vector<uint8_t> contents;
  REQUIRE_FALSE(kernel::initial::minifat::ReadFile("SYSTEM/MACHI", contents));
  REQUIRE(contents.size() == 700);
  REQUIRE(contents[0] == 0xa5);
  REQUIRE(contents[511] == 0xa5);
  REQUIRE(contents[512] == 0x5a);
  REQUIRE(contents[699] == 0x5a);
}

TEST_CASE("Early FAT32 rejects invalid active FAT and cluster links", "[fat][mini-fat16]") {
  SECTION("active FAT index exceeds the copy count") {
    prepare_fat32(false);
    put16(g_disk.data() + kSectorSize + 40, 0x81);
    REQUIRE(kernel::initial::minifat::SelectVolume(kVolumeId) == kernel::KernelError::Unsupported);
  }
  SECTION("bad cluster in a file chain") {
    prepare_fat32(false);
    auto &fat = partition_sector(1 + 512);
    put32(fat.data() + 5 * 4, 0x0ffffff7);
    REQUIRE_FALSE(kernel::initial::minifat::SelectVolume(kVolumeId));
    kstd::vector<uint8_t> contents;
    REQUIRE(kernel::initial::minifat::ReadFile("SYSTEM/MACHI", contents) == kernel::KernelError::OutOfRange);
    REQUIRE(contents.empty());
  }
}
