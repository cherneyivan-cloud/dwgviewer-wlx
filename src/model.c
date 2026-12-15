/* model.c - DWG parsing and primitive extraction via LibreDWG
   Part of DWG Viewer plugin for Total Commander (WLX).
   GPLv3+ */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <wchar.h>
#include <windows.h>

#include "model.h"
#include "aci.h"
#include "draw.h"
#include "dwgload.h"

/* ================================================================== */
/* Profiling helpers (timing instrumentation)                         */
/* ================================================================== */

/* Callback set by dwgwlx.c to log perf messages to file */
typedef void (*PerfLogCallback)(const char *msg);
static PerfLogCallback g_perf_log_cb = NULL;

void model_set_perf_log_cb(PerfLogCallback cb)
{
  g_perf_log_cb = cb;
}

void model_perf_log(const char *msg)
{
  if (!msg)
    return;
  if (g_perf_log_cb)
    g_perf_log_cb(msg);
  else
    fprintf(stderr, "%s\n", msg);
}

#ifdef PROFILE_ENABLED
static void perf_log_msg(const char *msg)
{
  if (g_perf_log_cb)
    g_perf_log_cb(msg);
  fprintf(stderr, "%s\n", msg);
}
#else
#define perf_log_msg(m) do { (void)(m); } while (0)
#endif

#ifdef PROFILE_ENABLED
static ULONGLONG perf_mark(const char *label)
{
  ULONGLONG t = GetTickCount64();
  char buf[256];
  snprintf(buf, sizeof(buf), "[PERF] %s: %llu ms", label, t);
  perf_log_msg(buf);
  return t;
}

static void perf_delta(const char *label, ULONGLONG t0)
{
  ULONGLONG t1 = GetTickCount64();
  char buf[256];
  snprintf(buf, sizeof(buf), "[PERF] %s: delta %llu ms", label, t1 - t0);
  perf_log_msg(buf);
}

static void perf_stat(const char *label, unsigned long value)
{
  char buf[256];
  snprintf(buf, sizeof(buf), "[STAT] %s: %lu", label, value);
  perf_log_msg(buf);
}
#else
#define perf_mark(l) (0ULL)
#define perf_delta(l, t) do { (void)(t); } while (0)
#define perf_stat(l, v) do { (void)(v); } while (0)
#endif

/* ================================================================== */

static KPrim *prim_append(MBlock *b)
{
  if (b->n_prims >= b->cap_prims) {
    int nc = b->cap_prims ? b->cap_prims * 2 : 256;
    KPrim *np = (KPrim *)realloc(b->prims, (size_t)nc * sizeof(KPrim));
    if (!np)
      return NULL;
    b->prims = np;
    b->cap_prims = nc;
  }
  KPrim *p = &b->prims[b->n_prims];
  memset(p, 0, sizeof(*p));
  b->n_prims++;
  b->prim_emitted++;  /* track emission count */
  return p;
}

static MInsert *insert_append(MBlock *b)
{
  if (b->n_inserts >= b->cap_inserts) {
    int nc = b->cap_inserts ? b->cap_inserts * 2 : 64;
    MInsert *ni = (MInsert *)realloc(b->inserts, (size_t)nc * sizeof(MInsert));
    if (!ni)
      return NULL;
    b->inserts = ni;
    b->cap_inserts = nc;
  }
  MInsert *r = &b->inserts[b->n_inserts];
  memset(r, 0, sizeof(*r));
  r->target = -1;
  r->scale[0] = r->scale[1] = 1.0;
  b->n_inserts++;
  return r;
}

/* ------------------------------------------------------------------ */
/* colors                                                              */

static int is_fin(double v)
{
  return !isnan(v) && !isinf(v);
}

static COLORREF color_from_rgb(DWORD rgb)
{
  /* rgb is 0x00RRGGBB */
  BYTE r = (BYTE)((rgb >> 16) & 0xFF);
  BYTE g = (BYTE)((rgb >> 8) & 0xFF);
  BYTE b = (BYTE)(rgb & 0xFF);
  return RGB(r, g, b);
}

/* A Dwg_Color with method TRUECOLOR may actually carry a packed ACI index in
   its low byte: R2004+ drawings store index colours as 0xC3000000 | index
   (layers and entities alike, seen from AutoCAD/nanoCAD). Values 1..255 are
   therefore palette indices, larger values are real 24-bit colours. */
static COLORREF cmc_rgb_color(DWORD rgb)
{
  DWORD v = rgb & 0xFFFFFF;
  if (v >= 1 && v <= 255)
    return aci_color((int)v);
  return color_from_rgb(rgb);
}

/* COLORREF из Dwg_Color с запасным значением (для ByBlock/ByLayer). */
static COLORREF cmc_color(Dwg_Color *c, COLORREF fallback)
{
  if (!c)
    return fallback;
  DWORD v = c->rgb & 0xFFFFFF;
  if (c->method == DWG_COLOR_METHOD_TRUECOLOR && c->rgb && v != 0x100)
    return cmc_rgb_color(c->rgb);
  if (c->index >= 1 && c->index <= 255)
    return aci_color(c->index);
  return fallback;
}

static COLORREF layer_color(Dwg_Data *dwg, Dwg_Object_Ref *lref)
{
  if (!lref)
    return RGB(255, 255, 255);
  Dwg_Object *lobj = dwg_ref_object(dwg, lref);
  if (!lobj || lobj->fixedtype != DWG_TYPE_LAYER)
    return RGB(255, 255, 255);
  Dwg_Object_LAYER *lyr = lobj->tio.object->tio.LAYER;
  if (!lyr)
    return RGB(255, 255, 255);
  Dwg_Color *c = &lyr->color;
  DWORD v = c->rgb & 0xFFFFFF;
  if (c->method == DWG_COLOR_METHOD_TRUECOLOR && c->rgb && v != 0x100)
    return cmc_rgb_color(c->rgb);
  if (c->index >= 1 && c->index <= 255)
    return aci_color(c->index);
  if (c->index == 0) /* bylayer layer color = white-ish */
    return RGB(255, 255, 255);
  return RGB(255, 255, 255);
}

/* returns 1 if the entity's layer is off or frozen */
static int layer_is_off(Dwg_Data *dwg, Dwg_Object_Ref *lref)
{
  if (!lref)
    return 0;
  Dwg_Object *lobj = dwg_ref_object(dwg, lref);
  if (!lobj || lobj->fixedtype != DWG_TYPE_LAYER)
    return 0;
  Dwg_Object_LAYER *lyr = lobj->tio.object->tio.LAYER;
  if (!lyr)
    return 0;
  if (lyr->off || lyr->frozen)
    return 1;
  return 0;
}

static COLORREF ent_color(Dwg_Data *dwg, Dwg_Object_Entity *ent)
{
  Dwg_Color *c = &ent->color;
  DWORD v = c->rgb & 0xFFFFFF;
  /* method 0xC3 with value 0x100 is LibreDWG's way of saying ByLayer */
  if (c->method == DWG_COLOR_METHOD_TRUECOLOR && c->rgb && v != 0x100)
    return cmc_rgb_color(c->rgb);
  if (c->index == 256 || c->method == DWG_COLOR_METHOD_BYLAYER ||
      (c->method == DWG_COLOR_METHOD_TRUECOLOR && v == 0x100))
    return layer_color(dwg, ent->layer);
  if (c->index == 0 || c->method == DWG_COLOR_METHOD_BYBLOCK) {
    /* ByBlock: typically white */
    return RGB(255, 255, 255);
  }
  if (c->index >= 1 && c->index <= 255)
    return aci_color(c->index);
  if (c->index < 0) /* negative = layer off */
    return layer_color(dwg, ent->layer);
  return RGB(255, 255, 255);
}

/* map entity linetype name to a GDI style */
static int ent_pen_style(Dwg_Data *dwg, Dwg_Object_Entity *ent)
{
  Dwg_Object_Ref *lref = ent->ltype;
  if (!lref)
    return DPS_SOLID;
  Dwg_Object *lobj = dwg_ref_object(dwg, lref);
  if (!lobj || lobj->fixedtype != DWG_TYPE_LTYPE)
    return DPS_SOLID;
  Dwg_Object_LTYPE *lt = lobj->tio.object->tio.LTYPE;
  if (!lt || !lt->name)
    return DPS_SOLID;
  const char *name = lt->name;
  /* normalize: strip leading and compare lowercase */
  static const struct { const char *n; int st; } map[] = {
      {"hidden", DPS_DASH},      {"dashed", DPS_DASH},
      {"center", DPS_DASHDOT},   {"center2", DPS_DASHDOT},
      {"dashdot", DPS_DASHDOT},  {"phantom", DPS_DASHDOTDOT},
      {"bylayer", DPS_SOLID},    {"byblock", DPS_SOLID},
      {"dashed2", DPS_DASH},     {"dashdot2", DPS_DASHDOT},
      {"dot", DPS_DOT},          {"dot2", DPS_DOT},
      {"border", DPS_DASHDOT},   {"divide", DPS_DASHDOTDOT},
      {NULL, DPS_SOLID}};
  /* compare ignoring case and leading/trailing spaces */
  const char *p = name;
  while (*p == ' ' || *p == '\t')
    p++;
  size_t len = strlen(p);
  while (len && (p[len - 1] == ' ' || p[len - 1] == '\t'))
    len--;
  for (int i = 0; map[i].n; i++) {
    if (strlen(map[i].n) == len && strnicmp(p, map[i].n, len) == 0)
      return map[i].st;
  }
  /* GDI style only for well known names; anything else: solid */
  return DPS_SOLID;
}

/* ------------------------------------------------------------------ */
/* text helpers                                                        */

/* strip MTEXT formatting codes and convert to wide.
   The result is owned by the caller (wchar_t*). */
/* Определение UTF-16LE и длины до терминатора.
   LibreDWG для части DWG возвращает text_value как сырые байты UTF-16LE в
   char*.  strlen() тут не годится (у ASCII-символов старший байт = 0x00 и
   обрывает C-строку), поэтому идём по 16-битным единицам:
     - если встретили 0000 на чётной позиции — это терминатор (конец);
     - если старший байт единицы не похож на старший байт BMP-символа
       (0x00 Latin, 0x04/0x05 кириллица и т.п.) — это не UTF-16LE.
   Возвращает длину в байтах (>=0) либо -1, если строка не UTF-16LE. */
static int detect_utf16le_len(const unsigned char *s)
{
  int i = 0, pairs = 0;
  while (i + 1 < 8190) {
    unsigned char lo = s[i];
    unsigned char hi = s[i + 1];
    if (lo == 0 && hi == 0)
      return (i >= 2) ? i : -1; /* нашли терминатор 0000 */
    /* допустимые старшие байты: Latin (00), кириллица (04/05),
       общая пунктуация/символы (20..27) */
    if (!(hi == 0x00 || hi == 0x04 || hi == 0x05 ||
          (hi >= 0x20 && hi <= 0x27)))
      return -1;
    i += 2;
    pairs++;
    /* Защита от чтения «мимо»: раньше здесь использовался strlen(), но для
       UTF-16LE он обрывается на первом нулевом байте и любая строка длиннее
       ~32 символов не распознавалась (текст терялся). Ограничиваем только
       разумной длиной. */
    if (i > 4096 || pairs > 2048)
      return -1;
  }
  return -1;
}

/* Обработка уже «широкой» строки: убираем MTEXT-формат, \P -> перевод строки
   и коды %%c/%%d/%%p. */
static wchar_t *finish_text_w(const wchar_t *in)
{
  wchar_t tmp[4096];
  int n = 0, i = 0;
  while (in[i] && n < 4090) {
    wchar_t c = in[i];
    /* фигурные скобки MTEXT задают формат группы — сами скобки убираем,
       а текст внутри СОХРАНЯЕМ */
    if (c == L'{' || c == L'}') {
      i++;
      continue;
    }
    if (c == L'\\') {
      wchar_t nx = in[i + 1];
      if (nx == L'P') { tmp[n++] = L'\n'; i += 2; continue; }
      if (nx == L'~') { tmp[n++] = L' '; i += 2; continue; }
      if (nx == L'\\') { tmp[n++] = L'\\'; i += 2; continue; }
      if (nx == L'{') { tmp[n++] = L'{'; i += 2; continue; }
      if (nx == L'}') { tmp[n++] = L'}'; i += 2; continue; }
      /* \U+XXXX — Unicode-символ, записанный кодом (часто в MTEXT из
         русских версий CAD). Без этого в тексте оставалось "+041E+0431". */
      if ((nx == L'U' || nx == L'u') && in[i + 2] == L'+') {
        unsigned int code = 0;
        int ok = 1;
        for (int k = 0; k < 4; k++) {
          wchar_t ch = in[i + 3 + k];
          int v;
          if (ch >= L'0' && ch <= L'9')
            v = ch - L'0';
          else if (ch >= L'A' && ch <= L'F')
            v = ch - L'A' + 10;
          else if (ch >= L'a' && ch <= L'f')
            v = ch - L'a' + 10;
          else {
            ok = 0;
            break;
          }
          code = (code << 4) | (unsigned int)v;
        }
        if (ok) {
          if (n < 4088)
            tmp[n++] = (wchar_t)code;
          i += 7;
          continue;
        }
      }
      /* \S = stacked text (fraction). Keep the content: "1^2" -> "1/2". */
      if (nx == L'S' || nx == L's') {
        i += 2;
        while (in[i] && in[i] != L';' && n < 4085) {
          if (in[i] == L'^')
            tmp[n++] = L'/';
          else if (in[i] == L'#')
            tmp[n++] = L'/';
          else
            tmp[n++] = in[i];
          i++;
        }
        if (in[i] == L';')
          i++;
        continue;
      }
      /* коды с параметрами (до ';'): \A1; \C1; \fArial|...; \H..; \W..; \Q..; \T..; \p.. */
      if (nx == L'A' || nx == L'a' || nx == L'C' || nx == L'c' ||
          nx == L'F' || nx == L'f' || nx == L'H' || nx == L'h' ||
          nx == L'Q' || nx == L'q' ||
          nx == L'T' || nx == L't' || nx == L'W' || nx == L'w' ||
          nx == L'p') {
        i += 2;
        while (in[i] && in[i] != L';')
          i++;
        if (in[i] == L';')
          i++;
        continue;
      }
      /* прочие переключатели (\L \O \K \N \X...) — без параметров */
      i += 2;
      continue;
    }
    if (c == L'%' && in[i + 1] == L'%' && in[i + 2]) {
      if (in[i + 2] == L'c') { tmp[n++] = 0x2300; i += 3; continue; }
      if (in[i + 2] == L'd') { tmp[n++] = 0x00B0; i += 3; continue; }
      if (in[i + 2] == L'p') { tmp[n++] = 0x00B1; i += 3; continue; }
      if (in[i + 2] == L'%') { tmp[n++] = L'%'; i += 3; continue; }
    }
    tmp[n++] = c;
    i++;
  }
  tmp[n] = 0;
  if (n == 0)
    return NULL;
  wchar_t *out = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t));
  if (out)
    wcscpy(out, tmp);
  return out;
}

