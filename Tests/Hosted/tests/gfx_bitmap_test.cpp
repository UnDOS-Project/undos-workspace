#include "../../../drivers/gfx_vga/vga_palette.hpp"
#include <Kernel.hpp>
#include <kernel/gfx.hpp>
#include "gfx/bitmap_font.hpp"
#include <catch2/generators/catch_generators.hpp>
#include <catch2/catch_test_macros.hpp>
#include <gfx/detail/raster_helpers.hpp>
#include <gfx/detail/software_surface.hpp>
#include "gfx/process_state.hpp"
#include "gfx/screen_internal.hpp"
#include <kernel/gfx/region.hpp>
#include <kernel/gfx/screen.hpp>
#include <kernel/kobject/KProcessObject.hpp>
#include <kernel/kobject/KThreadObject.hpp>
#include <syscalls/syscalls.hpp>
#include <kernel/kobject/KMemoryBackingObject.hpp>
#include <kernel/kobject/KSurface.hpp>
#include <kernel/object_manager.hpp>
#include <kernel/virtual_memory.hpp>
#include <cstdio>

#include "ob_test_support.hpp"
#include "sched_test_hooks.hpp"

namespace {
struct TextCanvas {
  uint8_t pixels[24 * 20]{};
  size_t calls = 0;
  void draw(int64_t x, int64_t y, const char *text, size_t length, bool opaque) {
    kernel::gfx::DrawBitmapText(x, y, text, length, 15, 7, opaque,
        [&](int64_t left, int64_t top, int64_t right, int64_t bottom, uint32_t color) {
          ++calls;
          if (left < 2) left = 2;
          if (top < 1) top = 1;
          if (right > 22) right = 22;
          if (bottom > 18) bottom = 18;
          for (int64_t row = top; row < bottom; ++row)
            for (int64_t col = left; col < right; ++col) pixels[row * 24 + col] = static_cast<uint8_t>(color);
        });
  }
};
}

TEST_CASE("Original fixed font exposes matching metrics and bounded repertoire", "[gfx][font]") {
  using namespace kernel::gfx;
  STATIC_REQUIRE(kFontCellWidth == 8);
  STATIC_REQUIRE(kFontCellHeight == kFontAscent + kFontDescent);
  STATIC_REQUIRE(BitmapTextWidth(0) == 0);
  STATIC_REQUIRE(BitmapTextWidth(3) == 24);
  for (uint32_t row = 0; row < 7; ++row) {
    REQUIRE(BitmapGlyphRow(0xff, row) == BitmapGlyphRow('?', row));
    REQUIRE(BitmapGlyphRow('\n', row) == BitmapGlyphRow('?', row));
    REQUIRE(BitmapGlyphRow(' ', row) == 0);
  }
  REQUIRE(BitmapGlyphRow('A', 7) == 0);
  REQUIRE(BitmapGlyphRow('A', 0) != BitmapGlyphRow('a', 0));
}

TEST_CASE("Bitmap text emits clipped runs and transparent spacing", "[gfx][font]") {
  TextCanvas empty;
  empty.draw(0, 0, "", 0, true);
  REQUIRE(empty.calls == 0);
  TextCanvas transparent;
  transparent.draw(-2, -2, "AB?", 3, false);
  TextCanvas opaque;
  opaque.draw(-2, -2, "AB?", 3, true);
  bool sawInk = false;
  bool sawBackground = false;
  for (int row = 0; row < 20; ++row) {
    for (int col = 0; col < 24; ++col) {
      const int i = row * 24 + col;
      if (col < 2 || col >= 22 || row < 1 || row >= 18) {
        REQUIRE(opaque.pixels[i] == 0);
        REQUIRE(transparent.pixels[i] == 0);
      }
      if (transparent.pixels[i] == 15) {
        sawInk = true;
        REQUIRE(opaque.pixels[i] == 15);
      }
      if (opaque.pixels[i] == 7) {
        sawBackground = true;
        REQUIRE(transparent.pixels[i] == 0);
      }
    }
  }
  REQUIRE(sawInk);
  REQUIRE(sawBackground);
}

TEST_CASE("Bitmap glyph placement advances exactly one 8x16 cell", "[gfx][font]") {
  TextCanvas pair;
  pair.draw(2, 1, "AA", 2, false);
  for (int y = 1; y < 17; ++y)
    for (int x = 2; x < 10; ++x) REQUIRE(pair.pixels[y * 24 + x] == pair.pixels[y * 24 + x + 8]);
  TextCanvas fallback;
  fallback.draw(2, 1, "\xff", 1, false);
  TextCanvas question;
  question.draw(2, 1, "?", 1, false);
  for (size_t i = 0; i < sizeof(fallback.pixels); ++i) REQUIRE(fallback.pixels[i] == question.pixels[i]);
}

TEST_CASE("Palette16 matches USER colors and packed channel layouts", "[gfx][palette]") {
  using namespace kernel::gfx;
  STATIC_REQUIRE(Palette16Rgb(0) == 0);
  STATIC_REQUIRE(Palette16Rgb(1) == 0x000080);
  STATIC_REQUIRE(Palette16Rgb(7) == 0xc0c0c0);
  STATIC_REQUIRE(Palette16Rgb(15) == 0xffffff);
  STATIC_REQUIRE(RgbTo555(0xff0000) == 0x7c00);
  STATIC_REQUIRE(RgbTo565(0xff0000) == 0xf800);
  STATIC_REQUIRE(RgbTo565(0x00ff00) == 0x07e0);
  for (uint32_t i = 0; i < 16; ++i) REQUIRE(RgbToPalette16(Palette16Rgb(i)) == i);
}

