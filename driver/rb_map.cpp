// rb_map.cpp — manual mapper for rob_run_internal.dll into ROB RUN.exe.
//
// Built by ☠ SYSTEM BREACHED ☠ —◥꧁ d3dn0v4 ꧂◤
//
// Phase 1 tail: transport split. Every remote operation goes through one of two
// transports selected here and logged per call:
//   direct : VirtualAllocEx / WriteProcessMemory / VirtualProtectEx / CreateRemoteThread
//   drv    : rb_drv MAP_ALLOC / MAP_WRITE / MAP_PROTECT / MAP_THREAD (kernel hijack)
// Default direct; falls back to drv on Access Denied and logs which path served
// each call plus the NTSTATUS and elapsed ms.
//
// Map path: validate PE32+ x64 -> reserve (preferred base first) -> stage sections
// -> DIR64 relocs -> forwarder-safe IAT -> RtlAddFunctionTable(.pdata) -> write ->
// per-section protect -> TLS callbacks + DllMain through an x64 stub -> ExitThread.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>
#include <filesystem>

#include "rb_client.hpp"

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// utilities
// ---------------------------------------------------------------------------
static void say(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  putchar('\n');
}

static std::string baseName(const char* path) {
  if (!path) return {};
  std::string s(path);
  size_t p = s.find_last_of("\\/");
  return p == std::string::npos ? s : s.substr(p + 1);
}

// driver-backed module lookup when usermode snapshot/RPM is stripped (EAC)
static HANDLE g_drvH = INVALID_HANDLE_VALUE;   // set once ensureDrv() succeeds

static bool ieq(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
  return true;
}

static std::vector<uint8_t> readFile(const wchar_t* path) {
  std::vector<uint8_t> out;
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return out;
  LARGE_INTEGER sz{};
  if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1ll << 30)) {
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    if (!ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) || got != out.size())
      out.clear();
  }
  CloseHandle(h);
  return out;
}

static DWORD findPid(const wchar_t* exe) {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  DWORD pid = 0;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (_wcsicmp(pe.szExeFile, exe) == 0) { pid = pe.th32ProcessID; break; }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  return pid;
}

