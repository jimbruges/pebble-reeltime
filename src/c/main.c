// ReelTime watchface -- draws a procedurally generated fish (a C port of
// fishdraw, see fishgen/) and the time. The fish is generated on the watch
// in short slices whenever the interval bucket changes, or when the wrist is
// flicked (optional). PebbleKit JS only hosts the settings page.
//
// Layout (emery 200x228), interval mode:
//   fish frame   y   0/2 .. 118  (borderless / bordered)
//   fish name    y 119..155
//   time         y 155..191
//   date         y 191..227
// Seed mode (fish keyed to date+time, no name): fish frame extends over the
// name row to y=155; time and date unchanged.
#include <pebble.h>

#include "fishgen/fishgen.h"

#define PKEY_INTERVAL_S 1
#define PKEY_BORDER 2
#define PKEY_SEEDMODE 3
#define PKEY_BG 4
#define PKEY_FG 5
#define PKEY_TXT 6
#define PKEY_LW 7
#define PKEY_FLICK 8

#if PBL_DISPLAY_HEIGHT >= 228
// emery 200x228
#define FRAME_BOTTOM 118
#define SEED_FRAME_BOTTOM 155
#define NAME_Y 119
#define NAME_H 36
#define TIME_Y 155
#define TIME_H 36
#define DATE_Y 191
#define DATE_H 36
#define TIME_FONT_KEY FONT_KEY_DROID_SERIF_28_BOLD
#define DATE_FONT_KEY FONT_KEY_DROID_SERIF_28_BOLD
#define NAME_FONT_KEY_0 FONT_KEY_DROID_SERIF_28_BOLD
#define NAME_FONT_KEY_1 FONT_KEY_GOTHIC_18_BOLD
#define NAME_FONT_KEY_2 FONT_KEY_GOTHIC_14
#else
// 144x168 (flint / Pebble 2 Duo, diorite, basalt)
#define FRAME_BOTTOM 92
#define SEED_FRAME_BOTTOM 110
#define NAME_Y 88
#define NAME_H 24
#define TIME_Y 106
#define TIME_H 34
#define DATE_Y 138
#define DATE_H 30
#define TIME_FONT_KEY FONT_KEY_DROID_SERIF_28_BOLD
#define DATE_FONT_KEY FONT_KEY_GOTHIC_24_BOLD
#define NAME_FONT_KEY_0 FONT_KEY_GOTHIC_18_BOLD
#define NAME_FONT_KEY_1 FONT_KEY_GOTHIC_14_BOLD
#define NAME_FONT_KEY_2 FONT_KEY_GOTHIC_14
#endif
#define TEXT_X 2

#define TEXT_X 2

#define INBOX_SIZE 256
#define OUTBOX_SIZE 128

#define REVEAL_TICK_MS 50
#define REVEAL_TOTAL_TICKS 70  // ~3.5s quick-draw animation

// Generator memory: one block holds its scratch data and the result. About
// 16 KB draws almost every fish at full detail; with less, big fish come out
// a little coarser.
#define GEN_POOL_MAX 24576
#define GEN_POOL_MIN 12288
#define GEN_HEAP_RESERVE 1536  // left free for the system
#define GEN_SLICE_MS 40        // work per timer callback
#define GEN_GAP_MS 5           // pause between slices so the UI stays live

#define FLICK_COOLDOWN_MS 1500

typedef enum {
  Interval60 = 60,
  Interval1h = 3600,
  Interval12h = 43200,
} IntervalS;

static Window *s_window;
static Layer *s_fish_layer;
static Layer *s_labels_layer;

// displayed fish, in fishgen's byte format (see fishgen/fishgen.h)
static uint8_t *s_fish = NULL;
static uint32_t s_fish_len = 0;
static uint16_t s_fish_polys = 0;

static char s_name[48];

// reveal animation
static AppTimer *s_reveal_timer = NULL;
static int s_reveal_tick = 0;
static int s_reveal_shown = 0;

