#include "host.h"

// ---------------------------------------------------------------------------
// Short stalls: one log line for each time the main thread stopped answering
// for 250 ms to 5 s (the hang report, reports.c, takes 5 s and more).
//
// The main loop stamps each message it dispatches (g_unit_qpc, g_unit_msg:
// two stores, main.c loop_dispatch) and clears the stamp when it goes back
// to the queue. A thread looks every 50 ms: a stamp 250 ms old is a unit
// still running, or a modal loop (a window being moved or sized, a menu, a
// dialog), which pumps messages inside one dispatch. A WM_NULL sent to the
// main thread tells them apart: a modal loop answers it at once and its
// unit goes on; a stalled thread answers only when it gets back to a queue.
// Idle costs nothing: the main thread is never woken while nothing runs.
//
// %LOCALAPPDATA%\ghostty\stalls.log, one line each (UTC, ms, the message):
//   2026-12-05T17:20:31.123Z 412 ms WM_GHOSTTY_WAKEUP (0x8001) pid 1234
// At 256 KB it becomes stalls.old.log (the one before is replaced): the two
// stay under 512 KB. No dump, no stacks. +doctor counts the lines.

volatile uint64_t g_unit_qpc;  // when the main loop's current dispatch began (0: none)
volatile UINT g_unit_msg;      // its message (0 with a stamp: a frame presented)

#define STALL_MS 250.0
#define STALL_LOG_MAX (256 * 1024)

static const char* msg_name(UINT m) {
  switch (m) {
    case 0: return "present";
    case WM_GHOSTTY_WAKEUP: return "WM_GHOSTTY_WAKEUP";
    case WM_GHOSTTY_TESTCTL: return "WM_GHOSTTY_TESTCTL";
    case WM_TIMER: return "WM_TIMER";
    case WM_PAINT: return "WM_PAINT";
    case WM_SIZE: return "WM_SIZE";
    case WM_KEYDOWN: return "WM_KEYDOWN";
    case WM_SYSKEYDOWN: return "WM_SYSKEYDOWN";
    case WM_CHAR: return "WM_CHAR";
    case WM_LBUTTONDOWN: return "WM_LBUTTONDOWN";
    case WM_LBUTTONUP: return "WM_LBUTTONUP";
    case WM_MOUSEMOVE: return "WM_MOUSEMOVE";
    case WM_MOUSEWHEEL: return "WM_MOUSEWHEEL";
    case WM_COMMAND: return "WM_COMMAND";
    case WM_SYSCOMMAND: return "WM_SYSCOMMAND";
    case WM_NCLBUTTONDOWN: return "WM_NCLBUTTONDOWN";
    case WM_HOTKEY: return "WM_HOTKEY";
    case WM_INPUTLANGCHANGE: return "WM_INPUTLANGCHANGE";
    default: return m >= WM_APP ? "WM_APP+" : "message";
  }
}

bool stalls_path(bool old, WCHAR* out, size_t cap) {
  return host_path(old ? L"stalls.old.log" : L"stalls.log", out, cap);
}

static void stall_log(double ms, UINT m, bool hang) {
  WCHAR dir[MAX_PATH + 32], path[MAX_PATH + 64], old[MAX_PATH + 64];
  if (!host_path(NULL, dir, MAX_PATH + 32) || !stalls_path(false, path, MAX_PATH + 64) ||
      !stalls_path(true, old, MAX_PATH + 64))
    return;
  CreateDirectoryW(dir, NULL);
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (GetFileAttributesExW(path, GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow >= STALL_LOG_MAX))
    MoveFileExW(path, old, MOVEFILE_REPLACE_EXISTING);
  SYSTEMTIME t;
  GetSystemTime(&t);
  char line[200];
  int n;
  if (hang)
    n = snprintf(line, sizeof(line), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ %.0f+ ms %s (0x%04x) pid %lu hang\r\n",
                 t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, ms, msg_name(m), m,
                 GetCurrentProcessId());
  else
    n = snprintf(line, sizeof(line), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ %.0f ms %s (0x%04x) pid %lu\r\n", t.wYear,
                 t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, ms, msg_name(m), m,
                 GetCurrentProcessId());
  if (n <= 0 || n >= (int)sizeof(line)) return;
  // Appends from several Ghostty processes land whole (FILE_APPEND_DATA).
  HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD w;
  WriteFile(h, line, (DWORD)n, &w, NULL);
  CloseHandle(h);
}

