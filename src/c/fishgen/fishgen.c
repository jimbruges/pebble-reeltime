// fishgen.c -- ReelTime's on-watch fish generator. See fishgen.h.
//
// A C port of fishdraw by Lingdong Huang (MIT, see fishdraw.LICENSE),
// restructured to run in slices of a few milliseconds with a few KB of RAM:
//
//  * Output is streamed: every finished polyline is fitted to the frame,
//    simplified (Douglas-Peucker) and stored as int16 pixels right away, so
//    the full fish (up to ~15k points in fishdraw) never exists in memory.
//  * The frame fit is known before streaming starts: a first pass runs only
//    the head and fins (the parts that reach past the body outline) and
//    records their extent; the second pass replays them from the same RNG
//    state and emits them.
//  * Head and fin contours are built before the body, so body lines can be
//    clipped against them as they are produced. This draws random numbers in
//    a different order than fishdraw.js: a seed gives the same species (all of
//    generate_params is identical) with different texture details.
//  * Scale occlusion clips each scale against the masks of nearby earlier
//    scales instead of a union polygon that grows with every scale (the
//    quadratic step that takes fishdraw seconds).
//  * poly_union is replaced everywhere by "inside any of these polygons".
//  * pattern_dot / smalldot use a jittered grid instead of poisson-disk
//    sampling, so no sample lists are stored.
//  * Math is single precision with fast approximations (the app compiles
//    this file for the hardware FPU).

#include "fishgen.h"

#ifdef FG_DESKTOP
#include <stdlib.h>
#include <string.h>
#else
#include <pebble.h>
#endif

#include "binomen_tables.h"

// Pebble apps have a small stack: keep big one-off functions out of their
// callers' frames.
#define NOINLINE __attribute__((noinline))

typedef float R;
typedef struct { R x, y; } P;
typedef struct { R x0, y0, x1, y1; } BB;

#define PI_F 3.14159265358979f
#define HPI_F 1.57079632679490f
#define TAU_F 6.28318530717959f
#define E_F 2.71828182845905f

// ------------------------------------------------------------------ math

static inline R rabs(R x) { return x < 0 ? -x : x; }
static inline R rmin(R a, R b) { return a < b ? a : b; }
static inline R rmax(R a, R b) { return a > b ? a : b; }
static inline R rsqrt(R x) { return x > 0 ? __builtin_sqrtf(x) : 0; }
static inline R rfloor(R x) {
  int i = (int)x;
  R f = (R)i;
  return f > x ? f - 1 : f;
}
static inline R rlerp(R a, R b, R t) { return a * (1 - t) + b * t; }
static inline P pt(R x, R y) {
  P p = {x, y};
  return p;
}
static inline P plerp(P a, P b, R t) {
  return pt(a.x * (1 - t) + b.x * t, a.y * (1 - t) + b.y * t);
}
static inline R rdist(P a, P b) {
  R dx = b.x - a.x, dy = b.y - a.y;
  return rsqrt(dx * dx + dy * dy);
}

static R rsin(R x) {
  R k = x * (1.0f / TAU_F);
  int ki = (int)(k >= 0 ? k + 0.5f : k - 0.5f);
  x -= (R)ki * TAU_F;
  if (x > HPI_F) {
    x = PI_F - x;
  } else if (x < -HPI_F) {
    x = -PI_F - x;
  }
  R x2 = x * x;
  return x * (1.f + x2 * (-1.66666667e-1f +
                          x2 * (8.33333333e-3f +
                                x2 * (-1.98412698e-4f + x2 * 2.75573192e-6f))));
}
static inline R rcos(R x) { return rsin(x + HPI_F); }

static R ratan2(R y, R x) {
  R ax = rabs(x), ay = rabs(y);
  if (ax == 0 && ay == 0) {
    return 0;
  }
  R a = ax > ay ? ay / ax : ax / ay;
  R s = a * a;
  R r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
  if (ay > ax) {
    r = HPI_F - r;
  }
  if (x < 0) {
    r = PI_F - r;
  }
  if (y < 0) {
    r = -r;
  }
  return r;
}

static R racos(R x) {
  if (x > 1) {
    x = 1;
  }
  if (x < -1) {
    x = -1;
  }
  return ratan2(rsqrt(1 - x * x), x);
}

typedef union {
  R f;
  uint32_t u;
} FU;

static R rlog2(R x) {
  FU v;
  v.f = x;
  int e = (int)((v.u >> 23) & 255) - 127;
  v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;
  R m = v.f;
  R t = (m - 1.f) / (m + 1.f), t2 = t * t;
  return (R)e + 2.88539008f * t *
                    (1.f + t2 * (0.333333333f +
                                 t2 * (0.2f + t2 * (0.142857143f + t2 * 0.111111111f))));
}

static R rexp2(R x) {
  if (x < -126.f) {
    return 0;
  }
  if (x > 126.f) {
    x = 126.f;
  }
  R fl = rfloor(x);
  R z = (x - fl) * 0.693147181f;
  R p = 1.f + z * (1.f + z * (0.5f + z * (0.166666667f +
                                         z * (0.0416666667f +
                                              z * (0.00833333333f +
                                                   z * (0.00138888889f + z * 0.000198412698f))))));
  FU v;
  v.u = (uint32_t)((int)fl + 127) << 23;
  return p * v.f;
}
static inline R rpow(R a, R b) { return a <= 0 ? 0 : rexp2(b * rlog2(a)); }
// fishdraw's pow(): sign-preserving
static inline R spow(R a, R b) { return a < 0 ? -rpow(-a, b) : rpow(a, b); }
static inline R rexp(R x) { return rexp2(x * 1.44269504f); }

// ------------------------------------------------------------------- rng

static int32_t s_jsr = 0x5EED;

// xorshift32 exactly as fishdraw's rand(); 24-bit mantissa result in [0, 1)
static R rnd(void) {
  uint32_t u = (uint32_t)s_jsr;
  u ^= u << 17;
  int32_t v = (int32_t)u;
  v ^= v >> 13;
  u = (uint32_t)v;
  u ^= u << 5;
  s_jsr = (int32_t)u;
  return (R)(u >> 8) * (1.0f / 16777216.0f);
}

static int32_t str_to_seed(const char *s) {
  int32_t n = 1;
  for (int i = 0; s[i]; i++) {
    int32_t x = (int32_t)(unsigned char)s[i] + 1;
    n ^= (int32_t)((uint32_t)x << (7 + (i % 5)));
    n ^= (int32_t)((uint32_t)n << 17);
    n ^= n >> 13;
    n ^= (int32_t)((uint32_t)n << 5);
    if ((uint32_t)n == 4294967295u) {
      n = 0;
    }
  }
  return n;
}

static R deviate(R n) { return rnd() * 2 * n - n; }

static int choice_n(int n) {
  R r = rnd() * (R)n;
  for (int i = 0; i < n; i++) {
    if (r <= (R)(i + 1)) {
      return i;
    }
  }
  return n - 1;
}

static int choice_w(const uint8_t *w, int n) {
  R s = 0;
  for (int i = 0; i < n; i++) {
    s += w[i];
  }
  R r = rnd() * s;
  s = 0;
  for (int i = 0; i < n; i++) {
    s += w[i];
    if (r <= s) {
      return i;
    }
  }
  return n - 1;
}

static R rndtri(R a, R b, R c) {
  R s0 = (b - a) / 2, s1 = (c - b) / 2, s = s0 + s1;
  R r = rnd() * s;
  if (r < s0) {
    return a + rsqrt(2 * r * (b - a));
  }
  return c - rsqrt(2 * (s - r) * (c - b));
}

// ----------------------------------------------------------------- noise

// fishdraw fills a 4096-entry table of random lattice values; here they are
// hashed from the lattice index instead, which saves 4 KB of RAM.
static uint32_t s_noise_salt;

static inline R PV(int i) {
  uint32_t h = ((uint32_t)i & 4095u) * 0x9E3779B1u ^ s_noise_salt;
  h ^= h >> 15;
  h *= 0x2C1B3C6Du;
  h ^= h >> 12;
  h *= 0x297A2D39u;
  h ^= h >> 15;
  return (R)(h >> 8) * (1.0f / 16777216.0f);
}

// 0.5 * (1 - cos(f * PI)) for f in [0, 1)
static inline R scurve(R f) {
  R v = (f - 0.5f) * PI_F, v2 = v * v;
  return 0.5f + 0.5f * v *
                    (1.f + v2 * (-1.66666667e-1f +
                                 v2 * (8.33333333e-3f +
                                       v2 * (-1.98412698e-4f + v2 * 2.75573192e-6f))));
}

// p5.js-style perlin noise as in fishdraw. Zero fractional parts are
// skipped exactly (their interpolation weight is exactly 0 in fishdraw).
static R noise3(R x, R y, R z) {
  if (x < 0) {
    x = -x;
  }
  if (y < 0) {
    y = -y;
  }
  if (z < 0) {
    z = -z;
  }
  int xi = (int)x, yi = (int)y, zi = (int)z;
  R xf = x - (R)xi, yf = y - (R)yi, zf = z - (R)zi;
  R r = 0, ampl = 0.5f;
  for (int o = 0; o < 4; o++) {
    int of = xi + (yi << 4) + (zi << 8);
    R rxf = scurve(xf);
    R ryf = yf != 0 ? scurve(yf) : 0;
    R n1 = PV(of);
    n1 += rxf * (PV(of + 1) - n1);
    if (yf != 0) {
      R n2 = PV(of + 16);
      n2 += rxf * (PV(of + 17) - n2);
      n1 += ryf * (n2 - n1);
    }
    if (zf != 0) {
      int og = of + 256;
      R n2 = PV(og);
      n2 += rxf * (PV(og + 1) - n2);
      if (yf != 0) {
        R n3 = PV(og + 16);
        n3 += rxf * (PV(og + 17) - n3);
        n2 += ryf * (n3 - n2);
      }
      n1 += scurve(zf) * (n2 - n1);
    }
    r += n1 * ampl;
    ampl *= 0.5f;
    xi <<= 1;
    xf *= 2;
    yi <<= 1;
    yf *= 2;
    zi <<= 1;
    zf *= 2;
    if (xf >= 1.0f) {
      xi++;
      xf--;
    }
    if (yf >= 1.0f) {
      yi++;
      yf--;
    }
    if (zf >= 1.0f) {
      zi++;
      zf--;
    }
  }
  return r;
}
static inline R noise2(R x, R y) { return noise3(x, y, 0); }

// ----------------------------------------------------------------- arena
// One block: temporaries grow up from the bottom (stack discipline with
// marks), data that lives for the whole generation grows down from the top.

static uint8_t *A_mem;
static uint32_t A_size, A_lo, A_hi, A_peak;
static bool s_oom;

#ifdef FG_DESKTOP
static int s_dbg_stage;  // profiling: stage running at the peak
static uint32_t s_dbg_lo, s_dbg_hi, s_dbg_lo_stage;
#endif

static inline void a_note(void) {
  uint32_t used = A_lo + (A_size - A_hi);
  if (used > A_peak) {
    A_peak = used;
  }
#ifdef FG_DESKTOP
  if (A_lo > s_dbg_lo) {
    s_dbg_lo = A_lo;
    s_dbg_lo_stage = (uint32_t)s_dbg_stage;
  }
#endif
}

static bool out_squeeze(uint32_t bytes);

// true if `bytes` are free at the bottom (making room in the output if needed)
static bool room(uint32_t bytes) {
  return A_lo + bytes <= A_hi || out_squeeze(bytes);
}

static void *alo_try(uint32_t bytes) {
  bytes = (bytes + 3u) & ~3u;
  if (!room(bytes)) {
    return NULL;
  }
  void *p = A_mem + A_lo;
  A_lo += bytes;
  a_note();
  return p;
}

static void *alo(uint32_t bytes) {
  void *p = alo_try(bytes);
  if (!p) {
    s_oom = true;
  }
  return p;
}

static bool s_out_started;  // the second pass, which streams output, has begun
static bool s_trunc_flag;   // some lines were dropped for lack of room

static void *ahi_try(uint32_t bytes) {
  bytes = (bytes + 3u) & ~3u;
  if (s_out_started || A_hi < A_lo + bytes) {
    return NULL;
  }
  A_hi -= bytes;
  a_note();
  return A_mem + A_hi;
}

static void *ahi(uint32_t bytes) {
  void *p = ahi_try(bytes);
  if (!p) {
    s_oom = true;
  }
  return p;
}

static P *pal(int n) { return (P *)alo((uint32_t)(n > 0 ? n : 1) * sizeof(P)); }

// --------------------------------------------------------------- geometry

static void bb_init(BB *b) {
  b->x0 = b->y0 = 1e30f;
  b->x1 = b->y1 = -1e30f;
}
static inline void bb_add(BB *b, P p) {
  if (p.x < b->x0) b->x0 = p.x;
  if (p.x > b->x1) b->x1 = p.x;
  if (p.y < b->y0) b->y0 = p.y;
  if (p.y > b->y1) b->y1 = p.y;
}
static BB bb_of(const P *p, int n) {
  BB b;
  bb_init(&b);
  for (int i = 0; i < n; i++) {
    bb_add(&b, p[i]);
  }
  return b;
}
static void bb_union(BB *a, const BB *b) {
  if (b->x0 < a->x0) a->x0 = b->x0;
  if (b->x1 > a->x1) a->x1 = b->x1;
  if (b->y0 < a->y0) a->y0 = b->y0;
  if (b->y1 > a->y1) a->y1 = b->y1;
}
static inline bool bb_overlap(const BB *a, const BB *b) {
  return !(a->x1 < b->x0 || a->x0 > b->x1 || a->y1 < b->y0 || a->y0 > b->y1);
}

static void reverse_pts(P *p, int n) {
  for (int i = 0, j = n - 1; i < j; i++, j--) {
    P t = p[i];
    p[i] = p[j];
    p[j] = t;
  }
}

// squared distance from p to segment ab
static R seg_d2(P p, P a, P b) {
  R C = b.x - a.x, D = b.y - a.y, A = p.x - a.x, Bv = p.y - a.y;
  R l2 = C * C + D * D, t = 0;
  if (l2 > 0) {
    t = (A * C + Bv * D) / l2;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
  }
  R ex = A - t * C, ey = Bv - t * D;
  return ex * ex + ey * ey;
}

// ---- polygons with an optional uniform-grid edge index

#define GX 10
#define GY 10
#define STAMP_CAP 512

typedef struct {
  R ox, oy, icw, ich;
  uint16_t start[GX * GY + 1];
  uint8_t in[GX * GY];  // inside flag of cells that hold no edges
  uint16_t edges[];
} PIdx;

typedef struct {
  const P *p;
  int n;
  BB bb;
  PIdx *ix;
} Poly;

static uint8_t *s_stamp;
static uint8_t s_gen;

static void poly_set(Poly *g, const P *p, int n) {
  g->p = p;
  g->n = n;
  g->bb = bb_of(p, n);
  g->ix = NULL;
}

static int pip_brute(const Poly *g, R x, R y) {
  const P *p = g->p;
  int n = g->n, c = 0;
  for (int i = 0, j = n - 1; i < n; j = i++) {
    if ((p[i].y > y) != (p[j].y > y)) {
      R xx = (p[j].x - p[i].x) * (y - p[i].y) / (p[j].y - p[i].y) + p[i].x;
      if (x < xx) {
        c ^= 1;
      }
    }
  }
  return c;
}

static inline int cell_x(const PIdx *ix, R x) {
  int c = (int)((x - ix->ox) * ix->icw);
  return c < 0 ? 0 : c >= GX ? GX - 1 : c;
}
static inline int cell_y(const PIdx *ix, R y) {
  int c = (int)((y - ix->oy) * ix->ich);
  return c < 0 ? 0 : c >= GY ? GY - 1 : c;
}

static int pip(const Poly *g, R x, R y) {
  if (x < g->bb.x0 || x > g->bb.x1 || y < g->bb.y0 || y > g->bb.y1) {
    return 0;
  }
  if (g->ix) {
    int c = cell_y(g->ix, y) * GX + cell_x(g->ix, x);
    if (g->ix->start[c] == g->ix->start[c + 1]) {
      return g->ix->in[c];
    }
  }
  return pip_brute(g, x, y);
}