// generation
static AppTimer *s_gen_timer = NULL;
static uint32_t s_gen_start_ms = 0;
static uint32_t s_last_flick_ms = 0;

static int s_interval_s = Interval1h;
static int32_t s_bucket = -1;

static GFont s_serif;
static GFont s_date_font;
static GFont s_name_font;
static int s_border = 0;
static int s_seedmode = 1;
static int s_flick = 1;
static GColor s_bg = {.argb = GColorWhiteARGB8};
static GColor s_fg = {.argb = GColorBlackARGB8};
static GColor s_txt = {.argb = GColorBlackARGB8};
static int s_lw = 1;
static int s_reply_tries = 0;
static int s_win_w = 200;

static GRect s_frame_rect;
static GRect s_name_box;
static GRect s_time_box;
static GRect s_date_box;
static char s_time_str[16];
static char s_date_str[16];

static void check_bucket(bool force);
static void prv_update_flick_subscription(void);

static int32_t current_bucket(void) {
  return (int32_t)time(NULL) / s_interval_s;
}

static GRect frame_rect_for(int win_w, int border, int no_name) {
  int bottom = no_name ? SEED_FRAME_BOTTOM : FRAME_BOTTOM;
  if (border) {
    return GRect(2, 2, win_w - 4, bottom - 2);
  }
  return GRect(0, 0, win_w, bottom);
}

// --- reveal animation -------------------------------------------------

static void prv_reveal_step(void *ctx) {
  s_reveal_timer = NULL;
  if (s_reveal_tick >= REVEAL_TOTAL_TICKS || s_fish_polys == 0) {
    s_reveal_shown = s_fish_polys;
    layer_mark_dirty(s_fish_layer);
    return;
  }
  s_reveal_tick++;
  int target = (int)s_fish_polys * s_reveal_tick / REVEAL_TOTAL_TICKS;
  if (target > s_fish_polys) {
    target = s_fish_polys;
  }
  if (target > s_reveal_shown) {
    s_reveal_shown = target;
    layer_mark_dirty(s_fish_layer);
  }
  s_reveal_timer = app_timer_register(REVEAL_TICK_MS, prv_reveal_step, NULL);
}

static void prv_start_reveal(void) {
  if (s_reveal_timer) {
    app_timer_cancel(s_reveal_timer);
    s_reveal_timer = NULL;
  }
  s_reveal_tick = 0;
  s_reveal_shown = 0;
  s_reveal_timer = app_timer_register(REVEAL_TICK_MS, prv_reveal_step, NULL);
}

// --- drawing ----------------------------------------------------------

static int prv_sign(int v) {
  return (v > 0) - (v < 0);
}

// Draw a segment at an exact w-px width. The platform stroke-width clamps
// to 2, so widths >= 3 are drawn as overlapping native width-2 passes spaced
// 1px apart along the segment normal (always overlap => no AA gaps; the
// union spans exactly w px on axis-aligned segments).
static void prv_draw_seg(GContext *ctx, GPoint a, GPoint b, int w) {
  if (w <= 2) {
    graphics_context_set_stroke_width(ctx, w);
    graphics_draw_line(ctx, a, b);
    return;
  }
  graphics_context_set_stroke_width(ctx, 2);
  int dx = b.x - a.x;
  int dy = b.y - a.y;
  // unit normal (-dy, dx) / len, rounded: a component is +-1 when it is at
  // least half the length, i.e. 3 * c^2 >= other^2
  int ox = (3 * dy * dy >= dx * dx) ? -prv_sign(dy) : 0;
  int oy = (3 * dx * dx >= dy * dy) ? prv_sign(dx) : 0;
  int j_start = -((w - 2) / 2);
  int j_end = j_start + (w - 2);
  for (int j = j_start; j <= j_end; j++) {
    graphics_draw_line(ctx, GPoint(a.x + ox * j, a.y + oy * j),
                       GPoint(b.x + ox * j, b.y + oy * j));
  }
}

