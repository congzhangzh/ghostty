#include "host.h"

// ---------------------------------------------------------------------------
// Drawing: the window menu's "Drawing ▸", how frames reach the screen
//
// - Safe: through the processor (readback: frames read back into memory and
//   painted with GDI), the default;
// - Balanced: DXGI (a flip-model swap chain);
// - Fast: shared OpenGL/Direct3D (WGL_NV_DX_interop2: frames stay on the GPU),
//   greyed with the reason only when a probe this process already made (a
//   start with Fast chosen, or GHOSTTY_PRESENT=interop) found the driver
//   lacks it. The menu never probes: a GL probe on the UI thread while panes
//   render hung on a real Windows runner (2026-12-05). Elsewhere Fast stays
//   enabled and is tried at the next start, which falls back to Safe (said).
//
// The choice is this user's (host.ini `drawing = readback|dxgi|interop`) and
// takes effect at the next start (dxgi.c, present_mode_resolve): choosing one
// asks to restart now or later. GHOSTTY_PRESENT, when set, wins: the menu says
// so and its choices are greyed. Also in the palette, "Drawing: Safe" etc.
//
// A restart starts this exe again with the same command line and quits; the
// new process waits for this one to end (GHOSTTY_RESTART_AFTER, main.c), so
// the open pipe and the quick terminal's key are free again first.

#define IDM_DRAW_NOTE 0x2600  // grayed: the state of things
#define IDM_DRAW_SAFE 0x2610
#define IDM_DRAW_BALANCED 0x2620
#define IDM_DRAW_FAST 0x2630

static const char* const kModes[3] = {"readback", "dxgi", "interop"};

static int mode_index(const char* v) {
  for (int i = 0; i < 3; i++)
    if (v && strcmp(v, kModes[i]) == 0) return i;
  return -1;
}

// The saved choice (0 Safe, 1 Balanced, 2 Fast), or -1: none.
int drawing_saved(void) {
  char v[32];
  return host_ini_get("drawing", v, sizeof(v)) ? mode_index(v) : -1;
}

// What this process runs (the CRT's copy, which the core reads): -1 for a
// mode the menu does not list (swap).
static int drawing_running(void) {
  const char* v = getenv("GHOSTTY_PRESENT");
  return v && *v ? mode_index(v) : 0;
}

static const WCHAR* label(int i) {
  return i == 0 ? tr(L"Safe: through the processor (default)")
         : i == 1 ? tr(L"Balanced: DXGI")
                  : tr(L"Fast: shared OpenGL/Direct3D");
}

void drawing_menu_add(HMENU sys) {
  HMENU m = CreatePopupMenu();
  if (!m) return;
  AppendMenuW(m, MF_STRING | MF_GRAYED, IDM_DRAW_NOTE, tr(L"How frames reach the screen"));
  for (int i = 0; i < 3; i++) AppendMenuW(m, MF_STRING, IDM_DRAW_SAFE + i * 0x10, label(i));
  AppendMenuW(sys, MF_POPUP, (UINT_PTR)m, tr(L"Drawing"));
  drawing_menu_update(sys);
}

// Fast is known to be missing: a probe already ran (never runs one).
static bool fast_missing(const char** why) { return present_probed() && !present_fast_available(why); }

bool drawing_fast_missing(void) { return fast_missing(NULL); }

// The marks.
void drawing_menu_update(HMENU sys) {
  bool env = present_source() == PRESENT_FROM_ENV;
  int saved = drawing_saved(), running = drawing_running();
  int shown = env ? running : saved >= 0 ? saved : 0;
  const char* why = NULL;
  bool fast = !fast_missing(&why);
  if (!env && shown == 2 && !fast) shown = running;  // a saved Fast that cannot run: what runs instead
  WCHAR fast_label[400];
  if (fast) {
    swprintf(fast_label, 400, L"%ls", label(2));
  } else {
    WCHAR* w = utf8_to_utf16(why ? why : "?", -1);
    swprintf(fast_label, 400, L"%ls (%ls%ls)", label(2), tr(L"not available: "), w ? w : L"?");
    free(w);
  }
  ModifyMenuW(sys, IDM_DRAW_FAST, MF_BYCOMMAND | MF_STRING, IDM_DRAW_FAST, fast_label);
  const WCHAR* note = env                 ? tr(L"Set by GHOSTTY_PRESENT")
                      : shown != running ? tr(L"Takes effect at the next start")
                                         : tr(L"How frames reach the screen");
  ModifyMenuW(sys, IDM_DRAW_NOTE, MF_BYCOMMAND | MF_STRING | MF_GRAYED, IDM_DRAW_NOTE, note);
  for (int i = 0; i < 3; i++) {
    bool on = !env && (i < 2 || fast);
    EnableMenuItem(sys, IDM_DRAW_SAFE + i * 0x10, MF_BYCOMMAND | (on ? MF_ENABLED : MF_GRAYED));
    CheckMenuItem(sys, IDM_DRAW_SAFE + i * 0x10, MF_BYCOMMAND | MF_UNCHECKED);
  }
  if (shown >= 0)
    CheckMenuRadioItem(sys, IDM_DRAW_SAFE, IDM_DRAW_FAST, IDM_DRAW_SAFE + shown * 0x10, MF_BYCOMMAND);
}

