// selftest payload — freestanding x64 DLL, no CRT.
// DllMain writes a marker file so the mapper's end-to-end path is observable:
// header/section layout, base relocations, forwarder-safe IAT resolution
// (CreateFileA lives in KernelBase), remote stub, entry invocation.
#include <windows.h>

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    char p[MAX_PATH];
    p[0] = '\0';
    DWORD n = GetTempPathA(MAX_PATH, p);
    if (n && n + 20 < MAX_PATH) {
      lstrcatA(p, "rb_map_selftest.txt");
      HANDLE f = CreateFileA(p, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        const char msg[] = "ok";
        DWORD w = 0;
        WriteFile(f, msg, (DWORD)sizeof(msg) - 1, &w, nullptr);
        CloseHandle(f);
      }
    }
  }
  return TRUE;
}