/* Проверка, что строка является корректной UTF-8.
   Многие русские DWG (особенно R2000-R2004 и файлы из русских версий CAD)
   хранят текст в кодировке Windows-1251.  В этом случае строка НЕ является
   валидным UTF-8, и мы декодируем её как CP1251. */
static int is_valid_utf8(const unsigned char *s)
{
  if (!s)
    return 0;
  size_t len = strlen((const char *)s);
  size_t i = 0;
  while (i < len) {
    unsigned char c = s[i];
    if (c < 0x80) {
      i++;
    } else if ((c & 0xE0) == 0xC0) {
      if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80)
        return 0;
      i += 2;
    } else if ((c & 0xF0) == 0xE0) {
      if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 ||
          (s[i + 2] & 0xC0) != 0x80)
        return 0;
      i += 3;
    } else if ((c & 0xF8) == 0xF0) {
      if (i + 3 >= len || (s[i + 1] & 0xC0) != 0x80 ||
          (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80)
        return 0;
      i += 4;
    } else {
      return 0; /* недопустимый ведущий байт (0x80-0xBF, 0xF8-0xFF) */
    }
  }
  return 1;
}

static wchar_t *make_text_w(const char *utf8)
{
  if (!utf8)
    return NULL;
  /* LibreDWG возвращает часть текстов как сырые байты UTF-16LE в char*. */
  {
    int rawlen = detect_utf16le_len((const unsigned char *)utf8);
    if (rawlen >= 2) {
      wchar_t wbuf[4096];
      int m = 0;
      for (int i = 0; i + 1 < rawlen && m < 4090; i += 2) {
        unsigned w = (unsigned)(unsigned char)utf8[i] |
                     ((unsigned)(unsigned char)utf8[i + 1] << 8);
        if (w == 0)
          break;
        wbuf[m++] = (wchar_t)w;
      }
      wbuf[m] = 0;
      return finish_text_w(wbuf);
    }
  }
  int utf8_ok = is_valid_utf8((const unsigned char *)utf8);
  /* декодируем (UTF-8 либо CP1251) в широкую строку, а MTEXT-коды
     обрабатываем единообразно в finish_text_w() */
  wchar_t wbuf[4096];
  int n = 0;
  const unsigned char *s = (const unsigned char *)utf8;
  while (*s && n < 4090) {
    if (*s < 0x80) {
      wbuf[n++] = (wchar_t)*s;
      s++;
    } else if (utf8_ok && (*s & 0xE0) == 0xC0 && s[1] &&
               (s[1] & 0xC0) == 0x80) {
      wbuf[n++] = (wchar_t)(((*s & 0x1F) << 6) | (s[1] & 0x3F));
      s += 2;
    } else if (utf8_ok && (*s & 0xF0) == 0xE0 && s[1] && s[2] &&
               (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
      wbuf[n++] = (wchar_t)(((*s & 0x0F) << 12) | ((s[1] & 0x3F) << 6) |
                            (s[2] & 0x3F));
      s += 3;
    } else if (utf8_ok && (*s & 0xF8) == 0xF0 && s[1] && s[2] && s[3] &&
               (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
               (s[3] & 0xC0) == 0x80) {
      wchar_t c = (wchar_t)((((*s & 0x07) << 18) | ((s[1] & 0x3F) << 12) |
                            ((s[2] & 0x3F) << 6) | (s[3] & 0x3F)) - 0x10000);
      if (c < 0xD800 || c >= 0xDC00)
        wbuf[n++] = c + 0xDC00;
      s += 4;
    } else {
      unsigned char b = *s;
      if (b == 0xA8)
        wbuf[n++] = 0x0401;
      else if (b == 0xB8)
        wbuf[n++] = 0x0451;
      else if (b >= 0xC0 && b <= 0xDF)
        wbuf[n++] = (wchar_t)(0x0410 + (b - 0xC0));
      else if (b >= 0xE0 && b <= 0xFF)
        wbuf[n++] = (wchar_t)(0x0430 + (b - 0xE0));
      else
        wbuf[n++] = (wchar_t)b;
      s++;
    }
  }
  wbuf[n] = 0;
  return finish_text_w(wbuf);
}

static void emit_text_wrap(MBlock *b, MPt pos, double height, double rot,
                           const char *utf8, COLORREF color, double wrap,
                           int attach, double linespace, double wf);

static void emit_text(MBlock *b, MPt pos, double height, double rot,
                      const char *utf8, COLORREF color)
{
  emit_text_wrap(b, pos, height, rot, utf8, color, 0.0, 0, 1.0, 1.0);
}

static void emit_text_wrap(MBlock *b, MPt pos, double height, double rot,
                           const char *utf8, COLORREF color, double wrap,
                           int attach, double linespace, double wf)
{
  if (height <= 0 || height > 1e12)
    height = 1e-5;
  if (!is_fin(height) || !is_fin(pos.x) || !is_fin(pos.y))
    return;
  if (!is_fin(wf) || wf < 0.01 || wf > 100.0)
    wf = 1.0;
  wchar_t *w = make_text_w(utf8);
  if (!w)
    return;
  KPrim *p = prim_append(b);
  if (!p) { free(w); return; }
  p->kind = KP_TEXT;
  p->color = color;
  p->pos = pos;
  p->height = height;
  p->rot = rot;
  p->wrap_width = (is_fin(wrap) && wrap > 0) ? wrap : 0.0;
  p->attach = (attach >= 1 && attach <= 9) ? attach : 0;
  p->linespace = (is_fin(linespace) && linespace > 0) ? linespace : 1.0;
  p->wf = wf;
  p->text = w;
  b->n_texts++;
}

/* ------------------------------------------------------------------ */
/* geometry emitters                                                   */

static void emit_line(MBlock *b, double x1, double y1, double x2, double y2,
                      COLORREF color, int pen)
{
  if (!is_fin(x1) || !is_fin(y1) || !is_fin(x2) || !is_fin(y2))
    return;
  KPrim *p = prim_append(b);
  if (!p)
    return;
  p->kind = KP_POLY;
  p->color = color;
  p->pen = pen;
  p->n = 0;
  p->p = (MPt *)malloc(2 * sizeof(MPt));
  if (!p->p) { b->n_prims--; return; }
  p->p[0].x = x1; p->p[0].y = y1;
  p->p[1].x = x2; p->p[1].y = y2;
  p->n = 2;
}

static void emit_polygon(MBlock *b, const MPt *pts, int n,
                         COLORREF color, int pen, int fill)
{
  if (n < 2)
    return;
  for (int i = 0; i < n; i++) {
    if (!is_fin(pts[i].x) || !is_fin(pts[i].y))
      return;
  }
  KPrim *p = prim_append(b);
  if (!p)
    return;
  p->kind = KP_POLY;
  p->color = color;
  p->pen = pen;
  p->fill = fill;
  p->n = n;
  p->p = (MPt *)malloc((size_t)n * sizeof(MPt));
  if (!p->p) { b->n_prims--; return; }
  memcpy(p->p, pts, (size_t)n * sizeof(MPt));
}

static void emit_arc_pts(MBlock *b, double cx, double cy, double r,
                         double a0, double a1, COLORREF color, int pen)
{
  if (!is_fin(cx) || !is_fin(cy) || !is_fin(r) || r <= 0)
    return;
  if (!is_fin(a0) || !is_fin(a1))
    return;
  double span = a1 - a0;
  while (span < 0)
    span += 2 * M_PI;
  while (span > 2 * M_PI)
    span -= 2 * M_PI;
  int n = (int)(span / (M_PI / 30.0)) + 2;
  if (n < 4)
    n = 4;
  if (n > 480)
    n = 480;
  MPt *pts = (MPt *)malloc((size_t)n * sizeof(MPt));
  if (!pts)
    return;
  for (int i = 0; i < n; i++) {
    double a = a0 + span * (double)i / (double)(n - 1);
    pts[i].x = cx + r * cos(a);
    pts[i].y = cy + r * sin(a);
  }
  emit_polygon(b, pts, n, color, pen, 0);
  free(pts);
}

/* Дуга со знаковым размахом span (может быть отрицательным: по часовой).
   Раньше здесь использовалась emit_arc_pts(), которая всегда «доводит»
   размах до положительного — из-за этого CW-дуги булджей превращались в
   почти полную окружность (гигантские эллипсы в масштабированных блоках). */
static void emit_arc_signed(MBlock *b, double cx, double cy, double r,
                            double a0, double span, COLORREF color, int pen)
{
  if (!is_fin(cx) || !is_fin(cy) || !is_fin(r) || r <= 0)
    return;
  if (!is_fin(a0) || !is_fin(span))
    return;
  double as = fabs(span);
  if (as < 1e-12)
    return;
  int n = (int)(as / (M_PI / 30.0)) + 2;
  if (n < 4)
    n = 4;
  if (n > 480)
    n = 480;
  MPt *pts = (MPt *)malloc((size_t)n * sizeof(MPt));
  if (!pts)
    return;
  for (int i = 0; i < n; i++) {
    double a = a0 + span * (double)i / (double)(n - 1);
    pts[i].x = cx + r * cos(a);
    pts[i].y = cy + r * sin(a);
  }
  emit_polygon(b, pts, n, color, pen, 0);
  free(pts);
}

/* Булдж -> параметры дуги (центр, радиус, начало, знаковый размах).
   b = tan(theta/4), theta — знаковый вписанный угол (b>0 — против часовой).
   Возвращает 1 при успехе. */
static int bulge_to_arc(MPt p0, MPt p1, double b,
                        double *cx, double *cy, double *r,
                        double *a0, double *span)
{
  if (!is_fin(b) || b == 0.0)
    return 0;
  double dx = p1.x - p0.x, dy = p1.y - p0.y;
  double c = sqrt(dx * dx + dy * dy);
  if (!(c > 1e-12))
    return 0;
  double theta = 4.0 * atan(b);
  if (!is_fin(theta) || fabs(theta) < 1e-12)
    return 0;
  double rr = c / (2.0 * sin(theta / 2.0));
  if (!is_fin(rr))
    return 0;
  double R = fabs(rr);
  double sag = fabs(b) * c / 2.0;   /* стрелка прогиба */
  double h = R - sag;
  double perpx = -dy / c, perpy = dx / c; /* левая нормаль к хорде */
  double sign = (b > 0.0) ? 1.0 : -1.0;   /* центр — напротив прогиба */
  double mx = (p0.x + p1.x) / 2.0, my = (p0.y + p1.y) / 2.0;
  *cx = mx + sign * perpx * h;
  *cy = my + sign * perpy * h;
  *r = R;
  *a0 = atan2(p0.y - *cy, p0.x - *cx);
  *span = theta;
  return 1;
}

static void emit_point(MBlock *b, double x, double y, COLORREF color)
{
  if (!is_fin(x) || !is_fin(y))
    return;
  KPrim *p = prim_append(b);
  if (!p)
    return;
  p->kind = KP_POINT;
  p->color = color;
  p->n = 1;
  p->p = (MPt *)malloc(sizeof(MPt));
  if (!p->p) { b->n_prims--; return; }
  p->p[0].x = x;
  p->p[0].y = y;
}

static void emit_spline(MBlock *b, Dwg_Entity_SPLINE *spl, COLORREF color,
                        int pen)
{
  if (!spl || !spl->ctrl_pts || spl->num_ctrl_pts < 2)
    return;
  int n = (int)spl->num_ctrl_pts;
  int deg = spl->degree;
  if (deg < 1 || deg > 6)
    deg = 3;
  unsigned long long m = (unsigned long long)n + (unsigned long long)deg + 1ULL;
  double *knots = spl->knots;
  unsigned long long num_knots = spl->num_knots;
  if (!knots || num_knots != m) {
    /* build uniform clamped knots */
    knots = (double *)malloc((size_t)m * sizeof(double));
    if (!knots)
      return;
    for (unsigned long long i = 0; i < m; i++) {
      if (i <= (unsigned long long)deg)
        knots[i] = 0.0;
      else if (i >= (unsigned long long)n)
        knots[i] = 1.0;
      else
        knots[i] = (double)(i - deg) / (double)(n - deg);
    }
    num_knots = m;
  }
  double u0 = knots[deg];
  double u1 = knots[(size_t)n]; /* m-1-deg == n */
  if (u1 <= u0)
    u1 = u0 + 1.0;
  int steps = n * 8;
  if (steps < 24)
    steps = 24;
  if (steps > 2000)
    steps = 2000;
  MPt *pts = (MPt *)malloc(((size_t)steps + 1) * sizeof(MPt));
  if (!pts) {
    if (num_knots != spl->num_knots)
      free(knots);
    return;
  }
  int np = 0;
  double d[32][2]; /* degree raised max 6 */
  int dd[32];
  for (int i0 = 0; i0 <= steps; i0++) {
    double u = u0 + (u1 - u0) * (double)i0 / (double)steps;
    /* find knot span k: U[k] <= u < U[k+1] */
    int k = deg;
    for (int j = deg; j < (int)(num_knots - 1); j++) {
      if (u >= knots[j] && u < knots[j + 1]) {
        k = j;
        break;
      }
    }
    if (u >= knots[(size_t)(num_knots - 1)]) {
      /* at the very end of the clamped knot vector: use the last valid
         span, otherwise de Boor knot indexing runs past the array */
      k = n - 1;
    }
    /* valid spans are k in [deg, n-1] */
    if (k > n - 1)
      k = n - 1;
    if (k < deg)
      k = deg;
    /* de Boor with a working vector of exactly deg+1 entries,
       mapped to control points k-deg .. k */
    int w = deg;                     /* last slot of the working vector */
    for (int j = 0; j <= w; j++) {
      int abs = k - deg + j;
      if (abs >= 0 && abs < n) {
        d[j][0] = spl->ctrl_pts[abs].x;
        d[j][1] = spl->ctrl_pts[abs].y;
        dd[j] = 1;
      } else {
        dd[j] = 0;
      }
    }
    for (int r = 1; r <= deg; r++) {
      for (int i = k - deg + r; i <= k; i++) {
        int idx = i - (k - deg);     /* in [r, deg] */
        if (idx - 1 < 0 || idx > w)
          continue;
        double denom = knots[(size_t)(i + deg - r + 1)] - knots[(size_t)i];
        double alpha = (denom != 0.0)
            ? ((u - knots[(size_t)i]) / denom)
            : 0.0;
        d[idx][0] = (1.0 - alpha) * d[idx - 1][0] + alpha * d[idx][0];
        d[idx][1] = (1.0 - alpha) * d[idx - 1][1] + alpha * d[idx][1];
        dd[idx] = 1;
      }
    }
    if (dd[w]) {
      pts[np].x = d[w][0];
      pts[np].y = d[w][1];
      np++;
    }
  }
  if (num_knots != spl->num_knots)
    free(knots);
  if (np >= 2) {
    int closed = spl->closed_b || spl->periodic ||
                 (spl->splineflags & SPLINE_SPLINEFLAGS_CLOSED);
    emit_polygon(b, pts, np, color, pen, 0);
    if (closed) {
      KPrim *last = &b->prims[b->n_prims - 1];
      /* already handled by close flag? polygon is open; append closing point */
      MPt p0 = pts[0];
      if (last->n > 0 && p0.x == last->p[last->n - 1].x && 0 == 0) {
        /* skip duplicate close */
      }
      (void)p0;
    }
  }
  free(pts);
}

/* polyline with bulges: points array + optional per-vertex bulges.
   If bulge != 0 between p[i] and p[i+1], an arc is emitted. */
static void emit_polyline_bulge(MBlock *b, const MPt *pts, int n,
                                const double *bulges, int closed,
                                COLORREF color, int pen)
{
  if (n < 2)
    return;
  for (int i = 0; i < n; i++) {
    if (!is_fin(pts[i].x) || !is_fin(pts[i].y))
      return;
  }
  int segs = closed ? n : n - 1;
  for (int i = 0; i < segs; i++) {
    int i0 = i;
    int i1 = closed ? (i + 1) % n : i + 1;
    double bx = bulges ? bulges[i0] : 0.0;
    double cx, cy, r, a0, span;
    if (bx != 0.0 &&
        bulge_to_arc(pts[i0], pts[i1], bx, &cx, &cy, &r, &a0, &span)) {
      emit_arc_signed(b, cx, cy, r, a0, span, color, pen);
    } else {
      emit_line(b, pts[i0].x, pts[i0].y, pts[i1].x, pts[i1].y, color, pen);
    }
  }
}

/* ------------------------------------------------------------------ */
/* entity emitters                                                     */

static void entity_line(MBlock *b, Dwg_Data *dwg, Dwg_Entity_LINE *e,
                        COLORREF color, int pen)
{
  (void)dwg;
  if (!e)
    return;
  emit_line(b, e->start.x, e->start.y, e->end.x, e->end.y, color, pen);
}

static void entity_circle(MBlock *b, Dwg_Entity_CIRCLE *e, COLORREF color,
                          int pen)
{
  if (!e)
    return;
  emit_arc_pts(b, e->center.x, e->center.y, e->radius, 0, 2 * M_PI, color,
               pen);
}

static void entity_arc(MBlock *b, Dwg_Entity_ARC *e, COLORREF color, int pen)
{
  if (!e)
    return;
  emit_arc_pts(b, e->center.x, e->center.y, e->radius, e->start_angle,
               e->end_angle, color, pen);
}

static void entity_ellipse(MBlock *b, Dwg_Entity_ELLIPSE *e, COLORREF color,
                           int pen)
{
  if (!e)
    return;
  double majx = e->sm_axis.x;
  double majy = e->sm_axis.y;
  double ratio = e->axis_ratio;
  if (ratio <= 0 || ratio > 1)
    ratio = 1.0;
  double a0 = e->start_angle;
  double a1 = e->end_angle;
  if (!is_fin(a0) || !is_fin(a1)) {
    a0 = 0;
    a1 = 2 * M_PI;
  }
  double span = a1 - a0;
  while (span < 0)
    span += 2 * M_PI;
  while (span > 2 * M_PI)
    span -= 2 * M_PI;
  if (span < 1e-9)
    span = 2 * M_PI;
  int n = (int)(span / (M_PI / 24.0)) + 2;
  if (n < 8)
    n = 8;
  if (n > 400)
    n = 400;
  /* minor axis = perpendicular of major * ratio */
  double mx = -majy * ratio;
  double my = majx * ratio;
  MPt *pts = (MPt *)malloc((size_t)n * sizeof(MPt));
  if (!pts)
    return;
  for (int i = 0; i < n; i++) {
    double t = a0 + span * (double)i / (double)(n - 1);
    double c = cos(t), s = sin(t);
    pts[i].x = e->center.x + majx * c + mx * s;
    pts[i].y = e->center.y + majy * c + my * s;
  }
  emit_polygon(b, pts, n, color, pen, 0);
  free(pts);
}

static void entity_lwpolyline(MBlock *b, Dwg_Data *dwg, Dwg_Entity_LWPOLYLINE *e,
                              COLORREF color, int pen)
{
  (void)dwg;
  if (!e || !e->points || e->num_points < 2)
    return;
  unsigned long np = e->num_points;
  MPt *pts = (MPt *)malloc((np > 0 ? (size_t)np : 1) * sizeof(MPt));
  if (!pts)
    return;
  for (unsigned long i = 0; i < np; i++) {
    pts[i].x = e->points[i].x;
    pts[i].y = e->points[i].y;
  }
  int closed = (e->flag & 1) || (e->flag & 0x200);
  /* copy bulges into a zero-padded local array sized num_points */
  double *bulges = NULL;
  if (e->bulges && e->num_bulges > 0) {
    bulges = (double *)calloc(np > 0 ? (size_t)np : 1, sizeof(double));
    if (!bulges) {
      free(pts);
      return;
    }
    unsigned long ncopy = e->num_bulges < np ? e->num_bulges : np;
    for (unsigned long i = 0; i < ncopy; i++)
      bulges[i] = e->bulges[i];
  }
  emit_polyline_bulge(b, pts, (int)np, bulges, closed, color, pen);
  free(bulges);
  free(pts);
}

static void entity_polyline(MBlock *b, Dwg_Data *dwg, Dwg_Object_Ref **vertex,
                            unsigned long num_owned, int closed,
                            COLORREF color, int pen)
{
  if (!vertex || num_owned == 0)
    return;
  int cap = (int)num_owned;
  if (cap > 100000)
    cap = 100000;
  MPt *pts = (MPt *)malloc((size_t)cap * sizeof(MPt));
  double *bulges = (double *)malloc((size_t)cap * sizeof(double));
  if (!pts || !bulges) {
    free(pts);
    free(bulges);
    return;
  }
  int n = 0;
  for (int i = 0; i < cap; i++) {
    Dwg_Object_Ref *vref = vertex[i];
    if (!vref)
      continue;
    Dwg_Object *vobj = dwg_ref_object(dwg, vref);
    if (!vobj || vobj->supertype != DWG_SUPERTYPE_ENTITY ||
        !vobj->tio.entity)
      continue;
    if (vobj->fixedtype == DWG_TYPE_VERTEX_2D) {
      Dwg_Entity_VERTEX_2D *v = vobj->tio.entity->tio.VERTEX_2D;
      if (!v)
        continue;
      pts[n].x = v->point.x;
      pts[n].y = v->point.y;
      bulges[n] = v->bulge;
    } else if (vobj->fixedtype == DWG_TYPE_VERTEX_3D) {
      Dwg_Entity_VERTEX_3D *v = vobj->tio.entity->tio.VERTEX_3D;
      if (!v)
        continue;
      pts[n].x = v->point.x;
      pts[n].y = v->point.y;
      bulges[n] = 0.0;
    } else {
      continue;
    }
    n++;
  }
  if (n >= 2)
    emit_polyline_bulge(b, pts, n, bulges, closed, color, pen);
  free(pts);
  free(bulges);
}

static void entity_text(MBlock *b, Dwg_Data *dwg, Dwg_Entity_TEXT *e,
                        COLORREF color)
{
  (void)dwg;
  if (!e)
    return;
  MPt pos = {e->ins_pt.x, e->ins_pt.y};
  double wf = e->width_factor;
  if (!is_fin(wf) || wf < 0.01 || wf > 100.0)
    wf = 1.0;
  emit_text_wrap(b, pos, e->height, e->rotation, e->text_value, color, 0.0, 0,
                 1.0, wf);
}

static void entity_mtext(MBlock *b, Dwg_Data *dwg, Dwg_Entity_MTEXT *e,
                         COLORREF color)
{
  if (!e)
    return;
  double rot = 0;
  if (is_fin(e->x_axis_dir.x) && is_fin(e->x_axis_dir.y))
    rot = atan2(e->x_axis_dir.y, e->x_axis_dir.x);
  MPt pos = {e->ins_pt.x, e->ins_pt.y};
  int attach = (e->attachment >= 1 && e->attachment <= 9) ? e->attachment : 1;
  double lsf = (e->linespace_factor > 0) ? e->linespace_factor : 1.0;
  /* MTEXT has no per-entity width factor; it inherits the text style's
     width factor (DXF 41 of the STYLE table entry). */
  double wf = 1.0;
  if (dwg && e->style) {
    Dwg_Object *so = dwg_ref_object(dwg, e->style);
    if (so && so->fixedtype == DWG_TYPE_STYLE && so->tio.object &&
        so->tio.object->tio.STYLE) {
      double sw = so->tio.object->tio.STYLE->width_factor;
      if (is_fin(sw) && sw > 0.01 && sw < 100.0)
        wf = sw;
    }
  }
  emit_text_wrap(b, pos, e->text_height, rot, e->text, color, e->rect_width,
                 attach, lsf, wf);
}

static void entity_leader(MBlock *b, Dwg_Entity_LEADER *e, COLORREF color,
                          int pen)
{
  if (!e || !e->points || e->num_points < 2)
    return;
  unsigned long np = e->num_points;
  if (np < 2 || np > 100000)
    return;
  MPt *pts = (MPt *)malloc((size_t)np * sizeof(MPt));
  if (!pts)
    return;
  for (unsigned long i = 0; i < np; i++) {
    pts[i].x = e->points[i].x;
    pts[i].y = e->points[i].y;
  }
  emit_polyline_bulge(b, pts, (int)np, NULL, 0, color, pen);
  free(pts);
}

static void handle_insert(MBlock *b, const Dwg_Entity_INSERT *ins,
                          Dwg_Data *dwg, DwgModel *m);

static void entity_dimension(MBlock *b, Dwg_Data *dwg, DwgModel *m,
                             Dwg_DIMENSION_common *d, COLORREF color)
{
  if (!d)
    return;
  /* Размеры хранят всю графику (линии, стрелки, текст) в связанном
     анонимном блоке — разворачиваем его как вставку в начале координат. */
  if (d->block) {
    Dwg_Entity_INSERT tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.block_header = d->block;
    tmp.scale.x = tmp.scale.y = tmp.scale.z = 1.0;
    handle_insert(b, &tmp, dwg, m);
    return;
  }
  /* Запасной вариант (нет блока): линия определений + текст. */
  MPt p1 = { d->def_pt.x, d->def_pt.y };
  MPt p2 = { d->text_midpt.x, d->text_midpt.y };
  emit_line(b, p1.x, p1.y, p2.x, p2.y, color, DPS_SOLID);
  if (d->user_text) {
    double len = hypot(p2.x - p1.x, p2.y - p1.y);
    double h = len > 0 ? len / 50.0 : 1e-3;
    emit_text(b, p2, h, d->text_rotation, d->user_text, color);
  }
}

/* Мультивыноска (MULTILEADER): линии выносок + содержимое (текст или блок). */
static void entity_multileader(MBlock *b, Dwg_Data *dwg, DwgModel *m,
                               Dwg_Entity_MULTILEADER *ml, COLORREF color,
                               int pen)
{
  if (!ml)
    return;
  Dwg_MLEADER_AnnotContext *ctx = &ml->ctx;
  /* линии выносок */
  unsigned long nl = ctx->num_leaders;
  if (ctx->leaders && nl) {
    if (nl > 1000)
      nl = 1000;
    for (unsigned long i = 0; i < nl; i++) {
      Dwg_LEADER_Node *nd = &ctx->leaders[i];
      unsigned long nlines = nd->num_lines;
      if (!nd->lines || !nlines)
        continue;
      if (nlines > 64)
        nlines = 64;
      for (unsigned long j = 0; j < nlines; j++) {
        Dwg_LEADER_Line *ln = &nd->lines[j];
        unsigned long np = ln->num_points;
        if (!ln->points || np < 2)
          continue;
        if (np > 1000)
          np = 1000;
        MPt *pts = (MPt *)malloc((size_t)np * sizeof(MPt));
        if (!pts)
          continue;
        for (unsigned long k = 0; k < np; k++) {
          pts[k].x = ln->points[k].x;
          pts[k].y = ln->points[k].y;
        }
        emit_polygon(b, pts, (int)np, color, pen, 0);
        free(pts);
      }
    }
  }
  /* содержимое: текст или блок */
  if (ctx->has_content_txt) {
    Dwg_MLEADER_Content_MText *t = &ctx->content.txt;
    double h = (t->height > 0) ? t->height : ctx->text_height;
    MPt pos = { t->location.x, t->location.y };
    emit_text(b, pos, h, t->rotation, t->default_text,
              cmc_color(&t->color, color));
  } else if (ctx->has_content_blk) {
    Dwg_MLEADER_Content_Block *blk = &ctx->content.blk;
    Dwg_Entity_INSERT tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.block_header = blk->block_table;
    tmp.ins_pt.x = blk->location.x;
    tmp.ins_pt.y = blk->location.y;
    tmp.rotation = blk->rotation;
    tmp.scale.x = (blk->scale.x != 0) ? blk->scale.x : 1.0;
    tmp.scale.y = (blk->scale.y != 0) ? blk->scale.y : 1.0;
    tmp.scale.z = (blk->scale.z != 0) ? blk->scale.z : 1.0;
    handle_insert(b, &tmp, dwg, m);
  }
}

/* ------------------------------------------------------------------ */
/* entities: HATCH, 3DSOLID/REGION/BODY, IMAGE, ATTRIB                */

static void hatch_path_polyline(MBlock *b, Dwg_HATCH_Path *path,
                                COLORREF color, int pen)
{
  Dwg_HATCH_PolylinePath *pl = path->polyline_paths;
  unsigned long n = path->num_segs_or_paths;
  if (!pl || n == 0)
    return;
  if (n > 200000)
    n = 200000;
  MPt *pts = (MPt *)malloc((size_t)n * sizeof(MPt));
  double *bgs = (double *)malloc((size_t)n * sizeof(double));
  if (!pts || !bgs) {
    free(pts);
    free(bgs);
    return;
  }
  for (unsigned long i = 0; i < n; i++) {
    pts[i].x = pl[i].point.x;
    pts[i].y = pl[i].point.y;
    bgs[i] = path->bulges_present ? pl[i].bulge : 0.0;
  }
  int closed = (path->flag & 0x20) == 0;
  emit_polyline_bulge(b, pts, (int)n, bgs, closed, color, pen);
  free(bgs);
  free(pts);
}

/* ---- дуги HATCH ----
   Углы дуг HATCH в DWG заданы в OCS-параметризации, которая может быть
   зеркальной по оси X. «Прямое» использование углов давало почти полную
   окружность (гигантские «круги» при заливке). Зеркальность sgn=+1/-1
   выбираем по совпадению начала дуги с концом предыдущего сегмента, а при
   отсутствии опоры — по флагу is_ccw. */

static MPt hatch_arc_pt(double cx, double cy, double r, double sgn, double a)
{
  MPt p;
  p.x = cx + r * cos(sgn * a);
  p.y = cy + r * sin(sgn * a);
  return p;
}

static MPt hatch_ell_pt(double cx, double cy, double ex, double ey, double ratio,
                        double sgn, double t)
{
  MPt p;
  double c = cos(sgn * t), s = sin(sgn * t);
  p.x = cx + ex * c - ey * ratio * s;
  p.y = cy + ey * c + ex * ratio * s;
  return p;
}

/* Выбор зеркальности: по совпадению с опорной точкой ref (если есть),
   иначе по направлению is_ccw. */
static double hatch_pick_sign(MPt p1, MPt p2, MPt ref, int have_ref, int is_ccw)
{
  if (!have_ref)
    return is_ccw ? 1.0 : -1.0;
  double d1 = (p1.x - ref.x) * (p1.x - ref.x) + (p1.y - ref.y) * (p1.y - ref.y);
  double d2 = (p2.x - ref.x) * (p2.x - ref.x) + (p2.y - ref.y) * (p2.y - ref.y);
  return (d2 < d1) ? -1.0 : 1.0;
}

static int hatch_arc_add(double cx, double cy, double r, double a0, double a1,
                         double sgn, int skip_first, MPt *out, int cap)
{
  int n = 0;
  if (!is_fin(cx) || !is_fin(cy) || !is_fin(r) || r <= 0)
    return 0;
  if (!is_fin(a0) || !is_fin(a1))
    return 0;
  double sweep = a1 - a0;
  while (sweep < 0)
    sweep += 2 * M_PI;
  while (sweep >= 2 * M_PI)
    sweep -= 2 * M_PI;
  if (sweep < 1e-12)
    sweep = 2 * M_PI; /* совпадающие углы — полная окружность */
  int steps = (int)(sweep / (M_PI / 30.0)) + 1;
  if (steps < 2)
    steps = 2;
  if (steps > 240)
    steps = 240;
  int i0 = (skip_first && steps > 1) ? 1 : 0;
  for (int i = i0; i <= steps && n < cap; i++) {
    double a = a0 + sweep * (double)i / (double)steps;
    out[n] = hatch_arc_pt(cx, cy, r, sgn, a);
    n++;
  }
  return n;
}

static int hatch_ell_add(double cx, double cy, double ex, double ey, double ratio,
                         double a0, double a1, double sgn, int skip_first,
                         MPt *out, int cap)
{
  int n = 0;
  if (!is_fin(cx) || !is_fin(cy) || !is_fin(ex) || !is_fin(ey))
    return 0;
  /* Degenerate elliptical edge: some files store the major-axis endpoint as
     (0,0). Without this guard the edge becomes an ellipse tens of thousands
     of units across and the hatch fill covers half the drawing. */
  if (fabs(ex) < 1e-9 && fabs(ey) < 1e-9)
    return 0;
  if (!(ratio > 0))
    ratio = 1.0;
  double sweep = a1 - a0;
  while (sweep < 0)
    sweep += 2 * M_PI;
  while (sweep >= 2 * M_PI)
    sweep -= 2 * M_PI;
  if (sweep < 1e-12)
    sweep = 2 * M_PI;
  int steps = (int)(sweep / (M_PI / 30.0)) + 1;
  if (steps < 2)
    steps = 2;
  if (steps > 240)
    steps = 240;
  int i0 = (skip_first && steps > 1) ? 1 : 0;
  for (int i = i0; i <= steps && n < cap; i++) {
    double t = a0 + sweep * (double)i / (double)steps;
    out[n] = hatch_ell_pt(cx, cy, ex, ey, ratio, sgn, t);
    n++;
  }
  return n;
}

static void hatch_path_segs(MBlock *b, Dwg_HATCH_Path *path, COLORREF color,
                            int pen)
{
  Dwg_HATCH_PathSeg *segs = path->segs;
  unsigned long n = path->num_segs_or_paths;
  if (!segs || n == 0)
    return;
  if (n > 200000)
    n = 200000;
  MPt last = { 0, 0 };
  int have = 0;
  for (unsigned long i = 0; i < n; i++) {
    Dwg_HATCH_PathSeg *s = &segs[i];
    switch (s->curve_type) {
    case 1: /* line */
      emit_line(b, s->first_endpoint.x, s->first_endpoint.y,
                s->second_endpoint.x, s->second_endpoint.y, color, pen);
      last.x = s->second_endpoint.x;
      last.y = s->second_endpoint.y;
      have = 1;
      break;
    case 2: { /* circular arc */
      MPt p1 = hatch_arc_pt(s->center.x, s->center.y, s->radius, 1.0,
                            s->start_angle);
      MPt p2 = hatch_arc_pt(s->center.x, s->center.y, s->radius, -1.0,
                            s->start_angle);
      double sgn = hatch_pick_sign(p1, p2, last, have, s->is_ccw);
      MPt tmp[260];
      int m = hatch_arc_add(s->center.x, s->center.y, s->radius,
                            s->start_angle, s->end_angle, sgn, 0, tmp, 260);
      if (m >= 2)
        emit_polygon(b, tmp, m, color, pen, 0);
      if (m > 0) { last = tmp[m - 1]; have = 1; }
      break;
    }
    case 3: { /* elliptical arc */
      double cxx = s->center.x, cyy = s->center.y;
      /* DWG stores the major-axis endpoint relative to the centre (like
         ELLIPSE's sm_axis); subtracting the centre again produced a giant
         ellipse and a hatch fill covering half the drawing. */
      double ex = s->endpoint.x, ey = s->endpoint.y;
      MPt p1 = hatch_ell_pt(cxx, cyy, ex, ey, s->minor_major_ratio, 1.0,
                            s->start_angle);
      MPt p2 = hatch_ell_pt(cxx, cyy, ex, ey, s->minor_major_ratio, -1.0,
                            s->start_angle);
      double sgn = hatch_pick_sign(p1, p2, last, have, s->is_ccw);
      MPt tmp[260];
      int m = hatch_ell_add(cxx, cyy, ex, ey, s->minor_major_ratio,
                            s->start_angle, s->end_angle, sgn, 0, tmp, 260);
      if (m >= 2)
        emit_polygon(b, tmp, m, color, pen, 0);
      if (m > 0) { last = tmp[m - 1]; have = 1; }
      break;
    }
    case 4: /* spline via control points */
      if (s->control_points && s->num_control_points >= 2) {
        unsigned long m = s->num_control_points;
        if (m > 2000)
          m = 2000;
        MPt *pts = (MPt *)malloc((size_t)m * sizeof(MPt));
        if (pts) {
          for (unsigned long j = 0; j < m; j++) {
            pts[j].x = s->control_points[j].point.x;
            pts[j].y = s->control_points[j].point.y;
          }
          emit_polygon(b, pts, (int)m, color, pen, 0);
          free(pts);
        }
      }
      break;
    }
  }
}

/* Построить замкнутый контур петли штриховки (дуги/булджи упрощаются).
   Возвращает массив точек (free) и их число; при неудаче n=0. */
static MPt *hatch_loop_pts(Dwg_HATCH_Path *path, int *out_n)
{
  *out_n = 0;
  int cap = 4096;
  MPt *pt = (MPt *)malloc((size_t)cap * sizeof(MPt));
  if (!pt)
    return NULL;
  int n = 0;
  if (path->flag & 2) { /* полилиния с булджами */
    Dwg_HATCH_PolylinePath *pl = path->polyline_paths;
    unsigned long np = path->num_segs_or_paths;
    if (!pl || np < 2) {
      free(pt);
      return NULL;
    }
    for (unsigned long i = 0; i < np && n < cap; i++) {
      pt[n].x = pl[i].point.x;
      pt[n].y = pl[i].point.y;
      n++;
      double bg = path->bulges_present ? pl[i].bulge : 0.0;
      if (bg != 0.0 && n < cap - 2) {
        MPt a = { pl[i].point.x, pl[i].point.y };
        MPt c_ = { pl[(i + 1) % np].point.x, pl[(i + 1) % np].point.y };
        double cx, cy, r, t0, span;
        if (bulge_to_arc(a, c_, bg, &cx, &cy, &r, &t0, &span)) {
          double as = fabs(span);
          int steps = (int)(as / (M_PI / 30.0)) + 1;
          if (steps < 2)
            steps = 2;
          if (steps > 240)
            steps = 240;
          for (int k = 1; k <= steps && n < cap; k++) {
            double t = t0 + span * (double)k / (double)steps;
            pt[n].x = cx + r * cos(t);
            pt[n].y = cy + r * sin(t);
            n++;
          }
        }
      }
    }
  } else { /* сегменты: линии/дуги/эллипсы/сплайны */
    Dwg_HATCH_PathSeg *sg = path->segs;
    unsigned long ns = path->num_segs_or_paths;
    if (!sg || ns == 0) {
      free(pt);
      return NULL;
    }
    MPt last = { 0, 0 };
    int have = 0;
    for (unsigned long i = 0; i < ns && n < cap; i++) {
      Dwg_HATCH_PathSeg *s = &sg[i];
      if (s->curve_type == 1) { /* линия */
        if (n < cap) {
          pt[n].x = s->first_endpoint.x;
          pt[n].y = s->first_endpoint.y;
          n++;
        }
        last.x = s->second_endpoint.x;
        last.y = s->second_endpoint.y;
        have = 1;
      } else if (s->curve_type == 2) { /* дуга */
        MPt p1 = hatch_arc_pt(s->center.x, s->center.y, s->radius, 1.0,
                              s->start_angle);
        MPt p2 = hatch_arc_pt(s->center.x, s->center.y, s->radius, -1.0,
                              s->start_angle);
        double sgn = hatch_pick_sign(p1, p2, last, have, s->is_ccw);
        int m = hatch_arc_add(s->center.x, s->center.y, s->radius,
                              s->start_angle, s->end_angle, sgn, 0,
                              pt + n, cap - n);
        n += m;
        if (m > 0 && n > 0) { last = pt[n - 1]; have = 1; }
      } else if (s->curve_type == 3) { /* эллиптическая дуга */
        double cxx = s->center.x, cyy = s->center.y;
        double ex = s->endpoint.x, ey = s->endpoint.y;
        MPt p1 = hatch_ell_pt(cxx, cyy, ex, ey, s->minor_major_ratio, 1.0,
                              s->start_angle);
        MPt p2 = hatch_ell_pt(cxx, cyy, ex, ey, s->minor_major_ratio, -1.0,
                              s->start_angle);
        double sgn = hatch_pick_sign(p1, p2, last, have, s->is_ccw);
        int m = hatch_ell_add(cxx, cyy, ex, ey, s->minor_major_ratio,
                              s->start_angle, s->end_angle, sgn, 0,
                              pt + n, cap - n);
        n += m;
        if (m > 0 && n > 0) { last = pt[n - 1]; have = 1; }
      } else if (s->curve_type == 4 &&
                 s->control_points) { /* сплайн — по контрольным точкам */
        unsigned long m = s->num_control_points;
        if (m > 64)
          m = 64;
        for (unsigned long j = 0; j < m && n < cap; j++) {
          pt[n].x = s->control_points[j].point.x;
          pt[n].y = s->control_points[j].point.y;
          n++;
        }
        if (n > 0) { last = pt[n - 1]; have = 1; }
      }
    }
  }
  *out_n = n;
  return pt;
}

static void entity_hatch(MBlock *b, Dwg_Data *dwg, Dwg_Entity_HATCH *h,
                         COLORREF color, int pen)
{
  (void)dwg;
  if (!h || !h->paths || h->num_paths == 0)
    return;
  unsigned long np = h->num_paths;
  if (np > 10000)
    np = 10000;

  /* 1) заливка: сплошная — как есть; узорная — штриховым брашем */
  {
    MPt *pts = NULL;
    int n = 0;
    for (unsigned long i = 0; i < np && !pts; i++) {
      int cnt = 0;
      MPt *pp = hatch_loop_pts(&h->paths[i], &cnt);
      if (pp && cnt >= 3) {
        pts = pp;
        n = cnt;
      } else if (pp) {
        free(pp);
      }
    }
    if (pts && n >= 3) {
      int style = 1; /* сплошная заливка */
      if (!h->is_solid_fill) {
        double ang = (h->deflines && h->num_deflines) ? h->deflines[0].angle
                                                      : 45.0;
        double a = fmod(fabs(ang) * 180.0 / M_PI, 180.0);
        if (a < 22.5 || a >= 157.5)
          style = 4; /* горизонтальный узор */
        else if (a < 67.5)
          style = 2; /* 45° */
        else if (a < 112.5)
          style = 5; /* вертикальный */
        else
          style = 3; /* 135° */
        if (h->double_flag)
          style = 6; /* перекрестный */
      }
      emit_polygon(b, pts, n, color, DPS_SOLID, style);
      free(pts);
    }
  }

  /* 2) контуры петель */
  for (unsigned long i = 0; i < np; i++) {
    Dwg_HATCH_Path *path = &h->paths[i];
    if (path->flag & 2)
      hatch_path_polyline(b, path, color, pen);
    else
      hatch_path_segs(b, path, color, pen);
  }
}

static void host_3dsolid_wire(MBlock *b, Dwg_3DSOLID_wire *w, COLORREF color,
                              int pen)
{
  unsigned long n = w->num_points;
  if (!w->points || n < 2)
    return;
  if (n > 100000)
    n = 100000;
  MPt *pts = (MPt *)malloc((size_t)n * sizeof(MPt));
  if (!pts)
    return;
  for (unsigned long i = 0; i < n; i++) {
    pts[i].x = w->points[i].x;
    pts[i].y = w->points[i].y;
  }
  emit_polygon(b, pts, (int)n, color, pen, 0);
  free(pts);
}

static void entity_3dsolid(MBlock *b, Dwg_Entity__3DSOLID *s, COLORREF color,
                           int pen)
{
  if (!s)
    return;
  unsigned long nw = s->num_wires;
  if (s->wires && nw) {
    if (nw > 20000)
      nw = 20000;
    for (unsigned long i = 0; i < nw; i++)
      host_3dsolid_wire(b, &s->wires[i], color, pen);
  }
  unsigned long ns = s->num_silhouettes;
  if (s->silhouettes && ns) {
    if (ns > 2000)
      ns = 2000;
    for (unsigned long i = 0; i < ns; i++) {
      Dwg_3DSOLID_silhouette *sh = &s->silhouettes[i];
      unsigned long nw2 = sh->num_wires;
      if (!sh->wires || !nw2)
        continue;
      if (nw2 > 20000)
        nw2 = 20000;
      for (unsigned long j = 0; j < nw2; j++)
        host_3dsolid_wire(b, &sh->wires[j], color, pen);
    }
  }
}

static void entity_image(MBlock *b, Dwg_Entity_IMAGE *im, COLORREF color,
                         int pen)
{
  if (!im)
    return;
  double x0 = im->pt0.x, y0 = im->pt0.y;
  double ux = im->uvec.x, uy = im->uvec.y;
  double vx = im->vvec.x, vy = im->vvec.y;
  if (!is_fin(x0 + y0 + ux + uy + vx + vy))
    return;
  emit_line(b, x0, y0, x0 + ux, y0 + uy, color, pen);
  emit_line(b, x0 + ux, y0 + uy, x0 + ux + vx, y0 + uy + vy, color, pen);
  emit_line(b, x0 + ux + vx, y0 + uy + vy, x0 + vx, y0 + vy, color, pen);
  emit_line(b, x0 + vx, y0 + vy, x0, y0, color, pen);
}

/* ------------------------------------------------------------------ */
/* block building                                                      */

typedef struct {
  DwgModel *m;
  Dwg_Data *dwg;
  int blk;
  int depth;
  unsigned long prim_count;  /* total primitives emitted */
} BuildCtx;

static void handle_insert(MBlock *b, const Dwg_Entity_INSERT *ins,
                          Dwg_Data *dwg, DwgModel *m)
{
  if (!ins || !ins->block_header)
    return;
  Dwg_Object *tobj = dwg_ref_object(dwg, ins->block_header);
  int target = -1;
  if (tobj) {
    for (int i = 0; i < m->n_blocks; i++) {
      if (m->blocks[i].key == (const void *)tobj) {
        target = i;
        break;
      }
    }
  }
  MInsert *r = insert_append(b);
  if (!r)
    return;
  r->pos.x = ins->ins_pt.x;
  r->pos.y = ins->ins_pt.y;
  r->scale[0] = fabs(ins->scale.x) < 1e-12 ? 1.0 : ins->scale.x;
  r->scale[1] = fabs(ins->scale.y) < 1e-12 ? 1.0 : ins->scale.y;
  r->rot = ins->rotation;
  r->target = target;
  /* guard insane values */
  if (!is_fin(r->pos.x) || !is_fin(r->pos.y) || !is_fin(r->rot))
    r->target = -1;
  if (!is_fin(r->scale[0]) || !is_fin(r->scale[1]))
    r->target = -1;
}

/* emit everything owned by this block header (or entity) into m->blocks[blk] */
static void build_canvas(BuildCtx *ctx, Dwg_Object *base, int is_block)
{
  DwgModel *m = ctx->m;
  MBlock *b = &m->blocks[ctx->blk];
  Dwg_Object *obj = NULL;
  if (is_block) {
    obj = get_first_owned_entity(base);
  }
  int guard = 0;
  while (obj && guard++ < 2000000) {
    if (obj->supertype == DWG_SUPERTYPE_ENTITY) {
      Dwg_Object_Entity *ent = obj->tio.entity;
      if (layer_is_off(ctx->dwg, ent->layer))
        goto next_owned;
      COLORREF color = ent_color(ctx->dwg, ent);
      int pen = ent_pen_style(ctx->dwg, ent);
      int fixed = obj->fixedtype;
      switch (fixed) {
      case DWG_TYPE_LINE:
        entity_line(b, ctx->dwg, ent->tio.LINE, color, pen);
        break;
      case DWG_TYPE_CIRCLE:
        entity_circle(b, ent->tio.CIRCLE, color, pen);
        break;
      case DWG_TYPE_ARC:
        entity_arc(b, ent->tio.ARC, color, pen);
        break;
      case DWG_TYPE_ELLIPSE:
        entity_ellipse(b, ent->tio.ELLIPSE, color, pen);
        break;
      case DWG_TYPE_LWPOLYLINE:
        entity_lwpolyline(b, ctx->dwg, ent->tio.LWPOLYLINE, color, pen);
        break;
      case DWG_TYPE_POLYLINE_2D:
        if (ent->tio.POLYLINE_2D)
          entity_polyline(b, ctx->dwg, ent->tio.POLYLINE_2D->vertex,
                          ent->tio.POLYLINE_2D->num_owned,
                          (ent->tio.POLYLINE_2D->flag & 1) != 0, color, pen);
        break;
      case DWG_TYPE_POLYLINE_3D:
        if (ent->tio.POLYLINE_3D)
          entity_polyline(
              b, ctx->dwg,
              (Dwg_Object_Ref **)(void *)ent->tio.POLYLINE_3D->vertex,
              ent->tio.POLYLINE_3D->num_owned,
              (ent->tio.POLYLINE_3D->flag & 1) != 0, color, pen);
        break;
      case DWG_TYPE_TEXT:
        entity_text(b, ctx->dwg, ent->tio.TEXT, color);
        break;
      case DWG_TYPE_MTEXT:
        entity_mtext(b, ctx->dwg, ent->tio.MTEXT, color);
        break;
      case DWG_TYPE_SPLINE:
        emit_spline(b, ent->tio.SPLINE, color, pen);
        break;
      case DWG_TYPE_POINT:
        emit_point(b, ent->tio.POINT->x, ent->tio.POINT->y, color);
        break;
      case DWG_TYPE_LEADER:
        entity_leader(b, ent->tio.LEADER, color, pen);
        break;
      case DWG_TYPE_SOLID:
      case DWG_TYPE_TRACE: {
        Dwg_Entity_SOLID *s =
            (Dwg_Entity_SOLID *)(fixed == DWG_TYPE_SOLID ? (void *)ent->tio.SOLID
                                                         : (void *)ent->tio.TRACE);
        if (s) {
          MPt pts[4];
          pts[0].x = s->corner1.x; pts[0].y = s->corner1.y;
          pts[1].x = s->corner2.x; pts[1].y = s->corner2.y;
          pts[2].x = s->corner3.x; pts[2].y = s->corner3.y;
          pts[3].x = s->corner4.x; pts[3].y = s->corner4.y;
          emit_polygon(b, pts, 4, color, pen, 1);
        }
        break;
      }
      case DWG_TYPE__3DFACE: {
        Dwg_Entity__3DFACE *f = ent->tio._3DFACE;
        if (f) {
          MPt pts[4];
          pts[0].x = f->corner1.x; pts[0].y = f->corner1.y;
          pts[1].x = f->corner2.x; pts[1].y = f->corner2.y;
          pts[2].x = f->corner3.x; pts[2].y = f->corner3.y;
          pts[3].x = f->corner4.x; pts[3].y = f->corner4.y;
          emit_polygon(b, pts, 4, color, pen, 1);
        }
        break;
      }
      case DWG_TYPE_INSERT:
        handle_insert(b, ent->tio.INSERT, ctx->dwg, m);
        break;
      case DWG_TYPE_MINSERT: {
        Dwg_Entity_MINSERT *mi = ent->tio.MINSERT;
        if (mi) {
          int rows = mi->num_rows ? mi->num_rows : 1;
          int cols = mi->num_cols ? mi->num_cols : 1;
          if (rows > 100)
            rows = 100;
          if (cols > 100)
            cols = 100;
          for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols; c++) {
              Dwg_Entity_INSERT tmp;
              memset(&tmp, 0, sizeof(tmp));
              tmp.ins_pt.x = mi->ins_pt.x + c * mi->col_spacing;
              tmp.ins_pt.y = mi->ins_pt.y + r * mi->row_spacing;
              tmp.scale = mi->scale;
              tmp.rotation = mi->rotation;
              tmp.block_header = mi->block_header;
              handle_insert(b, &tmp, ctx->dwg, m);
            }
          }
        }
        break;
      }
      case DWG_TYPE_DIMENSION_LINEAR:
      case DWG_TYPE_DIMENSION_ALIGNED:
      case DWG_TYPE_DIMENSION_ANG2LN:
      case DWG_TYPE_DIMENSION_ANG3PT:
      case DWG_TYPE_DIMENSION_DIAMETER:
      case DWG_TYPE_DIMENSION_RADIUS:
      case DWG_TYPE_DIMENSION_ORDINATE:
        if (ent->tio.DIMENSION_common)
          entity_dimension(b, ctx->dwg, ctx->m, ent->tio.DIMENSION_common,
                           color);
        break;
      case DWG_TYPE_MULTILEADER:
        entity_multileader(b, ctx->dwg, ctx->m, ent->tio.MULTILEADER, color,
                           pen);
        break;
      case DWG_TYPE_ATTRIB: {
        Dwg_Entity_ATTRIB *at = ent->tio.ATTRIB;
        if (at) {
          MPt pos = { at->ins_pt.x, at->ins_pt.y };
          double wf = at->width_factor;
          if (!is_fin(wf) || wf < 0.01 || wf > 100.0)
            wf = 1.0;
          emit_text_wrap(b, pos, at->height, at->rotation, at->text_value,
                         color, 0.0, 0, 1.0, wf);
        }
        break;
      }
      case DWG_TYPE_HATCH:
        entity_hatch(b, ctx->dwg, ent->tio.HATCH, color, pen);
        break;
      case DWG_TYPE__3DSOLID:
      case DWG_TYPE_REGION:
      case DWG_TYPE_BODY:
        entity_3dsolid(b, ent->tio._3DSOLID, color, pen);
        break;
      case DWG_TYPE_IMAGE:
        entity_image(b, ent->tio.IMAGE, color, pen);
        break;
      case DWG_TYPE_VIEWPORT:
      case DWG_TYPE_ATTDEF:
      case DWG_TYPE_SHAPE:
      case DWG_TYPE_WIPEOUT:
      case DWG_TYPE_MLINE:
        /* not rendered in v1 */
        break;
      default:
        break;
      }
    }
    next_owned:;
    Dwg_Object *next = is_block ? get_next_owned_entity(base, obj) : NULL;
    if (next == obj)
      break;
    obj = next;
  }
}