static NOINLINE void poly_index(Poly *g, bool persistent) {
  int n = g->n;
  // Shapes kept for the whole fish (outline, fins) are not indexed: their
  // indexes held 2-3 KB for the whole run, which on flint left too little
  // room for the scratch data, and the brute-force test is nearly as fast.
  if (persistent) {
    return;
  }
  if (n < 16 || n > STAMP_CAP) {
    return;
  }
  R w = g->bb.x1 - g->bb.x0, h = g->bb.y1 - g->bb.y0;
  if (!(w > 0 && h > 0)) {
    return;
  }
  uint32_t mk = A_lo;
  uint16_t *cnt = (uint16_t *)alo_try(GX * GY * sizeof(uint16_t));
  if (!cnt) {
    return;
  }
  memset(cnt, 0, GX * GY * sizeof(uint16_t));
  PIdx *tp = (PIdx *)alo_try(sizeof(PIdx));
  if (!tp) {
    A_lo = mk;
    return;
  }
#define tmp (*tp)
  tmp.ox = g->bb.x0;
  tmp.oy = g->bb.y0;
  tmp.icw = (R)GX / w * 0.99999f;
  tmp.ich = (R)GY / h * 0.99999f;
  uint32_t total = 0;
  for (int pass = 0; pass < 2; pass++) {
    PIdx *ix = pass ? g->ix : &tmp;
    for (int e = 0; e < n; e++) {
      P a = g->p[e], b = g->p[e + 1 < n ? e + 1 : 0];
      int cx0 = cell_x(&tmp, rmin(a.x, b.x)), cx1 = cell_x(&tmp, rmax(a.x, b.x));
      int cy0 = cell_y(&tmp, rmin(a.y, b.y)), cy1 = cell_y(&tmp, rmax(a.y, b.y));
      for (int cy = cy0; cy <= cy1; cy++) {
        for (int cx = cx0; cx <= cx1; cx++) {
          int c = cy * GX + cx;
          if (pass == 0) {
            cnt[c]++;
            total++;
          } else {
            ix->edges[cnt[c]++] = (uint16_t)e;
          }
        }
      }
    }
    if (pass == 0) {
      if (total > 60000) {
        A_lo = mk;
        return;
      }
      uint32_t bytes = sizeof(PIdx) + total * sizeof(uint16_t);
      // the index outlives the count scratch: persistent ones come from the
      // other end; temporary ones go above it (the scratch stays allocated
      // until the caller releases both)
      PIdx *ix = (PIdx *)(persistent ? ahi_try(bytes) : alo_try(bytes));
      if (!ix) {
        A_lo = mk;
        return;
      }
      memcpy(ix, tp, sizeof(PIdx));
      uint16_t acc = 0;
      for (int c = 0; c < GX * GY; c++) {
        ix->start[c] = acc;
        acc += cnt[c];
        cnt[c] = ix->start[c];
      }
      ix->start[GX * GY] = acc;
      g->ix = ix;
    }
  }
#undef tmp
  if (persistent) {
    A_lo = mk;  // drop the count scratch
  }
  PIdx *ix = g->ix;
  for (int cy = 0; cy < GY; cy++) {
    for (int cx = 0; cx < GX; cx++) {
      int c = cy * GX + cx;
      ix->in[c] = 0;
      if (ix->start[c] == ix->start[c + 1]) {
        ix->in[c] = (uint8_t)pip_brute(g, ix->ox + (cx + 0.5f) / ix->icw,
                                       ix->oy + (cy + 0.5f) / ix->ich);
      }
    }
  }
}

// ---- segment / polygon intersections

#define MAXIS 24  // a line crosses the clip shapes at most ~12 times
typedef struct {
  R t;
  P xy;
} Isx;
static Isx s_isx[MAXIS];
static int s_nis;

static inline void isx_add(R t, P xy) {
  if (s_nis >= MAXIS) {
    return;
  }
  int k = s_nis++;
  while (k > 0 && s_isx[k - 1].t > t) {
    s_isx[k] = s_isx[k - 1];
    k--;
  }
  s_isx[k].t = t;
  s_isx[k].xy = xy;
}

// fishdraw's seg_isect (t in [0,1), s in [0,1)), division-free rejection
static inline void seg_edge(P a, P b, R sx0, R sy0, R sx1, R sy1, P c, P d) {
  if ((c.x < sx0 && d.x < sx0) || (c.x > sx1 && d.x > sx1) ||
      (c.y < sy0 && d.y < sy0) || (c.y > sy1 && d.y > sy1)) {
    return;
  }
  R d0x = b.x - a.x, d0y = b.y - a.y, d1x = d.x - c.x, d1y = d.y - c.y;
  R vc = d0x * d1y - d0y * d1x;
  if (vc == 0) {
    return;
  }
  R qx = c.x - a.x, qy = c.y - a.y;
  R tn = qx * d1y - qy * d1x, sn = qx * d0y - qy * d0x;
  if (vc < 0) {
    vc = -vc;
    tn = -tn;
    sn = -sn;
  }
  if (tn < 0 || tn >= vc || sn < 0 || sn >= vc) {
    return;
  }
  R t = tn / vc;
  isx_add(t, pt(a.x + d0x * t, a.y + d0y * t));
}

static void collect(P a, P b, const Poly *g) {
  R sx0 = rmin(a.x, b.x), sx1 = rmax(a.x, b.x);
  R sy0 = rmin(a.y, b.y), sy1 = rmax(a.y, b.y);
  if (sx1 < g->bb.x0 || sx0 > g->bb.x1 || sy1 < g->bb.y0 || sy0 > g->bb.y1) {
    return;
  }
  const P *p = g->p;
  int n = g->n;
  const PIdx *ix = g->ix;
  if (!ix) {
    for (int e = 0; e < n; e++) {
      seg_edge(a, b, sx0, sy0, sx1, sy1, p[e], p[e + 1 < n ? e + 1 : 0]);
    }
    return;
  }
  if (++s_gen == 0) {
    memset(s_stamp, 0, STAMP_CAP);
    s_gen = 1;
  }
  int cx0 = cell_x(ix, sx0), cx1 = cell_x(ix, sx1);
  int cy0 = cell_y(ix, sy0), cy1 = cell_y(ix, sy1);
  for (int cy = cy0; cy <= cy1; cy++) {
    for (int cx = cx0; cx <= cx1; cx++) {
      int c = cy * GX + cx;
      for (int k = ix->start[c]; k < ix->start[c + 1]; k++) {
        int e = ix->edges[k];
        if (s_stamp[e] == s_gen) {
          continue;
        }
        s_stamp[e] = s_gen;
        seg_edge(a, b, sx0, sy0, sx1, sy1, p[e], p[e + 1 < n ? e + 1 : 0]);
      }
    }
  }
}

// -1 if the box touches a cell holding edges, else the shared inside flag
static int idx_box_label(const Poly *g, const BB *b) {
  const PIdx *ix = g->ix;
  int cx0 = cell_x(ix, b->x0), cx1 = cell_x(ix, b->x1);
  int cy0 = cell_y(ix, b->y0), cy1 = cell_y(ix, b->y1);
  for (int cy = cy0; cy <= cy1; cy++) {
    for (int cx = cx0; cx <= cx1; cx++) {
      int c = cy * GX + cx;
      if (ix->start[c] != ix->start[c + 1]) {
        return -1;
      }
    }
  }
  return ix->in[cy0 * GX + cx0];
}

// ---- clipping
// Pieces are written at the bottom of the arena as [header][points...],
// header.x = point count, header.y = 1 if inside.

typedef struct {
  P *base;
  int count;
} Pieces;

static inline P *piece_next(P **h, int *len, int *lab) {
  P *hd = *h;
  *len = (int)hd->x;
  *lab = (int)hd->y;
  *h = hd + 1 + *len;
  return hd + 1;
}

#define MAXREL 32
static const Poly *s_rel[MAXREL];

static int inside_any(int nr, P q) {
  for (int k = 0; k < nr; k++) {
    if (pip(s_rel[k], q.x, q.y)) {
      return 1;
    }
  }
  return 0;
}

static bool s_clip_full;

static Pieces clip_split_once(const P *pl, int n, const Poly *polys, int np) {
  s_clip_full = false;
  Pieces r;
  r.base = (P *)(A_mem + A_lo);
  r.count = 0;
  uint32_t cap = (A_hi - A_lo) / sizeof(P);
  uint32_t w = 0, hdr = 0;
  if (n <= 0) {
    return r;
  }
  BB b = bb_of(pl, n);
  int nr = 0;
  for (int k = 0; k < np; k++) {
    const Poly *g = &polys[k];
    if (g->n >= 3 && nr < MAXREL && bb_overlap(&b, &g->bb)) {
      s_rel[nr++] = g;
    }
  }
  int lab = -1;
  if (nr == 0) {
    lab = 0;
  } else if (nr == 1 && s_rel[0]->ix) {
    lab = idx_box_label(s_rel[0], &b);
  }
  if (lab >= 0) {  // no crossings possible: one piece
    if ((uint32_t)n + 1 > cap) {
      s_clip_full = true;
      return r;
    }
    r.base[0] = pt((R)n, (R)lab);
    memcpy(r.base + 1, pl, (size_t)n * sizeof(P));
    A_lo += ((uint32_t)n + 1) * sizeof(P);
    a_note();
    r.count = 1;
    return r;
  }
  bool single = nr == 1;
  lab = single ? pip(s_rel[0], pl[0].x, pl[0].y) : inside_any(nr, pl[0]);

#define PUSH(v)          \
  do {                   \
    if (w >= cap) {      \
      goto full;         \
    }                    \
    r.base[w++] = (v);   \
  } while (0)

  hdr = w;
  PUSH(pt(0, 0));
  for (int i = 0; i < n; i++) {
    PUSH(pl[i]);
    if (i == n - 1) {
      break;
    }
    P a = pl[i], bp = pl[i + 1];
    s_nis = 0;
    for (int k = 0; k < nr; k++) {
      collect(a, bp, s_rel[k]);
    }
    for (int q = 0; q < s_nis; q++) {
      P xy = s_isx[q].xy;
      int nl;
      if (single) {
        nl = !lab;
      } else {
        P nx = q + 1 < s_nis ? s_isx[q + 1].xy : bp;
        nl = inside_any(nr, plerp(xy, nx, 0.5f));
      }
      if (nl == lab) {
        continue;
      }
      PUSH(xy);
      r.base[hdr] = pt((R)(w - hdr - 1), (R)lab);
      r.count++;
      hdr = w;
      PUSH(pt(0, 0));
      PUSH(xy);
      lab = nl;
    }
  }
#undef PUSH
  r.base[hdr] = pt((R)(w - hdr - 1), (R)lab);
  r.count++;
  A_lo += w * sizeof(P);
  a_note();
  return r;
full:
  s_clip_full = true;
  if (w > hdr + 1) {
    r.base[hdr] = pt((R)(w - hdr - 1), (R)lab);
    r.count++;
  } else {
    w = hdr;
  }
  A_lo += w * sizeof(P);
  return r;
}

// out of room: phase A has nothing to give back; later the output does
static void clip_overflow(void) {
  if (s_out_started) {
    s_trunc_flag = true;
  } else {
    s_oom = true;
  }
}

// Split a polyline where it crosses the union of `np` polygons.
static Pieces clip_split(const P *pl, int n, const Poly *polys, int np) {
  room((uint32_t)(3 * n + 64) * sizeof(P));
  uint32_t mk = A_lo;
  Pieces r = clip_split_once(pl, n, polys, np);
  if (s_clip_full) {
    uint32_t want = (A_hi - mk) + 2048;
    A_lo = mk;
    room(want);
    r = clip_split_once(pl, n, polys, np);
    if (s_clip_full) {
      clip_overflow();
    }
  }
  return r;
}

typedef bool (*BinFn)(P p, R t);

// fishdraw's binclip: classify every point, split halfway where it flips
static Pieces binclip_split(const P *pl, int n, BinFn f) {
  Pieces r;
  r.base = (P *)(A_mem + A_lo);
  r.count = 0;
  if (n <= 0) {
    return r;
  }
  uint8_t *bins = (uint8_t *)alo((uint32_t)n);
  if (!bins) {
    return r;
  }
  for (int i = 0; i < n; i++) {
    R t = n > 1 ? (R)i / (R)(n - 1) : __builtin_nanf("");
    bins[i] = f(pl[i], t) ? 1 : 0;
  }
  r.base = (P *)(A_mem + A_lo);
  if (!room(((uint32_t)n * 2 + 2) * sizeof(P))) {  // worst case: a flip at every point
    clip_overflow();
    return r;
  }
  uint32_t cap = (A_hi - A_lo) / sizeof(P);
  uint32_t w = 0, hdr = 0;
  int lab = bins[0];
  hdr = w++;
  for (int i = 0; i < n; i++) {
    r.base[w++] = pl[i];
    if (i == n - 1) {
      break;
    }
    if (bins[i] != bins[i + 1]) {
      if (w + 3 > cap) {
        s_oom = true;
        break;
      }
      P m = plerp(pl[i], pl[i + 1], 0.5f);
      r.base[w++] = m;
      r.base[hdr] = pt((R)(w - hdr - 1), (R)lab);
      r.count++;
      hdr = w++;
      r.base[w++] = m;
      lab = !lab;
    }
  }
  r.base[hdr] = pt((R)(w - hdr - 1), (R)lab);
  r.count++;
  A_lo += w * sizeof(P);
  a_note();
  return r;
}

// ---- resampling and simplification

static int isect_circ_line(R cx, R cy, R r, P p0, P p1, R *tout) {
  R dx = p1.x - p0.x, dy = p1.y - p0.y, fx = p0.x - cx, fy = p0.y - cy;
  R a = dx * dx + dy * dy, b = 2 * (fx * dx + fy * dy), c = fx * fx + fy * fy - r * r;
  R disc = b * b - 4 * a * c;
  if (disc < 0) {
    return 0;
  }
  disc = rsqrt(disc);
  R t0 = (-b - disc) / (2 * a);
  if (0 <= t0 && t0 <= 1) {
    *tout = t0;
    return 1;
  }
  R t = (-b + disc) / (2 * a);
  if (t > 1 || t < 0) {
    return 0;
  }
  *tout = t;
  return 1;
}

// fishdraw's resample(): points every `step` along the polyline
static P *resample(const P *pl, int n, R step, int *on) {
  *on = 0;
  if (n < 2) {
    P *o = pal(n);
    if (o && n == 1) {
      o[0] = pl[0];
      *on = 1;
    }
    return o;
  }
  P *cp = pal(n);
  if (!cp) {
    return NULL;
  }
  memcpy(cp, pl, (size_t)n * sizeof(P));
  R len = 0;
  for (int i = 0; i < n - 1; i++) {
    len += rdist(cp[i], cp[i + 1]);
  }
  int cap = (int)(len / step) + n + 4;
  P *o = pal(cap);
  if (!o) {
    return NULL;
  }
  int k = 0;
  o[k++] = cp[0];
  int i = 0;
  while (i < n - 1) {
    P a = cp[i], b = cp[i + 1];
    R dx = b.x - a.x, dy = b.y - a.y, d = rsqrt(dx * dx + dy * dy);
    if (d == 0) {
      i++;
      continue;
    }
    int m = (int)(d / step);
    R rest = ((R)m * step) / d;
    R rpx = a.x * (1 - rest) + b.x * rest, rpy = a.y * (1 - rest) + b.y * rest;
    for (int j = 1; j <= m && k < cap - 2; j++) {
      R t = (R)j / (R)m;
      o[k++] = pt(a.x * (1 - t) + rpx * t, a.y * (1 - t) + rpy * t);
    }
    int next = -1;
    for (int j = i + 2; j < n; j++) {
      P bb = cp[j - 1], c = cp[j];
      if (bb.x == c.x && bb.y == c.y) {
        continue;
      }
      R t;
      if (!isect_circ_line(rpx, rpy, step, bb, c, &t)) {
        continue;
      }
      P q = plerp(bb, c, t);
      if (k < cap - 2) {
        o[k++] = q;
      }
      cp[j - 1] = q;
      next = j - 1;
      break;
    }
    if (next < 0) {
      break;
    }
    i = next;
  }
  if (k > 1 && rdist(o[k - 1], cp[n - 1]) < step * 0.5f) {
    k--;
  }
  o[k++] = cp[n - 1];
  *on = k;
  return o;
}

// in-place Douglas-Peucker; returns the new count
static int dp_simplify(P *p, int n, R eps) {
  if (n < 3) {
    return n;
  }
  uint32_t mk = A_lo;
  uint8_t *keep = (uint8_t *)alo_try((uint32_t)n);
  uint16_t *stk = (uint16_t *)alo_try((uint32_t)n * 4);
  if (!keep || !stk) {
    A_lo = mk;
    return n;
  }
  memset(keep, 0, (size_t)n);
  keep[0] = keep[n - 1] = 1;
  int sp = 0;
  stk[sp++] = 0;
  stk[sp++] = (uint16_t)(n - 1);
  R e2 = eps * eps;
  while (sp > 0) {
    int e = stk[--sp], s = stk[--sp];
    R md = 0;
    int mi = -1;
    for (int i = s + 1; i < e; i++) {
      R d = seg_d2(p[i], p[s], p[e]);
      if (d > md) {
        md = d;
        mi = i;
      }
    }
    if (mi >= 0 && md > e2) {
      keep[mi] = 1;
      stk[sp++] = (uint16_t)s;
      stk[sp++] = (uint16_t)mi;
      stk[sp++] = (uint16_t)mi;
      stk[sp++] = (uint16_t)e;
    }
  }
  int k = 0;
  for (int i = 0; i < n; i++) {
    if (keep[i]) {
      p[k++] = p[i];
    }
  }
  A_lo = mk;
  return k;
}

// ------------------------------------------------------------------ output
// The result is a byte stream of polylines in frame pixels (see fishgen.h):
//   0x01 X Y         start a polyline at (X, Y)
//   0x02 X Y         line to (X, Y)
//   (dx+8)<<4|(dy+8) line by (dx, dy), dx in -7..7, dy in -8..7
// After the frame fit it grows down from the top of the arena (newest
// polyline first) while temporaries grow up from the bottom. When they meet,
// everything stored so far is simplified more coarsely to make room.

static struct {
  bool out;  // false: only measure the extent
  BB bb;
  R xa, xb, xc, ya, yb, yc;  // frame transform: X = xa x + xb y + xc, Y = ...
  R eps;
  uint32_t top;  // end of the output (A_hi at the fit)
  uint32_t len;  // set by finalize()
  uint16_t np;
} SK;

#define EPS_MAX 6.f
#define OUT_HEADROOM 1024  // left free for temporaries when appending

static inline uint8_t to_px(R v) {
  R f = rfloor(v + 0.5f);
  return f <= 0 ? 0 : f >= 254 ? 254 : (uint8_t)f;
}

