#include <catch2/catch_test_macros.hpp>

extern "C" {
#include "../../../boot/Stage15/multiboot2.h"
}

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {
class InfoBuilder {
 public:
  InfoBuilder() : bytes_(8, 0) {}

  void AddCommandLine(const std::string &command_line) {
    std::vector<std::uint8_t> payload(command_line.begin(), command_line.end());
    payload.push_back(0);
    AddTag(1, payload);
  }

  void AddModule(std::uint32_t start, std::uint32_t end,
                 const std::string &command_line) {
    std::vector<std::uint8_t> payload;
    Append32(payload, start);
    Append32(payload, end);
    payload.insert(payload.end(), command_line.begin(), command_line.end());
    payload.push_back(0);
    AddTag(3, payload);
  }

  void AddMemoryMap(const std::vector<std::uint64_t> &entries) {
    std::vector<std::uint8_t> payload;
    Append32(payload, 24);
    Append32(payload, 0);
    for (std::size_t i = 0; i < entries.size(); i += 4) {
      Append64(payload, entries[i]);
      Append64(payload, entries[i + 1]);
      Append32(payload, static_cast<std::uint32_t>(entries[i + 2]));
      Append32(payload, 0);
    }
    AddTag(6, payload);
  }

  void AddMalformedMemoryMap(std::uint32_t entry_size) {
    std::vector<std::uint8_t> payload;
    Append32(payload, entry_size);
    Append32(payload, 0);
    AddTag(6, payload);
  }

  std::vector<std::uint8_t> Finish() {
    AddTag(0, {});
    Put32(bytes_, 0, static_cast<std::uint32_t>(bytes_.size()));
    return bytes_;
  }

  static void Put32(std::vector<std::uint8_t> &bytes, std::size_t offset,
                    std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
      bytes[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
  }

 private:
  static void Append32(std::vector<std::uint8_t> &bytes,
                       std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
      bytes.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
  }

  static void Append64(std::vector<std::uint8_t> &bytes,
                       std::uint64_t value) {
    Append32(bytes, static_cast<std::uint32_t>(value));
    Append32(bytes, static_cast<std::uint32_t>(value >> 32));
  }

  void AddTag(std::uint32_t type, const std::vector<std::uint8_t> &payload) {
    const auto tag_start = bytes_.size();
    Append32(bytes_, type);
    Append32(bytes_, static_cast<std::uint32_t>(8 + payload.size()));
    bytes_.insert(bytes_.end(), payload.begin(), payload.end());
    while ((bytes_.size() - tag_start) % 8 != 0)
      bytes_.push_back(0);
  }

  std::vector<std::uint8_t> bytes_;
};

std::vector<std::uint8_t> ValidInfo() {
  InfoBuilder builder;
  builder.AddCommandLine("CMDLINE=12 root=UUID=3937-4D14");
  builder.AddModule(0x02000000, 0x02001000, "kernel");
  builder.AddModule(0x02001000, 0x02002000, "hal");
  builder.AddModule(0x02002000, 0x02003000, "optional initrd");
  builder.AddMemoryMap({0x00100000, 0x1ff00000, 1, 0});
  return builder.Finish();
}

udl_mb2_error Parse(const std::vector<std::uint8_t> &bytes,
                    udl_mb2_info &result,
                    std::uint32_t information_address = 0x00180000) {
  return udl_mb2_parse_info(UDL_MB2_BOOT_MAGIC, information_address,
                            bytes.data(), bytes.size(), &result);
}
}

TEST_CASE("Multiboot2 parser selects explicitly named modules") {
  const auto bytes = ValidInfo();
  udl_mb2_info result{};

  REQUIRE(Parse(bytes, result) == UDL_MB2_OK);
  REQUIRE(result.module_count == 3);
  REQUIRE(result.kernel_module == 0);
  REQUIRE(result.hal_module == 1);
  REQUIRE(result.memory_region_count == 1);
  REQUIRE(result.memory_regions[0].base == 0x00100000);
  REQUIRE(result.memory_regions[0].length == 0x1ff00000);
  REQUIRE(std::string(result.command_line) ==
          "CMDLINE=12 root=UUID=3937-4D14");
  REQUIRE(std::string(result.modules[result.hal_module].command_line) == "hal");
}

TEST_CASE("Multiboot2 parser rejects invalid magic and information bounds") {
  const auto bytes = ValidInfo();
  udl_mb2_info result{};

  REQUIRE(udl_mb2_parse_info(0, 0x00180000, bytes.data(), bytes.size(),
                             &result) == UDL_MB2_BAD_MAGIC);
  REQUIRE(udl_mb2_parse_info(UDL_MB2_BOOT_MAGIC, 0x00180000, bytes.data(),
                             bytes.size() - 1, &result) == UDL_MB2_BAD_INFO);
  REQUIRE(udl_mb2_parse_info(UDL_MB2_BOOT_MAGIC, 0x00180001, bytes.data(),
                             bytes.size(), &result) == UDL_MB2_BAD_INFO);
  REQUIRE(udl_mb2_parse_info(UDL_MB2_BOOT_MAGIC, 0x20000000 - 8,
                             bytes.data(), bytes.size(),
                             &result) == UDL_MB2_BAD_INFO);
}

TEST_CASE("Multiboot2 parser rejects missing and duplicate required inputs") {
  InfoBuilder missing_hal;
  missing_hal.AddModule(0x02000000, 0x02001000, "kernel");
  missing_hal.AddMemoryMap({0x00100000, 0x1ff00000, 1, 0});
  const auto missing = missing_hal.Finish();

  InfoBuilder duplicate_kernel;
  duplicate_kernel.AddModule(0x02000000, 0x02001000, "kernel");
  duplicate_kernel.AddModule(0x02001000, 0x02002000, "kernel extra");
  duplicate_kernel.AddModule(0x02002000, 0x02003000, "hal");
  duplicate_kernel.AddMemoryMap({0x00100000, 0x1ff00000, 1, 0});
  const auto duplicate = duplicate_kernel.Finish();

  udl_mb2_info result{};
  REQUIRE(Parse(missing, result) == UDL_MB2_MISSING_INPUT);
  REQUIRE(Parse(duplicate, result) == UDL_MB2_DUPLICATE_TAG);
}

TEST_CASE("Multiboot2 parser rejects overlapping modules and metadata") {
  InfoBuilder overlapping_modules;
  overlapping_modules.AddModule(0x02000000, 0x02002000, "kernel");
  overlapping_modules.AddModule(0x02001000, 0x02003000, "hal");
  overlapping_modules.AddMemoryMap({0x00100000, 0x1ff00000, 1, 0});
  const auto overlap = overlapping_modules.Finish();

  const auto valid = ValidInfo();
  udl_mb2_info result{};
  REQUIRE(Parse(overlap, result) == UDL_MB2_BAD_MODULE);
  REQUIRE(Parse(valid, result, 0x02000000) == UDL_MB2_BAD_MODULE);
}

TEST_CASE("Multiboot2 parser rejects malformed memory-map tags") {
  InfoBuilder malformed;
  malformed.AddModule(0x02000000, 0x02001000, "kernel");
  malformed.AddModule(0x02001000, 0x02002000, "hal");
  malformed.AddMalformedMemoryMap(0);
  const auto bytes = malformed.Finish();

  udl_mb2_info result{};
  REQUIRE(Parse(bytes, result) == UDL_MB2_BAD_TAG);
}