static void prv_draw_rect_w(GContext *ctx, GRect r, int w) {
  GPoint tl = r.origin;
  GPoint br = GPoint(r.origin.x + r.size.w - 1, r.origin.y + r.size.h - 1);
  prv_draw_seg(ctx, tl, GPoint(br.x, tl.y), w);
  prv_draw_seg(ctx, GPoint(br.x, tl.y), GPoint(br.x, br.y), w);
  prv_draw_seg(ctx, GPoint(br.x, br.y), GPoint(tl.x, br.y), w);
  prv_draw_seg(ctx, GPoint(tl.x, br.y), GPoint(tl.x, tl.y), w);
}

static void prv_fish_layer_update(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  graphics_context_set_stroke_color(ctx, s_fg);
  if (s_border) {
    prv_draw_rect_w(ctx, bounds, s_lw);
  }

  if (!s_fish || s_fish_len < 4 || s_reveal_shown <= 0) {
    return;
  }

  const uint8_t *p = s_fish;
  const uint8_t *end = s_fish + s_fish_len;
  GPoint cur = GPoint(0, 0);
  int polys = 0;
  while (p < end) {
    if (*p == FG_START) {
      if (++polys > s_reveal_shown || p + 3 > end) {
        break;
      }
      cur = GPoint(p[1], p[2]);
      p += 3;
      continue;
    }
    GPoint next;
    if (*p == FG_ABS) {
      if (p + 3 > end) {
        break;
      }
      next = GPoint(p[1], p[2]);
      p += 3;
    } else {
      next = GPoint(cur.x + (*p >> 4) - 8, cur.y + (*p & 15) - 8);
      p++;
    }
    prv_draw_seg(ctx, cur, next, s_lw);
    cur = next;
  }
}

static void prv_labels_layer_update(Layer *layer, GContext *ctx) {
  graphics_context_set_text_color(ctx, s_txt);
  graphics_draw_text(ctx, s_name, s_name_font, s_name_box,
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter,
                     NULL);
  graphics_draw_text(ctx, s_time_str, s_serif, s_time_box,
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter,
                     NULL);
  graphics_draw_text(ctx, s_date_str, s_date_font, s_date_box,
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter,
                     NULL);
}

// Pick the largest font that fits the whole name on one line.
static GFont prv_pick_name_font(const char *name) {
  GFont candidates[3] = {
      fonts_get_system_font(NAME_FONT_KEY_0),
      fonts_get_system_font(NAME_FONT_KEY_1),
      fonts_get_system_font(NAME_FONT_KEY_2),
  };
  GRect wide = GRect(0, 0, 4000, 500);
  for (int i = 0; i < 3; i++) {
    int nat = (int)graphics_text_layout_get_content_size(
                  name, candidates[i], wide, GTextOverflowModeTrailingEllipsis,
                  GTextAlignmentLeft)
                  .w;
    if (nat <= (int)s_name_box.size.w) {
      APP_LOG(APP_LOG_LEVEL_INFO, "name font %d: %dpx", i, nat);
      return candidates[i];
    }
  }
  APP_LOG(APP_LOG_LEVEL_INFO, "name font 2 (smallest)");
  return candidates[2];
}

// --- time -------------------------------------------------------------

static void prv_update_time_strings(void) {
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  strftime(s_time_str, sizeof(s_time_str),
           clock_is_24h_style() ? "%H:%M" : "%I:%M %p", t);
  strftime(s_date_str, sizeof(s_date_str), "%a %d %b", t);
  for (char *p = s_date_str; *p != '\0'; p++) {
    if (*p >= 'a' && *p <= 'z') {
      *p -= 32;
    }
  }
}

static void prv_tick_handler(struct tm *tick_time, TimeUnits units_changed) {
  prv_update_time_strings();
  layer_mark_dirty(s_labels_layer);
  check_bucket(false);
}

// --- fish generation --------------------------------------------------

static ResHandle s_syllables;