/* ------------------------------------------------------------------ */
/* extents                                                             */

#define EXT_LIMIT 1e9

static void ext_include(XForm *xf, double x, double y, DwgModel *m)
{
  if (!is_fin(x) || !is_fin(y))
    return;
  /* bogus coordinates far outside any real drawing (seen in the wild:
     2e304 from a broken entity) would collapse the fit-to-window scale */
  if (fabs(x) > EXT_LIMIT || fabs(y) > EXT_LIMIT)
    return;
  double dx, dy;
  xf_apply(xf, x, y, &dx, &dy);
  if (!is_fin(dx) || !is_fin(dy) || fabs(dx) > EXT_LIMIT ||
      fabs(dy) > EXT_LIMIT)
    return;
  if (dx < m->xmin)
    m->xmin = dx;
  if (dx > m->xmax)
    m->xmax = dx;
  if (dy < m->ymin)
    m->ymin = dy;
  if (dy > m->ymax)
    m->ymax = dy;
}

static void block_extents(DwgModel *m, int bi, XForm *xf, int depth)
{
  if (bi < 0 || bi >= m->n_blocks || depth > 50)
    return;
  MBlock *b = &m->blocks[bi];
  for (int i = 0; i < b->n_prims; i++) {
    KPrim *p = &b->prims[i];
    if (p->kind == KP_TEXT) {
      ext_include(xf, p->pos.x, p->pos.y, m);
      ext_include(xf, p->pos.x + p->height, p->pos.y, m);
      ext_include(xf, p->pos.x, p->pos.y + p->height, m);
    } else {
      for (int j = 0; j < p->n; j++)
        ext_include(xf, p->p[j].x, p->p[j].y, m);
    }
  }
  for (int i = 0; i < b->n_inserts; i++) {
    MInsert *ir = &b->inserts[i];
    if (ir->target < 0)
      continue;
    XForm t;
    xf_identity(&t);
    xf_scale(&t, ir->scale[0], ir->scale[1]);
    xf_rotate(&t, ir->rot);
    xf_translate(&t, ir->pos.x, ir->pos.y);
    xf_mul(&t, xf); /* t = xf ∘ (T∘R∘S) */
    block_extents(m, ir->target, &t, depth + 1);
  }
}

