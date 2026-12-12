// Gyotaku watchface -- draws a procedurally generated fish (a C port of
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
#define PKEY_STATS 9
#define PKEY_VERTICAL 10
#define PKEY_SOUND 11
// the shown fish, saved on exit so reopening the face doesn't regenerate it:
// a header, then the byte stream in PERSIST_DATA_MAX_LENGTH chunks
#define PKEY_CACHE_HDR 20
#define PKEY_CACHE_DATA 21
#define CACHE_MAX_CHUNKS 40
#define CACHE_VERSION 3

#if PBL_DISPLAY_HEIGHT >= 228
// emery 200x228
#define FRAME_BOTTOM 155
// the Latin name, in Droid Serif Italic, sits in a strip at the bottom of
// the fish frame (over the fish if the fish needs the room)
#define NAME_STRIP 22
#define NAME_FONT_RES_0 RESOURCE_ID_FONT_NAME_ITALIC_18
#define NAME_FONT_RES_1 RESOURCE_ID_FONT_NAME_ITALIC_16
#define TIME_Y 155
#define TIME_H 36
#define DATE_Y 191
#define DATE_H 36
#define TIME_FONT_KEY FONT_KEY_DROID_SERIF_28_BOLD
#define DATE_FONT_KEY FONT_KEY_DROID_SERIF_28_BOLD
// vertical layout: fish on the left, time and date stacked in a column on
// the right, name along the bottom
#define V_COL_W 74  // "WED" in Droid Serif 28 is 71 px
#define V_TIME_LINE 34
#define V_DATE_LINE 32
#define V_GAP 8
#else
// 144x168 (flint / Pebble 2 Duo, diorite, basalt)
#define FRAME_BOTTOM 110
#define NAME_STRIP 18
#define NAME_FONT_RES_0 RESOURCE_ID_FONT_NAME_ITALIC_14
#define NAME_FONT_RES_1 RESOURCE_ID_FONT_NAME_ITALIC_12
#define TIME_Y 106
#define TIME_H 34
#define DATE_Y 138
#define DATE_H 30
#define TIME_FONT_KEY FONT_KEY_DROID_SERIF_28_BOLD
// the date in Droid Serif Bold like the time, at 20 px (the system font only
// comes in 28 px, too wide for "WED 28 MAY" on a 144 px screen)
#define DATE_FONT_RES RESOURCE_ID_FONT_DATE_SERIF_20
#define V_COL_W 54  // widest date word in the 20 px serif is 51 px
#define V_TIME_LINE 32
#define V_DATE_LINE 24
#define V_GAP 8
#endif
#define TEXT_X 2
// the system draws text a few px below its box top
#define NAME_PATCH_TOP 3

// chatty logs (setting changes, font choice): build with -DREELTIME_DEBUG
#ifdef REELTIME_DEBUG
#define DBG_LOG(...) APP_LOG(APP_LOG_LEVEL_DEBUG, __VA_ARGS__)
#else
#define DBG_LOG(...)
#endif

#define INBOX_SIZE 160  // the biggest message (all settings) is 122 bytes
#define OUTBOX_SIZE 128

#define REVEAL_TICK_MS 50
#define REVEAL_TOTAL_TICKS 70  // ~3.5s quick-draw animation

// Generator memory: one block holds its scratch data and the result. About
// 16 KB draws almost every fish at full detail; with less, big fish come out
// a little coarser.
#define GEN_POOL_MAX 24576
#define GEN_POOL_MIN 12288
// Left free while a fish is generated: the system allocates from the app's
// heap too (timers, text drawing with the custom fonts, incoming messages).
#define GEN_HEAP_RESERVE 512  // measured use while generating: under 10 bytes
#define GEN_SLICE_MS 40        // work per timer callback
#define GEN_GAP_MS 5           // pause between slices so the UI stays live

#define FLICK_COOLDOWN_MS 1500

// "how this fish was made", shown in the frame's top-left corner while the
// fish is drawn and for a while after
#define STATS_SHOW_MS 10000
#if PBL_DISPLAY_HEIGHT >= 228
#define STATS_FONT_KEY FONT_KEY_GOTHIC_14
#else
#define STATS_FONT_KEY FONT_KEY_GOTHIC_09
#endif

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
static bool s_fish_saved = false;  // the shown fish is already in the cache

// reveal animation
static AppTimer *s_reveal_timer = NULL;
static int s_reveal_tick = 0;
static int s_reveal_shown = 0;

// generation
static AppTimer *s_gen_timer = NULL;
static uint32_t s_gen_start_ms = 0;
static uint32_t s_last_flick_ms = 0;
static uint32_t s_heap_low = 0;
static uint32_t s_gen_pool = 0;  // least free heap seen while generating

