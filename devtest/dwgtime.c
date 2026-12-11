/* dwgtime.c - pure LibreDWG read timing for a fair comparison with acadrust */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dwgload.h"
#include <dwg.h>

int main(int argc, char **argv)
{
  if (argc < 2) {
    fprintf(stderr, "usage: dwgtime file.dwg [runs]\n");
    return 2;
  }
  int runs = argc > 2 ? atoi(argv[2]) : 1;
  if (runs < 1)
    runs = 1;
  for (int r = 0; r < runs; r++) {
    Dwg_Data dwg;
    memset(&dwg, 0, sizeof(dwg));
    ULONGLONG t0 = GetTickCount64();
    int err = dwg_read_file(argv[1], &dwg);
    ULONGLONG dt = GetTickCount64() - t0;
    printf("run=%d ms=%llu err=%d objects=%u\n", r + 1,
           (unsigned long long)dt, err, (unsigned)dwg.num_objects);
    fflush(stdout);
    dwg_free(&dwg);
  }
  return 0;
}