/* ------------------------------------------------------------------ */
/* load                                                                */

static long long block_content(const DwgModel *mm, int i)
{
  if (i < 0 || i >= mm->n_blocks)
    return 0;
  return (long long)mm->blocks[i].n_prims +
         (long long)mm->blocks[i].n_inserts;
}

static void pick_render_block(DwgModel *m, int ms_idx, int ps_idx)
{
  int pick = ms_idx >= 0 ? ms_idx : ps_idx;
  if (pick < 0 && m->n_blocks > 0)
    pick = 0;
  if (pick >= 0 && block_content(m, pick) == 0) {
    if (ps_idx >= 0 && block_content(m, ps_idx) > 0)
      pick = ps_idx;
    else {
      /* choose the block with the most content */
      int bestb = pick;
      long long best = block_content(m, bestb);
      for (int i = 0; i < m->n_blocks; i++) {
        long long c = block_content(m, i);
        if (c > best) {
          best = c;
          bestb = i;
        }
      }
      pick = bestb;
    }
  }
  m->render_block = pick;
}

/* Prefix a path with \\?\ so Windows APIs accept paths longer than MAX_PATH
   (the paths inside project archives often exceed 260 characters). */
static void path_long(const wchar_t *in, wchar_t *out, int cch)
{
  if (!in || !out || cch < 8)
    return;
  if (wcsncmp(in, L"\\\\?\\", 4) == 0) {
    wcsncpy(out, in, (size_t)cch - 1);
    out[cch - 1] = 0;
    return;
  }
  if (in[0] == L'\\' && in[1] == L'\\')
    _snwprintf(out, (size_t)cch, L"\\\\?\\UNC\\%ls", in + 2);
  else if (wcslen(in) + 5 < (size_t)cch)
    _snwprintf(out, (size_t)cch, L"\\\\?\\%ls", in);
  else {
    wcsncpy(out, in, (size_t)cch - 1);
    out[cch - 1] = 0;
  }
}

