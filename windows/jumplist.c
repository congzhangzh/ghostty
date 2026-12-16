#define COBJMACROS
#include "host.h"

#include <objbase.h>
#include <propsys.h>
#include <shobjidl.h>

// ---------------------------------------------------------------------------
// The taskbar jump list (right-click on Ghostty's taskbar button or Start
// entry), as the Dock menu on macOS: "New window", one "New window" per shell
// (PowerShell 7, Windows PowerShell, Command Prompt, each WSL distribution:
// shell.c's list) as "New tab: <shell>", "New tab", and "Recent folders" (a new
// tab there). Each item starts ghostty.exe again: a "New tab" one hands its
// request to the running Ghostty, which opens the tab in its last active
// window (opentab.c); with none running, it opens a window.
//
// It belongs to Ghostty's AppUserModelID, the one on the Start menu shortcut
// (+setup's or the installer's): without that shortcut the windows have no
// explicit ID and no list is written. Written when Ghostty starts (the shells
// may have changed) and by +setup; +setup --remove deletes it.
//
// Recent folders: a folder Ghostty was opened in from Explorer ("Open Ghostty
// here": --working-directory=, or a folder dropped on the exe), newest first,
// at most 8, in %LOCALAPPDATA%\ghostty\recent-folders.txt (UTF-8, one a line).

#define JUMP_AUMID L"GhosttyForWindows.Ghostty"
#define RECENT_MAX 8

// PKEY_Title ({F29F85E0-4FF9-1068-AB91-08002B27B3D9}, 2): an item's text.
static const PROPERTYKEY kTitleKey = {
    {0xF29F85E0, 0x4FF9, 0x1068, {0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9}}, 2};

// ---- recent folders

static int recent_read(WCHAR out[RECENT_MAX][MAX_PATH]) {
  WCHAR path[MAX_PATH + 64];
  if (!host_path(L"recent-folders.txt", path, MAX_PATH + 64)) return 0;
  FILE* f = _wfopen(path, L"rb");
  if (!f) return 0;
  int n = 0;
  char line[MAX_PATH * 3];
  while (n < RECENT_MAX && fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (!line[0]) continue;
    if (!MultiByteToWideChar(CP_UTF8, 0, line, -1, out[n], MAX_PATH)) continue;
    n++;
  }
  fclose(f);
  return n;
}

static void recent_add(const WCHAR* dir) {
  WCHAR list[RECENT_MAX][MAX_PATH];
  int n = recent_read(list);
  WCHAR base[MAX_PATH + 32], path[MAX_PATH + 64];
  if (!host_path(NULL, base, MAX_PATH + 32) || !host_path(L"recent-folders.txt", path, MAX_PATH + 64)) return;
  CreateDirectoryW(base, NULL);
  FILE* f = _wfopen(path, L"wb");
  if (!f) return;
  char* d8 = utf16_to_utf8(dir, -1);
  if (d8) fprintf(f, "%s\n", d8);
  free(d8);
  int kept = 1;
  for (int i = 0; i < n && kept < RECENT_MAX; i++) {
    if (_wcsicmp(list[i], dir) == 0) continue;
    char* s = utf16_to_utf8(list[i], -1);
    if (s) fprintf(f, "%s\n", s), kept++;
    free(s);
  }
  fclose(f);
}

// The folder this Ghostty was opened in from Explorer: --working-directory=
// (its "Open Ghostty here", with "\." after the folder) or a folder dropped
// on the exe (main.c g_first_cwd). Noted once at start.
void jumplist_note_start(void) {
  int n = 0;
  WCHAR** a = CommandLineToArgvW(GetCommandLineW(), &n);
  if (!a) return;
  WCHAR dir[MAX_PATH] = {0};
  static const WCHAR kOpt[] = L"--working-directory=";
  for (int i = 1; i < n; i++)
    if (_wcsnicmp(a[i], kOpt, wcslen(kOpt)) == 0) {
      wcsncpy(dir, a[i] + wcslen(kOpt), MAX_PATH - 1);
    } else if (n == 2 && a[i][0] != L'-' && a[i][0] != L'+') {
      wcsncpy(dir, a[i], MAX_PATH - 1);
    }
  LocalFree(a);
  size_t len = wcslen(dir);
  if (len >= 2 && dir[len - 1] == L'.' && dir[len - 2] == L'\\') dir[len - 1] = 0, len--;  // "C:\x\." → "C:\x\"
  if (len > 3 && dir[len - 1] == L'\\') dir[len - 1] = 0;                                  // but "C:\" stays
  if (!dir[0]) return;
  DWORD at = GetFileAttributesW(dir);
  if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) return;
  recent_add(dir);
}

// ---- the list

static IShellLinkW* link_new(const WCHAR* exe, const WCHAR* args, const WCHAR* title, const WCHAR* tip) {
  IShellLinkW* l = NULL;
  if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void**)&l))) return NULL;
  IShellLinkW_SetPath(l, exe);
  IShellLinkW_SetArguments(l, args);
  IShellLinkW_SetIconLocation(l, exe, 0);
  IShellLinkW_SetDescription(l, tip);
  // Not the taskbar's own folder: a window with no folder of its own opens in the user's.
  WCHAR home[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
  if (n && n < MAX_PATH) IShellLinkW_SetWorkingDirectory(l, home);
  IPropertyStore* ps = NULL;
  if (SUCCEEDED(IShellLinkW_QueryInterface(l, &IID_IPropertyStore, (void**)&ps))) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_LPWSTR;
    pv.pwszVal = (LPWSTR)title;  // not freed: ours, and SetValue copies it
    IPropertyStore_SetValue(ps, &kTitleKey, &pv);
    IPropertyStore_Commit(ps);
    IPropertyStore_Release(ps);
  }
  return l;
}

