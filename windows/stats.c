#include "host.h"

#include <stdarg.h>

// ---------------------------------------------------------------------------
// Stats overlay
//
// Ctrl+Shift+I (Ghostty's inspector key) shows what the frame path costs,
// like our FreeRDP client's overlay: frames per second, key to screen, the
// host's time per frame (the RGBA to BGRA swizzle, the GDI blit), the
// process's CPU and memory, the grid, the OpenGL driver loaded, the build.
// The numbers to compare when the frame path changes (a BGRA readback,
// then zero-copy presentation).

// The OpenGL driver loaded in this process: which GPU really renders (on a
// laptop with two GPUs the display adapter can be the other one).
extern const char* ghostty_windows_gl_driver(void);  // pkg/opengl/wgl.zig
static const char* gl_driver(void) {
  // Mesa's from the package (wgl.zig's fallback): software, whatever GPU.
  if (strcmp(ghostty_windows_gl_driver(), "mesa") == 0)
    return "Mesa software (opengl\\opengl32.dll)";
  static const struct { const WCHAR* dll; const char* name; } known[] = {
      {L"nvoglv64.dll", "NVIDIA (nvoglv64)"},
      {L"atio6axx.dll", "AMD (atio6axx)"},
      {L"amdxc64.dll", "AMD (amdxc64)"},
      {L"ig9icd64.dll", "Intel (ig9icd64)"},
      {L"ig11icd64.dll", "Intel (ig11icd64)"},
      {L"ig12icd64.dll", "Intel (ig12icd64)"},
      {L"igxelpicd64.dll", "Intel (igxelpicd64)"},
      {L"opengl32sw.dll", "software (opengl32sw)"},
  };
  for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
    if (GetModuleHandleW(known[i].dll)) return known[i].name;
  return "other (Mesa or Microsoft's)";
}

// The numbers are taken for every window every 500 ms on one timer (the
// wakeup window's), while an overlay shows or the stats pipe is on.
#define STATS_TIMER 7

static bool g_stats_timer;
static uint64_t g_stats_qpc, g_stats_start_qpc, g_stats_seq;
static ULONGLONG g_stats_cpu;  // process CPU time (100 ns) at g_stats_qpc
static double g_cpu_pct, g_ws_mb, g_private_mb, g_period_ms;

// One window's period: each tab's, and the selected tab's for the overlay.
static void frame_tick(Frame* f, double dt_ms) {
  // Every pane's counters (a split tab has several), each tab's focused
  // pane being the one the overlay and the pipe show.
  Window* all[256];
  int na = 0;
  for (int i = 0; i < f->ntabs && na < 256; i++) {
    Window* panes[64];
    int n = tab_panes(f->tabs[i]->tab, panes, 64);
    if (n <= 0) all[na++] = f->tabs[i];
    for (int k = 0; k < n && k < 64 && na < 256; k++) all[na++] = panes[k];
  }
  for (int i = 0; i < na; i++) {
    Window* w = all[i];
    w->fps = dt_ms > 0 ? w->tick_frames * 1000.0 / dt_ms : 0;
    w->swizzle_avg_ms = w->tick_frames ? w->tick_swizzle_ms / w->tick_frames : 0;
    w->blit_avg_ms = w->tick_frames ? w->tick_blit_ms / w->tick_frames : 0;
    w->gpu_wait_avg_ms = w->tick_frames ? w->tick_gpu_wait_ms / w->tick_frames : 0;
    w->readback_avg_ms = w->tick_frames ? w->tick_readback_ms / w->tick_frames : 0;
    w->wait_avg_ms = w->tick_frames ? w->tick_wait_ms / w->tick_frames : 0;
    w->present_avg_ms = w->tick_frames ? w->tick_present_ms / w->tick_frames : 0;
    // Interop: the renderer's totals since the last period, per second.
    uint64_t ix[4] = {w->ix_locks, w->ix_lock_ns, w->ix_deferred, w->ix_forced};
    uint64_t d[4];
    for (int k = 0; k < 4; k++) d[k] = ix[k] >= w->ix_prev[k] ? ix[k] - w->ix_prev[k] : 0;
    memcpy(w->ix_prev, ix, sizeof(ix));
    w->ix_locks_s = dt_ms > 0 ? d[0] * 1000.0 / dt_ms : 0;
    w->ix_lock_avg_ms = d[0] ? d[1] / 1e6 / d[0] : 0;
    w->ix_deferred_s = dt_ms > 0 ? d[2] * 1000.0 / dt_ms : 0;
    w->ix_forced_s = dt_ms > 0 ? d[3] * 1000.0 / dt_ms : 0;
    w->repaints_s = dt_ms > 0 ? w->tick_repaints * 1000.0 / dt_ms : 0;
    w->tick_repaints = 0;
    w->tick_wait_ms = w->tick_present_ms = 0;
    w->tick_frames = 0;
    w->tick_swizzle_ms = w->tick_blit_ms = 0;
    w->tick_gpu_wait_ms = w->tick_readback_ms = 0;
  }
  Window* w = f->active >= 0 ? f->tabs[f->active] : NULL;
  f->fps = w ? w->fps : 0;
  f->swizzle_ms = w ? w->swizzle_avg_ms : 0;
  f->blit_ms = w ? w->blit_avg_ms : 0;
  f->gpu_wait_ms = w ? w->gpu_wait_avg_ms : 0;
  f->readback_ms = w ? w->readback_avg_ms : 0;
  f->cpu_pct = g_cpu_pct;
  f->ws_mb = g_ws_mb;
  f->private_mb = g_private_mb;
  if (f->stats && w) InvalidateRect(w->hwnd, NULL, FALSE);
}

