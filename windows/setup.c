#define COBJMACROS  // the C call macros for COM (IShellLinkW_SetPath, …):
                    // before any Windows header
#include "host.h"

#include <objbase.h>
#include <objidl.h>
#include <propsys.h>
#include <shlobj.h>
#include <shobjidl.h>

// ---------------------------------------------------------------------------
// `ghostty +setup [--yes] [--remove]` and `ghostty +doctor`, and upstream's
// own +actions.
//
// A package manager that only copies files (`uv tool install`: a wheel has no
// install step) leaves Ghostty without a Start menu entry, so Windows shows no
// toasts for it (they need a shortcut with its AppUserModelID, notify.c), and
// without "Open Ghostty here" in Explorer; and removing the package leaves
// nothing to clean. +setup writes those entries for this ghostty.exe, the same
// ones the installer writes (installer/ghostty.iss [Icons] and [Registry]),
// marks them as its own, and +setup --remove takes away only what it marked.
// +doctor reads, never writes: one line per check, with a fix.
//
// Both run before libghostty starts: it reads the process's command line and
// does not know these actions. Neither starts PowerShell, a script host or a
// debugger, touches the network, or asks for admin rights. The one process
// +doctor starts is this exe again, for upstream's +validate-config.

#define AUMID L"GhosttyForWindows.Ghostty"
#define MARK_DESC L"Ghostty terminal (written by ghostty +setup)"
#define MARK_VALUE \
  L"GhosttySetup"  // in a registry key +setup wrote: the exe it wrote it for
#define INSTALLER_KEY                                                         \
  L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{B571D04E-49C4-" \
  L"4A35-8733-ABF73170E79D}_is1"

// PKEY_AppUserModel_ID ({9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 5).
static const PROPERTYKEY kAumidKey = {
    {0x9F4C2855,
     0x9F79,
     0x4B39,
     {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    5};

static const WCHAR* const kRoots[] = {
    L"Software\\Classes\\Directory\\shell\\GhosttyHere",
    L"Software\\Classes\\Directory\\Background\\shell\\GhosttyHere",
    L"Software\\Classes\\Drive\\shell\\GhosttyHere",
};
static const char* const kRootNames[] = {"a folder", "a folder's background",
                                         "a drive"};

// ---- output: the caller's console, else a message box at the end
// ----------------

static HANDLE
    g_out;  // stdout (a file or pipe), or the attached console's CONOUT$
static bool g_console;  // g_out is a console
static Line g_box;      // the text for a message box, when there is neither

static void out_init(void) {
  if (g_out)
    return;
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  if (h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN) {
    g_out = h;
    g_console = GetFileType(h) == FILE_TYPE_CHAR;
    return;
  }
  if (AttachConsole(ATTACH_PARENT_PROCESS)) {
    HANDLE c = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (c != INVALID_HANDLE_VALUE) {
      g_out = c;
      g_console = true;
      DWORD w;
      WriteConsoleW(c, L"\n", 1, &w,
                    NULL);  // the shell's prompt is already on the line
      return;
    }
  }
  g_out = INVALID_HANDLE_VALUE;
}

static bool g_quiet;  // setup_offer_run: no output, no box

static void say(const char* fmt, ...) {
  if (g_quiet) return;
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  out_init();
  DWORD w;
  if (g_out == INVALID_HANDLE_VALUE) {
    put(&g_box, "%s", buf);
  } else if (g_console) {
    WCHAR* ws = utf8_to_utf16(buf, -1);
    if (ws)
      WriteConsoleW(g_out, ws, (DWORD)wcslen(ws), &w, NULL);
    free(ws);
  } else {
    WriteFile(g_out, buf, (DWORD)strlen(buf), &w, NULL);
  }
}

// The message box, if the text went there (no console, no redirection: the
// `ghostty` of `uv tool install` is a windowed launcher, as is a double click).
static int box(const char* title, UINT flags) {
  if (g_quiet || !g_box.len)
    return 0;
  WCHAR* ws = utf8_to_utf16(g_box.p, -1);
  WCHAR* wt = utf8_to_utf16(title, -1);
  int r = 0;
  if (g_batch)
    fputs(g_box.p, stderr);  // batch mode: no box waiting for a click
  else
    r = MessageBoxW(NULL, ws ? ws : L"", wt ? wt : L"Ghostty", flags);
  free(ws);
  free(wt);
  g_box.len = 0;
  if (g_box.p)
    g_box.p[0] = 0;
  return r;
}

// ---- paths
// -------------------------------------------------------------------------

static bool exe_path(WCHAR* out, DWORD cap) {
  DWORD n = GetModuleFileNameW(NULL, out, cap);
  return n && n < cap;
}

static bool exe_dir(WCHAR* out, DWORD cap) {
  if (!exe_path(out, cap))
    return false;
  WCHAR* slash = wcsrchr(out, L'\\');
  if (!slash)
    return false;
  *slash = 0;
  return true;
}

static bool shortcut_path(WCHAR* out, size_t cap) {
  WCHAR app[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"APPDATA", app, MAX_PATH);
  if (!n || n >= MAX_PATH)
    return false;
  swprintf(out, cap,
           L"%ls\\Microsoft\\Windows\\Start Menu\\Programs\\Ghostty.lnk", app);
  return true;
}

static bool exists(const WCHAR* p) {
  return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

static char* u8(const WCHAR* w) {
  static char buf[4][MAX_PATH * 3];
  static int i;
  char* b = buf[i++ % 4];
  b[0] = 0;
  if (w)
    WideCharToMultiByte(CP_UTF8, 0, w, -1, b, (int)sizeof(buf[0]), NULL, NULL);
  return b;
}

// ---- the Start menu shortcut
// -------------------------------------------------------

typedef enum { LNK_NONE, LNK_OURS, LNK_OTHER } LnkBy;

typedef struct {
  LnkBy by;
  WCHAR target[MAX_PATH];
  WCHAR aumid[128];
} Lnk;

static Lnk lnk_read(const WCHAR* path) {
  Lnk l = {LNK_NONE};
  if (!exists(path))
    return l;
  l.by = LNK_OTHER;
  IShellLinkW* sl = NULL;
  if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                              &IID_IShellLinkW, (void**)&sl)))
    return l;
  IPersistFile* pf = NULL;
  if (SUCCEEDED(
          IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void**)&pf))) {
    if (SUCCEEDED(IPersistFile_Load(pf, path, STGM_READ))) {
      WCHAR desc[256] = {0};
      IShellLinkW_GetDescription(sl, desc, 256);
      if (wcscmp(desc, MARK_DESC) == 0)
        l.by = LNK_OURS;
      IShellLinkW_GetPath(sl, l.target, MAX_PATH, NULL, 0);
      IPropertyStore* ps = NULL;
      if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPropertyStore,
                                               (void**)&ps))) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &kAumidKey, &pv)) &&
            pv.vt == VT_LPWSTR && pv.pwszVal)
          wcsncpy(l.aumid, pv.pwszVal, 127);
        PropVariantClear(&pv);
        IPropertyStore_Release(ps);
      }
    }
    IPersistFile_Release(pf);
  }
  IShellLinkW_Release(sl);
  return l;
}

