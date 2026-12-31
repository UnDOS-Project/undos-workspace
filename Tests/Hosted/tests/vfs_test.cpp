#include <catch2/catch_test_macros.hpp>

#include <kernel/io.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/vfs.hpp>

#include "ob_test_support.hpp"
#include "stdkrn.hpp"
#include "../../../kernel/Components/IO/src/vfs_internal.hpp"

#include "fake_disk.hpp"
#include "fake_disk_file_backend.hpp"

#include <array.hpp>
#include <static_string.hpp>
#include <strfmt.hpp>
#include <atomic>
#include <cstdio>
#include <dlfcn.h>
#include <thread>

namespace {

kstd::static_string<128> MakeTempImagePath(const char *name) {
  kstd::static_string<128> path;
  kstd::format(path, "undos_vfs_test_{}.img", name);
  return path;
}

// A minimal test filesystem driver whose CreateHandle/ReadHandle/WriteHandle/
// SeekHandle delegate straight to KE_IO_ReadDevice/KE_IO_WriteDevice on the
// mounted volume, exercising the VFS <-> io.cpp <-> disk_fake path.
//
// cfunc is a plain C-style function pointer with no capture support, so any
// state the callbacks need to observe is tracked in this global (tests run
// sequentially, and each TestFsFixture resets it on construction).
struct TestFsDriverState {
  bool mountVolumeCalled = false;
  bool createHandleSucceeds = true;
  bool readCallbackSawVolumeLock = false;
  bool lookupDirectories = false;
  size_t lookupCount = 0;
  kstd::static_string<1024> lookupComponents;
  size_t operateFileCount = 0;
  uint32_t operatedParentMarker = 0;
  uint32_t operatedDestinationParentMarker = 0;
  kstd::static_string<128> operatedName;
  kstd::static_string<128> operatedDestinationName;
  size_t closeCount = 0;
  kernel::KDeviceId lastMountedVolume{};
  kstd::static_string<64> lastMountOptions;
  bool unmountVolumeCalled = false;
  kernel::KObjectPtr<kernel::KVolumeMountObject> lastUnmountedMount;
};

TestFsDriverState g_testFsState;

kstd::error_code TestFs_MountVolume(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount, const kstd::string_view &options) {
  g_testFsState.mountVolumeCalled = true;
  g_testFsState.lastMountedVolume = mount->volume;
  g_testFsState.lastMountOptions = options;
  return kernel::KernelError::Success;
}

kstd::error_code TestFs_UnmountVolume(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount) {
  g_testFsState.unmountVolumeCalled = true;
  g_testFsState.lastUnmountedMount = mount;
  return kernel::KernelError::Success;
}

kstd::error_code TestFs_GetRootNode(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, kernel::KVFSNode &out) {
  out.type = kernel::VFSNodeType::Directory;
  out.size = 0;
  out.attributes = 1;
  return kernel::KernelError::Success;
}

kstd::error_code TestFs_Lookup(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, const kernel::KVFSNode &parent, kstd::string_view name, kernel::KVFSNode &out) {
  if (g_testFsState.lookupCount)
    g_testFsState.lookupComponents.push_back('/');
  g_testFsState.lookupComponents.append(name);
  ++g_testFsState.lookupCount;
  out.type = g_testFsState.lookupDirectories ? kernel::VFSNodeType::Directory : kernel::VFSNodeType::File;
  out.size = 0;
  out.attributes = parent.attributes * 31 + (name.empty() ? 0 : static_cast<uint8_t>(name[0]));
  return kernel::KernelError::Success;
}

kstd::error_code TestFs_OperateFile(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, kernel::VFSFileOperation,
                                    const kernel::KVFSNode &parent, kstd::string_view name, const kernel::KVFSNode *destinationParent,
                                    kstd::string_view destinationName) {
  ++g_testFsState.operateFileCount;
  g_testFsState.operatedParentMarker = parent.attributes;
  g_testFsState.operatedDestinationParentMarker = destinationParent ? destinationParent->attributes : 0;
  g_testFsState.operatedName = name;
  g_testFsState.operatedDestinationName = destinationName;
  return {};
}

kstd::error_code TestFs_CreateHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, kernel::KVFSNode &, kernel::KIOObject::OpenMode) {
  return g_testFsState.createHandleSucceeds ? kernel::KernelError::Success : kernel::KernelError::AccessDenied;
}

void TestFs_CloseHandle(const kernel::KObjectPtr<kernel::KIOObject> &) {
  ++g_testFsState.closeCount;
}

kstd::expected<uint64_t, kstd::error_code> TestFs_ReadHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount, const kernel::KVFSNode &, uint64_t offset, const kstd::span<uint8_t> &buffer) {
  if (mount->fileMutex.try_lock()) {
    mount->fileMutex.unlock();
    g_testFsState.readCallbackSawVolumeLock = false;
  } else {
    g_testFsState.readCallbackSawVolumeLock = true;
  }
  size_t transferred = 0;
  const auto status = KE_IO_ReadDevice(mount->volume, offset, buffer, transferred);
  if (status) return kstd::unexpected(status);
  return transferred;
}

kstd::expected<uint64_t, kstd::error_code> TestFs_WriteHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount, const kernel::KVFSNode &, uint64_t offset, const kstd::span<const uint8_t> &buffer) {
  size_t transferred = 0;
  const auto status = KE_IO_WriteDevice(mount->volume, offset, buffer, transferred);
  if (status) return kstd::unexpected(status);
  return transferred;
}

// Bundles everything a test needs to register a fresh filesystem driver and
// a fresh disk_fake-backed volume; destructor order matters here (VFS state
// keeps references to these), so callers must keep this object alive for the
// duration of the mount/file operations.
struct TestFsFixture {
  explicit TestFsFixture(const char *imageName, size_t imageSize = 4096)
      : imagePath(MakeTempImagePath(imageName)),
        backing(kstd::string_view(imagePath)) {
    // The filesystem namespace is a process-wide singleton with no unregister
    // support, so each fixture must use a unique name to avoid colliding with
    // filesystem drivers registered by earlier tests.
    kstd::format(fsName, "TestFs_{}", imageName);

    REQUIRE_FALSE(backing.Resize(imageSize));

    g_testFsState = TestFsDriverState{};

    driver = kernel::CreateKObject<kernel::KDriverObject>("TestFsDriver").value_or(nullptr);
    driver->ReadAsync = diskfake::ReadAsync;
    driver->WriteAsync = diskfake::WriteAsync;

    kstd::static_string<64> volumeName;
    kstd::format(volumeName, "TestFsVolume_{}", imageName);
    volume = KE_IO_CreateDeviceWithContext<diskfake::FakeDiskContext>(driver, volumeName, kernel::device_type::Disk).value_or(nullptr);
    KE_IO_GetDeviceContext<diskfake::FakeDiskContext>(volume)->backing = &backing;

    filesystem = KE_VFS_RegisterFilesystemDriver(driver, fsName).value_or(nullptr);
    if (filesystem) {
      filesystem->MountVolume = TestFs_MountVolume;
      filesystem->UnmountVolume = TestFs_UnmountVolume;
      filesystem->GetRootNode = TestFs_GetRootNode;
      filesystem->Lookup = TestFs_Lookup;
      filesystem->OperateFile = TestFs_OperateFile;
      filesystem->CreateHandle = TestFs_CreateHandle;
      filesystem->CloseHandle = TestFs_CloseHandle;
      filesystem->ReadHandle = TestFs_ReadHandle;
      filesystem->WriteHandle = TestFs_WriteHandle;
    }
  }

  ~TestFsFixture() {
    // The VFS directory is a process-wide singleton, so explicitly detach
    // the mount created by Mount() (if it's still mounted) to avoid leaking
    // it into later, unrelated test cases that mount at the same path. Uses
    // KE_OB_RemoveObject directly rather than KE_VFS_Unmount so tearing down
    // a still-mounted fixture doesn't unexpectedly invoke UnmountVolume.
    if (!mountedAt.empty()) {
      if (const auto mount = KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(KE_OB_GetVFSDirectory(), mountedAt)) {
        KE_OB_RemoveObject(KE_OB_GetVFSDirectory(), mount);
      }
    }
    std::remove(imagePath.data());
  }

