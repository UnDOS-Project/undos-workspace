#pragma once

#include <vector.hpp>

namespace pcf_fixture {

using Buffer = kstd::vector<uint8_t>;

constexpr uint32_t BitmapTable = 8;
constexpr uint32_t MetricsTable = 4;
constexpr uint32_t PropertiesTable = 1;
constexpr uint32_t BdfAcceleratorsTable = 0x100;
constexpr uint32_t EncodingTable = 32;

inline void write16(Buffer &bytes, size_t at, uint32_t value, bool big) {
  bytes[at + (big ? 0 : 1)] = static_cast<uint8_t>(value >> 8);
  bytes[at + (big ? 1 : 0)] = static_cast<uint8_t>(value);
}

inline void write32(Buffer &bytes, size_t at, uint32_t value, bool big) {
  for (uint32_t i = 0; i < 4; ++i)
    bytes[at + (big ? 3 - i : i)] = static_cast<uint8_t>(value >> (i * 8));
}

inline void append16(Buffer &bytes, uint32_t value, bool big) {
  const size_t at = bytes.size();
  bytes.resize(at + 2);
  write16(bytes, at, value, big);
}

inline void append32(Buffer &bytes, uint32_t value, bool big) {
  const size_t at = bytes.size();
  bytes.resize(at + 4);
  write32(bytes, at, value, big);
}

inline void append_string(Buffer &bytes, const char *text) {
  while (*text) bytes.push_back(static_cast<uint8_t>(*text++));
  bytes.push_back(0);
}

struct Table {
  uint32_t type;
  Buffer bytes;
};

struct Fixture {
  uint32_t format{0};
  bool compressedMetrics{false};
  kstd::vector<Table> tables;

  explicit Fixture(uint32_t bitmapFormat = 0, bool compressed = false)
      : format(bitmapFormat), compressedMetrics(compressed) {
    build_metrics();
    build_bitmaps();
    build_properties();
    build_encoding();
  }

  void build_metrics() {
    Buffer bytes(4);
    write32(bytes, 0, compressedMetrics ? 0x100 : format, false);
    if (compressedMetrics) {
      append16(bytes, 3, false);
      const int8_t records[][5] = {{0, 3, 5, 3, 1}, {-1, 3, 5, 3, 1}, {0, 5, 6, 2, 1}};
      for (const auto &record : records)
        for (const auto value : record) bytes.push_back(static_cast<uint8_t>(value + 128));
    } else {
      append32(bytes, 3, (format & 4) != 0);
      const int16_t records[][5] = {{0, 3, 5, 3, 1}, {-1, 3, 5, 3, 1}, {0, 5, 6, 2, 1}};
      for (const auto &record : records) {
        for (const auto value : record) append16(bytes, static_cast<uint16_t>(value), (format & 4) != 0);
        append16(bytes, 0, (format & 4) != 0);
      }
    }
    add(MetricsTable, static_cast<Buffer &&>(bytes));
  }

  void build_bitmaps() {
    Buffer bytes(8 + 3 * 4 + 16);
    const bool big = (format & 4) != 0;
    write32(bytes, 0, format, false);
    write32(bytes, 4, 3, big);
    const uint32_t pad = 1u << (format & 3);
    uint32_t sizes[4]{};
    const uint32_t heights[] = {4, 4, 3};
    const uint32_t widths[] = {3, 4, 5};
    for (uint32_t padIndex = 0; padIndex < 4; ++padIndex) {
      const uint32_t rowPad = 1u << padIndex;
      for (uint32_t g = 0; g < 3; ++g) {
        const uint32_t rowBytes = ((widths[g] + rowPad * 8 - 1) / (rowPad * 8)) * rowPad;
        sizes[padIndex] += rowBytes * heights[g];
      }
    }
    uint32_t offsets[3]{};
    uint32_t glyphSizes[3]{};
    for (uint32_t g = 0; g < 3; ++g) {
      const uint32_t rowBytes = ((widths[g] + pad * 8 - 1) / (pad * 8)) * pad;
      glyphSizes[g] = rowBytes * heights[g];
    }
    for (uint32_t i = 1; i < 3; ++i) offsets[i] = offsets[i - 1] + glyphSizes[i - 1];
    for (uint32_t i = 0; i < 3; ++i) write32(bytes, 8 + i * 4, offsets[i], big);
    for (uint32_t i = 0; i < 4; ++i) write32(bytes, 20 + i * 4, sizes[i], big);
    const uint8_t rows[][4] = {
        {0x05, 0x02, 0x07, 0x00},
        {0x09, 0x06, 0x0f, 0x09},
        {0x15, 0x0a, 0x1f, 0x00},
    };
    Buffer image;
    for (uint32_t g = 0; g < 3; ++g) {
      const uint32_t rowBytes = ((widths[g] + pad * 8 - 1) / (pad * 8)) * pad;
      for (uint32_t row = 0; row < heights[g]; ++row) {
        uint8_t value = rows[g][row];
        uint8_t canonical = 0;
        for (uint32_t bit = 0; bit < widths[g]; ++bit)
          if (value & (1u << bit)) canonical |= static_cast<uint8_t>(0x80u >> bit);
        if (!(format & 8)) {
          value = 0;
          for (uint32_t bit = 0; bit < 8; ++bit)
            if (canonical & (0x80u >> bit)) value |= static_cast<uint8_t>(1u << bit);
        } else {
          value = canonical;
        }
        image.push_back(value);
        for (uint32_t i = 1; i < rowBytes; ++i) image.push_back(0);
      }
    }
    const uint32_t scanUnit = 1u << ((format & 0x30) >> 4);
    if (((format & 4) != 0) != ((format & 8) != 0)) {
      for (uint32_t at = 0; at < image.size(); at += scanUnit)
        for (uint32_t i = 0; i < scanUnit / 2; ++i) {
          const uint8_t value = image[at + i];
          image[at + i] = image[at + scanUnit - 1 - i];
          image[at + scanUnit - 1 - i] = value;
        }
    }
    for (const auto byte : image) bytes.push_back(byte);
    add(BitmapTable, static_cast<Buffer &&>(bytes));
  }

