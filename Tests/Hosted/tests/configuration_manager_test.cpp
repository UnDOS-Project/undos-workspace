#include <catch2/catch_test_macros.hpp>

#include <kernel/vfs.hpp>

#include <kernel/configuration_manager.hpp>
#include <kernel/kobject/KConfigurationRoot.hpp>
#include <kernel/io.hpp>
#include <kernel/object_manager.hpp>

#include "configuration_manager_io.hpp"
#include <kernel/pnp/configuration_manager.hpp>

#include "ob_test_support.hpp"
#include "stdkrn.hpp"

#include "fake_disk.hpp"
#include "fake_disk_file_backend.hpp"

#include <static_string.hpp>
#include <strfmt.hpp>
#include <cstdio>
#include <atomic>
#include <thread>
#include <vector>

TEST_CASE("CM invalid handles are errors, not enumeration exhaustion", "[cm][kernel-error]") {
  auto key = KE_CM_EnumKey(nullptr, 0);
  REQUIRE_FALSE(key);
  REQUIRE(key.error() == kernel::KernelError::InvalidHandle);
  auto value = KE_CM_EnumValue(nullptr, 0);
  REQUIRE_FALSE(value);
  REQUIRE(value.error() == kernel::KernelError::InvalidHandle);
  auto integer = KE_CM_GetKeyValueUInt32(nullptr);
  REQUIRE_FALSE(integer);
  REQUIRE(integer.error() == kernel::KernelError::InvalidHandle);
  REQUIRE(KE_CM_IncrementConfigRootReferenceCount(nullptr) == kernel::KernelError::InvalidHandle);
  REQUIRE(KE_CM_DecrementConfigRootReferenceCount(nullptr) == kernel::KernelError::InvalidHandle);
}

// These tests exercise kernel::configuration_manager, in particular:
//  - Registering new hives (KE_CM_RegisterHive) and rejecting duplicates.
//  - KE_CM_OpenRoot requiring an already-valid, already-formatted backing
//    file (built here through FormatEmptyHiveFile(), which goes through the
//    same configuration_manager_io::FormatEmptyConfigurationFile() used by
//    real tooling - it never fails silently by formatting on the fly).
//  - The KConfigurationRoot::configptr_references bookkeeping that retains a
//    permanent hive reference after external key handles are closed.
//  - KE_CM_OpenKey correctly reporting a miss on a hive with no keys yet.

namespace {

size_t g_testFsReadCalls = 0;
struct ConfigurationReadFault {
  bool enabled{false};
  uint64_t offset{0};
  size_t requestSize{0};
  size_t reportedBytes{0};
  bool failWithError{false};
};
ConfigurationReadFault g_configurationReadFault;

kstd::static_string<128> MakeTempImagePath(const char *name) {
  kstd::static_string<128> path;
  kstd::format(path, "undos_cm_test_{}.img", name);
  return path;
}

// A minimal test filesystem driver, identical in spirit to the one in
// vfs_test.cpp: Lookup always "succeeds" (there is no real notion of
// missing files), and Create/Read/WriteHandle delegate straight to
// KE_IO_ReadDevice/KE_IO_WriteDevice on the mounted fake disk volume.
kstd::error_code TestFs_MountVolume(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, const kstd::string_view &) {
  return kernel::KernelError::Success;
}

kstd::error_code TestFs_GetRootNode(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, kernel::KVFSNode &out) {
  out.type = kernel::VFSNodeType::Directory;
  out.size = 0;
  return kernel::KernelError::Success;
}

kstd::error_code TestFs_Lookup(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, const kernel::KVFSNode &, kstd::string_view name, kernel::KVFSNode &out) {
  out.type = name == "System" || name == "Config" ? kernel::VFSNodeType::Directory : kernel::VFSNodeType::File;
  out.size = 0;
  return kernel::KernelError::Success;
}

kstd::error_code TestFs_CreateHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, kernel::KVFSNode &, kernel::KIOObject::OpenMode) {
  return kernel::KernelError::Success;
}

kstd::expected<uint64_t, kstd::error_code> TestFs_ReadHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount, const kernel::KVFSNode &, uint64_t offset, const kstd::span<uint8_t> &buffer) {
  ++g_testFsReadCalls;
  if (g_configurationReadFault.enabled && offset == g_configurationReadFault.offset &&
      buffer.size() == g_configurationReadFault.requestSize &&
      g_configurationReadFault.failWithError)
    return kstd::unexpected(kernel::KernelError::DeviceError);
  size_t transferred = 0;
  const auto status = KE_IO_ReadDevice(mount->volume, offset, buffer, transferred);
  if (status) return kstd::unexpected(status);
  if (g_configurationReadFault.enabled && offset == g_configurationReadFault.offset &&
      buffer.size() == g_configurationReadFault.requestSize &&
      g_configurationReadFault.reportedBytes < transferred)
    transferred = g_configurationReadFault.reportedBytes;
  return transferred;
}

kstd::expected<uint64_t, kstd::error_code> TestFs_WriteHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount, const kernel::KVFSNode &, uint64_t offset, const kstd::span<const uint8_t> &buffer) {
  size_t transferred = 0;
  const auto status = KE_IO_WriteDevice(mount->volume, offset, buffer, transferred);
  if (status) return kstd::unexpected(status);
  return transferred;
}

// Bundles a fresh filesystem driver + fake disk volume mounted at "/", so
// KE_VFS_OpenFile("/whatever", ...).value_or(nullptr) resolves against a private, isolated
// backing store for each test case.
struct TestFsFixture {
  explicit TestFsFixture(const char *imageName, size_t imageSize = 32768, const char *mountAt = "/")
      : imagePath(MakeTempImagePath(imageName)),
        backing(kstd::string_view(imagePath)),
        mountPath(mountAt) {
    kstd::format(fsName, "CMTestFs_{}", imageName);

    REQUIRE_FALSE(backing.Resize(imageSize));

    driver = kernel::CreateKObject<kernel::KDriverObject>("CMTestFsDriver").value_or(nullptr);
    driver->ReadAsync = diskfake::ReadAsync;
    driver->WriteAsync = diskfake::WriteAsync;

    kstd::static_string<64> volumeName;
    kstd::format(volumeName, "CMTestFsVolume_{}", imageName);
    volume = KE_IO_CreateDeviceWithContext<diskfake::FakeDiskContext>(driver, volumeName, kernel::device_type::Disk).value_or(nullptr);
    KE_IO_GetDeviceContext<diskfake::FakeDiskContext>(volume)->backing = &backing;

    filesystem = KE_VFS_RegisterFilesystemDriver(driver, fsName).value_or(nullptr);
    if (filesystem) {
      filesystem->MountVolume = TestFs_MountVolume;
      filesystem->GetRootNode = TestFs_GetRootNode;
      filesystem->Lookup = TestFs_Lookup;
      filesystem->CreateHandle = TestFs_CreateHandle;
      filesystem->ReadHandle = TestFs_ReadHandle;
      filesystem->WriteHandle = TestFs_WriteHandle;
    }

    mounted = filesystem && !KE_VFS_Mount(volume, fsName, mountPath, "");
  }

  ~TestFsFixture() {
    if (mounted) {
      if (const auto mount = KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(KE_OB_GetVFSDirectory(), mountPath)) {
        while (mount->openFiles) {
          kernel::KObjectPtr<kernel::KIOObject> file(mount->openFiles);
          if (KE_VFS_CloseFile(file)) break;
        }
        KE_OB_RemoveObject(KE_OB_GetVFSDirectory(), mount);
      }
    }
    std::remove(imagePath.data());
  }

  bool mounted = false;
  kstd::static_string<64> fsName = "CMTestFs";
  kstd::static_string<128> imagePath;
  diskfake::FileBackingStore backing;
  const char *mountPath = "/";
  kernel::KObjectPtr<kernel::KDriverObject> driver;
  kernel::KDevicePtr<kernel::KDevice> volume;
  kernel::KObjectPtr<kernel::KFilesystemObject> filesystem;
};

// Writes a minimal-but-valid, empty hive (HEADER + a single empty INDEX
// BLOCK/NAME BLOCK pair, no entries) into `hive`'s backing file via
// configuration_manager_io::FormatEmptyConfigurationFile() - the same
// raw-I/O helper real tooling would use. KE_CM_OpenRoot().value_or(nullptr) no longer formats
// a hive's file itself (see EnsureRootIsOpened() in
// configuration_manager.cpp): the file must already exist and be valid, so
// every test that opens a freshly registered hive must build one first.
bool FormatEmptyHiveFile(const kernel::KObjectPtr<kernel::KConfigurationRoot> &hive) {
  if (!hive) return false;

  auto file = KE_VFS_OpenFile(hive->filePath, kernel::KIOObject::OpenMode::ReadWrite).value_or(nullptr);
  if (!file) return false;

  const bool formatted = !kernel::configuration_manager_io::FormatEmptyConfigurationFile(file);
  KE_VFS_CloseFile(kstd::move(file));
  return formatted;
}