  bool Mount(const kstd::string_view &mountPoint, const kstd::string_view &options) {
    if (!KE_VFS_Mount(volume, fsName, mountPoint, options)) {
      mountedAt = mountPoint;
      return true;
    }
    return false;
  }

  kstd::static_string<64> fsName = "TestFs";
  kstd::static_string<128> imagePath;
  kstd::static_string<32> mountedAt;
  diskfake::FileBackingStore backing;
  kernel::KObjectPtr<kernel::KDriverObject> driver;
  kernel::KDevicePtr<kernel::KDevice> volume;
  kernel::KObjectPtr<kernel::KFilesystemObject> filesystem;
};

}// namespace

TEST_CASE("VFS path component visitor preserves boundaries and stops early", "[vfs][path]") {
  constexpr kstd::string_view expected[] = {"", "a", "", "b", ""};
  constexpr size_t starts[] = {0, 1, 3, 4, 6};
  constexpr size_t ends[] = {0, 2, 3, 5, 6};
  size_t visited = 0;
  REQUIRE(kernel::vfs::detail::visitPathComponents("/a//b/", [&](kstd::string_view component, size_t start, size_t end) {
    REQUIRE(visited < 5);
    REQUIRE(component == expected[visited]);
    REQUIRE(start == starts[visited]);
    REQUIRE(end == ends[visited]);
    ++visited;
    return true;
  }));
  REQUIRE(visited == 5);

  visited = 0;
  REQUIRE(kernel::vfs::detail::visitPathComponents(kstd::string_view{}, [&](kstd::string_view component, size_t start, size_t end) {
    REQUIRE(component.empty());
    REQUIRE(start == 0);
    REQUIRE(end == 0);
    ++visited;
    return true;
  }));
  REQUIRE(visited == 1);

  visited = 0;
  REQUIRE_FALSE(kernel::vfs::detail::visitPathComponents("/a//b/", [&](kstd::string_view, size_t, size_t) {
    return ++visited < 2;
  }));
  REQUIRE(visited == 2);
}

TEST_CASE("VFS mount lookup selects the longest component-boundary prefix", "[vfs][path]") {
  EnsureObjectManagerInitialized();
  TestFsFixture rootFixture("path_mount_root");
  TestFsFixture nestedFixture("path_mount_nested");
  REQUIRE(rootFixture.Mount("/", ""));
  REQUIRE(nestedFixture.Mount("/alpha", ""));

  const auto nested = kernel::vfs::detail::findMountPoint("/alpha/file");
  REQUIRE(nested);
  REQUIRE(nested->name == "/alpha");

  const auto root = kernel::vfs::detail::findMountPoint("/alphabet/file");
  REQUIRE(root);
  REQUIRE(root->name == "/");
}

TEST_CASE("KE_VFS_OpenFile streams components without materializing a list", "[vfs][path]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("path_stream");
  REQUIRE(fixture.Mount("/", ""));
  g_testFsState.lookupDirectories = true;

  auto file = KE_VFS_OpenFile("/alpha//./beta/", kernel::KIOObject::OpenMode::Read);
  REQUIRE(file);
  REQUIRE(g_testFsState.lookupCount == 2);
  REQUIRE(g_testFsState.lookupComponents == "alpha/beta");
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));

  g_testFsState.lookupCount = 0;
  g_testFsState.lookupComponents.clear();
  kstd::static_string<kernel::MAX_PATH + 2> longPath;
  for (size_t i = 0; i < kernel::MAX_PATH / 2; ++i) {
    longPath.push_back('/');
    if (longPath.size() < kernel::MAX_PATH) longPath.push_back('a');
  }
  longPath.push_back('a');
  REQUIRE(longPath.size() == kernel::MAX_PATH);
  file = KE_VFS_OpenFile(longPath, kernel::KIOObject::OpenMode::Read);
  REQUIRE(file);
  REQUIRE(g_testFsState.lookupCount == kernel::MAX_PATH / 2);
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));
  longPath.push_back('a');
  file = KE_VFS_OpenFile(longPath, kernel::KIOObject::OpenMode::Read);
  REQUIRE_FALSE(file);
  REQUIRE(file.error() == kernel::KernelError::NameTooLong);

  auto parentTraversal = KE_VFS_OpenFile("/alpha/../beta", kernel::KIOObject::OpenMode::Read);
  REQUIRE_FALSE(parentTraversal);
  REQUIRE(parentTraversal.error() == kernel::KernelError::InvalidArgument);
  g_testFsState.lookupDirectories = false;
  auto nonDirectory = KE_VFS_OpenFile("/alpha/beta", kernel::KIOObject::OpenMode::Read);
  REQUIRE_FALSE(nonDirectory);
  REQUIRE(nonDirectory.error() == kernel::KernelError::NotDirectory);
}

TEST_CASE("KE_VFS_OperateFile preserves component policies", "[vfs][path]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("path_operations");
  REQUIRE(fixture.Mount("/", ""));
  g_testFsState.lookupDirectories = true;

  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Move, "/dir/source.txt", "/target/copied.txt"));
  REQUIRE(g_testFsState.operateFileCount == 1);
  REQUIRE(g_testFsState.operatedName == "source.txt");
  REQUIRE(g_testFsState.operatedDestinationName == "copied.txt");
  REQUIRE(g_testFsState.operatedParentMarker == 131);
  REQUIRE(g_testFsState.operatedDestinationParentMarker == 147);

  REQUIRE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/dir//file", {}) == kernel::KernelError::InvalidArgument);
  REQUIRE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/dir/./file", {}) == kernel::KernelError::InvalidArgument);
  REQUIRE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/dir/../file", {}) == kernel::KernelError::InvalidArgument);
  REQUIRE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/dir/name\\part", {}) == kernel::KernelError::InvalidArgument);
  REQUIRE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, kstd::string_view("/dir/name\x01", 10), {}) == kernel::KernelError::InvalidArgument);
  REQUIRE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/dir/file/", {}) == kernel::KernelError::InvalidArgument);

  REQUIRE(g_testFsState.operateFileCount == 1);
}

TEST_CASE("VFS path conflict checks distinguish long path prefixes", "[vfs][path]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("path_conflict_long");
  REQUIRE(fixture.Mount("/", ""));

  kstd::static_string<kernel::MAX_PATH + 1> openPath;
  kstd::static_string<kernel::MAX_PATH + 1> operationPath;
  openPath.push_back('/');
  operationPath.push_back('/');
  for (size_t i = 0; i < kernel::MAX_PATH - 2; ++i) {
    openPath.push_back('a');
    operationPath.push_back('a');
  }
  openPath.push_back('b');
  operationPath.push_back('c');

  auto opened = KE_VFS_OpenFile(openPath, kernel::KIOObject::OpenMode::Read);
  REQUIRE(opened);
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, operationPath, {}));
  REQUIRE(g_testFsState.operateFileCount == 1);
  REQUIRE_FALSE(KE_VFS_CloseFile(*opened));

  opened = KE_VFS_OpenFile(operationPath, kernel::KIOObject::OpenMode::Read);
  REQUIRE(opened);
  REQUIRE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, operationPath, {}) == kernel::KernelError::ResourceConflict);
  REQUIRE_FALSE(KE_VFS_CloseFile(*opened));
}

namespace {
struct SyncState {
  int flushCount = 0;
  int syncVolumeCount = 0;
  kstd::error_code flushResult{};
  kstd::error_code mediaResult{};
  const kernel::KDevice *failDevice = nullptr;
};
SyncState g_sync;

kstd::error_code Sync_GetMediaInfo(const kernel::KDevicePtr<kernel::KDevice> &, kernel::KDiskMediaInfo &) {
  return g_sync.mediaResult;
}

kstd::error_code Sync_Flush(const kernel::KDevicePtr<kernel::KDevice> &device) {
  ++g_sync.flushCount;
  if (device.get() == g_sync.failDevice) return kernel::KernelError::DeviceError;
  return g_sync.flushResult;
}

kstd::error_code Sync_SyncVolume(const kernel::KObjectPtr<kernel::KVolumeMountObject> &) {
  ++g_sync.syncVolumeCount;
  return {};
}

kernel::KObjectPtr<kernel::KVolumeMountObject> FindMount(kstd::string_view name) {
  return KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(KE_OB_GetVFSDirectory(), name);
}
}// namespace

