#include "host.h"

#include <sddl.h>

// ---------------------------------------------------------------------------
// New tabs from another ghostty.exe: the taskbar jump list's "New tab",
// "New tab: <shell>" and its recent folders (jumplist.c). A click starts
// ghostty.exe --new-tab[=<shell>] or --new-tab-in=<folder>; that process asks
// the running Ghostty over a pipe and exits when it says done. With no Ghostty
// running (or one that does not answer, or refuses), it opens a window itself
// with that shell or in that folder: a click is never lost.
//
// The pipe, \\.\pipe\ghostty-open-<user SID>-<session id>, follows the stats
// pipe's rules (statsipc.c):
// - its first instance claims the name, and the next instance is made before
//   the current one is served, so the name is never free for another program;
// - an access list of this user and SYSTEM; remote clients refused; each
//   client's process must run as this user, and the client checks the same of
//   the server (another user's process that took the name first gets no
//   request, and the click opens a window);
// - a fixed set of requests, one line each, nothing else: "new-tab",
//   "new-tab <shell>" (a command in this Ghostty's own list of shells, shell.c:
//   no other command line is run), "new-tab-in <folder>" (an existing
//   folder). No config text, no environment. Anything else is refused, said in
//   one stderr line. The answer: "ok" or "error <why>";
// - no client with fewer rights than the server: an elevated (or
//   high-integrity) Ghostty serves only elevated clients of its user
//   (statsipc.c), and a client never asks a server above its own rights (or
//   whose rights cannot be read); a process of the same user at medium
//   integrity would otherwise get an elevated shell without UAC asking. Such
//   clicks open windows of their own, at their own rights;
// - every wait has an end: the server gives a client 2 s to send its line
//   (and 1 s to read the answer), the client waits at most 5 s for it.
// The UI thread does the work (WM_GHOSTTY_OPEN): the pipe's thread waits for
// it at most 3 s; a request that waited longer is dropped, never run late (a
// late tab would come with the window the client then opened).

#define OPEN_MAX_LINE 1024
#define OPEN_UI_WAIT_MS 3000
#define OPEN_READ_MS 2000   // the server, for the client's line
#define OPEN_REPLY_MS 1000  // the server, for the client to read the answer and go
#define OPEN_CLIENT_MS (OPEN_UI_WAIT_MS + OPEN_READ_MS)

Frame* g_last_frame;

typedef union {
  TOKEN_USER tu;
  BYTE bytes[256];  // TOKEN_USER and its SID; a union so it is aligned (statsipc.c)
} OpenUser;

static WCHAR g_open_name[200];
static OpenUser g_open_user;

static bool user_of(HANDLE process, OpenUser* u) {
  HANDLE t = NULL;
  if (!OpenProcessToken(process, TOKEN_QUERY, &t)) return false;
  DWORD size = 0;
  BOOL ok = GetTokenInformation(t, TokenUser, u, sizeof(*u), &size);
  CloseHandle(t);
  return ok != FALSE;
}

static bool open_name_init(void) {
  if (g_open_name[0]) return true;
  LPWSTR sid = NULL;
  DWORD session = 0;
  if (!user_of(GetCurrentProcess(), &g_open_user) || !ConvertSidToStringSidW(g_open_user.tu.User.Sid, &sid))
    return false;
  ProcessIdToSessionId(GetCurrentProcessId(), &session);
  swprintf(g_open_name, 200, L"\\\\.\\pipe\\ghostty-open-%ls-%lu", sid, session);
  LocalFree(sid);
  return true;
}

// ---- the request, on the UI thread

typedef struct {
  char* line;
  char reply[160];
  volatile LONG state;  // 0 waiting, 1 the UI took it, 2 dropped (timed out), 3 done
} OpenReq;

static void refuse(OpenReq* q, const char* why) {
  snprintf(q->reply, sizeof(q->reply), "error %s", why);
  fprintf(stderr, "ghostty: open pipe: request refused: %s\n", why);
}

// The window a new tab goes to: the one last activated, else the newest
// (never the quick terminal).
static Frame* open_target(void) {
  for (Frame* f = g_frames; f; f = f->next)
    if (f == g_last_frame && !f->quick) return f;
  for (Frame* f = g_frames; f; f = f->next)
    if (!f->quick) return f;
  return NULL;
}