static int read_dwg(const wchar_t *path, Dwg_Data *dwg)
{
  int err = DWG_ERR_CRITICAL;
  char ansi[4096];
  memset(dwg, 0, sizeof(*dwg));
  int n = WideCharToMultiByte(CP_ACP, 0, path, -1, ansi, sizeof(ansi),
                              NULL, NULL);
  if (n > 0) {
    err = dwg_read_file(ansi, dwg);
    if (err < DWG_ERR_CRITICAL)
      return err;
  }
  /* Retry with the extended-length prefix (paths longer than MAX_PATH). */
  wchar_t wlong[2048];
  path_long(path, wlong, 2048);
  if (wcscmp(wlong, path) != 0) {
    char ansi2[4096];
    if (WideCharToMultiByte(CP_ACP, 0, wlong, -1, ansi2, sizeof(ansi2), NULL,
                            NULL) > 0) {
      memset(dwg, 0, sizeof(*dwg));
      err = dwg_read_file(ansi2, dwg);
      if (err < DWG_ERR_CRITICAL)
        return err;
    }
  }
  /* fallback: copy to a temporary ASCII path */
  wchar_t tmpdir[MAX_PATH];
  wchar_t tmpfile[MAX_PATH];
  if (!GetTempPathW(MAX_PATH, tmpdir))
    return err;
  _snwprintf(tmpfile, MAX_PATH, L"%sdwgviewer_%lu_%lu.dwg", tmpdir,
             (unsigned long)GetCurrentProcessId(),
             (unsigned long)GetTickCount());
  FILE *src = _wfopen(wlong, L"rb");
  if (!src)
    return err;
  FILE *dst = _wfopen(tmpfile, L"wb");
  if (!dst) { fclose(src); return err; }
  char buf[65536];
  size_t rd;
  while ((rd = fread(buf, 1, sizeof(buf), src)) > 0)
    fwrite(buf, 1, rd, dst);
  fclose(src);
  fclose(dst);
  char ascii[MAX_PATH];
  WideCharToMultiByte(CP_ACP, 0, tmpfile, -1, ascii, MAX_PATH, NULL, NULL);
  memset(dwg, 0, sizeof(*dwg));
  err = dwg_read_file(ascii, dwg);
  _wremove(tmpfile);
  return err;
}