TEST_CASE("Indexed RAM blits honor DIB palettes and bottom-up rows",
          "[gfx][bitmap][dib]") {
  EnsureObjectManagerInitialized();
  static unsigned counter = 0;
  const unsigned id = ++counter;
  char sourceName[40], destinationName[40], sourceBackingName[40],
      destinationBackingName[40];
  snprintf(sourceName, sizeof(sourceName), "DibSource%u", id);
  snprintf(destinationName, sizeof(destinationName), "DibDestination%u", id);
  snprintf(sourceBackingName, sizeof(sourceBackingName), "DibSourceBacking%u", id);
  snprintf(destinationBackingName, sizeof(destinationBackingName),
           "DibDestinationBacking%u", id);

  uint8_t sourceBytes[8] = {200, 201, 0, 0, 1, 2, 0, 0};
  uint8_t destinationBytes[16]{};
  auto source = kernel::CreateKObject<kernel::KSurface>(sourceName).value();
  auto destination =
      kernel::CreateKObject<kernel::KSurface>(destinationName).value();
  auto sourceBacking =
      kernel::CreateKObject<kernel::KMemoryBackingObject>(sourceBackingName).value();
  auto destinationBacking = kernel::CreateKObject<kernel::KMemoryBackingObject>(
      destinationBackingName).value();
  sourceBacking->directAddress = kernel::VirtualAddress::from_ptr(sourceBytes);
  sourceBacking->size = sizeof(sourceBytes);
  destinationBacking->directAddress =
      kernel::VirtualAddress::from_ptr(destinationBytes);
  destinationBacking->size = sizeof(destinationBytes);
  source->backing = sourceBacking;
  destination->backing = destinationBacking;
  source->width = destination->width = 2;
  source->height = destination->height = 2;
  source->pitch = -4;
  destination->pitch = 8;
  source->bpp = 8;
  source->pixelFormat = kernel::PixelFormat::INDEX8;
  source->dibSection = true;
  destination->bpp = 32;
  destination->pixelFormat = kernel::PixelFormat::ARGB32;
  source->palette.rgb[1] = 0x009b472d;
  source->palette.rgb[2] = 0x0036c252;
  source->palette.rgb[200] = 0x00e15a19;
  source->palette.rgb[201] = 0x004eb7d3;

  REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 2, 2,
                                      kernel::RasterOp::SRCCOPY));
  REQUIRE(destinationBytes[0] == 0x2d);
  REQUIRE(destinationBytes[1] == 0x47);
  REQUIRE(destinationBytes[2] == 0x9b);
  REQUIRE(destinationBytes[4] == 0x52);
  REQUIRE(destinationBytes[5] == 0xc2);
  REQUIRE(destinationBytes[6] == 0x36);
  REQUIRE(destinationBytes[8] == 0x19);
  REQUIRE(destinationBytes[9] == 0x5a);
  REQUIRE(destinationBytes[10] == 0xe1);
  REQUIRE(destinationBytes[12] == 0xd3);
  REQUIRE(destinationBytes[13] == 0xb7);
  REQUIRE(destinationBytes[14] == 0x4e);
  REQUIRE(destinationBytes[3] == 0xff);
  REQUIRE(destinationBytes[11] == 0xff);
}