// model coordinates -> frame pixels
static inline P xf(P p) {
  return pt(SK.xa * p.x + SK.xb * p.y + SK.xc, SK.ya * p.x + SK.yb * p.y + SK.yc);
}

// encode n points (x,y byte pairs); o needs 3 * n bytes
static int out_encode(const uint8_t *xy, int n, uint8_t *o) {
  int k = 0;
  o[k++] = 1;
  o[k++] = xy[0];
  o[k++] = xy[1];
  for (int i = 1; i < n; i++) {
    int dx = (int)xy[2 * i] - xy[2 * i - 2], dy = (int)xy[2 * i + 1] - xy[2 * i - 1];
    if (dx >= -7 && dx <= 7 && dy >= -8 && dy <= 7) {
      o[k++] = (uint8_t)(((dx + 8) << 4) | (dy + 8));
    } else {
      o[k++] = 2;
      o[k++] = xy[2 * i];
      o[k++] = xy[2 * i + 1];
    }
  }
  return k;
}

// length in bytes of the polyline at p, and its point count
static uint32_t out_span(const uint8_t *p, const uint8_t *end, int *npts) {
  const uint8_t *q = p + 3;
  int n = 1;
  while (q < end && *q != 1) {
    q += *q == 2 ? 3 : 1;
    n++;
  }
  *npts = n;
  return (uint32_t)(q - p);
}

// round, drop repeated pixels; returns the point count
static int out_pixels(const P *q, int k, uint8_t *xy) {
  int c = 0;
  for (int i = 0; i < k; i++) {
    uint8_t X = to_px(q[i].x), Y = to_px(q[i].y);
    if (c > 0 && xy[2 * c - 2] == X && xy[2 * c - 1] == Y) {
      continue;
    }
    xy[2 * c] = X;
    xy[2 * c + 1] = Y;
    c++;
  }
  return c;
}

static bool s_squeezing;

// re-simplify everything stored so far at the current tolerance
static NOINLINE void out_recompress(void) {
  uint8_t *base = A_mem + A_hi, *end = A_mem + SK.top;
  uint8_t *r = base, *w = base;
  uint16_t np = 0;
  s_squeezing = true;
  while (r < end) {
    int n;
    uint32_t len = out_span(r, end, &n);
    uint32_t mk = A_lo;
    P *q = (P *)alo_try((uint32_t)n * sizeof(P));
    uint8_t *xy = (uint8_t *)alo_try((uint32_t)n * 2);
    uint8_t *t = (uint8_t *)alo_try((uint32_t)n * 3);
    int nl = -1;
    if (q && xy && t) {
      int x = r[1], y = r[2];
      q[0] = pt((R)x, (R)y);
      const uint8_t *c = r + 3;
      for (int i = 1; i < n; i++) {
        if (*c == 2) {
          x = c[1];
          y = c[2];
          c += 3;
        } else {
          x += (*c >> 4) - 8;
          y += (*c & 15) - 8;
          c++;
        }
        q[i] = pt((R)x, (R)y);
      }
      int k = out_pixels(q, dp_simplify(q, n, SK.eps), xy);
      nl = k >= 2 ? out_encode(xy, k, t) : 0;
    }
    if (nl < 0 || (uint32_t)nl > (uint32_t)((r + len) - w)) {
      memmove(w, r, len);  // keep it as it was
      w += len;
      np++;
    } else if (nl > 0) {
      memmove(w, t, (size_t)nl);
      w += nl;
      np++;
    }
    r += len;
    A_lo = mk;
  }
  uint32_t newlen = (uint32_t)(w - base);
  memmove(end - newlen, base, newlen);
  A_hi = SK.top - newlen;
  SK.np = np;
  s_squeezing = false;
}

// make `bytes` free between the temporaries and the output
static bool out_squeeze(uint32_t bytes) {
  if (!SK.out || s_squeezing) {
    return false;
  }
  while (A_lo + bytes > A_hi) {
    if (SK.eps >= EPS_MAX) {
      return false;
    }
    SK.eps = rmin(SK.eps * 1.5f, EPS_MAX);
    out_recompress();
  }
  return true;
}

static void out_append(const uint8_t *t, uint32_t len) {
  // leave some room for temporaries if there is plenty, but only squeeze
  // the stored lines for what this one actually needs
  if (A_lo + len + OUT_HEADROOM > A_hi && !room(len + 64)) {
    s_trunc_flag = true;
    return;
  }
  A_hi -= len;
  memcpy(A_mem + A_hi, t, len);
  a_note();
  SK.np++;
}

// the end of every finished polyline
static void emit(const P *p, int n) {
  if (n < 2) {
    return;
  }
  if (!SK.out) {
    for (int i = 0; i < n; i++) {
      bb_add(&SK.bb, p[i]);
    }
    return;
  }
  uint32_t mk = A_lo;
  P *q = (P *)alo_try((uint32_t)n * sizeof(P));
  uint8_t *xy = (uint8_t *)alo_try((uint32_t)n * 2);
  if (!q || !xy) {
    A_lo = mk;
    s_trunc_flag = true;
    return;
  }
  for (int i = 0; i < n; i++) {
    q[i] = xf(p[i]);
  }
  int c = out_pixels(q, dp_simplify(q, n, SK.eps), xy);
  if (c >= 2) {
    uint8_t *t = (uint8_t *)alo_try((uint32_t)c * 3);
    if (t) {
      out_append(t, (uint32_t)out_encode(xy, c, t));
    } else {
      s_trunc_flag = true;
    }
  }
  A_lo = mk;
}

// true if a small shape would collapse to one pixel (so it can be skipped)
static bool vanishes(const P *p, int n) {
  if (!SK.out) {
    return false;
  }
  P f = xf(p[0]);
  uint8_t X = to_px(f.x), Y = to_px(f.y);
  for (int i = 1; i < n; i++) {
    f = xf(p[i]);
    if (to_px(f.x) != X || to_px(f.y) != Y) {
      return false;
    }
  }
  return true;
}

// ---- clip chains: a list of "keep the inside / outside of these polygons"
// steps ending in emit() (or a custom terminal)

typedef void (*LineFn)(const P *p, int n, void *ctx);
typedef struct {
  const Poly *polys;
  uint8_t np;
  uint8_t keep;
} Step;
typedef struct {
  const Step *st;
  uint8_t ns;
  LineFn term;
  void *tctx;
} Chain;

static void chain_from(const P *p, int n, const Chain *c, int k) {
  if (n <= 0) {
    return;
  }
  if (k >= c->ns) {
    if (c->term) {
      c->term(p, n, c->tctx);
    } else {
      emit(p, n);
    }
    return;
  }
  const Step *s = &c->st[k];
  uint32_t mk = A_lo;
  Pieces pc = clip_split(p, n, s->polys, s->np);
  P *h = pc.base;
  for (int i = 0; i < pc.count; i++) {
    int len, lab;
    P *q = piece_next(&h, &len, &lab);
    if (lab == s->keep) {
      chain_from(q, len, c, k + 1);
    }
  }
  A_lo = mk;
}

static void chain_fn(const P *p, int n, void *ctx) { chain_from(p, n, (const Chain *)ctx, 0); }

static const Chain CH_EMIT = {NULL, 0, NULL, NULL};

// chain with one extra step in front (allocated in the arena)
static Chain *chain_prepend(const Poly *poly, uint8_t keep, const Chain *rest) {
  Step *st = (Step *)alo(sizeof(Step) * (rest->ns + 1u));
  Chain *c = (Chain *)alo(sizeof(Chain));
  if (!st || !c) {
    return NULL;
  }
  st[0].polys = poly;
  st[0].np = 1;
  st[0].keep = keep;
  for (int i = 0; i < rest->ns; i++) {
    st[i + 1] = rest->st[i];
  }
  c->st = st;
  c->ns = (uint8_t)(rest->ns + 1);
  c->term = rest->term;
  c->tctx = rest->tctx;
  return c;
}

// ------------------------------------------------------------- parameters

typedef struct {
  int body_curve_type;
  R body_curve_amount, body_length, body_height;
  int scale_type;
  R scale_scale;
  int pattern_type;
  R pattern_scale;
  int dorsal_texture_type, dorsal_type;
  R dorsal_length;
  int dorsal_start, dorsal_end;
  int wing_texture_type, wing_type;
  R wing_length, wing_width, wing_y;
  int wing_start, wing_end;
  int pelvic_texture_type, pelvic_type;
  R pelvic_length;
  int pelvic_start, pelvic_end;
  int anal_texture_type, anal_type;
  R anal_length;
  int anal_start, anal_end;
  int tail_type;
  R tail_length;
  int finlet_type, neck_type;
  R nose_height, head_length;
  int mouth_size, head_texture_amount;
  int has_moustache, has_beard, moustache_length, beard_length;
  int eye_type;
  R eye_size, jaw_size, jaw_open;
  int has_teeth;
  R teeth_length, teeth_space;
} Params;

static NOINLINE void generate_params(Params *a) {
  a->jaw_open = 1;
  a->body_curve_type = choice_n(2);
  a->body_curve_amount = rndtri(0.5f, 0.85f, 0.98f);
  a->body_length = rndtri(200, 350, 420);
  a->body_height = rndtri(45, 90, 150);
  a->scale_type = choice_n(4);
  a->scale_scale = rndtri(0.8f, 1, 1.5f);
  a->pattern_type = choice_n(5);
  a->pattern_scale = rndtri(0.5f, 1, 2);
  a->dorsal_texture_type = choice_n(2);
  a->dorsal_type = choice_n(2);
  a->dorsal_length = rndtri(30, 90, 180);
  if (a->dorsal_type == 0) {
    a->dorsal_start = (int)rndtri(7, 8, 15);
    a->dorsal_end = (int)rndtri(20, 27, 28);
  } else {
    a->dorsal_start = (int)rndtri(11, 12, 16);
    a->dorsal_end = (int)rndtri(19, 21, 24);
  }
  a->wing_texture_type = choice_n(2);
  a->wing_type = choice_n(2);
  a->wing_length = a->wing_type == 0 ? rndtri(40, 130, 200) : rndtri(40, 150, 350);
  if (a->wing_texture_type == 0) {
    a->wing_width = rndtri(7, 10, 20);
    a->wing_y = rndtri(0.45f, 0.7f, 0.85f);
  } else {
    a->wing_width = rndtri(20, 30, 50);
    a->wing_y = rndtri(0.45f, 0.65f, 0.75f);
  }
  a->wing_start = (int)rndtri(5, 6, 8);
  a->wing_end = (int)rndtri(5, 6, 8);
  a->pelvic_texture_type = a->dorsal_texture_type ? choice_n(2) : 0;
  a->pelvic_type = choice_n(2);
  a->pelvic_length = rndtri(30, 85, 140);
  if (a->pelvic_type == 0) {
    a->pelvic_start = (int)rndtri(7, 9, 11);
    a->pelvic_end = (int)rndtri(13, 14, 15);
  } else {
    a->pelvic_start = (int)rndtri(7, 9, 12);
    a->pelvic_end = a->pelvic_start + 2;
  }
  a->anal_texture_type = a->dorsal_texture_type ? choice_n(2) : 0;
  a->anal_type = choice_n(2);
  a->anal_length = rndtri(20, 50, 80);
  a->anal_start = (int)rndtri(16, 19, 23);
  a->anal_end = (int)rndtri(25, 29, 31);
  a->tail_type = choice_n(6);
  a->tail_length = rndtri(50, 75, 180);
  a->finlet_type = choice_n(4);
  a->neck_type = choice_n(2);
  a->nose_height = rndtri(-50, 0, 35);
  a->head_length = rndtri(20, 30, 35);
  a->mouth_size = (int)rndtri(6, 8, 11);
  a->head_texture_amount = (int)rndtri(30, 60, 160);
  a->has_moustache = choice_n(4) == 3;
  a->has_beard = choice_n(6) == 5;
  a->moustache_length = (int)rndtri(10, 20, 40);
  a->beard_length = (int)rndtri(20, 30, 50);
  a->eye_type = choice_n(2);
  a->eye_size = rndtri(8, 10, 28);
  a->jaw_size = rndtri(0.7f, 1, 1.4f);
  a->has_teeth = choice_n(3) != 0;
  a->teeth_length = rndtri(5, 8, 15);
  a->teeth_space = rndtri(3, 3.5f, 6);
}

static int bn_add(char *buf, int len, int slot, const uint8_t *w, int nw) {
  char syl[BN_SYL_BYTES];
  fg_syllable((uint16_t)(BN_BASE[slot] + choice_w(w, nw)), syl);
  for (int k = 0; k < BN_SYL_BYTES && syl[k] && len < 60; k++) {
    buf[len++] = syl[k];
  }
  return len;
}

static NOINLINE void binomen(char *out, size_t out_sz) {
  char buf[64];
  int len = 0;
#define ADD(k) len = bn_add(buf, len, k, BN_F##k, (int)sizeof(BN_F##k))
  ADD(0);
  int n = (int)(rnd() * 3);
  for (int i = 0; i < n; i++) ADD(1);
  ADD(2);
  buf[len++] = ' ';
  ADD(3);
  n = (int)(rnd() * 3);
  for (int i = 0; i < n; i++) ADD(4);
  ADD(5);
#undef ADD
  buf[len] = 0;
  // /([A-Z])\1\1+/g -> '$1$1', then capitalise only the first letter
  size_t o = 0;
  for (int i = 0; i < len && o + 1 < out_sz; i++) {
    char c = buf[i];
    if (i >= 2 && c >= 'A' && c <= 'Z' && buf[i - 1] == c && buf[i - 2] == c) {
      continue;
    }
    if (o > 0 && c >= 'A' && c <= 'Z') {
      c = (char)(c + 32);
    }
    out[o++] = c;
  }
  out[o] = 0;
}

// ------------------------------------------------------------ generator

enum {
  ST_SETUP,
  ST_A_HEAD, ST_A_F1, ST_A_F0, ST_A_F2, ST_A_F3, ST_A_F4, ST_A_F5,
  ST_FIT,
  ST_B_HEAD, ST_B_F1, ST_B_F0, ST_B_F2, ST_B_F3, ST_B_F4, ST_B_F5,
  ST_BODY_INIT, ST_BODY,
  ST_SH_INIT, ST_SH,
  ST_SH2_INIT, ST_SH2,
  ST_SH3_INIT, ST_SH3,
  ST_FINAL, ST_DONE
};

static struct {
  Params a;
  P c0[32], c1[32];          // body curves
  Poly outline, outline_eps;  // body outline (and nudged copy used by f0)
  Poly cf;                    // everything in front of the gills
  Poly k0, k1, k4s, k5s;      // dorsal, pectoral, tail (+1,0), adipose (0,-1)
  Poly oset[2];               // outline, unioned with the adipose fin
  int noset;
  Step st_f1[1], st_f0[2], st_c1[1], st_body[3], st_sh[2], st_sh3[2];
  Chain ch_f1, ch_f0, ch_c1, ch_body, ch_sh, ch_sh3;
  int32_t jsr_comp, jsr_barbel;
  uint32_t salt;
  R dot_cs;
  int dot_cols, dot_rows;
  int stage, w, h, reserve;
  bool vertical;
  uint32_t stage_mark, units, max_unit_ms;
  int max_unit_stage;
  char name[48];
} G;

static bool s_active;

// ---- the generator's own stack
//
// The work units nest deeply (clipping inside hatching inside the head...)
// and the watch gives apps only a 2 KB stack, with the firmware's memory
// right below it. So the units run on a stack of their own, carved from the
// end of the pool. They make no system calls, so the firmware never sees it.
#define FG_STACK_MARK 0xA5
static uint8_t *s_stack_lo, *s_stack_hi;

#if defined(__arm__) && !defined(FG_DESKTOP)
// (the push keeps the 8-byte stack alignment the ABI wants)
static __attribute__((noinline)) void call_on_stack(void (*fn)(void), uint8_t *top) {
  __asm volatile(
      "mov r12, sp\n"
      "mov sp, %[top]\n"
      "push {r12, lr}\n"
      "blx %[fn]\n"
      "pop {r12, lr}\n"
      "mov sp, r12\n"
      :
      : [fn] "r"(fn), [top] "r"(top)
      : "r0", "r1", "r2", "r3", "r12", "lr", "memory", "cc");
}
#endif

static void run_unit(void);

static void run_unit_on_stack(void) {
#if defined(__arm__) && !defined(FG_DESKTOP)
  call_on_stack(run_unit, s_stack_hi);
#else
  run_unit();
#endif
}

// bytes of the generator's stack ever used
static uint32_t stack_peak(void) {
  const uint8_t *p = s_stack_lo;
  while (p < s_stack_hi && *p == FG_STACK_MARK) {
    p++;
  }
  return (uint32_t)(s_stack_hi - p);
}

// ---- patterns

static uint32_t hash3(uint32_t a, uint32_t b, uint32_t c) {
  uint32_t h = a ^ (b * 0x9E3779B1u) ^ (c * 0x85EBCA77u);
  h ^= h >> 16;
  h *= 0x7feb352du;
  h ^= h >> 15;
  h *= 0x846ca68bu;
  h ^= h >> 16;
  return h;
}
static inline R hunit(uint32_t h) { return (R)(h >> 8) * (1.0f / 16777216.0f); }

