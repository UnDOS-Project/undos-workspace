#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include "screenshot_mock/userspace.h"

#define main screenshot_main
#include "../../../userspace-apps/Screenshot/main.cpp"
#undef main

namespace {
std::string openedPath;
std::vector<uint8_t> output;
bool exists = false;
size_t writeCalls = 0;
uint32_t displayHeight = 2;
uint32_t bitmapHeight = 0;
uint32_t sourceTop = 0;
}

uint32_t UD_SYS_CreateDCV1(const char *, const char *, uint32_t flags, uint32_t *dc) {
  *dc = flags;
  return 0;
}
uint32_t UD_SYS_DeleteDCV1(uint32_t) { return 0; }
uint32_t UD_SYS_DeleteObjectV1(uint32_t) { return 0; }
uint32_t UD_SYS_GetDeviceCapsV1(uint32_t, DeviceCaps *caps) {
  *caps = {3, displayHeight, 24, 0};
  return 0;
}
uint32_t UD_SYS_CreateBitmapV1(uint32_t, uint32_t height, uint32_t, const uint8_t *, uint32_t, uint32_t *bitmap) {
  *bitmap = 3;
  bitmapHeight = height;
  return 0;
}
uint32_t UD_SYS_SelectObjectV1(uint32_t, uint32_t) { return 0; }
uint32_t UD_SYS_OpenV1(const char *path, FileOpenMode mode, HANDLE *file) {
  openedPath = path;
  if (mode != (FileOpenMode_Write | FileOpenMode_Create | FileOpenMode_Exclusive))
    return SyscallReturnCode_UNSUPPORTED;
  if (exists) return 0xfffffffbu;
  exists = true;
  *file = 4;
  return 0;
}
uint32_t UD_SYS_CloseV1(HANDLE) { return 0; }
uint32_t UD_SYS_WriteV1(HANDLE, const uint8_t *bytes, uint32_t count, uint32_t *written) {
  ++writeCalls;
  output.insert(output.end(), bytes, bytes + count);
  *written = count;
  return 0;
}
uint32_t UD_SYS_BitBltV1(uint32_t, int32_t, int32_t, uint32_t, uint32_t,
                         uint32_t, int32_t, int32_t top, uint32_t) {
  sourceTop = static_cast<uint32_t>(top);
  return 0;
}
uint32_t UD_SYS_GetBitmapBitsV1(uint32_t, uint8_t *bytes, uint32_t *) {
  for (uint32_t i = 0; i < bitmapHeight * 9; ++i)
    bytes[i] = static_cast<uint8_t>(sourceTop * 9 + i);
  return 0;
}

int main() {
  char app[] = "scrnshot";
  char *defaults[] = {app};
  assert(screenshot_main(1, defaults) == 0);
  assert(openedPath == "/SHOT.BMP");
  assert(output.size() == 78);
  assert(writeCalls == 2);
  assert(output[0] == 'B' && output[1] == 'M');
  assert(output[54] == 9 && output[62] == 17 && output[63] == 0);
  assert(output[66] == 0 && output[74] == 8);

  const auto saved = output;
  assert(screenshot_main(1, defaults) != 0);
  assert(output == saved);

  exists = false;
  output.clear();
  char path[] = "/SHOT1.BMP";
  char *custom[] = {app, path};
  assert(screenshot_main(2, custom) == 0);
  assert(openedPath == path);

  exists = false;
  output.clear();
  writeCalls = 0;
  displayHeight = 17;
  assert(screenshot_main(2, custom) == 0);
  assert(writeCalls == 3);
  assert(output.size() == 54 + 17 * 12);
  assert(output[54] == 144);
  assert(output[54 + 16 * 12] == 0);
}