  void build_properties() {
    Buffer strings;
    const char *names[] = {"PIXEL_SIZE", "FONT_ASCENT", "FONT_DESCENT",
                           "CHARSET_REGISTRY", "CHARSET_ENCODING"};
    const char *values[] = {"", "", "", "ISO10646", "1"};
    uint32_t nameOffsets[5]{}, valueOffsets[5]{};
    for (uint32_t i = 0; i < 5; ++i) {
      nameOffsets[i] = static_cast<uint32_t>(strings.size());
      append_string(strings, names[i]);
      if (i >= 3) {
        valueOffsets[i] = static_cast<uint32_t>(strings.size());
        append_string(strings, values[i]);
      }
    }
    Buffer bytes(8);
    write32(bytes, 0, format, false);
    write32(bytes, 4, 5, (format & 4) != 0);
    for (uint32_t i = 0; i < 5; ++i) {
      const size_t at = bytes.size();
      bytes.resize(at + 9);
      write32(bytes, at, nameOffsets[i], (format & 4) != 0);
      bytes[at + 4] = i >= 3 ? 1 : 0;
      const uint32_t value = i == 0 ? 12 : i == 1 ? 9 : i == 2 ? 3 : valueOffsets[i];
      write32(bytes, at + 5, value, (format & 4) != 0);
    }
    while (bytes.size() & 3) bytes.push_back(0);
    append32(bytes, static_cast<uint32_t>(strings.size()), (format & 4) != 0);
    for (const auto byte : strings) bytes.push_back(byte);
    while (bytes.size() & 3) bytes.push_back(0);
    add(PropertiesTable, static_cast<Buffer &&>(bytes));
  }

  void build_encoding() {
    Buffer bytes(14);
    const bool big = (format & 4) != 0;
    write32(bytes, 0, format, false);
    write16(bytes, 4, 0x41, big);
    write16(bytes, 6, 0x42, big);
    write16(bytes, 8, 0, big);
    write16(bytes, 10, 0, big);
    write16(bytes, 12, 0xffff, big);
    append16(bytes, 1, big);
    append16(bytes, 2, big);
    add(EncodingTable, static_cast<Buffer &&>(bytes));
  }

  Table &add(uint32_t type, Buffer &&bytes) {
    tables.push_back({type, static_cast<Buffer &&>(bytes)});
    return tables[tables.size() - 1];
  }

  Buffer &get(uint32_t type) {
    for (auto &table : tables)
      if (table.type == type) return table.bytes;
    return tables[0].bytes;
  }

  Buffer build() const {
    Buffer file(8 + tables.size() * 16);
    write32(file, 0, 0x70636601, false);
    write32(file, 4, static_cast<uint32_t>(tables.size()), false);
    for (size_t i = 0; i < tables.size(); ++i) {
      while (file.size() & 3) file.push_back(0);
      const uint32_t offset = static_cast<uint32_t>(file.size());
      const size_t entry = 8 + i * 16;
      write32(file, entry, tables[i].type, false);
      write32(file, entry + 4, format, false);
      write32(file, entry + 8, static_cast<uint32_t>(tables[i].bytes.size()), false);
      write32(file, entry + 12, offset, false);
      for (const auto byte : tables[i].bytes) file.push_back(byte);
    }
    return file;
  }
};

} // namespace pcf_fixture
