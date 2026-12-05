#include "host.h"

// ---------------------------------------------------------------------------
// About, What's new, and the motto
//
// The window menu (Alt+Space, or a right-click on the title bar) has "About
// Ghostty for Windows…" and "What's new…". What's new also opens once after
// an upgrade, when the build has notes (the release kit passes them,
// GHOSTTY_WHATSNEW; a test build has none): the last build seen is kept in
// %LOCALAPPDATA%\ghostty\whatsnew-seen.txt. GHOSTTY_WHATSNEW=off keeps it
// from opening by itself (tests: a modal box would take their typing).
//
// The motto is Ghostty's own; the family line after it comes from pys's
// about.py through the kit (GHOSTTY_FAMILY), so the two never drift.

#ifndef GHOSTTY_WHATSNEW
#define GHOSTTY_WHATSNEW ""
#endif
#ifndef GHOSTTY_FAMILY
#define GHOSTTY_FAMILY ""
#endif

// The owner's motto (2026-11-23: "many agent teams, one immersive
// terminal"), in English everywhere, as in pys; the slogan is it and the
// family line (GHOSTTY_FAMILY, from pys's about.py through the kit).
#define GHOSTTY_MOTTO "many agent teams, one immersive terminal"
const WCHAR* const kMotto = WIDEN(GHOSTTY_MOTTO);
const WCHAR* const kSlogan =
    sizeof(GHOSTTY_FAMILY) > 1 ? WIDEN(GHOSTTY_MOTTO) L" \u00b7 " WIDEN(GHOSTTY_FAMILY) : WIDEN(GHOSTTY_MOTTO);

// GHOSTTY_SLOGAN=false hides the motto in the title bar (as pys's SLOGAN).
bool slogan_shown(void) {
  static int shown = -1;
  if (shown < 0) {
    const char* v = getenv("GHOSTTY_SLOGAN");
    shown = !(v && (strcmp(v, "false") == 0 || strcmp(v, "0") == 0));
  }
  return shown;
}

// The window menu's own items (below 0xF000, multiples of 16: WM_SYSCOMMAND
// keeps the low four bits for itself).
#define IDM_WHATSNEW 0x1020
// IDM_ABOUT, IDM_OPEN_CONFIG, IDM_RELOAD_CONFIG: host.h (menuicons.c gives them icons)

void about_menu_add(HWND hwnd) {
  HMENU m = GetSystemMenu(hwnd, FALSE);
  if (!m) return;
  AppendMenuW(m, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m, MF_STRING, IDM_ABOUT, tr(L"About Ghostty for Windows…"));
  AppendMenuW(m, MF_STRING, IDM_WHATSNEW, tr(L"What's new…"));
  AppendMenuW(m, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m, MF_STRING, IDM_OPEN_CONFIG, tr(L"Open config…"));
  AppendMenuW(m, MF_STRING, IDM_RELOAD_CONFIG, tr(L"Reload config"));
  theme_menu_add(m);  // Theme ▸ (theme.c)
  font_menu_add(m);   // Font ▸ (font.c)
  shell_menu_add(m);  // Shell ▸ (shell.c)
  drawing_menu_add(m);  // Drawing ▸ (drawing.c)
}

