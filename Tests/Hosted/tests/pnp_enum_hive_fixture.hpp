#pragma once

// Mounts a file-backed volume and registers an empty LocalMachine hive with
// CurrentControlSet -> ControlSet001 and an Enum key, so tests can create
// per-instance Enum entries (Service, LogConf, Device Parameters).

#include <catch2/catch_test_macros.hpp>

#include <kernel/configuration_manager.hpp>
#include <kernel/kobject/KConfigurationRoot.hpp>
#include <kernel/vfs.hpp>

#include <cstdio>

#include "configuration_manager_io.hpp"
#include "fake_disk.hpp"
#include "fake_disk_file_backend.hpp"
#include "ob_test_support.hpp"

namespace {
kstd::error_code EnumFs_Mount(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, const kstd::string_view &) {
  return {};
}
kstd::error_code EnumFs_Root(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, kernel::KVFSNode &out) {
  out.type = kernel::VFSNodeType::Directory;
  out.size = 0;
  return {};
}
kstd::error_code EnumFs_Lookup(const kernel::KObjectPtr<kernel::KVolumeMountObject> &, const kernel::KVFSNode &,
                               kstd::string_view name, kernel::KVFSNode &out) {
  out.type = (name == "System" || name == "Config") ? kernel::VFSNodeType::Directory : kernel::VFSNodeType::File;
  out.size = 0;
  return {};
}
kstd::error_code EnumFs_CreateHandle(const kernel::KObjectPtr<kernel::KVolumeMountObject> &,
                                     kernel::KVFSNode &, kernel::KIOObject::OpenMode) {
  return {};
}
kstd::expected<uint64_t, kstd::error_code> EnumFs_Read(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount,
                                                       const kernel::KVFSNode &, uint64_t offset,
                                                       const kstd::span<uint8_t> &buf) {
  size_t transferred = 0;
  if (const auto status = KE_IO_ReadDevice(mount->volume, offset, buf, transferred); status)
    return kstd::unexpected(status);
  return transferred;
}
kstd::expected<uint64_t, kstd::error_code> EnumFs_Write(const kernel::KObjectPtr<kernel::KVolumeMountObject> &mount,
                                                        const kernel::KVFSNode &, uint64_t offset,
                                                        const kstd::span<const uint8_t> &buf) {
  size_t transferred = 0;
  if (const auto status = KE_IO_WriteDevice(mount->volume, offset, buf, transferred); status)
    return kstd::unexpected(status);
  return transferred;
}

kstd::static_string<128> MakeEnumTempPath(const char *tag) {
  kstd::static_string<128> path;
  kstd::format(path, "undos_pnp_enum_{}.img", tag);
  return path;
}

struct PnpEnumHiveFixture {
  explicit PnpEnumHiveFixture(const char *tag)
      : imagePath(MakeEnumTempPath(tag)),
        backing(kstd::string_view(imagePath)) {
    EnsureObjectManagerInitialized();
    REQUIRE_FALSE(backing.Resize(128 * 1024));

    if (const auto existing = KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(KE_OB_GetVFSDirectory(), "/")) {
      while (existing->openFiles) {
        kernel::KObjectPtr<kernel::KIOObject> f(existing->openFiles);
        if (KE_VFS_CloseFile(f)) break;
      }
      KE_OB_RemoveObject(KE_OB_GetVFSDirectory(), existing);
    }

    driver = kernel::CreateKObject<kernel::KDriverObject>("PnpEnumFsDriver").value();
    driver->ReadAsync = diskfake::ReadAsync;
    driver->WriteAsync = diskfake::WriteAsync;

    kstd::static_string<64> volName;
    kstd::format(volName, "PnpEnumVol_{}", tag);
    volume = KE_IO_CreateDeviceWithContext<diskfake::FakeDiskContext>(driver, volName, kernel::device_type::Disk).value();
    KE_IO_GetDeviceContext<diskfake::FakeDiskContext>(volume)->backing = &backing;

    kstd::static_string<64> fsName;
    kstd::format(fsName, "PnpEnumFs_{}", tag);
    fs = KE_VFS_RegisterFilesystemDriver(driver, fsName).value();
    fs->MountVolume = EnumFs_Mount;
    fs->GetRootNode = EnumFs_Root;
    fs->Lookup = EnumFs_Lookup;
    fs->CreateHandle = EnumFs_CreateHandle;
    fs->ReadHandle = EnumFs_Read;
    fs->WriteHandle = EnumFs_Write;
    REQUIRE_FALSE(KE_VFS_Mount(volume, fsName, "/", ""));

    if (const auto existingHive = KE_OB_FindDirectChildOfType<kernel::KConfigurationRoot>(
            KE_OB_GetConfigDirectory(), "LocalMachine")) {
      KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), existingHive);
    }
    const auto hive = KE_CM_RegisterHive("LocalMachine", "/System/Config/MACHI").value();
    auto file = KE_VFS_OpenFile(hive->filePath, kernel::KIOObject::OpenMode::ReadWrite).value();
    REQUIRE_FALSE(kernel::configuration_manager_io::FormatEmptyConfigurationFile(file));
    REQUIRE_FALSE(KE_VFS_CloseFile(file));

    root = KE_CM_OpenRoot("LocalMachine").value();
    auto cs001 = KE_CM_CreateKey(root, "ControlSet001", kernel::KConfigurationKeyAccess::ReadWrite).value();
    auto ccs = KE_CM_CreateKey(
        root,
        "CurrentControlSet",
        kernel::KConfigurationKeyAccess::ReadWrite |
            kernel::KConfigurationKeyAccess::OpenLink |
            kernel::KConfigurationKeyAccess::Volatile).value();
    REQUIRE_FALSE(KE_CM_SetKeyValueSymlink(ccs, "/ControlSet001"));
    enumKey = KE_CM_CreateKey(cs001, "Enum", kernel::KConfigurationKeyAccess::ReadWrite).value();
  }

  ~PnpEnumHiveFixture() {
    enumKey = nullptr;
    root = nullptr;
    if (const auto existingHive = KE_OB_FindDirectChildOfType<kernel::KConfigurationRoot>(
            KE_OB_GetConfigDirectory(), "LocalMachine")) {
      KE_OB_RemoveObject(KE_OB_GetConfigDirectory(), existingHive);
    }
    if (const auto mount = KE_OB_FindDirectChildOfType<kernel::KVolumeMountObject>(KE_OB_GetVFSDirectory(), "/")) {
      while (mount->openFiles) {
        kernel::KObjectPtr<kernel::KIOObject> f(mount->openFiles);
        if (KE_VFS_CloseFile(f)) break;
      }
      KE_OB_RemoveObject(KE_OB_GetVFSDirectory(), mount);
    }
    std::remove(imagePath.data());
  }

  void SetString(const kernel::KConfigurationKeyPtr &parent, const char *name, const char *value) {
    auto key = KE_CM_CreateKey(parent, name, kernel::KConfigurationKeyAccess::ReadWrite).value();
    REQUIRE_FALSE(KE_CM_SetKeyValueString(key, value));
  }

  kstd::static_string<128> imagePath;
  diskfake::FileBackingStore backing;
  kernel::KObjectPtr<kernel::KDriverObject> driver;
  kernel::KDevicePtr<kernel::KDevice> volume;
  kernel::KObjectPtr<kernel::KFilesystemObject> fs;
  kernel::KConfigurationKeyPtr root;
  kernel::KConfigurationKeyPtr enumKey;
};
}// namespace