// Byte sizes of the current on-disk layout: rather than duplicating them
// here, pull them straight from configuration_manager_io.hpp - the same
// definitions configuration_manager.cpp itself builds against.
using kernel::configuration_manager_io::ENTRIES_PER_INDEX_BLOCK;
constexpr uint32_t HEADER_BYTES = sizeof(kernel::configuration_manager_io::ConfigurationFileHeader);
constexpr uint32_t INDEX_BLOCK_BYTES = sizeof(kernel::configuration_manager_io::ConfigurationIndexBlock);
constexpr uint64_t BLOCK_PAIR_BYTES = kernel::configuration_manager_io::BLOCK_PAIR_BYTES;
// Offset, within an INDEX BLOCK, of its `entries` array (right after the
// 4-byte next-block offset and 4-byte reserved field).
constexpr uint32_t INDEX_BLOCK_ENTRIES_OFFSET = offsetof(kernel::configuration_manager_io::ConfigurationIndexBlock, entries);

// Writes a HEADER + a single fully-reserved INDEX BLOCK/NAME BLOCK pair
// (populated only at index slot 0) + the payload bytes, mirroring
// configuration_manager.cpp's private on-disk layout, and mirrors the same
// entry into `hive->roots` in memory. Used to seed a value for the hive
// root itself (keyHash 0) so KE_CM_GetKeyValue*/KE_CM_SetKeyValue* can be
// exercised without needing KE_CM_CreateKey.
void SeedRootValueEntry(const kernel::KObjectPtr<kernel::KConfigurationRoot> &hive,
                        kernel::ConfigurationValueType valueType,
                        const kstd::span<const uint8_t> &data) {
  constexpr uint32_t indexBlockOffset = HEADER_BYTES;// right after the header
  constexpr uint32_t indexEntryOffset = indexBlockOffset + INDEX_BLOCK_ENTRIES_OFFSET;// slot 0
  constexpr uint32_t dataOffset = indexBlockOffset + BLOCK_PAIR_BYTES;
  const auto length = static_cast<uint32_t>(data.size());

  uint8_t header[HEADER_BYTES] = {};
  header[0] = 'C';
  header[1] = 'F';
  header[2] = 'G';
  header[3] = '1';
  header[4] = 1;// version (LE)
  header[6] = 1;// indexEntryCount (LE)
  header[16] = static_cast<uint8_t>(indexBlockOffset & 0xFF);// offsetToFirstIndexBlock (LE)
  header[20] = static_cast<uint8_t>((indexBlockOffset + INDEX_BLOCK_BYTES) & 0xFF);// offsetToFirstNameBlock (LE)
  header[24] = static_cast<uint8_t>(dataOffset & 0xFF);// offsetToDataRegion (LE)
  header[25] = static_cast<uint8_t>((dataOffset >> 8) & 0xFF);
  KE_VFS_SeekFile(hive->file, 0).value();
  KE_VFS_WriteFile(hive->file, kstd::span<const uint8_t>(header, sizeof(header))).value();

  // Zero out the whole reserved INDEX BLOCK + NAME BLOCK pair first (all
  // entries empty, next-block offsets of 0, i.e. no further blocks), then
  // overwrite index slot 0 with our single populated entry.
  const uint8_t zeroPair[BLOCK_PAIR_BYTES] = {};
  KE_VFS_SeekFile(hive->file, indexBlockOffset).value();
  KE_VFS_WriteFile(hive->file, kstd::span<const uint8_t>(zeroPair, sizeof(zeroPair))).value();

  // Layout: keyHash(8) + parentHash(8) + nameEntryIndex(2) + valueType(1) +
  // reserved0(1) + offset(4) + length(4) + reserved1(4) = 32 bytes, matching
  // ConfigurationIndexEntry in configuration_manager.cpp. keyHash=0 (the
  // hive root itself), parentHash=0, nameEntryIndex=0.
  uint8_t entry[32] = {};
  entry[18] = static_cast<uint8_t>(valueType);
  entry[20] = static_cast<uint8_t>(dataOffset & 0xFF);
  entry[21] = static_cast<uint8_t>((dataOffset >> 8) & 0xFF);
  entry[22] = static_cast<uint8_t>((dataOffset >> 16) & 0xFF);
  entry[23] = static_cast<uint8_t>((dataOffset >> 24) & 0xFF);
  entry[24] = static_cast<uint8_t>(length & 0xFF);
  entry[25] = static_cast<uint8_t>((length >> 8) & 0xFF);
  entry[26] = static_cast<uint8_t>((length >> 16) & 0xFF);
  entry[27] = static_cast<uint8_t>((length >> 24) & 0xFF);
  KE_VFS_SeekFile(hive->file, indexEntryOffset).value();
  KE_VFS_WriteFile(hive->file, kstd::span<const uint8_t>(entry, sizeof(entry))).value();

  KE_VFS_SeekFile(hive->file, dataOffset).value();
  KE_VFS_WriteFile(hive->file, data).value();

  hive->roots.clear();
  hive->roots.push_back(kernel::KConfigurationRoot::Root{
      .keyHash = 0,
      .valueType = valueType,
      .offset = dataOffset,
      .length = length,
      .indexEntryOffset = indexEntryOffset,
      .indexBlockOffset = indexBlockOffset});
  hive->numRoots = 1;
}

}// namespace