TEST_CASE("KE_IO_FlushMedia", "[vfs][sync]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("flush_media");
  g_sync = {};
  REQUIRE(KE_IO_FlushMedia(nullptr) == kernel::KernelError::InvalidArgument);
  REQUIRE_FALSE(KE_IO_FlushMedia(fixture.volume));// no handler: nothing to flush
  fixture.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
  g_sync.flushResult = kernel::KernelError::Timeout;
  REQUIRE(KE_IO_FlushMedia(fixture.volume) == kernel::KernelError::Timeout);
  REQUIRE(g_sync.flushCount == 1);
}

TEST_CASE("KE_VFS_Sync dispatch", "[vfs][sync]") {
  EnsureObjectManagerInitialized();

  SECTION("Without SyncVolume the volume device is flushed") {
    TestFsFixture fixture("sync_dispatch_flush");
    g_sync = {};
    fixture.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    REQUIRE(fixture.Mount("/", ""));
    const auto mount = FindMount("/");
    REQUIRE(mount);
    REQUIRE_FALSE(KE_VFS_Sync(mount));
    REQUIRE(g_sync.flushCount == 1);
  }
  SECTION("SyncVolume is used when the filesystem provides it") {
    TestFsFixture fixture("sync_dispatch_fs");
    g_sync = {};
    fixture.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    REQUIRE(fixture.Mount("/", ""));
    const auto mount = FindMount("/");
    REQUIRE(mount);
    fixture.filesystem->SyncVolume = Sync_SyncVolume;
    REQUIRE_FALSE(KE_VFS_Sync(mount));
    REQUIRE(g_sync.syncVolumeCount == 1);
    REQUIRE(g_sync.flushCount == 0);
    fixture.filesystem->SyncVolume = nullptr;
  }
  SECTION("Flush errors are returned") {
    TestFsFixture fixture("sync_dispatch_err");
    g_sync = {};
    fixture.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    REQUIRE(fixture.Mount("/", ""));
    const auto mount = FindMount("/");
    REQUIRE(mount);
    g_sync.flushResult = kernel::KernelError::DeviceError;
    REQUIRE(KE_VFS_Sync(mount) == kernel::KernelError::DeviceError);
  }
  SECTION("Gone medium and unmounted volume") {
    TestFsFixture fixture("sync_dispatch_gone");
    g_sync = {};
    fixture.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    REQUIRE(fixture.Mount("/", ""));
    const auto mount = FindMount("/");
    REQUIRE(mount);
    mount->mediaGone = true;
    REQUIRE(KE_VFS_Sync(mount) == kernel::KernelError::MediaChanged);
    mount->mediaGone = false;
    mount->isMounted = false;
    REQUIRE(KE_VFS_Sync(mount) == kernel::KernelError::DeviceNotReady);
    mount->isMounted = true;
  }
  SECTION("SyncFile falls back to the volume") {
    TestFsFixture fixture("sync_dispatch_file");
    g_sync = {};
    fixture.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    REQUIRE(fixture.Mount("/", ""));
    const auto mount = FindMount("/");
    REQUIRE(mount);
    auto file = KE_VFS_OpenFile("/a.txt", kernel::KIOObject::OpenMode::Read);
    REQUIRE(file);
    REQUIRE_FALSE(KE_VFS_SyncFile(*file));
    REQUIRE(g_sync.flushCount == 1);
    (void) KE_VFS_CloseFile(*file);
  }
}

namespace {
// Three mounts ("/", "/second", "/third"), each on its own flushable volume.
// Fixture names must be unique per test case (devices and filesystems cannot
// be unregistered).
struct SyncAllFixture {
  explicit SyncAllFixture(const char *tag)
      : root(Name(tag, "root")), second(Name(tag, "second")), third(Name(tag, "third")) {
    g_sync = {};
    root.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    second.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    third.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
    REQUIRE(root.Mount("/", ""));
    REQUIRE(second.Mount("/second", ""));
    REQUIRE(third.Mount("/third", ""));
  }
  static const char *Name(const char *tag, const char *which) {
    static kstd::static_string<64> names[3];
    static int next = 0;
    auto &name = names[next++ % 3];
    name.clear();
    kstd::format(name, "syncall_{}_{}", tag, which);
    return name.data();
  }
  TestFsFixture root;
  TestFsFixture second;
  TestFsFixture third;
};
}// namespace

TEST_CASE("KE_VFS_SyncAll visits every mount", "[vfs][sync]") {
  EnsureObjectManagerInitialized();
  SyncAllFixture fixture("all");
  REQUIRE_FALSE(KE_VFS_SyncAll());
  REQUIRE(g_sync.flushCount == 3);
}

TEST_CASE("Mount handles survive unmount without referring to a replacement", "[vfs][sync]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("mount_handle");
  g_sync = {};
  fixture.driver->FlushAsync = kernel::io::FlushInline<Sync_Flush>;
  fixture.driver->GetMediaInfoAsync = kernel::io::GetMediaInfoInline<Sync_GetMediaInfo>;
  REQUIRE(fixture.Mount("/", ""));
  using Mode = kernel::KIOObject::OpenMode;
  auto handle = KE_VFS_OpenFile("/", Mode::Read | Mode::Mount);
  REQUIRE(handle);
  kernel::KVFSVolumeInformation information{};
  REQUIRE_FALSE(KE_VFS_GetVolumeInformation(*handle, information));
  REQUIRE(kstd::string_view(information.path) == "/");
  REQUIRE_FALSE(KE_VFS_SyncFile(*handle));
  REQUIRE(g_sync.flushCount == 1);
  const auto oldMount = FindMount("/");
  REQUIRE(oldMount);
  oldMount->mediaGone = true;
  REQUIRE(KE_VFS_GetVolumeInformation(*handle, information) == kernel::KernelError::MediaChanged);
  REQUIRE(KE_VFS_SyncFile(*handle) == kernel::KernelError::MediaChanged);
  oldMount->mediaGone = false;
  REQUIRE_FALSE(KE_VFS_Unmount("/"));
  REQUIRE(KE_VFS_GetVolumeInformation(*handle, information) == kernel::KernelError::MediaChanged);
  REQUIRE(KE_VFS_SyncFile(*handle) == kernel::KernelError::MediaChanged);
  REQUIRE(fixture.Mount("/", ""));
  REQUIRE(KE_VFS_GetVolumeInformation(*handle, information) == kernel::KernelError::MediaChanged);
  REQUIRE(KE_VFS_SyncFile(*handle) == kernel::KernelError::MediaChanged);
  REQUIRE_FALSE(KE_VFS_CloseFile(*handle));
}

TEST_CASE("Mount media verification remains stale after a swap", "[vfs][sync]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("mount_media_change");
  g_sync = {};
  fixture.driver->GetMediaInfoAsync = kernel::io::GetMediaInfoInline<Sync_GetMediaInfo>;
  REQUIRE(fixture.Mount("/", ""));
  using Mode = kernel::KIOObject::OpenMode;
  auto handle = KE_VFS_OpenFile("/", Mode::Read | Mode::Mount);
  REQUIRE(handle);
  auto file = KE_VFS_OpenFile("/a.txt", Mode::Read);
  REQUIRE(file);
  kernel::KVFSVolumeInformation information{};
  g_sync.mediaResult = kernel::KernelError::MediaChanged;
  REQUIRE(KE_VFS_GetVolumeInformation(*handle, information) == kernel::KernelError::MediaChanged);
  g_sync.mediaResult = {};
  REQUIRE(KE_VFS_SyncFile(*handle) == kernel::KernelError::MediaChanged);
  REQUIRE(KE_VFS_GetVolumeInformation(*handle, information) == kernel::KernelError::MediaChanged);
  uint8_t byte{};
  const auto read = KE_VFS_ReadFile(*file, kstd::span<uint8_t>(&byte, 1));
  REQUIRE_FALSE(read);
  REQUIRE(read.error() == kernel::KernelError::MediaChanged);
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));
  REQUIRE_FALSE(KE_VFS_CloseFile(*handle));
}