static void open_do(OpenReq* q) {
  const char* line = q->line;
  const char* command = NULL;
  char* folder = NULL;
  if (strcmp(line, "new-tab") == 0) {
  } else if (strncmp(line, "new-tab ", 8) == 0) {
    for (int i = 0; i < shells_count(); i++)
      if (strcmp(line + 8, shell_cmd(i)) == 0) command = shell_cmd(i);
    if (!command) {
      refuse(q, "not one of this Ghostty's shells");
      return;
    }
  } else if (strncmp(line, "new-tab-in ", 11) == 0) {
    WCHAR* w = utf8_to_utf16(line + 11, -1);
    DWORD at = w && wcslen(w) < MAX_PATH ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    free(w);
    if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) {
      refuse(q, "not an existing folder");
      return;
    }
    folder = _strdup(line + 11);
    if (!folder) {
      refuse(q, "out of memory");
      return;
    }
  } else {
    {
      refuse(q, "unknown request");
      return;
    }
  }
  Frame* f = open_target();
  bool ok;
  g_pane_cwd = folder;
  if (f) {
    Window* cur = f->active >= 0 ? f->tabs[f->active] : NULL;
    ok = command ? new_tab_command(f, cur ? cur->surface : NULL, command) != NULL
                 : new_tab(f, cur ? cur->surface : NULL, GHOSTTY_SURFACE_CONTEXT_TAB) != NULL;
  } else {
    g_pane_command = command;
    ok = new_window(NULL);
    g_pane_command = NULL;
    f = g_frames;
  }
  g_pane_cwd = NULL;
  free(folder);
  if (!ok) {
      refuse(q, "the tab could not be made");
      return;
    }
  if (f) {
    if (IsIconic(f->hwnd)) ShowWindow(f->hwnd, SW_RESTORE);
    SetForegroundWindow(f->hwnd);  // the client allowed it (AllowSetForegroundWindow)
  }
  snprintf(q->reply, sizeof(q->reply), "ok");
  Line e = {0};
  put(&e, "{\"kind\":\"open\",\"request\":");
  put_string(&e, line);
  put(&e, "}");
  test_event(e.p);
  free(e.p);
}

LRESULT open_ui(LPARAM lp) {
  OpenReq* q = (OpenReq*)lp;
  if (InterlockedCompareExchange(&q->state, 1, 0) != 0) {  // dropped: the pipe's thread gave up on it
    free(q->line);
    free(q);
    return 0;
  }
  open_do(q);
  InterlockedExchange(&q->state, 3);
  return 0;
}

// ---- the server: a thread of its own

// One overlapped read or write, at most `ms`: false on an error or when the
// time is up (the I/O is cancelled, and over, before this returns).
static bool pipe_io(HANDLE p, bool write, void* buf, DWORD len, DWORD* n, DWORD ms) {
  OVERLAPPED o = {0};
  *n = 0;
  o.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!o.hEvent) return false;
  BOOL ok = write ? WriteFile(p, buf, len, NULL, &o) : ReadFile(p, buf, len, NULL, &o);
  if (!ok && GetLastError() == ERROR_IO_PENDING) {
    if (WaitForSingleObject(o.hEvent, ms) != WAIT_OBJECT_0) {
      CancelIo(p);
      GetOverlappedResult(p, &o, n, TRUE);  // the cancel is through: `o` may go
      CloseHandle(o.hEvent);
      *n = 0;
      return false;
    }
    ok = TRUE;
  }
  ok = ok && GetOverlappedResult(p, &o, n, FALSE);
  CloseHandle(o.hEvent);
  return ok != FALSE;
}

static DWORD left_ms(ULONGLONG end) {
  ULONGLONG now = GetTickCount64();
  return now < end ? (DWORD)(end - now) : 0;
}

static HANDLE open_instance(bool first, SECURITY_ATTRIBUTES* sa) {
  SetLastError(ERROR_SUCCESS);
  HANDLE p = CreateNamedPipeW(g_open_name,
                              PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                              PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 2, 512,
                              OPEN_MAX_LINE, 0, sa);
  // Wine creates a first instance of a taken name and only says so.
  if (first && p != INVALID_HANDLE_VALUE && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(p);
    SetLastError(ERROR_ALREADY_EXISTS);
    return INVALID_HANDLE_VALUE;
  }
  return p;
}