DwgModel *model_load(const wchar_t *path, wchar_t *errbuf, int errlen)
{
  if (errbuf && errlen > 0)
    errbuf[0] = 0;
  DwgModel *m = (DwgModel *)calloc(1, sizeof(DwgModel));
  if (!m)
    return NULL;
  m->render_block = -1;

  ULONGLONG t_start = perf_mark("model_load START");

  Dwg_Data *dwg = &m->dwg;
  ULONGLONG t_read = perf_mark("dwg_read_file");
  int err = read_dwg(path, dwg);
  perf_delta("dwg_read_file", t_read);
  
  if (err >= DWG_ERR_CRITICAL) {
    /* still build an empty model with a message */
    if (errbuf) {
      const wchar_t *lerr = dwg_lib_error();
      if (lerr) {
        _snwprintf(errbuf, errlen, L"%ls", lerr);
      } else {
        _snwprintf(errbuf, errlen,
                   L"Не удалось прочитать DWG файл (код ошибки %d).\n"
                   L"Файл может быть повреждён, зашифрован или имеет неподдерживаемую версию.",
                   err);
      }
    }
    model_free(m);
    return NULL;
  }
  snprintf(m->version, sizeof(m->version), "%s",
           dwg_version_type(dwg->header.version));
  m->obj_count = dwg->num_objects;
  fprintf(stderr, "[MODEL] DWG v%s, objects=%u\n", m->version, dwg->num_objects);

  /* ---- build one canvas per block header ---- */
  ULONGLONG t_pass1 = perf_mark("PASS1: count blocks");
  int nblocks = 0;
  for (unsigned int i = 0; i < dwg->num_objects; i++) {
    Dwg_Object *obj = &dwg->object[i];
    if (obj->supertype == DWG_SUPERTYPE_OBJECT &&
        obj->fixedtype == DWG_TYPE_BLOCK_HEADER)
      nblocks++;
  }
  perf_delta("PASS1: count blocks", t_pass1);
  if (nblocks == 0) {
    if (errbuf && errlen > 0)
      _snwprintf(errbuf, errlen,
                 L"В файле не найдено ни одного блока (возможно, "
                 L"неподдерживаемая/повреждённая версия DWG)");
    model_free(m);
    return NULL;
  }
  m->n_blocks = nblocks;
  m->blocks = (MBlock *)calloc((size_t)nblocks, sizeof(MBlock));
  if (!m->blocks) {
    if (errbuf && errlen > 0)
      _snwprintf(errbuf, errlen, L"Недостаточно памяти");
    model_free(m);
    return NULL;
  }
  fprintf(stderr, "[MODEL] Blocks: %d\n", nblocks);
  
  /* Проход 2: сначала назначаем ключи ВСЕМ блокам, чтобы INSERT мог ссылаться
     на блок, определённый позже (иначе «вперёд»-ссылки не разрешаются и
     содержимое блоков не выводится). */
  ULONGLONG t_pass2 = perf_mark("PASS2: assign keys");
  int bi = 0;
  for (unsigned int i = 0; i < dwg->num_objects; i++) {
    Dwg_Object *obj = &dwg->object[i];
    if (obj->supertype != DWG_SUPERTYPE_OBJECT ||
        obj->fixedtype != DWG_TYPE_BLOCK_HEADER)
      continue;
    m->blocks[bi].id = bi;
    m->blocks[bi].key = (const void *)obj;
    bi++;
  }
  perf_delta("PASS2: assign keys", t_pass2);
  
  /* Проход 3: строим содержимое блоков (теперь все ключи уже проставлены). */
  ULONGLONG t_pass3 = perf_mark("PASS3: build_canvas");
  BuildCtx ctx = { m, dwg, 0, 0, 0 };
  bi = 0;
  for (unsigned int i = 0; i < dwg->num_objects; i++) {
    Dwg_Object *obj = &dwg->object[i];
    if (obj->supertype != DWG_SUPERTYPE_OBJECT ||
        obj->fixedtype != DWG_TYPE_BLOCK_HEADER)
      continue;
    ctx.blk = bi;
    build_canvas(&ctx, obj, 1);
    bi++;
  }
  perf_delta("PASS3: build_canvas", t_pass3);

  /* Collect stats */
  unsigned long total_prims = 0;
  for (int i = 0; i < m->n_blocks; i++)
    total_prims += m->blocks[i].prim_emitted;
  perf_stat("Total primitives emitted", total_prims);
  {
    unsigned long total_texts = 0;
    for (int i = 0; i < m->n_blocks; i++)
      total_texts += m->blocks[i].n_texts;
    m->n_texts = total_texts;
    perf_stat("Total text primitives", total_texts);
  }

  /* ---- resolve insets targets (done at emit time; nothing to do here) ---- */

  /* ---- choose render space ---- */
  Dwg_Object_Ref *msref = dwg_model_space_ref(dwg);
  Dwg_Object_Ref *psref = dwg_paper_space_ref(dwg);
  Dwg_Object *ms = msref ? dwg_ref_object(dwg, msref) : NULL;
  Dwg_Object *ps = psref ? dwg_ref_object(dwg, psref) : NULL;
  int ms_idx = -1, ps_idx = -1;
  for (int i = 0; i < m->n_blocks; i++) {
    if (ms && m->blocks[i].key == (const void *)ms)
      ms_idx = i;
    if (ps && m->blocks[i].key == (const void *)ps)
      ps_idx = i;
  }
  pick_render_block(m, ms_idx, ps_idx);

  /* ---- extents over the rendered space (incl. nested inserts) ---- */
  m->xmin = m->ymin = 1e100;
  m->xmax = m->ymax = -1e100;
  if (m->render_block >= 0) {
    XForm id;
    xf_identity(&id);
    block_extents(m, m->render_block, &id, 0);
    if (m->xmin < m->xmax && m->ymin < m->ymax)
      m->has_content = 1;
    /* guard degenerate extents */
    if (m->xmax - m->xmin < 1e-12)
      m->has_content = 0;
  }
  
  /* The parsed LibreDWG graph is only needed while building primitives.
     Releasing it here saves a large amount of memory, which matters for
     the model cache and for keeping several listers open. */
  dwg_free(dwg);
  memset(dwg, 0, sizeof(*dwg));
  m->dwg_freed = 1;

  perf_delta("model_load TOTAL", t_start);
  return m;
}