TEST_CASE("KE_VFS_SyncAll returns the first error but continues", "[vfs][sync]") {
  EnsureObjectManagerInitialized();
  SyncAllFixture fixture("error");
  g_sync.failDevice = fixture.second.volume.get();
  REQUIRE(KE_VFS_SyncAll() == kernel::KernelError::DeviceError);
  REQUIRE(g_sync.flushCount == 3);
}

TEST_CASE("KE_VFS_SyncAll skips mounts whose medium is gone", "[vfs][sync]") {
  EnsureObjectManagerInitialized();
  SyncAllFixture fixture("gone");
  const auto mount = FindMount("/third");
  REQUIRE(mount);
  mount->mediaGone = true;
  REQUIRE_FALSE(KE_VFS_SyncAll());
  REQUIRE(g_sync.flushCount == 2);
  mount->mediaGone = false;
}

TEST_CASE("KE_VFS_RegisterFilesystemDriver / UnregisterFilesystemDriver", "[vfs]") {
  EnsureObjectManagerInitialized();

  SECTION("Registration succeeds and is findable") {
    TestFsFixture fixture("register_ok");
    REQUIRE(fixture.filesystem != nullptr);
    REQUIRE(KE_OB_FindDirectChildOfType<kernel::KFilesystemObject>(KE_OB_GetFilesystemDirectory(), fixture.fsName).get() == fixture.filesystem.get());
  }

  SECTION("Duplicate filesystem name is rejected") {
    TestFsFixture fixture("register_dup");
    REQUIRE(fixture.filesystem != nullptr);

    const auto duplicate = KE_VFS_RegisterFilesystemDriver(fixture.driver, fixture.fsName).value_or(nullptr);
    REQUIRE(duplicate == nullptr);
  }
}

TEST_CASE("KE_VFS_Mount", "[vfs]") {
  EnsureObjectManagerInitialized();

  SECTION("Mounting at root succeeds when no mount exists") {
    TestFsFixture fixture("mount_root");
    REQUIRE(fixture.Mount("/", ""));

    REQUIRE(g_testFsState.mountVolumeCalled);
    REQUIRE(g_testFsState.lastMountedVolume == fixture.volume->id);
  }

  SECTION("Mounting at an already-used mount point is rejected") {
    TestFsFixture fixture("mount_dup");
    REQUIRE(fixture.Mount("/", ""));
    REQUIRE_FALSE(fixture.Mount("/", ""));
  }

  SECTION("Mounting at a non-root path with no parent mount is rejected") {
    TestFsFixture fixture("mount_norootparent");
    REQUIRE_FALSE(fixture.Mount("/nested", ""));
  }

  SECTION("Mount names that cannot fit in a kernel object are rejected") {
    TestFsFixture fixture("mount_name_limit");
    REQUIRE(fixture.Mount("/", ""));
    const auto root = FindMount("/");
    REQUIRE(root);
    kstd::static_string<kernel::MAX_PATH + 2> path("/");
    while (path.size() <= root->name.capacity() && path.size() < path.capacity()) path.push_back('a');
    REQUIRE(KE_VFS_Mount(fixture.volume, fixture.fsName, path, {}) == kernel::KernelError::NameTooLong);
  }

  SECTION("The filesystem's MountVolume callback receives the correct volume and options") {
    TestFsFixture fixture("mount_options");
    REQUIRE(fixture.Mount("/", "opt=value"));

    REQUIRE(g_testFsState.lastMountedVolume == fixture.volume->id);
    REQUIRE(g_testFsState.lastMountOptions == "opt=value");
  }
}

TEST_CASE("KE_VFS_Unmount", "[vfs]") {
  EnsureObjectManagerInitialized();

  SECTION("Unmounting an existing mount then re-mounting at the same path succeeds") {
    TestFsFixture fixture("unmount_remount");
    REQUIRE(fixture.Mount("/", ""));

    REQUIRE_FALSE(KE_VFS_Unmount("/"));
    // The mount is gone, so a fresh Mount() at the same path must succeed
    // where it would previously have been rejected as "already in use".
    REQUIRE(fixture.Mount("/", ""));
  }

  SECTION("UnmountVolume is invoked with the correct mount object") {
    TestFsFixture fixture("unmount_callback");
    REQUIRE(fixture.Mount("/", ""));

    const auto mount = KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(KE_OB_GetVFSDirectory(), "/");
    REQUIRE(mount != nullptr);

    REQUIRE_FALSE(KE_VFS_Unmount("/"));
    REQUIRE(g_testFsState.unmountVolumeCalled);
    REQUIRE(g_testFsState.lastUnmountedMount.get() == mount.get());

    // Unmount already dropped the mount; avoid the fixture's destructor
    // trying to remove it a second time.
    fixture.mountedAt.clear();
  }

  SECTION("Unmounting with no UnmountVolume callback still succeeds") {
    TestFsFixture fixture("unmount_nocallback");
    REQUIRE(fixture.filesystem != nullptr);
    fixture.filesystem->UnmountVolume = nullptr;
    REQUIRE(fixture.Mount("/", ""));

    REQUIRE_FALSE(KE_VFS_Unmount("/"));
    fixture.mountedAt.clear();
  }

  SECTION("Unmounting a non-existent mount point returns false and leaves the VFS directory unchanged") {
    TestFsFixture fixture("unmount_missing");
    REQUIRE(fixture.Mount("/", ""));

    REQUIRE(KE_VFS_Unmount("/nonexistent"));
    // The existing mount at "/" must be untouched.
    REQUIRE(KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(KE_OB_GetVFSDirectory(), "/") != nullptr);
  }
}

TEST_CASE("KE_VFS_OpenFile / ReadFile / WriteFile / SeekFile / TellFile / CloseFile round-trip", "[vfs]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("filerw");
  REQUIRE(fixture.Mount("/", ""));

  auto file = KE_VFS_OpenFile("/somefile.txt", kernel::KIOObject::OpenMode::ReadWrite).value_or(nullptr);
  REQUIRE(file != nullptr);
  REQUIRE(file->ops == &kernel::io::FileOps);
  REQUIRE(KE_VFS_TellFile(file).value() == 0);

  kstd::array<uint8_t, 16> writeBuf{};
  for (size_t i = 0; i < writeBuf.size(); i++) writeBuf[i] = static_cast<uint8_t>('A' + i);

  const kstd::span<uint8_t> writeSpan(writeBuf);
  const auto written = KE_VFS_WriteFile(file, writeSpan).value();
  REQUIRE(written == writeBuf.size());
  REQUIRE(KE_VFS_TellFile(file).value() == writeBuf.size());

  REQUIRE(KE_VFS_SeekFile(file, 0).value() == 0);
  REQUIRE(KE_VFS_TellFile(file).value() == 0);
  REQUIRE(KE_VFS_SeekFileRelative(file, 8, kernel::VFSSeekOrigin::Current).value() == 8);
  REQUIRE(KE_VFS_SeekFileRelative(file, -3, kernel::VFSSeekOrigin::Current).value() == 5);
  REQUIRE(KE_VFS_SeekFileRelative(file, -6, kernel::VFSSeekOrigin::Start).error() ==
          kernel::KernelError::OutOfRange);
  REQUIRE(KE_VFS_TellFile(file).value() == 5);
  REQUIRE(KE_VFS_SeekFileRelative(file, 0,
      static_cast<kernel::VFSSeekOrigin>(99)).error() ==
          kernel::KernelError::InvalidArgument);
  REQUIRE(KE_VFS_TellFile(file).value() == 5);
  REQUIRE(KE_VFS_SeekFile(file, UINT64_MAX).value() == UINT64_MAX);
  REQUIRE(KE_VFS_SeekFileRelative(file, 1,
      kernel::VFSSeekOrigin::Current).error() ==
          kernel::KernelError::ArithmeticOverflow);
  REQUIRE(KE_VFS_TellFile(file).value() == UINT64_MAX);
  REQUIRE(KE_VFS_SeekFile(file, 0).value() == 0);

  kstd::array<uint8_t, 16> readBuf{};
  kstd::span<uint8_t> readSpan(readBuf);
  const auto read = KE_VFS_ReadFile(file, readSpan).value();
  REQUIRE(read == readBuf.size());
  REQUIRE(g_testFsState.readCallbackSawVolumeLock);
  REQUIRE(KE_VFS_TellFile(file).value() == readBuf.size());

  for (size_t i = 0; i < readBuf.size(); i++) {
    REQUIRE(readBuf[i] == writeBuf[i]);
  }

  KE_VFS_CloseFile(file);
  KE_VFS_CloseFile(file);
  REQUIRE(g_testFsState.closeCount == 1);
  REQUIRE(file->isClosed);
  const auto closedRead = KE_VFS_ReadFile(file, readSpan);
  REQUIRE_FALSE(closedRead);
  REQUIRE(closedRead.error() == kernel::KernelError::InvalidState);
}