static HRESULT lnk_write(const WCHAR* path, const WCHAR* exe) {
  IShellLinkW* sl = NULL;
  HRESULT hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IShellLinkW, (void**)&sl);
  if (FAILED(hr))
    return hr;
  WCHAR home[MAX_PATH] = {0};
  GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
  IShellLinkW_SetPath(sl, exe);
  if (home[0])
    IShellLinkW_SetWorkingDirectory(sl, home);
  IShellLinkW_SetDescription(sl, MARK_DESC);
  IShellLinkW_SetIconLocation(sl, exe, 0);
  IPropertyStore* ps = NULL;
  hr = IShellLinkW_QueryInterface(sl, &IID_IPropertyStore, (void**)&ps);
  if (SUCCEEDED(hr)) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_LPWSTR;
    pv.pwszVal = (LPWSTR)AUMID;  // borrowed: never cleared
    hr = IPropertyStore_SetValue(ps, &kAumidKey, &pv);
    if (SUCCEEDED(hr))
      hr = IPropertyStore_Commit(ps);
    IPropertyStore_Release(ps);
  }
  if (SUCCEEDED(hr)) {
    IPersistFile* pf = NULL;
    hr = IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void**)&pf);
    if (SUCCEEDED(hr)) {
      hr = IPersistFile_Save(pf, path, TRUE);
      IPersistFile_Release(pf);
    }
  }
  IShellLinkW_Release(sl);
  return hr;
}

// ---- "Open Ghostty here"
// -----------------------------------------------------------

typedef struct {
  bool present;
  bool ours;  // it has the MARK_VALUE
  WCHAR command[MAX_PATH * 2];
  WCHAR command_exe[MAX_PATH];  // the program its command runs
} Here;

static void reg_string(HKEY k,
                       const WCHAR* sub,
                       const WCHAR* name,
                       WCHAR* out,
                       DWORD cap_chars) {
  DWORD bytes = cap_chars * sizeof(WCHAR);
  out[0] = 0;
  if (RegGetValueW(k, sub, name, RRF_RT_REG_SZ, NULL, out, &bytes) !=
      ERROR_SUCCESS)
    out[0] = 0;
}

static Here here_read(const WCHAR* key) {
  Here h = {0};
  HKEY k;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_READ, &k) != ERROR_SUCCESS)
    return h;
  h.present = true;
  WCHAR mark[MAX_PATH];
  reg_string(k, NULL, MARK_VALUE, mark, MAX_PATH);
  h.ours = mark[0] != 0;
  reg_string(k, L"command", NULL, h.command, MAX_PATH * 2);
  RegCloseKey(k);
  // "C:\...\ghostty.exe" --working-directory=...: the quoted program.
  const WCHAR* c = h.command;
  if (*c == L'"') {
    const WCHAR* e = wcschr(c + 1, L'"');
    if (e && e - c - 1 < MAX_PATH) {
      wcsncpy(h.command_exe, c + 1, (size_t)(e - c - 1));
      h.command_exe[e - c - 1] = 0;
    }
  }
  return h;
}

static LSTATUS set_sz(HKEY k, const WCHAR* name, const WCHAR* v) {
  return RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v,
                        (DWORD)((wcslen(v) + 1) * sizeof(WCHAR)));
}

// A shell verb under HKCU\key: its label, this exe's icon, the mark, and the
// command.
static LSTATUS verb_write(const WCHAR* key, const WCHAR* label,
                          const WCHAR* exe, const WCHAR* command) {
  HKEY k, c;
  LSTATUS r = RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE,
                              NULL, &k, NULL);
  if (r != ERROR_SUCCESS)
    return r;
  WCHAR quoted[MAX_PATH + 4];
  swprintf(quoted, MAX_PATH + 4, L"\"%ls\"", exe);
  r = set_sz(k, NULL, label);
  if (r == ERROR_SUCCESS)
    r = set_sz(k, L"Icon", quoted);
  if (r == ERROR_SUCCESS)
    r = set_sz(k, MARK_VALUE, exe);
  if (r == ERROR_SUCCESS)
    r = RegCreateKeyExW(k, L"command", 0, NULL, 0, KEY_WRITE, NULL, &c, NULL);
  if (r == ERROR_SUCCESS) {
    r = set_sz(c, NULL, command);
    RegCloseKey(c);
  }
  RegCloseKey(k);
  return r;
}

static LSTATUS here_write(const WCHAR* key, const WCHAR* exe) {
  WCHAR command[MAX_PATH * 2];
  // %V is the folder; "\." keeps a drive root ("C:\") from ending in \" (as the
  // installer does).
  swprintf(command, MAX_PATH * 2, L"\"%ls\" --working-directory=\"%%V\\.\"",
           exe);
  return verb_write(key, L"Open Ghostty here", exe, command);
}

// ---- the other entries: "Run in Ghostty" on scripts, App Paths -------------
//
// "Run in Ghostty" on the right-click menu of scripts (.ps1 .bat .cmd .py
// .sh): a verb under HKCU\Software\Classes\SystemFileAssociations\<ext>\shell,
// beside the others; the default verb (double-click) is never touched. It runs
// the script in a new Ghostty window, in the script's folder (%W), and the
// window stays when the script ends (wait-after-command). Each extension's
// runner is found when +setup runs; one that is not installed gets no entry.
// The script's path goes to the runner as one argument, never through a
// shell's parsing (for WSL it is bash's $0, turned into a Linux path).
//
// App Paths (HKCU\...\CurrentVersion\App Paths\ghostty.exe): `ghostty` in
// Win+R and in Explorer's address bar starts this exe; from the address bar
// in that folder: Explorer starts it there, and an unset working-directory is
// the folder Ghostty was started in, unless that is System32 or this exe's own
// (src/os/desktop.zig launchedInChosenDir).