static void drawing_restart(void) {
  WCHAR exe[MAX_PATH];
  DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return;
  WCHAR pid[24];
  swprintf(pid, 24, L"%lu", GetCurrentProcessId());
  SetEnvironmentVariableW(L"GHOSTTY_RESTART_AFTER", pid);
  STARTUPINFOW si = {sizeof(si)};
  PROCESS_INFORMATION pi = {0};
  WCHAR* cl = _wcsdup(GetCommandLineW());
  BOOL ok = cl && CreateProcessW(exe, cl, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
  DWORD err = GetLastError();
  SetEnvironmentVariableW(L"GHOSTTY_RESTART_AFTER", NULL);
  free(cl);
  if (!ok) {
    fprintf(stderr, "ghostty: drawing: restart failed (error %lu); the choice takes effect at the next start\n", err);
    return;
  }
  fprintf(stderr, "ghostty: drawing: restarting as process %lu\n", pi.dwProcessId);
  Line e = {0};
  put(&e, "{\"kind\":\"drawing_restart\",\"pid\":%lu}", pi.dwProcessId);
  test_event(e.p);
  free(e.p);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  PostQuitMessage(0);
}

// The menu's or the palette's choice: saved, then restart now or later.
void drawing_choose(HWND parent, int i) {
  if (i < 0 || i > 2 || present_source() == PRESENT_FROM_ENV) return;
  if (i == 2 && fast_missing(NULL)) return;
  host_ini_set("drawing", kModes[i]);
  fprintf(stderr, "ghostty: drawing: %s chosen, from the next start\n", kModes[i]);
  Line e = {0};
  put(&e, "{\"kind\":\"drawing\",\"choice\":\"%s\"}", kModes[i]);
  test_event(e.p);
  free(e.p);
  menus_update();
  if (i == drawing_running()) return;  // already so: nothing to restart
  bool now;
  if (g_batch) {
    const char* v = getenv("GHOSTTY_TEST_DRAWING_RESTART");
    now = v && strcmp(v, "1") == 0;
  } else {
    WCHAR text[600];
    swprintf(text, 600, L"%ls\n\n%ls", tr(L"The new drawing takes effect when Ghostty starts again."),
             tr(L"Restart Ghostty now? Its tabs close, and the programs in them."));
    now = MessageBoxW(parent, text, L"Ghostty", MB_YESNO | MB_ICONQUESTION) == IDYES;
  }
  if (now) drawing_restart();
}

bool drawing_command(HWND hwnd, WPARAM wp) {
  UINT id = (UINT)(wp & 0xFFF0);
  if (id < IDM_DRAW_SAFE || id > IDM_DRAW_FAST) return false;
  drawing_choose(hwnd, (int)((id - IDM_DRAW_SAFE) / 0x10));
  return true;
}

// A restarted Ghostty (drawing_restart): the old process ends first, so its
// pipes and the quick terminal's key are free. At most 10 s.
void drawing_restart_wait(void) {
  const char* v = getenv("GHOSTTY_RESTART_AFTER");
  if (!v) return;
  DWORD pid = strtoul(v, NULL, 10);
  SetEnvironmentVariableW(L"GHOSTTY_RESTART_AFTER", NULL);
  _putenv("GHOSTTY_RESTART_AFTER=");
  HANDLE h = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : NULL;
  if (!h) return;
  DWORD r = WaitForSingleObject(h, 10000);
  CloseHandle(h);
  fprintf(stderr, "ghostty: drawing: restarted; process %lu %s\n", pid,
          r == WAIT_OBJECT_0 ? "ended first" : "still runs after 10 s, going on");
}