TEST_CASE("KE_VFS_OpenFile cleans up failed opens", "[vfs]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("open_failure");
  REQUIRE(fixture.Mount("/", ""));
  g_testFsState.createHandleSucceeds = false;
  REQUIRE(KE_VFS_OpenFile("/somefile.txt", kernel::KIOObject::OpenMode::Read).value_or(nullptr) == nullptr);
  REQUIRE(g_testFsState.closeCount == 0);
  g_testFsState.createHandleSucceeds = true;
  auto file = KE_VFS_OpenFile("/somefile.txt", kernel::KIOObject::OpenMode::Read).value_or(nullptr);
  REQUIRE(file != nullptr);
  KE_VFS_CloseFile(file);
  REQUIRE(g_testFsState.closeCount == 1);
}

TEST_CASE("VFS tell waits for the cursor lock", "[vfs][cursor-lock]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("cursor_lock");
  REQUIRE(fixture.Mount("/", ""));
  auto file = KE_VFS_OpenFile("/cursor.txt", kernel::KIOObject::OpenMode::Read);
  REQUIRE(file);
  auto &lock = (*file)->mountPoint->fileMutex;
  lock.lock();
  std::atomic<bool> started{false};
  std::atomic<bool> complete{false};
  kernel::KUInt64Result result = kstd::unexpected(kernel::KernelError::Unknown);
  std::thread reader([&] {
    started = true;
    result = KE_VFS_TellFile(*file);
    complete = true;
  });
  while (!started.load()) std::this_thread::yield();
  std::this_thread::yield();
  REQUIRE_FALSE(complete.load());
  lock.unlock();
  reader.join();
  REQUIRE(complete.load());
  REQUIRE(result);
  REQUIRE(*result == 0);
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));
}

namespace {
size_t fatStreamReads = 0;
size_t fatStreamWrites = 0;
size_t failFatWrite = 0;

kstd::error_code CountFatStreamRead(const kernel::KDevicePtr<kernel::KDevice> &device,
                                    uint64_t offset, kstd::span<uint8_t> buffer, size_t &transferred) {
  ++fatStreamReads;
  return diskfake::Read(device, offset, buffer, transferred);
}

kstd::error_code FailFatStreamWrite(const kernel::KDevicePtr<kernel::KDevice> &device,
                                    uint64_t offset, kstd::span<const uint8_t> buffer,
                                    size_t &transferred) {
  if (++fatStreamWrites == failFatWrite) {
    transferred = 0;
    return kernel::KernelError::DeviceError;
  }
  return diskfake::Write(device, offset, buffer, transferred);
}
}