// Microsoft's ConPTY is used when its files are beside ghostty.exe (and
// GHOSTTY_CONPTY is not "inbox"), as libghostty decides.
static bool conpty_side_loaded(void) {
  const char* v = getenv("GHOSTTY_CONPTY");
  if (v && strcmp(v, "inbox") == 0) return false;
  WCHAR dir[MAX_PATH], path[MAX_PATH + 32];
  DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  WCHAR* slash = wcsrchr(dir, L'\\');
  if (!slash) return false;
  slash[1] = 0;
  swprintf(path, MAX_PATH + 32, L"%lsconpty.dll", dir);
  if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;
  swprintf(path, MAX_PATH + 32, L"%lsOpenConsole.exe", dir);
  return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

// The lines of BUILDINFO that say which build this is.
static void build_lines(char* out, size_t cap) {
  out[0] = 0;
  size_t used = 0;
  const char* b = GHOSTTY_BUILDINFO;
  while (*b && used + 1 < cap) {
    size_t len = strcspn(b, "\n");
    bool keep = strncmp(b, "release:", 8) == 0 ||
                strncmp(b, "version:", 8) == 0 ||
                strncmp(b, "source:", 7) == 0 ||
                strncmp(b, "family:", 7) == 0;
    if (keep && used + len + 2 < cap) {
      memcpy(out + used, b, len);
      used += len;
      out[used++] = '\n';
      out[used] = 0;
    }
    b += len;
    if (*b == '\n') b++;
  }
}

static void message(HWND owner, const char* title8, const char* text8) {
  WCHAR* title = utf8_to_utf16(title8, -1);
  WCHAR* text = utf8_to_utf16(text8, -1);
  if (title && text) MessageBoxW(owner, text, title, MB_OK | MB_ICONINFORMATION);
  free(title);
  free(text);
}

void show_about(HWND owner) {
  char builds[1024];
  build_lines(builds, sizeof(builds));
  const char* family = GHOSTTY_FAMILY;
  char text[4096];
  snprintf(text, sizeof(text),
           "Ghostty for Windows %s — %s%s%s\n\n"
           "Part of the family: pys (sessions) · Ghostty (immersive "
           "terminal) · Brahman (task flow)\n\n"
           "An unofficial build of Ghostty (ghostty.org)\n\n"
           "%s\n"
           "Releases: https://github.com/congzhangzh/ghostty-release-kit/releases\n"
           "Ghostty: https://ghostty.org\n"
           "%s",
           GHOSTTY_BUILD_TAG, GHOSTTY_MOTTO, *family ? " · " : "", family,
           builds,
           conpty_side_loaded()
               ? "\nIncludes Microsoft's ConPTY (conpty.dll, OpenConsole.exe), "
                 "under its own license: see THIRD-PARTY-NOTICES.txt beside "
                 "ghostty.exe.\n"
               : "");
  message(owner, "About Ghostty for Windows", text);
}

void show_whatsnew(HWND owner) {
  char title[128];
  snprintf(title, sizeof(title), "What's new in Ghostty for Windows %s",
           GHOSTTY_BUILD_TAG);
  const char* notes = GHOSTTY_WHATSNEW;
  message(owner, title, *notes ? notes : "Nothing new in this test build.");
}

// The What's new message of a uv/pip install without +setup (setup.c
// setup_offer_wanted): the notes (or a welcome) and then the offer, Yes = what
// `ghostty +setup --yes` does, No = not now. Either answer is final.
static void setup_offer(HWND parent, const char* notes) {
  char title[128], text[8192];
  snprintf(title, sizeof(title), notes ? "What's new in Ghostty for Windows %s" : "Welcome to Ghostty for Windows %s",
           GHOSTTY_BUILD_TAG);
  snprintf(text, sizeof(text),
           "%s\n\nAdd Ghostty to the Start menu and to Explorer's right-click menu (\"Open Ghostty here\")?\n\n"
           "Yes writes them, as `ghostty +setup` does; `ghostty +setup --remove` takes them away.",
           notes ? notes : "Ghostty was installed with uv or pip, which add no Start menu entry.");
  WCHAR* wt = utf8_to_utf16(title, -1);
  WCHAR* wx = utf8_to_utf16(text, -1);
  int r = wt && wx ? MessageBoxW(parent, wx, wt, MB_YESNO | MB_ICONQUESTION) : IDNO;
  free(wt);
  free(wx);
  setup_offer_seen();
  if (r != IDYES) {
    test_event("{\"kind\":\"setup_offer\",\"ran\":false}");
    return;
  }
  bool ok = setup_offer_run();
  for (Frame* f = g_frames; f; f = f->next) layout(f);  // the title bar's setup button goes
  if (!ok)
    MessageBoxW(parent, tr(L"Ghostty could not write all of the Start menu and Explorer entries: `ghostty +doctor` says why."),
                L"Ghostty", MB_OK | MB_ICONWARNING);
}

bool about_command(HWND hwnd, WPARAM wp) {
  switch (wp & 0xFFF0) {
    case IDM_ABOUT: show_about(hwnd); return true;
    case IDM_WHATSNEW: show_whatsnew(hwnd); return true;
    case IDM_OPEN_CONFIG: config_open(); return true;
    case IDM_RELOAD_CONFIG: config_reload(NULL, false); return true;
  }
  return false;
}

// Once after an upgrade: What's new, if this build has notes and another
// build was seen last (or none). The build is then recorded either way.
void whatsnew_once(HWND parent) {
  if (g_batch) {  // not shown, and not marked seen: the next normal start shows it
    fprintf(stderr, "ghostty: batch mode: what's new not shown (whatsnew-seen.txt left as it is)\n");
    return;
  }
  const char* v = getenv("GHOSTTY_WHATSNEW");
  WCHAR dir[MAX_PATH], path[MAX_PATH + 32];
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return;
  swprintf(path, MAX_PATH + 32, L"%ls\\ghostty", dir);
  CreateDirectoryW(path, NULL);
  swprintf(path, MAX_PATH + 32, L"%ls\\ghostty\\whatsnew-seen.txt", dir);
  char seen[128] = {0};
  FILE* in = _wfopen(path, L"rb");
  if (in) {
    size_t got = fread(seen, 1, sizeof(seen) - 1, in);
    seen[got] = 0;
    fclose(in);
  }
  if (strcmp(seen, GHOSTTY_BUILD_TAG) == 0) {
    // This build was seen: no What's new. A uv/pip install that has not
    // answered the Start menu offer gets it once, as a welcome.
    if (!(v && strcmp(v, "off") == 0) && setup_offer_wanted()) setup_offer(parent, NULL);
    return;
  }
  FILE* out = _wfopen(path, L"wb");
  if (out) {
    fputs(GHOSTTY_BUILD_TAG, out);
    fclose(out);
  }
  if (v && strcmp(v, "off") == 0) return;
  if (*GHOSTTY_WHATSNEW && !setup_offer_wanted()) {
    show_whatsnew(parent);
    return;
  }
  if (setup_offer_wanted()) setup_offer(parent, *GHOSTTY_WHATSNEW ? GHOSTTY_WHATSNEW : NULL);
}
