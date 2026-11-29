#pragma once

// rb_client.hpp — userland transport for driver/rb_drv.cpp.
//
// Contract (see rb_drv.cpp):
//   \\.\<seed-derived> + five IOCTLs, METHOD_BUFFERED, FILE_ANY_ACCESS.
//   ATTACH in: ULONG pid            out: AttachOut
//   READ   in: OpIn                 out: length bytes at buffer start
//   WRITE  in: OpIn + payload       out: none
//   DETACH in: none                 out: none
//   UNLOAD in: none                 out: none
//
// The device path comes from rb_names.h, the same header rb_drv.cpp includes, so
// the transport can never point at a stale literal.

#include <windows.h>
#include <winioctl.h>
#include <cstdint>
#include <cstring>
#include <vector>

#include "rb_names.h"

namespace rb::drv {

inline constexpr DWORD kIoctlAttach = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlRead   = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlWrite  = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlDetach = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlUnload = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlMapAlloc   = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlMapWrite   = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlMapProtect = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlMapThread  = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x808, METHOD_BUFFERED, FILE_ANY_ACCESS);
inline constexpr DWORD kIoctlModule     = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x809, METHOD_BUFFERED, FILE_ANY_ACCESS);

inline constexpr uint32_t kMaxXfer = 0x10000; // 64 KiB, driver-side cap

#pragma pack(push, 8)
struct AttachOut {
  int32_t  status;   // NTSTATUS of the attach attempt; 0 = success
  uint32_t reserved;
  uint64_t mainBase; // ROB RUN.exe image base
  uint64_t mainSize; // SizeOfImage
  uint64_t gaBase;   // GameAssembly.dll base, 0 if not found
  uint64_t gaSize;   // GameAssembly.dll SizeOfImage
};

struct OpIn {
  uint64_t address;
  uint32_t length;
  uint32_t reserved;
};
#pragma pack(pop)

struct MapAllocOut {
  int32_t  status;   // NTSTATUS
  uint32_t reserved;
  uint64_t base;     // allocated base in target (honours caller BaseAddress)
  uint64_t size;     // actually committed size
};

// wire structs (must match rb_drv.cpp exactly)
#pragma pack(push, 8)
struct MapAllocIn  { uint64_t base; uint64_t size; uint32_t prot; uint32_t reserved; };
struct MapProtectIn{ uint64_t addr; uint64_t size; uint32_t prot; uint32_t reserved; };
struct MapThreadIn { uint64_t entry; uint64_t param; uint32_t tid; uint32_t reserved; };
#pragma pack(pop)

static_assert(sizeof(AttachOut) == 40, "driver RB_ATTACH_OUT layout");
static_assert(sizeof(OpIn) == 16, "driver RB_OP_IN layout");
static_assert(sizeof(MapAllocIn) == 24, "driver RB_MAP_ALLOC_IN layout");
static_assert(sizeof(MapAllocOut) == 24, "driver RB_MAP_ALLOC_OUT layout");
static_assert(sizeof(MapProtectIn) == 24, "driver RB_MAP_PROTECT_IN layout");
static_assert(sizeof(MapThreadIn) == 24, "driver RB_MAP_THREAD_IN layout");

inline bool valid(HANDLE h) { return h != nullptr && h != INVALID_HANDLE_VALUE; }

inline HANDLE open() {
  return CreateFileW(RB_WIN32_PATH_W, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                     OPEN_EXISTING, 0, nullptr);
}

inline void close(HANDLE h) {
  if (valid(h)) CloseHandle(h);
}

// pid == 0 detaches. Returns true only when the driver reports STATUS_SUCCESS.
inline bool attach(HANDLE h, uint32_t pid, AttachOut* out) {
  if (!valid(h) || !out) return false;
  uint8_t buf[sizeof(AttachOut)]{};
  const uint32_t pidIn = pid;
  std::memcpy(buf, &pidIn, sizeof(pidIn));

  DWORD ret = 0;
  const BOOL ok = DeviceIoControl(h, kIoctlAttach, buf, sizeof(pidIn),
                                  buf, sizeof(buf), &ret, nullptr);
  std::memcpy(out, buf, sizeof(*out));
  return ok && ret >= sizeof(*out) && out->status == 0;
}

inline bool read(HANDLE h, uint64_t address, void* dst, uint32_t length) {
  if (!valid(h) || !dst || length == 0 || length > kMaxXfer) return false;

  const DWORD bufSize = (length > sizeof(OpIn)) ? length : (DWORD)sizeof(OpIn);
  std::vector<uint8_t> buf(bufSize, 0);
  const OpIn op{address, length, 0};
  std::memcpy(buf.data(), &op, sizeof(op));

  DWORD ret = 0;
  if (!DeviceIoControl(h, kIoctlRead, buf.data(), sizeof(OpIn),
                       buf.data(), length, &ret, nullptr)) {
    return false;
  }
  if (ret != length) return false;
  std::memcpy(dst, buf.data(), length);
  return true;
}

