/* dwgwlx.c - Total Commander Lister (WLX) plugin: DWG viewer
   Part of DWG Viewer plugin for Total Commander (WLX).
   GPLv3+ */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <wchar.h>

#include "model.h"
#include "draw.h"
#include "dwgload.h"

/* ------------------------------------------------------------------ */
/* WLX interface constants (from wlx.h in the TC SDK)                  */

#define lcp_wraptext     1
#define lcp_fittowindow  2
#define lcp_ansi         4
#define lcp_ascii        8
#define lcp_variable     12
#define lcp_forceshow    16

#define lcs_findfirst    1
#define lcs_matchcase    2
#define lcs_wholewords   4
#define lcs_backwards    8

#define lc_copy          1
#define lc_newparams     2
#define lc_selectall     3
#define lc_setpercent    4

#define LISTPLUGIN_OK    0
#define LISTPLUGIN_ERROR 1

typedef struct {
  int size;
  DWORD PluginInterfaceVersionLow;
  DWORD PluginInterfaceVersionHi;
  char DefaultIniName[MAX_PATH];
} ListDefaultParamStruct;

/* ------------------------------------------------------------------ */

#define VIEW_CLASS L"TC_DWGViewer_Child"

static HMODULE g_dll_handle;

/* Forward declarations for profiling */
static void log_append_ansi(const char *line);
void model_set_perf_log_cb(void (*cb)(const char *msg));

/* Profiling callback for model.c */
static void perf_log_callback(const char *msg)
{
  log_append_ansi(msg);
}

typedef struct {
  HWND hWnd;
  WCHAR file[MAX_PATH];
  DwgModel *model;
  int bg_white;

  XForm view;      /* model -> device; b == c == 0 (only zoom + pan) */
  int need_fit;
  double fit_scale;

  int flipX;       /* зеркало по горизонтали */
  int flipY;       /* зеркало по вертикали (если файл нарисован «вверх ногами») */

  int dragging;
  int prev_x, prev_y;

  /* content device rect (recomputed from view) */
  RECT dev_content;

  /* asynchronous loading */
  HANDLE hThread;
  volatile LONG loading;   /* 1 while the model is being parsed */
  volatile LONG closing;   /* window is going away; do not post messages */
  volatile LONG refs;      /* window owner + loader thread */
  DWORD load_start;
  int load_source;         /* 0 parsed, 1 memory cache, 2 disk cache */
  wchar_t load_err[512];
} ViewCtx;

#define WM_APP_DWG_LOADED (WM_APP + 10)
#define TIMER_LOADING 1

static wchar_t g_ini_path[MAX_PATH];
static int g_class_registered;

/* ------------------------------------------------------------------ */
/* helpers                                                             */

static void get_ini_path(wchar_t *out, int cch)
{
  if (cch < 8)
    return;
  GetModuleFileNameW(g_dll_handle, out, cch);
  wchar_t *s = wcsrchr(out, L'\\');
  if (s)
    *(s + 1) = 0;
  wcscat(out, L"dwgviewer.ini");
}

static void save_view_opts(ViewCtx *v)
{
  wchar_t ini[MAX_PATH];
  get_ini_path(ini, MAX_PATH);
  WritePrivateProfileStringW(L"Options", L"FlipX", v->flipX ? L"1" : L"0",
                             ini);
  WritePrivateProfileStringW(L"Options", L"FlipY", v->flipY ? L"1" : L"0",
                             ini);
}

/* Зеркалирование вида относительно центра клиентской области. */
static void apply_view_flips(ViewCtx *v)
{
  RECT rc;
  GetClientRect(v->hWnd, &rc);
  int cw = rc.right - rc.left;
  int ch = rc.bottom - rc.top;
  if (v->flipX) {
    v->view.a = -v->view.a;
    v->view.c = -v->view.c;
    v->view.e = (double)cw - v->view.e;
  }
  if (v->flipY) {
    v->view.b = -v->view.b;
    v->view.d = -v->view.d;
    v->view.f = (double)ch - v->view.f;
  }
}

static void ctx_fit(ViewCtx *v)
{
  RECT rc;
  GetClientRect(v->hWnd, &rc);
  int cw = rc.right - rc.left;
  int ch = rc.bottom - rc.top;
  if (cw < 8)
    cw = 8;
  if (ch < 8)
    ch = 8;
  XForm xf;
  if (!draw_fit_xform(v->model, cw, ch, 12, &xf)) {
    XForm *t = &v->view;
    t->a = t->d = 1.0;
    t->b = t->c = 0.0;
    t->e = 4;
    t->f = 4;
    v->fit_scale = 1.0;
  } else {
    v->view = xf;
    v->fit_scale = fabs(xf.a);
  }
  apply_view_flips(v);
  InvalidateRect(v->hWnd, NULL, FALSE);
}

static void dev_content_rect(ViewCtx *v)
{
  RECT rc;
  GetClientRect(v->hWnd, &rc);
  int cw = rc.right - rc.left;
  int ch = rc.bottom - rc.top;
  double x0, y0, x1, y1;
  if (v->model && v->model->has_content) {
    xf_apply(&v->view, v->model->xmin, v->model->ymin, &x0, &y0);
    xf_apply(&v->view, v->model->xmax, v->model->ymax, &x1, &y1);
    v->dev_content.left = (LONG)floor(x0 < x1 ? x0 : x1);
    v->dev_content.right = (LONG)ceil(x0 > x1 ? x0 : x1);
    v->dev_content.top = (LONG)floor(y0 < y1 ? y0 : y1);
    v->dev_content.bottom = (LONG)ceil(y0 > y1 ? y0 : y1);
  } else {
    v->dev_content.left = v->dev_content.top = 0;
    v->dev_content.right = (LONG)cw;
    v->dev_content.bottom = (LONG)ch;
  }
}