#define NRUN 5
static const WCHAR* const kRunExts[NRUN] = {L".ps1", L".bat", L".cmd", L".py",
                                            L".sh"};
#define APP_PATHS_KEY \
  L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\ghostty.exe"

static void run_key(int i, WCHAR* out, size_t cap) {
  swprintf(out, cap,
           L"Software\\Classes\\SystemFileAssociations\\%ls\\shell\\GhosttyRun",
           kRunExts[i]);
}

// %var%\rel, if that file is there.
static bool env_file(const WCHAR* var, const WCHAR* rel, WCHAR* out,
                     size_t cap) {
  WCHAR base[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(var, base, MAX_PATH);
  if (!n || n >= MAX_PATH)
    return false;
  swprintf(out, cap, L"%ls\\%ls", base, rel);
  return exists(out);
}

// `name` in a folder on PATH (only PATH: SearchPathW looks in this exe's
// folder and the current one first), not under `skip` (lower case).
static bool on_path(const WCHAR* name, const WCHAR* skip, WCHAR* out,
                    size_t cap) {
  static WCHAR path[32768];
  DWORD n = GetEnvironmentVariableW(L"PATH", path, 32768);
  if (!n || n >= 32768)
    return false;
  for (WCHAR *ctx = NULL, *d = wcstok(path, L";", &ctx); d;
       d = wcstok(NULL, L";", &ctx)) {
    if (!*d)
      continue;
    swprintf(out, cap, L"%ls%ls%ls", d,
             d[wcslen(d) - 1] == L'\\' ? L"" : L"\\", name);
    if (!exists(out))
      continue;
    WCHAR low[MAX_PATH];
    wcsncpy(low, out, MAX_PATH - 1);
    low[MAX_PATH - 1] = 0;
    _wcslwr(low);
    if (skip && wcsstr(low, skip))
      continue;
    return true;
  }
  return false;
}

static bool wsl_distro(void) {
  WCHAR v[128];
  DWORD bytes = sizeof(v);
  return RegGetValueW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss",
                      L"DefaultDistribution", RRF_RT_REG_SZ, NULL, v,
                      &bytes) == ERROR_SUCCESS;
}

// The program that runs a script of extension kRunExts[i], and the arguments
// around its path ("%1"); false when none is installed.
static bool run_runner(int i, WCHAR* prog, size_t cap, const WCHAR** args) {
  switch (i) {
    case 0:  // PowerShell 7, else Windows PowerShell (its execution policy holds)
      *args = L"-NoLogo -File \"%1\"";
      return on_path(L"pwsh.exe", NULL, prog, cap) ||
             env_file(L"ProgramFiles", L"PowerShell\\7\\pwsh.exe", prog, cap) ||
             env_file(L"SystemRoot",
                      L"System32\\WindowsPowerShell\\v1.0\\powershell.exe", prog,
                      cap);
    case 1:
    case 2:
      *args = L"/d /c \"%1\"";
      return env_file(L"SystemRoot", L"System32\\cmd.exe", prog, cap);
    case 3:  // the Python launcher, else python (not the Store's stand-in)
      *args = L"\"%1\"";
      return on_path(L"py.exe", NULL, prog, cap) ||
             env_file(L"SystemRoot", L"py.exe", prog, cap) ||
             env_file(L"LOCALAPPDATA", L"Programs\\Python\\Launcher\\py.exe",
                      prog, cap) ||
             on_path(L"python.exe", L"\\windowsapps\\", prog, cap);
    case 4:  // Git's bash, else WSL's default distribution
      *args = L"\"%1\"";
      if (env_file(L"ProgramFiles", L"Git\\bin\\bash.exe", prog, cap) ||
          on_path(L"bash.exe", L"\\system32\\", prog, cap))
        return true;
      // bash -c 'exec bash "$(wslpath -u "$0")"' <the script>
      *args = L"-e bash -c \"exec bash \\\"$(wslpath -u \\\"$0\\\")\\\"\" \"%1\"";
      return wsl_distro() &&
             env_file(L"SystemRoot", L"System32\\wsl.exe", prog, cap);
  }
  return false;
}

static LSTATUS run_write(const WCHAR* key, const WCHAR* exe, const WCHAR* prog,
                         const WCHAR* args) {
  WCHAR command[MAX_PATH * 4];
  // %W is the script's folder ("\." as above).
  swprintf(command, MAX_PATH * 4,
           L"\"%ls\" --working-directory=\"%%W\\.\" --wait-after-command=true "
           L"-e \"%ls\" %ls",
           exe, prog, args);
  return verb_write(key, L"Run in Ghostty", exe, command);
}

static LSTATUS app_paths_write(const WCHAR* exe) {
  HKEY k;
  LSTATUS r = RegCreateKeyExW(HKEY_CURRENT_USER, APP_PATHS_KEY, 0, NULL, 0,
                              KEY_WRITE, NULL, &k, NULL);
  if (r != ERROR_SUCCESS)
    return r;
  WCHAR dir[MAX_PATH];
  wcsncpy(dir, exe, MAX_PATH - 1);
  dir[MAX_PATH - 1] = 0;
  WCHAR* slash = wcsrchr(dir, L'\\');
  if (slash)
    *slash = 0;
  r = set_sz(k, NULL, exe);
  if (r == ERROR_SUCCESS)
    r = set_sz(k, L"Path", dir);
  if (r == ERROR_SUCCESS)
    r = set_sz(k, MARK_VALUE, exe);
  RegCloseKey(k);
  return r;
}

// Every registry entry +setup writes, in order: "Open Ghostty here" (3),
// "Run in Ghostty" (NRUN), App Paths.
#define NENT (3 + NRUN + 1)
typedef struct {
  WCHAR key[300];
  char name[96];
  Here h;
  bool can;  // it can be written (a script's runner is installed)
  WCHAR prog[MAX_PATH];
  const WCHAR* args;
} Ent;