static void prv_note_heap(void) {
  uint32_t f = heap_bytes_free();
  if (f < s_heap_low) {
    s_heap_low = f;
  }
}

static int s_interval_s = Interval1h;
static int32_t s_bucket = -1;

static GFont s_serif;
static GFont s_date_font;
static GFont s_name_font;
static GFont s_name_fonts[2];  // italic, larger and smaller
static int s_border = 0;
static int s_seedmode = 1;
static int s_flick = 1;
static int s_show_stats = 1;
static char s_stats[128];
static bool s_stats_visible = false;
static AppTimer *s_stats_timer = NULL;
static GFont s_stats_font;
static GColor s_bg = {.argb = GColorWhiteARGB8};
static GColor s_fg = {.argb = GColorBlackARGB8};
static GColor s_txt = {.argb = GColorBlackARGB8};
static int s_lw = 1;
static int s_reply_tries = 0;
static int s_win_w = 200;
static int s_win_h = 228;
static int s_vertical = 0;

static GRect s_frame_rect;
static GRect s_name_box;
static GRect s_time_box;
static GRect s_date_box;
static char s_time_str[16];
static char s_date_str[16];
// vertical layout: hours, minutes, weekday, day, month
static GRect s_col_box[5];
static char s_col_str[5][8];

static void check_bucket(bool force);
static void prv_update_flick_subscription(void);

static int32_t current_bucket(void) {
  return (int32_t)time(NULL) / s_interval_s;
}

// The fish frame and text boxes for the current settings.
static void prv_compute_layout(void) {
  int w = s_win_w, h = s_win_h;
  if (!s_vertical) {
    int bottom = FRAME_BOTTOM;
    s_frame_rect = s_border ? GRect(2, 2, w - 4, bottom - 2) : GRect(0, 0, w, bottom);
    s_name_box = GRect(TEXT_X + 2, bottom - NAME_STRIP - 2, w - 2 * TEXT_X - 4, NAME_STRIP);
    s_time_box = GRect(TEXT_X, TIME_Y, w - 2 * TEXT_X, TIME_H);
    s_date_box = GRect(TEXT_X, DATE_Y, w - 2 * TEXT_X, DATE_H);
    return;
  }
  int bottom = h - NAME_STRIP;  // the column is centred above the name
  int fw = w - V_COL_W;
  s_frame_rect = s_border ? GRect(2, 2, fw - 4, h - 4) : GRect(0, 0, fw, h);
  s_name_box = GRect(TEXT_X + 2, h - NAME_STRIP - 2, w - 2 * TEXT_X - 4, NAME_STRIP);
  // centre the column block in the height above the name row; system fonts
  // draw a few px below their box top, hence the -4
  int block = 2 * V_TIME_LINE + V_GAP + 3 * V_DATE_LINE;
  int y = (bottom - block) / 2 - 4;
  for (int k = 0; k < 5; k++) {
    int lh = k < 2 ? V_TIME_LINE : V_DATE_LINE;
    s_col_box[k] = GRect(fw, y, V_COL_W, lh + 8);
    y += lh + (k == 1 ? V_GAP : 0);
  }
}

// --- scribble sound ---------------------------------------------------
// While a fish is drawn, the speaker plays pencil-on-paper noise made on the
// fly: high-passed noise that swells with a back-and-forth stroke rhythm, is
// louder while more line is being drawn, and drops out briefly where the pen
// lifts between lines. Integer maths only (see GEN notes above).

#define SND_RATE 16000
#define SND_TICK_SAMPLES (SND_RATE * REVEAL_TICK_MS / 1000)
#define SND_CHUNK 200
#define SND_LIFT_SAMPLES (SND_RATE / 200)  // 5 ms of quiet per pen lift

static int s_sound = 0;  // 0 off, 1 quiet, 2 normal
static bool s_snd_on = false;
static uint32_t s_snd_rng = 0x9E3779B9u;
static int s_snd_level;           // loudness now, 0..65535
static int s_snd_prev, s_snd_lp;  // filter state
static int s_snd_lfo, s_snd_lfo_step;  // stroke rhythm (triangle phase)
static int s_snd_avg_ink;         // line drawn per tick, on average
static uint32_t s_snd_off;        // ink counted up to here in the stream
static int s_snd_polys;           // polylines counted so far

static uint32_t prv_snd_rand(void) {
  uint32_t x = s_snd_rng;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  return s_snd_rng = x;
}