static void update_scrollbars(ViewCtx *v)
{
  RECT rc;
  GetClientRect(v->hWnd, &rc);
  int cw = rc.right - rc.left;
  int ch = rc.bottom - rc.top;
  dev_content_rect(v);
  int cw_c = v->dev_content.right - v->dev_content.left;
  int ch_c = v->dev_content.bottom - v->dev_content.top;

  SCROLLINFO si;
  memset(&si, 0, sizeof(si));
  si.cbSize = sizeof(si);
  si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL;
  if (cw_c <= cw) {
    si.nMin = 0;
    si.nMax = 0;
    si.nPage = cw;
    si.nPos = 0;
  } else {
    si.nMin = 0;
    si.nMax = cw_c - cw;
    si.nPage = cw;
    double pad = (cw - cw_c) / 2.0;
    double p = v->dev_content.left + pad - v->view.e;
    si.nPos = (int)(p + 0.5);
  }
  SetScrollInfo(v->hWnd, SB_HORZ, &si, TRUE);

  if (ch_c <= ch) {
    si.nMin = 0;
    si.nMax = 0;
    si.nPage = ch;
    si.nPos = 0;
  } else {
    si.nMin = 0;
    si.nMax = ch_c - ch;
    si.nPage = ch;
    double pad = (ch - ch_c) / 2.0;
    double p = v->dev_content.top + pad - v->view.f;
    si.nPos = (int)(p + 0.5);
  }
  SetScrollInfo(v->hWnd, SB_VERT, &si, TRUE);
}

static void scroll_horizontal(ViewCtx *v, int wparam)
{
  v->need_fit = 0;
  SCROLLINFO si;
  memset(&si, 0, sizeof(si));
  si.cbSize = sizeof(si);
  si.fMask = SIF_POS | SIF_RANGE | SIF_PAGE | SIF_TRACKPOS;
  GetScrollInfo(v->hWnd, SB_HORZ, &si);
  int pos = si.nPos;
  int max = si.nMax - (int)si.nPage + 1;
  if (max < 0)
    max = 0;
  switch (LOWORD(wparam)) {
  case SB_LEFT: pos = 0; break;
  case SB_RIGHT: pos = max; break;
  case SB_LINELEFT: pos -= max / 20; break;
  case SB_LINERIGHT: pos += max / 20; break;
  case SB_PAGELEFT: pos -= (int)si.nPage; break;
  case SB_PAGERIGHT: pos += (int)si.nPage; break;
  case SB_THUMBPOSITION:
  case SB_THUMBTRACK:
    pos = (int)si.nTrackPos;
    break;
  default: return;
  }
  if (pos < 0)
    pos = 0;
  if (pos > max)
    pos = max;
  si.fMask = SIF_POS;
  si.nPos = pos;
  SetScrollInfo(v->hWnd, SB_HORZ, &si, TRUE);
  int cw_c = v->dev_content.right - v->dev_content.left;
  RECT rc;
  GetClientRect(v->hWnd, &rc);
  int cw = rc.right - rc.left;
  double pad = (cw - cw_c) / 2.0;
  v->view.e = v->dev_content.left + pad - pos;
  InvalidateRect(v->hWnd, NULL, FALSE);
}

static void scroll_vertical(ViewCtx *v, int wparam)
{
  v->need_fit = 0;
  SCROLLINFO si;
  memset(&si, 0, sizeof(si));
  si.cbSize = sizeof(si);
  si.fMask = SIF_POS | SIF_RANGE | SIF_PAGE | SIF_TRACKPOS;
  GetScrollInfo(v->hWnd, SB_VERT, &si);
  int pos = si.nPos;
  int max = si.nMax - (int)si.nPage + 1;
  if (max < 0)
    max = 0;
  switch (LOWORD(wparam)) {
  case SB_TOP: pos = 0; break;
  case SB_BOTTOM: pos = max; break;
  case SB_LINEUP: pos -= max / 20; break;
  case SB_LINEDOWN: pos += max / 20; break;
  case SB_PAGEUP: pos -= (int)si.nPage; break;
  case SB_PAGEDOWN: pos += (int)si.nPage; break;
  case SB_THUMBPOSITION:
  case SB_THUMBTRACK:
    pos = (int)si.nTrackPos;
    break;
  default: return;
  }
  if (pos < 0)
    pos = 0;
  if (pos > max)
    pos = max;
  si.fMask = SIF_POS;
  si.nPos = pos;
  SetScrollInfo(v->hWnd, SB_VERT, &si, TRUE);
  int ch_c = v->dev_content.bottom - v->dev_content.top;
  RECT rc;
  GetClientRect(v->hWnd, &rc);
  int ch = rc.bottom - rc.top;
  double pad = (ch - ch_c) / 2.0;
  v->view.f = v->dev_content.top + pad - pos;
  InvalidateRect(v->hWnd, NULL, FALSE);
}