static void entries(Ent* e) {
  for (int i = 0; i < NENT; i++) {
    memset(&e[i], 0, sizeof(e[i]));
    e[i].can = true;
    if (i < 3) {
      wcscpy(e[i].key, kRoots[i]);
      snprintf(e[i].name, sizeof(e[i].name), "\"Open Ghostty here\" on %s",
               kRootNames[i]);
    } else if (i < 3 + NRUN) {
      run_key(i - 3, e[i].key, 300);
      char* x = u8(kRunExts[i - 3]);
      snprintf(e[i].name, sizeof(e[i].name), "\"Run in Ghostty\" on %s files",
               x ? x : "?");
      e[i].can = run_runner(i - 3, e[i].prog, MAX_PATH, &e[i].args);
    } else {
      wcscpy(e[i].key, APP_PATHS_KEY);
      snprintf(e[i].name, sizeof(e[i].name),
               "App Paths (`ghostty` in Win+R and Explorer's address bar)");
    }
    e[i].h = here_read(e[i].key);
  }
}

static LSTATUS entry_write(const Ent* e, int i, const WCHAR* exe) {
  if (i < 3)
    return here_write(e->key, exe);
  if (i < 3 + NRUN)
    return run_write(e->key, exe, e->prog, e->args);
  return app_paths_write(exe);
}

static bool installer_present(WCHAR* where, DWORD cap) {
  HKEY k;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, INSTALLER_KEY, 0, KEY_READ, &k) !=
          ERROR_SUCCESS &&
      RegOpenKeyExW(HKEY_LOCAL_MACHINE, INSTALLER_KEY, 0, KEY_READ, &k) !=
          ERROR_SUCCESS)
    return false;
  reg_string(k, NULL, L"InstallLocation", where, cap);
  RegCloseKey(k);
  return true;
}

// ---- +setup
// ------------------------------------------------------------------------

// Can the answer to "write these?" be read? Yes from a redirected stdin
// (`echo y | ghostty +setup`) or a message box; not from the console a shell
// started this from: a shell does not wait for a windowed program, so a typed
// answer would go to the shell, not here.
typedef enum { ASK_STDIN, ASK_BOX, ASK_NO } AskHow;

static AskHow ask_how(void) {
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  DWORD t =
      in && in != INVALID_HANDLE_VALUE ? GetFileType(in) : FILE_TYPE_UNKNOWN;
  if (t == FILE_TYPE_PIPE || t == FILE_TYPE_DISK)
    return ASK_STDIN;
  out_init();
  if (g_out == INVALID_HANDLE_VALUE && !g_batch)
    return ASK_BOX;
  return ASK_NO;
}

static bool read_yes(void) {
  char buf[16] = {0};
  DWORD n = 0;
  if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, sizeof(buf) - 1, &n, NULL))
    return false;
  return n && (buf[0] == 'y' || buf[0] == 'Y');
}

static int setup_run(bool yes, bool remove) {
  WCHAR exe[MAX_PATH], lnk[MAX_PATH + 96], inst[MAX_PATH] = {0};
  if (!exe_path(exe, MAX_PATH) || !shortcut_path(lnk, MAX_PATH + 96)) {
    say("ghostty +setup: cannot find this exe or %%APPDATA%%\n");
    return 1;
  }
  Lnk l = lnk_read(lnk);
  static Ent e[NENT];
  entries(e);
  bool installer = installer_present(inst, MAX_PATH);

  // What it would do, one line each.
  bool any = false;
  say(remove ? "ghostty +setup --remove: what it takes away (only what +setup "
               "wrote):\n"
             : "ghostty +setup: what it writes, for %s:\n",
      u8(exe));
  if (installer)
    say("  - the installer's Ghostty is installed%s%s: its entries are left "
        "alone\n",
        inst[0] ? " in " : "", inst[0] ? u8(inst) : "");
  bool do_lnk = remove ? l.by == LNK_OURS : l.by != LNK_OTHER;
  if (do_lnk)
    any = true;
  say("  - Start menu shortcut %s: %s\n", u8(lnk),
      l.by == LNK_OTHER
          ? "not written by +setup (the installer's or another's): left alone"
      : remove ? (l.by == LNK_OURS ? "removed" : "none to remove")
               : (l.by == LNK_OURS ? "rewritten for this exe (AppUserModelID "
                                     "GhosttyForWindows.Ghostty, for toasts)"
                                   : "written (AppUserModelID "
                                     "GhosttyForWindows.Ghostty, for toasts)"));
  bool do_ent[NENT];
  for (int i = 0; i < NENT; i++) {
    Here* h = &e[i].h;
    do_ent[i] = remove ? h->present && h->ours
                       : (!h->present || h->ours) && e[i].can;
    if (do_ent[i])
      any = true;
    char how[MAX_PATH * 3 + 64] = "";
    if (!remove && e[i].can && e[i].prog[0])
      snprintf(how, sizeof(how), " (runs it with %s)", u8(e[i].prog));
    say("  - %s (HKCU\\%s): %s%s\n", e[i].name, u8(e[i].key),
        h->present && !h->ours ? "not written by +setup: left alone"
        : remove   ? (h->present ? "removed" : "none to remove")
        : !e[i].can ? "not written: nothing to run these with is installed"
                    : (h->present ? "rewritten for this exe" : "written"),
        how);
  }
  // The taskbar jump list goes with the shortcut (its AppUserModelID).
  bool do_jump = remove ? l.by == LNK_OURS : l.by != LNK_OTHER;
  say("  - the taskbar jump list (New window, one per shell, recent folders): %s\n",
      !do_jump ? "left alone (the shortcut is not +setup's)"
      : remove ? "removed"
               : "written (Ghostty writes it again at each start)");
  if (!any) {
    say("Nothing to do.\n");
    box("Ghostty setup", MB_OK | MB_ICONINFORMATION);
    return 0;
  }

  if (!yes) {
    switch (ask_how()) {
      case ASK_STDIN:
        say("Go ahead? [y/N] ");
        if (!read_yes()) {
          say("\nNothing changed.\n");
          return 1;
        }
        say("\n");
        break;
      case ASK_BOX:
        put(&g_box, "\nGo ahead?");
        if (box("Ghostty setup", MB_YESNO | MB_ICONQUESTION) != IDYES)
          return 1;
        break;
      case ASK_NO:
        say("Nothing changed: run `ghostty +setup%s --yes` to do it (a shell "
            "does not wait for Ghostty, "
            "so it cannot take an answer here).\n",
            remove ? " --remove" : "");
        box("Ghostty setup", MB_OK | MB_ICONINFORMATION);
        return 2;
    }
  }

  int failed = 0;
  if (do_lnk) {
    if (remove) {
      if (!DeleteFileW(lnk))
        failed++,
            say("❌ the shortcut: not removed (error %lu)\n", GetLastError());
      else
        say("✅ the shortcut: removed\n");
    } else {
      HRESULT hr = lnk_write(lnk, exe);
      if (FAILED(hr))
        failed++, say("❌ the shortcut: not written (HRESULT 0x%08lx)\n",
                      (unsigned long)hr);
      else
        say("✅ the shortcut: written\n");
    }
  }
  for (int i = 0; i < NENT; i++) {
    if (!do_ent[i])
      continue;
    LSTATUS r = remove ? RegDeleteTreeW(HKEY_CURRENT_USER, e[i].key)
                       : entry_write(&e[i], i, exe);
    if (r != ERROR_SUCCESS)
      failed++, say("❌ %s: error %ld\n", e[i].name, (long)r);
    else
      say("✅ %s: %s\n", e[i].name, remove ? "removed" : "written");
  }
  if (do_jump) {
    const char* why = NULL;
    bool ok = remove ? jumplist_remove() : jumplist_write(&why);
    if (ok)
      say("✅ the taskbar jump list: %s\n", remove ? "removed" : "written");
    else
      say("⚠️ the taskbar jump list: not %s%s%s\n", remove ? "removed" : "written",
          why ? ": " : "", why ? why : "");  // not counted as a failure: Wine has none
  }
  // Explorer and the Start menu keep icons in a cache: a shortcut written for an
  // exe that had no icon before (builds before 20261128.5) would keep the blank one.
  SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
  if (!remove && !failed)
    say("Done. `ghostty +doctor` checks it; `ghostty +setup --remove` takes it "
        "away.\n");
  box("Ghostty setup", MB_OK | (failed ? MB_ICONWARNING : MB_ICONINFORMATION));
  return failed ? 1 : 0;
}