static void serve(HANDLE p) {
  char buf[OPEN_MAX_LINE + 1];
  size_t have = 0;
  DWORD n;
  char* nl = NULL;
  ULONGLONG end = GetTickCount64() + OPEN_READ_MS;
  DWORD ms;
  // A client that sends nothing (or too slowly) is dropped after OPEN_READ_MS.
  while (!nl && have < OPEN_MAX_LINE && (ms = left_ms(end)) > 0 &&
         pipe_io(p, false, buf + have, (DWORD)(OPEN_MAX_LINE - have), &n, ms) && n) {
    have += n;
    nl = memchr(buf, '\n', have);
  }
  char reply[200];
  if (!nl) {
    snprintf(reply, sizeof(reply), "error no request line\n");
    fprintf(stderr, "ghostty: open pipe: request refused: no line in %d ms (or longer than %d bytes)\n", OPEN_READ_MS,
            OPEN_MAX_LINE);
  } else {
    *nl = 0;
    if (nl > buf && nl[-1] == '\r') nl[-1] = 0;
    OpenReq* q = calloc(1, sizeof(OpenReq));
    char* line = _strdup(buf);
    DWORD_PTR r;
    if (!q || !line) {
      free(q);
      free(line);
      snprintf(reply, sizeof(reply), "error out of memory\n");
    } else {
      q->line = line;
      SendMessageTimeoutW(g_wakeup_hwnd, WM_GHOSTTY_OPEN, 0, (LPARAM)q, SMTO_NORMAL, OPEN_UI_WAIT_MS, &r);
      LONG s = InterlockedCompareExchange(&q->state, 2, 0);
      if (s == 0) {  // never taken: dropped (the UI frees it if it ever gets there)
        snprintf(reply, sizeof(reply), "error busy\n");
        fprintf(stderr, "ghostty: open pipe: the UI did not take a request in %d ms\n", OPEN_UI_WAIT_MS);
      } else {
        while (InterlockedCompareExchange(&q->state, 3, 3) != 3) Sleep(5);  // taken: it is done soon
        snprintf(reply, sizeof(reply), "%s\n", q->reply);
        free(q->line);
        free(q);
      }
    }
  }
  DWORD w;
  // The answer, then the client's end of the pipe closing (not FlushFileBuffers:
  // it waits for a client that may never read); DisconnectNamedPipe after it.
  if (pipe_io(p, true, reply, (DWORD)strlen(reply), &w, OPEN_REPLY_MS)) {
    char rest[64];
    while (pipe_io(p, false, rest, sizeof(rest), &w, OPEN_REPLY_MS) && w) {
    }
  }
}

static DWORD WINAPI open_main(void* arg) {
  SECURITY_ATTRIBUTES* sa = arg;
  HANDLE listening = open_instance(true, sa);
  if (listening == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "ghostty: open pipe: not served here (error %lu: another Ghostty of this user has it)\n",
            GetLastError());
    return 0;
  }
  char* name = utf16_to_utf8(g_open_name, -1);
  fprintf(stderr, "ghostty: open pipe: %s\n", name ? name : "?");
  free(name);
  for (;;) {
    HANDLE p = listening;
    OVERLAPPED o = {0};
    o.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    bool connected = o.hEvent && (ConnectNamedPipe(p, &o) || GetLastError() == ERROR_PIPE_CONNECTED);
    if (!connected && o.hEvent && GetLastError() == ERROR_IO_PENDING) {
      DWORD d;
      connected = GetOverlappedResult(p, &o, &d, TRUE) != FALSE;
    }
    if (o.hEvent) CloseHandle(o.hEvent);
    listening = open_instance(false, sa);  // before this one is served: the name stays ours
    if (connected && pipe_client_same_user(p) && pipe_client_not_lower(p, "open pipe")) serve(p);
    DisconnectNamedPipe(p);
    CloseHandle(p);
    if (listening == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "ghostty: open pipe: error %lu; no more requests\n", GetLastError());
      return 0;
    }
  }
}

void open_start(void) {
  if (!open_name_init()) return;
  static SECURITY_ATTRIBUTES sa;
  if (!pipe_security(&sa)) return;
  HANDLE h = CreateThread(NULL, 0, open_main, &sa, 0, NULL);
  if (h) CloseHandle(h);
}

// ---- the client: ghostty.exe --new-tab[=<shell>] | --new-tab-in=<folder>