// pattern_dot(): spots of radius (10..15)*scale on a jittered grid
static bool dots_hit(R x, R y) {
  R sc = G.a.pattern_scale, cs = G.dot_cs, rm = 15 * sc;
  int cx0 = (int)rfloor((x - rm) / cs), cx1 = (int)rfloor((x + rm) / cs);
  int cy0 = (int)rfloor((y - rm) / cs), cy1 = (int)rfloor((y + rm) / cs);
  if (cx0 < 0) cx0 = 0;
  if (cy0 < 0) cy0 = 0;
  if (cx1 >= G.dot_cols) cx1 = G.dot_cols - 1;
  if (cy1 >= G.dot_rows) cy1 = G.dot_rows - 1;
  R nz = -1;
  for (int cy = cy0; cy <= cy1; cy++) {
    for (int cx = cx0; cx <= cx1; cx++) {
      uint32_t h = hash3(G.salt, (uint32_t)cx, (uint32_t)cy);
      R sx = ((R)cx + 0.2f + 0.6f * hunit(h)) * cs;
      h = hash3(h, 1, 2);
      R sy = ((R)cy + 0.2f + 0.6f * hunit(h)) * cs;
      h = hash3(h, 3, 4);
      R r = (hunit(h) * 5 + 10) * sc;
      R dx = x - sx, dy = y - sy;
      if (dx * dx + dy * dy >= r * r) {
        continue;
      }
      if (nz < 0) {
        nz = noise3(x, y, 999);
      }
      R gx = dx / r * 2, gy = dy / r * 2;
      if (rexp(-0.5f * (gx * gx + gy * gy)) * nz > 0.2f) {
        return true;
      }
    }
  }
  return false;
}

static bool has_pattern(void) { return G.a.pattern_type >= 1 && G.a.pattern_type <= 3; }

static bool pattern(R x, R y) {
  switch (G.a.pattern_type) {
    case 1:
      return dots_hit(x, y);
    case 2:
      return noise2(x * 0.1f, y * 0.1f) * rmax(0.35f, (y - 10) / 280) < 0.2f;
    case 3: {
      R dx = noise2(x * 0.01f, y * 0.01f) * 30;
      return ((int)((x + dx) / (30 * G.a.pattern_scale))) % 2 == 1;
    }
    default:
      return false;
  }
}

static bool pred_pattern(P p, R t) {
  (void)t;
  return pattern(p.x, p.y);
}

// ---- hatching (shade_shape, fill_shape, patternshade_shape)

typedef struct {
  int kind;  // 0 shade, 1 fill, 2 pattern
  const Poly *set;
  int nset;
  Poly carve;
  R bx, by, bw, bh, step, dy, i, iend;
  LineFn fn;
  void *ctx;
} Hatch;

static NOINLINE bool hatch_init(Hatch *h, int kind, const Poly *set, int nset, R step, R dx, R dy,
                       LineFn fn, void *ctx) {
  BB b = set[0].bb;
  for (int k = 1; k < nset; k++) {
    bb_union(&b, &set[k].bb);
  }
  h->kind = kind;
  h->set = set;
  h->nset = nset;
  h->step = step;
  h->dy = dy;
  h->fn = fn;
  h->ctx = ctx;
  h->bx = b.x0 - step;
  h->by = b.y0 - step;
  h->bw = (b.x1 - b.x0) + step * 2;
  h->bh = (b.y1 - b.y0) + step * 2;
  if (kind == 0) {
    h->i = -h->bh;
    h->iend = h->bw;
    P *c = pal(set[0].n);
    if (!c) {
      return false;
    }
    for (int k = 0; k < set[0].n; k++) {
      c[k] = pt(set[0].p[k].x - dx, set[0].p[k].y - dy);
    }
    poly_set(&h->carve, c, set[0].n);
  } else if (kind == 1) {
    h->i = 0;
    h->iend = h->bw + h->bh / 2;
  } else {
    h->i = -h->bh / 2;
    h->iend = h->bw;
  }
  return true;
}

// one hatch line; false when there are none left
static bool hatch_unit(Hatch *h) {
  if (!(h->i < h->iend)) {
    return false;
  }
  R i = h->i;
  h->i += h->step;
  P line[2];
  line[0] = pt(h->bx + i, h->by);
  if (h->kind == 0) {
    line[1] = pt(h->bx + i + h->bh, h->by + h->bh);
  } else if (h->kind == 1) {
    line[1] = pt(h->bx + i - h->bh / 2, h->by + h->bh);
  } else {
    line[1] = pt(h->bx + i + h->bh / 2, h->by + h->bh);
  }
  uint32_t mk = A_lo;
  Pieces pc = clip_split(line, 2, h->set, h->nset);
  P *hp = pc.base;
  for (int k = 0; k < pc.count; k++) {
    int len, lab;
    P *q = piece_next(&hp, &len, &lab);
    if (!lab) {
      continue;
    }
    if (h->kind == 1) {
      h->fn(q, len, h->ctx);
    } else if (h->kind == 0) {
      uint32_t m2 = A_lo;
      Pieces p2 = clip_split(q, len, &h->carve, 1);
      P *h2 = p2.base;
      for (int k2 = 0; k2 < p2.count; k2++) {
        int l2, b2;
        P *q2 = piece_next(&h2, &l2, &b2);
        if (b2) {
          continue;
        }
        R s = rnd() * 0.5f;
        if (l2 >= 2) {
          if (h->dy > 0) {
            q2[0] = plerp(q2[0], q2[1], s);
          } else {
            q2[1] = plerp(q2[1], q2[0], s);
          }
        }
        h->fn(q2, l2, h->ctx);
      }
      A_lo = m2;
    } else {
      uint32_t m2 = A_lo;
      int nr;
      P *rs = resample(q, len, 2, &nr);
      if (rs) {
        Pieces p3 = binclip_split(rs, nr, pred_pattern);
        P *h3 = p3.base;
        for (int k3 = 0; k3 < p3.count; k3++) {
          int l3, b3;
          P *q3 = piece_next(&h3, &l3, &b3);
          if (b3) {
            h->fn(q3, l3, h->ctx);
          }
        }
      }
      A_lo = m2;
    }
  }
  A_lo = mk;
  return true;
}

// ---- vein_shape

typedef struct {
  const Poly *poly;
  int left;
  LineFn fn;
  void *ctx;
} Veins;

static void vein_line(const BB *b, P *o) {
  R x = b->x0 + rnd() * (b->x1 - b->x0);
  R y = b->y0 + rnd() * (b->y1 - b->y0);
  o[0] = pt(x, y);
  for (int j = 0; j < 15; j++) {
    R dx = (noise3(x * 0.1f, y * 0.1f, 7) - 0.5f) * 4;
    R dy = (noise3(x * 0.1f, y * 0.1f, 6) - 0.5f) * 4;
    x += dx;
    y += dy;
    o[j + 1] = pt(x, y);
  }
}

static bool veins_unit(Veins *v) {
  if (v->left <= 0) {
    return false;
  }
  v->left--;
  uint32_t mk = A_lo;
  P *o = pal(16);
  if (o) {
    vein_line(&v->poly->bb, o);
    Pieces pc = clip_split(o, 16, v->poly, 1);
    P *h = pc.base;
    for (int k = 0; k < pc.count; k++) {
      int len, lab;
      P *q = piece_next(&h, &len, &lab);
      if (lab) {
        v->fn(q, len, v->ctx);
      }
    }
  }
  A_lo = mk;
  return true;
}

// ---- fins

enum {
  FF_D0, FF_D1, FF_W0, FF_W1, FF_P0, FF_P1, FF_A0, FF_A1,
  FF_T0, FF_T1, FF_T2, FF_T3, FF_T4, FF_T5, FF_F5
};

static inline R sqrt_sin(R t) { return rsqrt(rsin(t * PI_F)); }

static R finfunc(int f, R t) {
  const Params *a = &G.a;
  switch (f) {
    case FF_D0:
      return (0.3f + noise2(t * 3, 0) * 0.7f) * a->dorsal_length * sqrt_sin(t);
    case FF_D1:
      return a->dorsal_length * ((t - 1) * (t - 1) * 0.5f + (1 - t) * 0.5f);
    case FF_W0:
      return (40 + (20 + noise2(t * 3, 0) * 70) * sqrt_sin(t)) / 130 * a->wing_length;
    case FF_W1:
      return a->wing_length * (1 - t * 0.95f);
    case FF_P0:
      return (10 + (15 + noise2(t * 3, 0) * 60) * sqrt_sin(t)) / 85 * a->pelvic_length;
    case FF_P1:
      return (t * 0.5f + 0.5f) * a->pelvic_length;
    case FF_A0:
      return (10 + (10 + noise2(t * 3, 0) * 30) * sqrt_sin(t)) / 50 * a->anal_length;
    case FF_A1:
      return a->anal_length * (t * t * 0.8f + 0.2f);
    case FF_T0:
      return (75 - (10 + noise2(t * 3, 0) * 10) * rsin(3 * t * PI_F - PI_F)) / 75 * a->tail_length;
    case FF_T1:
      return a->tail_length * (rsin(t * PI_F) * 0.5f + 0.5f);
    case FF_T2:
      return (rabs(rcos(PI_F * t)) * 0.8f + 0.2f) * a->tail_length;
    case FF_T3:
      return (1 - rsin(t * PI_F) * 0.3f) * a->tail_length;
    case FF_T4:
      return (1 - rsin(t * PI_F) * 0.6f) * (1 - t * 0.45f) * a->tail_length;
    case FF_T5:
      return (1 - rpow(rmax(0, rsin(t * PI_F)), 0.4f) * 0.55f) * a->tail_length;
    case FF_F5:
      return (0.3f + noise2(t * 3, 0) * 0.7f) * a->dorsal_length * 0.6f * sqrt_sin(t);
  }
  return 0;
}

static void fin_angles(const P *c, int n, R *angs) {
  for (int i = 0; i < n; i++) {
    if (i == 0) {
      angs[i] = ratan2(c[1].y - c[0].y, c[1].x - c[0].x) - HPI_F;
    } else if (i == n - 1) {
      angs[i] = ratan2(c[i].y - c[i - 1].y, c[i].x - c[i - 1].x) - HPI_F;
    } else {
      R a0 = ratan2(c[i - 1].y - c[i].y, c[i - 1].x - c[i].x);
      R a1 = ratan2(c[i + 1].y - c[i].y, c[i + 1].x - c[i].x);
      while (a1 > a0) {
        a1 -= TAU_F;
      }
      a1 += TAU_F;
      angs[i] = (a0 + a1) / 2;
    }
  }
}

// where to keep a contour for the whole generation (NULL: don't)
typedef struct {
  Poly *g;
  R dx, dy;
} Keep;

// contour = a + reverse(b), simplified, stored for the whole generation
static NOINLINE void store_contour(const Keep *kp, const P *a, int na, const P *b, int nb) {
  uint32_t mk = A_lo;
  int n = na + nb;
  P *t = pal(n);
  if (!t) {
    return;
  }
  for (int i = 0; i < na; i++) {
    t[i] = pt(a[i].x + kp->dx, a[i].y + kp->dy);
  }
  for (int i = 0; i < nb; i++) {
    t[na + i] = pt(b[nb - 1 - i].x + kp->dx, b[nb - 1 - i].y + kp->dy);
  }
  n = dp_simplify(t, n, 0.8f);  // model units; ~0.3 px on screen
  P *p = (P *)ahi((uint32_t)n * sizeof(P));
  if (p) {
    memcpy(p, t, (size_t)n * sizeof(P));
  }
  A_lo = mk;
  if (!p) {
    return;
  }
  poly_set(kp->g, p, n);
  poly_index(kp->g, true);
}

static NOINLINE void fin_a(const P *curve, int n, R ang0, R ang1, int func, bool clip_root, R cv0,
                  R cv1, R soft, const Chain *ch, const Keep *keep) {
  if (n < 2) {
    return;
  }
  uint32_t mk = A_lo;
  R *angs = (R *)alo((uint32_t)n * sizeof(R));
  P *out0 = pal(n);
  if (!angs || !out0) {
    A_lo = mk;
    return;
  }
  fin_angles(curve, n, angs);
  int n0 = 0, n2 = 0, n3 = 0;
  P *out2 = NULL, *out3 = NULL;
  for (int i = 0; i < n; i++) {
    R t = (R)i / (R)(n - 1);
    R a = angs[i] + rlerp(ang0, ang1, t);
    R w = finfunc(func, t);
    P seg[2] = {curve[i], pt(curve[i].x + rcos(a) * w, curve[i].y + rsin(a) * w)};
    uint32_t mr = A_lo;
    int np;
    P *p = resample(seg, 2, 3, &np);
    if (!p || np < 2) {
      A_lo = mk;
      return;
    }
    R cv = rlerp(cv0, cv1, t);
    R cvx = cv != 0 ? rcos(a - HPI_F) * cv : 0, cvy = cv != 0 ? rsin(a - HPI_F) * cv : 0;
    for (int j = 0; j < np; j++) {
      R s = (R)j / (R)(np - 1);
      R ss = rsqrt(s) * soft;
      R sv = cv != 0 ? rsin(s * PI_F) : 0;
      R x = p[j].x, y = p[j].y;
      p[j].x += noise3(x * 0.1f, y * 0.1f, 3) * ss + cvx * sv;
      p[j].y += noise3(x * 0.1f, y * 0.1f, 4) * ss + cvy * sv;
    }
    if (i == 0) {
      out2 = p;
      n2 = np;
    } else if (i == n - 1) {
      reverse_pts(p, np);
      out3 = p;
      n3 = np;
    } else {
      out0[n0++] = p[np - 1];
      int st = clip_root ? (int)(rnd() * 4) : 0;
      int en = (int)((R)np * (rnd() * 0.5f + 0.5f));
      if (en < 2) en = 2;
      if (en > np) en = np;
      if (st < en) {
        chain_from(p + st, en - st, ch, 0);
      }
      A_lo = mr;
    }
  }
  int nr;
  P *o0 = resample(out0, n0, 3, &nr);
  int no = n2 + nr + n3;
  P *o = pal(no);
  if (!o || (n0 > 0 && !o0)) {
    A_lo = mk;
    return;
  }
  for (int j = 0; j < nr; j++) {
    R d = (noise2(o0[j].x * 0.1f, o0[j].y * 0.1f) * 6 - 3) * (soft / 10);
    o0[j].x += d;
    o0[j].y += d;
  }
  memcpy(o, out2, (size_t)n2 * sizeof(P));
  if (nr) memcpy(o + n2, o0, (size_t)nr * sizeof(P));
  memcpy(o + n2 + nr, out3, (size_t)n3 * sizeof(P));
  chain_from(o, no, ch, 0);
  if (keep) {
    store_contour(keep, o, no, curve, n);
  }
  A_lo = mk;
}

static NOINLINE void fin_b(const P *curve, int n, R ang0, R ang1, int func, R dark, const Chain *ch,
                  const Keep *keep) {
  if (n < 2) {
    return;
  }
  uint32_t mk = A_lo;
  R *angs = (R *)alo((uint32_t)n * sizeof(R));
  P *Q = pal(4 * n);
  P *arcs = pal(10 * (n - 1));
  Poly *qp = (Poly *)alo((uint32_t)n * sizeof(Poly));
  P *line = pal(8);
  if (!angs || !Q || !arcs || !qp || !line) {
    A_lo = mk;
    return;
  }
  fin_angles(curve, n, angs);
  for (int i = 0; i < n; i++) {
    R t = (R)i / (R)(n - 1);
    R a = angs[i] + rlerp(ang0, ang1, t);
    R w = finfunc(func, t);
    P c = curve[i];
    R x1 = c.x + rcos(a) * w, y1 = c.y + rsin(a) * w;
    R cm = rcos(a - HPI_F), sm = rsin(a - HPI_F), cp = rcos(a + HPI_F), sp = rsin(a + HPI_F);
    Q[4 * i + 0] = pt(c.x + 1.8f * cm, c.y + 1.8f * sm);
    Q[4 * i + 1] = pt(x1 + 0.5f * cm, y1 + 0.5f * sm);
    Q[4 * i + 2] = pt(x1 + 0.5f * cp, y1 + 0.5f * sp);
    Q[4 * i + 3] = pt(c.x + 1.8f * cp, c.y + 1.8f * sp);
  }
  for (int i = 0; i < n - 1; i++) {
    P a0 = Q[4 * i + 2], q0 = Q[4 * i + 3], p1 = Q[4 * (i + 1)], a1 = Q[4 * (i + 1) + 1];
    P b = plerp(a0, q0, 0.1f), c = plerp(a1, p1, 0.1f);
    R ang = ratan2(c.y - b.y, c.x - b.x);
    R ca = rcos(ang + HPI_F), sa = rsin(ang + HPI_F);
    P *o = arcs + 10 * i;
    for (int j = 0; j < 10; j++) {
      R t = (R)j / 9.f;
      R d = rsin(t * PI_F) * 2;
      P l = plerp(b, c, t);
      o[j] = pt(l.x + ca * d, l.y + sa * d);
    }
    chain_from(o, 10, ch, 0);
    int m = (int)(rmin(rdist(a0, q0), rdist(a1, p1)) / 10 * dark);
    P e = plerp(curve[i], curve[i + 1], 0.5f);
    for (int k = 0; k < m; k++) {
      R s = (R)k / (R)m * 0.7f;
      for (int j = 1; j < 9; j++) {
        line[j - 1] = plerp(o[j], e, s);
      }
      chain_from(line, 8, ch, 0);
    }
  }
  chain_from(Q, 4, ch, 0);
  for (int i = 1; i < n; i++) {
    poly_set(&qp[i - 1], Q + 4 * (i - 1), 4);
    uint32_t m2 = A_lo;
    Pieces pc = clip_split(Q + 4 * i, 4, qp, i);
    P *h = pc.base;
    for (int k = 0; k < pc.count; k++) {
      int len, lab;
      P *q = piece_next(&h, &len, &lab);
      if (!lab) {
        chain_from(q, len, ch, 0);
      }
    }
    A_lo = m2;
  }
  if (keep) {
    store_contour(keep, arcs, 10 * (n - 1), curve, n);
  }
  A_lo = mk;
}

