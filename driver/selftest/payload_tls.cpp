// payload_tls.cpp — selftest DLL with two ordered TLS callbacks.
// Both callbacks and DllMain append distinct markers so the mapper's TLS path
// (collect -> stub loop -> entry) is observable and ordered.
#include <windows.h>

// Force a TLS directory (and thus the .CRT$XLB callback array) into the image.
extern "C" __declspec(thread) int g_tls_probe = 0;

static void mark(const char* s) {
  char p[MAX_PATH];
  DWORD n = GetTempPathA(MAX_PATH, p);
  if (!n) return;
  lstrcatA(p, "rb_tls_markers.txt");
  HANDLE f = CreateFileA(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    DWORD w = 0;
    WriteFile(f, s, (DWORD)lstrlenA(s), &w, nullptr);
    CloseHandle(f);
  }
}

extern "C" void NTAPI tls_cb1(PVOID, DWORD, DWORD) { mark("cb1\n"); }
extern "C" void NTAPI tls_cb2(PVOID, DWORD, DWORD) { mark("cb2\n"); }

#pragma section(".CRT$XLB", long, read)
extern "C" __declspec(allocate(".CRT$XLB")) PVOID p_tls_cb1 = (PVOID)tls_cb1;
extern "C" __declspec(allocate(".CRT$XLB")) PVOID p_tls_cb2 = (PVOID)tls_cb2;

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) mark("main\n");
  return TRUE;
}