TEST_CASE("Indexed BitBlt translates differing color representations",
          "[gfx][bitmap][dib]") {
  EnsureObjectManagerInitialized();
  uint8_t sourceBytes[12] = {200, 201, 200, 7, 201, 200, 201, 7, 0, 0, 0, 0};
  uint8_t destinationBytes[12]{};
  auto source = kernel::CreateKObject<kernel::KSurface>("IndexedBltSource").value();
  auto destination = kernel::CreateKObject<kernel::KSurface>("IndexedBltDestination").value();
  auto sourceBacking =
      kernel::CreateKObject<kernel::KMemoryBackingObject>("IndexedBltSourceBacking").value();
  auto destinationBacking =
      kernel::CreateKObject<kernel::KMemoryBackingObject>("IndexedBltDestinationBacking").value();
  sourceBacking->directAddress = kernel::VirtualAddress::from_ptr(sourceBytes);
  sourceBacking->size = sizeof(sourceBytes);
  destinationBacking->directAddress = kernel::VirtualAddress::from_ptr(destinationBytes);
  destinationBacking->size = sizeof(destinationBytes);
  source->backing = sourceBacking;
  destination->backing = destinationBacking;
  source->width = destination->width = 4;
  source->height = destination->height = 3;
  source->pitch = destination->pitch = 4;
  source->bpp = destination->bpp = 8;
  source->pixelFormat = destination->pixelFormat = kernel::PixelFormat::INDEX8;
  source->dibSection = destination->dibSection = true;
  source->palette.rgb[200] = 0xaa0000;
  source->palette.rgb[201] = 0x0000aa;

  SECTION("matching DIB tables preserve duplicate indices") {
    source->palette.rgb[202] = source->palette.rgb[200];
    destination->palette = source->palette;
    destination->palette.rgb[200] |= 0xff000000u;
    sourceBytes[1] = 202;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 3, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(destinationBytes[0] == 200);
    REQUIRE(destinationBytes[1] == 202);
    REQUIRE(destinationBytes[2] == 200);
  }

  SECTION("DIB tables map RGB to the nearest destination entry") {
    source->palette.rgb[201] = 0x0000a9;
    destination->palette.rgb[1] = destination->palette.rgb[4] = 0;
    destination->palette.rgb[5] = 0xaa0000;
    destination->palette.rgb[6] = 0x0000aa;
    destination->palette.rgb[7] = 0x0000aa;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 3, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(destinationBytes[0] == 5);
    REQUIRE(destinationBytes[1] == 6);
    REQUIRE(destinationBytes[2] == 5);
  }

  SECTION("DIB index 200 maps by RGB to palette16 or the 8bpp display table") {
    destination->dibSection = false;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 2, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(destinationBytes[0] == 4);
    REQUIRE(destinationBytes[1] == 1);
    destination->type = kernel::SurfaceType::Framebuffer;
    destination->flags = kernel::SurfaceFlags::Linear;
    destination->bpp = 4;
    // Planar VGA: the 16-entry system palette (default Windows 3.1 colors).
    destination->palette = kernel::KDefaultSystemPalette(16);
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 2, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(destinationBytes[0] == 4);
    REQUIRE(destinationBytes[1] == 1);
    destination->bpp = 8;
    destination->palette = kernel::KDefaultSystemPalette(kernel::KPalette::kSize);
    destination->palette.rgb[250] = 0x0000a9;
    source->palette.rgb[201] = 0x0000a9;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 2, 1,
                                        kernel::RasterOp::SRCCOPY));
    // 0xaa0000 is nearest to cube entry 0x990000: 10 + 3 * 36.
    REQUIRE(destinationBytes[0] == 118);
    REQUIRE(destinationBytes[1] == 250);
  }

  SECTION("a 256-entry DIB never copies indices to a 16-entry VGA table") {
    destination->dibSection = false;
    destination->type = kernel::SurfaceType::Framebuffer;
    destination->flags = kernel::SurfaceFlags::Linear;
    destination->bpp = 4;
    destination->palette = kernel::KDefaultSystemPalette(16);
    // Equal tables, but source entry 20 (black) has no VGA index 20.
    source->palette = destination->palette;
    sourceBytes[0] = 20;
    sourceBytes[1] = 9;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 2, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(destinationBytes[0] == 0);
    REQUIRE(destinationBytes[1] == 9);
  }

  SECTION("an 8bpp display with the DIB table copies indices both ways") {
    destination->dibSection = false;
    destination->type = kernel::SurfaceType::Framebuffer;
    destination->flags = kernel::SurfaceFlags::Linear;
    source->palette.rgb[202] = source->palette.rgb[200];
    destination->palette = source->palette;
    sourceBytes[1] = 202;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 3, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(destinationBytes[0] == 200);
    REQUIRE(destinationBytes[1] == 202);
    REQUIRE(destinationBytes[2] == 200);

    // Reading the display goes through its table, not a fixed encoding.
    destination->palette.rgb[200] = 0x00ff00;
    source->palette.rgb[9] = 0x00ff00;
    sourceBytes[0] = 0;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(source, 0, 0, destination, 0, 0, 1, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(sourceBytes[0] == 9);
  }

  SECTION("palette16 source maps into a DIB table") {
    source->dibSection = false;
    sourceBytes[0] = 4;
    destination->palette.rgb[4] = 0;
    destination->palette.rgb[200] = 0xaa0000;
    REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 1, 1,
                                        kernel::RasterOp::SRCCOPY));
    REQUIRE(destinationBytes[0] == 200);
  }

  SECTION("overlapping backing retains source pixels during conversion") {
    destination->backing = sourceBacking;
    destination->palette.rgb[1] = destination->palette.rgb[4] = 0;
    destination->palette.rgb[5] = 0xaa0000;
    destination->palette.rgb[6] = 0x0000aa;
    const bool bottomUp = GENERATE(false, true);
    if (bottomUp) source->pitch = destination->pitch = -4;
    auto row = [&](int y) {
      return sourceBytes + (source->pitch > 0 ? y : 2 - y) * 4;
    };
    SECTION("destination follows source") {
      row(0)[0] = 200; row(0)[1] = 201; row(0)[2] = 200;
      row(1)[0] = 201; row(1)[1] = 200; row(1)[2] = 201;
      REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 1, 1, source, 0, 0, 3, 2,
                                          kernel::RasterOp::SRCCOPY));
      REQUIRE(row(1)[1] == 5);
      REQUIRE(row(1)[2] == 6);
      REQUIRE(row(1)[3] == 5);
      REQUIRE(row(2)[1] == 6);
      REQUIRE(row(2)[2] == 5);
      REQUIRE(row(2)[3] == 6);
    }
    SECTION("destination precedes source") {
      row(1)[1] = 200; row(1)[2] = 201; row(1)[3] = 200;
      row(2)[1] = 201; row(2)[2] = 200; row(2)[3] = 201;
      REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 1, 1, 3, 2,
                                          kernel::RasterOp::SRCCOPY));
      REQUIRE(row(0)[0] == 5);
      REQUIRE(row(0)[1] == 6);
      REQUIRE(row(0)[2] == 5);
      REQUIRE(row(1)[0] == 6);
      REQUIRE(row(1)[1] == 5);
      REQUIRE(row(1)[2] == 6);
    }
    SECTION("horizontal overlap") {
      row(0)[0] = 200; row(0)[1] = 201; row(0)[2] = 200;
      REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 1, 0, source, 0, 0, 3, 1,
                                          kernel::RasterOp::SRCCOPY));
      REQUIRE(row(0)[1] == 5);
      REQUIRE(row(0)[2] == 6);
      REQUIRE(row(0)[3] == 5);
    }
  }
}

