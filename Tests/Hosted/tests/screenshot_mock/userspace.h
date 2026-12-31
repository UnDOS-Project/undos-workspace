#pragma once

#include <stdint.h>

using HANDLE = uint32_t;
enum FileOpenMode {
  FileOpenMode_Write = 2,
  FileOpenMode_Create = 8,
  FileOpenMode_Truncate = 16,
  FileOpenMode_Exclusive = 32
};
enum { SyscallReturnCode_OKAY = 0, SyscallReturnCode_UNSUPPORTED = 0xfffffffa };
enum { DCInitFlags_Primary = 1, DCInitFlags_Memory = 2 };
enum { PixelFormat_RGB24, RasterOp_SRCCOPY };
struct DeviceCaps { uint32_t width, height, colorDepth, accelFlags; };

uint32_t UD_SYS_CreateDCV1(const char *, const char *, uint32_t, uint32_t *);
uint32_t UD_SYS_DeleteDCV1(uint32_t);
uint32_t UD_SYS_DeleteObjectV1(uint32_t);
uint32_t UD_SYS_GetDeviceCapsV1(uint32_t, DeviceCaps *);
uint32_t UD_SYS_CreateBitmapV1(uint32_t, uint32_t, uint32_t, const uint8_t *, uint32_t, uint32_t *);
uint32_t UD_SYS_SelectObjectV1(uint32_t, uint32_t);
uint32_t UD_SYS_OpenV1(const char *, FileOpenMode, HANDLE *);
uint32_t UD_SYS_CloseV1(HANDLE);
uint32_t UD_SYS_WriteV1(HANDLE, const uint8_t *, uint32_t, uint32_t *);
uint32_t UD_SYS_BitBltV1(uint32_t, int32_t, int32_t, uint32_t, uint32_t,
                         uint32_t, int32_t, int32_t, uint32_t);
uint32_t UD_SYS_GetBitmapBitsV1(uint32_t, uint8_t *, uint32_t *);
