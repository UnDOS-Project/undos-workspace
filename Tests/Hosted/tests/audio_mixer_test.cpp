#include <catch2/catch_test_macros.hpp>

#include "../../../userspace-apps/AudioEngine/mixer.hpp"

#include <cstdint>
#include <vector>

using namespace audioen;

namespace {

std::vector<uint8_t> Stereo16(const std::vector<int16_t> &samples) {
  std::vector<uint8_t> bytes;
  for (const int16_t sample: samples) {
    bytes.push_back(static_cast<uint8_t>(static_cast<uint16_t>(sample) & 0xFF));
    bytes.push_back(static_cast<uint8_t>(static_cast<uint16_t>(sample) >> 8));
  }
  return bytes;
}

// The ring capacity must be a power of two; pad the buffer to one.
SourceReader Reader(std::vector<uint8_t> &bytes, uint16_t channels, uint16_t bits) {
  const auto used = static_cast<uint32_t>(bytes.size());
  uint32_t capacity = 1;
  while (capacity < used) capacity <<= 1;
  bytes.resize(capacity);
  return SourceReader{bytes.data(), capacity, 0, used, channels, bits};
}

}// namespace

TEST_CASE("Audio mixer formats", "[audio][mixer]") {
  CHECK(IsSupportedFormat(2, 16, 44100));
  CHECK(IsSupportedFormat(1, 8, 22050));
  CHECK_FALSE(IsSupportedFormat(6, 16, 44100));
  CHECK_FALSE(IsSupportedFormat(2, 24, 44100));
  CHECK_FALSE(IsSupportedFormat(2, 16, 1000));
  CHECK_FALSE(IsSupportedFormat(2, 16, 96000));
  CHECK(FrameBytes(2, 16) == 4);
  CHECK(FrameBytes(1, 8) == 1);
}

TEST_CASE("Audio mixer passes 16-bit stereo through at the device rate", "[audio][mixer]") {
  auto bytes = Stereo16({100, -100, 200, -200, 300, -300, 400, -400});
  auto reader = Reader(bytes, 2, 16);
  Resampler resampler{};
  ResetResampler(resampler, 44100, 44100);
  std::vector<int32_t> accumulator(2 * 8, 0);
  // One frame stays held for interpolation, so 4 frames give 3 outputs.
  CHECK(MixInto(resampler, reader, accumulator.data(), 8, kUnityVolume) == 3);
  CHECK(accumulator[0] == 100);
  CHECK(accumulator[1] == -100);
  CHECK(accumulator[4] == 300);
  CHECK(accumulator[5] == -300);
  CHECK(reader.available == 0);
}

TEST_CASE("Audio mixer saturates two loud streams", "[audio][mixer]") {
  auto first = Stereo16({30000, -30000, 30000, -30000});
  auto second = Stereo16({30000, -30000, 30000, -30000});
  auto a = Reader(first, 2, 16);
  auto b = Reader(second, 2, 16);
  Resampler ra{};
  Resampler rb{};
  ResetResampler(ra, 44100, 44100);
  ResetResampler(rb, 44100, 44100);
  std::vector<int32_t> accumulator(2, 0);
  REQUIRE(MixInto(ra, a, accumulator.data(), 1, kUnityVolume) == 1);
  REQUIRE(MixInto(rb, b, accumulator.data(), 1, kUnityVolume) == 1);
  int16_t output[2]{};
  Finish(accumulator.data(), output, 1);
  CHECK(output[0] == 32767);
  CHECK(output[1] == -32768);
}

TEST_CASE("Audio mixer converts 8-bit mono to 16-bit stereo", "[audio][mixer]") {
  std::vector<uint8_t> bytes{128, 255, 0, 192};
  auto reader = Reader(bytes, 1, 8);
  Resampler resampler{};
  ResetResampler(resampler, 22050, 22050);
  std::vector<int32_t> accumulator(2 * 3, 0);
  REQUIRE(MixInto(resampler, reader, accumulator.data(), 3, kUnityVolume) == 3);
  CHECK(accumulator[0] == 0);
  CHECK(accumulator[1] == 0);
  CHECK(accumulator[2] == 127 * 256);
  CHECK(accumulator[3] == 127 * 256);
  CHECK(accumulator[4] == -128 * 256);
  CHECK(accumulator[5] == -128 * 256);
}

