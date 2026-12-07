// Desktop harness for src/c/fishgen: generates fish and writes their
// polylines as JSON so they can be rendered and checked.
//
//   gcc -m32 -O2 -fno-math-errno -Wall -Wextra -o fishgen_test tools/fishgen_test.c -lm
//   ./fishgen_test OUT_DIR W H POOL_BYTES NAMED SEED...
// (a negative W draws the fish vertically in a |W| x H frame)
// (-m32: pointer sizes as on the watch, so the memory figures match.)
// Run it from the repository root (it reads resources/data/syllables.bin).
#ifndef FG_DESKTOP
#define FG_DESKTOP
#endif
#include "../src/c/fishgen/fishgen.c"

#include <stdio.h>
#include <time.h>

uint32_t fg_clock_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static unsigned char s_syl[4096];

void fg_syllable(uint16_t index, char out[5]) {
  memcpy(out, s_syl + index * 5, 5);
}

int main(int argc, char **argv) {
  if (argc < 7) {
    fprintf(stderr, "usage: %s OUT_DIR W H POOL_BYTES NAMED SEED...\n", argv[0]);
    return 2;
  }
  FILE *sf = fopen("resources/data/syllables.bin", "rb");
  if (!sf || fread(s_syl, 1, sizeof(s_syl), sf) == 0) {
    fprintf(stderr, "cannot read resources/data/syllables.bin\n");
    return 2;
  }
  fclose(sf);
  const char *dir = argv[1];
  int w = atoi(argv[2]), h = atoi(argv[3]);
  bool vertical = w < 0;
  if (vertical) {
    w = -w;
  }
  uint32_t pool = (uint32_t)atoi(argv[4]);
  bool named = atoi(argv[5]) != 0;
  // FG_RESERVE: px kept clear at the bottom of the frame (for the name)
  int reserve = getenv("FG_RESERVE") ? atoi(getenv("FG_RESERVE")) : 0;
  int fails = 0;
  for (int a = 6; a < argc; a++) {
    const char *seed = argv[a];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    s_dbg_lo = s_dbg_hi = s_dbg_lo_stage = 0;
    if (!fishgen_begin(seed, named, w, h, vertical, reserve, pool)) {
      printf("%s: begin failed\n", seed);
      fails++;
      continue;
    }
    int r, steps = 0;
    while ((r = fishgen_step(5)) == 0) {
      steps++;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (r < 0) {
      printf("%-14s FAILED (out of memory) after %d steps\n", seed, steps);
      fails++;
      continue;
    }
    FishResult res;
    FishStats st;
    fishgen_take(&res, &st);
    printf("%-14s %-28s scale %d pat %d  %6.1f ms  %3d slices  arena %5u  out %5u B  "
           "%4u polys  eps %.2f  persist %u  temps %u @%u%s\n",
           seed, res.name, G.a.scale_type, G.a.pattern_type, ms, steps + 1, st.arena_peak,
           st.out_bytes, res.npolys, st.eps, s_dbg_hi, s_dbg_lo, s_dbg_lo_stage, st.truncated ? "  TRUNCATED" : "");
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.json", dir, seed);
    for (char *p = path + strlen(dir) + 1; *p; p++) {
      if (*p == ':' || *p == ' ') *p = '_';
    }
    FILE *f = fopen(path, "w");
    if (f) {
      fprintf(f, "{\"seed\":\"%s\",\"name\":\"%s\",\"w\":%d,\"h\":%d,\"polys\":[", seed,
              res.name, w, h);
      const uint8_t *p = res.data, *end = res.data + res.len;
      int x = 0, y = 0, npl = 0;
      while (p < end) {
        if (*p == FG_START) {
          x = p[1];
          y = p[2];
          p += 3;
          fprintf(f, "%s[%d,%d", npl++ ? "]," : "", x, y);
          continue;
        }
        if (*p == FG_ABS) {
          x = p[1];
          y = p[2];
          p += 3;
        } else {
          x += (*p >> 4) - 8;
          y += (*p & 15) - 8;
          p++;
        }
        fprintf(f, ",%d,%d", x, y);
      }
      fprintf(f, "%s]}\n", npl ? "]" : "");
      fclose(f);
    }
    free(res.data);
  }
  return fails ? 1 : 0;
}