void model_select_block(DwgModel *m, int bi)
{
  if (!m)
    return;
  m->render_block = (bi >= 0 && bi < m->n_blocks) ? bi : -1;
  m->has_content = 0;
  m->xmin = m->ymin = 1e100;
  m->xmax = m->ymax = -1e100;
  if (m->render_block >= 0) {
    XForm id;
    xf_identity(&id);
    block_extents(m, m->render_block, &id, 0);
    if (m->xmin < m->xmax && m->ymin < m->ymax &&
        m->xmax - m->xmin > 1e-12)
      m->has_content = 1;
  }
}

void model_free(DwgModel *m)
{
  if (!m)
    return;
  for (int i = 0; i < m->n_blocks; i++) {
    MBlock *b = &m->blocks[i];
    for (int j = 0; j < b->n_prims; j++) {
      if (b->prims[j].text)
        free(b->prims[j].text);
      if (b->prims[j].p)
        free(b->prims[j].p);
    }
    free(b->prims);
    free(b->inserts);
  }
  free(m->blocks);
  if (!m->dwg_freed)
    dwg_free(&m->dwg);
  free(m);
}

/* ------------------------------------------------------------------ */
/* shared model cache                                                  */
/*                                                                     */
/* Total Commander asks for a thumbnail (ListGetPreviewBitmapW) and     */
/* then opens the same file in the lister (ListLoadW), and users often  */
/* reopen the file they were just looking at. Parsing a large drawing   */
/* costs seconds, so the most recently loaded model is kept alive and    */
/* reused when the path, size and modification time all match.          */
/*                                                                     */
/* The cache holds exactly one model. References are counted so that a   */
/* model shared by two windows survives until both close.               */

static CRITICAL_SECTION g_cache_cs;
static CRITICAL_SECTION g_load_cs;
static LONG g_cache_init = 0;
static DwgModel *g_cache_model;
static wchar_t g_cache_path[2048];
static ULONGLONG g_cache_size;
static ULONGLONG g_cache_mtime;
static int g_cache_enabled = 1;

void model_set_cache_enabled(int on)
{
  g_cache_enabled = on ? 1 : 0;
}

static void cache_init_once(void)
{
  if (InterlockedCompareExchange(&g_cache_init, 1, 0) == 0) {
    InitializeCriticalSection(&g_cache_cs);
    InitializeCriticalSection(&g_load_cs);
  } else {
    while (g_cache_init != 2)
      Sleep(0);
  }
  /* mark fully ready (idempotent) */
  InterlockedCompareExchange(&g_cache_init, 2, 1);
}

static int file_stamp(const wchar_t *path, ULONGLONG *size,
                      ULONGLONG *mtime)
{
  WIN32_FILE_ATTRIBUTE_DATA fad;
  wchar_t wl[2048];
  path_long(path, wl, 2048);
  if (!GetFileAttributesExW(wl, GetFileExInfoStandard, &fad))
    return 0;
  *size = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
  *mtime = ((ULONGLONG)fad.ftLastWriteTime.dwHighDateTime << 32) |
           fad.ftLastWriteTime.dwLowDateTime;
  return 1;
}

/* Return the cached model for this exact file, incrementing its refcount.
   Caller must hold g_cache_cs. */
static DwgModel *cache_hit(const wchar_t *path, ULONGLONG size,
                           ULONGLONG mtime)
{
  if (g_cache_model && g_cache_size == size && g_cache_mtime == mtime &&
      lstrcmpiW(g_cache_path, path) == 0) {
    g_cache_model->refs++;
    return g_cache_model;
  }
  return NULL;
}

/* ------------------------------------------------------------------ */
/* disk cache                                                          */
/*                                                                     */
/* Decoding a large DWG costs seconds inside LibreDWG, while writing    */
/* the already-built primitive model to disk and reading it back is     */
/* far cheaper. The cache is keyed by path + size + mtime and lives in  */
/* %LOCALAPPDATA%\DwgViewer\cache; old entries are evicted when the     */
/* directory grows beyond DISK_CACHE_MAX_TOTAL.                         */

#define DISK_CACHE_VERSION 1
#define DISK_CACHE_MAX_TOTAL (2ULL * 1024ULL * 1024ULL * 1024ULL)
#define DISK_CACHE_MAX_FILE (512ULL * 1024ULL * 1024ULL)
/* files smaller than this parse quickly enough that caching only wastes
   disk space */
#define DISK_CACHE_MIN_OBJECTS 30000u

#define DC_MAX_BLOCKS 1000000u
#define DC_MAX_PRIMS 50000000u
#define DC_MAX_INSERTS 10000000u
#define DC_MAX_PTS 10000000u
#define DC_MAX_TEXT 1000000u

static int g_disk_cache_enabled = 1;
/* 0 = auto (try dwgrs.dll first, then LibreDWG), 1 = LibreDWG only */
static int g_engine = 0;

void model_set_engine(int libredwg_only)
{
  g_engine = libredwg_only ? 1 : 0;
}
static CRITICAL_SECTION g_disk_cs;
static LONG g_disk_cs_state = 0;

void model_set_disk_cache_enabled(int on)
{
  g_disk_cache_enabled = on ? 1 : 0;
}

static void disk_lock(void)
{
  if (InterlockedCompareExchange(&g_disk_cs_state, 1, 0) == 0) {
    InitializeCriticalSection(&g_disk_cs);
    InterlockedExchange(&g_disk_cs_state, 2);
  } else {
    while (g_disk_cs_state != 2)
      Sleep(0);
  }
  EnterCriticalSection(&g_disk_cs);
}

static void disk_unlock(void) { LeaveCriticalSection(&g_disk_cs); }

static int cache_dir(wchar_t *out, int cch)
{
  wchar_t base[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
  if (n == 0 || n >= MAX_PATH)
    return 0;
  wchar_t dir[MAX_PATH];
  _snwprintf(dir, MAX_PATH, L"%ls\\DwgViewer", base);
  CreateDirectoryW(dir, NULL);
  _snwprintf(out, cch, L"%ls\\cache", dir);
  CreateDirectoryW(out, NULL);
  return 1;
}

/* FNV-1a over the lower-cased path -> stable file name */
static void cache_name(const wchar_t *path, wchar_t *out, int cch)
{
  unsigned long long h = 1469598103934665603ULL;
  for (const wchar_t *s = path; *s; s++) {
    wchar_t c = *s;
    if (c >= L'A' && c <= L'Z')
      c = (wchar_t)(c + 32);
    h ^= (unsigned long long)(unsigned short)c;
    h *= 1099511628211ULL;
  }
  _snwprintf(out, cch, L"%016llx.dwgc", h);
}

static int wu8(FILE *f, unsigned int v) { return fputc((int)(v & 0xFF), f) != EOF; }
static int wu32(FILE *f, unsigned int v) { return fwrite(&v, sizeof(v), 1, f) == 1; }
static int wi32(FILE *f, int v) { return fwrite(&v, sizeof(v), 1, f) == 1; }
static int wu64(FILE *f, unsigned long long v) { return fwrite(&v, sizeof(v), 1, f) == 1; }
static int wd(FILE *f, double v) { return fwrite(&v, sizeof(v), 1, f) == 1; }

static int ru8(FILE *f, unsigned int *v)
{
  int c = fgetc(f);
  if (c == EOF)
    return 0;
  *v = (unsigned int)c;
  return 1;
}
static int ru32(FILE *f, unsigned int *v) { return fread(v, sizeof(*v), 1, f) == 1; }
static int ri32(FILE *f, int *v) { return fread(v, sizeof(*v), 1, f) == 1; }
static int ru64(FILE *f, unsigned long long *v) { return fread(v, sizeof(*v), 1, f) == 1; }
static int rdouble(FILE *f, double *v) { return fread(v, sizeof(*v), 1, f) == 1; }

static int cache_write_model(FILE *f, DwgModel *m)
{
  char ver[32];
  memset(ver, 0, sizeof(ver));
  memcpy(ver, m->version, 31);
  if (fwrite(ver, 1, 32, f) != 32)
    return 0;
  if (!wu32(f, (unsigned)m->obj_count) || !wu32(f, (unsigned)m->n_texts))
    return 0;
  if (!wi32(f, m->render_block))
    return 0;
  if (!wu8(f, (unsigned)(m->has_content ? 1 : 0)))
    return 0;
  if (!wd(f, m->xmin) || !wd(f, m->ymin) || !wd(f, m->xmax) || !wd(f, m->ymax))
    return 0;
  if (!wu32(f, (unsigned)m->n_blocks))
    return 0;
  for (int i = 0; i < m->n_blocks; i++) {
    MBlock *b = &m->blocks[i];
    if (!wi32(f, b->id) || !wu32(f, (unsigned)b->n_prims) ||
        !wu32(f, (unsigned)b->n_inserts))
      return 0;
    for (int j = 0; j < b->n_prims; j++) {
      KPrim *p = &b->prims[j];
      int fill = p->fill < 0 ? 0 : (p->fill > 255 ? 255 : p->fill);
      int pen = p->pen < 0 ? 0 : (p->pen > 255 ? 255 : p->pen);
      if (!wu8(f, (unsigned)p->kind) || !wu8(f, (unsigned)fill) ||
          !wu8(f, (unsigned)pen) || !wu32(f, (unsigned)p->color))
        return 0;
      if (p->kind == KP_TEXT) {
        if (!wu32(f, 0))
          return 0;
        if (!wd(f, p->pos.x) || !wd(f, p->pos.y) || !wd(f, p->height) ||
            !wd(f, p->rot) || !wd(f, p->wrap_width))
          return 0;
        if (!wi32(f, p->attach))
          return 0;
        if (!wd(f, p->linespace) || !wd(f, p->wf))
          return 0;
        unsigned int tl = p->text ? (unsigned int)wcslen(p->text) : 0;
        if (!wu32(f, tl))
          return 0;
        if (tl && fwrite(p->text, sizeof(wchar_t), tl, f) != tl)
          return 0;
      } else {
        if (!wu32(f, (unsigned)p->n))
          return 0;
        if (p->n > 0 && p->p &&
            fwrite(p->p, sizeof(MPt), (size_t)p->n, f) != (size_t)p->n)
          return 0;
      }
    }
    for (int j = 0; j < b->n_inserts; j++) {
      MInsert *r = &b->inserts[j];
      if (!wd(f, r->pos.x) || !wd(f, r->pos.y) || !wd(f, r->scale[0]) ||
          !wd(f, r->scale[1]) || !wd(f, r->rot))
        return 0;
      if (!wi32(f, r->target))
        return 0;
    }
  }
  return 1;
}

/* Returns 1 on success. On failure the partially built model is freed by
   the caller through model_free(). */
static int cache_read_model(FILE *f, DwgModel *m)
{
  char ver[32];
  unsigned int obj_count = 0, n_texts = 0, n_blocks = 0, has = 0;
  int render_block = -1;
  if (fread(ver, 1, 32, f) != 32)
    return 0;
  ver[31] = 0;
  if (!ru32(f, &obj_count) || !ru32(f, &n_texts) || !ri32(f, &render_block) ||
      !ru8(f, &has))
    return 0;
  if (!rdouble(f, &m->xmin) || !rdouble(f, &m->ymin) ||
      !rdouble(f, &m->xmax) || !rdouble(f, &m->ymax))
    return 0;
  if (!ru32(f, &n_blocks) || n_blocks > DC_MAX_BLOCKS)
    return 0;

  memcpy(m->version, ver, sizeof(m->version));
  m->obj_count = obj_count;
  m->n_texts = n_texts;
  m->render_block = render_block;
  m->has_content = has ? 1 : 0;
  m->dwg_freed = 1; /* no LibreDWG data in a cached model */

  m->blocks = (MBlock *)calloc(n_blocks ? n_blocks : 1, sizeof(MBlock));
  if (!m->blocks)
    return 0;

  for (unsigned int i = 0; i < n_blocks; i++) {
    MBlock *b = &m->blocks[i];
    unsigned int np = 0, ni = 0;
    if (!ri32(f, &b->id) || !ru32(f, &np) || !ru32(f, &ni))
      return 0;
    if (np > DC_MAX_PRIMS || ni > DC_MAX_INSERTS)
      return 0;
    b->key = NULL;
    if (np) {
      b->prims = (KPrim *)calloc(np, sizeof(KPrim));
      if (!b->prims)
        return 0;
      b->cap_prims = (int)np;
    }
    if (ni) {
      b->inserts = (MInsert *)calloc(ni, sizeof(MInsert));
      if (!b->inserts)
        return 0;
      b->cap_inserts = (int)ni;
    }
    m->n_blocks = (int)i + 1; /* lets model_free() clean up on error */

    for (unsigned int j = 0; j < np; j++) {
      KPrim *p = &b->prims[j];
      unsigned int kind = 0, fill = 0, pen = 0, color = 0;
      if (!ru8(f, &kind) || !ru8(f, &fill) || !ru8(f, &pen) ||
          !ru32(f, &color))
        return 0;
      if (kind > KP_POINT)
        return 0;
      p->kind = (KPrimKind)kind;
      p->fill = (int)fill;
      p->pen = (int)pen;
      p->color = (COLORREF)color;
      b->n_prims = (int)j + 1;
      if (p->kind == KP_TEXT) {
        unsigned int n = 0, tl = 0;
        if (!ru32(f, &n))
          return 0;
        if (!rdouble(f, &p->pos.x) || !rdouble(f, &p->pos.y) ||
            !rdouble(f, &p->height) || !rdouble(f, &p->rot) ||
            !rdouble(f, &p->wrap_width))
          return 0;
        if (!ri32(f, &p->attach))
          return 0;
        if (!rdouble(f, &p->linespace) || !rdouble(f, &p->wf))
          return 0;
        if (!ru32(f, &tl) || tl > DC_MAX_TEXT)
          return 0;
        if (tl) {
          p->text = (wchar_t *)malloc(((size_t)tl + 1) * sizeof(wchar_t));
          if (!p->text)
            return 0;
          if (fread(p->text, sizeof(wchar_t), tl, f) != tl)
            return 0;
          p->text[tl] = 0;
        }
        b->n_texts++;
      } else {
        unsigned int n = 0;
        if (!ru32(f, &n) || n > DC_MAX_PTS)
          return 0;
        p->n = (int)n;
        if (n) {
          p->p = (MPt *)malloc((size_t)n * sizeof(MPt));
          if (!p->p)
            return 0;
          if (fread(p->p, sizeof(MPt), n, f) != n)
            return 0;
        }
      }
      b->prim_emitted++;
    }
    for (unsigned int j = 0; j < ni; j++) {
      MInsert *r = &b->inserts[j];
      if (!rdouble(f, &r->pos.x) || !rdouble(f, &r->pos.y) ||
          !rdouble(f, &r->scale[0]) || !rdouble(f, &r->scale[1]) ||
          !rdouble(f, &r->rot))
        return 0;
      if (!ri32(f, &r->target))
        return 0;
      b->n_inserts = (int)j + 1;
    }
  }
  return 1;
}

static int cache_remove_stale(const wchar_t *dir);

static DwgModel *cache_load(const wchar_t *path, ULONGLONG size,
                            ULONGLONG mtime)
{
  wchar_t dir[MAX_PATH], name[64], full[MAX_PATH];
  if (!cache_dir(dir, MAX_PATH))
    return NULL;
  cache_name(path, name, 64);
  _snwprintf(full, MAX_PATH, L"%ls\\%ls", dir, name);

  disk_lock();
  FILE *f = _wfopen(full, L"rb");
  if (!f) {
    disk_unlock();
    return NULL;
  }

  int ok = 1;
  char magic[9];
  unsigned int ver = 0, plen = 0;
  unsigned long long fsz = 0, fmt = 0;
  if (fread(magic, 1, 9, f) != 9 || memcmp(magic, "DWGVCACHE", 9) != 0)
    ok = 0;
  if (ok && (!ru32(f, &ver) || ver != DISK_CACHE_VERSION))
    ok = 0;
  if (ok && (!ru64(f, &fsz) || fsz != size))
    ok = 0;
  if (ok && (!ru64(f, &fmt) || fmt != mtime))
    ok = 0;
  wchar_t spath[2048];
  if (ok && (!ru32(f, &plen) || plen == 0 || plen >= 2048))
    ok = 0;
  if (ok) {
    if (fread(spath, sizeof(wchar_t), plen, f) != plen)
      ok = 0;
    else {
      spath[plen] = 0;
      if (lstrcmpiW(spath, path) != 0)
        ok = 0;
    }
  }

  DwgModel *m = NULL;
  if (ok) {
    m = (DwgModel *)calloc(1, sizeof(DwgModel));
    if (!m)
      ok = 0;
  }
  if (ok && !cache_read_model(f, m)) {
    m->dwg_freed = 1;
    model_free(m);
    m = NULL;
    ok = 0;
  }
  fclose(f);
  disk_unlock();

  if (!m) {
    /* stale, truncated or incompatible: drop it and parse normally */
    _wremove(full);
    cache_remove_stale(dir);
  }
  return m;
}

/* Delete the oldest entries until the cache directory fits the budget. */
static int cache_remove_stale(const wchar_t *dir)
{
  wchar_t mask[MAX_PATH];
  _snwprintf(mask, MAX_PATH, L"%ls\\*.dwgc", dir);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(mask, &fd);
  if (h == INVALID_HANDLE_VALUE)
    return 0;

  typedef struct {
    wchar_t name[MAX_PATH];
    unsigned long long t;
    unsigned long long sz;
  } Ent;
  int cap = 128, n = 0;
  Ent *list = (Ent *)malloc((size_t)cap * sizeof(Ent));
  unsigned long long total = 0;
  if (!list) {
    FindClose(h);
    return 0;
  }
  do {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
      continue;
    unsigned long long sz =
        ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    total += sz;
    if (n == cap) {
      cap *= 2;
      Ent *nl = (Ent *)realloc(list, (size_t)cap * sizeof(Ent));
      if (!nl)
        break;
      list = nl;
    }
    lstrcpynW(list[n].name, fd.cFileName, MAX_PATH);
    list[n].t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) |
                fd.ftLastWriteTime.dwLowDateTime;
    list[n].sz = sz;
    n++;
  } while (FindNextFileW(h, &fd));
  FindClose(h);

  int removed = 0;
  if (total > DISK_CACHE_MAX_TOTAL) {
    /* oldest first */
    for (int i = 0; i < n; i++)
      for (int j = i + 1; j < n; j++)
        if (list[j].t < list[i].t) {
          Ent t = list[i];
          list[i] = list[j];
          list[j] = t;
        }
    unsigned long long target = DISK_CACHE_MAX_TOTAL / 2;
    for (int i = 0; i < n && total > target; i++) {
      wchar_t full[MAX_PATH];
      _snwprintf(full, MAX_PATH, L"%ls\\%ls", dir, list[i].name);
      if (_wremove(full) == 0) {
        total -= list[i].sz;
        removed++;
      }
    }
  }
  free(list);
  return removed;
}