// The server is this user's and not above this client's rights (elevated or
// high integrity while this client is not; rights that cannot be read count
// as above): NULL. Else why not.
// GHOSTTY_TEST_SERVER_RAISED=1 (tests only) takes every server as above:
// it can only refuse more.
static const char* server_refused(HANDLE p, ULONG* pid) {
  HANDLE proc = NULL;
  OpenUser u;
  const char* why = NULL;
  bool raised = true, self = false;
  if (!GetNamedPipeServerProcessId(p, pid) || !(proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, *pid)) ||
      !user_of(proc, &u) || !EqualSid(u.tu.User.Sid, g_open_user.tu.User.Sid))
    why = "is not this user's";
  else if (!process_raised(proc, &raised))
    why = "has rights that cannot be read";
  else if (raised && !(process_raised(GetCurrentProcess(), &self) && self))
    why = "runs elevated (this one does not)";
  if (!why) {
    const char* v = getenv("GHOSTTY_TEST_SERVER_RAISED");
    if (v && strcmp(v, "1") == 0) why = "runs elevated (GHOSTTY_TEST_SERVER_RAISED=1)";
  }
  if (proc) CloseHandle(proc);
  return why;
}

// The running Ghostty did it: true. Else false, and why on stderr.
static bool open_send(const char* line) {
  if (!open_name_init()) return false;
  if (!WaitNamedPipeW(g_open_name, 200)) {
    fprintf(stderr, "ghostty: open pipe: no Ghostty answers (error %lu): a new window\n", GetLastError());
    return false;
  }
  HANDLE p = CreateFileW(g_open_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
  if (p == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "ghostty: open pipe: cannot connect (error %lu): a new window\n", GetLastError());
    return false;
  }
  ULONG pid = 0;
  const char* why = server_refused(p, &pid);
  if (why) {
    fprintf(stderr, "ghostty: open pipe: its server (pid %lu) %s: a new window\n", pid, why);
    CloseHandle(p);
    return false;
  }
  AllowSetForegroundWindow(pid);  // the tab's window comes to the front
  DWORD mode = PIPE_READMODE_BYTE;
  SetNamedPipeHandleState(p, &mode, NULL, NULL);
  DWORD w, n = 0;
  char reply[200] = {0};
  bool sent = WriteFile(p, line, (DWORD)strlen(line), &w, NULL) && WriteFile(p, "\n", 1, &w, NULL);
  // The server answers within OPEN_UI_WAIT_MS (it gives up on its UI then);
  // a server that does not is left after OPEN_CLIENT_MS, and the click opens
  // a window here.
  DWORD avail = 0;
  ULONGLONG end = GetTickCount64() + OPEN_CLIENT_MS;
  while (sent && PeekNamedPipe(p, NULL, 0, NULL, &avail, NULL) && !avail && GetTickCount64() < end) Sleep(10);
  bool got = sent && avail && ReadFile(p, reply, sizeof(reply) - 1, &n, NULL) && n;
  CloseHandle(p);
  reply[strcspn(reply, "\r\n")] = 0;
  if (got && strcmp(reply, "ok") == 0) return true;
  fprintf(stderr, "ghostty: open pipe: %s: a new window\n", got ? reply : "no answer");
  return false;
}

// The jump list's arguments: handled here (true: exit with *rc), or left for
// a window of this process with that shell or folder (false).
bool open_client_mode(int* rc) {
  int n = 0;
  WCHAR** a = CommandLineToArgvW(GetCommandLineW(), &n);
  if (!a) return false;
  char* line = NULL;
  static char fallback_cmd[MAX_PATH + 40];
  if (n == 2) {
    char* arg = utf16_to_utf8(a[1], -1);
    if (arg && strcmp(arg, "--new-tab") == 0) {
      line = _strdup("new-tab");
    } else if (arg && strncmp(arg, "--new-tab=", 10) == 0 && arg[10]) {
      size_t need = strlen(arg + 10) + 9;
      line = malloc(need);
      if (line) snprintf(line, need, "new-tab %s", arg + 10);
      snprintf(fallback_cmd, sizeof(fallback_cmd), "%s", arg + 10);
      g_pane_command = fallback_cmd;
    } else if (arg && strncmp(arg, "--new-tab-in=", 13) == 0 && arg[13]) {
      char* dir = arg + 13;
      size_t len = strlen(dir);
      if (len > 3 && dir[len - 1] == '.' && dir[len - 2] == '\\') dir[len - 2] = 0;  // "C:\x\." → "C:\x"
      size_t need = strlen(dir) + 12;
      line = malloc(need);
      if (line) snprintf(line, need, "new-tab-in %s", dir);
      g_pane_cwd = _strdup(dir);  // freed by main after the first window
    }
    free(arg);
  }
  LocalFree(a);
  if (!line) return false;
  bool done = open_send(line);
  free(line);
  if (done) {
    *rc = 0;
    return true;
  }
  return false;  // a window here, with g_pane_command / g_pane_cwd
}