void put(Line* b, const char* fmt, ...) {
  va_list ap;
  for (;;) {
    size_t room = b->cap - b->len;
    va_start(ap, fmt);
    int n = b->p ? vsnprintf(b->p + b->len, room, fmt, ap) : -1;
    va_end(ap);
    if (b->p && n >= 0 && (size_t)n < room) {
      b->len += (size_t)n;
      return;
    }
    size_t cap = b->cap ? b->cap * 2 : 2048;
    if (n >= 0 && cap < b->len + (size_t)n + 1) cap = b->len + (size_t)n + 1;
    char* q = realloc(b->p, cap);
    if (!q) return;
    b->p = q;
    b->cap = cap;
  }
}

// A JSON string: quotes, backslashes and control characters escaped.
void put_string(Line* b, const char* s) {
  put(b, "\"");
  for (; s && *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\')
      put(b, "\\%c", c);
    else if (c < 0x20)
      put(b, "\\u%04x", c);
    else
      put(b, "%c", c);
  }
  put(b, "\"");
}

// The stats line (seq the last published one): the pipe's, and the test
// pipe's "stats" command.
void stats_json(Line* b0) {
  Line b = *b0;
  put(&b,
      "{\"seq\":%llu,\"t_ms\":%.1f,\"period_ms\":%.1f,\"pid\":%lu,"
      "\"build\":",
      (unsigned long long)g_stats_seq,
      (double)(g_stats_qpc - g_stats_start_qpc) * g_qpc_ms, g_period_ms,
      GetCurrentProcessId());
  put_string(&b, GHOSTTY_BUILD_TAG);
  put(&b, ",\"cpu_pct\":%.1f,\"ws_mb\":%.1f,\"private_mb\":%.1f,\"gl\":",
      g_cpu_pct, g_ws_mb, g_private_mb);
  put_string(&b, gl_driver());
  present_stats_json(&b);  // the interop probe, the DXGI adapter (dxgi.c)
  put(&b, ",\"windows\":[");
  int fi = 0;
  for (Frame* f = g_frames; f; f = f->next, fi++) {
    put(&b, "%s{\"fullscreen\":%s,\"overlay\":%s,\"tabs\":[", fi ? "," : "",
        f->fullscreen ? "true" : "false", f->stats ? "true" : "false");
    for (int i = 0; i < f->ntabs; i++) {
      Window* w = f->tabs[i];
      ghostty_surface_size_s sz = ghostty_surface_size(w->surface);
      char* title = w->title ? utf16_to_utf8(w->title, -1) : NULL;
      put(&b, "%s{\"selected\":%s,\"present\":\"%s\",\"title\":",
          i ? "," : "", i == f->active ? "true" : "false",
          w->swap ? "swap" : w->dxgi ? (w->interop_frames ? "interop" : "dxgi") : "copy");
      put_string(&b, title ? title : "");
      free(title);
      put(&b,
          ",\"fps\":%.1f,\"key_ms\":%.1f,\"gpu_wait_ms\":%.3f,"
          "\"readback_ms\":%.3f,\"swizzle_ms\":%.3f,"
          "\"blit_ms\":%.3f,\"wait_ms\":%.3f,\"present_ms\":%.3f,\"overlay_frames\":%llu,\"frame\":[%u,%u],\"grid\":[%u,%u],"
          "\"cell\":[%u,%u],\"repaints_s\":%.1f,\"interop\":{\"locks_s\":%.1f,\"lock_ms\":%.3f,\"deferred_s\":%.1f,"
          "\"forced_s\":%.1f,\"locks\":%llu,\"deferred\":%llu,\"forced\":%llu}}",
          w->fps, w->latency_ms, w->gpu_wait_avg_ms, w->readback_avg_ms,
          w->swizzle_avg_ms, w->blit_avg_ms, w->wait_avg_ms, w->present_avg_ms,
          (unsigned long long)w->overlay_frames, w->frame_w,
          w->frame_h, sz.columns, sz.rows, sz.cell_width_px, sz.cell_height_px, w->repaints_s,
          w->ix_locks_s, w->ix_lock_avg_ms, w->ix_deferred_s, w->ix_forced_s,
          (unsigned long long)w->ix_locks, (unsigned long long)w->ix_deferred,
          (unsigned long long)w->ix_forced);
    }
    put(&b, "]}");
  }
  put(&b, "]}");
  *b0 = b;
}