static void zoom_at(ViewCtx *v, int mx, int my, double factor)
{
  if (factor <= 0)
    return;
  double cur = fabs(v->view.a);
  if (cur <= 0)
    return;
  double minz = v->fit_scale * 1e-6;
  double maxz = v->fit_scale * 1e6;
  double newz = cur * factor;
  if (newz < minz || newz > maxz)
    return;
  double k = newz / cur;
  v->need_fit = 0; /* пользователь изменил масштаб — больше не авто-подгонка */
  /* точка модели под курсором остаётся на месте; масштабируем ОБЕ оси,
     сохраняя их знаки (знак d задаёт вертикальную ориентацию). */
  if (v->view.a != 0.0) {
    double xm = ((double)mx - v->view.e) / v->view.a;
    v->view.a *= k;
    v->view.e = (double)mx - v->view.a * xm;
  }
  if (v->view.d != 0.0) {
    double ym = ((double)my - v->view.f) / v->view.d;
    v->view.d *= k;
    v->view.f = (double)my - v->view.d * ym;
  }
  InvalidateRect(v->hWnd, NULL, FALSE);
}

/* ------------------------------------------------------------------ */
/* window proc                                                         */

static void copy_view_to_clipboard(ViewCtx *v)
{
  RECT rc;
  GetClientRect(v->hWnd, &rc);
  int w = rc.right - rc.left;
  int h = rc.bottom - rc.top;
  if (w < 2 || h < 2)
    return;
  HDC sdc = GetDC(v->hWnd);
  HDC mdc = CreateCompatibleDC(sdc);
  BITMAPINFO bi;
  memset(&bi, 0, sizeof(bi));
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void *bits = NULL;
  HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
  if (bm && bits) {
    HBITMAP old = (HBITMAP)SelectObject(mdc, bm);
    DrawOpts o;
    memset(&o, 0, sizeof(o));
    o.bg_white = v->bg_white;
    draw_model(mdc, v->model, &v->view, w, h, &o, 1);
    SelectObject(mdc, old);

    SIZE_T hdrsz = sizeof(BITMAPINFOHEADER);
    SIZE_T pxsz = (SIZE_T)w * (SIZE_T)h * 4;
    if (OpenClipboard(v->hWnd)) {
      EmptyClipboard();
      HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, hdrsz + pxsz);
      if (mem) {
        BYTE *dst = (BYTE *)GlobalLock(mem);
        memcpy(dst, &bi.bmiHeader, hdrsz);
        memcpy(dst + hdrsz, bits, pxsz);
        GlobalUnlock(mem);
        if (SetClipboardData(CF_DIB, mem))
          mem = NULL;
      }
      if (mem)
        GlobalFree(mem);
      CloseClipboard();
    }
  }
  if (bm)
    DeleteObject(bm);
  DeleteDC(mdc);
  ReleaseDC(v->hWnd, sdc);
}

/* ------------------------------------------------------------------ */
/* window proc                                                         */