static void add(IObjectCollection* c, IShellLinkW* l) {
  if (!l) return;
  IObjectCollection_AddObject(c, (IUnknown*)l);
  IShellLinkW_Release(l);
}

// Commits the list for JUMP_AUMID. False (and `why`) when Windows has no
// jump lists here (Wine) or a step failed. COM must be up on this thread.
bool jumplist_write(const char** why) {
  *why = NULL;
  WCHAR exe[MAX_PATH];
  if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return *why = "no exe path", false;
  ICustomDestinationList* dl = NULL;
  if (FAILED(CoCreateInstance(&CLSID_DestinationList, NULL, CLSCTX_INPROC_SERVER, &IID_ICustomDestinationList,
                              (void**)&dl)))
    return *why = "no jump lists in this Windows", false;
  ICustomDestinationList_SetAppID(dl, JUMP_AUMID);
  UINT slots = 0;
  IObjectArray* removed = NULL;
  HRESULT hr = ICustomDestinationList_BeginList(dl, &slots, &IID_IObjectArray, (void**)&removed);
  if (FAILED(hr)) {
    ICustomDestinationList_Release(dl);
    return *why = "BeginList failed", false;
  }
  IObjectCollection* tasks = NULL;
  IObjectCollection* recent = NULL;
  CoCreateInstance(&CLSID_EnumerableObjectCollection, NULL, CLSCTX_INPROC_SERVER, &IID_IObjectCollection,
                   (void**)&tasks);
  CoCreateInstance(&CLSID_EnumerableObjectCollection, NULL, CLSCTX_INPROC_SERVER, &IID_IObjectCollection,
                   (void**)&recent);
  if (!tasks || !recent) {
    hr = E_FAIL;
    *why = "no object collection";
  } else {
    // Recent folders first (a category shows above the tasks); one the user
    // removed from the list stays out until it is opened again.
    WCHAR list[RECENT_MAX][MAX_PATH];
    int n = recent_read(list), shown = 0;
    for (int i = 0; i < n && shown < (int)slots; i++) {
      DWORD at = GetFileAttributesW(list[i]);
      if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) continue;
      WCHAR args[MAX_PATH + 40];
      swprintf(args, MAX_PATH + 40, L"\"--new-tab-in=%ls\\.\"", list[i]);
      const WCHAR* name = wcsrchr(list[i], L'\\');
      name = name && name[1] ? name + 1 : list[i];
      add(recent, link_new(exe, args, name, list[i]));
      shown++;
    }
    if (shown) {
      IObjectArray* arr = NULL;
      if (SUCCEEDED(IObjectCollection_QueryInterface(recent, &IID_IObjectArray, (void**)&arr))) {
        ICustomDestinationList_AppendCategory(dl, tr(L"Recent folders"), arr);
        IObjectArray_Release(arr);
      }
    }
    add(tasks, link_new(exe, L"", tr(L"New window"), tr(L"New window")));
    add(tasks, link_new(exe, L"--new-tab", tr(L"New tab"), tr(L"New tab")));
    for (int i = 0; i < shells_count(); i++) {
      WCHAR args[MAX_PATH + 64], title[160];
      WCHAR* cmd = utf8_to_utf16(shell_cmd(i), -1);
      if (!cmd) continue;
      swprintf(args, MAX_PATH + 64, L"\"--new-tab=%ls\"", cmd);
      free(cmd);
      swprintf(title, 160, L"%ls%ls", tr(L"New tab: "), shell_label(i));
      add(tasks, link_new(exe, args, title, title));
    }
    IObjectArray* arr = NULL;
    if (SUCCEEDED(IObjectCollection_QueryInterface(tasks, &IID_IObjectArray, (void**)&arr))) {
      hr = ICustomDestinationList_AddUserTasks(dl, arr);
      IObjectArray_Release(arr);
    }
    if (SUCCEEDED(hr)) hr = ICustomDestinationList_CommitList(dl);
    if (FAILED(hr)) *why = "the list was not committed";
  }
  if (FAILED(hr)) ICustomDestinationList_AbortList(dl);
  if (tasks) IObjectCollection_Release(tasks);
  if (recent) IObjectCollection_Release(recent);
  if (removed) IObjectArray_Release(removed);
  ICustomDestinationList_Release(dl);
  return SUCCEEDED(hr);
}

bool jumplist_remove(void) {
  ICustomDestinationList* dl = NULL;
  if (FAILED(CoCreateInstance(&CLSID_DestinationList, NULL, CLSCTX_INPROC_SERVER, &IID_ICustomDestinationList,
                              (void**)&dl)))
    return false;
  HRESULT hr = ICustomDestinationList_DeleteList(dl, JUMP_AUMID);
  ICustomDestinationList_Release(dl);
  return SUCCEEDED(hr);
}

// At start, after the first window: only when the windows carry Ghostty's
// AppUserModelID (notify.c sets it when the Start menu shortcut is there).
void jumplist_start(void) {
  jumplist_note_start();
  PWSTR id = NULL;
  bool ours = SUCCEEDED(GetCurrentProcessExplicitAppUserModelID(&id)) && id && wcscmp(id, JUMP_AUMID) == 0;
  if (id) CoTaskMemFree(id);
  if (!ours) return;
  HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  const char* why;
  if (!jumplist_write(&why)) fprintf(stderr, "ghostty: jump list: not written: %s\n", why);
  if (SUCCEEDED(co)) CoUninitialize();
}