static void publish_line(void) {
  Line b = {0};
  ++g_stats_seq;
  stats_json(&b);
  if (b.p) stats_ipc_publish(b.p, b.len);
  free(b.p);
}

void stats_tick_all(void) {
  uint64_t now = qpc();
  double dt_ms = (double)(now - g_stats_qpc) * g_qpc_ms;
  FILETIME c, e, k, u;
  ULONGLONG cpu = 0;
  if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
    cpu = (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) +
          (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
  PROCESS_MEMORY_COUNTERS_EX m = {sizeof(m)};
  if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                              (PROCESS_MEMORY_COUNTERS*)&m, sizeof(m))) {
    g_ws_mb = m.WorkingSetSize / 1048576.0;
    g_private_mb = m.PrivateUsage / 1048576.0;
  }
  bool baseline = !g_stats_qpc || dt_ms <= 0;
  // CPU in percent of one core (100 ns units over milliseconds).
  g_cpu_pct = baseline ? 0 : (double)(cpu - g_stats_cpu) / 1e4 / dt_ms * 100.0;
  g_period_ms = baseline ? 0 : dt_ms;
  for (Frame* f = g_frames; f; f = f->next) frame_tick(f, baseline ? 0 : dt_ms);
  g_stats_qpc = now;
  g_stats_cpu = cpu;
  if (!baseline && stats_ipc_on()) publish_line();
}

// The timer runs while anyone looks: an overlay, or the pipe.
static void stats_timer_update(void) {
  bool want = stats_ipc_on();
  for (Frame* f = g_frames; f && !want; f = f->next) want = f->stats;
  if (want && !g_stats_timer) {
    g_stats_qpc = 0;
    stats_tick_all();  // the baseline
    g_stats_timer = SetTimer(g_wakeup_hwnd, STATS_TIMER, 500, NULL) != 0;
  } else if (!want && g_stats_timer) {
    KillTimer(g_wakeup_hwnd, STATS_TIMER);
    g_stats_timer = false;
  }
}

// At start, once the wakeup window exists: the pipe, and its timer.
void stats_start(void) {
  g_stats_start_qpc = qpc();
  stats_ipc_start();
  stats_timer_update();
}

void set_stats(Frame* f, bool on) {
  f->stats = on;
  stats_timer_update();
  if (f->active >= 0) InvalidateRect(f->tabs[f->active]->hwnd, NULL, FALSE);
}

