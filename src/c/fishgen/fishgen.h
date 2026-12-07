// fishgen -- ReelTime's on-watch fish generator (a C port of fishdraw by
// Lingdong Huang, MIT; see fishdraw.LICENSE).
//
// Generation runs in small slices: call fishgen_step() from a timer until it
// returns 1. The result is a byte stream of polylines in frame pixels:
//   0x01 X Y           start a new polyline at (X, Y)
//   0x02 X Y           line to (X, Y)
//   any other byte b   line by (dx, dy) = ((b >> 4) - 8, (b & 15) - 8)
// (bytes of the third kind always have a high nibble of 1..15).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FG_START 0x01
#define FG_ABS 0x02

// The work units run on a stack of their own, taken from the end of the
// pool given to fishgen_begin (deepest use measured is logged as stack_peak).
#define FG_STACK_BYTES 1440  // ~1120 used at most (the head), plus ~30%

typedef struct {
  uint8_t *data;    // malloc'd; caller frees
  uint32_t len;     // bytes in data
  uint16_t npolys;  // number of polylines
  char name[48];    // Latin binomen, or "" when generated unnamed
} FishResult;

typedef struct {
  uint32_t arena_peak;  // most of the pool in use at once
  uint32_t out_bytes;   // size of the result
  uint32_t units;       // work units run
  float eps;            // final simplification tolerance (pixels)
  uint16_t eps_x100;    // the same, in hundredths (no float maths needed)
  uint16_t stack_peak;  // most of the generator's own stack used
  bool truncated;       // ran out of room and dropped some lines
  uint32_t max_unit_ms; // longest single work unit
  int max_unit_stage;   // the stage it ran in
  uint8_t scale_type;   // body texture: 0 scales, 1 speckled scales,
                        // 2 crosshatch, 3 fin rays
  uint8_t pattern_type; // 0 none, 1 spots, 2 blotches, 3 stripes, 4 dots
} FishStats;

// Provided by the host: a millisecond clock, and syllable `index` of the
// binomen tables (5 bytes, 0-padded; see tools/gen_syllables.js).
uint32_t fg_clock_ms(void);
void fg_syllable(uint16_t index, char out[5]);

// Start generating the fish for `seed`. A Latin binomen is always drawn from
// the seed first; when `named` the fish is then seeded from that name
// (fishdraw's default), otherwise from `seed` itself.
// The fish is fitted into a w x h frame (at most 255 x 255), lying
// horizontally (head on the left) or, when `vertical`, turned a quarter turn
// clockwise (head at the top). The bottom `reserve_bottom` px are kept clear
// (for a label) when the fish fits above them; otherwise the fish is placed
// at the top of the frame. All memory, scratch and result, comes from one
// block of `pool_bytes` allocated now.
bool fishgen_begin(const char *seed, bool named, int w, int h, bool vertical,
                   int reserve_bottom, uint32_t pool_bytes);

// Run for about budget_ms. Returns 1 when finished, 0 when more work is
// left, -1 on failure (out of memory).
int fishgen_step(uint32_t budget_ms);

// After fishgen_step() returned 1: move the result out (the pool block,
// shrunk to the result). Frees everything else.
bool fishgen_take(FishResult *out, FishStats *stats);

// Stop and free everything.
void fishgen_abort(void);

bool fishgen_active(void);