static NOINLINE void finlet(const P *curve, int n, R h, const Chain *ch, const Keep *keep) {
  if (n < 2) {
    return;
  }
  uint32_t mk = A_lo;
  R *angs = (R *)alo((uint32_t)n * sizeof(R));
  P *out0 = pal(n);
  if (!angs || !out0) {
    A_lo = mk;
    return;
  }
  fin_angles(curve, n, angs);
  for (int i = 0; i < n; i++) {
    R t = (R)i / (R)(n - 1);
    R w = ((i + 1) % 3) ? 0 : h;
    w *= 1 - t * 0.5f;
    out0[i] = pt(curve[i].x + rcos(angs[i]) * w, curve[i].y + rsin(angs[i]) * w);
  }
  int nr;
  P *o = resample(out0, n, 2, &nr);
  P *f = pal(nr + 1);
  if (!o || !f) {
    A_lo = mk;
    return;
  }
  for (int j = 0; j < nr; j++) {
    R d = noise2(o[j].x * 0.1f, o[j].y * 0.1f) * 2 - 3;
    f[j] = pt(o[j].x + d, o[j].y + d);
  }
  f[nr] = curve[n - 1];
  chain_from(f, nr + 1, ch, 0);
  if (keep) {
    store_contour(keep, f, nr + 1, curve, n);
  }
  A_lo = mk;
}

static bool pred_sin(P p, R t) {
  (void)p;
  R r = rnd();
  return t == t && r < rsin(t * PI_F);
}

static NOINLINE void fin_adipose(const P *curve, int n, R dx, R dy, R r, const Chain *ch,
                        const Keep *keep) {
  if (n < 2) {
    return;
  }
  uint32_t mk = A_lo;
  P m = curve[n / 2];
  R x = m.x + dx, y = m.y + dy;
  P p1 = curve[0], p2 = curve[n - 1];
  R a1 = racos(r / rdist(pt(x, y), p1)), a2 = racos(r / rdist(pt(x, y), p2));
  R a01 = ratan2(p1.y - y, p1.x - x) + a1;
  R a02 = ratan2(p2.y - y, p2.x - x) - a2;
  a02 -= TAU_F;
  while (a02 < a01) {
    a02 += TAU_F;
  }
  P *arc = pal(22);
  if (!arc) {
    return;
  }
  arc[0] = p1;
  for (int i = 0; i < 20; i++) {
    R a = rlerp(a01, a02, (R)i / 19.f);
    arc[i + 1] = pt(x + rcos(a) * r, y + rsin(a) * r);
  }
  arc[21] = p2;
  int nr;
  P *o = resample(arc, 22, 3, &nr);
  P *cc = pal(nr + n);
  P *sh = pal(nr);
  if (!o || !cc || !sh) {
    A_lo = mk;
    return;
  }
  for (int i = 0; i < nr; i++) {
    R s = rsin((R)i / (R)(nr - 1) * PI_F);
    R d = (noise2(o[i].x * 0.01f, o[i].y * 0.01f) - 0.5f) * s * 50;
    o[i].x += d;
    o[i].y += d;
  }
  for (int i = 0; i < nr; i++) {
    cc[i] = o[i];
    sh[i] = pt(o[i].x, o[i].y + 4);
  }
  for (int i = 0; i < n; i++) {
    cc[nr + i] = curve[n - 1 - i];
  }
  Poly pcc;
  poly_set(&pcc, cc, nr + n);
  Pieces pc = clip_split(sh, nr, &pcc, 1);
  P *h = pc.base;
  for (int k = 0; k < pc.count; k++) {
    int len, lab;
    P *q = piece_next(&h, &len, &lab);
    if (!lab) {
      continue;
    }
    uint32_t m2 = A_lo;
    Pieces p2 = binclip_split(q, len, pred_sin);
    P *h2 = p2.base;
    for (int k2 = 0; k2 < p2.count; k2++) {
      int l2, b2;
      P *q2 = piece_next(&h2, &l2, &b2);
      if (b2) {
        chain_from(q2, l2, ch, 0);
      }
    }
    A_lo = m2;
  }
  chain_from(o, nr, ch, 0);
  if (keep) {
    store_contour(keep, o, nr, curve, n);
  }
  A_lo = mk;
}

// ---- head

static NOINLINE P *barbel(P s, int n, R ang, R dd, int *on) {
  *on = 0;
  if (n < 2) {
    return NULL;
  }
  P *curve = pal(n + 1);
  P *o = pal(2 * n - 1);
  if (!curve || !o) {
    return NULL;
  }
  R x = s.x, y = s.y;
  curve[0] = s;
  R sd = rnd() * TAU_F, ar = 1;
  for (int i = 0; i < n; i++) {
    x += rcos(ang) * dd;
    y += rsin(ang) * dd;
    ang += (noise2((R)i * 0.1f, sd) - 0.5f) * ar;
    ar *= ((R)i < (R)n * 0.5f) ? 1.02f : 0.92f;
    curve[i + 1] = pt(x, y);
  }
  for (int i = 0; i < n - 1; i++) {
    R t = (R)i / (R)(n - 1);
    R w = 1.5f * (1 - t);
    P b = curve[i], c = curve[i + 1];
    R a1 = ratan2(c.y - b.y, c.x - b.x), a2;
    if (i > 0) {
      R a0 = ratan2(curve[i - 1].y - b.y, curve[i - 1].x - b.x);
      a1 -= TAU_F;
      while (a1 < a0) {
        a1 += TAU_F;
      }
      a2 = (a0 + a1) / 2;
    } else {
      a2 = a1 - HPI_F;
    }
    R ca = rcos(a2), sa = rsin(a2);
    o[i] = pt(b.x + ca * w, b.y + sa * w);
    o[2 * n - 2 - i] = pt(b.x - ca * w, b.y - sa * w);
  }
  o[n - 1] = curve[n];
  *on = 2 * n - 1;
  return o;
}

static NOINLINE P *fish_lip(P a, P b, R w, int *on) {
  R x0 = a.x + rnd() * 0.001f - 0.0005f;
  R y0 = a.y + rnd() * 0.001f - 0.0005f;
  R x1 = b.x + rnd() * 0.001f - 0.0005f;
  R y1 = b.y + rnd() * 0.001f - 0.0005f;
  R h = rdist(pt(x0, y0), pt(x1, y1));
  R a0 = ratan2(y1 - y0, x1 - x0);
  R ang = racos(w / h);
  R dx = rcos(a0 + HPI_F) * 0.5f, dy = rsin(a0 + HPI_F) * 0.5f;
  P o[12];
  o[0] = pt(x0 - dx, y0 - dy);
  for (int i = 0; i < 10; i++) {
    R an = rlerp(ang, TAU_F - ang, (R)i / 9.f) + a0;
    o[i + 1] = pt(-rcos(an) * w + x1, -rsin(an) * w + y1);
  }
  o[11] = pt(x0 + dx, y0 + dy);
  P *r = resample(o, 12, 2.5f, on);
  if (!r) {
    return NULL;
  }
  for (int i = 0; i < *on; i++) {
    R x = r[i].x, y = r[i].y;
    r[i].x += noise3(x * 0.05f, y * 0.05f, 1) * 2 - 1;
    r[i].y += noise3(x * 0.05f, y * 0.05f, 2) * 2 - 1;
  }
  return r;
}

static NOINLINE void fish_teeth(P p0, P p1, R h, R dir, R sep, const Chain *ch) {
  int n = (int)(rdist(p0, p1) / sep);
  if (n < 2) {
    n = 2;
  }
  R ang = ratan2(p1.y - p0.y, p1.x - p0.x);
  R ca = rcos(ang), sa = rsin(ang);
  R cb = rcos(ang + dir * HPI_F), sb = rsin(ang + dir * HPI_F);
  R cg = rcos(ang + dir * (HPI_F + 0.15f)), sg = rsin(ang + dir * (HPI_F + 0.15f));
  P l[5];
  for (int i = 0; i < n; i++) {
    R t = (R)i / (R)(n - 1);
    P a = plerp(p0, p1, t);
    R w = h * t;
    P b = pt(a.x + cb * w, a.y + sb * w);
    P c = pt(a.x + ca, a.y + sa);
    P d = pt(a.x - ca, a.y - sa);
    l[0] = c;
    l[1] = plerp(c, b, 0.7f);
    l[2] = pt(a.x + cg * w, a.y + sg * w);
    l[3] = plerp(d, b, 0.7f);
    l[4] = d;
    chain_from(l, 5, ch, 0);
  }
}

static NOINLINE void eye_a(R ex, R ey, R rad, P *eye0, const Chain *ch) {
  uint32_t mk = A_lo;
  P *eye1 = pal(20), *eye2 = pal(20);
  if (!eye1 || !eye2) {
    return;
  }
  int n1 = 0;
  for (int i = 0; i < 20; i++) {
    R t = (R)i / 19.f;
    R a = t * TAU_F + PI_F / 4 * 3;
    R c = rcos(a), s = rsin(a);
    eye0[i] = pt(ex + c * rad, ey + s * rad);
    if (t > 0.5f) {
      eye1[n1++] = pt(ex + c * rad * 0.8f, ey + s * rad * 0.8f);
    }
    eye2[i] = pt(ex + c * rad * 0.4f - 0.75f, ey + s * rad * 0.4f - 0.75f);
  }
  chain_from(eye0, 20, ch, 0);
  chain_from(eye1, n1, ch, 0);
  chain_from(eye2, 20, ch, 0);
  Poly pe2;
  poly_set(&pe2, eye2, 20);
  Hatch h;
  if (hatch_init(&h, 0, &pe2, 1, 2.7f, 10, 10, chain_fn, (void *)ch)) {
    while (hatch_unit(&h)) {
    }
  }
  A_lo = mk;
}

static NOINLINE void eye_b(R ex, R ey, R rad, P *eye0, const Chain *ch) {
  uint32_t mk = A_lo;
  P *eye2 = pal(20), *arc = pal(20);
  if (!eye2 || !arc) {
    return;
  }
  for (int i = 0; i < 20; i++) {
    R a = (R)i / 19.f * TAU_F + E_F;
    R c = rcos(a), s = rsin(a);
    eye0[i] = pt(ex + c * rad, ey + s * rad);
    eye2[i] = pt(ex + c * rad * 0.4f, ey + s * rad * 0.4f);
  }
  P tr[3] = {
      pt(ex + rcos(-PI_F * 3 / 4) * rad * 0.9f, ey + rsin(-PI_F * 3 / 4) * rad * 0.9f),
      pt(ex + 1, ey + 1),
      pt(ex + rcos(-PI_F * 11 / 12) * rad * 0.9f, ey + rsin(-PI_F * 11 / 12) * rad * 0.9f),
  };
  int nt;
  P *trig = resample(tr, 3, 3, &nt);
  if (!trig) {
    A_lo = mk;
    return;
  }
  for (int j = 0; j < nt; j++) {
    R x = trig[j].x, y = trig[j].y;
    x += noise3(x * 0.1f, y * 0.1f, 22) * 4 - 2;
    y += noise3(x * 0.1f, y * 0.1f, 33) * 4 - 2;
    trig[j] = pt(x, y);
  }
  // (the polygons and hatch state live in the pool, not on the stack)
  Poly *ptrig = (Poly *)alo_try(2 * sizeof(Poly) + sizeof(Hatch));
  if (!ptrig) {
    A_lo = mk;
    return;
  }
  Poly *pe2 = ptrig + 1;
  Hatch *h = (Hatch *)(ptrig + 2);
  poly_set(ptrig, trig, nt);
  Chain *c2 = chain_prepend(ptrig, 0, ch);
  if (!c2) {
    A_lo = mk;
    return;
  }
  chain_from(eye0, 20, ch, 0);
  int m = (int)(rad * 0.6f / 2);
  for (int i = 0; i < m; i++) {
    R r = rad - (R)i * 2;
    for (int j = 0; j < 20; j++) {
      R a = rlerp(PI_F * 7 / 8, PI_F * 13 / 8, (R)j / 19.f);
      arc[j] = pt(ex + rcos(a) * r, ey + rsin(a) * r);
    }
    chain_from(arc, 20, c2, 0);
  }
  chain_from(eye2, 20, c2, 0);
  poly_set(pe2, eye2, 20);
  if (hatch_init(h, 1, pe2, 1, 1.5f, 0, 0, chain_fn, c2)) {
    while (hatch_unit(h)) {
    }
  }
  A_lo = mk;
}

typedef struct {
  bool found;
  P mid;
} FirstPiece;

static void first_piece_term(const P *p, int n, void *ctx) {
  FirstPiece *f = (FirstPiece *)ctx;
  if (!f->found && n > 0) {
    f->found = true;
    f->mid = p[n / 2];
  }
}

// run the jaw lines (outline o + veins clipped to o) through a chain
static NOINLINE void jaw_lines(const P *jaw, const Poly *pjo, const Chain *ch, const FirstPiece *stop) {
  chain_from(jaw, 10, ch, 0);
  for (int k = 0; k < 5 && !(stop && stop->found); k++) {
    uint32_t mk = A_lo;
    Pieces pc = clip_split(jaw + 10 + 16 * k, 16, pjo, 1);
    P *h = pc.base;
    for (int i = 0; i < pc.count && !(stop && stop->found); i++) {
      int len, lab;
      P *q = piece_next(&h, &len, &lab);
      if (lab) {
        chain_from(q, len, ch, 0);
      }
    }
    A_lo = mk;
  }
}

// The head runs as several work units: head_begin() draws the outline,
// eye, lips and teeth; head_unit() then draws one line of shading or one
// texture vein per call; head_end() adds barbels and the jaw. The state
// lives in the arena in between.

typedef struct {
  Poly outline, peye, plip0, plip1, pjo, pbb0, pb1, pb2;
  Hatch h;
  Veins v;
  Step s_le[2];
  Chain ch_le;
  P *hc0, *hc1, *hc2, *jaw, *lip1;
  int nl1;
  P jp0;
  Poly *keep_cf;
  uint32_t mk;
  // from head_geom() to head_draw()
  Step s_out, s_eye;
  Chain ch_eye, ch_inl;
  P *ol, *il, *eye0;
  R ex, ey, es;
  P jp1;
  bool textures;
} HeadState;

static HeadState *s_head;  // the head in progress

#define outline (HP->outline)
#define peye (HP->peye)
#define plip0 (HP->plip0)
#define plip1 (HP->plip1)
#define pjo (HP->pjo)
#define pbb0 (HP->pbb0)
#define pb1 (HP->pb1)
#define pb2 (HP->pb2)