// ---- +doctor
// -----------------------------------------------------------------------

static int g_bad, g_warn;

static void check(int level, const char* what, const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (level == 2)
    g_bad++;
  if (level == 1)
    g_warn++;
  say("%s %s: %s\n", level == 2 ? "❌" : level == 1 ? "⚠️" : "✅", what, buf);
}

typedef LONG(WINAPI* RtlGetVersionFn)(OSVERSIONINFOW*);
typedef BOOL(WINAPI* IsWow64Process2Fn)(HANDLE, USHORT*, USHORT*);

// Runs this exe with `args` (upstream's own +action), its output in out.
// Returns its exit code, or -1 (it could not start, or took over 15 s).
// The output goes to a temporary file, not a pipe: upstream's actions end
// their stdout with File.Writer.end(), which sets the file's length; on a
// pipe that fails, and +validate-config then exits 1 with no output when
// there is nothing to report.
static int run_self(const WCHAR* args, char* out, size_t cap) {
  out[0] = 0;
  WCHAR exe[MAX_PATH], cmd[MAX_PATH + 64], tmpdir[MAX_PATH], tmp[MAX_PATH];
  if (!exe_path(exe, MAX_PATH) || !GetTempPathW(MAX_PATH, tmpdir) ||
      !GetTempFileNameW(tmpdir, L"gdr", 0, tmp))
    return -1;
  swprintf(cmd, MAX_PATH + 64, L"\"%ls\" %ls", exe, args);
  SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
  HANDLE f = CreateFileW(tmp, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_TEMPORARY, NULL);
  if (f == INVALID_HANDLE_VALUE)
    return -1;
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = f;
  si.hStdError = f;
  PROCESS_INFORMATION pi;
  SetEnvironmentVariableW(L"GHOSTTY_BATCH", L"1");
  BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL,
                           NULL, &si, &pi);
  SetEnvironmentVariableW(L"GHOSTTY_BATCH", NULL);
  int code = -1;
  if (ok) {
    if (WaitForSingleObject(pi.hProcess, 15000) == WAIT_OBJECT_0) {
      DWORD c = 0;
      GetExitCodeProcess(pi.hProcess, &c);
      code = (int)c;
    } else {
      TerminateProcess(pi.hProcess, 1);  // never left behind
      WaitForSingleObject(pi.hProcess, 2000);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    DWORD n = 0;
    SetFilePointer(f, 0, NULL, FILE_BEGIN);
    if (ReadFile(f, out, (DWORD)(cap - 1), &n, NULL))
      out[n] = 0;
  }
  CloseHandle(f);
  DeleteFileW(tmp);
  return code;
}

static int count_files(const WCHAR* dir) {
  WCHAR pat[MAX_PATH + 8];
  swprintf(pat, MAX_PATH + 8, L"%ls\\*", dir);
  WIN32_FIND_DATAW fd;
  HANDLE f = FindFirstFileW(pat, &fd);
  if (f == INVALID_HANDLE_VALUE)
    return 0;
  int n = 0;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
      n++;
  } while (FindNextFileW(f, &fd));
  FindClose(f);
  return n;
}