static uint64_t remoteModuleBase(DWORD pid, const std::string& fileName) {
  uint64_t base = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  MODULEENTRY32W me{};
  me.dwSize = sizeof(me);
  if (Module32FirstW(snap, &me)) {
    do {
      char narrow[MAX_MODULE_NAME32 + 1]{};
      WideCharToMultiByte(CP_ACP, 0, me.szModule, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
      if (ieq(baseName(narrow), fileName)) { base = (uint64_t)me.modBaseAddr; break; }
    } while (Module32NextW(snap, &me));
  }
  CloseHandle(snap);
  if (base) return base;
  // snapshot failed (EAC strips VM_READ); ask the driver via RB_IOCTL_MODULE.
  if (rb::drv::valid(g_drvH)) {
    wchar_t w[MAX_MODULE_NAME32 + 1]{};
    MultiByteToWideChar(CP_ACP, 0, fileName.c_str(), -1, w, MAX_MODULE_NAME32);
    uint64_t b = 0, sz = 0;
    if (rb::drv::module(g_drvH, w, &b, &sz) && b) return b;
  }
  return 0;
}

static bool localOwner(uint64_t addr, std::string& name, uint64_t& base) {
  bool found = false;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
  if (snap == INVALID_HANDLE_VALUE) return false;
  MODULEENTRY32W me{};
  me.dwSize = sizeof(me);
  if (Module32FirstW(snap, &me)) {
    do {
      uint64_t b = (uint64_t)me.modBaseAddr;
      uint64_t end = b + me.modBaseSize;
      if (addr >= b && addr < end) {
        char narrow[MAX_MODULE_NAME32 + 1]{};
        WideCharToMultiByte(CP_ACP, 0, me.szModule, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
        name = baseName(narrow);
        base = b;
        found = true;
        break;
      }
    } while (Module32NextW(snap, &me));
  }
  CloseHandle(snap);
  return found;
}

static uint64_t remoteResolveByName(DWORD pid, const char* dll, const char* name) {
  HMODULE local = LoadLibraryA(dll);
  if (!local) return 0;
  FARPROC fn = GetProcAddress(local, name);
  if (!fn) return 0;
  std::string owner;
  uint64_t ownerBase = 0;
  if (!localOwner((uint64_t)fn, owner, ownerBase)) {
    owner = baseName(dll);
    ownerBase = (uint64_t)local;
  }
  uint64_t rbase = remoteModuleBase(pid, owner);
  if (!rbase) rbase = remoteModuleBase(pid, baseName(dll));
  if (!rbase) return 0;
  return rbase + ((uint64_t)fn - ownerBase);
}

static DWORD firstThreadOf(DWORD pid) {
  DWORD tid = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  THREADENTRY32 te{};
  te.dwSize = sizeof(te);
  if (Thread32First(snap, &te)) {
    do {
      if (te.th32OwnerProcessID == pid) { tid = te.th32ThreadID; break; }
    } while (Thread32Next(snap, &te));
  }
  CloseHandle(snap);
  return tid;
}

// ---------------------------------------------------------------------------
// handle mask (ground truth: which calls survive direct)
// ---------------------------------------------------------------------------
typedef struct _RB_OBI {
  ULONG Attributes;
  ULONG GrantedAccess;
  ULONG HandleCount;
  ULONG PointerCount;
  ULONG PagedPoolUsage;
  ULONG NonPagedPoolUsage;
  ULONG Reserved[3];
  ULONG NameInformationLength;
  ULONG TypeInformationLength;
  ULONG SecurityDescriptorLength;
  LARGE_INTEGER CreateTime;
} RB_OBI;

static uint32_t queryMask(HANDLE h) {
  using NtQueryObjectFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
  HMODULE nt = GetModuleHandleA("ntdll.dll");
  auto fn = reinterpret_cast<NtQueryObjectFn>(GetProcAddress(nt, "NtQueryObject"));
  if (!fn) return 0;
  RB_OBI obi{};
  ULONG ret = 0;
  if (fn(h, 0 /*ObjectBasicInformation*/, &obi, sizeof(obi), &ret) != 0) return 0;
  return obi.GrantedAccess;
}

static const char* maskName(uint32_t m) {
  if (m == 0x1F0FFF) return "ALL_ACCESS";
  if (m == 0x1FFFFF) return "ALL_ACCESS|SYNCHRONIZE";
  static thread_local char buf[160];
  buf[0] = 0;
  struct { uint32_t bit; const char* name; } bits[] = {
    {PROCESS_TERMINATE, "TERMINATE"}, {PROCESS_CREATE_THREAD, "CREATE_THREAD"},
    {PROCESS_SET_SESSIONID, "SET_SESSIONID"}, {PROCESS_VM_OPERATION, "VM_OPERATION"},
    {PROCESS_VM_READ, "VM_READ"}, {PROCESS_VM_WRITE, "VM_WRITE"}, {PROCESS_DUP_HANDLE, "DUP_HANDLE"},
    {PROCESS_CREATE_PROCESS, "CREATE_PROCESS"}, {PROCESS_SET_QUOTA, "SET_QUOTA"}, {PROCESS_SET_INFORMATION, "SET_INFORMATION"},
    {PROCESS_QUERY_INFORMATION, "QUERY_INFORMATION"}, {PROCESS_SUSPEND_RESUME, "SUSPEND_RESUME"},
    {PROCESS_QUERY_LIMITED_INFORMATION, "QUERY_LIMITED_INFORMATION"},
  };
  size_t len = 0;
  for (auto& b : bits) if (m & b.bit) {
    int w = _snprintf_s(buf + len, sizeof(buf) - len, _TRUNCATE, "%s%s", len ? "|" : "", b.name);
    if (w < 0) break; len += (size_t)w;
  }
  return buf;
}

// ---------------------------------------------------------------------------
// NTSTATUS helpers
// ---------------------------------------------------------------------------
static LONG ntFromWin32(DWORD e) {
  switch (e) {
    case 0: return 0;
    case ERROR_ACCESS_DENIED: return (LONG)0xC0000022;
    case ERROR_INVALID_PARAMETER: return (LONG)0xC000000D;
    case ERROR_NOT_ENOUGH_MEMORY: return (LONG)0xC0000017;
    case ERROR_INVALID_HANDLE: return (LONG)0xC0000008;
    case ERROR_PARTIAL_COPY: return (LONG)0xC0000020;
    default: return (LONG)0xC0000001;
  }
}
static bool isDenied(LONG st) { return st == (LONG)0xC0000022; }

static double g_freq = 0.0;
static LONGLONG qpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static double ms(LONGLONG a, LONGLONG b) { return g_freq > 0 ? (double)(b - a) * 1000.0 / g_freq : 0.0; }

static void logCall(const char* call, const char* served, LONG st, double msEl, const char* extra) {
  say("  [%-6s] %-6s nt=0x%08lX %8.3fms %s", call, served, (unsigned long)st, msEl, extra ? extra : "");
}

// ---------------------------------------------------------------------------
// transports
// ---------------------------------------------------------------------------
struct MapSession {
  DWORD pid = 0;
  HANDLE proc = nullptr;
  uint32_t mask = 0;
  std::string exeName;

  HANDLE drvH = INVALID_HANDLE_VALUE;
  bool drvReady = false;
  bool drvDisabled = false;
  HANDLE lastThread = nullptr; // set by thread(); caller waits/closes

  bool ensureDrv() {
    if (drvReady) return true;
    if (drvDisabled) return false;
    HANDLE h = rb::drv::open();
    if (!rb::drv::valid(h)) { drvDisabled = true; say("  ! drv: device open failed (%lu)", GetLastError()); return false; }
    rb::drv::AttachOut a{};
    if (!rb::drv::attach(h, pid, &a)) {
      say("  ! drv: attach failed nt=0x%08lX", (unsigned long)a.status);
      rb::drv::close(h);
      drvDisabled = true;
      return false;
    }
    drvH = h;
    drvReady = true;
    g_drvH = h; // share with remoteModuleBase for RB_IOCTL_MODULE fallback
    say("  drv: attached pid=%lu main=0x%llX", pid, (unsigned long long)a.mainBase);
    return true;
  }

  uint64_t alloc(uint64_t base, uint64_t size, uint32_t prot) {
    LONGLONG t0 = qpc();
    uint64_t out = 0;
    LONG st = 0;
    const char* served = "direct";
    char extra[160];

    void* p = VirtualAllocEx(proc, base ? (LPVOID)base : nullptr, (SIZE_T)size,
                             MEM_COMMIT | MEM_RESERVE, prot);
    if (p) {
      out = (uint64_t)p;
    } else {
      st = ntFromWin32(GetLastError());
      if (isDenied(st) && ensureDrv()) {
        served = "drv";
        rb::drv::MapAllocOut o{};
        if (rb::drv::mapAlloc(drvH, base, size, prot, &o)) { out = o.base; st = 0; }
        else st = o.status;
      }
    }
    _snprintf_s(extra, sizeof(extra), _TRUNCATE, "base=0x%llX size=0x%llX",
                (unsigned long long)out, (unsigned long long)size);
    logCall("alloc", served, st, ms(t0, qpc()), extra);
    return out;
  }

  bool write(uint64_t dst, const void* src, size_t len) {
    LONGLONG t0 = qpc();
    LONG st = 0;
    const char* served = "direct";
    bool ok = true;
    const uint8_t* p = static_cast<const uint8_t*>(src);
    const size_t CHUNK = rb::drv::kMaxXfer; // 64 KiB driver cap

    // First attempt: chunked direct.
    size_t off = 0;
    bool directOk = true;
    LONG directSt = 0;
    while (off < len) {
      const size_t n = (len - off) < CHUNK ? (len - off) : CHUNK;
      if (!tryDirectWrite(dst + off, p + off, n, directSt)) { directOk = false; break; }
      off += n;
    }

    if (directOk) {
      ok = true; st = 0;
    } else if ((isDenied(directSt) || directSt == (LONG)0xC0000001) && ensureDrv()) {
      served = "drv";
      ok = true; st = 0; off = 0;
      while (off < len) {
        const size_t n = (len - off) < CHUNK ? (len - off) : CHUNK;
        if (!rb::drv::mapWrite(drvH, dst + off, p + off, (uint32_t)n)) { ok = false; st = (LONG)0xC0000001; break; }
        off += n;
      }
    } else {
      ok = false; st = directSt;
    }

    char extra[128];
    _snprintf_s(extra, sizeof(extra), _TRUNCATE, "dst=0x%llX len=0x%zX",
                (unsigned long long)dst, len);
    logCall("write", served, st, ms(t0, qpc()), extra);
    return ok;
  }

  bool read(uint64_t src, void* dst, size_t len) {
    const size_t CHUNK = rb::drv::kMaxXfer;
    uint8_t* out = static_cast<uint8_t*>(dst);
    size_t off = 0;
    while (off < len) {
      const size_t n = (len - off) < CHUNK ? (len - off) : CHUNK;
      SIZE_T got = 0;
      if (ReadProcessMemory(proc, (LPVOID)(src + off), out + off, n, &got) && got == n) { off += n; continue; }
      if (ensureDrv()) {
        bool ok = true; off = 0; // restart whole read through drv
        while (off < len) {
          const size_t m = (len - off) < CHUNK ? (len - off) : CHUNK;
          if (!rb::drv::read(drvH, src + off, out + off, (uint32_t)m)) { ok = false; break; }
          off += m;
        }
        return ok;
      }
      return false;
    }
    return true;
  }

  bool tryDirectWrite(uint64_t dst, const void* src, size_t n, LONG& st) {
    SIZE_T wrote = 0;
    if (WriteProcessMemory(proc, (LPVOID)dst, src, n, &wrote) && wrote == n) return true;
    st = ntFromWin32(GetLastError());
    return false;
  }

  bool protect(uint64_t addr, size_t size, uint32_t prot) {
    LONGLONG t0 = qpc();
    LONG st = 0;
    const char* served = "direct";
    bool ok = false;

    DWORD old = 0;
    ok = VirtualProtectEx(proc, (LPVOID)addr, size, prot, &old) != FALSE;
    if (!ok) {
      st = ntFromWin32(GetLastError());
      if (isDenied(st) && ensureDrv()) {
        served = "drv";
        ok = rb::drv::mapProtect(drvH, addr, size, prot);
        st = ok ? 0 : (LONG)0xC0000001;
      }
    }
    char extra[128];
    _snprintf_s(extra, sizeof(extra), _TRUNCATE, "addr=0x%llX len=0x%zX prot=0x%X",
                (unsigned long long)addr, size, prot);
    logCall("protect", served, st, ms(t0, qpc()), extra);
    return ok;
  }

  bool thread(uint64_t entry, uint64_t param) {
    LONGLONG t0 = qpc();
    LONG st = 0;
    const char* served = "direct";
    bool ok = false;

    HANDLE th = CreateRemoteThread(proc, nullptr, 0, (LPTHREAD_START_ROUTINE)entry,
                                   (LPVOID)param, 0, nullptr);
    if (th) {
      served = "direct";
      lastThread = th; // caller waits + closes so status can be sampled first
      ok = true;
    } else {
      st = ntFromWin32(GetLastError());
      if (isDenied(st) && ensureDrv()) {
        served = "drv";
        const DWORD tid = firstThreadOf(pid);
        ok = tid && rb::drv::mapThread(drvH, entry, param, tid);
        st = ok ? 0 : (LONG)0xC0000001;
      }
    }
    char extra[128];
    _snprintf_s(extra, sizeof(extra), _TRUNCATE, "entry=0x%llX ctx=0x%llX",
                (unsigned long long)entry, (unsigned long long)param);
    logCall("thread", served, st, ms(t0, qpc()), extra);
    return ok;
  }

  bool openPid(DWORD p, const char* name) {
    pid = p;
    exeName = name ? name : "?";
    // Try full VM/thread bits first; under EAC those are stripped and OpenProcess
    // fails, so fall back to minimal query + driver. Drop-bits-only breaks the
    // no-driver selftest. ensureDrv() still brings the driver up before first alloc.
    proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                           PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                       FALSE, pid);
    if (!proc)
      proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) { say("  ! OpenProcess failed (%lu)", GetLastError()); return false; }
    mask = queryMask(proc);
    say("  [handle ] granted=0x%08X  %s  pid=%lu", mask, maskName(mask), pid);
    say("  [handle ] VM_READ=%d VM_WRITE=%d VM_OP=%d CREATE_THREAD=%d",
        (mask & PROCESS_VM_READ) ? 1 : 0, (mask & PROCESS_VM_WRITE) ? 1 : 0,
        (mask & PROCESS_VM_OPERATION) ? 1 : 0, (mask & PROCESS_CREATE_THREAD) ? 1 : 0);
    ensureDrv(); // bring the driver up before the first alloc, not lazily after denial
    return true;
  }

  bool openTarget(const wchar_t* exe) {
    const DWORD p = findPid(exe);
    if (!p) return false;
    char narrow[MAX_PATH]{};
    WideCharToMultiByte(CP_ACP, 0, exe, -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
    return openPid(p, narrow);
  }

  ~MapSession() {
    if (proc) CloseHandle(proc);
    if (drvReady) { rb::drv::close(drvH); }
  }
};

// ---------------------------------------------------------------------------
// PE32+
// ---------------------------------------------------------------------------
struct PeView {
  const uint8_t* buf = nullptr;
  size_t size = 0;
  const IMAGE_DOS_HEADER* dos = nullptr;
  const IMAGE_NT_HEADERS64* nt = nullptr;
};

static bool validatePe(const std::vector<uint8_t>& f, PeView& pe) {
  if (f.size() < sizeof(IMAGE_DOS_HEADER)) return false;
  pe.buf = f.data();
  pe.size = f.size();
  pe.dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(f.data());
  if (pe.dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
  if (pe.dos->e_lfanew < 0 || (size_t)pe.dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > f.size())
    return false;
  pe.nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(f.data() + pe.dos->e_lfanew);
  if (pe.nt->Signature != IMAGE_NT_SIGNATURE) return false;
  if (pe.nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) return false;
  if (pe.nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
  if (pe.nt->FileHeader.NumberOfSections > 96) return false;
  return true;
}

static const IMAGE_SECTION_HEADER* sectionTable(const PeView& pe) {
  return IMAGE_FIRST_SECTION(pe.nt);
}

static uint64_t dirRva(const PeView& pe, int idx) {
  if (idx < 0 || idx >= IMAGE_NUMBEROF_DIRECTORY_ENTRIES) return 0;
  return pe.nt->OptionalHeader.DataDirectory[idx].VirtualAddress;
}

static uint32_t dirSize(const PeView& pe, int idx) {
  if (idx < 0 || idx >= IMAGE_NUMBEROF_DIRECTORY_ENTRIES) return 0;
  return pe.nt->OptionalHeader.DataDirectory[idx].Size;
}

static bool stageImage(const PeView& pe, std::vector<uint8_t>& img) {
  const uint32_t sizeOfImage = pe.nt->OptionalHeader.SizeOfImage;
  const uint32_t sizeOfHeaders = pe.nt->OptionalHeader.SizeOfHeaders;
  if (sizeOfImage == 0 || sizeOfImage > (1u << 30)) return false;
  img.assign(sizeOfImage, 0);
  if (sizeOfHeaders > pe.size || sizeOfHeaders > sizeOfImage) return false;
  memcpy(img.data(), pe.buf, sizeOfHeaders);

  const IMAGE_SECTION_HEADER* sec = sectionTable(pe);
  for (WORD i = 0; i < pe.nt->FileHeader.NumberOfSections; ++i) {
    const uint32_t va = sec[i].VirtualAddress;
    uint32_t raw = sec[i].SizeOfRawData;
    const uint32_t vsz = sec[i].Misc.VirtualSize;
    const uint32_t ptr = sec[i].PointerToRawData;
    if (va >= sizeOfImage) return false;
    if (ptr > pe.size) return false;
    if (raw > pe.size - ptr) raw = (uint32_t)(pe.size - ptr);
    if (raw > sizeOfImage - va) raw = sizeOfImage - va;
    uint32_t copy = raw;
    if (vsz && copy > vsz) copy = vsz;
    if (copy) memcpy(img.data() + va, pe.buf + ptr, copy);
  }
  return true;
}

static bool applyRelocations(const PeView& pe, std::vector<uint8_t>& img, int64_t delta) {
  const uint32_t relRva = (uint32_t)dirRva(pe, IMAGE_DIRECTORY_ENTRY_BASERELOC);
  const uint32_t relSize = dirSize(pe, IMAGE_DIRECTORY_ENTRY_BASERELOC);
  if (relRva == 0 || relSize == 0) return true;
  if (relRva >= img.size() || relSize > img.size() - relRva) return false;

  uint32_t off = 0;
  while (off + sizeof(IMAGE_BASE_RELOCATION) <= relSize) {
    IMAGE_BASE_RELOCATION* blk = reinterpret_cast<IMAGE_BASE_RELOCATION*>(img.data() + relRva + off);
    if (blk->SizeOfBlock == 0) break;
    if (off + blk->SizeOfBlock > relSize) return false;
    const uint32_t count = (blk->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
    const WORD* ent = reinterpret_cast<const WORD*>(blk + 1);
    for (uint32_t i = 0; i < count; ++i) {
      const int type = ent[i] >> 12;
      const uint32_t ofs = ent[i] & 0x0FFF;
      if (type == IMAGE_REL_BASED_ABSOLUTE) continue;
      uint64_t target = (uint64_t)blk->VirtualAddress + ofs;
      if (type == IMAGE_REL_BASED_DIR64) {
        if (target + 8 > img.size()) return false;
        uint64_t v;
        memcpy(&v, img.data() + target, 8);
        v += (uint64_t)delta;
        memcpy(img.data() + target, &v, 8);
      } else {
        return false;
      }
    }
    off += blk->SizeOfBlock;
  }
  return true;
}

static bool resolveImports(const PeView& pe, std::vector<uint8_t>& img, DWORD pid) {
  const uint32_t impRva = (uint32_t)dirRva(pe, IMAGE_DIRECTORY_ENTRY_IMPORT);
  if (impRva == 0) return true;
  if (impRva >= img.size()) return false;

  IMAGE_IMPORT_DESCRIPTOR* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(img.data() + impRva);
  for (; desc->Name; ++desc) {
    if ((uint64_t)((uint8_t*)desc - img.data()) + sizeof(*desc) > img.size()) return false;
    if (desc->Name >= img.size()) return false;
    const char* dll = reinterpret_cast<const char*>(img.data() + desc->Name);

    HMODULE local = LoadLibraryA(dll);
    if (!local) { say("  ! import dll not loadable locally: %s", dll); return false; }

    const uint32_t oft = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
    const uint32_t iat = desc->FirstThunk;
    if (oft == 0 || iat == 0) return false;

    std::string owner = baseName(dll);
    uint64_t rbaseTarget = remoteModuleBase(pid, owner);
    if (!rbaseTarget) { say("  ! target missing module: %s", dll); return false; }

    for (uint32_t i = 0;; ++i) {
      uint64_t slotOft = (uint64_t)oft + (uint64_t)i * 8;
      uint64_t slotIat = (uint64_t)iat + (uint64_t)i * 8;
      if (slotOft + 8 > img.size() || slotIat + 8 > img.size()) return false;
      uint64_t thunk;
      memcpy(&thunk, img.data() + slotOft, 8);
      if (thunk == 0) break;

      FARPROC fn = nullptr;
      if (thunk & IMAGE_ORDINAL_FLAG64) {
        WORD ord = (WORD)(thunk & 0xFFFF);
        fn = GetProcAddress(local, reinterpret_cast<LPCSTR>((uintptr_t)ord));
      } else {
        if ((uint32_t)thunk + 2 >= img.size()) return false;
        const char* nm = reinterpret_cast<const char*>(img.data() + (uint32_t)thunk + 2);
        fn = GetProcAddress(local, nm);
      }
      if (!fn) { say("  ! unresolved import in %s#%u", dll, i); return false; }

      std::string realOwner;
      uint64_t realBase = 0;
      if (!localOwner((uint64_t)fn, realOwner, realBase)) {
        realOwner = owner;
        realBase = (uint64_t)local;
      }
      uint64_t rbase = (ieq(realOwner, owner)) ? rbaseTarget : remoteModuleBase(pid, realOwner);
      if (!rbase) { say("  ! target missing forwarder owner: %s", realOwner.c_str()); return false; }
      uint64_t remoteFn = rbase + ((uint64_t)fn - realBase);
      memcpy(img.data() + slotIat, &remoteFn, 8);
    }
  }
  return true;
}

static std::vector<uint64_t> collectTlsCallbacks(const PeView& pe,
                                                 const std::vector<uint8_t>& img,
                                                 uint64_t remoteBase) {
  std::vector<uint64_t> out;
  const uint32_t tlsRva = (uint32_t)dirRva(pe, IMAGE_DIRECTORY_ENTRY_TLS);
  if (tlsRva == 0 || tlsRva + sizeof(IMAGE_TLS_DIRECTORY64) > img.size()) return out;
  IMAGE_TLS_DIRECTORY64 tls;
  memcpy(&tls, img.data() + tlsRva, sizeof(tls));
  const uint64_t preferred = pe.nt->OptionalHeader.ImageBase;
  const uint64_t cbVa = tls.AddressOfCallBacks;
  if (cbVa == 0 || cbVa < preferred) return out;
  const uint64_t cbRva = cbVa - preferred;
  if (cbRva >= img.size()) return out;

  for (int i = 0; i < 256; ++i) {
    uint64_t pos = cbRva + (uint64_t)i * 8;
    if (pos + 8 > img.size()) break;
    uint64_t v;
    memcpy(&v, img.data() + pos, 8);
    if (v == 0 || v < preferred) break;
    uint64_t rva = v - preferred;
    if (rva >= img.size()) break;
    out.push_back(remoteBase + rva);
  }
  return out;
}

// ---------------------------------------------------------------------------
// x64 stub: register .pdata, loop TLS callbacks, DllMain(base,1,0), ExitThread.
// ---------------------------------------------------------------------------
static void put64(std::vector<uint8_t>& c, size_t at, uint64_t v) {
  memcpy(c.data() + at, &v, 8);
}

static std::vector<uint8_t> buildStub(uint64_t tableVa, uint64_t count,
                                      uint64_t entryVa, uint64_t exitThreadVa,
                                      uint64_t rtlAddVa, uint64_t pdataVa,
                                      uint64_t pdataCount, uint64_t statusVa) {
  using b = uint8_t;
  std::vector<b> c;
  auto put = [&](b x) { c.push_back(x); };
  auto zeros8 = [&]() { for (int i = 0; i < 8; ++i) put(0); };

  put(0x53); put(0x56); put(0x57);                    // push rbx,rsi,rdi
  put(0x48); put(0x89); put(0xCB);                    // mov rbx,rcx (image base)

  if (rtlAddVa) {
    put(0x48); put(0xB9); size_t pdImm = c.size(); zeros8();   // mov rcx,pdataVa
    put(0x48); put(0xBA); size_t pcImm = c.size(); zeros8();   // mov rdx,pdataCount
    put(0x49); put(0x89); put(0xD8);                           // mov r8,rbx
    put(0x48); put(0xB8); size_t rtImm = c.size(); zeros8();   // mov rax,RtlAddFunctionTable
    put(0x48); put(0x83); put(0xEC); put(0x20);                // sub rsp,0x20
    put(0xFF); put(0xD0);                                      // call rax
    put(0x48); put(0x83); put(0xC4); put(0x20);                // add rsp,0x20
    put(0x49); put(0xBE); size_t stImm = c.size(); zeros8();   // mov r14,statusVa
    put(0x49); put(0x89); put(0x06);                           // mov [r14],rax
    put64(c, pdImm, pdataVa);
    put64(c, pcImm, pdataCount);
    put64(c, rtImm, rtlAddVa);
    put64(c, stImm, statusVa);
  }

  // TLS callback loop, DLL_PROCESS_ATTACH=1, ordered over the callback array.
  put(0x48); put(0xBE); size_t rsiImm = c.size(); zeros8();  // mov rsi,table
  put(0x48); put(0xBF); size_t rdiImm = c.size(); zeros8();  // mov rdi,count
  size_t loopStart = c.size();
  put(0x48); put(0x85); put(0xFF);                    // test rdi,rdi
  put(0x74); size_t jzOp = c.size(); put(0);          // jz after
  put(0x48); put(0x8B); put(0x06);                    // mov rax,[rsi]
  put(0x48); put(0x89); put(0xD9);                    // mov rcx,rbx
  put(0xBA); put(1); put(0); put(0); put(0);          // mov edx,1
  put(0x45); put(0x31); put(0xC0);                    // xor r8d,r8d
  put(0x48); put(0x83); put(0xEC); put(0x20);         // sub rsp,0x20
  put(0xFF); put(0xD0);                               // call rax
  put(0x48); put(0x83); put(0xC4); put(0x20);         // add rsp,0x20
  put(0x48); put(0x83); put(0xC6); put(0x08);         // add rsi,8
  put(0x48); put(0xFF); put(0xCF);                    // dec rdi
  put(0xEB); size_t jmpOp = c.size(); put(0);         // jmp loopStart
  size_t after = c.size();
  c[jzOp] = (b)(after - (jzOp + 1));
  c[jmpOp] = (b)((int)loopStart - (int)(jmpOp + 1));
  put64(c, rsiImm, tableVa);
  put64(c, rdiImm, count);

  // DllMain(imageBase, DLL_PROCESS_ATTACH, 0)
  put(0x48); put(0x89); put(0xD9);                    // mov rcx,rbx
  put(0xBA); put(1); put(0); put(0); put(0);          // mov edx,1
  put(0x45); put(0x31); put(0xC0);                    // xor r8d,r8d
  put(0x48); put(0xB8); size_t entryImm = c.size(); zeros8(); // mov rax,entry
  put(0x48); put(0x83); put(0xEC); put(0x20);         // sub rsp,0x20
  put(0xFF); put(0xD0);                               // call rax
  put(0x48); put(0x83); put(0xC4); put(0x20);         // add rsp,0x20
  put(0x31); put(0xC9);                               // xor ecx,ecx
  put(0x48); put(0xB8); size_t exitImm = c.size(); zeros8();  // mov rax,ExitThread
  put(0x48); put(0x83); put(0xEC); put(0x20);         // sub rsp,0x20
  put(0xFF); put(0xD0);                               // call rax
  put(0xCC);                                          // int3

  put64(c, entryImm, entryVa);
  put64(c, exitImm, exitThreadVa);
  return c;
}

// ---------------------------------------------------------------------------
// manual map
// ---------------------------------------------------------------------------
static bool manualMap(MapSession& s, const wchar_t* dllPath) {
  auto file = readFile(dllPath);
  if (file.empty()) { say("  ! cannot read dll"); return false; }

  PeView pe;
  if (!validatePe(file, pe)) { say("  ! not a valid PE32+ x64 dll"); return false; }

  const auto& oh = pe.nt->OptionalHeader;
  const uint32_t sizeOfImage = oh.SizeOfImage;
  const uint64_t preferred = oh.ImageBase;
  const bool hasRelocs = (dirRva(pe, IMAGE_DIRECTORY_ENTRY_BASERELOC) != 0);

  constexpr uint32_t RW = 0x04, RX = 0x20, R = 0x02;

  uint64_t remoteBase = 0;
  if (preferred) remoteBase = s.alloc(preferred, sizeOfImage, RW);
  if (!remoteBase) {
    if (!hasRelocs) { say("  ! image not relocatable and preferred base unavailable"); return false; }
    remoteBase = s.alloc(0, sizeOfImage, RW);
  }
  if (!remoteBase) { say("  ! reservation failed on both transports"); return false; }
  say("  image base requested 0x%llX got 0x%llX", (unsigned long long)preferred,
      (unsigned long long)remoteBase);

  std::vector<uint8_t> img;
  if (!stageImage(pe, img)) { say("  ! stage failed"); return false; }

  // TLS callbacks must be read before relocations rewrite the VA fields.
  auto cbs = collectTlsCallbacks(pe, img, remoteBase);

  const int64_t delta = (int64_t)(remoteBase - preferred);
  if (delta != 0 && !applyRelocations(pe, img, delta)) { say("  ! relocation failed"); return false; }
  if (!resolveImports(pe, img, s.pid)) { say("  ! import resolution failed"); return false; }
  if (!s.write(remoteBase, img.data(), img.size())) { say("  ! image write failed"); return false; }

  // .pdata -> RtlAddFunctionTable so C++ EH / SEH unwinds across mapped frames
  const uint32_t excRva = (uint32_t)dirRva(pe, IMAGE_DIRECTORY_ENTRY_EXCEPTION);
  const uint32_t excSize = dirSize(pe, IMAGE_DIRECTORY_ENTRY_EXCEPTION);
  uint64_t rtlAdd = 0, pdataVa = 0, pdataCount = 0;
  if (excRva && excSize >= sizeof(RUNTIME_FUNCTION)) {
    rtlAdd = remoteResolveByName(s.pid, "ntdll.dll", "RtlAddFunctionTable");
    pdataVa = remoteBase + excRva;
    pdataCount = excSize / sizeof(RUNTIME_FUNCTION);
  }

  {
    const IMAGE_SECTION_HEADER* sec = sectionTable(pe);
    const DWORD page = 0x1000;
    for (WORD i = 0; i < pe.nt->FileHeader.NumberOfSections; ++i) {
      uint32_t va = sec[i].VirtualAddress;
      uint32_t vsz = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
      if (!vsz) continue;
      uint32_t prot = R;
      if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) prot = RX;
      else if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) prot = RW;
      s.protect(remoteBase + va, ((SIZE_T)vsz + page - 1) & ~(SIZE_T)(page - 1), prot);
    }
  }

  const uint64_t entry = remoteBase + oh.AddressOfEntryPoint;
  const uint64_t exitThread = remoteResolveByName(s.pid, "kernel32.dll", "ExitThread");
  if (!exitThread) { say("  ! ExitThread not resolvable in target"); return false; }

  const size_t stubAlign = 16;
  std::vector<uint8_t> probe = buildStub(0, cbs.size(), entry, exitThread, rtlAdd, 0, 0, 0);
  size_t codeSize = (probe.size() + stubAlign - 1) & ~(stubAlign - 1);
  size_t stubTotal = codeSize + (cbs.size() ? cbs.size() * 8 : 0) + 16;

  uint64_t stubBase = s.alloc(0, stubTotal, 0x40 /*EXECUTE_READWRITE*/);
  if (!stubBase) { say("  ! stub alloc failed"); return false; }
  uint64_t tableVa = stubBase + codeSize;
  uint64_t statusVa = stubBase + codeSize + cbs.size() * 8;
  std::vector<uint8_t> stub = buildStub(tableVa, cbs.size(), entry, exitThread, rtlAdd, pdataVa, pdataCount, statusVa);
  std::vector<uint8_t> blob(stubTotal, 0);
  memcpy(blob.data(), stub.data(), stub.size());
  for (size_t i = 0; i < cbs.size(); ++i) memcpy(blob.data() + codeSize + i * 8, &cbs[i], 8);
  if (!s.write(stubBase, blob.data(), blob.size())) { say("  ! stub write failed"); return false; }
  FlushInstructionCache(s.proc, (LPCVOID)stubBase, blob.size()); // W^X safety for freshly written code

  say("  tls=%zu pdata=%llu rtlAdd=0x%llX entry=0x%llX stub=0x%llX",
      cbs.size(), (unsigned long long)pdataCount, (unsigned long long)rtlAdd,
      (unsigned long long)entry, (unsigned long long)stubBase);

  const bool ok = s.thread(stubBase, remoteBase);
  if (!ok) { say("  ! thread start failed on both transports"); return false; }

  // Sample status word early: the stub writes it right after RtlAddFunctionTable,
  // before TLS callbacks / entry run, so it is valid almost immediately.
  uint64_t status = 0;
  bool haveStatus = false;
  for (int i = 0; i < 40 && !haveStatus; ++i) {
    if (s.read(statusVa, &status, sizeof(status))) { haveStatus = true; break; }
    Sleep(5);
  }
  if (haveStatus) say("  RtlAddFunctionTable status=%llu (0=ok)", (unsigned long long)status);
  else say("  RtlAddFunctionTable status=<unreadable>");

  if (s.lastThread) {
    const DWORD wr = WaitForSingleObject(s.lastThread, 15000);
    DWORD code = 0;
    GetExitCodeThread(s.lastThread, &code);
    say("  loader thread wait=%lu exit=0x%lX", (unsigned long)wr, (unsigned long)code);
    CloseHandle(s.lastThread);
    s.lastThread = nullptr;
  }
  return true;
}

// ---------------------------------------------------------------------------
int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freq = (double)f.QuadPart;

  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  wchar_t exeName[MAX_PATH] = L"ROB RUN.exe";
  std::wstring dllPath;
  DWORD forcePid = 0;
  bool probeMode = false;
  for (int i = 1; i < argc; ++i) if (wcscmp(argv[i], L"--probe") == 0) probeMode = true;
  if (argc >= 3) {
    bool digits = argv[2][0] != 0;
    for (const wchar_t* p = argv[2]; *p; ++p) if (*p < L'0' || *p > L'9') { digits = false; break; }
    if (digits) forcePid = (DWORD)_wtoi(argv[2]);
    else wcscpy_s(exeName, argv[2]);
  }
  if (argc >= 2) dllPath = argv[1];
  if (argv) LocalFree(argv);

  if (dllPath.empty()) {
    const fs::path root = fs::current_path();
    const fs::path cands[] = {
        root / "rob_run_internal" / "rob_run_internal.dll",
        root.parent_path() / "rob_run_internal" / "rob_run_internal.dll",
        root / "rob_run_internal.dll",
    };
    for (const auto& c : cands) if (fs::exists(c)) { dllPath = c.wstring(); break; }
  }

  say("rb_map — manual mapper (transport split)");
  if (dllPath.empty() && !probeMode) { say("usage: rb_map.exe <dll> [exe-name] | --probe [pid]"); return 2; }
  say("dll: %ls", dllPath.c_str());

  MapSession s;
  const bool opened = forcePid ? s.openPid(forcePid, "pid") : s.openTarget(exeName);
  if (!opened) { say("! target not running / cannot open (%ls)", exeName); return 3; }
  if (probeMode) {
    // read-only probe: attach -> RB_IOCTL_MODULE GameAssembly.dll -> 16-byte read. No alloc/write/thread.
    if (!s.drvReady) { say("probe: drv not ready"); return 4; }
    uint64_t mbase = 0, msize = 0;
    const bool got = rb::drv::module(s.drvH, L"GameAssembly.dll", &mbase, &msize);
    say("probe module GameAssembly.dll hit=%d base=0x%llX size=0x%llX", got, (unsigned long long)mbase, (unsigned long long)msize);
    uint8_t hdr[16]{};
    bool rd = false;
    if (got && mbase) { rd = rb::drv::read(s.drvH, mbase, hdr, sizeof(hdr)); say("probe read16 ok=%d bytes=%02X %02X %02X %02X", rd, hdr[0], hdr[1], hdr[2], hdr[3]); }
    say("result: %s", (got && rd) ? "PROBE-OK" : "PROBE-FAIL");
    return (got && rd) ? 0 : 1;
  }

  const bool ok = manualMap(s, dllPath.c_str());
  say("result: %s", ok ? "MAPPED" : "FAILED");
  return ok ? 0 : 1;
}