TEST_CASE("Audio mixer resamples 22050 Hz to 44100 Hz", "[audio][mixer]") {
  constexpr uint32_t sourceFrames = 100;
  std::vector<int16_t> samples;
  for (uint32_t i = 0; i < sourceFrames; ++i) {
    samples.push_back(static_cast<int16_t>(i * 100));
    samples.push_back(static_cast<int16_t>(i * 100));
  }
  auto bytes = Stereo16(samples);
  auto reader = Reader(bytes, 2, 16);
  Resampler resampler{};
  ResetResampler(resampler, 22050, 44100);
  CHECK(resampler.step == kUnityPhase / 2);
  std::vector<int32_t> accumulator(2 * 400, 0);
  // Each source frame after the first gives two output frames.
  CHECK(MixInto(resampler, reader, accumulator.data(), 400, kUnityVolume) == 2 * (sourceFrames - 1));
  CHECK(reader.available == 0);
  CHECK(accumulator[0] == 0);
  CHECK(accumulator[2] == 50);// midpoint between frame 0 and frame 1
  CHECK(accumulator[4] == 100);
}

TEST_CASE("Audio mixer resampling keeps state across periods", "[audio][mixer]") {
  std::vector<int16_t> samples;
  for (int i = 0; i < 64; ++i) {
    samples.push_back(static_cast<int16_t>(i));
    samples.push_back(static_cast<int16_t>(-i));
  }
  auto whole = Stereo16(samples);
  auto split = whole;
  auto readerWhole = Reader(whole, 2, 16);
  auto readerSplit = Reader(split, 2, 16);
  Resampler a{};
  Resampler b{};
  ResetResampler(a, 32000, 44100);
  ResetResampler(b, 32000, 44100);
  std::vector<int32_t> expected(2 * 40, 0);
  std::vector<int32_t> actual(2 * 40, 0);
  REQUIRE(MixInto(a, readerWhole, expected.data(), 40, kUnityVolume) == 40);
  REQUIRE(MixInto(b, readerSplit, actual.data(), 17, kUnityVolume) == 17);
  REQUIRE(MixInto(b, readerSplit, actual.data() + 2 * 17, 23, kUnityVolume) == 23);
  CHECK(actual == expected);
}

TEST_CASE("Audio mixer volume", "[audio][mixer]") {
  auto bytes = Stereo16({20000, -20000, 20000, -20000, 20000, -20000});
  auto reader = Reader(bytes, 2, 16);
  Resampler resampler{};
  ResetResampler(resampler, 44100, 44100);
  std::vector<int32_t> accumulator(2 * 2, 0);
  SECTION("volume 0 is silence but still reads the ring") {
    CHECK(MixInto(resampler, reader, accumulator.data(), 2, 0) == 2);
    CHECK(accumulator == std::vector<int32_t>(4, 0));
    CHECK(reader.available == 0);
  }
  SECTION("half volume halves the samples") {
    CHECK(MixInto(resampler, reader, accumulator.data(), 2, 32768) == 2);
    CHECK(accumulator[0] == 10000);
    // The arithmetic shift rounds negative samples down by at most 1.
    CHECK(accumulator[1] >= -10001);
    CHECK(accumulator[1] <= -10000);
  }
}

TEST_CASE("Audio mixer reports an underrun on an empty ring", "[audio][mixer]") {
  std::vector<uint8_t> bytes(16, 0);
  SourceReader reader{bytes.data(), 16, 0, 0, 2, 16};
  Resampler resampler{};
  ResetResampler(resampler, 44100, 44100);
  std::vector<int32_t> accumulator(2 * 4, 0);
  CHECK(MixInto(resampler, reader, accumulator.data(), 4, kUnityVolume) == 0);
  CHECK_FALSE(resampler.primed);
}