// textures: draw the shading and veins (the first pass, which only measures
// the extent of the fish, leaves them out: they stay inside the outline)
// The head is drawn in two calls so that head_geom()'s big frame (all the
// geometry) is gone before head_draw() makes the deep drawing calls: the
// generator's stack is sized by its deepest path.
static NOINLINE bool head_geom(R x0, R y0, P p1, P p2, Poly *keep_cf, bool textures) {
  const Params *A = &G.a;
  R x1 = p1.x, y1 = p1.y, x2 = p2.x, y2 = p2.y;
  uint32_t mk = A_lo;
  const int n = 20;
  HeadState *HP = (HeadState *)alo(sizeof(HeadState));
  P *hc0 = pal(n), *hc1 = pal(n), *hc2 = pal(n - 2);
  P *ol = pal(3 * n - 2), *il = pal(20), *eye0 = pal(20), *jaw = pal(10 + 5 * 16);
  if (!hc0 || !hc1 || !hc2 || !ol || !il || !eye0 || !jaw || !HP) {
    A_lo = mk;
    return false;
  }
  memset(HP, 0, sizeof(HeadState));
  HP->mk = mk;
  s_head = HP;
  for (int i = 0; i < n; i++) {
    R t = (R)i / (R)(n - 1), a = HPI_F * t, f = 1.01f - t;
    R x = x1 - spow(rcos(a), 1.5f) * (x1 - x0);
    R y = y0 - spow(rsin(a), 1.5f) * (y0 - y1);
    R dx = (noise3(x * 0.01f, y * 0.01f, 9) * 40 - 20) * f;
    R dy = (noise3(x * 0.01f, y * 0.01f, 8) * 40 - 20) * f;
    hc0[i] = pt(x + dx, y + dy);
  }
  for (int i = 0; i < n; i++) {
    R t = (R)i / (R)(n - 1), a = HPI_F * t, f = 1.01f - t;
    R x = x2 - spow(rcos(a), 0.8f) * (x2 - x0);
    R y = y0 + spow(rsin(a), 1.5f) * (y2 - y0);
    R dx = (noise3(x * 0.01f, y * 0.01f, 9) * 40 - 20) * f;
    R dy = (noise3(x * 0.01f, y * 0.01f, 8) * 40 - 20) * f;
    hc1[n - 1 - i] = pt(x + dx, y + dy);
  }
  R ang = ratan2(y2 - y1, x2 - x1);
  R cn = rcos(ang - HPI_F), sn = rsin(ang - HPI_F);
  for (int i = 1; i < n - 1; i++) {
    R t = (R)i / (R)(n - 1);
    P p = plerp(p1, p2, t);
    R s = spow(rsin(t * PI_F), 0.5f);
    R r = noise3(t * 2, 1.2f, 0) * s * 20;
    hc2[i - 1] = pt(p.x + cn * r, p.y + sn * r);
  }
  memcpy(ol, hc0, n * sizeof(P));
  memcpy(ol + n, hc2, (n - 2) * sizeof(P));
  memcpy(ol + 2 * n - 2, hc1, n * sizeof(P));
  poly_set(&outline, ol, 3 * n - 2);

  // inline: curve2.slice(6) + curve1.slice(0,10), first 20 points
  for (int i = 0; i < 12; i++) il[i] = hc2[6 + i];
  for (int i = 0; i < 8; i++) il[12 + i] = hc1[i];
  for (int i = 0; i < 20; i++) {
    R sv = rsin((R)i / 19.f * PI_F);
    il[i] = plerp(il[i], hc0[i], sv * sv * 0.1f + 0.12f);
  }
  R dix = (x0 - il[19].x) * 0.3f, diy = (y0 - il[19].y) * 0.2f;
  for (int i = 0; i < 20; i++) {
    il[i].x += dix;
    il[i].y += diy;
  }

  R ex = x0 * 0.475f + x1 * 0.375f + x2 * 0.15f;
  R ey = y0 * 0.475f + y1 * 0.375f + y2 * 0.15f;
  R es = A->eye_size;
  R d0 = rsqrt(seg_d2(pt(ex, ey), pt(x0, y0), pt(x1, y1)));
  R d1 = rsqrt(seg_d2(pt(ex, ey), pt(x0, y0), pt(x2, y2)));
  if (d0 < es && d1 < es) {
    es = rmin(d0, d1);
  } else if (d0 < es) {
    R an = ratan2(y1 - y0, x1 - x0) + HPI_F;
    ex = x0 * 0.5f + x1 * 0.5f + rcos(an) * es;
    ey = y0 * 0.5f + y1 * 0.5f + rsin(an) * es;
  }

  P jp0 = hc1[18 - A->mouth_size];
  R jl = rdist(jp0, hc1[18]) * A->jaw_size;
  R ja = ratan2(hc1[18].y - jp0.y, hc1[18].x - jp0.x) -
         ((R)A->has_teeth * 0.5f + 0.5f) * A->jaw_open * PI_F / 4;
  P jp1 = pt(jp0.x + rcos(ja) * jl, jp0.y + rsin(ja) * jl);

  HP->s_out = (Step){&outline, 1, 1};
  HP->ch_eye = (Chain){&HP->s_out, 1, NULL, NULL};
  HP->s_eye = (Step){&peye, 1, 0};
  HP->ch_inl = (Chain){&HP->s_eye, 1, NULL, NULL};
  HP->ol = ol;
  HP->il = il;
  HP->eye0 = eye0;
  HP->ex = ex;
  HP->ey = ey;
  HP->es = es;
  HP->jp0 = jp0;
  HP->jp1 = jp1;
  HP->hc0 = hc0;
  HP->hc1 = hc1;
  HP->hc2 = hc2;
  HP->jaw = jaw;
  HP->keep_cf = keep_cf;
  HP->textures = textures;
  return true;
}

static NOINLINE bool head_draw(void) {
  HeadState *HP = s_head;
  const Params *A = &G.a;
  const int n = 20;
  P *ol = HP->ol, *jaw = HP->jaw, *hc1 = HP->hc1;
  P jp0 = HP->jp0, jp1 = HP->jp1;
  uint32_t mk = HP->mk;
  if (A->eye_type) {
    eye_b(HP->ex, HP->ey, HP->es, HP->eye0, &HP->ch_eye);
  } else {
    eye_a(HP->ex, HP->ey, HP->es, HP->eye0, &HP->ch_eye);
  }
  poly_set(&peye, HP->eye0, 20);
  chain_from(HP->il, 20, &HP->ch_inl, 0);

  int nl0, nl1;
  P *lip0 = fish_lip(jp0, hc1[18], 3, &nl0);
  P *lip1 = fish_lip(jp0, jp1, 3, &nl1);
  if (!lip0 || !lip1) {
    s_head = NULL;
    A_lo = mk;
    return false;
  }
  poly_set(&plip0, lip0, nl0);
  poly_set(&plip1, lip1, nl1);

  // jaw: its outline now, its 5 veins' random walks now, clipping later
  {
    P q0 = hc1[15 - A->mouth_size];
    R jang = ratan2(jp1.y - q0.y, jp1.x - q0.x);
    R jd = rdist(q0, jp1);
    R cj = rcos(jang - HPI_F), sj = rsin(jang - HPI_F);
    for (int i = 0; i < 10; i++) {
      R t = (R)i / 9.f, s = rsin(t * PI_F), w = s * jd / 20;
      P p = plerp(jp1, q0, t);
      P q = pt(p.x + cj * w, p.y + sj * w);
      jaw[i] = pt(q.x + (noise3(q.x * 0.01f, q.y * 0.01f, 1) - 0.5f) * 4 * s,
                  q.y + (noise3(q.x * 0.01f, q.y * 0.01f, 4) - 0.5f) * 4 * s);
    }
  }
  poly_set(&pjo, jaw, 10);
  for (int k = 0; k < 5; k++) {
    vein_line(&pjo.bb, jaw + 10 + 16 * k);
  }

  // (the jaw-line chains reuse the eye's records, done with by now)
  HP->s_out = (Step){&plip0, 1, 0};
  HP->s_eye = (Step){&plip1, 1, 0};
  Chain *ch_l0 = &HP->ch_eye, *ch_l1 = &HP->ch_inl;
  *ch_l0 = (Chain){&HP->s_out, 1, NULL, NULL};
  *ch_l1 = (Chain){&HP->s_eye, 1, NULL, NULL};
  if (A->has_teeth) {
    fish_teeth(jp0, hc1[18], A->teeth_length, -1, A->teeth_space, ch_l0);
    fish_teeth(jp0, jp1, A->teeth_length, 1, A->teeth_space, ch_l1);
  }
  chain_from(ol, 3 * n - 2, ch_l0, 0);  // olines
  chain_from(lip0, nl0, ch_l1, 0);      // lip0s


  HP->s_le[0] = (Step){&plip0, 1, 0};
  HP->s_le[1] = (Step){&peye, 1, 0};
  HP->ch_le = (Chain){HP->s_le, 2, NULL, NULL};
  if (!HP->textures ||
      !hatch_init(&HP->h, 0, &outline, 1, 6, -6, -6, chain_fn, &HP->ch_le)) {
    HP->h.i = HP->h.iend = 0;
  }
  HP->v = (Veins){&outline, HP->textures ? A->head_texture_amount : 0, chain_fn, &HP->ch_le};
  HP->lip1 = lip1;
  HP->nl1 = nl1;
  return true;
}

static NOINLINE bool head_begin(R x0, R y0, P p1, P p2, Poly *keep_cf, bool textures) {
  return head_geom(x0, y0, p1, p2, keep_cf, textures) && head_draw();
}

static bool head_unit(void) {
  return hatch_unit(&s_head->h) || veins_unit(&s_head->v);
}

static NOINLINE void head_end(void) {
  HeadState *HP = s_head;
  const Params *A = &G.a;
  const int n = 20;
  P *hc0 = HP->hc0, *hc1 = HP->hc1, *hc2 = HP->hc2, *jaw = HP->jaw, *lip1 = HP->lip1;
  int nl1 = HP->nl1;
  P jp0 = HP->jp0;
  Poly *keep_cf = HP->keep_cf;
  // the two passes draw different textures; continue both from the same
  // random state so the barbels come out the same
  if (keep_cf) {
    G.jsr_barbel = s_jsr;
  } else {
    s_jsr = G.jsr_barbel;
  }
  int nbb0 = 0;
  P *bb0 = NULL;
  if (A->has_moustache) {
    bb0 = barbel(jp0, A->moustache_length, PI_F * 3 / 4, 1.5f, &nbb0);
  }
  if (bb0) {
    poly_set(&pbb0, bb0, nbb0);
    Step s_bb = {&pbb0, 1, 0};
    Chain ch_bb = {&s_bb, 1, NULL, NULL};
    chain_from(lip1, nl1, &ch_bb, 0);
    emit(bb0, nbb0);
  } else {
    emit(lip1, nl1);
  }
  Step s_jaw[3] = {{&plip1, 1, 0}, {&outline, 1, 0}, {&pbb0, 1, 0}};
  Chain ch_jaw = {s_jaw, (uint8_t)(bb0 ? 3 : 2), NULL, NULL};

  if (A->has_beard) {
    FirstPiece fp = {false, {0, 0}};
    Chain ch_first = {s_jaw, ch_jaw.ns, first_piece_term, &fp};
    jaw_lines(jaw, &pjo, &ch_first, &fp);
    P jpt = fp.found ? fp.mid : hc1[8];
    P *bb[3];
    int nb[3];
    for (int k = 0; k < 3; k++) {
      R an = PI_F * 0.6f + rnd() * 0.4f - 0.2f;
      bb[k] = barbel(jpt, A->beard_length, an, 3, &nb[k]);
      R tx = rnd() * 1 - 0.5f, ty = rnd() * 1 - 0.5f;
      for (int i = 0; bb[k] && i < nb[k]; i++) {
        bb[k][i].x += tx;
        bb[k][i].y += ty;
      }
    }
    if (bb[0] && bb[1] && bb[2]) {
      poly_set(&pb1, bb[0], nb[0]);
      poly_set(&pb2, bb[1], nb[1]);
      Step s_b1 = {&pb1, 1, 0};
      Step s_b21[2] = {{&pb2, 1, 0}, {&pb1, 1, 0}};
      Chain c_b1 = {&s_b1, 1, NULL, NULL}, c_b21 = {s_b21, 2, NULL, NULL};
      emit(bb[0], nb[0]);
      chain_from(bb[1], nb[1], &c_b1, 0);
      chain_from(bb[2], nb[2], &c_b21, 0);
    }
  }
  jaw_lines(jaw, &pjo, &ch_jaw, NULL);

  if (keep_cf) {
    P *c = (P *)ahi(24 * sizeof(P));
    if (c) {
      P e0 = hc0[n - 1];
      c[0] = pt(0, 0);
      c[1] = pt(e0.x, 0);
      c[2] = e0;
      for (int i = 0; i < n - 2; i++) c[3 + i] = hc2[i];
      c[21] = hc1[0];
      c[22] = pt(hc1[0].x, 300);
      c[23] = pt(0, 300);
      poly_set(keep_cf, c, 24);
      poly_index(keep_cf, true);
    }
  }
  A_lo = HP->mk;
  s_head = NULL;
}

#undef outline
#undef peye
#undef plip0
#undef plip1
#undef pjo
#undef pbb0
#undef pb1
#undef pb2

// ---- components (head and fins), replayed in the second pass

// one unit of the head; false when it is finished
static NOINLINE bool comp_head(bool keep) {
  if (!s_head) {
    const Params *A = &G.a;
    P p1 = A->neck_type == 0 ? G.c0[6] : G.c0[5];
    P p2 = A->neck_type == 0 ? G.c1[5] : G.c1[6];
    return head_begin(50 - A->head_length, 150 + A->nose_height, p1, p2,
                      keep ? &G.cf : NULL, !keep);
  }
  if (head_unit()) {
    return true;
  }
  head_end();
  return false;
}

static NOINLINE void comp_f1(bool keep) {
  const Params *A = &G.a;
  uint32_t mk = A_lo;
  P fp = plerp(G.c0[A->wing_start], G.c1[A->wing_end], A->wing_y);
  P cur[10];
  for (int i = 0; i < 10; i++) {
    cur[i] = pt(fp.x, rlerp(fp.y - A->wing_width / 2, fp.y + A->wing_width / 2, (R)i / 9.f));
  }
  R a0, a1, soft, cv;
  int ff;
  if (A->wing_type == 0) {
    a0 = -0.4f + deviate(0.05f);
    a1 = 0.4f + deviate(0.05f);
    soft = 10;
    cv = 0;
    ff = FF_W0;
  } else {
    a0 = 0 + deviate(0.05f);
    a1 = 0.4f + deviate(0.05f);
    soft = 5;
    cv = A->wing_length / 25;
    ff = FF_W1;
  }
  Keep k = {&G.k1, 0, 0};
  int nr;
  if (A->wing_texture_type == 0) {
    P *c = resample(cur, 10, 1.5f, &nr);
    if (c) fin_a(c, nr, a0, a1, ff, true, cv, 0, soft, &G.ch_f1, keep ? &k : NULL);
  } else {
    P *c = resample(cur, 10, 4, &nr);
    if (c) fin_b(c, nr, a0, a1, ff, 0.3f, &G.ch_f1, keep ? &k : NULL);
  }
  A_lo = mk;
}

static NOINLINE void comp_f0(bool keep) {
  const Params *A = &G.a;
  uint32_t mk = A_lo;
  R a0, a1, cv;
  int ff;
  if (A->dorsal_type == 0) {
    a0 = 0.2f + deviate(0.05f);
    a1 = 0.3f + deviate(0.05f);
    cv = 0;
    ff = FF_D0;
  } else {
    a0 = 0.6f + deviate(0.05f);
    a1 = 0.3f + deviate(0.05f);
    cv = A->dorsal_length / 8;
    ff = FF_D1;
  }
  Keep k = {&G.k0, 0, 0};
  const P *sl = G.c0 + A->dorsal_start;
  int ns = A->dorsal_end - A->dorsal_start;
  int nr;
  if (A->dorsal_texture_type == 0) {
    P *c = resample(sl, ns, 5, &nr);
    if (c) fin_a(c, nr, a0, a1, ff, false, cv, 0, 10, &G.ch_f0, keep ? &k : NULL);
  } else {
    P *c = resample(sl, ns, 15, &nr);
    if (c) fin_b(c, nr, a0, a1, ff, 1, &G.ch_f0, keep ? &k : NULL);
  }
  A_lo = mk;
}

// reverse(curve1.slice(s, e)), resampled
static P *rev_slice_c1(int s, int e, R step, int *nr) {
  *nr = 0;
  if (e > 32) e = 32;
  int ns = e - s;
  if (ns <= 0) {
    return NULL;
  }
  P *t = pal(ns);
  if (!t) {
    return NULL;
  }
  for (int i = 0; i < ns; i++) {
    t[i] = G.c1[e - 1 - i];
  }
  return resample(t, ns, step, nr);
}

static NOINLINE void comp_f2(void) {
  const Params *A = &G.a;
  uint32_t mk = A_lo;
  R a0, a1;
  int ff;
  if (A->pelvic_type == 0) {
    a0 = -0.8f + deviate(0.05f);
    a1 = -0.5f + deviate(0.05f);
    ff = FF_P0;
  } else {
    a0 = -0.9f + deviate(0.05f);
    a1 = -0.3f + deviate(0.05f);
    ff = FF_P1;
  }
  int nr;
  if (A->pelvic_texture_type == 0) {
    P *c = rev_slice_c1(A->pelvic_start, A->pelvic_end, A->pelvic_type ? 2 : 5, &nr);
    if (c) fin_a(c, nr, a0, a1, ff, false, 0, 0, 10, &G.ch_c1, NULL);
  } else {
    P *c = rev_slice_c1(A->pelvic_start, A->pelvic_end, A->pelvic_type ? 2 : 15, &nr);
    if (c) fin_b(c, nr, a0, a1, ff, 1, &G.ch_c1, NULL);
  }
  A_lo = mk;
}

static NOINLINE void comp_f3(void) {
  const Params *A = &G.a;
  uint32_t mk = A_lo;
  R a0 = -0.4f + deviate(0.05f);
  R a1 = -0.4f + deviate(0.05f);
  int ff = A->anal_type == 0 ? FF_A0 : FF_A1;
  int nr;
  if (A->anal_texture_type == 0) {
    P *c = rev_slice_c1(A->anal_start, A->anal_end, 5, &nr);
    if (c) fin_a(c, nr, a0, a1, ff, false, 0, 0, 10, &G.ch_c1, NULL);
  } else {
    P *c = rev_slice_c1(A->anal_start, A->anal_end, 15, &nr);
    if (c) fin_b(c, nr, a0, a1, ff, 1, &G.ch_c1, NULL);
  }
  A_lo = mk;
}

static NOINLINE void comp_f4(bool keep) {
  const Params *A = &G.a;
  uint32_t mk = A_lo;
  R r = rdist(G.c0[30], G.c1[30]);
  int fn = (int)(r / 1.5f);
  if (fn > 20) fn = 20;
  if (fn < 8) fn = 8;
  R d = r / (R)fn;
  int tt = A->tail_type;
  int idx = (tt == 0 || tt == 2) ? 31 : 30;
  P seg[2] = {G.c0[idx], G.c1[idx]};
  int nr;
  P *c = resample(seg, 2, tt == 2 ? d * 0.7f : d, &nr);
  Keep k = {&G.k4s, 1, 0};
  static const uint8_t funcs[6] = {FF_T0, FF_T1, FF_T2, FF_T3, FF_T4, FF_T5};
  R cv = tt == 2 ? A->tail_length / 8 : 0;
  if (c) fin_a(c, nr, -0.6f, 0.6f, funcs[tt], true, cv, -cv, 10, &G.ch_c1, keep ? &k : NULL);
  A_lo = mk;
}

