/* layercolor.c - dump layer colours as LibreDWG sees them */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "dwgload.h"
#include <dwg.h>

int main(int argc, char **argv)
{
  if (argc < 2)
    return 2;
  Dwg_Data dwg;
  memset(&dwg, 0, sizeof(dwg));
  int err = dwg_read_file(argv[1], &dwg);
  if (err >= DWG_ERR_CRITICAL) {
    printf("read error %d\n", err);
    return 1;
  }
  int shown = 0;
  for (unsigned int i = 0; i < dwg.num_objects && shown < 40; i++) {
    Dwg_Object *o = &dwg.object[i];
    if (o->supertype != DWG_SUPERTYPE_OBJECT || o->fixedtype != DWG_TYPE_LAYER)
      continue;
    Dwg_Object_LAYER *l = o->tio.object->tio.LAYER;
    if (!l)
      continue;
    printf("layer %-28s method=%d index=%d rgb=%06x off=%d frozen=%d\n",
           l->name ? l->name : "?", (int)l->color.method, (int)l->color.index,
           (unsigned)l->color.rgb, (int)l->off, (int)l->frozen);
    shown++;
  }
  dwg_free(&dwg);
  return 0;
}