int model_cache_save(DwgModel *m, const wchar_t *path)
{
  if (!m || !g_disk_cache_enabled)
    return 0;
  if (!m->has_content || m->obj_count < DISK_CACHE_MIN_OBJECTS)
    return 0;

  ULONGLONG size = 0, mtime = 0;
  if (!file_stamp(path, &size, &mtime))
    return 0;
  wchar_t dir[MAX_PATH], name[64], full[MAX_PATH], tmp[MAX_PATH + 8];
  if (!cache_dir(dir, MAX_PATH))
    return 0;
  cache_name(path, name, 64);
  _snwprintf(full, MAX_PATH, L"%ls\\%ls", dir, name);
  _snwprintf(tmp, MAX_PATH + 8, L"%ls.tmp", full);

  static char iobuf[256 * 1024];
  unsigned int plen = (unsigned int)wcslen(path);
  if (plen == 0 || plen >= 2048)
    return 0;

  disk_lock();
  FILE *f = _wfopen(tmp, L"wb");
  if (!f) {
    disk_unlock();
    return 0;
  }
  setvbuf(f, iobuf, _IOFBF, sizeof(iobuf));
  int ok = fwrite("DWGVCACHE", 1, 9, f) == 9 && wu32(f, DISK_CACHE_VERSION) &&
           wu64(f, size) && wu64(f, mtime) && wu32(f, plen) &&
           fwrite(path, sizeof(wchar_t), plen, f) == plen &&
           cache_write_model(f, m);
  long long bytes = _ftelli64(f);
  fclose(f);

  if (!ok || bytes <= 0 || (unsigned long long)bytes > DISK_CACHE_MAX_FILE) {
    _wremove(tmp);
    disk_unlock();
    return 0;
  }
  MoveFileExW(tmp, full, MOVEFILE_REPLACE_EXISTING);
  cache_remove_stale(dir);
  disk_unlock();
  return 1;
}

DwgModel *model_acquire(const wchar_t *path, wchar_t *errbuf, int errlen)
{
  return model_acquire_ex(path, errbuf, errlen, NULL, NULL, NULL);
}

/* Make m the single in-memory cached model. Returns the previous cached
   model when nobody else references it (the caller must free it). */
static DwgModel *cache_install(DwgModel *m, const wchar_t *path,
                               ULONGLONG size, ULONGLONG mtime)
{
  DwgModel *free_old = NULL;
  EnterCriticalSection(&g_cache_cs);
  if (g_cache_model && g_cache_model != m) {
    DwgModel *old = g_cache_model;
    g_cache_model = NULL;
    if (--old->refs <= 0)
      free_old = old;
  }
  g_cache_model = m;
  m->refs = 2; /* one for the cache, one for the caller */
  lstrcpynW(g_cache_path, path, 2048);
  g_cache_size = size;
  g_cache_mtime = mtime;
  LeaveCriticalSection(&g_cache_cs);
  return free_old;
}

DwgModel *model_acquire_ex(const wchar_t *path, wchar_t *errbuf, int errlen,
                           ModelCancelFn cancelled, void *ctx, int *source)
{
  if (source)
    *source = -1;
  if (!g_cache_enabled) {
    if (cancelled && cancelled(ctx))
      return NULL;
    DwgModel *m = model_load(path, errbuf, errlen);
    if (m) {
      m->refs = 1;
      if (source)
        *source = 0;
    }
    return m;
  }

  ULONGLONG size = 0, mtime = 0;
  int stamped = file_stamp(path, &size, &mtime);

  cache_init_once();

  EnterCriticalSection(&g_cache_cs);
  DwgModel *hit = stamped ? cache_hit(path, size, mtime) : NULL;
  LeaveCriticalSection(&g_cache_cs);
  if (hit) {
    if (source)
      *source = 1;
    return hit;
  }

  /* Only one parse at a time; the cache is re-checked once we own the
     parse lock because another thread may have just loaded the same file. */
  EnterCriticalSection(&g_load_cs);

  if (cancelled && cancelled(ctx)) {
    LeaveCriticalSection(&g_load_cs);
    return NULL;
  }

  EnterCriticalSection(&g_cache_cs);
  hit = stamped ? cache_hit(path, size, mtime) : NULL;
  LeaveCriticalSection(&g_cache_cs);
  if (hit) {
    LeaveCriticalSection(&g_load_cs);
    if (source)
      *source = 1;
    return hit;
  }

  /* Nothing in memory: try the on-disk cache before paying for a parse. */
  if (g_disk_cache_enabled && stamped) {
    DwgModel *dm = cache_load(path, size, mtime);
    if (dm) {
      DwgModel *old = cache_install(dm, path, size, mtime);
      LeaveCriticalSection(&g_load_cs);
      if (old)
        model_free(old);
      if (source)
        *source = 2;
      return dm;
    }

    /* Still nothing: let the optional acadrust backend (dwgrs.dll) build
       the cache. It reads the file several times faster than LibreDWG; on
       any failure we simply fall through to the normal parse. */
    if (g_engine == 0) {
      wchar_t dir[MAX_PATH], name[64], full[MAX_PATH];
      if (cache_dir(dir, MAX_PATH)) {
        char rerr[256];
        cache_name(path, name, 64);
        _snwprintf(full, MAX_PATH, L"%ls\\%ls", dir, name);
        rerr[0] = 0;
        if (dwgrs_build_cache(path, full, rerr, (int)sizeof(rerr))) {
          dm = cache_load(path, size, mtime);
          if (dm) {
            DwgModel *old = cache_install(dm, path, size, mtime);
            LeaveCriticalSection(&g_load_cs);
            if (old)
              model_free(old);
            if (source)
              *source = 2;
            return dm;
          }
          {
            char lbuf[400];
            snprintf(lbuf, sizeof(lbuf),
                     "[dwgrs] cache built but rejected, using libredwg");
            model_perf_log(lbuf);
          }
        } else {
          char lbuf[400];
          snprintf(lbuf, sizeof(lbuf), "[dwgrs] failed: %.340s -> libredwg",
                   rerr[0] ? rerr : "unknown");
          model_perf_log(lbuf);
        }
      }
    }
  }

  DwgModel *m = model_load(path, errbuf, errlen);

  if (m) {
    DwgModel *old = cache_install(m, path, size, stamped ? mtime : 0);
    LeaveCriticalSection(&g_load_cs);
    if (old)
      model_free(old);
    if (source)
      *source = 0;
    return m;
  }

  LeaveCriticalSection(&g_load_cs);
  return NULL;
}

void model_release(DwgModel *m)
{
  if (!m)
    return;
  cache_init_once();
  DwgModel *free_it = NULL;
  EnterCriticalSection(&g_cache_cs);
  m->refs--;
  if (m->refs <= 0) {
    if (g_cache_model == m) {
      g_cache_model = NULL;
      g_cache_path[0] = 0;
      g_cache_size = 0;
      g_cache_mtime = 0;
    }
    free_it = m;
  }
  LeaveCriticalSection(&g_cache_cs);
  if (free_it)
    model_free(free_it);
}