TEST_CASE("FAT receive files survive close and reopen without replacing entries", "[vfs][fat-stream]") {
  EnsureObjectManagerInitialized();
  static void *module = dlopen(FS_FAT_DRIVER_PATH, RTLD_NOW | RTLD_LOCAL);
  REQUIRE(module);
  using Entry = void (*)(kernel::KObjectPtr<kernel::KDriverObject> &,
                        const kernel::KConfigurationKeyPtr &);
  static const auto entry = reinterpret_cast<Entry>(dlsym(module, "DriverEntry"));
  REQUIRE(entry);
  static auto fatDriver = kernel::CreateKObject<kernel::KDriverObject>("FatReceiveTest").value();
  static const bool registered = [&] {
    entry(fatDriver, {});
    return true;
  }();
  REQUIRE(registered);

  uint32_t sectors = 2880, fatSectors = 9, reserved = 1, bits = 12;
  bool activeSecondFat = false;
  bool invalidActiveFat = false;
  SECTION("FAT12") { sectors = 64; fatSectors = 1; }
  SECTION("FAT12 entry spanning sectors") { sectors = 1000; fatSectors = 3; }
  SECTION("FAT16") { sectors = 10000; fatSectors = 40; bits = 16; }
  SECTION("FAT32") { sectors = 70000; fatSectors = 550; reserved = 32; bits = 32; }
  SECTION("FAT32 active second FAT") {
    sectors = 70000; fatSectors = 550; reserved = 32; bits = 32; activeSecondFat = true;
  }
  SECTION("FAT32 invalid active FAT") {
    sectors = 70000; fatSectors = 550; reserved = 32; bits = 32; invalidActiveFat = true;
  }
  TestFsFixture fixture(bits == 12 ? (sectors == 1000 ? "fat_boundary12" : "fat_receive12")
                                  : bits == 16 ? "fat_receive16"
                                  : activeSecondFat ? "fat_active32"
                                  : invalidActiveFat ? "fat_invalid32" : "fat_receive32",
                        sectors * 512);
  uint8_t boot[512]{};
  const auto put16 = [&](size_t at, uint32_t value) {
    boot[at] = static_cast<uint8_t>(value);
    boot[at + 1] = static_cast<uint8_t>(value >> 8);
  };
  const auto put32 = [&](size_t at, uint32_t value) {
    for (size_t i = 0; i < 4; ++i) boot[at + i] = static_cast<uint8_t>(value >> (8 * i));
  };
  put16(11, 512);
  boot[13] = 1;
  put16(14, reserved);
  boot[16] = 2;
  put16(17, bits == 32 ? 0 : 224);
  put32(32, sectors);
  if (bits == 32) {
    put32(36, fatSectors);
    if (activeSecondFat) put16(40, 0x81);
    if (invalidActiveFat) put16(40, 0x82);
    put32(44, 2);
  } else {
    put16(22, fatSectors);
  }
  boot[510] = 0x55;
  boot[511] = 0xaa;
  REQUIRE_FALSE(fixture.backing.WriteAt(0, boot));
  uint8_t initialFat[12]{};
  const size_t initialSize = bits == 12 ? 3 : bits == 16 ? 4 : 12;
  for (size_t i = 0; i < initialSize; ++i)
    initialFat[i] = bits == 32 && i % 4 == 3 ? 0x0f : 0xff;
  initialFat[0] = 0xf8;
  for (uint32_t copy = 0; copy < 2; ++copy)
    REQUIRE_FALSE(fixture.backing.WriteAt((reserved + copy * fatSectors) * 512,
                                        kstd::span<const uint8_t>(initialFat, initialSize)));
  if (invalidActiveFat) {
    REQUIRE(KE_VFS_Mount(fixture.volume, "FAT", "/", "") == kernel::KernelError::InvalidFormat);
    return;
  }
  if (activeSecondFat) {
    uint8_t links[8] = {3, 0, 0, 0, 0xff, 0xff, 0xff, 0x0f};
    REQUIRE_FALSE(fixture.backing.WriteAt((reserved + fatSectors) * 512 + 8, links));
    const uint32_t dataStart = reserved + 2 * fatSectors;
    uint8_t directory[512];
    for (auto &value : directory) value = 0xe5;
    REQUIRE_FALSE(fixture.backing.WriteAt(dataStart * 512, directory));
    for (auto &value : directory) value = 0;
    __builtin_memcpy(directory, "DATA    BIN", 11);
    directory[11] = 0x20;
    directory[26] = 4;
    directory[28] = 4;
    REQUIRE_FALSE(fixture.backing.WriteAt((dataStart + 1) * 512, directory));
    uint8_t data[512]{};
    __builtin_memcpy(data, "data", 4);
    REQUIRE_FALSE(fixture.backing.WriteAt((dataStart + 2) * 512, data));
    REQUIRE_FALSE(KE_VFS_Mount(fixture.volume, "FAT", "/", ""));
    fixture.mountedAt = "/";
    auto file = KE_VFS_OpenFile("/DATA.BIN", kernel::KIOObject::OpenMode::Read);
    REQUIRE(file);
    uint8_t actual[4]{};
    const auto read = KE_VFS_ReadFile(*file, actual);
    REQUIRE(read);
    REQUIRE(*read == 4);
    REQUIRE(__builtin_memcmp(actual, "data", 4) == 0);
    REQUIRE_FALSE(KE_VFS_CloseFile(*file));
    return;
  }
  if (bits == 16 || (bits == 12 && sectors == 1000)) {
    kstd::array<uint8_t, 1024> occupied{};
    const size_t count = bits == 16 ? occupied.size() : 509;
    for (size_t i = 0; i < count; ++i) occupied[i] = 0xff;
    if (bits == 12) occupied[count - 1] = 0x0f;
    for (uint32_t copy = 0; copy < 2; ++copy)
      REQUIRE_FALSE(fixture.backing.WriteAt((reserved + copy * fatSectors) * 512 +
                                               (bits == 16 ? 4 : 3),
                                           kstd::span<const uint8_t>(occupied.data(), count)));
    fixture.driver->ReadAsync = kernel::io::ReadInline<CountFatStreamRead>;
  }
  const auto mounted = KE_VFS_Mount(fixture.volume, "FAT", "/", "");
  INFO("mount status: " << mounted.value() << ", category: " << mounted.category().name());
  REQUIRE_FALSE(mounted);
  fixture.mountedAt = "/";
  using Mode = kernel::KIOObject::OpenMode;
  const auto create = Mode::ReadWrite | Mode::Create | Mode::Exclusive;
  auto file = KE_VFS_OpenFile("/ALL.BIN", create);
  REQUIRE(file);
  REQUIRE((*file)->vfsNode->size == 0);
  auto duplicate = KE_VFS_OpenFile("/all.bin", create);
  REQUIRE_FALSE(duplicate);
  REQUIRE(duplicate.error() == kernel::KernelError::AlreadyExists);
  auto observer = KE_VFS_OpenFile("/ALL.BIN", Mode::Read);
  REQUIRE(observer);
  REQUIRE((*observer)->vfsNode->size == 0);
  kstd::array<uint8_t, 1800> content{};
  for (size_t i = 0; i < content.size(); ++i) content[i] = static_cast<uint8_t>(i);
  fatStreamReads = 0;
  for (size_t offset = 0; offset < content.size();) {
    const size_t count = kstd::min<size_t>(37, content.size() - offset);
    auto written = KE_VFS_WriteFile(*file, kstd::span<const uint8_t>(content.data() + offset, count));
    REQUIRE(written);
    REQUIRE(*written == count);
    offset += count;
  }
  REQUIRE((*file)->vfsNode->size == content.size());
  REQUIRE((*observer)->vfsNode->size == content.size());
  if (bits == 16 || sectors == 1000) REQUIRE(fatStreamReads < 200);
  REQUIRE_FALSE(KE_VFS_SyncFile(*file));
  REQUIRE_FALSE(KE_VFS_CloseFile(*observer));
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));
  REQUIRE_FALSE(KE_VFS_Unmount("/"));
  REQUIRE_FALSE(KE_VFS_Mount(fixture.volume, "FAT", "/", ""));
  file = KE_VFS_OpenFile("/ALL.BIN", Mode::Read);
  REQUIRE(file);
  REQUIRE((*file)->vfsNode->size == content.size());
  kstd::array<uint8_t, 1800> actual{};
  auto read = KE_VFS_ReadFile(*file, actual);
  REQUIRE(read);
  REQUIRE(*read == content.size());
  for (size_t i = 0; i < content.size(); ++i) REQUIRE(actual[i] == content[i]);

  const auto readAt = [&](uint64_t offset, kstd::span<uint8_t> destination) {
    REQUIRE(KE_VFS_SeekFile(*file, offset).value() == offset);
    const auto result = KE_VFS_ReadFile(*file, destination);
    REQUIRE(result);
    REQUIRE(*result == destination.size());
  };
  kstd::array<uint8_t, 41> sample{};
  readAt(491, sample);
  for (size_t index = 0; index < sample.size(); ++index)
    REQUIRE(sample[index] == content[491 + index]);
  readAt(1010, sample);
  for (size_t index = 0; index < sample.size(); ++index)
    REQUIRE(sample[index] == content[1010 + index]);
  readAt(3, sample);
  readAt(1010, sample);
  REQUIRE(KE_VFS_SeekFileRelative(*file, -7, kernel::VFSSeekOrigin::End).value() ==
          content.size() - 7);
  kstd::array<uint8_t, 20> tail{};
  read = KE_VFS_ReadFile(*file, tail);
  REQUIRE(read);
  REQUIRE(*read == 7);
  REQUIRE(KE_VFS_SeekFile(*file, content.size() + 100));
  for (auto &byte : tail) byte = 0xcc;
  read = KE_VFS_ReadFile(*file, tail);
  REQUIRE(read);
  REQUIRE(*read == 0);
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));

  auto resized = KE_VFS_OpenFile("/RESIZE.BIN", create);
  REQUIRE(resized);
  REQUIRE(KE_VFS_WriteFile(*resized,
      kstd::span<const uint8_t>(content.data(), 700)).value() == 700);
  REQUIRE_FALSE(KE_VFS_SetEndOfFile(*resized, 1200));
  REQUIRE((*resized)->vfsNode->size == 1200);
  REQUIRE(KE_VFS_TellFile(*resized).value() == 700);
  auto resizeReader = KE_VFS_OpenFile("/RESIZE.BIN", Mode::Read);
  REQUIRE(resizeReader);
  REQUIRE((*resizeReader)->vfsNode->size == 1200);
  REQUIRE_FALSE(KE_VFS_SetEndOfFile(*resized, 1200));
  REQUIRE(KE_VFS_SetEndOfFile(*resizeReader, 1200) ==
          kernel::KernelError::AccessDenied);
  kstd::array<uint8_t, 100> extended{};
  REQUIRE(KE_VFS_SeekFile(*resizeReader, 650).value() == 650);
  REQUIRE(KE_VFS_ReadFile(*resizeReader, extended).value() == extended.size());
  for (size_t index = 0; index < 50; ++index)
    REQUIRE(extended[index] == content[650 + index]);
  for (size_t index = 50; index < extended.size(); ++index)
    REQUIRE(extended[index] == 0);
  REQUIRE_FALSE(KE_VFS_SetEndOfFile(*resized, 512));
  REQUIRE((*resizeReader)->vfsNode->size == 512);
  REQUIRE((*resized)->vfsNode->size == 512);
  REQUIRE(KE_VFS_TellFile(*resized).value() == 700);
  REQUIRE_FALSE(KE_VFS_SetEndOfFile(*resized, 0));
  REQUIRE((*resizeReader)->vfsNode->size == 0);
  REQUIRE(KE_VFS_TellFile(*resized).value() == 700);
  REQUIRE_FALSE(KE_VFS_SetEndOfFile(*resized, 1024));
  REQUIRE(KE_VFS_SeekFile(*resizeReader, 0).value() == 0);
  kstd::array<uint8_t, 1024> reservedBytes{};
  for (auto &byte : reservedBytes) byte = 0xff;
  REQUIRE(KE_VFS_ReadFile(*resizeReader, reservedBytes).value() == reservedBytes.size());
  for (const auto byte : reservedBytes) REQUIRE(byte == 0);
  REQUIRE_FALSE(KE_VFS_CloseFile(*resizeReader));
  REQUIRE_FALSE(KE_VFS_CloseFile(*resized));
  resized = KE_VFS_OpenFile("/RESIZE.BIN", Mode::ReadWrite);
  REQUIRE(resized);
  REQUIRE((*resized)->vfsNode->size == 1024);
  REQUIRE_FALSE(KE_VFS_SetEndOfFile(*resized, 1024));
  REQUIRE(KE_VFS_SetEndOfFile(*resized, static_cast<uint64_t>(UINT32_MAX) + 1) ==
          kernel::KernelError::InvalidSize);
  REQUIRE((*resized)->vfsNode->size == 1024);
  REQUIRE(KE_VFS_SeekFile(*resized, 1024).value() == 1024);
  const uint8_t byte = 0xaa;
  const auto appendWrite = KE_VFS_WriteFile(
      *resized, kstd::span<const uint8_t>(&byte, 1));
  REQUIRE(appendWrite);
  REQUIRE(*appendWrite == 1);
  REQUIRE((*resized)->vfsNode->size == 1025);
  REQUIRE(KE_VFS_SeekFile(*resized, 10).value() == 10);
  const auto unsupportedWrite = KE_VFS_WriteFile(
      *resized, kstd::span<const uint8_t>(&byte, 1));
  REQUIRE_FALSE(unsupportedWrite);
  REQUIRE(unsupportedWrite.error() == kernel::KernelError::Unsupported);
  REQUIRE_FALSE(KE_VFS_CloseFile(*resized));
  auto directory = KE_VFS_OpenFile("/", Mode::Write);
  REQUIRE(directory);
  REQUIRE(KE_VFS_SetEndOfFile(*directory, 1) ==
          kernel::KernelError::WrongObjectType);
  REQUIRE_FALSE(KE_VFS_CloseFile(*directory));

  file = KE_VFS_OpenFile("/ALL.BIN", Mode::Read);
  REQUIRE(file);
  auto copy = KE_VFS_OpenFile("/COPY.BIN", create);
  REQUIRE(copy);
  kstd::array<uint8_t, 256> chunk{};
  for (;;) {
    const auto count = KE_VFS_ReadFile(*file, chunk);
    REQUIRE(count);
    if (!*count) break;
    const auto written = KE_VFS_WriteFile(*copy, kstd::span<const uint8_t>(chunk.data(), *count));
    REQUIRE(written);
    REQUIRE(*written == *count);
  }
  REQUIRE_FALSE(KE_VFS_SyncFile(*copy));
  REQUIRE_FALSE(KE_VFS_CloseFile(*copy));
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));
  copy = KE_VFS_OpenFile("/COPY.BIN", Mode::Read);
  REQUIRE(copy);
  read = KE_VFS_ReadFile(*copy, actual);
  REQUIRE(read);
  REQUIRE(*read == content.size());
  for (size_t i = 0; i < content.size(); ++i) REQUIRE(actual[i] == content[i]);
  REQUIRE_FALSE(KE_VFS_CloseFile(*copy));
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/COPY.BIN", {}));
  auto metadata = KE_VFS_OpenFile("/ALL.BIN", Mode::SetBasicInformation);
  REQUIRE(metadata);
  file = KE_VFS_OpenFile("/ALL.BIN", Mode::Read);
  REQUIRE(file);
  const kernel::KVFSBasicInformation basic{
      .attributes = 0x02, .creationTime = 132958711800000000ULL,
      .lastAccessTime = 132958368000000000ULL, .lastWriteTime = 132958711800000000ULL};
  REQUIRE_FALSE(KE_VFS_SetBasicInformation(*metadata, 15, basic));
  REQUIRE((*file)->vfsNode->attributes == 0x02);
  REQUIRE((*file)->vfsNode->lastWriteTime == ((0x54a1u << 16) | 0x4c20u));
  REQUIRE(KE_VFS_SetBasicInformation(*file, 1, basic) == kernel::KernelError::AccessDenied);
  auto invalidTime = basic;
  invalidTime.lastAccessTime |= 1;
  REQUIRE(KE_VFS_SetBasicInformation(*metadata, 4, invalidTime) == kernel::KernelError::InvalidArgument);
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));
  REQUIRE_FALSE(KE_VFS_CloseFile(*metadata));
  file = KE_VFS_OpenFile("/ALL.BIN", Mode::Read);
  REQUIRE(file);
  REQUIRE((*file)->vfsNode->creationTime == ((0x54a1u << 16) | 0x4c20u));
  REQUIRE((*file)->vfsNode->lastAccessTime == 0x54a10000u);
  REQUIRE_FALSE(KE_VFS_CloseFile(*file));

  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::CreateDirectory, "/DEST", {}));
  auto source = KE_VFS_OpenFile("/ALL.BIN", Mode::Rename);
  auto destination = KE_VFS_OpenFile("/DEST", Mode::Rename);
  REQUIRE(source);
  REQUIRE(destination);
  auto conflicting = KE_VFS_OpenFile("/ALL.BIN", Mode::Read);
  REQUIRE(conflicting);
  REQUIRE(KE_VFS_MoveHandle(*source, *destination, "MOVED.BIN", 0) == kernel::KernelError::ResourceConflict);
  REQUIRE_FALSE(KE_VFS_CloseFile(*conflicting));
  REQUIRE(KE_VFS_MoveHandle(*source, *destination, "../BAD", 0) == kernel::KernelError::InvalidArgument);
  REQUIRE_FALSE(KE_VFS_MoveHandle(*source, *destination, "MOVED.BIN", 0));
  REQUIRE_FALSE(KE_VFS_CloseFile(*destination));
  destination = KE_VFS_OpenFile("/", Mode::Rename);
  REQUIRE(destination);
  REQUIRE_FALSE(KE_VFS_MoveHandle(*source, *destination, "ALL.BIN", 0));
  REQUIRE_FALSE(KE_VFS_CloseFile(*source));
  REQUIRE_FALSE(KE_VFS_CloseFile(*destination));
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::CreateDirectory, "/TREE", {}));
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::CreateDirectory, "/TREE/KID", {}));
  source = KE_VFS_OpenFile("/TREE", Mode::Rename);
  destination = KE_VFS_OpenFile("/TREE/KID", Mode::Rename);
  REQUIRE(source);
  REQUIRE(destination);
  REQUIRE(KE_VFS_MoveHandle(*source, *destination, "TREE", 0) == kernel::KernelError::InvalidArgument);
  REQUIRE_FALSE(KE_VFS_CloseFile(*destination));
  destination = KE_VFS_OpenFile("/DEST", Mode::Rename);
  REQUIRE(destination);
  auto child = KE_VFS_OpenFile("/TREE/KID", Mode::Read);
  REQUIRE(child);
  REQUIRE(KE_VFS_MoveHandle(*source, *destination, "TREE", 0) == kernel::KernelError::ResourceConflict);
  REQUIRE_FALSE(KE_VFS_CloseFile(*child));
  auto unrelated = KE_VFS_OpenFile("/ALL.BIN", Mode::Read);
  REQUIRE(unrelated);
  REQUIRE_FALSE(KE_VFS_MoveHandle(*source, *destination, "TREE", 0));
  REQUIRE_FALSE(KE_VFS_CloseFile(*unrelated));
  REQUIRE_FALSE(KE_VFS_CloseFile(*source));
  REQUIRE_FALSE(KE_VFS_CloseFile(*destination));
  child = KE_VFS_OpenFile("/DEST/TREE/KID", Mode::Read);
  REQUIRE(child);
  REQUIRE_FALSE(KE_VFS_CloseFile(*child));
  source = KE_VFS_OpenFile("/DEST/TREE", Mode::Rename);
  destination = KE_VFS_OpenFile("/", Mode::Rename);
  REQUIRE(source);
  REQUIRE(destination);
  REQUIRE_FALSE(KE_VFS_MoveHandle(*source, *destination, "TREE", 0));
  REQUIRE_FALSE(KE_VFS_CloseFile(*source));
  REQUIRE_FALSE(KE_VFS_CloseFile(*destination));
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/TREE/KID", {}));
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/TREE", {}));
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/DEST", {}));
  duplicate = KE_VFS_OpenFile("/ALL.BIN", create);
  REQUIRE_FALSE(duplicate);
  REQUIRE(duplicate.error() == kernel::KernelError::AlreadyExists);
  auto empty = KE_VFS_OpenFile("/EMPTY", create);
  REQUIRE(empty);
  REQUIRE_FALSE(KE_VFS_CloseFile(*empty));
  auto missingParent = KE_VFS_OpenFile("/MISSING/NEW.BIN", create);
  REQUIRE_FALSE(missingParent);
  REQUIRE(missingParent.error() == kernel::KernelError::NotFound);
  auto unsupported = KE_VFS_OpenFile("/BAD.BIN", create | Mode::Truncate);
  REQUIRE_FALSE(unsupported);
  REQUIRE_FALSE(KE_VFS_OpenFile("/BAD.BIN", Mode::Read));
  REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/ALL.BIN", {}));
  REQUIRE_FALSE(KE_VFS_OpenFile("/ALL.BIN", Mode::Read));
  if (bits == 12 && sectors == 64) {
    auto full = KE_VFS_OpenFile("/FULL.BIN", create);
    REQUIRE(full);
    kstd::array<uint8_t, 32768> oversized{};
    const auto written = KE_VFS_WriteFile(*full, oversized);
    REQUIRE_FALSE(written);
    REQUIRE(written.error() == kernel::KernelError::ResourceLimitExceeded);
    REQUIRE_FALSE(KE_VFS_WriteFile(*full, content));
    REQUIRE_FALSE(KE_VFS_CloseFile(*full));
    REQUIRE_FALSE(KE_VFS_OperateFile(kernel::VFSFileOperation::Delete, "/FULL.BIN", {}));
    auto recovered = KE_VFS_OpenFile("/RETRY.BIN", create);
    REQUIRE(recovered);
    REQUIRE(KE_VFS_WriteFile(*recovered, content).value() == content.size());
    REQUIRE_FALSE(KE_VFS_CloseFile(*recovered));
  }

  constexpr size_t failurePoints[] = {1, 3, 4};
  for (size_t index = 0; index < sizeof(failurePoints) / sizeof(failurePoints[0]); ++index) {
    kstd::static_string<16> name;
    kstd::format(name, "/FAIL{}.BIN", index);
    auto faulted = KE_VFS_OpenFile(name, create);
    REQUIRE(faulted);
    fatStreamWrites = 0;
    failFatWrite = failurePoints[index];
    fixture.driver->WriteAsync = kernel::io::WriteInline<FailFatStreamWrite>;
    REQUIRE(KE_VFS_SetEndOfFile(*faulted, 1) ==
            kernel::KernelError::DeviceError);
    fixture.driver->WriteAsync = diskfake::WriteAsync;
    REQUIRE((*faulted)->vfsNode->size == 0);
    REQUIRE_FALSE(KE_VFS_CloseFile(*faulted));
    REQUIRE_FALSE(KE_VFS_Unmount("/"));
    REQUIRE_FALSE(KE_VFS_Mount(fixture.volume, "FAT", "/", ""));
    faulted = KE_VFS_OpenFile(name, Mode::Read);
    REQUIRE(faulted);
    REQUIRE((*faulted)->vfsNode->size == 0);
    REQUIRE_FALSE(KE_VFS_CloseFile(*faulted));
  }

  constexpr size_t truncateFailurePoints[] = {1, 2};
  for (size_t index = 0;
       index < sizeof(truncateFailurePoints) / sizeof(truncateFailurePoints[0]); ++index) {
    kstd::static_string<16> name;
    kstd::format(name, "/TRUNC{}.BIN", index);
    auto truncateFile = KE_VFS_OpenFile(name, create);
    REQUIRE(truncateFile);
    REQUIRE(KE_VFS_WriteFile(*truncateFile, content).value() == content.size());
    REQUIRE_FALSE(KE_VFS_CloseFile(*truncateFile));
    truncateFile = KE_VFS_OpenFile(name, Mode::ReadWrite);
    REQUIRE(truncateFile);
    fatStreamWrites = 0;
    failFatWrite = truncateFailurePoints[index];
    fixture.driver->WriteAsync = kernel::io::WriteInline<FailFatStreamWrite>;
    REQUIRE(KE_VFS_SetEndOfFile(*truncateFile, 0) ==
            kernel::KernelError::DeviceError);
    fixture.driver->WriteAsync = diskfake::WriteAsync;
    const uint64_t expectedSize = index == 0 ? content.size() : 0;
    REQUIRE((*truncateFile)->vfsNode->size == expectedSize);
    REQUIRE_FALSE(KE_VFS_CloseFile(*truncateFile));
    REQUIRE_FALSE(KE_VFS_Unmount("/"));
    REQUIRE_FALSE(KE_VFS_Mount(fixture.volume, "FAT", "/", ""));
    truncateFile = KE_VFS_OpenFile(name, Mode::Read);
    REQUIRE(truncateFile);
    REQUIRE((*truncateFile)->vfsNode->size == expectedSize);
    REQUIRE_FALSE(KE_VFS_CloseFile(*truncateFile));
  }
}