TEST_CASE("COLORONCOLOR stretch blits scale indexed RAM pixels and clip",
          "[gfx][bitmap][dib][stretch]") {
  EnsureObjectManagerInitialized();
  static unsigned counter = 0;
  const unsigned id = ++counter;
  char sourceName[40], destinationName[40], sourceBackingName[40],
      destinationBackingName[40];
  snprintf(sourceName, sizeof(sourceName), "StretchSource%u", id);
  snprintf(destinationName, sizeof(destinationName), "StretchDestination%u", id);
  snprintf(sourceBackingName, sizeof(sourceBackingName),
           "StretchSourceBacking%u", id);
  snprintf(destinationBackingName, sizeof(destinationBackingName),
           "StretchDestinationBacking%u", id);

  uint8_t sourceBytes[8] = {0, 1, 0, 0, 2, 3, 0, 0};
  uint8_t destinationBytes[64];
  memset(destinationBytes, 0x5a, sizeof(destinationBytes));
  auto source = kernel::CreateKObject<kernel::KSurface>(sourceName).value();
  auto destination =
      kernel::CreateKObject<kernel::KSurface>(destinationName).value();
  auto sourceBacking =
      kernel::CreateKObject<kernel::KMemoryBackingObject>(sourceBackingName).value();
  auto destinationBacking = kernel::CreateKObject<kernel::KMemoryBackingObject>(
      destinationBackingName).value();
  sourceBacking->directAddress = kernel::VirtualAddress::from_ptr(sourceBytes);
  sourceBacking->size = sizeof(sourceBytes);
  destinationBacking->directAddress =
      kernel::VirtualAddress::from_ptr(destinationBytes);
  destinationBacking->size = sizeof(destinationBytes);
  source->backing = sourceBacking;
  destination->backing = destinationBacking;
  source->width = source->height = 2;
  source->pitch = 4;
  source->bpp = 8;
  source->pixelFormat = kernel::PixelFormat::INDEX8;
  source->dibSection = true;
  source->palette.rgb[0] = 0x00112233;
  source->palette.rgb[1] = 0x00445566;
  source->palette.rgb[2] = 0x00778899;
  source->palette.rgb[3] = 0x00aabbcc;
  destination->width = destination->height = 4;
  destination->pitch = 16;
  destination->bpp = 32;
  destination->pixelFormat = kernel::PixelFormat::ARGB32;
  destination->type = kernel::SurfaceType::Framebuffer;
  destination->flags = kernel::SurfaceFlags::Linear;

  const kernel::KClipRect clip{1, 1, 3, 3};
  REQUIRE_FALSE(KE_GFX_SoftwareStretchBlt(
      destination, 0, 0, 4, 4, source, 0, 0, 2, 2,
      kernel::StretchBltMode::ColorOnColor, kernel::RasterOp::SRCCOPY, clip));
  const uint32_t expected[4] = {
      0xff112233, 0xff445566, 0xff778899, 0xffaabbcc};
  REQUIRE(*reinterpret_cast<uint32_t *>(destinationBytes + 1 * 16 + 1 * 4) ==
          expected[0]);
  REQUIRE(*reinterpret_cast<uint32_t *>(destinationBytes + 1 * 16 + 2 * 4) ==
          expected[1]);
  REQUIRE(*reinterpret_cast<uint32_t *>(destinationBytes + 2 * 16 + 1 * 4) ==
          expected[2]);
  REQUIRE(*reinterpret_cast<uint32_t *>(destinationBytes + 2 * 16 + 2 * 4) ==
          expected[3]);
  REQUIRE(destinationBytes[0] == 0x5a);
  REQUIRE(destinationBytes[3 * 4] == 0x5a);
  REQUIRE(destinationBytes[3 * 16] == 0x5a);
  REQUIRE(destinationBytes[3 * 16 + 3 * 4] == 0x5a);

  REQUIRE(KE_GFX_SoftwareStretchBlt(
              destination, 0, 0, 4, 4, source, 0, 0, 2, 2,
              kernel::StretchBltMode::Halftone, kernel::RasterOp::SRCCOPY,
              clip)
              .value() ==
          static_cast<int>(kernel::KernelError::Unsupported));
  REQUIRE(KE_GFX_SoftwareStretchBlt(
              destination, 0, 0, 4, 4, source, 0, 0, 2, 2,
              kernel::StretchBltMode::ColorOnColor,
              kernel::RasterOp::SRCAND, clip)
              .value() ==
          static_cast<int>(kernel::KernelError::Unsupported));
  REQUIRE(KE_GFX_SoftwareStretchBlt(
              destination, 0, 0, 0, 4, source, 0, 0, 2, 2,
              kernel::StretchBltMode::ColorOnColor,
              kernel::RasterOp::SRCCOPY, clip)
              .value() ==
          static_cast<int>(kernel::KernelError::InvalidSize));
  REQUIRE(KE_GFX_SoftwareStretchBlt(
              destination, 0, 0, 4, 4, source, 1, 0, 2, 2,
              kernel::StretchBltMode::ColorOnColor,
              kernel::RasterOp::SRCCOPY, clip)
              .value() ==
          static_cast<int>(kernel::KernelError::InvalidArgument));
}