WCHAR* stats_layout(Window* w, HDC dc, RECT rc, RECT* box) {
  Frame* f = w->frame;
  UINT dpi = (UINT)(w->scale * 96 + 0.5);
  if (!f->stats_font || f->stats_font_dpi != dpi) {
    if (f->stats_font) DeleteObject(f->stats_font);
    f->stats_font = CreateFontW(-MulDiv(9, (int)dpi, 72), 0, 0, 0, FW_NORMAL,
                                FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
    f->stats_font_dpi = dpi;
  }
  ghostty_surface_size_s sz = ghostty_surface_size(w->surface);
  // The build: the first line of /buildinfo (the release, or the source).
  char build[80];
  const char* b = GHOSTTY_BUILDINFO;
  size_t bl = strcspn(b, "\n");
  if (bl >= sizeof(build)) bl = sizeof(build) - 1;
  memcpy(build, b, bl);
  build[bl] = 0;
  // What each row measures depends on the path the frames take: GDI (the
  // copy), DXGI flip (frames read back, uploaded), or interop (GPU to GPU).
  bool interop = w->dxgi && w->interop_frames, dxgi = w->dxgi && !interop;
  char path[200];
  if (interop)
    snprintf(path, sizeof(path), "4.3 core, WGL; frames GPU to GPU (interop), DXGI flip on %s", dxgi_adapter());
  else if (dxgi)
    snprintf(path, sizeof(path), "4.3 core, WGL; frames through the CPU, DXGI flip on %s", dxgi_adapter());
  else
    snprintf(path, sizeof(path), "4.3 core, WGL, frames through the CPU (GDI)");
  char text[1400];
  snprintf(text, sizeof(text),
           "Ghostty stats (Ctrl+Shift+I)\n"
           "frames   %5.1f /s   %ux%u px\n"
           "key      %5.1f ms   key to its first frame on screen\n"
           "gpu      %5.2f ms   render thread waits for the GPU, per frame\n"
           "%s %5.2f ms   %s, per frame\n",
           f->fps, w->frame_w, w->frame_h, w->latency_ms, f->gpu_wait_ms,
           interop ? "copy    " : "readback", f->readback_ms,
           interop ? "GL blit into the shared texture" : "glReadPixels into CPU memory");
  size_t used = strlen(text);
  if (w->dxgi)
    snprintf(text + used, sizeof(text) - used,
             "wait     %5.2f ms   for room in the flip queue, per frame\n"
             "present  %5.2f ms   %s + Present, per frame\n",
             w->wait_avg_ms, w->present_avg_ms, interop ? "GPU copy" : "upload");
  used = strlen(text);
  if (interop)
    snprintf(text + used, sizeof(text) - used,
             "locks    %5.1f /s   %.3f ms each; draws put off %.0f /s, read back %.0f /s\n",
             w->ix_locks_s, w->ix_lock_avg_ms, w->ix_deferred_s, w->ix_forced_s);
  used = strlen(text);
  if (w->dxgi && w->repaints_s > 0)
    snprintf(text + used, sizeof(text) - used, "repaint  %5.1f /s   the last frame again (overlay)\n", w->repaints_s);
  else
    snprintf(text + used, sizeof(text) - used,
             "swizzle  %5.2f ms   RGBA to BGRA, per frame\n"
             "blit     %5.2f ms   GDI SetDIBits, per frame\n",
             f->swizzle_ms, f->blit_ms);
  used = strlen(text);
  snprintf(text + used, sizeof(text) - used,
           "cpu      %5.1f %%    of one core (the whole process)\n"
           "memory   %5.0f MB   working set, %.0f MB private\n"
           "grid     %ux%u cells of %ux%u px, %d tab%s\n"
           "opengl   %s\n"
           "driver   %s\n"
           "%s",
           f->cpu_pct, f->ws_mb, f->private_mb, sz.columns,
           sz.rows, sz.cell_width_px, sz.cell_height_px, f->ntabs,
           f->ntabs == 1 ? "" : "s", path, gl_driver(), build);
  WCHAR* wt = utf8_to_utf16(text, -1);
  if (!wt) return NULL;
  HGDIOBJ old = SelectObject(dc, f->stats_font);
  RECT t = {0, 0, 0, 0};
  DrawTextW(dc, wt, -1, &t, DT_CALCRECT | DT_NOPREFIX);
  SelectObject(dc, old);
  int pad = (int)(8 * w->scale + 0.5);
  box->left = rc.right - (t.right + 2 * pad) - pad;
  box->top = pad;
  box->right = rc.right - pad;
  box->bottom = pad + t.bottom + 2 * pad;
  return wt;
}

// The panel's opacity: GHOSTTY_STATS_ALPHA in percent, 60 by default (the
// owner: "can it be light, so I can see underlay?").
// On a light theme at least 80 (lane B's demo: under 60 a white page with
// dark text shows through as a grey box with dark text in it).
static BYTE stats_alpha(void) {
  static int pct = -1;
  static bool set;
  if (pct < 0) {
    const char* v = getenv("GHOSTTY_STATS_ALPHA");
    set = v != NULL;
    pct = v ? atoi(v) : 60;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
  }
  int luma = (GetRValue(g_bg) * 299 + GetGValue(g_bg) * 587 + GetBValue(g_bg) * 114) / 1000;
  int p = !set && luma > 128 && pct < 80 ? 80 : pct;
  return (BYTE)(p * 255 / 100);
}

// The box drawn off screen, then copied to dc in one go (each pixel once a
// paint: no flash). Translucent: the frame's own pixels under the box,
// a dark panel blended over them, then the text opaque with a thin dark
// outline, readable over a light theme too.
void present_stats(Window* w, HDC dc, RECT box, const WCHAR* text) {
  int bw = box.right - box.left, bh = box.bottom - box.top;
  if (bw <= 0 || bh <= 0) return;
  HDC mem = CreateCompatibleDC(dc);
  HBITMAP bmp = CreateCompatibleBitmap(dc, bw, bh);
  HDC panel_dc = CreateCompatibleDC(dc);
  HBITMAP panel = CreateCompatibleBitmap(dc, 1, 1);
  if (!mem || !bmp || !panel_dc || !panel) {
    if (panel) DeleteObject(panel);
    if (panel_dc) DeleteDC(panel_dc);
    if (bmp) DeleteObject(bmp);
    if (mem) DeleteDC(mem);
    return;
  }
  HGDIOBJ oldbmp = SelectObject(mem, bmp);
  RECT r = {0, 0, bw, bh};

  // What the frame has under the box (black where it has nothing yet).
  FillRect(mem, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
  if (w->bgra && w->frame_w && w->frame_h) {
    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = (LONG)w->frame_w;
    // Bottom-up, as paint(); the DXGI path keeps its rows top-first.
    bmi.bmiHeader.biHeight = w->dxgi ? -(LONG)w->frame_h : (LONG)w->frame_h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(mem, -box.left, -box.top, w->frame_w, w->frame_h, 0, 0,
                      0, w->frame_h, w->bgra, &bmi, DIB_RGB_COLORS);
  }

  // The panel over it.
  HGDIOBJ oldpanel = SelectObject(panel_dc, panel);
  SetPixel(panel_dc, 0, 0, RGB(16, 16, 20));
  BLENDFUNCTION blend = {AC_SRC_OVER, 0, stats_alpha(), 0};
  AlphaBlend(mem, 0, 0, bw, bh, panel_dc, 0, 0, 1, 1, blend);
  SelectObject(panel_dc, oldpanel);
  SetDCBrushColor(mem, RGB(90, 90, 100));
  FrameRect(mem, &r, (HBRUSH)GetStockObject(DC_BRUSH));

  // The text, opaque: a one-pixel dark outline, then the text.
  int pad = (int)(8 * w->scale + 0.5);
  HGDIOBJ oldfont = SelectObject(mem, w->frame->stats_font);
  SetBkMode(mem, TRANSPARENT);
  SetTextColor(mem, RGB(0, 0, 0));
  static const int dx[4] = {-1, 1, 0, 0}, dy[4] = {0, 0, -1, 1};
  for (int k = 0; k < 4; k++) {
    RECT tr = {pad + dx[k], pad + dy[k], bw - pad + dx[k], bh - pad + dy[k]};
    DrawTextW(mem, text, -1, &tr, DT_NOPREFIX);
  }
  SetTextColor(mem, RGB(230, 230, 235));
  RECT tr = {pad, pad, bw - pad, bh - pad};
  DrawTextW(mem, text, -1, &tr, DT_NOPREFIX);
  SelectObject(mem, oldfont);

  BitBlt(dc, box.left, box.top, bw, bh, mem, 0, 0, SRCCOPY);
  SelectObject(mem, oldbmp);
  DeleteObject(panel);
  DeleteDC(panel_dc);
  DeleteObject(bmp);
  DeleteDC(mem);
}