static int doctor_run(void) {
  WCHAR exe[MAX_PATH], dir[MAX_PATH], p[MAX_PATH + 96];
  exe_path(exe, MAX_PATH);
  exe_dir(dir, MAX_PATH);
  say("ghostty +doctor: %s\n", u8(exe));

  // The build.
  ghostty_info_s gi = ghostty_info();
  check(0, "version", "%s (libghostty %.*s)", GHOSTTY_BUILD_TAG,
        (int)gi.version_len, gi.version);

  // Windows.
  OSVERSIONINFOW v = {sizeof(v)};
  RtlGetVersionFn rgv = (RtlGetVersionFn)(void*)GetProcAddress(
      GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
  if (rgv)
    rgv(&v);
  if (v.dwMajorVersion == 10 && v.dwBuildNumber >= 22000)
    check(0, "Windows", "11 (build %lu)", v.dwBuildNumber);
  else if (v.dwMajorVersion == 10)
    check(1, "Windows",
          "10 (build %lu): not tested; Windows 11 is the supported one",
          v.dwBuildNumber);
  else
    check(2, "Windows", "%lu.%lu (build %lu): not supported; Windows 11 is",
          v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);

  // The architecture: this build's and Windows'.
#if defined(__aarch64__) || defined(_M_ARM64)
  const char* built = "arm64";
#else
  const char* built = "x86_64";
#endif
  USHORT proc = 0, native = 0;
  IsWow64Process2Fn iw = (IsWow64Process2Fn)(void*)GetProcAddress(
      GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2");
  if (iw)
    iw(GetCurrentProcess(), &proc, &native);
  const char* native_arch = native == IMAGE_FILE_MACHINE_ARM64   ? "arm64"
                            : native == IMAGE_FILE_MACHINE_AMD64 ? "x86_64"
                                                                 : "";
  if (!native_arch[0] || strcmp(native_arch, built) == 0)
    check(0, "architecture", "%s%s", built,
          native_arch[0] ? " on "
                           "Windows of the same architecture"
                         : "");
  else
    check(1, "architecture",
          "a %s build on %s Windows (emulated): the %s build runs natively",
          built, native_arch, native_arch);

  // The GPU and the way frames would be presented.
  char gpu[512];
  int glevel = present_doctor(gpu, sizeof(gpu));
  check(glevel, "graphics", "%s", gpu);

  // Ghostty's icon in the exe (the taskbar, Alt+Tab, the Start menu and Explorer show it).
  UINT icons = ExtractIconExW(exe, -1, NULL, NULL, 0);
  if (icons > 0)
    check(0, "icon", "in the exe (%u)", icons);
  else
    check(2, "icon", "none in the exe: the taskbar shows a blank one; this build lacks its resources, reinstall");

  // ConPTY beside the exe.
  WCHAR dll[MAX_PATH + 32], oc[MAX_PATH + 32];
  swprintf(dll, MAX_PATH + 32, L"%ls\\conpty.dll", dir);
  swprintf(oc, MAX_PATH + 32, L"%ls\\OpenConsole.exe", dir);
  if (exists(dll) && exists(oc))
    check(0, "ConPTY",
          "Microsoft's conpty.dll and OpenConsole.exe beside the exe");
  else
    check(1, "ConPTY",
          "no conpty.dll / OpenConsole.exe beside the exe: Windows' own ConPTY "
          "is used (older); "
          "reinstall the full package to get them");

  // Resources: themes and shell integration.
  WCHAR res[MAX_PATH + 32], themes[MAX_PATH + 64], si[MAX_PATH + 64];
  DWORD rn = GetEnvironmentVariableW(L"GHOSTTY_RESOURCES_DIR", res, MAX_PATH);
  if (!rn || rn >= MAX_PATH)
    swprintf(res, MAX_PATH + 32, L"%ls\\share\\ghostty", dir);
  swprintf(themes, MAX_PATH + 64, L"%ls\\themes", res);
  swprintf(si, MAX_PATH + 64, L"%ls\\shell-integration", res);
  if (exists(themes) && exists(si))
    check(0, "resources", "%s (themes, shell integration)", u8(res));
  else
    check(2, "resources",
          "%s has no %s: reinstall the full package (or set "
          "GHOSTTY_RESOURCES_DIR)",
          u8(res), !exists(themes) ? "themes" : "shell-integration");

  // The config: where, and upstream's own check of it.
  WCHAR cfg[MAX_PATH + 64] = {0};
  const WCHAR* names[] = {L"config.ghostty", L"config"};
  for (int i = 0; i < 2 && !cfg[0]; i++)
    if (host_path(names[i], p, MAX_PATH + 96) && exists(p))
      wcscpy(cfg, p);
  static char outbuf[8192];
  int rc = run_self(L"+validate-config", outbuf, sizeof(outbuf));
  char first[256] = {0};
  sscanf(outbuf, "%255[^\r\n]", first);
  if (rc == 0)
    check(0, "config", "%s: valid",
          cfg[0] ? u8(cfg) : "no config file (the defaults)");
  else if (rc < 0)
    check(
        1, "config",
        "%s: could not be checked (`ghostty +validate-config` did not finish)",
        cfg[0] ? u8(cfg) : "no config file");
  else
    check(2, "config", "%s: %s (see `ghostty +validate-config`)",
          cfg[0] ? u8(cfg) : "the config", first[0] ? first : "not valid");

  // The shell a new tab starts: the config's `command`, else cmd.exe.
  rc = run_self(L"+show-config", outbuf, sizeof(outbuf));
  char command[512] = {0};
  for (char* line = outbuf; line && *line;) {
    char* nl = strchr(line, '\n');
    if (strncmp(line, "command = ", 10) == 0) {
      size_t n = (size_t)((nl ? nl : line + strlen(line)) - (line + 10));
      if (n >= sizeof(command))
        n = sizeof(command) - 1;
      memcpy(command, line + 10, n);
      command[n] = 0;
      char* cr = strchr(command, '\r');
      if (cr)
        *cr = 0;
    }
    line = nl ? nl + 1 : NULL;
  }
  char prog[512];
  const char* c = command[0] ? command : "cmd.exe";
  if (strncmp(c, "direct:", 7) == 0)
    c += 7;
  if (strncmp(c, "shell:", 6) == 0)
    c += 6;
  sscanf(c, c[0] == '"' ? "\"%511[^\"]" : "%511s", prog);
  WCHAR* wprog = utf8_to_utf16(prog, -1);
  WCHAR found[MAX_PATH] = {0};
  bool ok = wprog && (exists(wprog) ||
                      SearchPathW(NULL, wprog, L".exe", MAX_PATH, found, NULL));
  if (ok)
    check(0, "shell", "%s%s%s", command[0] ? command : "cmd.exe (the default)",
          found[0] ? " = " : "", found[0] ? u8(found) : "");
  else
    check(2, "shell", "%s: %s not found; fix `command` in the config",
          command[0] ? command : "cmd.exe", prog);
  free(wprog);

  // The Start menu shortcut (toasts need its AppUserModelID).
  WCHAR lnk[MAX_PATH + 96];
  Lnk l = {LNK_NONE};
  if (shortcut_path(lnk, MAX_PATH + 96))
    l = lnk_read(lnk);
  if (l.by == LNK_NONE)
    check(1, "Start menu",
          "no Ghostty shortcut: no toasts (balloons instead); run `ghostty "
          "+setup`");
  else if (wcscmp(l.aumid, AUMID) != 0)
    check(1, "Start menu",
          "%s has no AppUserModelID %s: no toasts; run `ghostty +setup`",
          u8(lnk), u8(AUMID));
  else if (l.target[0] && !exists(l.target))
    check(2, "Start menu",
          "%s points at %s, which is gone: run `ghostty +setup%s`", u8(lnk),
          u8(l.target), l.by == LNK_OURS ? "" : " (or reinstall)");
  else
    check(0, "Start menu", "%s (%s), toasts on", u8(lnk),
          l.by == LNK_OURS ? "+setup's" : "the installer's");

  // "Open Ghostty here".
  int missing = 0, gone = 0;
  for (int i = 0; i < 3; i++) {
    Here h = here_read(kRoots[i]);
    if (!h.present)
      missing++;
    else if (h.command_exe[0] && !exists(h.command_exe))
      gone++;
  }
  if (gone)
    check(2, "Explorer",
          "%d \"Open Ghostty here\" entr%s point at a ghostty.exe that is "
          "gone: run "
          "`ghostty +setup --remove` then `ghostty +setup` (or reinstall)",
          gone, gone == 1 ? "y" : "ies");
  else if (missing)
    check(
        1, "Explorer",
        "\"Open Ghostty here\" missing on %d of 3 places: run `ghostty +setup`",
        missing);
  else
    check(0, "Explorer",
          "\"Open Ghostty here\" on folders, their background and drives");

  // "Run in Ghostty" on scripts, and App Paths.
  static Ent e[NENT];
  entries(e);
  int rmissing = 0, rgone = 0, rcan = 0;
  char rlist[128] = "", rother[128] = "";
  for (int i = 3; i < 3 + NRUN; i++) {
    Here* h = &e[i].h;
    // Another program's verb under our key name: +setup leaves it alone, so
    // it is named, never counted as ours (nor its program as a gone Ghostty).
    if (h->present && !h->ours) {
      snprintf(rother + strlen(rother), sizeof(rother) - strlen(rother), "%s%s",
               rother[0] ? " " : "", u8(kRunExts[i - 3]));
      continue;
    }
    if (h->present && h->command_exe[0] && !exists(h->command_exe))
      rgone++;
    if (!e[i].can)
      continue;  // nothing to run them with: no entry expected
    rcan++;
    if (!h->present)
      rmissing++;
    else
      snprintf(rlist + strlen(rlist), sizeof(rlist) - strlen(rlist), "%s%s",
               rlist[0] ? " " : "", u8(kRunExts[i - 3]));
  }
  if (rgone)
    check(2, "Run in Ghostty",
          "%d entr%s point at a ghostty.exe that is gone: run `ghostty +setup "
          "--remove` then `ghostty +setup`",
          rgone, rgone == 1 ? "y" : "ies");
  else if (rmissing)
    check(1, "Run in Ghostty",
          "missing on %d of the %d script types that can run here: run "
          "`ghostty +setup`",
          rmissing, rcan);
  else
    check(0, "Run in Ghostty", "on %s%s%s", rlist[0] ? rlist : "(no script runner installed)",
          rother[0] ? "; another program's entry on " : "", rother);
  WCHAR ap[MAX_PATH];
  reg_string(HKEY_CURRENT_USER, APP_PATHS_KEY, NULL, ap, MAX_PATH);
  if (!ap[0])
    check(1, "App Paths",
          "`ghostty` in Win+R and Explorer's address bar: not set: run "
          "`ghostty +setup`");
  else if (!exists(ap))
    check(2, "App Paths", "%s is gone: run `ghostty +setup`", u8(ap));
  else
    check(0, "App Paths", "`ghostty` in Win+R and Explorer's address bar: %s%s",
          u8(ap), _wcsicmp(ap, exe) == 0 ? " (this exe)" : "");

  // Which `ghostty` a shell finds.
  WCHAR first_on_path[MAX_PATH] = {0};
  if (SearchPathW(NULL, L"ghostty", L".exe", MAX_PATH, first_on_path, NULL) ==
      0)
    check(1, "PATH",
          "no ghostty on PATH (`uv tool install ghostty-for-windows` puts one "
          "there)");
  else if (_wcsicmp(first_on_path, exe) == 0)
    check(0, "PATH", "`ghostty` is this exe");
  else
    check(0, "PATH", "`ghostty` is %s (a launcher, or another install)",
          u8(first_on_path));

  // Hang and crash reports.
  WCHAR hangs[MAX_PATH + 32], crashes[MAX_PATH + 32], base[MAX_PATH + 32];
  host_path(NULL, base, MAX_PATH + 32);
  host_path(L"hangs", hangs, MAX_PATH + 32);
  host_path(L"crashes", crashes, MAX_PATH + 32);
  int nh = count_files(hangs), nc = count_files(crashes);
  if (nh || nc)
    check(1, "reports",
          "%d hang and %d crash report files in %s\\hangs and \\crashes", nh,
          nc, u8(base));
  else
    check(0, "reports", "no hang or crash reports");

  // Short stalls (stalls.c): 250 ms to 5 s without an answer from the UI.
  int sday;
  double slong;
  int sall = stalls_count(&sday, &slong);
  WCHAR slog[MAX_PATH + 64];
  stalls_path(false, slog, MAX_PATH + 64);
  if (sall)
    check(sday >= 10 ? 1 : 0, "stalls", "%d short stall%s (250 ms to 5 s) in the last 24 hours, %d in %s (and .old), the longest %.0f ms",
          sday, sday == 1 ? "" : "s", sall, u8(slog), slong);
  else
    check(0, "stalls", "no short stalls logged");

  say("%d problem%s, %d warning%s.\n", g_bad, g_bad == 1 ? "" : "s", g_warn,
      g_warn == 1 ? "" : "s");
  box("Ghostty doctor", MB_OK | (g_bad    ? MB_ICONERROR
                                 : g_warn ? MB_ICONWARNING
                                          : MB_ICONINFORMATION));
  return g_bad ? 1 : 0;
}

// ---- the one-time offer for uv/pip installs (What's new, about.c) -----------------
//
// A Ghostty that `uv tool install` or pip put in a site-packages folder has
// had no installer to write its Start menu entry and Explorer's: once, the
// What's new message offers to run +setup --yes. Not for an installer's Ghostty,
// not when +setup has run (or the entries are there anyway), never in batch
// mode, and never again after either answer
// (%LOCALAPPDATA%\ghostty\setup-offer-seen.txt).

static bool offer_seen_path(WCHAR* out, size_t cap) { return host_path(L"setup-offer-seen.txt", out, cap); }

// A uv/pip install (this exe in site-packages\ghostty_for_windows) with no
// installer, no Ghostty shortcut and no "Open Ghostty here" entries.
static bool pip_not_set_up(void) {
  if (g_batch) return false;
  WCHAR exe[MAX_PATH], low[MAX_PATH], p[MAX_PATH + 96];
  if (!exe_path(exe, MAX_PATH)) return false;
  wcscpy(low, exe);
  _wcslwr(low);
  if (!wcsstr(low, L"\\site-packages\\ghostty_for_windows\\")) return false;  // not a uv/pip install
  WCHAR inst[MAX_PATH];
  if (installer_present(inst, MAX_PATH)) return false;
  if (shortcut_path(p, MAX_PATH + 96) && lnk_read(p).by != LNK_NONE) return false;  // a shortcut is there
  for (int i = 0; i < 3; i++)
    if (here_read(kRoots[i]).present) return false;  // so are Explorer's entries
  return true;
}

bool setup_offer_wanted(void) {
  WCHAR p[MAX_PATH + 96];
  if (offer_seen_path(p, MAX_PATH + 96) && exists(p)) return false;
  return pip_not_set_up();
}

// The title bar's setup button (tabs.c), beside the What's new offer: while
// a uv/pip install is not set up, unless "Don't show again" was chosen
// (setup-button-hidden.txt). Worked out once, again after a click.
static int g_button = -1;

static bool button_hidden_path(WCHAR* out, size_t cap) { return host_path(L"setup-button-hidden.txt", out, cap); }

bool setup_button_wanted(void) {
  if (g_button < 0) {
    WCHAR p[MAX_PATH + 96];
    g_button = !(button_hidden_path(p, MAX_PATH + 96) && exists(p)) && pip_not_set_up();
  }
  return g_button;
}

void setup_button_hide(void) {
  WCHAR dir[MAX_PATH + 32], p[MAX_PATH + 96];
  g_button = 0;
  if (!host_path(NULL, dir, MAX_PATH + 32) || !button_hidden_path(p, MAX_PATH + 96)) return;
  CreateDirectoryW(dir, NULL);
  FILE* f = _wfopen(p, L"wb");
  if (f) {
    fputs("The title bar's setup button was hidden (Don't show again); `ghostty +setup` still works.\n", f);
    fclose(f);
  }
  test_event("{\"kind\":\"setup_button\",\"what\":\"hidden\"}");
}

static void button_recheck(void) { g_button = -1; }

bool setup_button_click(void) { return setup_offer_run(); }

void setup_offer_seen(void) {
  WCHAR dir[MAX_PATH + 32], p[MAX_PATH + 96];
  if (!host_path(NULL, dir, MAX_PATH + 32) || !offer_seen_path(p, MAX_PATH + 96)) return;
  CreateDirectoryW(dir, NULL);
  FILE* f = _wfopen(p, L"wb");
  if (f) {
    fputs("The Start menu / Explorer offer for this uv or pip install was answered; `ghostty +setup` still works.\n",
          f);
    fclose(f);
  }
}

// [Set up]: what `ghostty +setup --yes` does, silently. True when all of it was written.
static void button_recheck(void);

bool setup_offer_run(void) {
  HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  g_quiet = true;
  int rc = setup_run(true, false);
  g_quiet = false;
  if (SUCCEEDED(co)) CoUninitialize();
  button_recheck();  // the title bar's setup button: gone once it is set up
  char e[64];
  snprintf(e, sizeof(e), "{\"kind\":\"setup_offer\",\"ran\":true,\"ok\":%s}", rc == 0 ? "true" : "false");
  test_event(e);
  return rc == 0;
}

// ---- the entry points
// ------------------------------------------------------------

bool setup_mode(int argc, char** argv, int* rc) {
  if (argc < 2)
    return false;
  bool setup = strcmp(argv[1], "+setup") == 0,
       doctor = strcmp(argv[1], "+doctor") == 0;
  if (!setup && !doctor)
    return false;
  bool yes = false, remove = false, bad = false;
  for (int i = 2; i < argc; i++) {
    if (setup && (strcmp(argv[i], "--yes") == 0 || strcmp(argv[i], "-y") == 0))
      yes = true;
    else if (setup && strcmp(argv[i], "--remove") == 0)
      remove = true;
    else
      bad = true, say("ghostty %s: unknown option %s\n", argv[1], argv[i]);
  }
  if (bad) {
    say(setup ? "usage: ghostty +setup [--yes] [--remove]\n"
              : "usage: ghostty +doctor\n");
    box("Ghostty", MB_OK | MB_ICONERROR);
    *rc = 2;
    return true;
  }
  HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  *rc = setup ? setup_run(yes, remove) : doctor_run();
  if (SUCCEEDED(co))
    CoUninitialize();
  return true;
}

// Upstream's +actions (`ghostty +validate-config`, `+list-themes`, …), as the
// macOS app runs them: libghostty runs the action and exits. Their output
// goes to stdout and stderr, so a GUI program started from a console gets
// that console's (it has none of its own).
bool cli_action_mode(int argc, char** argv, int* rc) {
  if (argc < 2 || argv[1][0] != '+')
    return false;
  HANDLE o = GetStdHandle(STD_OUTPUT_HANDLE);
  if (!o || o == INVALID_HANDLE_VALUE || GetFileType(o) == FILE_TYPE_UNKNOWN) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
      HANDLE c = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
      if (c != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteConsoleW(c, L"\n", 1, &w, NULL);
        SetStdHandle(STD_OUTPUT_HANDLE, c);
        HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
        if (!e || e == INVALID_HANDLE_VALUE ||
            GetFileType(e) == FILE_TYPE_UNKNOWN)
          SetStdHandle(STD_ERROR_HANDLE, c);
      }
    }
  }
  if (ghostty_init((uintptr_t)argc, argv) != GHOSTTY_SUCCESS) {
    char msg[256];
    int n = snprintf(msg, sizeof(msg),
                     "ghostty: %s is not an action Ghostty knows (`ghostty "
                     "+help` lists them)\n",
                     argv[1]);
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), msg, (DWORD)n, &w,
              NULL);  // the handle set above, not the CRT's
    *rc = 1;
    return true;
  }
  ghostty_cli_try_action();  // exits when there is an action
  *rc = 0;
  return true;
}