void fg_syllable(uint16_t index, char out[5]) {
  if (resource_load_byte_range(s_syllables, (uint32_t)index * 5, (uint8_t *)out, 5) != 5) {
    memset(out, 0, 5);
    out[0] = 'X';
  }
}

uint32_t fg_clock_ms(void) {
  time_t s;
  uint16_t ms;
  time_ms(&s, &ms);
  return (uint32_t)s * 1000u + ms;
}

static void prv_free_fish(void) {
  if (s_reveal_timer) {
    app_timer_cancel(s_reveal_timer);
    s_reveal_timer = NULL;
  }
  if (s_fish) {
    free(s_fish);
    s_fish = NULL;
  }
  s_fish_len = 0;
  s_fish_polys = 0;
  s_reveal_shown = 0;
}

static void prv_stop_gen(void) {
  if (s_gen_timer) {
    app_timer_cancel(s_gen_timer);
    s_gen_timer = NULL;
  }
  fishgen_abort();
}

static void prv_gen_step(void *ctx) {
  s_gen_timer = NULL;
  int r = fishgen_step(GEN_SLICE_MS);
  if (r == 0) {
    s_gen_timer = app_timer_register(GEN_GAP_MS, prv_gen_step, NULL);
    return;
  }
  if (r < 0) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "fish generation ran out of memory");
    return;
  }
  FishResult res;
  FishStats st;
  if (!fishgen_take(&res, &st)) {
    return;
  }
  s_fish = res.data;
  s_fish_len = res.len;
  s_fish_polys = res.npolys;
  strncpy(s_name, res.name, sizeof(s_name) - 1);
  s_name[sizeof(s_name) - 1] = '\0';
  s_name_font = prv_pick_name_font(s_name);
  layer_mark_dirty(s_labels_layer);
  APP_LOG(APP_LOG_LEVEL_INFO,
          "fish %s: %lums, %lu units (longest %lums in stage %d), %d polys, %luB, arena %luB, "
          "eps x100 %d%s",
          s_name, (unsigned long)(fg_clock_ms() - s_gen_start_ms),
          (unsigned long)st.units, (unsigned long)st.max_unit_ms, st.max_unit_stage,
          (int)res.npolys, (unsigned long)st.out_bytes,
          (unsigned long)st.arena_peak, (int)(st.eps * 100),
          st.truncated ? " (truncated)" : "");
  prv_start_reveal();
}

// Start generating a fish. The old fish is dropped first: the reveal
// animation draws the new one from an empty frame anyway, and it frees
// memory for the generator.
static void prv_start_gen(const char *seed, bool named) {
  prv_stop_gen();
  prv_free_fish();
  s_name[0] = '\0';
  layer_mark_dirty(s_fish_layer);
  layer_mark_dirty(s_labels_layer);

  int32_t avail = (int32_t)heap_bytes_free() - GEN_HEAP_RESERVE;
  uint32_t pool = avail > GEN_POOL_MAX ? GEN_POOL_MAX : (avail > 0 ? (uint32_t)avail : 0);
  if (pool < GEN_POOL_MIN) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "not enough memory for a fish (%ld free)", (long)avail);
    return;
  }
  APP_LOG(APP_LOG_LEVEL_INFO, "generating \"%s\" (pool %lu of %lu free)", seed,
          (unsigned long)pool, (unsigned long)heap_bytes_free());
  s_gen_start_ms = fg_clock_ms();
  if (!fishgen_begin(seed, named, s_frame_rect.size.w, s_frame_rect.size.h, pool)) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "fishgen_begin failed");
    return;
  }
  s_gen_timer = app_timer_register(1, prv_gen_step, NULL);
}

// The fish of the current interval: in name mode a Latin name is drawn from
// "<interval>:<bucket>" and the fish grows from the name; in seed mode the
// seed is the moment the interval began, e.g. "2026-12-06 14:00" (UTC).
// Same seeds as the old phone-side generator, so a slot keeps its species.
static void prv_gen_for_bucket(void) {
  char seed[32];
  if (s_seedmode) {
    time_t t = (time_t)s_bucket * s_interval_s;
    strftime(seed, sizeof(seed), "%Y-%m-%d %H:%M", gmtime(&t));
  } else {
    snprintf(seed, sizeof(seed), "%d:%ld", s_interval_s, (long)s_bucket);
  }
  prv_start_gen(seed, !s_seedmode);
}