// How much line (in bytes of the fish stream: about one per short step) is
// in the polylines from s_snd_off through number `upto`; *starts gets the
// number of pen-downs on the way.
static int prv_snd_ink(int upto, int *starts) {
  const uint8_t *p = s_fish + s_snd_off;
  const uint8_t *end = s_fish + s_fish_len;
  int ink = 0, n = 0;
  while (p < end) {
    if (*p == FG_START) {
      if (s_snd_polys >= upto) {
        break;
      }
      s_snd_polys++;
      n++;
      p += 3;
    } else if (*p == FG_ABS) {
      ink += 3;
      p += 3;
    } else {
      ink++;
      p++;
    }
  }
  s_snd_off = (uint32_t)(p - s_fish);
  *starts = n;
  return ink;
}

// Make and queue one reveal tick of sound; `fade` ramps it out.
static void prv_snd_tick(int ink, int starts, bool fade) {
  int target = ink * 40000 / s_snd_avg_ink;
  if (target > 65535) {
    target = 65535;
  }
  // one pen lift per tick at most, at a random point and of random length:
  // evenly spaced lifts chopped the sound into a buzz
  int lift_at = -1, lift_len = 0;
  if (starts > 0) {
    lift_at = (int)(prv_snd_rand() % SND_TICK_SAMPLES);
    lift_len = SND_LIFT_SAMPLES / 2 + (int)(prv_snd_rand() % SND_LIFT_SAMPLES);
  }
  int8_t buf[SND_CHUNK];
  for (int i0 = 0; i0 < SND_TICK_SAMPLES; i0 += SND_CHUNK) {
    for (int j = 0; j < SND_CHUNK; j++) {
      int i = i0 + j;
      bool lift = i >= lift_at && i < lift_at + lift_len;
      int tgt = (lift || fade) ? 0 : target;
      // ~16 ms glide: smooths the steps between ticks (heard as a 20 Hz
      // flutter with a faster one)
      s_snd_level += (tgt - s_snd_level) >> 8;
      uint32_t r = prv_snd_rand();
      int n = (int)(r >> 24) - 128;
      int hp = n - s_snd_prev;  // high-pass: the hiss of graphite
      s_snd_prev = n;
      s_snd_lp += (hp - s_snd_lp) >> 1;  // take the edge off the top
      int v = s_snd_lp;
      if ((r & 0x3FF) < 6) {
        v *= 3;  // the odd grain of paper catching the tip
      }
      s_snd_lfo += s_snd_lfo_step;
      if (s_snd_lfo >= 131072) {  // a new stroke: vary its speed
        s_snd_lfo -= 131072;
        s_snd_lfo_step = 40 + (int)(prv_snd_rand() % 70);
      }
      int tri = s_snd_lfo < 65536 ? s_snd_lfo : 131071 - s_snd_lfo;
      int env = 36000 + tri * 3 / 8;  // pressure through the stroke
      int out = (v * (env >> 8)) >> 9;
      out = (out * (s_snd_level >> 8)) >> 8;
      buf[j] = (int8_t)(out > 127 ? 127 : out < -127 ? -127 : out);
    }
    speaker_stream_write(buf, SND_CHUNK);
  }
}

static void prv_snd_stop(void) {
  if (s_snd_on) {
    speaker_stop();
    s_snd_on = false;
  }
}

static void prv_snd_start(void) {
  prv_snd_stop();
  if (!s_sound || !s_fish || s_fish_polys == 0 || speaker_is_muted()) {
    return;
  }
  s_snd_off = 0;
  s_snd_polys = 0;
  s_snd_avg_ink = (int)(s_fish_len - 3 * s_fish_polys) / REVEAL_TOTAL_TICKS;
  if (s_snd_avg_ink < 1) {
    s_snd_avg_ink = 1;
  }
  s_snd_level = 0;
  s_snd_prev = s_snd_lp = 0;
  s_snd_lfo = 0;
  s_snd_lfo_step = 80;
  s_snd_on = speaker_stream_open(SpeakerPcmFormat_16kHz_8bit, s_sound == 2 ? 80 : 40);
  if (s_snd_on) {  // two ticks of lead so the stream doesn't run dry (a gap
    prv_snd_tick(0, 0, false);  // every tick would be heard as a buzz)
    prv_snd_tick(0, 0, false);
  }
}

static void prv_snd_end(void) {
  if (s_snd_on) {
    prv_snd_tick(0, 0, true);
    speaker_stream_close();  // plays out what is queued
    s_snd_on = false;
  }
}

// --- reveal animation -------------------------------------------------

