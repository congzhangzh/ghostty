#include "host.h"

// ---------------------------------------------------------------------------
// Icons on the window menu's items, as the macOS app gives its menu items
// SF Symbols (macos/Sources/App/AppDelegate.swift setupMenuImages). Here the
// glyphs come from Windows 11's own icon font, Segoe Fluent Icons (Segoe MDL2
// Assets on Windows 10, the same code points); with neither (Wine), no icons.
// No artwork: each glyph is drawn into a 32-bit premultiplied bitmap at the
// menu's DPI in the menu's text colour (MENUITEMINFO.hbmpItem).
//
// Only the items both apps have; Windows' own (Restore, Minimize, Close…)
// keep the glyphs Windows gives them.

static const struct {
  UINT id;
  WCHAR glyph;
  const char* mac;  // the SF Symbol the macOS app uses for it
} kIcons[] = {
    {IDM_ABOUT, 0xE946, "info.circle"},  // Info
    {IDM_OPEN_CONFIG, 0xE713, "gear"},   // Setting
    {IDM_RELOAD_CONFIG, 0xE72C,
     "arrow.trianglehead.2.clockwise.rotate.90"},      // Refresh
    {IDM_FONT_RESET_SIZE, 0xE8E9, "textformat.size"},  // FontSize
};
#define NICONS (sizeof(kIcons) / sizeof(kIcons[0]))

static HBITMAP g_bmp[NICONS];
static UINT g_bmp_dpi;
static COLORREF g_bmp_color;
static int g_font_known = -1;  // the icon font: -1 not looked for yet, 0 none
static WCHAR g_face[LF_FACESIZE];

static int CALLBACK found_font(const LOGFONTW* lf,
                               const TEXTMETRICW* tm,
                               DWORD type,
                               LPARAM lp) {
  (void)lf;
  (void)tm;
  (void)type;
  *(bool*)lp = true;
  return 0;
}

static bool font_installed(const WCHAR* face) {
  LOGFONTW lf = {0};
  lf.lfCharSet = DEFAULT_CHARSET;
  wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
  bool found = false;
  HDC dc = GetDC(NULL);
  EnumFontFamiliesExW(dc, &lf, found_font, (LPARAM)&found, 0);
  ReleaseDC(NULL, dc);
  return found;
}

// GHOSTTY_TEST_ICON_FONT=<face> (tests only): that font instead, so the
// drawing can be tested where Windows' icon fonts are not (Wine).
static bool icon_font(void) {
  if (g_font_known >= 0)
    return g_font_known;
  g_font_known = 0;
  const char* test = getenv("GHOSTTY_TEST_ICON_FONT");
  if (test && *test) {
    MultiByteToWideChar(CP_UTF8, 0, test, -1, g_face, LF_FACESIZE);
    g_font_known = font_installed(g_face);
  } else {
    const WCHAR* faces[] = {L"Segoe Fluent Icons", L"Segoe MDL2 Assets"};
    for (int i = 0; i < 2 && !g_font_known; i++)
      if (font_installed(faces[i])) {
        wcscpy(g_face, faces[i]);
        g_font_known = 1;
      }
  }
  return g_font_known;
}

// One glyph as a size x size 32-bit premultiplied bitmap in `color`: drawn
// white on black in grayscale (no ClearType: its colour fringes would show),
// the grey level taken as the alpha.
static HBITMAP glyph_bitmap(WCHAR glyph, int size, COLORREF color) {
  BITMAPINFO bi = {0};
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = size;
  bi.bmiHeader.biHeight = -size;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = NULL;
  HDC dc = CreateCompatibleDC(NULL);
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
  if (!bmp || !bits) {
    if (bmp)
      DeleteObject(bmp);
    DeleteDC(dc);
    return NULL;
  }
  HGDIOBJ old = SelectObject(dc, bmp);
  memset(bits, 0, (size_t)size * size * 4);
  HFONT font =
      CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                  ANTIALIASED_QUALITY, DEFAULT_PITCH, g_face);
  HGDIOBJ oldf = SelectObject(dc, font);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  RECT rc = {0, 0, size, size};
  WCHAR s[2] = {glyph, 0};
  DrawTextW(dc, s, 1, &rc,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  GdiFlush();
  uint8_t* p = bits;
  uint8_t r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
  for (int i = 0; i < size * size; i++, p += 4) {
    unsigned a =
        p[2] > p[1] ? (p[2] > p[0] ? p[2] : p[0]) : (p[1] > p[0] ? p[1] : p[0]);
    p[0] = (uint8_t)(b * a / 255);
    p[1] = (uint8_t)(g * a / 255);
    p[2] = (uint8_t)(r * a / 255);
    p[3] = (uint8_t)a;
  }
  SelectObject(dc, oldf);
  DeleteObject(font);
  SelectObject(dc, old);
  DeleteDC(dc);
  return bmp;
}

bool icon_font_face(WCHAR* face) {
  if (!icon_font()) return false;
  wcscpy(face, g_face);
  return true;
}

// Puts the icons on the window menu `m` of `hwnd` (its submenus too), made
// again when the DPI or the menu's text colour changed. Before the menu shows,
// and before the test pipe lists it.
void menu_icons_apply(HMENU m, HWND hwnd) {
  if (!m || !icon_font())
    return;
  UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
  if (!dpi)
    dpi = 96;
  COLORREF color = GetSysColor(COLOR_MENUTEXT);
  if (dpi != g_bmp_dpi || color != g_bmp_color) {
    int size = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    if (size <= 0)
      size = MulDiv(16, (int)dpi, 96);
    // Every window's menu shares the bitmaps: all of them move to the new
    // ones before the old are deleted.
    for (size_t i = 0; i < NICONS; i++) {
      HBITMAP b = glyph_bitmap(kIcons[i].glyph, size, color);
      MENUITEMINFOW mi = {sizeof(mi)};
      mi.fMask = MIIM_BITMAP;
      mi.hbmpItem = b;
      SetMenuItemInfoW(m, kIcons[i].id, FALSE, &mi);
      for (Frame* f = g_frames; f; f = f->next) {
        HMENU fm = GetSystemMenu(f->hwnd, FALSE);
        if (fm && fm != m)
          SetMenuItemInfoW(fm, kIcons[i].id, FALSE, &mi);
      }
      if (g_bmp[i])
        DeleteObject(g_bmp[i]);
      g_bmp[i] = b;
    }
    g_bmp_dpi = dpi;
    g_bmp_color = color;
    return;
  }
  for (size_t i = 0; i < NICONS;
       i++) {  // a menu that has not had them yet (another window's)
    MENUITEMINFOW mi = {sizeof(mi)};
    mi.fMask = MIIM_BITMAP;
    if (GetMenuItemInfoW(m, kIcons[i].id, FALSE, &mi) &&
        mi.hbmpItem != g_bmp[i]) {
      mi.hbmpItem = g_bmp[i];
      SetMenuItemInfoW(m, kIcons[i].id, FALSE, &mi);
    }
  }
}