TEST_CASE("COLORONCOLOR stretch blits match floor sampling when clipped",
          "[gfx][bitmap][dib][stretch]") {
  EnsureObjectManagerInitialized();
  static unsigned counter = 0;
  const unsigned id = ++counter;
  char names[4][48];
  snprintf(names[0], sizeof(names[0]), "StretchRefSource%u", id);
  snprintf(names[1], sizeof(names[1]), "StretchRefDestination%u", id);
  snprintf(names[2], sizeof(names[2]), "StretchRefSourceBacking%u", id);
  snprintf(names[3], sizeof(names[3]), "StretchRefDestinationBacking%u", id);

  constexpr int kSrcW = 7, kSrcH = 5, kSrcPitch = 8;
  constexpr int kDstW = 16, kDstH = 12;
  uint8_t sourceBytes[kSrcPitch * kSrcH]{};
  uint8_t destinationBytes[kDstW * kDstH * 4];
  auto source = kernel::CreateKObject<kernel::KSurface>(names[0]).value();
  auto destination = kernel::CreateKObject<kernel::KSurface>(names[1]).value();
  auto sourceBacking =
      kernel::CreateKObject<kernel::KMemoryBackingObject>(names[2]).value();
  auto destinationBacking =
      kernel::CreateKObject<kernel::KMemoryBackingObject>(names[3]).value();
  sourceBacking->directAddress = kernel::VirtualAddress::from_ptr(sourceBytes);
  sourceBacking->size = sizeof(sourceBytes);
  destinationBacking->directAddress =
      kernel::VirtualAddress::from_ptr(destinationBytes);
  destinationBacking->size = sizeof(destinationBytes);
  source->backing = sourceBacking;
  destination->backing = destinationBacking;

  const bool bottomUp = GENERATE(false, true);
  source->width = kSrcW;
  source->height = kSrcH;
  source->pitch = bottomUp ? -kSrcPitch : kSrcPitch;
  source->bpp = 8;
  source->pixelFormat = kernel::PixelFormat::INDEX8;
  source->dibSection = true;
  // Logical pixel (x, y) holds a unique index; the red channel equals it.
  auto sourceIndex = [](int x, int y) {
    return static_cast<uint8_t>(10 + y * kSrcW + x);
  };
  for (int y = 0; y < kSrcH; ++y)
    for (int x = 0; x < kSrcW; ++x)
      sourceBytes[(bottomUp ? kSrcH - 1 - y : y) * kSrcPitch + x] =
          sourceIndex(x, y);
  for (uint32_t i = 0; i < kernel::KPalette::kSize; ++i)
    source->palette.rgb[i] = 0xab000000u | (i << 16) | ((255 - i) << 8) |
                             ((i * 37) & 0xffu);

  const kernel::PixelFormat format = GENERATE(kernel::PixelFormat::RGB16,
                                              kernel::PixelFormat::ARGB32,
                                              kernel::PixelFormat::INDEX8);
  destination->width = kDstW;
  destination->height = kDstH;
  destination->pixelFormat = format;
  size_t bytes = 4;
  if (format == kernel::PixelFormat::RGB16) {
    bytes = 2;
    destination->bpp = 16;
  } else if (format == kernel::PixelFormat::ARGB32) {
    destination->bpp = 32;
  } else {
    bytes = 1;
    destination->bpp = 8;
    destination->dibSection = true;
    for (uint32_t i = 0; i < kernel::KPalette::kSize; ++i)
      destination->palette.rgb[i] =
          source->palette.rgb[255 - i] & 0x00ffffffu;
  }
  destination->pitch = static_cast<int32_t>(kDstW * bytes);
  auto expectedPixel = [&](uint8_t index) -> uint32_t {
    const uint32_t rgb = source->palette.rgb[index] & 0x00ffffffu;
    if (format == kernel::PixelFormat::RGB16) return kernel::gfx::RgbTo565(rgb);
    if (format == kernel::PixelFormat::ARGB32) return 0xff000000u | rgb;
    return 255u - index;
  };
  auto pixelAt = [&](int x, int y) {
    return destinationBytes + static_cast<ptrdiff_t>(y) * destination->pitch +
           static_cast<ptrdiff_t>(x) * static_cast<ptrdiff_t>(bytes);
  };
  auto readPixel = [&](int x, int y) -> uint32_t {
    const uint8_t *pixel = pixelAt(x, y);
    uint32_t value = 0;
    for (size_t b = 0; b < bytes; ++b) value |= uint32_t{pixel[b]} << (8 * b);
    return value;
  };

  struct Case {
    int64_t dstX, dstY;
    uint32_t dstW, dstH;
    int srcX, srcY;
    uint32_t srcW, srcH;
    kernel::KClipRect clip;
  };
  const Case c = GENERATE(
      // Non-integer upscale, origin off-screen and clipped on every side.
      Case{-3, -2, 17, 13, 0, 0, 7, 5, {1, 2, 14, 11}},
      // Non-integer downscale of a sub-rectangle, clipped origin.
      Case{-1, 1, 4, 3, 1, 1, 6, 4, {0, 2, 16, 12}},
      // Non-integer upscale with the clip inside the destination rectangle.
      Case{2, 1, 13, 9, 2, 1, 5, 3, {5, 3, 12, 8}});

  memset(destinationBytes, 0x5a, sizeof(destinationBytes));
  REQUIRE_FALSE(KE_GFX_SoftwareStretchBlt(
      destination, c.dstX, c.dstY, c.dstW, c.dstH, source, c.srcX, c.srcY,
      c.srcW, c.srcH, kernel::StretchBltMode::ColorOnColor,
      kernel::RasterOp::SRCCOPY, c.clip));

  size_t written = 0;
  for (int y = 0; y < kDstH; ++y) {
    for (int x = 0; x < kDstW; ++x) {
      const bool inside = x >= c.dstX && x < c.dstX + c.dstW &&
                          y >= c.dstY && y < c.dstY + c.dstH &&
                          x >= c.clip.left && x < c.clip.right &&
                          y >= c.clip.top && y < c.clip.bottom;
      CAPTURE(bottomUp, static_cast<int>(format), c.dstX, c.dstY, x, y);
      if (!inside) {
        for (size_t b = 0; b < bytes; ++b)
          REQUIRE(pixelAt(x, y)[b] == 0x5a);
        continue;
      }
      const int64_t sx = c.srcX + (x - c.dstX) * int64_t{c.srcW} / c.dstW;
      const int64_t sy = c.srcY + (y - c.dstY) * int64_t{c.srcH} / c.dstH;
      REQUIRE(readPixel(x, y) ==
              expectedPixel(sourceIndex(static_cast<int>(sx),
                                        static_cast<int>(sy))));
      ++written;
    }
  }
  REQUIRE(written > 0);
}