static void prv_reveal_step(void *ctx) {
  s_reveal_timer = NULL;
  if (s_reveal_tick >= REVEAL_TOTAL_TICKS || s_fish_polys == 0) {
    s_reveal_shown = s_fish_polys;
    layer_mark_dirty(s_fish_layer);
    prv_snd_end();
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
  if (s_snd_on) {
    int starts;
    int ink = prv_snd_ink(target, &starts);
    prv_snd_tick(ink, starts, false);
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
  prv_snd_start();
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
  if (fishgen_active()) {
    prv_note_heap();
  }
  graphics_context_set_text_color(ctx, s_txt);
  if (s_name[0]) {
    // a background patch just behind the text keeps it readable where it
    // crosses the fish
    GSize sz = graphics_text_layout_get_content_size(
        s_name, s_name_font, s_name_box, GTextOverflowModeTrailingEllipsis,
        GTextAlignmentCenter);
    graphics_context_set_fill_color(ctx, s_bg);
    graphics_fill_rect(ctx,
                       GRect(s_name_box.origin.x + (s_name_box.size.w - sz.w) / 2 - 3,
                             s_name_box.origin.y + NAME_PATCH_TOP, sz.w + 6,
                             s_name_box.size.h - NAME_PATCH_TOP + 1),
                       2, GCornersAll);
    graphics_draw_text(ctx, s_name, s_name_font, s_name_box,
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
  }
  bool stats = s_stats_visible && s_stats[0];
  if (s_vertical) {
    for (int k = 0; k < (stats ? 2 : 5); k++) {
      graphics_draw_text(ctx, s_col_str[k], k < 2 ? s_serif : s_date_font, s_col_box[k],
                         GTextOverflowModeFill, GTextAlignmentCenter, NULL);
    }
  } else {
    graphics_draw_text(ctx, s_time_str, s_serif, s_time_box,
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter,
                       NULL);
    if (!stats) {
      graphics_draw_text(ctx, s_date_str, s_date_font, s_date_box,
                         GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter,
                         NULL);
    }
  }
  if (stats) {  // in the date's place, so the fish stays in view
    GRect r = layer_get_bounds(layer);
    GRect box = s_vertical
                    ? GRect(s_col_box[2].origin.x, s_col_box[2].origin.y + 4, V_COL_W,
                            r.size.h - NAME_STRIP - s_col_box[2].origin.y - 4)
                    : GRect(0, DATE_Y, r.size.w, r.size.h - DATE_Y);
    GFont f = s_stats_font;
    GSize sz = graphics_text_layout_get_content_size(s_stats, f, box, GTextOverflowModeWordWrap,
                                                     GTextAlignmentCenter);
    if (sz.h > box.size.h) {
      f = fonts_get_system_font(FONT_KEY_GOTHIC_09);
      sz = graphics_text_layout_get_content_size(s_stats, f, box, GTextOverflowModeWordWrap,
                                                 GTextAlignmentCenter);
    }
    if (sz.h < box.size.h) {  // centred in its space (fonts sit ~2 px low)
      box.origin.y += (box.size.h - sz.h) / 2 - 2;
      box.size.h = sz.h + 4;
    }
    graphics_draw_text(ctx, s_stats, f, box, GTextOverflowModeWordWrap, GTextAlignmentCenter,
                       NULL);
  }
}

// The larger italic if the whole name fits on one line, else the smaller
// (which fits all but ~1% of names; the rest are cut with an ellipsis).
static GFont prv_pick_name_font(const char *name) {
  GRect wide = GRect(0, 0, 4000, 500);
  int nat = (int)graphics_text_layout_get_content_size(name, s_name_fonts[0], wide,
                                                       GTextOverflowModeTrailingEllipsis,
                                                       GTextAlignmentLeft)
                .w;
  return nat <= (int)s_name_box.size.w ? s_name_fonts[0] : s_name_fonts[1];
}

// --- time -------------------------------------------------------------

static void prv_update_time_strings(void) {
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  strftime(s_time_str, sizeof(s_time_str),
           clock_is_24h_style() ? "%H:%M" : "%I:%M %p", t);
  strftime(s_date_str, sizeof(s_date_str), "%a %d %b", t);
  static const char *const COL_FMT[5] = {"%H", "%M", "%a", "%d", "%b"};
  for (int k = 0; k < 5; k++) {
    strftime(s_col_str[k], sizeof(s_col_str[k]),
             k == 0 && !clock_is_24h_style() ? "%I" : COL_FMT[k], t);
  }
  if (!clock_is_24h_style() && s_col_str[0][0] == '0') {  // "09" -> "9"
    memmove(s_col_str[0], s_col_str[0] + 1, strlen(s_col_str[0]));
  }
  for (char *p = s_date_str; *p != '\0'; p++) {
    if (*p >= 'a' && *p <= 'z') {
      *p -= 32;
    }
  }
  for (int k = 2; k < 5; k++) {
    for (char *p = s_col_str[k]; *p != '\0'; p++) {
      if (*p >= 'a' && *p <= 'z') {
        *p -= 32;
      }
    }
  }
}

static void prv_tick_handler(struct tm *tick_time, TimeUnits units_changed) {
  prv_update_time_strings();
  layer_mark_dirty(s_labels_layer);
  check_bucket(false);
}

// --- generation stats -------------------------------------------------

static void prv_hide_stats(void *ctx) {
  s_stats_timer = NULL;
  if (s_stats_visible) {
    s_stats_visible = false;
    layer_mark_dirty(s_labels_layer);
  }
}

static void prv_cancel_stats(void) {
  if (s_stats_timer) {
    app_timer_cancel(s_stats_timer);
    s_stats_timer = NULL;
  }
  if (s_stats_visible && s_labels_layer) {
    layer_mark_dirty(s_labels_layer);
  }
  s_stats_visible = false;
}

// "1234" -> "1.2" (thousandths to one decimal)
static void prv_fmt_k(char *buf, size_t n, uint32_t v) {
  snprintf(buf, n, "%lu.%lu", (unsigned long)(v / 1000), (unsigned long)(v % 1000 / 100));
}

static void prv_set_stats(const FishStats *st, uint32_t ms, uint16_t polys) {
  static const char *const BODY[] = {"scales", "speckled scales", "crosshatch", "fin rays"};
  static const char *const PATTERN[] = {"", " + spots", " + blotches", " + stripes",
                                        " + dots"};
  char t[16], out[16], mem[16];
  if (ms < 600000) {
    prv_fmt_k(t, sizeof(t), ms);
  } else {  // the clock went backwards (emulator)
    strcpy(t, "?");
  }
  prv_fmt_k(out, sizeof(out), st->out_bytes);
  prv_fmt_k(mem, sizeof(mem), st->arena_peak);
  const char *note = st->truncated ? ", lines cut" : st->eps_x100 > 46 ? ", simplified" : "";
  const char *body = BODY[st->scale_type & 3];
  const char *pat = PATTERN[st->pattern_type < 5 ? st->pattern_type : 0];
  if (s_vertical) {  // a narrow column where the date was
    snprintf(s_stats, sizeof(s_stats), "%s%s\n%ss\n%u lines\n%s KB\n%s KB mem%s", body, pat, t,
             (unsigned)polys, out, mem, note[0] ? "\nsimplified" : "");
  } else {  // three lines across the screen where the date was
    snprintf(s_stats, sizeof(s_stats), "%s%s\n%ss, %lu steps, %u lines\n%s KB, %s KB memory%s",
             body, pat, t, (unsigned long)st->units, (unsigned)polys, out, mem, note);
  }
  prv_cancel_stats();
  if (s_show_stats) {
    s_stats_visible = true;
    layer_mark_dirty(s_labels_layer);
    // stay up through the reveal animation and a while after it
    s_stats_timer = app_timer_register(REVEAL_TICK_MS * REVEAL_TOTAL_TICKS + STATS_SHOW_MS,
                                       prv_hide_stats, NULL);
  }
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
  prv_snd_stop();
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
  prv_note_heap();
  int r = fishgen_step(GEN_SLICE_MS);
  prv_note_heap();
  if (r == 0) {
    s_gen_timer = app_timer_register(GEN_GAP_MS, prv_gen_step, NULL);
    if (!s_gen_timer) {
      APP_LOG(APP_LOG_LEVEL_ERROR, "no timer for the next slice (heap %d)",
              (int)heap_bytes_free());
      fishgen_abort();
    }
    return;
  }
  if (r < 0) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "fish generation ran out of memory");
    fishgen_abort();  // give the pool back (and let flicks start a new fish)
    return;
  }
  FishResult res;
  FishStats st;
  if (!fishgen_take(&res, &st)) {
    fishgen_abort();
    return;
  }
  s_fish = res.data;
  s_fish_len = res.len;
  s_fish_saved = false;
  s_fish_polys = res.npolys;
  strncpy(s_name, res.name, sizeof(s_name) - 1);
  s_name[sizeof(s_name) - 1] = '\0';
  s_name_font = prv_pick_name_font(s_name);
  layer_mark_dirty(s_labels_layer);
  prv_set_stats(&st, fg_clock_ms() - s_gen_start_ms, res.npolys);
  APP_LOG(APP_LOG_LEVEL_INFO,
          "fish %s: %lums, %lu units (longest %lums in stage %d), %d polys, %luB, arena %luB, "
          "eps x100 %d%s",
          s_name, (unsigned long)(fg_clock_ms() - s_gen_start_ms),
          (unsigned long)st.units, (unsigned long)st.max_unit_ms, st.max_unit_stage,
          (int)res.npolys, (unsigned long)st.out_bytes,
          (unsigned long)st.arena_peak, (int)st.eps_x100,
          st.truncated ? " (truncated)" : "");
  APP_LOG(APP_LOG_LEVEL_INFO, "mem: stack %u, heap low %lu, pool %lu, out %lu",
          (unsigned)st.stack_peak, (unsigned long)s_heap_low, (unsigned long)s_gen_pool,
          (unsigned long)st.out_bytes);
  prv_start_reveal();
}

// --- fish cache ---------------------------------------------------------

typedef struct {
  uint8_t version;
  uint8_t chunks;
  uint16_t npolys;
  uint32_t len;
  int32_t bucket;
  int32_t interval_s;
  uint8_t seedmode, vertical, w, h;
  char name[48];
} CacheHeader;

static void prv_cache_fill(CacheHeader *h) {
  memset(h, 0, sizeof(*h));
  h->version = CACHE_VERSION;
  h->bucket = s_bucket;
  h->interval_s = s_interval_s;
  h->seedmode = (uint8_t)s_seedmode;
  h->vertical = (uint8_t)s_vertical;
  h->w = (uint8_t)s_frame_rect.size.w;
  h->h = (uint8_t)s_frame_rect.size.h;
}

// Save the shown fish if it is finished and not saved yet. Fish too big for
// the app's storage are skipped (the old cache is dropped either way).
static void prv_cache_save(void) {
  if (s_fish_saved || !s_fish || s_fish_len == 0 || s_bucket < 0 || fishgen_active()) {
    return;
  }
  persist_delete(PKEY_CACHE_HDR);  // invalid until every chunk is written
  uint32_t chunks = (s_fish_len + PERSIST_DATA_MAX_LENGTH - 1) / PERSIST_DATA_MAX_LENGTH;
  if (chunks > CACHE_MAX_CHUNKS) {
    APP_LOG(APP_LOG_LEVEL_INFO, "fish too big to cache (%luB)", (unsigned long)s_fish_len);
    return;
  }
  for (uint32_t k = 0; k < chunks; k++) {
    uint32_t off = k * PERSIST_DATA_MAX_LENGTH;
    uint32_t n = s_fish_len - off < PERSIST_DATA_MAX_LENGTH ? s_fish_len - off
                                                            : PERSIST_DATA_MAX_LENGTH;
    int r = persist_write_data(PKEY_CACHE_DATA + k, s_fish + off, n);
    if (r < (int)n) {
      APP_LOG(APP_LOG_LEVEL_INFO, "fish not cached: chunk %lu of %lu failed (%d)",
              (unsigned long)k, (unsigned long)chunks, r);
      for (uint32_t j = 0; j <= k; j++) {  // give the space back
        persist_delete(PKEY_CACHE_DATA + j);
      }
      return;
    }
  }
  for (uint32_t k = chunks; k < CACHE_MAX_CHUNKS && persist_exists(PKEY_CACHE_DATA + k); k++) {
    persist_delete(PKEY_CACHE_DATA + k);  // leftovers of a bigger fish
  }
  CacheHeader h;
  prv_cache_fill(&h);
  h.chunks = (uint8_t)chunks;
  h.npolys = s_fish_polys;
  h.len = s_fish_len;
  strncpy(h.name, s_name, sizeof(h.name) - 1);
  if (persist_write_data(PKEY_CACHE_HDR, &h, sizeof(h)) == (int)sizeof(h)) {
    s_fish_saved = true;
    APP_LOG(APP_LOG_LEVEL_INFO, "fish cached (%luB)", (unsigned long)s_fish_len);
  }
}

// Load the cached fish if it is the one the current interval and layout
// would show. Call with s_bucket set to the current bucket.
static bool prv_cache_load(void) {
  CacheHeader h, want;
  if (persist_read_data(PKEY_CACHE_HDR, &h, sizeof(h)) != (int)sizeof(h)) {
    return false;
  }
  prv_cache_fill(&want);
  if (h.version != want.version || h.bucket != want.bucket ||
      h.interval_s != want.interval_s || h.seedmode != want.seedmode ||
      h.vertical != want.vertical || h.w != want.w || h.h != want.h || h.len == 0 ||
      h.chunks != (h.len + PERSIST_DATA_MAX_LENGTH - 1) / PERSIST_DATA_MAX_LENGTH) {
    return false;
  }
  uint8_t *data = malloc(h.len);
  if (!data) {
    return false;
  }
  for (uint32_t k = 0; k < h.chunks; k++) {
    uint32_t off = k * PERSIST_DATA_MAX_LENGTH;
    uint32_t n = h.len - off < PERSIST_DATA_MAX_LENGTH ? h.len - off : PERSIST_DATA_MAX_LENGTH;
    if (persist_read_data(PKEY_CACHE_DATA + k, data + off, n) != (int)n) {
      free(data);
      return false;
    }
  }
  prv_free_fish();
  s_fish = data;
  s_fish_len = h.len;
  s_fish_polys = h.npolys;
  s_reveal_shown = h.npolys;  // shown whole, no animation
  h.name[sizeof(h.name) - 1] = '\0';
  strcpy(s_name, h.name);
  s_name_font = prv_pick_name_font(s_name);
  s_fish_saved = true;
  APP_LOG(APP_LOG_LEVEL_INFO, "fish loaded from cache (%luB)", (unsigned long)h.len);
  return true;
}

// Start generating a fish. The old fish is dropped first: the reveal
// animation draws the new one from an empty frame anyway, and it frees
// memory for the generator.
static void prv_start_gen(const char *seed, bool named) {
  prv_stop_gen();
  prv_free_fish();
  prv_cancel_stats();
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
  s_gen_pool = pool;
  // keep the name strip clear if the fish fits above it
  int reserve = s_frame_rect.origin.y + s_frame_rect.size.h - s_name_box.origin.y;
  int fw = s_frame_rect.size.w, fh = s_frame_rect.size.h;
  if (!fishgen_begin(seed, named, fw, fh, s_vertical, reserve, pool)) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "fishgen_begin failed");
    return;
  }
  s_heap_low = heap_bytes_free();
  s_gen_timer = app_timer_register(1, prv_gen_step, NULL);
  if (!s_gen_timer) {
    fishgen_abort();
  }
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
    APP_LOG(APP_LOG_LEVEL_INFO, "flick ignored (%s)", fishgen_active() ? "busy" : "cooldown");
    return;
  }
  s_last_flick_ms = now;
  char seed[32];
  snprintf(seed, sizeof(seed), "flick:%lu:%d", (unsigned long)now, rand());
  APP_LOG(APP_LOG_LEVEL_INFO, "flick (axis %d)", (int)axis);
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
  dict_write_int32(iter, MESSAGE_KEY_SHOWSTATS, s_show_stats);
  dict_write_int32(iter, MESSAGE_KEY_VERTICAL, s_vertical);
  dict_write_int32(iter, MESSAGE_KEY_SOUND, s_sound);
  r = app_message_outbox_send();
  if (r != APP_MSG_OK) {
    if (s_reply_tries++ < 4) {
      app_timer_register(400, prv_send_settings_reply, NULL);
    } else {
      s_reply_tries = 0;
    }
    return;
  }
  DBG_LOG("settings reply sent");
}