static DWORD WINAPI stalls_main(void* arg) {
  (void)arg;
  uint64_t modal = 0;     // the unit the main thread last answered in (a modal loop pumps)
  uint64_t answered = 0;  // when it answered
  bool hung = false;      // a 5 s timeout logged: none again until it answers
  for (;;) {
    Sleep(50);
    uint64_t s = g_unit_qpc;
    UINT m = g_unit_msg;
    if (!s) continue;
    uint64_t since = s == modal ? answered : s;
    if ((double)(qpc() - since) * g_qpc_ms < STALL_MS) continue;
    DWORD_PTR r;
    uint64_t t0 = qpc();
    BOOL ok = SendMessageTimeoutW(g_wakeup_hwnd, WM_NULL, 0, 0, SMTO_NORMAL, 5000, &r);
    uint64_t t1 = qpc();
    if (!ok) {
      // 5 s: the hang report's (reports.c); one line here too, once.
      if (!hung) stall_log((double)(t1 - since) * g_qpc_ms, m, true);
      hung = true;
      continue;
    }
    bool at_once = (double)(t1 - t0) * g_qpc_ms < 20;
    if (!(at_once && g_unit_qpc == s) && !hung) {
      // Not answered until the main thread got back to a queue (or it
      // answered as the unit ended): a stall from `since` to the answer.
      double ms = (double)(t1 - since) * g_qpc_ms;
      if (ms >= STALL_MS) stall_log(ms, m, false);
    }
    // Answered: in this unit, the next stall counts from here (a modal
    // loop pumps inside one dispatch; a unit is never logged twice).
    hung = false;
    modal = s;
    answered = t1;
  }
  return 0;
}

void stalls_start(void) {
  if (getenv("GHOSTTY_NO_REPORTS")) return;
  HANDLE h = CreateThread(NULL, 0, stalls_main, NULL, 0, NULL);
  if (h) CloseHandle(h);
}

// +doctor: short-stall lines in the two logs (not the hang ones), those of
// the last 24 hours, the longest.
int stalls_count(int* day, double* longest) {
  SYSTEMTIME st;
  FILETIME ft;
  GetSystemTime(&st);
  SystemTimeToFileTime(&st, &ft);
  ULARGE_INTEGER u = {.LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime};
  u.QuadPart -= 24ULL * 3600 * 10000000;
  ft.dwLowDateTime = u.LowPart;
  ft.dwHighDateTime = u.HighPart;
  FileTimeToSystemTime(&ft, &st);
  char cut[32];  // ISO times compare as strings
  snprintf(cut, sizeof(cut), "%04d-%02d-%02dT%02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
           st.wSecond);
  int all = 0;
  *day = 0;
  *longest = 0;
  for (int k = 0; k < 2; k++) {
    WCHAR path[MAX_PATH + 64];
    if (!stalls_path(k == 1, path, MAX_PATH + 64)) continue;
    FILE* f = _wfopen(path, L"rb");
    if (!f) continue;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
      if (strlen(line) < 26 || line[4] != '-') continue;
      if (strstr(line, " hang")) continue;  // 5 s and more: the reports row's
      all++;
      if (strncmp(line, cut, 19) >= 0) (*day)++;
      double ms = atof(line + 25);
      if (ms > *longest) *longest = ms;
    }
    fclose(f);
  }
  return all;
}