TEST_CASE("KIOObject remains usable across shared handles", "[vfs][io]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("shared_handles");
  REQUIRE(fixture.Mount("/", ""));
  auto file = KE_VFS_OpenFile("/shared.txt", kernel::KIOObject::OpenMode::ReadWrite).value_or(nullptr);
  REQUIRE(file != nullptr);
  kernel::ProcessHandleTable table;
  const auto first = table.Allocate(file, kernel::ProcessHandleTable::HandleAccess::Read,
                                    kernel::ProcessHandleTable::HandleFlags::None).value();
  const auto second = table.Allocate(file, kernel::ProcessHandleTable::HandleAccess::Read,
                                     kernel::ProcessHandleTable::HandleFlags::None).value();
  auto firstObject = table.Lookup(first)->object.As<kernel::KIOObject>();
  auto secondObject = table.Lookup(second)->object.As<kernel::KIOObject>();
  REQUIRE(KE_VFS_SeekFile(firstObject, 17).value() == 17);
  REQUIRE(KE_VFS_TellFile(secondObject).value() == 17);
  firstObject = nullptr;
  secondObject = nullptr;
  auto independent = KE_VFS_OpenFile("/shared.txt", kernel::KIOObject::OpenMode::Read);
  REQUIRE(independent);
  REQUIRE(KE_VFS_TellFile(*independent).value() == 0);
  REQUIRE_FALSE(KE_VFS_CloseFile(*independent));
  const size_t closeBaseline = g_testFsState.closeCount;
  file = nullptr;
  REQUIRE_FALSE(table.Close(first));
  REQUIRE(g_testFsState.closeCount == closeBaseline);
  auto remaining = table.Lookup(second)->object.As<kernel::KIOObject>();
  REQUIRE_FALSE(remaining->isClosed);
  uint8_t buffer[1]{};
  size_t transferred = 0;
  REQUIRE_FALSE(remaining->Read(kstd::span<uint8_t>(buffer, sizeof(buffer)), transferred));
  REQUIRE_FALSE(table.Close(second));
  REQUIRE(g_testFsState.closeCount == closeBaseline);
  remaining = nullptr;
  REQUIRE(g_testFsState.closeCount == closeBaseline + 1);
}