TEST_CASE("KE_CM_RegisterHive registers a new hive under the Hive directory", "[cm]") {
  EnsureObjectManagerInitialized();

  const auto hive = KE_CM_RegisterHive("ConfigTest_Basic", "/ConfigTest_Basic.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(KE_OB_FindDirectChildOfType<kernel::KConfigurationRoot>(KE_OB_GetConfigDirectory(), "ConfigTest_Basic").get() == hive.get());
  REQUIRE(kstd::string_view(hive->filePath) == "/ConfigTest_Basic.reg");
  REQUIRE(hive->configptr_references == 1);
  REQUIRE(hive->file == nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_RegisterHive rejects a duplicate hive name", "[cm]") {
  EnsureObjectManagerInitialized();

  const auto hive = KE_CM_RegisterHive("ConfigTest_Dup", "/ConfigTest_Dup.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);

  const auto duplicate = KE_CM_RegisterHive("ConfigTest_Dup", "/AnotherPath.reg").value_or(nullptr);
  REQUIRE(duplicate == nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("Configuration index failures leave caller outputs unchanged", "[cm][io]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("index_read_failures");
  REQUIRE(fixture.mounted);
  const auto hive = KE_CM_RegisterHive("ConfigTest_IndexFailures", "/index-failures.reg").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  auto file = KE_VFS_OpenFile(hive->filePath, kernel::KIOObject::OpenMode::Read).value_or(nullptr);
  REQUIRE(file);

  const auto checkFailure = [&](bool failWithError) {
    kstd::list<kernel::KConfigurationRoot::Root> roots;
    roots.emplace_back(kernel::KConfigurationRoot::Root{.keyHash = 0xfeed});
    size_t count = 71;
    const auto status = kernel::configuration_manager_io::LoadConfigurationIndex(file, roots, count);
    REQUIRE(status == (failWithError ? kernel::KernelError::DeviceError
                                     : kernel::KernelError::UnexpectedEndOfFile));
    REQUIRE(g_testFsReadCalls >= 2);
    REQUIRE(count == 71);
    REQUIRE(roots.size() == 1);
    REQUIRE(roots.front().keyHash == 0xfeed);
    g_configurationReadFault = {};
  };

  for (const uint64_t blockOffset : {static_cast<uint64_t>(HEADER_BYTES),
                                     static_cast<uint64_t>(HEADER_BYTES + INDEX_BLOCK_BYTES)}) {
    const size_t requestSize = blockOffset == HEADER_BYTES
        ? INDEX_BLOCK_BYTES : BLOCK_PAIR_BYTES - INDEX_BLOCK_BYTES;
    g_configurationReadFault = {.enabled = true, .offset = blockOffset,
        .requestSize = requestSize, .reportedBytes = 1};
    checkFailure(false);
    g_configurationReadFault = {.enabled = true, .offset = blockOffset,
        .requestSize = requestSize, .failWithError = true};
    checkFailure(true);
  }
  REQUIRE_FALSE(KE_VFS_CloseFile(file));
  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_OpenRoot opens a hive whose backing file was already formatted empty", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("open_root_new");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_NewHive", "/newhive.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  g_testFsReadCalls = 0;
  const auto key = KE_CM_OpenRoot("ConfigTest_NewHive").value_or(nullptr);
  REQUIRE(key != nullptr);
  REQUIRE(hive->file != nullptr);
  REQUIRE(hive->numRoots == 0);
  REQUIRE(hive->configptr_references == 2);
  REQUIRE(g_testFsReadCalls == 3);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_OpenRoot fails instead of formatting a hive whose backing file isn't valid yet", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("open_root_unformatted");
  REQUIRE(fixture.mounted);

  // Deliberately skip FormatEmptyHiveFile(): the backing file exists (the
  // fake filesystem's Lookup()/CreateHandle() always "succeed"), but it has
  // never been given a valid header. KE_CM_OpenRoot().value_or(nullptr) must not paper over
  // this by formatting it on the fly - the file must already be a valid
  // hive (see EnsureRootIsOpened() in configuration_manager.cpp).
  const auto hive = KE_CM_RegisterHive("ConfigTest_Unformatted", "/unformatted.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);

  REQUIRE(KE_CM_OpenRoot("ConfigTest_Unformatted").value_or(nullptr) == nullptr);
  REQUIRE(hive->file == nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_OpenRoot returns nullptr for an unregistered hive", "[cm]") {
  EnsureObjectManagerInitialized();

  REQUIRE(KE_CM_OpenRoot("ConfigTest_DoesNotExist").value_or(nullptr) == nullptr);
}

TEST_CASE("KConfigurationRoot reference counting keeps the hive open while handles are alive", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("refcount");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_RefCount", "/refcount.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  {
    const auto key1 = KE_CM_OpenRoot("ConfigTest_RefCount").value_or(nullptr);
    REQUIRE(key1 != nullptr);
    REQUIRE(hive->configptr_references == 2);
    REQUIRE(hive->file != nullptr);

    {
      const auto key2 = KE_CM_OpenRoot("ConfigTest_RefCount").value_or(nullptr);
      REQUIRE(key2 != nullptr);
      REQUIRE(hive->configptr_references == 3);
    }

    // key2 went out of scope: only key1's reference remains, file stays open.
    REQUIRE(hive->configptr_references == 2);
    REQUIRE(hive->file != nullptr);
  }

  // Key handles have released their references; the permanent hive reference
  // keeps the loaded index resident until an explicit root-volume switch.
  REQUIRE(hive->configptr_references == 1);
  REQUIRE(hive->file != nullptr);
  REQUIRE(hive->indexLoaded);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("Configuration root reference increments and decrements serialize concurrent callers", "[cm][concurrency]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("concurrent_references");
  REQUIRE(fixture.mounted);
  const auto hive = KE_CM_RegisterHive("ConfigTest_ConcurrentReferences", "/concurrent.reg").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  auto root = KE_CM_OpenRoot("ConfigTest_ConcurrentReferences").value_or(nullptr);
  REQUIRE(root);
  REQUIRE(hive->configptr_references == 2);

  std::atomic<bool> failed{false};
  std::vector<std::thread> workers;
  for (size_t worker = 0; worker < 4; ++worker) {
    workers.emplace_back([&] {
      for (size_t i = 0; i < 250; ++i) {
        if (KE_CM_IncrementConfigRootReferenceCount(root.get())) {
          failed.store(true, std::memory_order_relaxed);
          return;
        }
        if (KE_CM_DecrementConfigRootReferenceCount(root.get())) {
          failed.store(true, std::memory_order_relaxed);
          return;
        }
      }
    });
  }
  for (auto &worker: workers) worker.join();
  REQUIRE_FALSE(failed.load(std::memory_order_relaxed));
  REQUIRE(hive->configptr_references == 2);
  root = nullptr;
  REQUIRE(hive->configptr_references == 1);
  REQUIRE(hive->indexLoaded);
  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("LocalMachine retains its index for the same volume and reloads after a volume switch", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture early("cm_switch_early");
  REQUIRE(early.mounted);

  const auto hive = KE_CM_RegisterHive("LocalMachine", "/System/Config/MACHI").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  {
    const auto key = KE_CM_OpenRoot("LocalMachine").value_or(nullptr);
    REQUIRE(key);
    REQUIRE(hive->loadedVolume == early.volume->id);
    REQUIRE(kernel::configuration_manager::PrepareRootVolumeSwitch() == kernel::KernelError::ResourceConflict);
  }

  REQUIRE(hive->configptr_references == 1);
  REQUIRE_FALSE(kernel::configuration_manager::PrepareRootVolumeSwitch());
  g_testFsReadCalls = 0;
  REQUIRE_FALSE(kernel::configuration_manager::PromoteBootHive(early.volume));
  REQUIRE(g_testFsReadCalls == 0);
  REQUIRE(hive->indexLoaded);

  REQUIRE_FALSE(kernel::configuration_manager::PrepareRootVolumeSwitch());
  REQUIRE_FALSE(KE_VFS_Unmount("/"));
  early.mounted = false;

  TestFsFixture selected("cm_switch_selected");
  REQUIRE(selected.mounted);
  REQUIRE(FormatEmptyHiveFile(hive));
  g_testFsReadCalls = 0;
  REQUIRE_FALSE(kernel::configuration_manager::PromoteBootHive(selected.volume));
  REQUIRE(g_testFsReadCalls == 3);
  REQUIRE(hive->loadedVolume == selected.volume->id);
  REQUIRE(hive->indexLoaded);
  REQUIRE(hive->configptr_references == 1);

  REQUIRE_FALSE(KE_VFS_CloseFile(hive->file));
  hive->file = nullptr;
  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("Failed hive reload clears stale entries and leaves the hive unavailable", "[cm][volume-switch]") {
  EnsureObjectManagerInitialized();
  TestFsFixture early("cm_failed_switch_early");
  REQUIRE(early.mounted);
  const auto hive = KE_CM_RegisterHive("LocalMachine", "/System/Config/MACHI").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  REQUIRE(KE_CM_OpenRoot("LocalMachine"));
  const uint8_t staleValue = 0x5a;
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::Boolean,
                     kstd::span<const uint8_t>(&staleValue, 1));
  REQUIRE(hive->roots.size() == 1);

  REQUIRE_FALSE(kernel::configuration_manager::PrepareRootVolumeSwitch());
  REQUIRE_FALSE(KE_VFS_Unmount("/"));
  early.mounted = false;
  TestFsFixture selected("cm_failed_switch_selected");
  REQUIRE(selected.mounted);
  auto corrupt = KE_VFS_OpenFile(hive->filePath, kernel::KIOObject::OpenMode::ReadWrite).value_or(nullptr);
  REQUIRE(corrupt);
  const uint8_t badHeader[4] = {'N', 'O', 'P', 'E'};
  REQUIRE(KE_VFS_SeekFile(corrupt, 0));
  REQUIRE(KE_VFS_WriteFile(corrupt, kstd::span<const uint8_t>(badHeader, sizeof(badHeader))));
  REQUIRE_FALSE(KE_VFS_CloseFile(corrupt));

  REQUIRE(kernel::configuration_manager::PromoteBootHive(selected.volume) == kernel::KernelError::InvalidFormat);
  REQUIRE_FALSE(hive->indexLoaded);
  REQUIRE(hive->file == nullptr);
  REQUIRE(hive->roots.empty());
  REQUIRE(hive->numRoots == 0);
  REQUIRE(KE_CM_OpenRoot("LocalMachine").error() == kernel::KernelError::InvalidFormat);
  REQUIRE_FALSE(hive->indexLoaded);
  REQUIRE(hive->roots.empty());

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_OpenKey misses on a freshly formatted, empty hive (fully qualified path)", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("open_key_miss_fq");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_OpenKeyMissFq", "/openkeymissfq.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  REQUIRE(KE_CM_OpenKey(nullptr, "ConfigTest_OpenKeyMissFq/SomeKey").value_or(nullptr) == nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_OpenKey misses on a freshly formatted, empty hive (relative path via parent key)", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("open_key_miss_rel");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_OpenKeyMissRel", "/openkeymissrel.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_OpenKeyMissRel").value_or(nullptr);
  REQUIRE(root != nullptr);
  REQUIRE(KE_CM_OpenKey(root, "SomeKey").value_or(nullptr) == nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_OpenKey rejects a fully qualified path with no root segment", "[cm]") {
  EnsureObjectManagerInitialized();

  REQUIRE(KE_CM_OpenKey(nullptr, "NoSlashInThisName").value_or(nullptr) == nullptr);
}

TEST_CASE("KE_CM_GetKeyValueBool reads back a previously stored bool", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_bool");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueBool", "/getvaluebool.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueBool").value_or(nullptr);
  REQUIRE(root != nullptr);

  const uint8_t raw[1] = {1};
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::Boolean, kstd::span<const uint8_t>(raw, 1));

  bool value = false;
  { auto result = KE_CM_GetKeyValueBool(root); REQUIRE(result); value = *result; };
  REQUIRE(value == true);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetKeyValueUInt32 reads back a previously stored value", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_u32");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueU32", "/getvalueu32.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueU32").value_or(nullptr);
  REQUIRE(root != nullptr);

  const uint32_t expected = 0xDEADBEEF;
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::UInt32,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&expected), sizeof(expected)));

  uint32_t value = 0;
  { auto result = KE_CM_GetKeyValueUInt32(root); REQUIRE(result); value = *result; };
  REQUIRE(value == expected);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetKeyValueUInt64 reads back a previously stored value", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_u64");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueU64", "/getvalueu64.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueU64").value_or(nullptr);
  REQUIRE(root != nullptr);

  const uint64_t expected = 0x1122334455667788ull;
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::UInt64,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&expected), sizeof(expected)));

  uint64_t value = 0;
  { auto result = KE_CM_GetKeyValueUInt64(root); REQUIRE(result); value = *result; };
  REQUIRE(value == expected);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetKeyValueSInt32 reads back a previously stored value", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_s32");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueS32", "/getvalues32.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueS32").value_or(nullptr);
  REQUIRE(root != nullptr);

  const int32_t expected = -12345;
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::SInt32,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&expected), sizeof(expected)));

  int32_t value = 0;
  { auto result = KE_CM_GetKeyValueSInt32(root); REQUIRE(result); value = *result; };
  REQUIRE(value == expected);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetKeyValueSInt64 reads back a previously stored value", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_s64");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueS64", "/getvalues64.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueS64").value_or(nullptr);
  REQUIRE(root != nullptr);

  const int64_t expected = -123456789012345;
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::SInt64,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&expected), sizeof(expected)));

  int64_t value = 0;
  { auto result = KE_CM_GetKeyValueSInt64(root); REQUIRE(result); value = *result; };
  REQUIRE(value == expected);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetKeyValueString reads back a previously stored value", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_str");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueStr", "/getvaluestr.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueStr").value_or(nullptr);
  REQUIRE(root != nullptr);

  const kstd::string_view expected = "Hello";
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::String,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(expected.data()), expected.size()));

  kstd::string value;
  value.resize(KE_CM_GetKeyValueStringSize(root).value());
  REQUIRE(KE_CM_GetKeyValueString(root, kstd::span(value.data(), value.size())));
  REQUIRE(value == expected);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetKeyValue* fails on a type mismatch", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_mismatch");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueMismatch", "/getvaluemismatch.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueMismatch").value_or(nullptr);
  REQUIRE(root != nullptr);

  const uint32_t stored = 42;
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::UInt32,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&stored), sizeof(stored)));

  REQUIRE_FALSE(KE_CM_GetKeyValueUInt64(root));

  REQUIRE_FALSE(KE_CM_GetKeyValueBool(root));

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetKeyValue* fails when the key has no stored value", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("get_value_miss");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_GetValueMiss", "/getvaluemiss.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_GetValueMiss").value_or(nullptr);
  REQUIRE(root != nullptr);

  REQUIRE_FALSE(KE_CM_GetKeyValueUInt32(root));

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_SetKeyValue* overwrites an existing same-size value in place", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("set_value_inplace");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_SetValueInPlace", "/setvalueinplace.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_SetValueInPlace").value_or(nullptr);
  REQUIRE(root != nullptr);

  const uint32_t initial = 1;
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::UInt32,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(&initial), sizeof(initial)));

  REQUIRE_FALSE(KE_CM_SetKeyValueUInt32(root, 99u));
  REQUIRE(hive->roots.front().offset == HEADER_BYTES + BLOCK_PAIR_BYTES);// no relocation: same size

  uint32_t readBack = 0;
  { auto result = KE_CM_GetKeyValueUInt32(root); REQUIRE(result); readBack = *result; };
  REQUIRE(readBack == 99u);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_SetKeyValueString relocates the value when it grows", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("set_value_relocate");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_SetValueRelocate", "/setvaluerelocate.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_SetValueRelocate").value_or(nullptr);
  REQUIRE(root != nullptr);

  const kstd::string_view shortValue = "Hi!";
  SeedRootValueEntry(hive, kernel::ConfigurationValueType::String,
                      kstd::span<const uint8_t>(reinterpret_cast<const uint8_t *>(shortValue.data()), shortValue.size()));
  REQUIRE(hive->roots.front().offset == HEADER_BYTES + BLOCK_PAIR_BYTES);

  const kstd::string_view longerValue = "This is a much longer string than before";
  REQUIRE_FALSE(KE_CM_SetKeyValueString(root, longerValue));
  REQUIRE(hive->roots.front().offset != HEADER_BYTES + BLOCK_PAIR_BYTES);// relocated to the end of the data region
  REQUIRE(hive->roots.front().length == longerValue.size());

  kstd::string readBack;
  readBack.resize(KE_CM_GetKeyValueStringSize(root).value());
  REQUIRE(KE_CM_GetKeyValueString(root, kstd::span(readBack.data(), readBack.size())));
  REQUIRE(readBack == longerValue);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_SetKeyValue* fails when the key has no existing entry", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("set_value_miss");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_SetValueMiss", "/setvaluemiss.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_SetValueMiss").value_or(nullptr);
  REQUIRE(root != nullptr);

  REQUIRE(KE_CM_SetKeyValueUInt32(root, 1u));

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_CreateKey adds a new folder-like entry to the index", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("create_key_basic");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_CreateKeyBasic", "/createkeybasic.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_CreateKeyBasic").value_or(nullptr);
  REQUIRE(root != nullptr);
  REQUIRE(hive->numRoots == 0);

  const auto created = KE_CM_CreateKey(root, "NewKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(created != nullptr);
  REQUIRE(hive->numRoots == 1);
  REQUIRE(hive->roots.front().valueType == kernel::ConfigurationValueType::Invalid);
  REQUIRE(hive->roots.front().offset == 0);
  REQUIRE(hive->roots.front().length == 0);

  // The new entry must also be findable through KE_CM_OpenKey().value_or(nullptr).
  const auto reopened = KE_CM_OpenKey(root, "NewKey").value_or(nullptr);
  REQUIRE(reopened != nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_CreateKey returns a handle to an existing entry instead of duplicating it", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("create_key_existing");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_CreateKeyExisting", "/createkeyexisting.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_CreateKeyExisting").value_or(nullptr);
  REQUIRE(root != nullptr);

  REQUIRE(KE_CM_CreateKey(root, "SameKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
  REQUIRE(hive->numRoots == 1);

  const auto again = KE_CM_CreateKey(root, "SameKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(again != nullptr);
  REQUIRE(hive->numRoots == 1);// no duplicate entry was added

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_CreateKey with Exclusive access fails if the key already exists", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("create_key_exclusive");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_CreateKeyExclusive", "/createkeyexclusive.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_CreateKeyExclusive").value_or(nullptr);
  REQUIRE(root != nullptr);

  REQUIRE(KE_CM_CreateKey(root, "ExclusiveKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
  REQUIRE(hive->numRoots == 1);

  const auto duplicate = KE_CM_CreateKey(root, "ExclusiveKey",
                                         kernel::KConfigurationKeyAccess::ReadWrite | kernel::KConfigurationKeyAccess::Exclusive).value_or(nullptr);
  REQUIRE(duplicate == nullptr);
  REQUIRE(hive->numRoots == 1);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_CreateKey's entry can then be given a value with KE_CM_SetKeyValue*", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("create_key_set_value");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_CreateKeySetValue", "/createkeysetvalue.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_CreateKeySetValue").value_or(nullptr);
  REQUIRE(root != nullptr);

  const auto created = KE_CM_CreateKey(root, "ValueKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(created != nullptr);

  REQUIRE_FALSE(KE_CM_SetKeyValueUInt32(created, 12345u));

  uint32_t readBack = 0;
  { auto result = KE_CM_GetKeyValueUInt32(created); REQUIRE(result); readBack = *result; };
  REQUIRE(readBack == 12345u);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_CreateKey allocates a new index group once the current one is full", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("create_key_new_group");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_CreateKeyNewGroup", "/createkeynewgroup.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_CreateKeyNewGroup").value_or(nullptr);
  REQUIRE(root != nullptr);

  const uint32_t firstIndexBlockOffset = HEADER_BYTES;// right after the header
  kstd::static_string<32> name;
  for (uint32_t i = 0; i < ENTRIES_PER_INDEX_BLOCK; i++) {
    kstd::format(name, "Key{}", i);
    REQUIRE(KE_CM_CreateKey(root, kstd::string_view(name), kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
  }
  REQUIRE(hive->numRoots == ENTRIES_PER_INDEX_BLOCK);
  REQUIRE(hive->roots.back().indexBlockOffset == firstIndexBlockOffset);// first block is now completely full

  const auto extraKey = KE_CM_CreateKey(root, "OneMoreKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(extraKey != nullptr);
  REQUIRE(hive->numRoots == ENTRIES_PER_INDEX_BLOCK + 1);
  REQUIRE(hive->roots.back().indexBlockOffset != firstIndexBlockOffset);// landed in a brand-new, chained-in second block pair

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_DeleteKey removes an existing entry from the index", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("delete_key_basic");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_DeleteKeyBasic", "/deletekeybasic.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_DeleteKeyBasic").value_or(nullptr);
  REQUIRE(root != nullptr);

  REQUIRE(KE_CM_CreateKey(root, "DoomedKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
  REQUIRE(hive->numRoots == 1);

  REQUIRE_FALSE(KE_CM_DeleteKey(root, "DoomedKey"));
  REQUIRE(hive->numRoots == 0);

  // The entry must no longer be discoverable through KE_CM_OpenKey().value_or(nullptr).
  REQUIRE(KE_CM_OpenKey(root, "DoomedKey").value_or(nullptr) == nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_DeleteKey fails when the key doesn't exist", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("delete_key_missing");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_DeleteKeyMissing", "/deletekeymissing.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_DeleteKeyMissing").value_or(nullptr);
  REQUIRE(root != nullptr);

  REQUIRE(KE_CM_DeleteKey(root, "NoSuchKey"));
  REQUIRE(hive->numRoots == 0);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_DeleteKey persists the deletion across a hive reopen", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("delete_key_reopen");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_DeleteKeyReopen", "/deletekeyreopen.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  {
    const auto root = KE_CM_OpenRoot("ConfigTest_DeleteKeyReopen").value_or(nullptr);
    REQUIRE(root != nullptr);

    REQUIRE(KE_CM_CreateKey(root, "KeepMe", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
    REQUIRE(KE_CM_CreateKey(root, "DeleteMe", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
    REQUIRE(hive->numRoots == 2);

    REQUIRE_FALSE(KE_CM_DeleteKey(root, "DeleteMe"));
    REQUIRE(hive->numRoots == 1);
  }
  // The permanent hive reference keeps the loaded index resident between
  // external key handles.
  REQUIRE(hive->numRoots == 1);

  const auto reopenedRoot = KE_CM_OpenRoot("ConfigTest_DeleteKeyReopen").value_or(nullptr);
  REQUIRE(reopenedRoot != nullptr);
  REQUIRE(hive->numRoots == 1);
  REQUIRE(KE_CM_OpenKey(reopenedRoot, "KeepMe").value_or(nullptr) != nullptr);
  REQUIRE(KE_CM_OpenKey(reopenedRoot, "DeleteMe").value_or(nullptr) == nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_DeleteValue clears a key's value but keeps the key itself", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("delete_value_basic");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_DeleteValueBasic", "/deletevaluebasic.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_DeleteValueBasic").value_or(nullptr);
  REQUIRE(root != nullptr);

  const auto created = KE_CM_CreateKey(root, "ValueHolder", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(created != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueUInt32(created, 999u));

  uint32_t readBack = 0;
  { auto result = KE_CM_GetKeyValueUInt32(created); REQUIRE(result); readBack = *result; };
  REQUIRE(readBack == 999u);

  REQUIRE_FALSE(KE_CM_DeleteValue(root, "ValueHolder"));
  REQUIRE(hive->numRoots == 1);// the entry itself still exists
  REQUIRE(hive->roots.front().valueType == kernel::ConfigurationValueType::Invalid);

  // The value is gone, but the key can still be opened / re-created.
  REQUIRE_FALSE(KE_CM_GetKeyValueUInt32(created));
  REQUIRE(KE_CM_OpenKey(root, "ValueHolder").value_or(nullptr) != nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_DeleteValue fails when there is no value to delete", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("delete_value_missing");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_DeleteValueMissing", "/deletevaluemissing.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_DeleteValueMissing").value_or(nullptr);
  REQUIRE(root != nullptr);

  // A brand-new key created without a value is Invalid-typed: nothing to delete.
  REQUIRE(KE_CM_CreateKey(root, "EmptyKey", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
  REQUIRE(KE_CM_DeleteValue(root, "EmptyKey"));

  // A value name that doesn't correspond to any entry at all also fails.
  REQUIRE(KE_CM_DeleteValue(root, "NoSuchValue"));

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_EnumKey enumerates only the folder-like direct children of a key", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("enum_key_basic");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_EnumKeyBasic", "/enumkeybasic.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_EnumKeyBasic").value_or(nullptr);
  REQUIRE(root != nullptr);

  REQUIRE(KE_CM_CreateKey(root, "FolderA", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);
  REQUIRE(KE_CM_CreateKey(root, "FolderB", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);

  // A value-holding entry directly under root must not show up as a key.
  const auto valueEntry = KE_CM_CreateKey(root, "SomeValue", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(valueEntry != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueUInt32(valueEntry, 1u));

  kstd::string_view name0;
  { auto entry = KE_CM_EnumKey(root, 0); REQUIRE(entry); REQUIRE(entry->available); name0 = entry->name; };
  REQUIRE(name0 == "FolderA");

  kstd::string_view name1;
  { auto entry = KE_CM_EnumKey(root, 1); REQUIRE(entry); REQUIRE(entry->available); name1 = entry->name; };
  REQUIRE(name1 == "FolderB");

  // Only 2 folder-like keys exist directly under root.
  { auto entry = KE_CM_EnumKey(root, 2); REQUIRE(entry); REQUIRE_FALSE(entry->available); };

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_EnumKey only enumerates a key's own direct children", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("enum_key_nested");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_EnumKeyNested", "/enumkeynested.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_EnumKeyNested").value_or(nullptr);
  REQUIRE(root != nullptr);

  const auto parent = KE_CM_CreateKey(root, "Parent", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(parent != nullptr);
  REQUIRE(KE_CM_CreateKey(parent, "Child", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);

  // "Child" belongs to "Parent", not to the hive root: it must not be
  // enumerated as one of root's own direct children.
  kstd::string_view rootChildName;
  { auto entry = KE_CM_EnumKey(root, 0); REQUIRE(entry); REQUIRE(entry->available); rootChildName = entry->name; };
  REQUIRE(rootChildName == "Parent");
  { auto entry = KE_CM_EnumKey(root, 1); REQUIRE(entry); REQUIRE_FALSE(entry->available); };

  kstd::string_view parentChildName;
  { auto entry = KE_CM_EnumKey(parent, 0); REQUIRE(entry); REQUIRE(entry->available); parentChildName = entry->name; };
  REQUIRE(parentChildName == "Child");

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_EnumKey fails on an empty key / out-of-range index", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("enum_key_empty");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_EnumKeyEmpty", "/enumkeyempty.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_EnumKeyEmpty").value_or(nullptr);
  REQUIRE(root != nullptr);

  { auto entry = KE_CM_EnumKey(root, 0); REQUIRE(entry); REQUIRE_FALSE(entry->available); };

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_EnumValue enumerates only the value-holding direct children of a key", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("enum_value_basic");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_EnumValueBasic", "/enumvaluebasic.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_EnumValueBasic").value_or(nullptr);
  REQUIRE(root != nullptr);

  // A folder-like key directly under root must not show up as a value.
  REQUIRE(KE_CM_CreateKey(root, "SubFolder", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr) != nullptr);

  const auto boolValue = KE_CM_CreateKey(root, "Enabled", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(boolValue != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueBool(boolValue, true));

  const auto strValue = KE_CM_CreateKey(root, "Label", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(strValue != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueString(strValue, "Hello"));

  kstd::string_view name0;
  kernel::ConfigurationValueType type0{};
  { auto entry = KE_CM_EnumValue(root, 0); REQUIRE(entry); REQUIRE(entry->available); name0 = entry->name; type0 = entry->type; };
  REQUIRE(name0 == "Enabled");
  REQUIRE(type0 == kernel::ConfigurationValueType::Boolean);

  kstd::string_view name1;
  kernel::ConfigurationValueType type1{};
  { auto entry = KE_CM_EnumValue(root, 1); REQUIRE(entry); REQUIRE(entry->available); name1 = entry->name; type1 = entry->type; };
  REQUIRE(name1 == "Label");
  REQUIRE(type1 == kernel::ConfigurationValueType::String);

  // Only 2 value-holding entries exist directly under root.
  { auto entry = KE_CM_EnumValue(root, 2); REQUIRE(entry); REQUIRE_FALSE(entry->available); };

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_EnumValue no longer reports a value after KE_CM_DeleteValue clears it", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("enum_value_after_delete");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_EnumValueAfterDelete", "/enumvalueafterdelete.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_EnumValueAfterDelete").value_or(nullptr);
  REQUIRE(root != nullptr);

  const auto created = KE_CM_CreateKey(root, "ValueHolder", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(created != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueUInt32(created, 7u));

  kstd::string_view name;
  kernel::ConfigurationValueType type{};
  { auto entry = KE_CM_EnumValue(root, 0); REQUIRE(entry); REQUIRE(entry->available); name = entry->name; type = entry->type; };
  REQUIRE(name == "ValueHolder");
  REQUIRE(type == kernel::ConfigurationValueType::UInt32);

  REQUIRE_FALSE(KE_CM_DeleteValue(root, "ValueHolder"));

  // The entry is now folder-like again: it must show up via KE_CM_EnumKey()
  // instead of KE_CM_EnumValue().
  { auto entry = KE_CM_EnumValue(root, 0); REQUIRE(entry); REQUIRE_FALSE(entry->available); };
  { auto entry = KE_CM_EnumKey(root, 0); REQUIRE(entry); REQUIRE(entry->available); name = entry->name; };
  REQUIRE(name == "ValueHolder");

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KM_CM_GetKeyInfo reports the hive root as an unnamed folder", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("keyinfo_root");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_KeyInfoRoot", "/keyinforoot.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_KeyInfoRoot").value_or(nullptr);
  REQUIRE(root != nullptr);

  kernel::KConfigurationKeyInfo info{};
  REQUIRE_FALSE(KM_CM_GetKeyInfo(root, info));
  REQUIRE(info.isFolder);
  REQUIRE(info.name.empty());

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KM_CM_GetKeyInfo reports a folder-like key correctly", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("keyinfo_folder");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_KeyInfoFolder", "/keyinfofolder.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_KeyInfoFolder").value_or(nullptr);
  REQUIRE(root != nullptr);

  const auto folder = KE_CM_CreateKey(root, "SubFolder", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(folder != nullptr);

  kernel::KConfigurationKeyInfo info{};
  REQUIRE_FALSE(KM_CM_GetKeyInfo(folder, info));
  REQUIRE(info.isFolder);
  REQUIRE(info.name == "SubFolder");

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KM_CM_GetKeyInfo reports a value-holding key and its type", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("keyinfo_value");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_KeyInfoValue", "/keyinfovalue.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_KeyInfoValue").value_or(nullptr);
  REQUIRE(root != nullptr);

  const auto value = KE_CM_CreateKey(root, "Enabled", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(value != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueBool(value, true));

  kernel::KConfigurationKeyInfo info{};
  REQUIRE_FALSE(KM_CM_GetKeyInfo(value, info));
  REQUIRE_FALSE(info.isFolder);
  REQUIRE(info.name == "Enabled");
  REQUIRE(info.typeIfNotFolder == kernel::ConfigurationValueType::Boolean);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KM_CM_GetKeyInfo fails for a deleted key", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("keyinfo_deleted");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_KeyInfoDeleted", "/keyinfodeleted.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_KeyInfoDeleted").value_or(nullptr);
  REQUIRE(root != nullptr);

  const auto key = KE_CM_CreateKey(root, "Temp", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(key != nullptr);
  REQUIRE_FALSE(KE_CM_DeleteKey(root, "Temp"));

  kernel::KConfigurationKeyInfo info{};
  REQUIRE(KM_CM_GetKeyInfo(key, info));

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

namespace {
// Builds <hive>\Sub\Inner\{Bool,U32,U64,S32,S64,Str} with one value of each type.
void PopulatePathHive(const char *hiveName) {
  const auto root = KE_CM_OpenRoot(hiveName).value_or(nullptr);
  REQUIRE(root);
  const auto sub = KE_CM_CreateKey(root, "Sub").value_or(nullptr);
  REQUIRE(sub);
  const auto inner = KE_CM_CreateKey(sub, "Inner").value_or(nullptr);
  REQUIRE(inner);
  REQUIRE_FALSE(KE_CM_SetKeyValueBool(KE_CM_CreateKey(inner, "Bool").value_or(nullptr), true));
  REQUIRE_FALSE(KE_CM_SetKeyValueUInt32(KE_CM_CreateKey(inner, "U32").value_or(nullptr), 0xDEADBEEFu));
  REQUIRE_FALSE(KE_CM_SetKeyValueUInt64(KE_CM_CreateKey(inner, "U64").value_or(nullptr), 0x1122334455667788ull));
  REQUIRE_FALSE(KE_CM_SetKeyValueSInt32(KE_CM_CreateKey(inner, "S32").value_or(nullptr), -42));
  REQUIRE_FALSE(KE_CM_SetKeyValueSInt64(KE_CM_CreateKey(inner, "S64").value_or(nullptr), -1234567890123ll));
  REQUIRE_FALSE(KE_CM_SetKeyValueString(KE_CM_CreateKey(inner, "Str").value_or(nullptr), "hello"));
}
}// namespace

TEST_CASE("KE_CM_GetPathValue* reads absolute paths with \\, / and mixed separators", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("path_absolute");
  REQUIRE(fixture.mounted);
  const auto hive = KE_CM_RegisterHive("ConfigTest_PathAbs", "/pathabs.reg").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  PopulatePathHive("ConfigTest_PathAbs");
  REQUIRE(hive->configptr_references == 1);

  for (const char *prefix: {"ConfigTest_PathAbs\\Sub\\Inner\\", "ConfigTest_PathAbs/Sub/Inner/", "ConfigTest_PathAbs/Sub\\Inner/"}) {
    kstd::static_string<128> p;
    const auto at = [&](const char *leaf) { kstd::format(p, "{}{}", prefix, leaf); return kstd::string_view(p); };

    auto b = KE_CM_GetPathValueBool(nullptr, at("Bool"));
    REQUIRE(b);
    REQUIRE(*b == true);
    REQUIRE(KE_CM_GetPathValueBoolOr(nullptr, at("Bool"), false) == true);

    auto u32 = KE_CM_GetPathValueUInt32(nullptr, at("U32"));
    REQUIRE(u32);
    REQUIRE(*u32 == 0xDEADBEEFu);
    REQUIRE(KE_CM_GetPathValueUInt32Or(nullptr, at("U32"), 7u) == 0xDEADBEEFu);

    auto u64 = KE_CM_GetPathValueUInt64(nullptr, at("U64"));
    REQUIRE(u64);
    REQUIRE(*u64 == 0x1122334455667788ull);
    REQUIRE(KE_CM_GetPathValueUInt64Or(nullptr, at("U64"), 7ull) == 0x1122334455667788ull);

    auto s32 = KE_CM_GetPathValueSInt32(nullptr, at("S32"));
    REQUIRE(s32);
    REQUIRE(*s32 == -42);
    REQUIRE(KE_CM_GetPathValueSInt32Or(nullptr, at("S32"), 7) == -42);

    auto s64 = KE_CM_GetPathValueSInt64(nullptr, at("S64"));
    REQUIRE(s64);
    REQUIRE(*s64 == -1234567890123ll);
    REQUIRE(KE_CM_GetPathValueSInt64Or(nullptr, at("S64"), 7ll) == -1234567890123ll);

    char buffer[16]{};
    auto len = KE_CM_GetPathValueString(nullptr, at("Str"), kstd::span<char>(buffer, sizeof(buffer)));
    REQUIRE(len);
    REQUIRE(kstd::string_view(buffer, *len) == "hello");
    REQUIRE(KE_CM_GetPathValueStringOr(nullptr, at("Str"), kstd::span<char>(buffer, sizeof(buffer)), 99) == 5);
    auto size = KE_CM_GetPathValueStringSize(nullptr, at("Str"));
    REQUIRE(size);
    REQUIRE(*size == 5);
    REQUIRE(KE_CM_GetPathValueStringSizeOr(nullptr, at("Str"), 99) == 5);

    REQUIRE(hive->configptr_references == 1);
  }

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetPathValue* walks a relative path without leaking or releasing the parent", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("path_relative");
  REQUIRE(fixture.mounted);
  const auto hive = KE_CM_RegisterHive("ConfigTest_PathRel", "/pathrel.reg").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  PopulatePathHive("ConfigTest_PathRel");

  {
    const auto root = KE_CM_OpenRoot("ConfigTest_PathRel").value_or(nullptr);
    REQUIRE(root);
    const auto sub = KE_CM_OpenKey(root, "Sub").value_or(nullptr);
    REQUIRE(sub);
    const auto baseline = hive->configptr_references;

    auto hit = KE_CM_GetPathValueUInt32(sub, "Inner\\U32");
    REQUIRE(hit);
    REQUIRE(*hit == 0xDEADBEEFu);
    REQUIRE(hive->configptr_references == baseline);
    REQUIRE(KE_CM_GetPathValueUInt32Or(root, "Sub/Inner/U32", 1u) == 0xDEADBEEFu);
    REQUIRE(hive->configptr_references == baseline);

    auto miss = KE_CM_GetPathValueUInt32(sub, "Inner\\Missing\\U32");
    REQUIRE_FALSE(miss);
    REQUIRE(miss.error() == kernel::KernelError::NotFound);
    REQUIRE(KE_CM_GetPathValueUInt32Or(sub, "Missing", 5u) == 5u);
    REQUIRE(hive->configptr_references == baseline);

    // The caller's parent handle is still usable afterwards.
    REQUIRE(KE_CM_OpenKey(sub, "Inner").value_or(nullptr) != nullptr);
  }
  REQUIRE(hive->configptr_references == 1);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetPathValue* reports missing keys and wrong types; Or returns the fallback", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("path_errors");
  REQUIRE(fixture.mounted);
  const auto hive = KE_CM_RegisterHive("ConfigTest_PathErr", "/patherr.reg").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  PopulatePathHive("ConfigTest_PathErr");

  auto missing = KE_CM_GetPathValueSInt64(nullptr, "ConfigTest_PathErr\\Sub\\Inner\\Nope");
  REQUIRE_FALSE(missing);
  REQUIRE(missing.error() == kernel::KernelError::NotFound);
  REQUIRE(KE_CM_GetPathValueSInt64Or(nullptr, "ConfigTest_PathErr\\Sub\\Inner\\Nope", 11ll) == 11ll);
  REQUIRE(KE_CM_GetPathValueBoolOr(nullptr, "ConfigTest_NoSuchHive\\A", true) == true);

  auto wrong = KE_CM_GetPathValueUInt32(nullptr, "ConfigTest_PathErr\\Sub\\Inner\\Str");
  REQUIRE_FALSE(wrong);
  REQUIRE(wrong.error() == kernel::KernelError::InvalidFormat);
  REQUIRE(KE_CM_GetPathValueUInt32Or(nullptr, "ConfigTest_PathErr\\Sub\\Inner\\Str", 3u) == 3u);
  REQUIRE(KE_CM_GetPathValueStringSizeOr(nullptr, "ConfigTest_PathErr\\Sub\\Inner\\U32", 9) == 9);

  // A folder-like key has no value.
  REQUIRE_FALSE(KE_CM_GetPathValueUInt32(nullptr, "ConfigTest_PathErr\\Sub\\Inner"));
  REQUIRE(KE_CM_GetPathValueUInt32Or(nullptr, "ConfigTest_PathErr\\Sub\\Inner", 4u) == 4u);

  char tiny[2]{};
  auto small = KE_CM_GetPathValueString(nullptr, "ConfigTest_PathErr\\Sub\\Inner\\Str", kstd::span<char>(tiny, sizeof(tiny)));
  REQUIRE_FALSE(small);
  REQUIRE(small.error() == kernel::KernelError::BufferTooSmall);
  REQUIRE(KE_CM_GetPathValueStringOr(nullptr, "ConfigTest_PathErr\\Sub\\Inner\\Str", kstd::span<char>(tiny, sizeof(tiny)), 0) == 0);

  REQUIRE(hive->configptr_references == 1);
  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("KE_CM_GetPathValue* rejects malformed paths; Or returns the fallback without aborting", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("path_malformed");
  REQUIRE(fixture.mounted);
  const auto hive = KE_CM_RegisterHive("ConfigTest_PathBad", "/pathbad.reg").value_or(nullptr);
  REQUIRE(hive);
  REQUIRE(FormatEmptyHiveFile(hive));
  PopulatePathHive("ConfigTest_PathBad");
  const auto root = KE_CM_OpenRoot("ConfigTest_PathBad").value_or(nullptr);
  REQUIRE(root);
  const auto baseline = hive->configptr_references;

  for (const char *bad: {"", "A\\\\B", "A\\", "\\A", "Sub//Inner", "/", "Sub/\\Inner"}) {
    for (const kernel::KConfigurationKeyPtr *parent: {&root, static_cast<const kernel::KConfigurationKeyPtr *>(nullptr)}) {
      const kernel::KConfigurationKeyPtr none;
      const auto &p = parent ? *parent : none;
      auto u32 = KE_CM_GetPathValueUInt32(p, bad);
      REQUIRE_FALSE(u32);
      REQUIRE(u32.error() == kernel::KernelError::InvalidArgument);
      auto str = KE_CM_GetPathValueStringSize(p, bad);
      REQUIRE_FALSE(str);
      REQUIRE(str.error() == kernel::KernelError::InvalidArgument);
      REQUIRE(KE_CM_GetPathValueBoolOr(p, bad, true) == true);
      REQUIRE(KE_CM_GetPathValueUInt32Or(p, bad, 77u) == 77u);
      REQUIRE(KE_CM_GetPathValueUInt64Or(p, bad, 78ull) == 78ull);
      REQUIRE(KE_CM_GetPathValueSInt32Or(p, bad, -79) == -79);
      REQUIRE(KE_CM_GetPathValueSInt64Or(p, bad, -80ll) == -80ll);
      char buffer[8]{};
      REQUIRE(KE_CM_GetPathValueStringOr(p, bad, kstd::span<char>(buffer, sizeof(buffer)), 81) == 81);
      REQUIRE(KE_CM_GetPathValueStringSizeOr(p, bad, 82) == 82);
    }
  }
  REQUIRE(hive->configptr_references == baseline);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("Sibling subtrees with identical folder names do not collide across reload", "[cm]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("sibling_subtrees");
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_Siblings", "/siblings.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  {
    const auto root = KE_CM_OpenRoot("ConfigTest_Siblings").value_or(nullptr);
    REQUIRE(root != nullptr);

    const auto devA = KE_CM_CreateKey(root, "DeviceA", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    const auto devB = KE_CM_CreateKey(root, "DeviceB", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    REQUIRE(devA != nullptr);
    REQUIRE(devB != nullptr);

    const auto logConfA = KE_CM_CreateKey(devA, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    const auto logConfB = KE_CM_CreateKey(devB, "LogConf", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    REQUIRE(logConfA != nullptr);
    REQUIRE(logConfB != nullptr);
    REQUIRE(logConfA->keyHash != logConfB->keyHash);

    const auto portA = KE_CM_CreateKey(logConfA, "IoPorts", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    const auto portB = KE_CM_CreateKey(logConfB, "IoPorts", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    REQUIRE(portA != nullptr);
    REQUIRE(portB != nullptr);
    REQUIRE_FALSE(KE_CM_SetKeyValueString(portA, "0x220-0x22F"));
    REQUIRE_FALSE(KE_CM_SetKeyValueString(portB, "0x3F8-0x3FF"));
  }

  // Force a fresh reload from disk to verify persisted hashes keep both subtrees distinct.
  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
  const auto reloadedHive = KE_CM_RegisterHive("ConfigTest_Siblings", "/siblings.reg").value_or(nullptr);
  REQUIRE(reloadedHive != nullptr);

  char bufA[32]{};
  char bufB[32]{};
  const auto lenA = KE_CM_GetPathValueString(nullptr, "ConfigTest_Siblings/DeviceA/LogConf/IoPorts", kstd::span(bufA, sizeof(bufA)));
  const auto lenB = KE_CM_GetPathValueString(nullptr, "ConfigTest_Siblings/DeviceB/LogConf/IoPorts", kstd::span(bufB, sizeof(bufB)));
  REQUIRE(lenA);
  REQUIRE(lenB);
  CHECK(kstd::string_view(bufA, *lenA) == "0x220-0x22F");
  CHECK(kstd::string_view(bufB, *lenB) == "0x3F8-0x3FF");

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), reloadedHive));
}

TEST_CASE("CM symlinks resolve transparently (CurrentControlSet pattern), support OpenLink, chaining, and loop detection", "[cm][symlink]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("cm_symlinks", 65536);
  REQUIRE(fixture.mounted);

  const auto hive = KE_CM_RegisterHive("ConfigTest_Symlinks", "/symlinks.reg").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  const auto root = KE_CM_OpenRoot("ConfigTest_Symlinks").value_or(nullptr);
  REQUIRE(root != nullptr);

  // Build /ControlSet001/Enum/COM1/HardwareId = "serial_uart"
  const auto cs001 = KE_CM_CreateKey(root, "ControlSet001", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(cs001 != nullptr);
  const auto enumKey = KE_CM_CreateKey(cs001, "Enum", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(enumKey != nullptr);
  const auto com1 = KE_CM_CreateKey(enumKey, "COM1", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(com1 != nullptr);
  const auto hwid = KE_CM_CreateKey(com1, "HardwareId", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(hwid != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueString(hwid, "serial_uart"));

  // Create symlink /CurrentControlSet -> /ControlSet001 and chained /ActiveCS -> /CurrentControlSet
  const auto ccsLink = KE_CM_CreateKey(root, "CurrentControlSet", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(ccsLink != nullptr);
  REQUIRE(KE_CM_SetKeyValueSymlink(ccsLink, "") == kernel::KernelError::InvalidArgument);
  REQUIRE_FALSE(KE_CM_SetKeyValueSymlink(ccsLink, "/ControlSet001"));

  const auto activeLink = KE_CM_CreateKey(root, "ActiveCS", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(activeLink != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueSymlink(activeLink, "/CurrentControlSet"));

  // Transparent resolution via KE_CM_OpenKey (single-segment, multi-segment, and fully qualified)
  const auto openedCcs = KE_CM_OpenKey(root, "CurrentControlSet").value_or(nullptr);
  REQUIRE(openedCcs != nullptr);
  CHECK(openedCcs->keyHash == cs001->keyHash);

  const auto openedEnum = KE_CM_OpenKey(root, "CurrentControlSet/Enum/COM1").value_or(nullptr);
  REQUIRE(openedEnum != nullptr);
  CHECK(openedEnum->keyHash == com1->keyHash);

  char buf[32]{};
  const auto len1 = KE_CM_GetPathValueString(nullptr, "ConfigTest_Symlinks/CurrentControlSet/Enum/COM1/HardwareId", kstd::span(buf, sizeof(buf)));
  REQUIRE(len1);
  CHECK(kstd::string_view(buf, *len1) == "serial_uart");

  // Chained symlink resolution
  const auto len2 = KE_CM_GetPathValueString(root, "ActiveCS/Enum/COM1/HardwareId", kstd::span(buf, sizeof(buf)));
  REQUIRE(len2);
  CHECK(kstd::string_view(buf, *len2) == "serial_uart");

  // OpenLink inspects the symlink entry itself instead of following it
  const auto rawLink = KE_CM_OpenKey(root, "CurrentControlSet",
                                     kernel::KConfigurationKeyAccess::Read | kernel::KConfigurationKeyAccess::OpenLink).value_or(nullptr);
  REQUIRE(rawLink != nullptr);
  CHECK(rawLink->keyHash == ccsLink->keyHash);

  kernel::KConfigurationKeyInfo linkInfo{};
  REQUIRE_FALSE(KM_CM_GetKeyInfo(rawLink, linkInfo));
  CHECK_FALSE(linkInfo.isFolder);
  CHECK(linkInfo.typeIfNotFolder == kernel::ConfigurationValueType::Symlink);

  const auto targetSize = KE_CM_GetKeyValueSymlinkSize(rawLink);
  REQUIRE(targetSize);
  CHECK(*targetSize == 14u);
  const auto targetLen = KE_CM_GetKeyValueSymlink(rawLink, kstd::span(buf, sizeof(buf)));
  REQUIRE(targetLen);
  CHECK(kstd::string_view(buf, *targetLen) == "/ControlSet001");

  // Symlinks enumerate as subkeys in KE_CM_EnumKey, not as values in KE_CM_EnumValue
  bool sawCcsAsKey = false;
  for (uint32_t i = 0; i < 8; ++i) {
    const auto e = KE_CM_EnumKey(root, i);
    REQUIRE(e);
    if (!e->available) break;
    if (e->name == "CurrentControlSet") sawCcsAsKey = true;
  }
  CHECK(sawCcsAsKey);
  {
    const auto v = KE_CM_EnumValue(root, 0);
    REQUIRE(v);
    CHECK_FALSE(v->available);
  }

  // Symlink loop detection returns ResourceLimitExceeded
  const auto loopA = KE_CM_CreateKey(root, "LoopA", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  const auto loopB = KE_CM_CreateKey(root, "LoopB", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(loopA != nullptr);
  REQUIRE(loopB != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueSymlink(loopA, "/LoopB"));
  REQUIRE_FALSE(KE_CM_SetKeyValueSymlink(loopB, "/LoopA"));

  const auto loopRes = KE_CM_OpenKey(root, "LoopA");
  REQUIRE_FALSE(loopRes);
  CHECK(loopRes.error() == kernel::KernelError::ResourceLimitExceeded);

  // Deleting a symlink removes only the link, leaving its target intact
  REQUIRE_FALSE(KE_CM_DeleteKey(root, "ActiveCS"));
  CHECK(KE_CM_OpenKey(root, "ActiveCS").error() == kernel::KernelError::NotFound);
  CHECK(KE_CM_OpenKey(root, "ControlSet001").value_or(nullptr) != nullptr);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

TEST_CASE("CM symlinks resolve across hives", "[cm][symlink]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixtureA("cm_cross_hive_a", 65536, "/");
  TestFsFixture fixtureB("cm_cross_hive_b", 65536, "/other");
  REQUIRE(fixtureA.mounted);
  REQUIRE(fixtureB.mounted);

  const auto hiveA = KE_CM_RegisterHive("ConfigTest_CrossA", "/cross_a.reg").value_or(nullptr);
  const auto hiveB = KE_CM_RegisterHive("ConfigTest_CrossB", "/other/cross_b.reg").value_or(nullptr);
  REQUIRE(hiveA != nullptr);
  REQUIRE(hiveB != nullptr);
  REQUIRE(FormatEmptyHiveFile(hiveA));
  REQUIRE(FormatEmptyHiveFile(hiveB));

  const auto rootA = KE_CM_OpenRoot("ConfigTest_CrossA").value_or(nullptr);
  const auto rootB = KE_CM_OpenRoot("ConfigTest_CrossB").value_or(nullptr);
  REQUIRE(rootA != nullptr);
  REQUIRE(rootB != nullptr);

  const auto targetFolder = KE_CM_CreateKey(rootB, "Settings", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(targetFolder != nullptr);
  const auto val = KE_CM_CreateKey(targetFolder, "Mode", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(val != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueUInt32(val, 42u));

  const auto link = KE_CM_CreateKey(rootA, "LinkedSettings", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
  REQUIRE(link != nullptr);
  REQUIRE_FALSE(KE_CM_SetKeyValueSymlink(link, "ConfigTest_CrossB/Settings"));

  const auto mode = KE_CM_GetPathValueUInt32(rootA, "LinkedSettings/Mode");
  REQUIRE(mode);
  CHECK(*mode == 42u);

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hiveA));
  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hiveB));
}

TEST_CASE("Volatile symlinks resolve in memory, do not persist to disk, and survive PromoteBootHive", "[cm][symlink]") {
  EnsureObjectManagerInitialized();
  TestFsFixture bootFs("cm_vol_boot", 65536, "/");
  REQUIRE(bootFs.mounted);

  const auto hive = KE_CM_RegisterHive("LocalMachine", "/System/Config/MACHI").value_or(nullptr);
  REQUIRE(hive != nullptr);
  REQUIRE(FormatEmptyHiveFile(hive));

  {
    const auto root = KE_CM_OpenRoot("LocalMachine").value_or(nullptr);
    REQUIRE(root != nullptr);
    const auto cs001 = KE_CM_CreateKey(root, "ControlSet001", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    REQUIRE(cs001 != nullptr);
    const auto val = KE_CM_CreateKey(cs001, "Tag", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    REQUIRE(val != nullptr);
    REQUIRE_FALSE(KE_CM_SetKeyValueString(val, "boot"));

    const auto ccs = KE_CM_CreateKey(
        root,
        "CurrentControlSet",
        kernel::KConfigurationKeyAccess::ReadWrite |
            kernel::KConfigurationKeyAccess::OpenLink |
            kernel::KConfigurationKeyAccess::Volatile)
        .value_or(nullptr);
    REQUIRE(ccs != nullptr);
    REQUIRE_FALSE(KE_CM_SetKeyValueSymlink(ccs, "/ControlSet001"));

    // Resolve transparently and inspect via OpenLink + EnumKey
    char buf[32]{};
    const auto len = KE_CM_GetPathValueString(root, "CurrentControlSet/Tag", kstd::span(buf, sizeof(buf)));
    REQUIRE(len);
    CHECK(kstd::string_view(buf, *len) == "boot");

    const auto rawLink = KE_CM_OpenKey(root, "CurrentControlSet",
                                       kernel::KConfigurationKeyAccess::Read | kernel::KConfigurationKeyAccess::OpenLink)
                             .value_or(nullptr);
    REQUIRE(rawLink != nullptr);
    const auto tLen = KE_CM_GetKeyValueSymlink(rawLink, kstd::span(buf, sizeof(buf)));
    REQUIRE(tLen);
    CHECK(kstd::string_view(buf, *tLen) == "/ControlSet001");

    kernel::KConfigurationKeyInfo info{};
    REQUIRE_FALSE(KM_CM_GetKeyInfo(rawLink, info));
    CHECK(info.typeIfNotFolder == kernel::ConfigurationValueType::Symlink);
    CHECK(info.name == "CurrentControlSet");

    bool sawCcs = false;
    for (uint32_t i = 0;; ++i) {
      const auto e = KE_CM_EnumKey(root, i);
      REQUIRE(e);
      if (!e->available) break;
      if (e->name == "CurrentControlSet") sawCcs = true;
    }
    CHECK(sawCcs);
  }

  // Promote onto a second volume: volatile symlink survives the index reload.
  REQUIRE_FALSE(kernel::configuration_manager::PrepareRootVolumeSwitch());
  REQUIRE_FALSE(KE_VFS_Unmount("/"));

  TestFsFixture rootFs("cm_vol_root", 65536, "/");
  REQUIRE(rootFs.mounted);
  {
    auto file = KE_VFS_OpenFile("/System/Config/MACHI", kernel::KIOObject::OpenMode::ReadWrite).value();
    REQUIRE_FALSE(kernel::configuration_manager_io::FormatEmptyConfigurationFile(file));
    REQUIRE_FALSE(KE_VFS_CloseFile(file));
  }
  REQUIRE_FALSE(kernel::configuration_manager::PromoteBootHive(rootFs.volume));

  {
    const auto root = KE_CM_OpenRoot("LocalMachine").value_or(nullptr);
    REQUIRE(root != nullptr);
    const auto cs001 = KE_CM_CreateKey(root, "ControlSet001", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    REQUIRE(cs001 != nullptr);
    const auto val = KE_CM_CreateKey(cs001, "Tag", kernel::KConfigurationKeyAccess::ReadWrite).value_or(nullptr);
    REQUIRE(val != nullptr);
    REQUIRE_FALSE(KE_CM_SetKeyValueString(val, "promoted"));

    char buf[32]{};
    const auto len = KE_CM_GetPathValueString(root, "CurrentControlSet/Tag", kstd::span(buf, sizeof(buf)));
    REQUIRE(len);
    CHECK(kstd::string_view(buf, *len) == "promoted");

    // Delete volatile symlink in memory
    REQUIRE_FALSE(KE_CM_DeleteKey(root, "CurrentControlSet"));
    CHECK(KE_CM_OpenKey(root, "CurrentControlSet").error() == kernel::KernelError::NotFound);
  }

  REQUIRE_FALSE(KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), hive));
}