static LRESULT CALLBACK view_proc(HWND hwnd, UINT msg, WPARAM wParam,
                                  LPARAM lParam)
{
  ViewCtx *v = (ViewCtx *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  switch (msg) {
  case WM_PAINT: {
    PAINTSTRUCT ps;
    BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    HDC mdc = CreateCompatibleDC(ps.hdc);
    HBITMAP bm = CreateCompatibleBitmap(ps.hdc, w, h);
    HBITMAP old = (HBITMAP)SelectObject(mdc, bm);
    DrawOpts o;
    memset(&o, 0, sizeof(o));
    o.bg_white = v ? v->bg_white : 0;
    int loading = v && InterlockedCompareExchange(&v->loading, 0, 0);
    if (loading) {
      RECT fr = { 0, 0, w, h };
      HBRUSH hb = CreateSolidBrush(v->bg_white ? RGB(255, 255, 255)
                                               : RGB(0, 0, 0));
      FillRect(mdc, &fr, hb);
      DeleteObject(hb);
      wchar_t msg[160];
      DWORD secs = (GetTickCount() - v->load_start) / 1000;
      _snwprintf(msg, 160, L"Чтение DWG…  %lu с", (unsigned long)secs);
      SetBkMode(mdc, TRANSPARENT);
      SetTextColor(mdc, v->bg_white ? RGB(0, 0, 0) : RGB(255, 255, 255));
      RECT tr = { 16, 16, w - 16, h - 16 };
      DrawTextW(mdc, msg, -1, &tr,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else if (v && v->model && v->model->has_content)
      draw_model(mdc, v->model, &v->view, w, h, &o, 1);
    else {
      RECT fr = { 0, 0, w, h };
      HBRUSH hb = CreateSolidBrush(v && v->bg_white ? RGB(255, 255, 255)
                                                    : RGB(0, 0, 0));
      FillRect(mdc, &fr, hb);
      DeleteObject(hb);
      const wchar_t *msg1;
      if (v && v->model && !v->model->has_content)
        msg1 = L"Чертёж пуст или не содержит объектов.";
      else if (v && v->load_err[0])
        msg1 = v->load_err;
      else
        msg1 = L"Не удалось загрузить файл.";
      SetBkMode(mdc, TRANSPARENT);
      SetTextColor(mdc, v && v->bg_white ? RGB(0, 0, 0) : RGB(255, 255, 255));
      RECT tr = { 8, 8, w - 8, h - 8 };
      DrawTextW(mdc, msg1, -1, &tr, DT_LEFT | DT_TOP | DT_NOPREFIX |
                                        DT_WORDBREAK);
    }
    BitBlt(ps.hdc, 0, 0, w, h, mdc, 0, 0, SRCCOPY);
    SelectObject(mdc, old);
    DeleteObject(bm);
    DeleteDC(mdc);
    EndPaint(hwnd, &ps);
    return 0;
  }
  case WM_ERASEBKGND:
    return 1;
  case WM_SIZE:
    if (v) {
      if (v->need_fit)
        ctx_fit(v);
      update_scrollbars(v);
      InvalidateRect(hwnd, NULL, FALSE);
    }
    return 0;
  case WM_MOUSEWHEEL: {
    if (!v || !v->model)
      return 0;
    short dz = (short)(HIWORD(wParam));
    POINT pt;
    pt.x = (short)LOWORD(lParam);
    pt.y = (short)HIWORD(lParam);
    ScreenToClient(hwnd, &pt);
    double factor = dz > 0 ? 1.12 : 1.0 / 1.12;
    zoom_at(v, pt.x, pt.y, factor);
    update_scrollbars(v);
    return 0;
  }
  case WM_LBUTTONDOWN:
  case WM_MBUTTONDOWN:
  case WM_RBUTTONDOWN:
    if (v) {
      SetCapture(hwnd);
      v->dragging = 1;
      v->prev_x = (short)LOWORD(lParam);
      v->prev_y = (short)HIWORD(lParam);
    }
    return 0;
  case WM_MOUSEMOVE:
    if (v && v->dragging) {
      int x = (short)LOWORD(lParam);
      int y = (short)HIWORD(lParam);
      v->need_fit = 0;
      v->view.e += (double)(x - v->prev_x);
      v->view.f += (double)(y - v->prev_y);
      v->prev_x = x;
      v->prev_y = y;
      InvalidateRect(hwnd, NULL, FALSE);
    }
    return 0;
  case WM_LBUTTONUP:
  case WM_MBUTTONUP:
  case WM_RBUTTONUP:
    if (v) {
      v->dragging = 0;
      ReleaseCapture();
      update_scrollbars(v);
    }
    return 0;
  case WM_LBUTTONDBLCLK:
    if (v)
      ctx_fit(v);
    return 0;
  case WM_MBUTTONDBLCLK:
    if (v)
      ctx_fit(v);
    return 0;
  case WM_KEYDOWN:
    if (v) {
      RECT rc;
      GetClientRect(hwnd, &rc);
      int cx = (rc.right - rc.left) / 2;
      int cy = (rc.bottom - rc.top) / 2;
      switch (wParam) {
      case VK_ADD:
      case VK_OEM_PLUS:
        zoom_at(v, cx, cy, 1.2);
        break;
      case VK_SUBTRACT:
      case VK_OEM_MINUS:
        zoom_at(v, cx, cy, 1.0 / 1.2);
        break;
      case VK_HOME:
      case 'F':
      case VK_NUMPAD5:
        v->need_fit = 1; /* вернуться к «по габаритам» */
        ctx_fit(v);
        break;
      case 'V': /* зеркало по вертикали */
        v->flipY ^= 1;
        apply_view_flips(v);
        save_view_opts(v);
        InvalidateRect(hwnd, NULL, FALSE);
        update_scrollbars(v);
        break;
      case 'H': /* зеркало по горизонтали */
        v->flipX ^= 1;
        apply_view_flips(v);
        save_view_opts(v);
        InvalidateRect(hwnd, NULL, FALSE);
        update_scrollbars(v);
        break;
      case 'B': /* разворот на 180° */
        v->flipX ^= 1;
        v->flipY ^= 1;
        apply_view_flips(v);
        save_view_opts(v);
        InvalidateRect(hwnd, NULL, FALSE);
        update_scrollbars(v);
        break;
      }
    }
    return 0;
  case WM_HSCROLL:
    if (v) {
      scroll_horizontal(v, (int)wParam);
      update_scrollbars(v);
    }
    return 0;
  case WM_VSCROLL:
    if (v) {
      scroll_vertical(v, (int)wParam);
      update_scrollbars(v);
    }
    return 0;
  case WM_TIMER:
    if (wParam == TIMER_LOADING) {
      if (v && InterlockedCompareExchange(&v->loading, 0, 0))
        InvalidateRect(hwnd, NULL, FALSE);
      else
        KillTimer(hwnd, TIMER_LOADING);
    }
    return 0;
  case WM_APP_DWG_LOADED:
    if (v) {
      KillTimer(hwnd, TIMER_LOADING);
      if (v->need_fit)
        ctx_fit(v);
      update_scrollbars(v);
      InvalidateRect(hwnd, NULL, FALSE);
    }
    return 0;
  case WM_DESTROY:
    KillTimer(hwnd, TIMER_LOADING);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------ */
/* loading                                                             */

/* ------------------------------------------------------------------ */
/* debug log (written next to the plugin)                              */

/* The loader thread and the UI thread both append diagnostics. */
static CRITICAL_SECTION g_log_cs;
static LONG g_log_cs_state = 0;

static void log_lock(void)
{
  if (InterlockedCompareExchange(&g_log_cs_state, 1, 0) == 0) {
    InitializeCriticalSection(&g_log_cs);
    InterlockedExchange(&g_log_cs_state, 2);
  } else {
    while (g_log_cs_state != 2)
      Sleep(0);
  }
  EnterCriticalSection(&g_log_cs);
}

static void log_unlock(void)
{
  LeaveCriticalSection(&g_log_cs);
}

static void log_append(const wchar_t *line)
{
  wchar_t path[MAX_PATH];
  GetModuleFileNameW(g_dll_handle, path, MAX_PATH);
  wchar_t *slash = wcsrchr(path, L'\\');
  if (slash)
    *(slash + 1) = 0;
  wcscat(path, L"dwgviewer.log");
  log_lock();
  FILE *f = _wfopen(path, L"ab");
  if (!f) {
    log_unlock();
    return;
  }
  /* translate wide to UTF-8 and append */
  char buf[4096];
  int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, buf, sizeof(buf), NULL, NULL);
  if (n > 1) {
    fwrite(buf, 1, (size_t)n - 1, f);
    fwrite("\n", 1, 1, f);
  }
  fclose(f);
  log_unlock();
}

static void log_append_ansi(const char *line)
{
  wchar_t path[MAX_PATH];
  GetModuleFileNameW(g_dll_handle, path, MAX_PATH);
  wchar_t *slash = wcsrchr(path, L'\\');
  if (slash)
    *(slash + 1) = 0;
  wcscat(path, L"dwgviewer.log");
  log_lock();
  FILE *f = _wfopen(path, L"ab");
  if (!f) {
    log_unlock();
    return;
  }
  if (line) {
    fwrite(line, 1, strlen(line), f);
    fwrite("\n", 1, 1, f);
  }
  fclose(f);
  log_unlock();
}

static void log_open_result(ViewCtx *v, wchar_t *return_log, int rl_len);

static DWORD WINAPI load_thread(LPVOID param);

static void view_release(ViewCtx *v)
{
  if (!v)
    return;
  if (InterlockedDecrement(&v->refs) > 0)
    return;
  if (v->hThread) {
    CloseHandle(v->hThread);
    v->hThread = NULL;
  }
  if (v->model) {
    model_release(v->model);
    v->model = NULL;
  }
  free(v);
}

static ViewCtx *create_view(const WCHAR *file, HWND parent, int showflags,
                            wchar_t *return_log, int rl_len)
{
  ViewCtx *v = (ViewCtx *)calloc(1, sizeof(ViewCtx));
  if (!v)
    return NULL;
  wcsncpy(v->file, file, MAX_PATH - 1);
  v->bg_white = 0;
  v->refs = 1;

  /* Set profiling callback */
  model_set_perf_log_cb(perf_log_callback);

  wchar_t ini[MAX_PATH];
  GetModuleFileNameW(g_dll_handle, ini, MAX_PATH);
  wchar_t *slash = wcsrchr(ini, L'\\');
  if (slash)
    *(slash + 1) = 0;
  wcscat(ini, L"dwgviewer.ini");
  int bg = GetPrivateProfileIntW(L"Options", L"Background", 0, ini);
  if (bg == 1)
    v->bg_white = 1;
  v->flipX = GetPrivateProfileIntW(L"Options", L"FlipX", 0, ini) == 1;
  v->flipY = GetPrivateProfileIntW(L"Options", L"FlipY", 0, ini) == 1;
  model_set_cache_enabled(
      GetPrivateProfileIntW(L"Options", L"CacheModel", 1, ini) != 0);
  model_set_disk_cache_enabled(
      GetPrivateProfileIntW(L"Options", L"DiskCache", 1, ini) != 0);
  {
    wchar_t eng[32];
    GetPrivateProfileStringW(L"Options", L"Engine", L"auto", eng, 32, ini);
    model_set_engine(lstrcmpiW(eng, L"libredwg") == 0);
  }
  draw_set_text_min_px(
      (double)GetPrivateProfileIntW(L"Options", L"TextMinPx", 4, ini));
  {
    int ws = GetPrivateProfileIntW(L"Options", L"TextWidthScale", 100, ini);
    if (ws < 20)
      ws = 20;
    if (ws > 300)
      ws = 300;
    draw_set_text_width_scale((double)ws / 100.0);
  }

  v->hWnd = CreateWindowExW(0, VIEW_CLASS, file,
                            WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL,
                            0, 0, 4, 4, parent, NULL, g_dll_handle, NULL);
  if (!v->hWnd) {
    /* robust fallback: create a plain OS window and install our window
       procedure manually (in case the class registration was lost) */
    int le = GetLastError();
    wchar_t logline[256];
    _snwprintf(logline, 256, L"  create window failed err=%d -> fallback", le);
    log_append(logline);
    v->hWnd = CreateWindowExW(0, L"STATIC", file,
                              WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL,
                              0, 0, 4, 4, parent, NULL, NULL, NULL);
    if (v->hWnd) {
      SetWindowLongPtrW(v->hWnd, GWLP_WNDPROC, (LONG_PTR)view_proc);
      SetWindowLongPtrW(v->hWnd, GWLP_HWNDPARENT, (LONG_PTR)parent);
    }
  }
  if (!v->hWnd) {
    wchar_t logline[256];
    _snwprintf(logline, 256, L"  create window failed (err=%d), ListLoadW -> NULL",
               GetLastError());
    log_append(logline);
    free(v);
    return NULL;
  }
  SetWindowLongPtrW(v->hWnd, GWLP_USERDATA, (LONG_PTR)v);
  v->need_fit = 1;

  /* Parse in the background so Total Commander is not blocked for the
     duration of a large drawing. The window paints a progress message
     until WM_APP_DWG_LOADED arrives. A tiny synchronously loaded file
     still goes through the same path. */
  v->load_start = GetTickCount();
  InterlockedExchange(&v->loading, 1);
  InterlockedIncrement(&v->refs); /* the loader thread owns a reference */
  v->hThread = CreateThread(NULL, 0, load_thread, v, CREATE_SUSPENDED, NULL);
  if (v->hThread) {
    SetTimer(v->hWnd, TIMER_LOADING, 200, NULL);
    ResumeThread(v->hThread);
    return v;
  }

  /* Thread creation failed: fall back to loading on this thread. */
  InterlockedDecrement(&v->refs);
  InterlockedExchange(&v->loading, 0);
  v->model = model_acquire_ex(file, v->load_err, 512, NULL, NULL,
                              &v->load_source);
  log_open_result(v, return_log, rl_len);
  return v;
}

static void log_open_result(ViewCtx *v, wchar_t *return_log, int rl_len)
{
  wchar_t line[1400];
  DWORD el = v->load_start ? (GetTickCount() - v->load_start) : 0;
  if (v->model) {
    const wchar_t *src = v->load_source == 1 ? L"mem"
                         : v->load_source == 2 ? L"disk"
                                               : L"dwg";
    unsigned long prims = 0;
    for (int i = 0; i < v->model->n_blocks; i++)
      prims += (unsigned long)v->model->blocks[i].n_prims;
    _snwprintf(line, 1400,
               L"OPEN %ls -> OK (v=%hs, objects=%u, texts=%lu, blk=%d, prims=%lu, ext=[%.2f..%.2f]x[%.2f..%.2f], %ls, %lu ms)",
               v->file, v->model->version, v->model->obj_count,
               v->model->n_texts, v->model->render_block, prims,
               v->model->xmin, v->model->xmax, v->model->ymin,
               v->model->ymax, src, (unsigned long)el);
  } else {
    _snwprintf(line, 1400, L"OPEN %ls -> FAIL: %ls", v->file,
               v->load_err[0] ? v->load_err : L"неизвестная ошибка");
  }
  log_append(line);
  if (return_log && rl_len > 0)
    wcsncpy(return_log, line, (size_t)rl_len - 1);
}

static int load_cancelled(void *ctx)
{
  ViewCtx *v = (ViewCtx *)ctx;
  return v->closing != 0;
}

static DWORD WINAPI load_thread(LPVOID param)
{
  ViewCtx *v = (ViewCtx *)param;

  if (InterlockedCompareExchange(&v->closing, 0, 0)) {
    view_release(v);
    return 0;
  }

  DwgModel *m =
      model_acquire_ex(v->file, v->load_err, 512, load_cancelled, v,
                       &v->load_source);

  if (InterlockedCompareExchange(&v->closing, 0, 0)) {
    if (m)
      model_release(m);
    view_release(v);
    return 0;
  }

  v->model = m;
  MemoryBarrier();
  InterlockedExchange(&v->loading, 0);

  log_open_result(v, NULL, 0);

  {
    HWND h = v->hWnd;
    if (h)
      PostMessageW(h, WM_APP_DWG_LOADED, 0, 0);
  }
  /* Persist a freshly parsed model for the next run. Done after the model
     has been handed to the window, so it never delays the first paint. */
  if (m && v->load_source == 0)
    model_cache_save(m, v->file);
  view_release(v);
  return 0;
}

/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* loading                                                             */

HWND __stdcall ListLoadW(HWND parentWin, WCHAR *fileToLoad, int showFlags)
{
  wchar_t olog[600];
  olog[0] = 0;
  wchar_t line[720];
  if (!fileToLoad) {
    log_append(L"ListLoadW: NULL file");
    return NULL;
  }
  _snwprintf(line, 720, L"ListLoadW parent=%p flags=%d file=%ls", parentWin,
             showFlags, fileToLoad);
  log_append(line);
  ViewCtx *v = create_view(fileToLoad, parentWin, showFlags, olog, 600);
  if (!v) {
    _snwprintf(line, 720, L"ListLoadW -> NULL (%ls)", olog);
    log_append(line);
    return NULL;
  }
  /* if the model could not be parsed at all, refuse so TC can try other
     plugins; if it parsed but is empty we still show a message.
     While loading asynchronously the model is not available yet. */
  if (!InterlockedCompareExchange(&v->loading, 0, 0) && !v->model) {
    DestroyWindow(v->hWnd);
    v->hWnd = NULL;
    view_release(v);
    _snwprintf(line, 720, L"ListLoadW -> NULL (model) %ls", olog);
    log_append(line);
    return NULL;
  }
  _snwprintf(line, 720, L"ListLoadW -> window %p %ls", v->hWnd, olog);
  log_append(line);
  return v->hWnd;
}

void __stdcall ListCloseWindowW(HWND listWin)
{
  ViewCtx *v = (ViewCtx *)GetWindowLongPtrW(listWin, GWLP_USERDATA);
  if (v) {
    SetWindowLongPtrW(listWin, GWLP_USERDATA, 0);
    InterlockedExchange(&v->closing, 1);
    KillTimer(listWin, TIMER_LOADING);
    DestroyWindow(listWin);
    view_release(v);
    return;
  }
  DestroyWindow(listWin);
}

void __stdcall ListGetDetectStringW(char *detectString, int maxlen)
{
  /* Simple and robust: any .dwg extension matches (plus user "force"
     via Image/Multimedia menu). DWG files of all versions R13..R2018
     are verified again in ListLoadW. */
  static const char *s = "EXT=\"DWG\" | FORCE";
  if (detectString && maxlen > 0)
    strncpy(detectString, s, (size_t)maxlen - 1);
}

int __stdcall ListSearchTextW(HWND listWin, WCHAR *searchString,
                              int searchParameter)
{
  (void)listWin;
  (void)searchString;
  (void)searchParameter;
  return LISTPLUGIN_ERROR;
}

int __stdcall ListSendCommandW(HWND listWin, int command, int parameter)
{
  ViewCtx *v = (ViewCtx *)GetWindowLongPtrW(listWin, GWLP_USERDATA);
  if (!v)
    return LISTPLUGIN_ERROR;
  switch (command) {
  case lc_copy:
    copy_view_to_clipboard(v);
    return LISTPLUGIN_OK;
  case lc_newparams:
    if (parameter & lcp_fittowindow) {
      ctx_fit(v);
      return LISTPLUGIN_OK;
    }
    return LISTPLUGIN_OK;
  case lc_selectall:
    return LISTPLUGIN_OK;
  case lc_setpercent: {
    /* pan vertically to a fraction of the content */
    if (!v->model || !v->model->has_content)
      return LISTPLUGIN_ERROR;
    v->need_fit = 0;
    int pct = parameter;
    if (pct < 0)
      pct = 0;
    if (pct > 100)
      pct = 100;
    double cy = (v->model->ymin + v->model->ymax) / 2.0;
    double span = v->model->ymax - v->model->ymin;
    double target_y = v->model->ymax - span * pct / 100.0;
    (void)cy;
    RECT rc;
    GetClientRect(listWin, &rc);
    int ch = rc.bottom - rc.top;
    double dy = v->view.d * 0.0;
    (void)dy;
    /* place target_y at vertical center of the window */
    double ym = target_y;
    v->view.f = (double)(ch / 2) - v->view.d * ym;
    InvalidateRect(listWin, NULL, FALSE);
    update_scrollbars(v);
    return LISTPLUGIN_OK;
  }
  }
  return LISTPLUGIN_ERROR;
}

int __stdcall ListPrintW(HWND listWin, WCHAR *fileToPrint, WCHAR *defPrinter,
                         int printFlags, RECT *margins)
{
  (void)fileToPrint;
  (void)defPrinter;
  (void)printFlags;
  ViewCtx *v = (ViewCtx *)GetWindowLongPtrW(listWin, GWLP_USERDATA);
  if (!v || !v->model || !v->model->has_content)
    return LISTPLUGIN_ERROR;

  PRINTDLGW pd;
  memset(&pd, 0, sizeof(pd));
  pd.lStructSize = sizeof(pd);
  pd.hwndOwner = listWin;
  pd.Flags = PD_RETURNDC | PD_NOSELECTION | PD_NOPAGENUMS |
             PD_HIDEPRINTTOFILE;
  if (!PrintDlgW(&pd))
    return LISTPLUGIN_OK; /* user cancelled */

  HDC hdc = pd.hDC;
  if (!hdc) {
    if (pd.hDevMode)
      GlobalFree(pd.hDevMode);
    if (pd.hDevNames)
      GlobalFree(pd.hDevNames);
    return LISTPLUGIN_ERROR;
  }
  int ppix = GetDeviceCaps(hdc, LOGPIXELSX);
  int ppiy = GetDeviceCaps(hdc, LOGPIXELSY);
  int paperw = GetDeviceCaps(hdc, PHYSICALWIDTH);
  int paperh = GetDeviceCaps(hdc, PHYSICALHEIGHT);
  int offx = GetDeviceCaps(hdc, PHYSICALOFFSETX);
  int offy = GetDeviceCaps(hdc, PHYSICALOFFSETY);

  /* margins are in MM_LOMETRIC (1/10 mm). 254 LM units == 1 inch.
     If margins are not provided, use a 5 mm default. */
  int lm = MulDiv(margins ? margins->left : 50, ppix, 254);
  int rm = MulDiv(margins ? margins->right : 50, ppix, 254);
  int tm = MulDiv(margins ? margins->top : 50, ppiy, 254);
  int bm = MulDiv(margins ? margins->bottom : 50, ppiy, 254);
  int mx = offx + lm;
  int my = offy + tm;
  int pw = paperw - (lm + rm);
  int ph = paperh - (tm + bm);
  if (pw < 10)
    pw = 10;
  if (ph < 10)
    ph = 10;

  DOCINFOW di;
  memset(&di, 0, sizeof(di));
  di.cbSize = sizeof(di);
  di.lpszDocName = L"DWG viewer";
  if (StartDocW(hdc, &di) > 0) {
    StartPage(hdc);
    DrawOpts o;
    memset(&o, 0, sizeof(o));
    o.bg_white = 1; /* always print on white */
    XForm xf;
    if (draw_fit_xform(v->model, pw, ph, 0, &xf)) {
      xf.e += mx;
      xf.f += my;
      draw_model(hdc, v->model, &xf, pw + mx, ph + my, &o, 1);
    }
    EndPage(hdc);
    EndDoc(hdc);
  }
  DeleteDC(hdc);
  if (pd.hDevMode)
    GlobalFree(pd.hDevMode);
  if (pd.hDevNames)
    GlobalFree(pd.hDevNames);
  return LISTPLUGIN_OK;
}

int __stdcall ListNotificationReceivedW(HWND listWin, int message,
                                        WPARAM wParam, LPARAM lParam)
{
  (void)listWin;
  (void)message;
  (void)wParam;
  (void)lParam;
  return 0;
}

HBITMAP __stdcall ListGetPreviewBitmapW(WCHAR *fileToLoad, int width,
                                        int height, char *contentBuf,
                                        int contentBufLen)
{
  (void)contentBuf;
  (void)contentBufLen;
  if (!fileToLoad || width < 16 || height < 16)
    return NULL;
  wchar_t errbuf[256];
  DwgModel *m = model_acquire(fileToLoad, errbuf, 256);
  if (!m || !m->has_content) {
    model_release(m);
    return NULL;
  }
  HDC sdc = GetDC(NULL);
  HDC mdc = CreateCompatibleDC(sdc);
  BITMAPINFO bi;
  memset(&bi, 0, sizeof(bi));
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = width;
  bi.bmiHeader.biHeight = -height;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void *bits = NULL;
  HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
  if (bm) {
    HBITMAP old = (HBITMAP)SelectObject(mdc, bm);
    DrawOpts o;
    memset(&o, 0, sizeof(o));
    o.bg_white = 0;
    XForm xf;
    draw_fit_xform(m, width, height, 4, &xf);
    draw_model(mdc, m, &xf, width, height, &o, 0);
    SelectObject(mdc, old);
  }
  DeleteDC(mdc);
  ReleaseDC(NULL, sdc);
  model_release(m);
  return bm;
}

void __stdcall ListSetDefaultParamsW(ListDefaultParamStruct *dps)
{
  if (!dps)
    return;
  if (dps->size >= (int)sizeof(ListDefaultParamStruct) &&
      dps->DefaultIniName[0]) {
    /* The default ini is Total Commander's own wincmd.ini. We store our
       own ini next to the plugin instead. */
    MultiByteToWideChar(CP_ACP, 0, dps->DefaultIniName, -1, g_ini_path,
                        MAX_PATH);
  }
}

/* ANSI wrappers (for compatibility / 32-bit Total Commander) */

typedef HWND(__stdcall *ListLoadA_t)(HWND, char *, int);
typedef void(__stdcall *ListCloseWindowA_t)(HWND);
typedef void(__stdcall *ListGetDetectStringA_t)(char *, int);
typedef int(__stdcall *ListSearchTextA_t)(HWND, char *, int);
typedef int(__stdcall *ListSendCommandA_t)(HWND, int, int);
typedef int(__stdcall *ListPrintA_t)(HWND, char *, char *, int, RECT *);
typedef int(__stdcall *ListNotificationReceivedA_t)(HWND, int, WPARAM,
                                                    LPARAM);
typedef HBITMAP(__stdcall *ListGetPreviewBitmapA_t)(char *, int, int, char *,
                                                    int);

HWND __stdcall ListLoad(HWND parentWin, char *fileToLoad, int showFlags)
{
  WCHAR w[4096];
  if (MultiByteToWideChar(CP_ACP, 0, fileToLoad ? fileToLoad : "", -1, w,
                          4096) == 0)
    return NULL;
  return ListLoadW(parentWin, w, showFlags);
}
void __stdcall ListCloseWindow(HWND listWin) { ListCloseWindowW(listWin); }
void __stdcall ListGetDetectString(char *detectString, int maxlen)
{
  ListGetDetectStringW(detectString, maxlen);
}
int __stdcall ListSearchText(HWND listWin, char *searchString,
                             int searchParameter)
{
  return ListSearchTextW(listWin, NULL, searchParameter);
}
int __stdcall ListSendCommand(HWND listWin, int command, int parameter)
{
  return ListSendCommandW(listWin, command, parameter);
}
int __stdcall ListPrint(HWND listWin, char *fileToPrint, char *defPrinter,
                        int printFlags, RECT *margins)
{
  return ListPrintW(listWin, NULL, NULL, printFlags, margins);
}
int __stdcall ListNotificationReceived(HWND listWin, int message,
                                       WPARAM wParam, LPARAM lParam)
{
  return 0;
}
HBITMAP __stdcall ListGetPreviewBitmap(char *fileToLoad, int width,
                                       int height, char *contentBuf,
                                       int contentBufLen)
{
  WCHAR w[4096];
  if (MultiByteToWideChar(CP_ACP, 0, fileToLoad ? fileToLoad : "", -1, w,
                          4096) == 0)
    return NULL;
  return ListGetPreviewBitmapW(w, width, height, contentBuf, contentBufLen);
}
void __stdcall ListSetDefaultParams(ListDefaultParamStruct *dps)
{
  ListSetDefaultParamsW(dps);
}

static void register_view_class(void)
{
  if (g_class_registered)
    return;
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = view_proc;
  wc.hInstance = g_dll_handle;
  wc.hCursor = LoadCursor(NULL, IDC_ARROW);
  wc.hbrBackground = NULL;
  wc.lpszClassName = VIEW_CLASS;
  RegisterClassExW(&wc);
  g_class_registered = 1;
}

BOOL __stdcall DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
  (void)reserved;
  if (reason == DLL_PROCESS_ATTACH) {
    g_dll_handle = hinst;
    dwg_module = hinst; /* lets the LibreDWG loader find our own dir */
    DisableThreadLibraryCalls(hinst);
    register_view_class();
    log_append(L"PLUGIN LOADED");
  }
  return TRUE;
}