static NOINLINE void comp_f5(bool keep) {
  const Params *A = &G.a;
  uint32_t mk = A_lo;
  int nr;
  switch (A->finlet_type) {
    case 1: {
      // fishdraw draws the lower finlet when it exists, else the upper one
      int ae = A->anal_end;
      P *low = rev_slice_c1(ae, 30, 5, &nr);
      if (low && nr > 1) {
        finlet(low, nr, 5, &CH_EMIT, NULL);
      } else {
        P *up = resample(G.c0 + A->dorsal_end, 30 - A->dorsal_end, 5, &nr);
        if (up) finlet(up, nr, 5, &CH_EMIT, NULL);
      }
      break;
    }
    case 2: {
      P *c = resample(G.c0 + 27, 3, 5, &nr);
      Keep k = {&G.k5s, 0, -1};
      if (c) fin_adipose(c, nr, 20, -5, 6, &CH_EMIT, keep ? &k : NULL);
      break;
    }
    case 3: {
      int s = A->dorsal_end + 2;
      if (29 - s > 0) {
        P *c = resample(G.c0 + s, 29 - s, 5, &nr);
        if (c && nr > 2) fin_a(c, nr, 0.2f, 0.3f, FF_F5, false, 0, 0, 10, &CH_EMIT, NULL);
      }
      break;
    }
    default:
      break;
  }
  A_lo = mk;
}

// ---- body

static P U7[7], U8[8];  // unit scale mask / unit scale outline

#define MAXCAND 24

static struct {
  BB cb;  // bbox of curve0 + curve1
  Poly o1, o2, o3;
  // scale mesh (bodies a, b)
  int m, N, K, j, stype, si;  // column j, then scale type and row in it
  R uw, uh, nx, ny, offx, offy;
  P *ring;
  int ringtag[6];
  Poly *cand;
  P *candp;
  // hatch lines (body c) / fin-ray lines (body d)
  int phase, k, kend;
  R i, iend, step, bx, by, bw, bh;
  P *l0, *r0, *r1, *r2;
  int n0, n1, n2;
  Veins veins;
} B;

static Hatch s_hatch;

typedef struct {
  const Poly *set;
  int nset;
  R bx, by, cs;
  int cols, rows, row;
} Dots;
static Dots s_dots;

static P mesh_pt(int i, int j) {
  int slot = j % B.K;
  if (B.ringtag[slot] != j) {
    B.ringtag[slot] = j;
    P *col = B.ring + slot * B.N;
    R H = (R)B.N * B.uh / 2;
    R x = (R)j * B.uw;
    for (int r = 0; r < B.N; r++) {
      R y = H - rcos((R)r / (R)(B.N - 1) * PI_F) * H;
      R nz = noise2(x * 0.005f, y * 0.005f);
      R ca = rcos(nz * TAU_F - PI_F);
      col[r] = pt(x + ca * nz * B.nx, y + ca * nz * B.ny);
    }
  }
  return B.ring[slot * B.N + i];
}

static void mesh_wh(int i, int j, R *dw, R *dh) {
  if (i == 0 || j == 0 || i == B.N - 1 || j == B.m - 1) {
    *dw = B.uw / 2;
    *dh = B.uh / 2;
    return;
  }
  P a = mesh_pt(i, j);
  *dw = (rdist(a, mesh_pt(i, j + 1)) + rdist(a, mesh_pt(i, j - 1))) / 4;
  *dh = (rdist(a, mesh_pt(i - 1, j)) + rdist(a, mesh_pt(i + 1, j))) / 4;
}

// position and half-size of scale (type 0: on the mesh, 1: in between)
static void scale_geom(int type, int i, int j, R *x, R *y, R *dw, R *dh) {
  if (type == 0) {
    P p = mesh_pt(i, j);
    *x = p.x;
    *y = p.y;
    mesh_wh(i, j, dw, dh);
    return;
  }
  P a = mesh_pt(i, j), b = mesh_pt(i, j + 1), c = mesh_pt(i + 1, j), d = mesh_pt(i + 1, j + 1);
  *x = (a.x + b.x + c.x + d.x) / 4;
  *y = (a.y + b.y + c.y + d.y) / 4;
  R w0, h0, w1, h1, w2, h2, w3, h3;
  mesh_wh(i, j, &w0, &h0);
  mesh_wh(i, j + 1, &w1, &h1);
  mesh_wh(i + 1, j, &w2, &h2);
  mesh_wh(i + 1, j + 1, &w3, &h3);
  *dw = (w0 + w1 + w2 + w3) / 4 * 1.2f;
  *dh = (h0 + h1 + h2 + h3) / 4;
}

// was scale (tt, ii, jj) drawn before scale (type, i, j)?
static bool drawn_before(int tt, int ii, int jj, int type, int i, int j) {
  if (ii < 1 || ii > B.N - 2 || jj < 1 || jj > B.m - 2) {
    return false;
  }
  if (jj < j) {
    return true;
  }
  if (jj > j) {
    return false;
  }
  if (tt == 0) {
    return type == 1 || ii < i;
  }
  return type == 1 && ii < i;
}

// body a: scale lines -> outline2 / outline3 -> body chain
static void post_a(const P *p, int n) {
  uint32_t mk = A_lo;
  P *q = pal(n);
  if (!q) {
    return;
  }
  for (int k = 0; k < n; k++) {
    q[k] = pt(p[k].x + B.offx, p[k].y + B.offy);
  }
  Pieces pc = clip_split(q, n, &B.o2, 1);
  P *h = pc.base;
  for (int k = 0; k < pc.count; k++) {
    int len, lab;
    P *r = piece_next(&h, &len, &lab);
    if (!lab) {
      continue;
    }
    uint32_t m2 = A_lo;
    Pieces p2 = clip_split(r, len, &B.o3, 1);
    P *h2 = p2.base;
    for (int k2 = 0; k2 < p2.count; k2++) {
      int l2, b2;
      P *r2 = piece_next(&h2, &l2, &b2);
      if (b2 || rnd() < 0.6f) {
        chain_from(r2, l2, &G.ch_body, 0);
      }
    }
    A_lo = m2;
  }
  A_lo = mk;
}

static NOINLINE void scale_a(int type, int i, int j) {
  R x, y, dw, dh;
  scale_geom(type, i, j, &x, &y, &dw, &dh);
  int mm = has_pattern() ? (pattern(x, y) ? 3 : 0) : 3;
  uint32_t mk = A_lo;
  P *el = pal(8 + 2 * mm);
  if (!el) {
    return;
  }
  for (int k = 0; k < 8; k++) {
    el[k] = pt(x + U8[k].x * dw, y + U8[k].y * dh);
  }
  for (int q = 0; q < mm; q++) {
    R t = (R)q / (R)(mm - 1);
    R ax = -dw * 0.3f + (rnd() - 0.5f);
    R ay = -dh * 0.2f + t * dh * 0.4f + (rnd() - 0.5f);
    R bx = dw * 0.5f + (rnd() - 0.5f);
    R by = -dh * 0.3f + t * dh * 0.6f + (rnd() - 0.5f);
    el[8 + 2 * q] = pt(x + ax, y + ay);
    el[9 + 2 * q] = pt(x + bx, y + by);
  }
  // occlusion by nearby earlier scales
  BB sb = bb_of(el, 8 + 2 * mm);
  int nc = 0;
  for (int jj = j - 2; jj <= j; jj++) {
    for (int ii = i - 3; ii <= i + 3; ii++) {
      for (int tt = 0; tt < 2 && nc < MAXCAND; tt++) {
        if (!drawn_before(tt, ii, jj, type, i, j)) {
          continue;
        }
        R mx, my, mw, mh;
        scale_geom(tt, ii, jj, &mx, &my, &mw, &mh);
        P *mp = B.candp + 7 * nc;
        for (int k = 0; k < 7; k++) {
          mp[k] = pt(mx + U7[k].x * mw, my + U7[k].y * mh);
        }
        poly_set(&B.cand[nc], mp, 7);
        if (bb_overlap(&sb, &B.cand[nc].bb)) {
          nc++;
        }
      }
    }
  }
  for (int li = -1; li < mm; li++) {
    const P *L = li < 0 ? el : el + 8 + 2 * li;
    int ln = li < 0 ? 8 : 2;
    if (nc == 0) {
      post_a(L, ln);
      continue;
    }
    uint32_t m2 = A_lo;
    Pieces pc = clip_split(L, ln, B.cand, nc);
    P *h = pc.base;
    for (int k = 0; k < pc.count; k++) {
      int len, lab;
      P *r = piece_next(&h, &len, &lab);
      if (!lab) {
        post_a(r, len);
      }
    }
    A_lo = m2;
  }
  A_lo = mk;
}

static NOINLINE void scale_b(int type, int i, int j) {
  R x, y, dw, dh;
  scale_geom(type, i, j, &x, &y, &dw, &dh);
  uint32_t mk = A_lo;
  P *el = pal(8);
  if (!el) {
    return;
  }
  for (int k = 0; k < 8; k++) {
    el[k] = pt(x + U8[k].x * dw * 0.7f + B.offx, y + U8[k].y * dh * 0.6f + B.offy);
  }
  Pieces pc = clip_split(el, 8, &B.o2, 1);
  P *h = pc.base;
  R bh = B.cb.y1 - B.cb.y0;
  for (int k = 0; k < pc.count; k++) {
    int len, lab;
    P *r = piece_next(&h, &len, &lab);
    if (!lab) {
      continue;
    }
    R t = (r[0].y - B.cb.y0) / bh;
    bool keep;
    if (has_pattern()) {
      keep = pattern(r[0].x, r[0].y) || (rnd() > t && rnd() > t);
    } else {
      keep = rnd() > t;
    }
    if (keep) {
      chain_from(r, len, &G.ch_body, 0);
    }
  }
  A_lo = mk;
}

static bool pred_c(P p, R t) {
  (void)p;
  return rnd() > t || rnd() > t;
}

static bool pred_d(P p, R t) {
  R c = t == t ? rcos(t * PI_F) : __builtin_nanf("");
  return (rnd() > c && rnd() < p.x / 500) || (rnd() > c && rnd() < p.x / 500);
}

static P *lerp_curve(R f) {
  P *c = pal(32);
  if (c) {
    for (int i = 0; i < 32; i++) {
      c[i] = plerp(G.c0[i], G.c1[i], f);
    }
  }
  return c;
}

// curve0 + reverse(c2) as an indexed polygon
static bool body_outline(Poly *g, const P *a, int na, const P *b, int nb) {
  P *o = pal(na + nb);
  if (!o) {
    return false;
  }
  memcpy(o, a, (size_t)na * sizeof(P));
  for (int i = 0; i < nb; i++) {
    o[na + i] = b[nb - 1 - i];
  }
  poly_set(g, o, na + nb);
  poly_index(g, false);
  return true;
}

static void emit_body_curves(const P *a, int na, const P *b, int nb) {
  chain_from(a, na, &G.ch_body, 0);
  uint32_t mk = A_lo;
  P *r = pal(nb);
  if (r) {
    for (int i = 0; i < nb; i++) {
      r[i] = b[nb - 1 - i];
    }
    chain_from(r, nb, &G.ch_body, 0);
  }
  A_lo = mk;
}

static NOINLINE void body_init(void) {
  const Params *A = &G.a;
  memset(&B, 0, sizeof(B));
  B.cb = bb_of(G.c0, 32);
  BB b1 = bb_of(G.c1, 32);
  bb_union(&B.cb, &b1);
  R bw = B.cb.x1 - B.cb.x0, bh = B.cb.y1 - B.cb.y0;
  int st = A->scale_type;
  if (st <= 2) {
    P *c2 = lerp_curve(0.95f);
    if (!c2 || !body_outline(&B.o2, G.c0, 32, c2, 32)) {
      return;
    }
  }
  if (st == 0) {
    P *c3 = lerp_curve(0.85f);
    if (!c3 || !body_outline(&B.o3, G.c0, 32, c3, 32)) {
      return;
    }
  }
  if (st <= 2) {
    emit_body_curves(G.c0, 32, G.c1, 32);
  }
  if (st <= 1) {
    R div = st == 0 ? 15 : 5;
    B.m = (int)(bw / (A->scale_scale * div));
    int n = (int)(bh / (A->scale_scale * div));
    if (B.m < 3 || n < 1) {
      B.m = 0;
      return;
    }
    B.uw = bw / (R)B.m;
    B.uh = bh / (R)n;
    B.N = n + (st == 0 ? 3 : 16);
    R nf = st == 0 ? 3 : 8;
    B.nx = B.uw * nf;
    B.ny = B.uh * nf;
    B.offx = B.cb.x0;
    B.offy = B.cb.y0 - B.uh * (st == 0 ? 1.5f : 8);
    B.K = st == 0 ? 6 : 4;
    B.ring = pal(B.K * B.N);
    for (int k = 0; k < 6; k++) B.ringtag[k] = -100;
    if (st == 0) {
      B.cand = (Poly *)alo(MAXCAND * sizeof(Poly));
      B.candp = pal(MAXCAND * 7);
    }
    B.j = 1;
    B.stype = 0;
    B.si = 1;
  } else if (st == 2) {
    B.step = 6 * A->scale_scale;
    P *c3 = lerp_curve(0.4f);
    if (!c3) {
      return;
    }
    reverse_pts(c3, 32);
    B.l0 = c3;
    B.bx = B.cb.x0 - B.step;
    B.by = B.cb.y0 - B.step;
    B.bw = bw + 2 * B.step;
    B.bh = bh + 2 * B.step;
    B.phase = 0;
  } else {
    R stp = 10 * A->scale_scale;
    P *c2 = lerp_curve(0.4f);
    if (!c2) {
      return;
    }
    B.r0 = resample(G.c0, 32, stp, &B.n0);
    B.r1 = resample(G.c1, 32, stp, &B.n1);
    B.r2 = resample(c2, 32, stp, &B.n2);
    if (!B.r0 || !B.r1 || !B.r2 || !body_outline(&B.o1, B.r0, B.n0, B.r1, B.n1)) {
      return;
    }
    emit_body_curves(B.r0, B.n0, B.r1, B.n1);
    int mn = B.n0 < B.n1 ? B.n0 : B.n1;
    if (B.n2 < mn) mn = B.n2;
    B.k = 0;
    B.kend = 1 + 2 * (mn > 3 ? mn - 3 : 0);
  }
}

static void line_noise_c(P *r, int nr) {
  for (int k = 0; k < nr; k++) {
    R x = r[k].x, y = r[k].y;
    R t = (y - B.by) / B.bh;
    R y1 = -rcos(t * PI_F) * B.bh / 2 + B.by + B.bh / 2;
    R dx = (noise3(x * 0.005f, y1 * 0.005f, 0.1f) - 0.5f) * 50;
    R dy = (noise3(x * 0.005f, y1 * 0.005f, 1.2f) - 0.5f) * 50;
    r[k] = pt(x + dx, y1 + dy);
  }
}

static NOINLINE bool bodyc_unit(void) {
  P line[2];
  const P *src;
  int ns;
  if (B.phase == 0) {
    src = B.l0;
    ns = 32;
    B.phase = 1;
    B.i = -B.bh;
    B.iend = B.bw;
  } else {
    if (B.phase == 1 && !(B.i < B.iend)) {
      B.phase = 2;
      B.i = 0;
      B.iend = B.bw + B.bh;
    }
    if (B.phase == 2 && !(B.i < B.iend)) {
      return false;
    }
    R i = B.i;
    B.i += B.step;
    line[0] = pt(B.bx + i, B.by);
    line[1] = B.phase == 1 ? pt(B.bx + i + B.bh, B.by + B.bh) : pt(B.bx + i - B.bh, B.by + B.bh);
    src = line;
    ns = 2;
  }
  uint32_t mk = A_lo;
  int nr;
  P *r = resample(src, ns, 4, &nr);
  if (r) {
    line_noise_c(r, nr);
    Pieces pc = clip_split(r, nr, &B.o2, 1);
    P *h = pc.base;
    for (int k = 0; k < pc.count; k++) {
      int len, lab;
      P *q = piece_next(&h, &len, &lab);
      if (!lab) {
        continue;
      }
      uint32_t m2 = A_lo;
      Pieces p2 = binclip_split(q, len, pred_c);
      P *h2 = p2.base;
      for (int k2 = 0; k2 < p2.count; k2++) {
        int l2, b2;
        P *q2 = piece_next(&h2, &l2, &b2);
        if (b2) {
          chain_from(q2, l2, &G.ch_body, 0);
        }
      }
      A_lo = m2;
    }
  }
  A_lo = mk;
  return true;
}

static NOINLINE bool bodyd_unit(void) {
  if (B.k < B.kend) {
    int k = B.k++;
    P seg[2];
    const P *src;
    int ns;
    if (k == 0) {
      src = B.r2;
      ns = B.n2;
    } else {
      int i = 3 + (k - 1) / 2;
      if ((k - 1) % 2 == 0) {
        seg[0] = B.r0[i];
        seg[1] = B.r2[i - 3];
      } else {
        seg[0] = B.r2[i - 3];
        seg[1] = B.r1[i];
      }
      src = seg;
      ns = 2;
    }
    uint32_t mk = A_lo;
    int nr;
    P *r = resample(src, ns, 4, &nr);
    if (r) {
      for (int j = 0; j < nr; j++) {
        R x = r[j].x, y = r[j].y;
        r[j].x += 30 * (noise3(x * 0.01f, y * 0.01f, 1) - 0.5f);
        r[j].y += 30 * (noise3(x * 0.01f, y * 0.01f, 9) - 0.5f);
      }
      Pieces pc = binclip_split(r, nr, pred_d);
      P *h = pc.base;
      for (int i = 0; i < pc.count; i++) {
        int len, lab;
        P *q = piece_next(&h, &len, &lab);
        if (!lab) {
          continue;
        }
        uint32_t m2 = A_lo;
        Pieces p2 = clip_split(q, len, &B.o1, 1);
        P *h2 = p2.base;
        for (int i2 = 0; i2 < p2.count; i2++) {
          int l2, b2;
          P *q2 = piece_next(&h2, &l2, &b2);
          if (b2) {
            chain_from(q2, l2, &G.ch_body, 0);
          }
        }
        A_lo = m2;
      }
    }
    A_lo = mk;
    return true;
  }
  if (B.k == B.kend) {
    B.k++;
    B.veins.poly = &B.o1;
    B.veins.left = 50;
    B.veins.fn = chain_fn;
    B.veins.ctx = &G.ch_body;
  }
  return veins_unit(&B.veins);
}