// --- flick for a new fish ---------------------------------------------

static void prv_accel_tap(AccelAxisType axis, int32_t direction) {
  uint32_t now = fg_clock_ms();
  if (fishgen_active() || now - s_last_flick_ms < FLICK_COOLDOWN_MS) {
    return;
  }
  s_last_flick_ms = now;
  char seed[32];
  snprintf(seed, sizeof(seed), "flick:%lu:%d", (unsigned long)now, rand());
  APP_LOG(APP_LOG_LEVEL_INFO, "flick");
  prv_start_gen(seed, !s_seedmode);
}

static bool s_tap_subscribed = false;

static void prv_update_flick_subscription(void) {
  if (s_flick && !s_tap_subscribed) {
    accel_tap_service_subscribe(prv_accel_tap);
    s_tap_subscribed = true;
  } else if (!s_flick && s_tap_subscribed) {
    accel_tap_service_unsubscribe();
    s_tap_subscribed = false;
  }
}

// --- settings reply (phone asks on config open) ------------------------

static void prv_send_settings_reply(void *ctx) {
  DictionaryIterator *iter;
  AppMessageResult r = app_message_outbox_begin(&iter);
  if (r != APP_MSG_OK) {
    if (s_reply_tries++ < 4) {
      app_timer_register(400, prv_send_settings_reply, NULL);
    } else {
      s_reply_tries = 0;
    }
    return;
  }
  s_reply_tries = 0;
  dict_write_int32(iter, MESSAGE_KEY_SETTINGS, s_interval_s);
  dict_write_int32(iter, MESSAGE_KEY_BORDER, s_border);
  dict_write_int32(iter, MESSAGE_KEY_SEEDMODE, s_seedmode);
  dict_write_int32(iter, MESSAGE_KEY_BGCOLOR, s_bg.argb);
  dict_write_int32(iter, MESSAGE_KEY_FGCOLOR, s_fg.argb);
  dict_write_int32(iter, MESSAGE_KEY_TEXTCOLOR, s_txt.argb);
  dict_write_int32(iter, MESSAGE_KEY_LINEWIDTH, s_lw);
  dict_write_int32(iter, MESSAGE_KEY_FLICK, s_flick);
  r = app_message_outbox_send();
  if (r != APP_MSG_OK) {
    if (s_reply_tries++ < 4) {
      app_timer_register(400, prv_send_settings_reply, NULL);
    } else {
      s_reply_tries = 0;
    }
    return;
  }
  APP_LOG(APP_LOG_LEVEL_INFO, "settings reply sent");
}