TEST_CASE("COLORONCOLOR stretch keeps floor sampling across column strips",
          "[gfx][bitmap][dib][stretch]") {
  EnsureObjectManagerInitialized();
  static unsigned counter = 0;
  const unsigned id = ++counter;
  char names[4][48];
  snprintf(names[0], sizeof(names[0]), "StretchStripSource%u", id);
  snprintf(names[1], sizeof(names[1]), "StretchStripDestination%u", id);
  snprintf(names[2], sizeof(names[2]), "StretchStripSourceBacking%u", id);
  snprintf(names[3], sizeof(names[3]), "StretchStripDestinationBacking%u", id);

  constexpr int kW = 300, kH = 4;
  uint8_t sourceBytes[kW * kH];
  uint8_t destinationBytes[kW * kH];
  for (int i = 0; i < kW * kH; ++i)
    sourceBytes[i] = static_cast<uint8_t>((i * 7) % 251);
  memset(destinationBytes, 0x5a, sizeof(destinationBytes));
  // The shared case writes into rows that it also reads, so the reference
  // applies the per-pixel row-major loop to its own copy.
  const bool shared = GENERATE(false, true);
  uint8_t reference[kW * kH];
  memcpy(reference, shared ? sourceBytes : destinationBytes, sizeof(reference));
  const uint8_t *referenceSource = shared ? reference : sourceBytes;

  auto source = kernel::CreateKObject<kernel::KSurface>(names[0]).value();
  auto sourceBacking =
      kernel::CreateKObject<kernel::KMemoryBackingObject>(names[2]).value();
  sourceBacking->directAddress = kernel::VirtualAddress::from_ptr(sourceBytes);
  sourceBacking->size = sizeof(sourceBytes);
  source->backing = sourceBacking;
  source->width = kW;
  source->height = kH;
  source->pitch = kW;
  source->bpp = 8;
  source->pixelFormat = kernel::PixelFormat::INDEX8;
  source->dibSection = true;
  for (uint32_t i = 0; i < kernel::KPalette::kSize; ++i)
    source->palette.rgb[i] = (i << 16) | 0x0040u;
  kernel::KObjectPtr<kernel::KSurface> destination = source;
  if (!shared) {
    destination = kernel::CreateKObject<kernel::KSurface>(names[1]).value();
    auto destinationBacking =
        kernel::CreateKObject<kernel::KMemoryBackingObject>(names[3]).value();
    destinationBacking->directAddress =
        kernel::VirtualAddress::from_ptr(destinationBytes);
    destinationBacking->size = sizeof(destinationBytes);
    destination->backing = destinationBacking;
    destination->width = kW;
    destination->height = kH;
    destination->pitch = kW;
    destination->bpp = 8;
    destination->pixelFormat = kernel::PixelFormat::INDEX8;
    destination->dibSection = true;
    destination->palette = source->palette;
  }

  constexpr int64_t dstX = -3, dstY = 1;
  constexpr uint32_t dstW = 290, dstH = 3, srcW = 300, srcH = 2;
  const kernel::KClipRect clip{0, 0, kW, kH};
  REQUIRE_FALSE(KE_GFX_SoftwareStretchBlt(
      destination, dstX, dstY, dstW, dstH, source, 0, 0, srcW, srcH,
      kernel::StretchBltMode::ColorOnColor, kernel::RasterOp::SRCCOPY, clip));

  for (int64_t y = dstY; y < dstY + dstH; ++y)
    for (int64_t x = 0; x < dstX + dstW; ++x) {
      const int64_t sx = (x - dstX) * srcW / dstW;
      const int64_t sy = (y - dstY) * srcH / dstH;
      reference[y * kW + x] = referenceSource[sy * kW + sx];
    }
  const uint8_t *result = shared ? sourceBytes : destinationBytes;
  for (int i = 0; i < kW * kH; ++i) {
    CAPTURE(shared, i);
    REQUIRE(result[i] == reference[i]);
  }
}

TEST_CASE("Blit clipping keeps source and destination aligned", "[gfx][raster]") {
  kernel::gfx::BlitRect r{.dstX = -2, .dstY = 1, .srcX = 3, .srcY = -1, .width = 10, .height = 9};
  REQUIRE(kernel::gfx::ClipBlit(r, 8, 8, 8, 8));
  REQUIRE(r.dstX == 0);
  REQUIRE(r.dstY == 2);
  REQUIRE(r.srcX == 5);
  REQUIRE(r.srcY == 0);
  REQUIRE(r.width == 3);
  REQUIRE(r.height == 6);
  kernel::gfx::BlitRect outside{.dstX = INT32_MIN, .dstY = INT32_MIN, .srcX = 0, .srcY = 0, .width = UINT32_MAX, .height = UINT32_MAX};
  REQUIRE_FALSE(kernel::gfx::ClipBlit(outside, 640, 480, 640, 480));
}

TEST_CASE("Clipped line work is bounded by visible dimensions", "[gfx][raster]") {
  size_t points = 0;
  REQUIRE_FALSE(kernel::gfx::ForEachLinePixel(INT32_MIN, 2, INT32_MAX, 2, 8, 8,
      [&](int32_t x, int32_t y) {
        REQUIRE(x >= 0);
        REQUIRE(x < 8);
        REQUIRE(y == 2);
        ++points;
      }));
  REQUIRE(points == 8);
  points = 0;
  REQUIRE_FALSE(kernel::gfx::ForEachLinePixel(2, INT32_MAX, 2, INT32_MIN, 8, 8,
      [&](int32_t x, int32_t y) {
        REQUIRE(x == 2);
        REQUIRE(y >= 0);
        REQUIRE(y < 8);
        ++points;
      }));
  REQUIRE(points == 8);
}