static bool body_unit(void) {
  switch (G.a.scale_type) {
    case 0:
    case 1:
      if (B.m < 3 || !B.ring || B.j > B.m - 2) {
        return false;
      }
      // up to 8 scales per unit, in fishdraw's order within the column
      for (int k = 0; k < 8; k++) {
        if (G.a.scale_type == 0) {
          scale_a(B.stype, B.si, B.j);
        } else {
          scale_b(B.stype, B.si, B.j);
        }
        if (++B.si > B.N - 2) {
          B.si = 1;
          if (++B.stype > 1) {
            B.stype = 0;
            B.j++;
            break;
          }
        }
      }
      return true;
    case 2:
      return B.l0 && bodyc_unit();
    default:
      return B.r0 && bodyd_unit();
  }
}

// ---- texture over the whole body (sh2 / sh3 regions)

static NOINLINE Poly *region_with_dorsal(R shift, int *nset) {
  int n = G.noset + 1;
  Poly *set = (Poly *)alo((uint32_t)n * sizeof(Poly));
  P *d = pal(G.k0.n);
  if (!set || !d) {
    return NULL;
  }
  for (int k = 0; k < G.noset; k++) {
    set[k] = G.oset[k];
  }
  for (int k = 0; k < G.k0.n; k++) {
    d[k] = pt(G.k0.p[k].x, G.k0.p[k].y + shift);
  }
  poly_set(&set[G.noset], d, G.k0.n);
  poly_index(&set[G.noset], false);
  *nset = n;
  return set;
}

static const R DOT_C[7] = {1.f, 0.5f, -0.5f, -1.f, -0.5f, 0.5f, 1.f};
static const R DOT_S[7] = {0.f, 0.8660254f, 0.8660254f, 0.f, -0.8660254f, -0.8660254f, 0.f};

static NOINLINE bool dots_unit(Dots *d) {
  if (d->row >= d->rows) {
    return false;
  }
  int row = d->row++;
  uint32_t mk = A_lo;
  P *e = pal(7);
  if (!e) {
    return false;
  }
  for (int ci = 0; ci < d->cols; ci++) {
    R sx = d->bx + ((R)ci + 0.2f + 0.6f * rnd()) * d->cs;
    R sy = d->by + ((R)row + 0.2f + 0.6f * rnd()) * d->cs;
    R t = sy > 0 ? sy / 300 : 0.5f;
    if ((t > 0.4f || sy < 0) && t > rnd()) {
      continue;
    }
    for (int k = 0; k < 2; k++) {
      R th = rnd() * TAU_F, c = rcos(th), s = rsin(th);
      for (int j = 0; j < 7; j++) {
        R ex = DOT_C[j] - (R)k * 0.3f, ey = DOT_S[j] * 0.5f - (R)k * 0.3f;
        e[j] = pt(ex * c - ey * s + sx, ex * s + ey * c + sy);
      }
      if (vanishes(e, 7)) {
        continue;
      }
      uint32_t m2 = A_lo;
      Pieces pc = clip_split(e, 7, d->set, d->nset);
      P *h = pc.base;
      for (int i = 0; i < pc.count; i++) {
        int len, lab;
        P *q = piece_next(&h, &len, &lab);
        if (lab) {
          chain_from(q, len, &G.ch_sh3, 0);
        }
      }
      A_lo = m2;
    }
  }
  A_lo = mk;
  return true;
}

// ---- driver

static NOINLINE void setup(void) {
  generate_params(&G.a);
  s_noise_salt = (uint32_t)(rnd() * 16777216.f) * 2654435761u;
  s_stamp = (uint8_t *)ahi(STAMP_CAP);
  if (!s_stamp) {
    return;
  }
  memset(s_stamp, 0, STAMP_CAP);
  s_gen = 0;
  for (int k = 0; k < 7; k++) {
    R a = (R)k / 7.f * TAU_F;
    U7[k] = pt(-spow(rcos(a), 1.3f), spow(rsin(a), 1.3f));
  }
  for (int k = 0; k < 8; k++) {
    R a = (R)k / 7.f * PI_F + HPI_F;
    U8[k] = pt(-spow(rcos(a), 1.4f), spow(rsin(a), 1.4f));
  }
  const Params *A = &G.a;
  for (int i = 0; i < 32; i++) {
    R t = (R)i / 31.f, x = 225 + (t - 0.5f) * A->body_length;
    if (A->body_curve_type == 0) {
      R s = A->body_curve_amount, sn = rsin(t * PI_F);
      G.c0[i] = pt(x, 150 - (sn * rlerp(0.5f, 1, noise2(t * 2, 1)) * s + (1 - s)) * A->body_height);
      G.c1[i] = pt(x, 150 + (sn * rlerp(0.5f, 1, noise2(t * 2, 2)) * s + (1 - s)) * A->body_height);
    } else {
      R u = 1 - t, q = 0.25f - (u - 0.5f) * (u - 0.5f);
      R bean = rsqrt(q) * (2.6f + 2.4f * rpow(u, 1.5f)) * 0.542f;
      R k = 1 - A->body_curve_amount;
      G.c0[i] = pt(x, 150 - rlerp(k, 1, noise2(t * 1.2f, 1) * bean) * A->body_height);
      G.c1[i] = pt(x, 150 + rlerp(k, 1, noise2(t * 1.2f, 2) * bean) * A->body_height);
    }
  }
  P *ol = (P *)ahi(64 * sizeof(P)), *oe = (P *)ahi(64 * sizeof(P));
  if (!ol || !oe) {
    return;
  }
  for (int i = 0; i < 32; i++) {
    ol[i] = G.c0[i];
    ol[32 + i] = G.c1[31 - i];
  }
  for (int i = 0; i < 64; i++) {
    oe[i] = pt(ol[i].x, ol[i].y + 0.001f);
  }
  poly_set(&G.outline, ol, 64);
  poly_index(&G.outline, true);
  poly_set(&G.outline_eps, oe, 64);
  poly_index(&G.outline_eps, true);

  if (A->pattern_type == 1) {
    G.salt = (uint32_t)(rnd() * 16777216.f) * 2654435761u;
    G.dot_cs = 20 * A->pattern_scale * 1.1f;
    G.dot_cols = (int)(500 / G.dot_cs);
    G.dot_rows = (int)(300 / G.dot_cs);
  }

  // clip chains (the polygons they name are filled in by the first pass)
  G.st_f1[0] = (Step){&G.cf, 1, 0};
  G.st_f0[0] = (Step){&G.outline_eps, 1, 0};
  G.st_f0[1] = (Step){&G.k1, 1, 0};
  G.st_c1[0] = (Step){&G.k1, 1, 0};
  G.st_body[0] = (Step){&G.k1, 1, 0};
  G.st_body[1] = (Step){&G.k4s, 1, 0};
  G.st_body[2] = (Step){&G.cf, 1, 0};
  G.st_sh[0] = (Step){&G.cf, 1, 0};
  G.st_sh[1] = (Step){&G.k1, 1, 0};
  G.st_sh3[0] = (Step){&G.k1, 1, 0};
  G.st_sh3[1] = (Step){&G.cf, 1, 0};
  G.ch_f1 = (Chain){G.st_f1, 1, NULL, NULL};
  G.ch_f0 = (Chain){G.st_f0, 2, NULL, NULL};
  G.ch_c1 = (Chain){G.st_c1, 1, NULL, NULL};
  G.ch_body = (Chain){G.st_body, 3, NULL, NULL};
  G.ch_sh = (Chain){G.st_sh, 2, NULL, NULL};
  G.ch_sh3 = (Chain){G.st_sh3, 2, NULL, NULL};

  G.jsr_comp = s_jsr;
  SK.out = false;
  bb_init(&SK.bb);
}

// Top of a fish `fh` px tall in a frame `H` px tall: centred above the
// reserved strip at the bottom if it fits there, else at the top (so it
// overlaps the strip as little as possible).
static R fit_top(R H, R fh) {
  R avail = H - (R)G.reserve;
  return fh <= avail ? (avail - fh) / 2 : 0;
}

static NOINLINE void fit(void) {
  G.oset[0] = G.outline;
  G.noset = 1;
  if (G.a.finlet_type == 2 && G.k5s.n >= 3) {
    G.oset[G.noset++] = G.k5s;
  }
  BB b = SK.bb;
  for (int k = 0; k < G.noset; k++) {
    bb_union(&b, &G.oset[k].bb);
  }
  R W = (R)(G.w - 1), H = (R)(G.h - 1);
  R bw = rmax(b.x1 - b.x0, 1), bh = rmax(b.y1 - b.y0, 1);
  if (G.vertical) {
    // a quarter turn clockwise: the head (model left) at the top, the back
    // (model top) on the right
    R s = rmin(W / bh, H / bw);
    SK.xa = 0;
    SK.xb = -s;
    SK.xc = (W - bh * s) / 2 + b.y1 * s;
    SK.ya = s;
    SK.yb = 0;
    SK.yc = fit_top(H, bw * s) - b.x0 * s;
  } else {
    R s = rmin(W / bw, H / bh);
    SK.xa = s;
    SK.xb = 0;
    SK.xc = (W - bw * s) / 2 - b.x0 * s;
    SK.ya = 0;
    SK.yb = s;
    SK.yc = fit_top(H, bh * s) - b.y0 * s;
  }
  SK.eps = 0.45f;
  SK.out = true;
  SK.top = A_hi;
  s_out_started = true;
  s_jsr = G.jsr_comp;
}

// move the output to the start of the block, where fishgen_take() keeps it
static NOINLINE void finalize(void) {
  SK.len = SK.top - A_hi;
  memmove(A_mem, A_mem + A_hi, SK.len);
  A_lo = SK.len;
  A_hi = SK.top;
  SK.out = false;
}

static void run_unit(void) {
#ifdef FG_DESKTOP
  s_dbg_stage = G.stage;
  if (G.stage == ST_FIT) {
    s_dbg_hi = A_size - A_hi;
  }
#endif
  switch (G.stage) {
    case ST_SETUP:
      setup();
      break;
    case ST_A_HEAD:
    case ST_B_HEAD:
      if (comp_head(G.stage == ST_A_HEAD)) {
        return;
      }
      break;
    case ST_A_F1:
    case ST_B_F1:
      comp_f1(G.stage == ST_A_F1);
      break;
    case ST_A_F0:
    case ST_B_F0:
      comp_f0(G.stage == ST_A_F0);
      break;
    case ST_A_F2:
    case ST_B_F2:
      comp_f2();
      break;
    case ST_A_F3:
    case ST_B_F3:
      comp_f3();
      break;
    case ST_A_F4:
    case ST_B_F4:
      comp_f4(G.stage == ST_A_F4);
      break;
    case ST_A_F5:
    case ST_B_F5:
      comp_f5(G.stage == ST_A_F5);
      break;
    case ST_FIT:
      fit();
      break;
    case ST_BODY_INIT:
      G.stage_mark = A_lo;
      body_init();
      break;
    case ST_BODY:
      if (body_unit()) {
        return;
      }
      A_lo = G.stage_mark;
      break;
    case ST_SH_INIT:
      G.stage_mark = A_lo;
      if (!hatch_init(&s_hatch, 0, &G.outline, 1, 8, -12, -12, chain_fn, &G.ch_sh)) {
        s_hatch.i = s_hatch.iend = 0;
      }
      break;
    case ST_SH:
    case ST_SH2:
      if (hatch_unit(&s_hatch)) {
        return;
      }
      A_lo = G.stage_mark;
      break;
    case ST_SH2_INIT:
      G.stage_mark = A_lo;
      s_hatch.i = s_hatch.iend = 0;
      if (has_pattern() && G.k0.n >= 3) {
        int nset = 1;
        const Poly *set = &G.k0;
        R step = 4.5f;
        if (G.a.scale_type > 1) {
          Poly *s2 = region_with_dorsal(3, &nset);
          set = s2;
          step = 3.5f;
        }
        if (set) {
          hatch_init(&s_hatch, 2, set, nset, step, 0, 0, chain_fn, &G.ch_sh);
        }
      }
      break;
    case ST_SH3_INIT:
      G.stage_mark = A_lo;
      memset(&s_dots, 0, sizeof(s_dots));
      if (G.a.pattern_type == 4 && G.k0.n >= 3) {
        int nset;
        Poly *set = region_with_dorsal(5, &nset);
        if (set) {
          BB b = set[0].bb;
          for (int k = 1; k < nset; k++) bb_union(&b, &set[k].bb);
          s_dots.set = set;
          s_dots.nset = nset;
          s_dots.cs = 5 * G.a.pattern_scale * 1.1f;
          s_dots.bx = b.x0;
          s_dots.by = b.y0;
          s_dots.cols = (int)((b.x1 - b.x0) / s_dots.cs);
          s_dots.rows = (int)((b.y1 - b.y0) / s_dots.cs);
        }
      }
      break;
    case ST_SH3:
      if (dots_unit(&s_dots)) {
        return;
      }
      A_lo = G.stage_mark;
      break;
    case ST_FINAL:
      finalize();
      break;
    default:
      return;
  }
  G.stage++;
}

// --------------------------------------------------------------------- api

static void free_all(void) {
  if (A_mem) {
    free(A_mem);
    A_mem = NULL;
  }
  s_active = false;
}

void fishgen_abort(void) { free_all(); }

bool fishgen_active(void) { return s_active; }

bool fishgen_begin(const char *seed, bool named, int w, int h, bool vertical,
                   int reserve_bottom, uint32_t pool_bytes) {
  free_all();
  memset(&G, 0, sizeof(G));
  memset(&SK, 0, sizeof(SK));
  if (w < 2 || h < 2 || w > 255 || h > 255) {
    return false;
  }
  A_mem = (uint8_t *)malloc(pool_bytes);
  if (!A_mem) {
    return false;
  }
  if (pool_bytes < FG_STACK_BYTES + 4096) {
    free(A_mem);
    A_mem = NULL;
    return false;
  }
  // the last FG_STACK_BYTES of the block are the units' stack
  A_size = (pool_bytes - FG_STACK_BYTES) & ~7u;
  s_stack_lo = A_mem + A_size;
  s_stack_hi = s_stack_lo + (FG_STACK_BYTES & ~7u);
  memset(s_stack_lo, FG_STACK_MARK, (size_t)(s_stack_hi - s_stack_lo));
  A_lo = 0;
  A_hi = A_size;
  A_peak = 0;
  s_oom = false;
  s_out_started = false;
  s_trunc_flag = false;
  s_squeezing = false;
  s_head = NULL;
  G.w = w;
  G.h = h;
  G.vertical = vertical;
  G.reserve = reserve_bottom;
  // every fish gets a Latin name drawn from its seed; a named fish then
  // grows from the name, an unnamed one from the seed itself (so it is the
  // same fish as before names were added)
  s_jsr = str_to_seed(seed);
  binomen(G.name, sizeof(G.name));
  s_jsr = str_to_seed(named ? G.name : seed);
  G.stage = ST_SETUP;
  s_active = true;
  return true;
}

int fishgen_step(uint32_t budget_ms) {
  if (!s_active) {
    return -1;
  }
  if (G.stage == ST_DONE) {
    return 1;
  }
  uint32_t t0 = fg_clock_ms();
  for (;;) {
    uint32_t u0 = fg_clock_ms();
    int stage = G.stage;
    run_unit_on_stack();
    G.units++;
    uint32_t du = fg_clock_ms() - u0;
    if (du < 600000u && du > G.max_unit_ms) {  // ignore clock steps
      G.max_unit_ms = du;
      G.max_unit_stage = stage;
    }
    if (s_oom) {
      free_all();
      return -1;
    }
    if (G.stage == ST_DONE) {
      return 1;
    }
    uint32_t dt = fg_clock_ms() - t0;
    if (dt >= budget_ms) {  // (a clock step backwards also ends the slice)
      return 0;
    }
  }
}

bool fishgen_take(FishResult *out, FishStats *stats) {
  if (!s_active || G.stage != ST_DONE) {
    return false;
  }
  if (stats) {
    stats->arena_peak = A_peak;
    stats->out_bytes = SK.len;
    stats->units = G.units;
    stats->eps = SK.eps;
    stats->truncated = s_trunc_flag;
    stats->max_unit_ms = G.max_unit_ms;
    stats->max_unit_stage = G.max_unit_stage;
    stats->eps_x100 = (uint16_t)(SK.eps * 100 + 0.5f);
    stats->stack_peak = stack_peak();
    stats->scale_type = (uint8_t)G.a.scale_type;
    stats->pattern_type = (uint8_t)G.a.pattern_type;
  }
  out->len = SK.len;
  out->npolys = SK.np;
  out->data = A_mem;
  if (SK.len > 0) {
    uint8_t *shrunk = (uint8_t *)realloc(A_mem, SK.len);
    if (shrunk) {
      out->data = shrunk;
    }
  }
  A_mem = NULL;
  memcpy(out->name, G.name, sizeof(out->name));
  free_all();
  return true;
}