static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *tuple;

  tuple = dict_find(iter, MESSAGE_KEY_BORDER);
  if (tuple) {
    int b = tuple->value->int32 ? 1 : 0;
    if (b != s_border) {
      APP_LOG(APP_LOG_LEVEL_INFO, "border -> %d", b);
      s_border = b;
      persist_write_int(PKEY_BORDER, s_border);
      GRect old = s_frame_rect;
      s_frame_rect = frame_rect_for(s_win_w, s_border, s_seedmode);
      if (!grect_equal(&old, &s_frame_rect)) {
        layer_set_frame(s_fish_layer, s_frame_rect);
        layer_mark_dirty(s_fish_layer);
        s_bucket = -1;
        check_bucket(true);
      }
    }
    // SETTINGS / SEEDMODE may be present in the same message
  }

  tuple = dict_find(iter, MESSAGE_KEY_SEEDMODE);
  if (tuple) {
    int m = tuple->value->int32 ? 1 : 0;
    if (m != s_seedmode) {
      APP_LOG(APP_LOG_LEVEL_INFO, "seed mode -> %d", m);
      s_seedmode = m;
      persist_write_int(PKEY_SEEDMODE, s_seedmode);
      s_frame_rect = frame_rect_for(s_win_w, s_border, s_seedmode);
      layer_set_frame(s_fish_layer, s_frame_rect);
      layer_mark_dirty(s_fish_layer);
      s_bucket = -1;
      check_bucket(true);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_BGCOLOR);
  if (tuple) {
    GColor c = {.argb = (uint8_t)tuple->value->int32};
    if (c.argb != s_bg.argb) {
      APP_LOG(APP_LOG_LEVEL_INFO, "bg -> %d", (int)c.argb);
      s_bg = c;
      persist_write_int(PKEY_BG, c.argb);
      window_set_background_color(s_window, s_bg);
      layer_mark_dirty(window_get_root_layer(s_window));
      layer_mark_dirty(s_fish_layer);
      layer_mark_dirty(s_labels_layer);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_FGCOLOR);
  if (tuple) {
    GColor c = {.argb = (uint8_t)tuple->value->int32};
    if (c.argb != s_fg.argb) {
      APP_LOG(APP_LOG_LEVEL_INFO, "fish -> %d", (int)c.argb);
      s_fg = c;
      persist_write_int(PKEY_FG, c.argb);
      layer_mark_dirty(s_fish_layer);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_TEXTCOLOR);
  if (tuple) {
    GColor c = {.argb = (uint8_t)tuple->value->int32};
    if (c.argb != s_txt.argb) {
      APP_LOG(APP_LOG_LEVEL_INFO, "text -> %d", (int)c.argb);
      s_txt = c;
      persist_write_int(PKEY_TXT, c.argb);
      layer_mark_dirty(s_labels_layer);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_LINEWIDTH);
  if (tuple) {
    int w = tuple->value->int32;
    if (w < 1 || w > 3) {
      w = 1;
    }
    if (w != s_lw) {
      APP_LOG(APP_LOG_LEVEL_INFO, "line width -> %d", w);
      s_lw = w;
      persist_write_int(PKEY_LW, w);
      layer_mark_dirty(s_fish_layer);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_FLICK);
  if (tuple) {
    int f = tuple->value->int32 ? 1 : 0;
    if (f != s_flick) {
      APP_LOG(APP_LOG_LEVEL_INFO, "flick -> %d", f);
      s_flick = f;
      persist_write_int(PKEY_FLICK, f);
      prv_update_flick_subscription();
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_GET_SETTINGS);
  if (tuple) {
    APP_LOG(APP_LOG_LEVEL_INFO, "get settings");
    prv_send_settings_reply(NULL);
  }

  tuple = dict_find(iter, MESSAGE_KEY_SETTINGS);
  if (tuple) {
    int32_t iv = tuple->value->int32;
    if ((iv == Interval60 || iv == Interval1h || iv == Interval12h) &&
        iv != s_interval_s) {
      APP_LOG(APP_LOG_LEVEL_INFO, "interval -> %ld", (long)iv);
      s_interval_s = (int)iv;
      persist_write_int(PKEY_INTERVAL_S, s_interval_s);
      s_bucket = -1;
      check_bucket(true);
    }
    return;
  }
}

static void prv_inbox_dropped(AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_ERROR, "inbox dropped: %d", (int)reason);
}

static void prv_outbox_failed(DictionaryIterator *iter, AppMessageResult reason,
                              void *context) {
  APP_LOG(APP_LOG_LEVEL_ERROR, "outbox failed: %d", (int)reason);
}

// --- bucket scheduling ------------------------------------------------

static void check_bucket(bool force) {
  int32_t b = current_bucket();
  if (force || b != s_bucket) {
    s_bucket = b;
    prv_gen_for_bucket();
  }
}

// --- window -----------------------------------------------------------

static void prv_window_load(Window *window) {
  Layer *window_layer = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(window_layer);
  int w = bounds.size.w;

  s_win_w = w;
  s_frame_rect = frame_rect_for(w, s_border, s_seedmode);
  s_name_box = GRect(TEXT_X, NAME_Y, w - 2 * TEXT_X, NAME_H);
  s_time_box = GRect(TEXT_X, TIME_Y, w - 2 * TEXT_X, TIME_H);
  s_date_box = GRect(TEXT_X, DATE_Y, w - 2 * TEXT_X, DATE_H);

  s_fish_layer = layer_create(s_frame_rect);
  layer_set_update_proc(s_fish_layer, prv_fish_layer_update);
  layer_add_child(window_layer, s_fish_layer);

  s_labels_layer = layer_create(bounds);
  layer_set_update_proc(s_labels_layer, prv_labels_layer_update);
  layer_add_child(window_layer, s_labels_layer);

  prv_update_time_strings();
}

static void prv_window_unload(Window *window) {
  if (s_reveal_timer) {
    app_timer_cancel(s_reveal_timer);
    s_reveal_timer = NULL;
  }
  prv_stop_gen();
  layer_destroy(s_fish_layer);
  layer_destroy(s_labels_layer);
}

// --- init -------------------------------------------------------------

static void prv_init(void) {
  APP_LOG(APP_LOG_LEVEL_INFO, "init");
  s_serif = fonts_get_system_font(TIME_FONT_KEY);
  s_date_font = fonts_get_system_font(DATE_FONT_KEY);
  s_name_font = fonts_get_system_font(NAME_FONT_KEY_0);

  if (persist_exists(PKEY_INTERVAL_S)) {
    s_interval_s = persist_read_int(PKEY_INTERVAL_S);
    if (s_interval_s != Interval60 && s_interval_s != Interval1h &&
        s_interval_s != Interval12h) {
      s_interval_s = Interval1h;
    }
  }
  if (persist_exists(PKEY_BORDER)) {
    s_border = persist_read_int(PKEY_BORDER) ? 1 : 0;
  }
  if (persist_exists(PKEY_SEEDMODE)) {
    s_seedmode = persist_read_int(PKEY_SEEDMODE) ? 1 : 0;
  }
  if (persist_exists(PKEY_BG)) {
    s_bg.argb = (uint8_t)persist_read_int(PKEY_BG);
  }
  if (persist_exists(PKEY_FG)) {
    s_fg.argb = (uint8_t)persist_read_int(PKEY_FG);
  }
  if (persist_exists(PKEY_TXT)) {
    s_txt.argb = (uint8_t)persist_read_int(PKEY_TXT);
  }
  if (persist_exists(PKEY_LW)) {
    int w = persist_read_int(PKEY_LW);
    s_lw = (w < 1 || w > 3) ? 1 : w;
  }
  if (persist_exists(PKEY_FLICK)) {
    s_flick = persist_read_int(PKEY_FLICK) ? 1 : 0;
  }
  srand((unsigned)time(NULL));
  s_syllables = resource_get_handle(RESOURCE_ID_SYLLABLES);

  app_message_register_inbox_received(prv_inbox_received);
  app_message_register_inbox_dropped(prv_inbox_dropped);
  app_message_register_outbox_failed(prv_outbox_failed);
  app_message_open(INBOX_SIZE, OUTBOX_SIZE);

  s_window = window_create();
  window_set_background_color(s_window, s_bg);
  window_set_window_handlers(s_window, (WindowHandlers){
                                            .load = prv_window_load,
                                            .unload = prv_window_unload,
                                          });
  window_stack_push(s_window, true);

  tick_timer_service_subscribe(MINUTE_UNIT, prv_tick_handler);
  prv_update_flick_subscription();
  check_bucket(true);
}

static void prv_deinit(void) {
  prv_stop_gen();
  prv_free_fish();
  if (s_tap_subscribed) {
    accel_tap_service_unsubscribe();
  }
  tick_timer_service_unsubscribe();
  app_message_deregister_callbacks();
  window_destroy(s_window);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
}