// Re-lay out after a settings change; a new frame shape needs a new fish
// (it is fitted to the frame when generated).
static void prv_apply_layout(void) {
  GRect old = s_frame_rect;
  prv_compute_layout();
  layer_set_frame(s_fish_layer, s_frame_rect);
  s_name_font = prv_pick_name_font(s_name);
  layer_mark_dirty(s_fish_layer);
  layer_mark_dirty(s_labels_layer);
  if (!grect_equal(&old, &s_frame_rect) || s_bucket < 0) {
    s_bucket = -1;
    check_bucket(true);
  }
}

static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *tuple;

  tuple = dict_find(iter, MESSAGE_KEY_BORDER);
  if (tuple) {
    int b = tuple->value->int32 ? 1 : 0;
    if (b != s_border) {
      DBG_LOG("border -> %d", b);
      s_border = b;
      persist_write_int(PKEY_BORDER, s_border);
      prv_apply_layout();
    }
    // SETTINGS / SEEDMODE may be present in the same message
  }

  tuple = dict_find(iter, MESSAGE_KEY_SEEDMODE);
  if (tuple) {
    int m = tuple->value->int32 ? 1 : 0;
    if (m != s_seedmode) {
      DBG_LOG("seed mode -> %d", m);
      s_seedmode = m;
      persist_write_int(PKEY_SEEDMODE, s_seedmode);
      s_bucket = -1;  // named and seeded fish differ: always a new one
      prv_apply_layout();
      check_bucket(true);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_BGCOLOR);
  if (tuple) {
    GColor c = {.argb = (uint8_t)tuple->value->int32};
    if (c.argb != s_bg.argb) {
      DBG_LOG("bg -> %d", (int)c.argb);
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
      DBG_LOG("fish -> %d", (int)c.argb);
      s_fg = c;
      persist_write_int(PKEY_FG, c.argb);
      layer_mark_dirty(s_fish_layer);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_TEXTCOLOR);
  if (tuple) {
    GColor c = {.argb = (uint8_t)tuple->value->int32};
    if (c.argb != s_txt.argb) {
      DBG_LOG("text -> %d", (int)c.argb);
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
      DBG_LOG("line width -> %d", w);
      s_lw = w;
      persist_write_int(PKEY_LW, w);
      layer_mark_dirty(s_fish_layer);
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_FLICK);
  if (tuple) {
    int f = tuple->value->int32 ? 1 : 0;
    if (f != s_flick) {
      DBG_LOG("flick -> %d", f);
      s_flick = f;
      persist_write_int(PKEY_FLICK, f);
      prv_update_flick_subscription();
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_VERTICAL);
  if (tuple) {
    int v = tuple->value->int32 ? 1 : 0;
    if (v != s_vertical) {
      DBG_LOG("vertical -> %d", v);
      s_vertical = v;
      persist_write_int(PKEY_VERTICAL, v);
      prv_apply_layout();
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_SOUND);
  if (tuple) {
    int v = tuple->value->int32;
    v = v < 0 ? 0 : v > 2 ? 2 : v;
    if (v != s_sound) {
      DBG_LOG("sound -> %d", v);
      s_sound = v;
      persist_write_int(PKEY_SOUND, v);
      if (!v) {
        prv_snd_stop();
      }
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_SHOWSTATS);
  if (tuple) {
    int v = tuple->value->int32 ? 1 : 0;
    if (v != s_show_stats) {
      DBG_LOG("show stats -> %d", v);
      s_show_stats = v;
      persist_write_int(PKEY_STATS, v);
      if (!v && s_stats_visible) {
        prv_cancel_stats();
        layer_mark_dirty(s_labels_layer);
      }
    }
  }

  tuple = dict_find(iter, MESSAGE_KEY_GET_SETTINGS);
  if (tuple) {
    DBG_LOG("get settings");
    prv_send_settings_reply(NULL);
  }

  tuple = dict_find(iter, MESSAGE_KEY_SETTINGS);
  if (tuple) {
    int32_t iv = tuple->value->int32;
    if ((iv == Interval60 || iv == Interval1h || iv == Interval12h) &&
        iv != s_interval_s) {
      DBG_LOG("interval -> %ld", (long)iv);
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

// On launch: show the saved fish if it is still current, else make one.
static void prv_first_fish(void) {
  s_bucket = current_bucket();
  if (prv_cache_load()) {
    layer_mark_dirty(s_fish_layer);
    layer_mark_dirty(s_labels_layer);
  } else {
    prv_gen_for_bucket();
  }
}

// --- window -----------------------------------------------------------

static void prv_window_load(Window *window) {
  Layer *window_layer = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(window_layer);
  int w = bounds.size.w;

  s_win_w = w;
  s_win_h = bounds.size.h;
  prv_compute_layout();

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
  prv_snd_stop();
  prv_stop_gen();
  prv_cancel_stats();
  layer_destroy(s_fish_layer);
  layer_destroy(s_labels_layer);
}

// --- init -------------------------------------------------------------

static void prv_init(void) {
  APP_LOG(APP_LOG_LEVEL_INFO, "init");
  s_serif = fonts_get_system_font(TIME_FONT_KEY);
#ifdef DATE_FONT_RES
  s_date_font = fonts_load_custom_font(resource_get_handle(DATE_FONT_RES));
#else
  s_date_font = fonts_get_system_font(DATE_FONT_KEY);
#endif
  s_name_fonts[0] = fonts_load_custom_font(resource_get_handle(NAME_FONT_RES_0));
  s_name_fonts[1] = fonts_load_custom_font(resource_get_handle(NAME_FONT_RES_1));
  s_name_font = s_name_fonts[0];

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
  if (persist_exists(PKEY_VERTICAL)) {
    s_vertical = persist_read_int(PKEY_VERTICAL) ? 1 : 0;
  }
  if (persist_exists(PKEY_STATS)) {
    s_show_stats = persist_read_int(PKEY_STATS) ? 1 : 0;
  }
  if (persist_exists(PKEY_SOUND)) {
    int v = persist_read_int(PKEY_SOUND);
    s_sound = v < 0 ? 0 : v > 2 ? 2 : v;
  }
  s_stats_font = fonts_get_system_font(STATS_FONT_KEY);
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
  prv_first_fish();
}

static void prv_deinit(void) {
  prv_cache_save();
  prv_stop_gen();
  prv_free_fish();
  if (s_tap_subscribed) {
    accel_tap_service_unsubscribe();
  }
  tick_timer_service_unsubscribe();
  app_message_deregister_callbacks();
  window_destroy(s_window);
#ifdef DATE_FONT_RES
  fonts_unload_custom_font(s_date_font);
#endif
  fonts_unload_custom_font(s_name_fonts[0]);
  fonts_unload_custom_font(s_name_fonts[1]);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
}