TEST_CASE("VGA mode palette overwrites firmware DAC with canonical palette16", "[gfx][palette][vga]") {
  uint8_t channels[48]{};
  size_t writes = 0;
  vga_regs::ProgramDac([&](uint16_t port, uint8_t value) {
    if (writes == 0) {
      REQUIRE(port == 0x3c6);
      REQUIRE(value == 0xff);
    } else if (writes == 1) {
      REQUIRE(port == 0x3c8);
      REQUIRE(value == 0);
    } else {
      REQUIRE(port == 0x3c9);
      REQUIRE(value <= 63);
      REQUIRE(writes < 50);
      channels[writes - 2] = value;
    }
    ++writes;
  }, kernel::KDefaultPalette(), 0, 16);
  REQUIRE(writes == 50);
  for (uint32_t index = 0; index < 16; ++index) {
    const auto rgb = kernel::gfx::Palette16Rgb(index);
    REQUIRE(channels[index * 3] == ((rgb >> 18) & 63));
    REQUIRE(channels[index * 3 + 1] == ((rgb >> 10) & 63));
    REQUIRE(channels[index * 3 + 2] == ((rgb >> 2) & 63));
  }
  REQUIRE(channels[45] == 63);
  REQUIRE(channels[46] == 63);
  REQUIRE(channels[47] == 63);
  REQUIRE(channels[18] == 32);// Windows 3.1 dark yellow 808000
  REQUIRE(channels[19] == 32);
  REQUIRE(channels[20] == 0);
}

TEST_CASE("Software span fills honor alignment, length and pixel size", "[gfx][raster]") {
  constexpr uint32_t value = 0x44332211u;
  for (size_t bytes = 1; bytes <= 4; ++bytes) {
    for (size_t offset = 0; offset < 4; ++offset) {
      for (uint32_t count = 0; count < 10; ++count) {
        alignas(4) uint8_t buffer[64];
        for (auto &byte : buffer) byte = 0xee;
        kernel::gfx::FillPixels(buffer + 4 + offset, count, bytes, value);
        CAPTURE(bytes, offset, count);
        for (size_t i = 0; i < sizeof(buffer); ++i) {
          const size_t first = 4 + offset, end = first + count * bytes;
          const uint8_t expected = i >= first && i < end
                                       ? static_cast<uint8_t>(value >> (8 * ((i - first) % bytes)))
                                       : uint8_t{0xee};
          CAPTURE(i);
          REQUIRE(buffer[i] == expected);
        }
      }
    }
  }
}

TEST_CASE("BitBlt maps repeated RGB colors to the nearest DIB entries", "[gfx][bitmap][dib]") {
  EnsureObjectManagerInitialized();
  uint16_t sourcePixels[5] = {0xf800, 0x001f, 0xf800, 0xf800, 0x001f};
  uint8_t destinationBytes[5]{};
  auto source = kernel::CreateKObject<kernel::KSurface>("RgbToDibSource").value();
  auto destination = kernel::CreateKObject<kernel::KSurface>("RgbToDibDestination").value();
  auto sourceBacking = kernel::CreateKObject<kernel::KMemoryBackingObject>("RgbToDibSourceBacking").value();
  auto destinationBacking = kernel::CreateKObject<kernel::KMemoryBackingObject>("RgbToDibDestinationBacking").value();
  sourceBacking->directAddress = kernel::VirtualAddress::from_ptr(sourcePixels);
  sourceBacking->size = sizeof(sourcePixels);
  destinationBacking->directAddress = kernel::VirtualAddress::from_ptr(destinationBytes);
  destinationBacking->size = sizeof(destinationBytes);
  source->backing = sourceBacking;
  destination->backing = destinationBacking;
  source->width = destination->width = 5;
  source->height = destination->height = 1;
  source->pitch = 10;
  destination->pitch = 5;
  source->bpp = 16;
  source->pixelFormat = kernel::PixelFormat::RGB16;
  destination->bpp = 8;
  destination->pixelFormat = kernel::PixelFormat::INDEX8;
  destination->dibSection = true;
  destination->palette.rgb[3] = 0xff0000;
  destination->palette.rgb[9] = 0x0000ff;

  REQUIRE_FALSE(KE_GFX_SoftwareBitBlt(destination, 0, 0, source, 0, 0, 5, 1, kernel::RasterOp::SRCCOPY));
  REQUIRE(destinationBytes[0] == 3);
  REQUIRE(destinationBytes[1] == 9);
  REQUIRE(destinationBytes[2] == 3);
  REQUIRE(destinationBytes[3] == 3);
  REQUIRE(destinationBytes[4] == 9);
}

TEST_CASE("Damage lists keep distant rectangles apart and merge close ones", "[gfx][region]") {
  using kernel::user::URect;
  kernel::user::UDamage damage;
  damage.Add({});
  REQUIRE(damage.Empty());
  damage.Add({.left = 0, .top = 0, .right = 10, .bottom = 10});
  damage.Add({.left = 100, .top = 100, .right = 110, .bottom = 110});
  REQUIRE(damage.count == 2);
  damage.Add({.left = 10, .top = 0, .right = 20, .bottom = 10});
  REQUIRE(damage.count == 2);
  const auto has = [](const kernel::user::UDamage &list, const URect &rect) {
    for (uint32_t i = 0; i < list.count; ++i)
      if (list.rects[i] == rect) return true;
    return false;
  };
  REQUIRE(has(damage, {.left = 0, .top = 0, .right = 20, .bottom = 10}));
  REQUIRE(has(damage, {.left = 100, .top = 100, .right = 110, .bottom = 110}));

  // The grown entry swallows the other one.
  damage.Add({.left = 0, .top = 0, .right = 110, .bottom = 110});
  REQUIRE(damage.count == 1);
  REQUIRE(damage.rects[0] == URect{.left = 0, .top = 0, .right = 110, .bottom = 110});

  kernel::user::UDamage full;
  for (int32_t i = 0; i < 8; ++i) full.Add({.left = i * 100, .top = 0, .right = i * 100 + 1, .bottom = 1});
  REQUIRE(full.count == kernel::user::UDamage::kMaxRects);
  full.Add({.left = 750, .top = 0, .right = 751, .bottom = 1});
  REQUIRE(full.count == kernel::user::UDamage::kMaxRects);
  REQUIRE(has(full, {.left = 700, .top = 0, .right = 751, .bottom = 1}));
}