inline bool write(HANDLE h, uint64_t address, const void* src, uint32_t length) {
  if (!valid(h) || !src || length == 0 || length > kMaxXfer) return false;

  std::vector<uint8_t> buf(sizeof(OpIn) + length, 0);
  const OpIn op{address, length, 0};
  std::memcpy(buf.data(), &op, sizeof(op));
  std::memcpy(buf.data() + sizeof(op), src, length);

  DWORD ret = 0;
  const DWORD inLen = static_cast<DWORD>(sizeof(OpIn) + length);
  return DeviceIoControl(h, kIoctlWrite, buf.data(), inLen, nullptr, 0, &ret, nullptr) != FALSE;
}

inline void detach(HANDLE h) {
  if (!valid(h)) return;
  DWORD ret = 0;
  DeviceIoControl(h, kIoctlDetach, nullptr, 0, nullptr, 0, &ret, nullptr);
}

// Asks the driver to remove its device + symlink and schedule the image free.
// The handle is dead after this returns; close it anyway.
inline bool unload(HANDLE h) {
  if (!valid(h)) return false;
  DWORD ret = 0;
  return DeviceIoControl(h, kIoctlUnload, nullptr, 0, nullptr, 0, &ret, nullptr) != FALSE;
}

// Signal the named panic event the in-process DLL polls on Present. Creates it
// if absent so a tool-side panic works even before the DLL has opened it.
inline bool signalPanic() {
  HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, RB_PANIC_EVENT_W);
  if (!ev) return false;
  const bool ok = SetEvent(ev) != FALSE;
  CloseHandle(ev);
  return ok;
}

// --- Phase 1 tail: remote map IOCTLs ---------------------------------------
// MAP_ALLOC honours a non-null BaseAddress (preferred-base mapping depends on it).
inline bool mapAlloc(HANDLE h, uint64_t base, uint64_t size, uint32_t prot, MapAllocOut* out) {
  if (!valid(h) || !out) return false;
  uint8_t buf[sizeof(MapAllocOut)]{};
  const MapAllocIn in{base, size, prot, 0};
  std::memcpy(buf, &in, sizeof(in));
  DWORD ret = 0;
  const BOOL ok = DeviceIoControl(h, kIoctlMapAlloc, buf, sizeof(in),
                                  buf, sizeof(MapAllocOut), &ret, nullptr);
  std::memcpy(out, buf, sizeof(*out));
  return ok && ret >= sizeof(*out) && out->status == 0;
}

inline bool mapWrite(HANDLE h, uint64_t dst, const void* src, uint32_t length) {
  if (!valid(h) || !src || length == 0 || length > kMaxXfer) return false;
  std::vector<uint8_t> buf(sizeof(OpIn) + length, 0);
  const OpIn op{dst, length, 0};
  std::memcpy(buf.data(), &op, sizeof(op));
  std::memcpy(buf.data() + sizeof(op), src, length);
  DWORD ret = 0;
  const DWORD inLen = static_cast<DWORD>(sizeof(OpIn) + length);
  return DeviceIoControl(h, kIoctlMapWrite, buf.data(), inLen, nullptr, 0, &ret, nullptr) != FALSE;
}

inline bool mapProtect(HANDLE h, uint64_t addr, uint64_t size, uint32_t prot) {
  if (!valid(h)) return false;
  const MapProtectIn in{addr, size, prot, 0};
  DWORD ret = 0;
  return DeviceIoControl(h, kIoctlMapProtect, const_cast<MapProtectIn*>(&in), sizeof(in),
                         nullptr, 0, &ret, nullptr) != FALSE;
}

// Kernel-side thread hijack: driver suspends `tid`, sets RIP=entry, RCX=param.
inline bool mapThread(HANDLE h, uint64_t entry, uint64_t param, uint32_t tid) {
  if (!valid(h)) return false;
  const MapThreadIn in{entry, param, tid, 0};
  DWORD ret = 0;
  return DeviceIoControl(h, kIoctlMapThread, const_cast<MapThreadIn*>(&in), sizeof(in),
                         nullptr, 0, &ret, nullptr) != FALSE;
}

// Query a loaded module's base + SizeOfImage from the driver (works when
// TH32CS_SNAPMODULE / ReadProcessMemory are stripped by EAC).
inline bool module(HANDLE h, const wchar_t* name, uint64_t* base, uint64_t* size) {
  if (!valid(h) || !name || !base || !size) return false;
  struct { int32_t status; uint32_t reserved; uint64_t base; uint64_t size; } out{};
  wchar_t scratch[64]{};
  for (int i = 0; i < 63 && name[i]; ++i) scratch[i] = name[i];
  DWORD ret = 0;
  if (!DeviceIoControl(h, kIoctlModule, scratch, sizeof(scratch),
                       scratch, sizeof(scratch), &ret, nullptr)) return false;
  if (ret < sizeof(out)) return false;
  std::memcpy(&out, scratch, sizeof(out));
  if (out.status != 0) return false;
  *base = out.base; *size = out.size;
  return true;
}

} // namespace rb::drv
