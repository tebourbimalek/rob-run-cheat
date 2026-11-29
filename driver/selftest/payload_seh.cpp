// payload B — throws and catches across a mapped frame.
// Requires .pdata registration via RtlAddFunctionTable so the OS unwinder
// resolves handlers inside the manually mapped image.
#include <windows.h>
extern "C" void NTAPI seh_tls_noop(PVOID, DWORD, DWORD) {}
#pragma section(".CRT$XLB", long, read)
extern "C" __declspec(allocate(".CRT$XLB")) PVOID p_seh_cb = (PVOID)seh_tls_noop;
static void mark(const char* s) {
  char p[MAX_PATH]; DWORD n = GetTempPathA(MAX_PATH, p); if (!n) return;
  lstrcatA(p, "rb_seh_markers.txt");
  HANDLE f = CreateFileA(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) { DWORD w = 0; WriteFile(f, s, (DWORD)lstrlenA(s), &w, nullptr); CloseHandle(f); }
}
static void thrower() { throw 42; }            // inner mapped frame throws
static void test_cpp() {                       // outer mapped frame catches
  try { thrower(); } catch (int v) {
    char b[8]; int n=0,d=v,t=0; char tmp[4];
    if (d==0) tmp[t++]='0';
    while (d>0 && t<4) { tmp[t++]=(char)('0'+d%10); d/=10; }
    while (t>0) b[n++]=tmp[--t];
    b[n++]='\n'; b[n]=0;
    mark("cpp-caught\n");
  }
}
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
  if (reason != DLL_PROCESS_ATTACH) return TRUE;
  mark("enter\n"); test_cpp(); mark("after\n"); return TRUE;
}
