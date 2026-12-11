/* blockstat.c - canonical statistics of the rendered block (for parity checks) */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "model.h"

static unsigned long long bits(double d)
{
  unsigned long long u;
  memcpy(&u, &d, sizeof(u));
  return u;
}

int main(int argc, char **argv)
{
  if (argc < 2) {
    fprintf(stderr, "usage: blockstat file.dwg\n");
    return 2;
  }
  wchar_t wpath[1024];
  MultiByteToWideChar(CP_ACP, 0, argv[1], -1, wpath, 1024);
  wchar_t err[512];
  DwgModel *m = model_load(wpath, err, 512);
  if (!m) {
    printf("load failed\n");
    return 1;
  }

  printf("render_block=%d blocks=%d ext=[%.6f..%.6f]x[%.6f..%.6f] texts_total=%lu\n",
         m->render_block, m->n_blocks, m->xmin, m->xmax, m->ymin, m->ymax,
         m->n_texts);

  if (m->render_block >= 0 && m->render_block < m->n_blocks) {
    MBlock *b = &m->blocks[m->render_block];
    unsigned long long pts = 0, sum = 0, tlen = 0;
    unsigned long long oh = 1469598103934665603ULL;
    unsigned long texts = b->n_texts;
    for (int i = 0; i < b->n_prims; i++) {
      KPrim *p = &b->prims[i];
      oh ^= (unsigned long long)(p->kind + 16 * p->fill + 256 * p->pen);
      oh *= 1099511628211ULL;
      for (int j = 0; j < p->n; j++) {
        pts++;
        sum += bits(p->p[j].x);
        sum += bits(p->p[j].y);
        oh ^= bits(p->p[j].x);
        oh *= 1099511628211ULL;
        oh ^= bits(p->p[j].y);
        oh *= 1099511628211ULL;
      }
      if (p->kind == KP_TEXT && p->text)
        tlen += (unsigned long long)wcslen(p->text);
      if (p->kind == KP_TEXT && p->text) {
        for (const wchar_t *s = p->text; *s; s++) {
          oh ^= (unsigned long long)(unsigned short)*s;
          oh *= 1099511628211ULL;
        }
      }
    }
    printf("blockstat blk=%d prims=%d pts=%llu sum=%016llx order=%016llx texts=%lu textlen=%llu\n",
           m->render_block, b->n_prims, pts, sum, oh, texts, tlen);

    /* colour histogram (top entries) */
    {
      typedef struct { unsigned int c; int n; } CE;
      CE top[16];
      int ntop = 0;
      for (int i = 0; i < b->n_prims; i++) {
        unsigned int c = (unsigned int)b->prims[i].color;
        int k = -1;
        for (int j = 0; j < ntop; j++)
          if (top[j].c == c) { k = j; break; }
        if (k < 0) {
          if (ntop < 16) { top[ntop].c = c; top[ntop].n = 1; ntop++; }
          continue;
        }
        top[k].n++;
      }
      for (int j = 0; j < ntop; j++)
        printf("color %08x %d\n", top[j].c, top[j].n);
    }
  }
  model_free(m);
  return 0;
}