TEST_CASE("VFS distinguishes EOF and short writes from errors", "[vfs][io][kernel-error]") {
  EnsureObjectManagerInitialized();
  TestFsFixture fixture("expected_io");
  REQUIRE(fixture.Mount("/", ""));
  auto opened = KE_VFS_OpenFile("/counts.txt", kernel::KIOObject::OpenMode::ReadWrite);
  REQUIRE(opened);
  const auto &file = *opened;
  uint8_t buffer[8]{};

  fixture.filesystem->ReadHandle = [](const kernel::KObjectPtr<kernel::KVolumeMountObject> &,
                                     const kernel::KVFSNode &, uint64_t,
                                     const kstd::span<uint8_t> &) -> kstd::expected<uint64_t, kstd::error_code> {
    return 0ull;
  };
  auto eof = KE_VFS_ReadFile(file, buffer);
  REQUIRE(eof);
  REQUIRE(*eof == 0);
  REQUIRE(file->offset == 0);

  fixture.filesystem->ReadHandle = [](const kernel::KObjectPtr<kernel::KVolumeMountObject> &,
                                     const kernel::KVFSNode &, uint64_t,
                                     const kstd::span<uint8_t> &) -> kstd::expected<uint64_t, kstd::error_code> {
    return kstd::unexpected(kernel::KernelError::DeviceError);
  };
  auto failed = KE_VFS_ReadFile(file, buffer);
  REQUIRE_FALSE(failed);
  REQUIRE(failed.error() == kernel::KernelError::DeviceError);
  REQUIRE(file->offset == 0);

  fixture.filesystem->WriteHandle = [](const kernel::KObjectPtr<kernel::KVolumeMountObject> &,
                                      const kernel::KVFSNode &, uint64_t,
                                      const kstd::span<const uint8_t> &) -> kstd::expected<uint64_t, kstd::error_code> {
    return 2ull;
  };
  auto shortWrite = KE_VFS_WriteFile(file, buffer);
  REQUIRE(shortWrite);
  REQUIRE(*shortWrite == 2);
  REQUIRE(file->offset == 2);
}