namespace {
// A 16x8 RGB16 RAM surface selected into a DC of a test process, drawn with
// the generated syscall handlers. The pen is white.
struct LineCanvas {
  static constexpr int32_t kWidth = 16, kHeight = 8;
  uint16_t pixels[kWidth * kHeight]{};
  kernel::KObjectPtr<kernel::KProcessObject> process;
  kernel::KObjectPtr<kernel::KSurface> surface;
  kernel::KObjectPtr<kernel::KMemoryBackingObject> backing;
  kernel::HDC dc{};
  kernel::KClipRect clip[2]{};

  LineCanvas() {
    EnsureObjectManagerInitialized();
    static unsigned counter = 0;
    const unsigned id = ++counter;
    char name[48];
    snprintf(name, sizeof(name), "LineCanvasProcess%u", id);
    process = kernel::CreateKObject<kernel::KProcessObject>(kstd::static_string<64>(name)).value();
    process->pid = 9300 + id;
    process->incarnation = 1;
    process->state = kernel::KProcessObject::State::Running;
    snprintf(name, sizeof(name), "LineCanvasThread%u", id);
    auto thread = kernel::CreateKObject<kernel::KThreadObject>(kstd::static_string<64>(name)).value();
    thread->owner_process = process.get();
    test_sched::SetCurrentThread(thread);
    snprintf(name, sizeof(name), "LineCanvasSurface%u", id);
    surface = kernel::CreateKObject<kernel::KSurface>(name).value();
    snprintf(name, sizeof(name), "LineCanvasBacking%u", id);
    backing = kernel::CreateKObject<kernel::KMemoryBackingObject>(name).value();
    backing->directAddress = kernel::VirtualAddress::from_ptr(pixels);
    backing->size = sizeof(pixels);
    surface->backing = backing;
    surface->type = kernel::SurfaceType::OffscreenBitmap;
    surface->width = kWidth;
    surface->height = kHeight;
    surface->pitch = kWidth * 2;
    surface->bpp = 16;
    surface->pixelFormat = kernel::PixelFormat::RGB16;
    dc = kernel::gfx::CreateDC(process.get()).value();
    kernel::gfx::SceneGuard scene;
    auto *slot = kernel::gfx::find_dc_locked(process.get(), dc);
    slot->target = surface;
    slot->penColor = 15;
  }
  ~LineCanvas() {
    (void) kernel::gfx::CloseAllOwnedBy(kernel::gfx::key_of(*process));
    test_sched::SetCurrentThread(nullptr);
  }
  // A paint DC: clipped to `rects`, with presentation deferred to its close.
  void Clip(std::initializer_list<kernel::KClipRect> rects) {
    kernel::gfx::SceneGuard scene;
    auto *slot = kernel::gfx::find_dc_locked(process.get(), dc);
    uint32_t count = 0;
    for (const auto &rect : rects) clip[count++] = rect;
    slot->clipRects = clip;
    slot->clipCount = count;
    slot->clipped = true;
    slot->hwnd = 1;
  }
  void Line(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    __KRN_GFX_MOVETO_V1 move{};
    move.dc = dc;
    move.x = x0;
    move.y = y0;
    REQUIRE_FALSE(handle_MoveTo_V1(static_cast<__KRN_GFX_MOVETO_V1 &&>(move)));
    __KRN_GFX_LINETO_V1 line{};
    line.dc = dc;
    line.x = x1;
    line.y = y1;
    REQUIRE_FALSE(handle_LineTo_V1(static_cast<__KRN_GFX_LINETO_V1 &&>(line)));
  }
  bool Lit(int32_t x, int32_t y) const { return pixels[y * kWidth + x] == 0xffff; }
};
}// namespace

TEST_CASE("LineTo draws both endpoints of straight and diagonal lines", "[gfx][raster]") {
  LineCanvas canvas;
  canvas.Line(10, 2, 3, 2);
  canvas.Line(5, 7, 5, 4);
  canvas.Line(12, 4, 14, 6);
  canvas.Line(1, 6, 1, 6);
  for (int32_t y = 0; y < LineCanvas::kHeight; ++y) {
    for (int32_t x = 0; x < LineCanvas::kWidth; ++x) {
      const bool expected = (y == 2 && x >= 3 && x <= 10) || (x == 5 && y >= 4) ||
                            (x - 12 == y - 4 && x >= 12 && x <= 14) || (x == 1 && y == 6);
      CAPTURE(x, y);
      REQUIRE(canvas.pixels[y * LineCanvas::kWidth + x] == (expected ? 0xffff : 0));
    }
  }
}

TEST_CASE("Paint DC lines honor the clip and keep distant damage apart", "[gfx][raster][region]") {
  LineCanvas canvas;
  canvas.Clip({{.left = 0, .top = 0, .right = 4, .bottom = 8}, {.left = 8, .top = 0, .right = 16, .bottom = 8}});
  canvas.Line(0, 0, 15, 0);
  canvas.Line(15, 7, 15, 7);
  for (int32_t x = 0; x < LineCanvas::kWidth; ++x) {
    CAPTURE(x);
    REQUIRE(canvas.Lit(x, 0) == (x < 4 || x >= 8));
  }
  REQUIRE(canvas.Lit(15, 7));

  kernel::user::UDamage damage;
  bool incomplete = true;
  kernel::DetachedDC released;
  REQUIRE_FALSE(kernel::gfx::CloseWindowDC(canvas.process.get(), canvas.dc, damage, incomplete, released));
  REQUIRE_FALSE(incomplete);
  REQUIRE(damage.count == 2);
  REQUIRE(damage.rects[0] == kernel::user::URect{.left = 0, .top = 0, .right = 16, .bottom = 1});
  REQUIRE(damage.rects[1] == kernel::user::URect{.left = 15, .top = 7, .right = 16, .bottom = 8});
}
