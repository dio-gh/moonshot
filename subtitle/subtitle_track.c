// Glue from subtitle bytes to the render model in subtitle_track.h.
//
// All parsing of untrusted bytes is in the Wuffs package `subtitle`: PGS in
// pgs.wuffs; the ASS/SSA script structure ([Script Info] keys, Format,
// Style and Dialogue lines, [Fonts] entries, Matroska ASS block fields) and
// SubRip cue blocks in script.wuffs; and the text inside them (override
// tags, markup, entities, numbers, colours, clocks, UTF-8) in text.wuffs.
// This file is glue: it allocates, copies the Wuffs results into its
// structures and matches the spans the lexer returns against known names.
#include "subtitle_track.h"

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__SUBTITLE
#ifdef WUFFS_VP9_VIEWER
#define WUFFS_NONMONOLITHIC
#else
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-subtitle.c"

enum { MAX_PATH_OPS = 1 << 16, MAX_EVENT_TEXT = 1 << 16, MAX_RUNS = 1024, MAX_STYLES = 1024, MAX_EVENTS = 1 << 20 };

struct pgs_state {
  wuffs_subtitle__pgs_decoder* decoder;
  uint8_t* arena;
  int64_t open_event;  // index of the event still showing, or -1
};

struct state {
  struct pgs_state pgs;
  struct sub_storage_budget* storage;
  wuffs_subtitle__ass_script* ass;  // Matroska header and blocks, track-owned.
  int64_t arrivals;
  int64_t* end_groups;
};

static struct state* state_of(struct sub_track* t) { return (struct state*)t->state; }

static bool charge(struct sub_track* t, size_t bytes) {
  struct sub_storage_budget* s = state_of(t)->storage;
  if (!s) return true;
  if (s->exhausted || bytes > s->remaining) {
    s->exhausted = true;
    return false;
  }
  s->remaining -= bytes;
  return true;
}

bool sub_track_bind_storage(struct sub_track* t, struct sub_storage_budget* storage) {
  if (!t || !storage || !t->state || t->event_count || t->event_capacity ||
      state_of(t)->storage || state_of(t)->arrivals) return false;
  state_of(t)->storage = storage;
  return charge(t, sizeof *t + sizeof(struct state) + t->style_count * sizeof *t->styles +
                   (state_of(t)->ass ? sizeof__wuffs_subtitle__ass_script() : 0));
}

// ---------------- small text helpers (bounded, never NUL-dependent)

struct span { const char* p; size_t n; };

// Every byte-level scan of subtitle text goes through the Wuffs lexer
// (text.wuffs); C only compares the spans it returns with known names. One
// lexer per thread: the indexer and sidecar loads parse on their own threads.
#if defined(_WIN32)
#define SUB_THREAD_LOCAL __declspec(thread)
#else
#define SUB_THREAD_LOCAL __thread
#endif
static SUB_THREAD_LOCAL wuffs_subtitle__text_lexer* tl_lexer;

static SUB_THREAD_LOCAL wuffs_subtitle__text_lexer* tl_nested;

static wuffs_subtitle__text_lexer* lexer(void) {
  // Allocated once per parsing thread and kept for the process lifetime.
  if (!tl_lexer) tl_lexer = wuffs_subtitle__text_lexer__alloc();
  return tl_lexer;
}

// A second lexer for the tag list inside \t(...), which is tokenized while
// the outer event text is (number!, color! and split_args! on lexer() do not
// disturb an outer next_token! scan).
static wuffs_subtitle__text_lexer* nested_lexer(void) {
  if (!tl_nested) tl_nested = wuffs_subtitle__text_lexer__alloc();
  return tl_nested;
}

static wuffs_base__slice_u8 slice_of(struct span s) {
  return wuffs_base__make_slice_u8((uint8_t*)s.p, s.n);
}

static struct span trim(struct span s) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L || !s.n) return s;
  wuffs_subtitle__text_lexer__trim(L, slice_of(s), 0, s.n);
  uint64_t a = wuffs_subtitle__text_lexer__trimmed_start(L), b = wuffs_subtitle__text_lexer__trimmed_end(L);
  if (a > b || b > s.n) return (struct span){s.p, 0};
  return (struct span){s.p + a, (size_t)(b - a)};
}

// Name matching (glue): compares a span the lexer found with a known name.
static bool span_ieq(struct span s, const char* lit) {
  size_t n = strlen(lit);
  if (s.n != n) return false;
  for (size_t i = 0; i < n; ++i) {
    char a = s.p[i], b = lit[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

// Saturating double to int (no undefined conversion of huge numbers).
static int to_int(double v) {
  if (!(v > -1e9)) return v != v ? 0 : -1000000000;
  if (v > 1e9) return 1000000000;
  return (int)v;
}

// A Wuffs number (magnitude in thousandths and sign) as a double.
static double fixed_number(uint64_t magnitude, uint32_t negative) {
  double v = (double)magnitude / 1000.0;
  return negative ? -v : v;
}

static double span_number(struct span s, size_t* used) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L) { if (used) *used = 0; return 0; }
  wuffs_subtitle__text_lexer__number(L, slice_of(s), 0, s.n);
  if (used) *used = (size_t)wuffs_subtitle__text_lexer__number_used(L);
  return fixed_number(wuffs_subtitle__text_lexer__number_magnitude(L), wuffs_subtitle__text_lexer__number_negative(L));
}

static uint32_t span_color(struct span s, bool* ok) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L) { if (ok) *ok = false; return 0; }
  wuffs_subtitle__text_lexer__color(L, slice_of(s), 0, s.n);
  if (ok) *ok = wuffs_subtitle__text_lexer__color_ok(L) != 0;
  return wuffs_subtitle__text_lexer__color_value(L);
}

// One code point from p[0 .. n), n > 0.
static size_t utf8_decode(const char* p, size_t n, uint32_t* cp) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L) { *cp = 0xFFFD; return 1; }
  uint64_t r = wuffs_subtitle__text_lexer__utf8_next(L, wuffs_base__make_slice_u8((uint8_t*)p, n), 0);
  *cp = (uint32_t)r;
  size_t used = (size_t)(r >> 32);
  return used >= 1 && used <= n ? used : 1;
}

// Style, \fn and SRT face= all use this one gate. A rejected family gets
// the same first fallback as an unavailable one in the viewer.
static void set_face(struct span name, wchar_t out[64]) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L || !wuffs_subtitle__text_lexer__face_name(L, slice_of(name))) {
    memcpy(out, L"Arial", 6 * sizeof(*out));
    return;
  }
  for (uint32_t i = 0; i < 64; i++) {
    out[i] = (wchar_t)wuffs_subtitle__text_lexer__face_unit(L, i);
    if (!out[i]) break;
  }
}

// ---------------- styles

static struct sub_style default_style(void) {
  // FFmpeg's ff_ass_subtitle_header_default: Arial 16, white, black outline 1.
  struct sub_style s;
  memset(&s, 0, sizeof s);
  memcpy(s.name, "Default", 8);
  memcpy(s.font, L"Arial", 6 * sizeof(wchar_t));
  s.size = 16;
  s.colors[0] = 0x00FFFFFF; s.colors[1] = 0x00FFFFFF; s.colors[2] = 0x00000000; s.colors[3] = 0x00000000;
  s.scale_x = s.scale_y = 100;
  s.border_style = 1;
  s.outline = 1;
  s.shadow = 0;
  s.alignment = 2;
  s.margin_l = s.margin_r = s.margin_v = 10;
  return s;
}

static int legacy_alignment(int a) {
  // SSA v4 \a: 1-3 bottom, +4 top, +8 middle.
  int h = a & 3;
  if (!h) h = 2;
  if (a & 4) return 6 + h;
  if (a & 8) return 3 + h;
  return h;
}

static void add_style(struct sub_track* t, struct sub_style s) {
  if (t->style_count >= MAX_STYLES) return;
  struct sub_style* grown = realloc(t->styles, (t->style_count + 1) * sizeof *grown);
  if (!grown) return;
  t->styles = grown;
  t->styles[t->style_count++] = s;
}

static const struct sub_style* find_style(const struct sub_track* t, struct span name) {
  name = trim(name);
  while (name.n && name.p[0] == '*') { name.p++; name.n--; }
  for (uint32_t i = 0; i < t->style_count; ++i) {
    if (span_ieq(name, t->styles[i].name)) return &t->styles[i];
  }
  for (uint32_t i = 0; i < t->style_count; ++i) {
    if (span_ieq((struct span){"Default", 7}, t->styles[i].name)) return &t->styles[i];
  }
  return t->style_count ? &t->styles[0] : NULL;
}

// A span src[a .. b) of text that a Wuffs reader returned, or an empty one.
static struct span sub_span(struct span text, uint64_t a, uint64_t b) {
  if (a > b || b > text.n) return (struct span){text.p, 0};
  return (struct span){text.p + a, (size_t)(b - a)};
}

// A Style line (script.wuffs read its fields by the section's Format line).
static void add_parsed_style(struct sub_track* t, wuffs_subtitle__ass_script* S, struct span text) {
  struct sub_style s = default_style();
  const bool v4plus = !wuffs_subtitle__ass_script__style_legacy(S);
  for (uint32_t k = 0; k <= WUFFS_SUBTITLE__STYLE_ENCODING; ++k) {
    if (!wuffs_subtitle__ass_script__style_has(S, k)) continue;
    struct span v = sub_span(text, wuffs_subtitle__ass_script__style_start(S, k), wuffs_subtitle__ass_script__style_end(S, k));
    const double num = fixed_number(wuffs_subtitle__ass_script__style_magnitude(S, k),
                                    wuffs_subtitle__ass_script__style_negative(S, k));
    const uint32_t color = wuffs_subtitle__ass_script__style_color(S, k);
    switch (k) {
      case WUFFS_SUBTITLE__STYLE_NAME: { size_t m = v.n < sizeof s.name - 1 ? v.n : sizeof s.name - 1; memcpy(s.name, v.p, m); s.name[m] = 0; break; }
      case WUFFS_SUBTITLE__STYLE_FONTNAME: set_face(v, s.font); break;
      case WUFFS_SUBTITLE__STYLE_FONTSIZE: s.size = (float)num; break;
      case WUFFS_SUBTITLE__STYLE_PRIMARY_COLOUR: s.colors[0] = color; break;
      case WUFFS_SUBTITLE__STYLE_SECONDARY_COLOUR: s.colors[1] = color; break;
      case WUFFS_SUBTITLE__STYLE_OUTLINE_COLOUR: s.colors[2] = color; break;  // or TertiaryColour
      case WUFFS_SUBTITLE__STYLE_BACK_COLOUR: s.colors[3] = color; break;
      case WUFFS_SUBTITLE__STYLE_BOLD: s.bold = num != 0; break;
      case WUFFS_SUBTITLE__STYLE_ITALIC: s.italic = num != 0; break;
      case WUFFS_SUBTITLE__STYLE_UNDERLINE: s.underline = num != 0; break;
      case WUFFS_SUBTITLE__STYLE_STRIKEOUT: s.strike = num != 0; break;
      case WUFFS_SUBTITLE__STYLE_SCALE_X: s.scale_x = (float)num; break;
      case WUFFS_SUBTITLE__STYLE_SCALE_Y: s.scale_y = (float)num; break;
      case WUFFS_SUBTITLE__STYLE_SPACING: s.spacing = (float)num; break;
      case WUFFS_SUBTITLE__STYLE_ANGLE: s.angle = (float)num; break;
      case WUFFS_SUBTITLE__STYLE_BORDER_STYLE: s.border_style = to_int(num); break;
      case WUFFS_SUBTITLE__STYLE_OUTLINE: s.outline = (float)num; break;
      case WUFFS_SUBTITLE__STYLE_SHADOW: s.shadow = (float)num; break;
      case WUFFS_SUBTITLE__STYLE_ALIGNMENT: s.alignment = v4plus ? to_int(num) : legacy_alignment(to_int(num)); break;
      case WUFFS_SUBTITLE__STYLE_MARGIN_L: s.margin_l = to_int(num); break;
      case WUFFS_SUBTITLE__STYLE_MARGIN_R: s.margin_r = to_int(num); break;
      case WUFFS_SUBTITLE__STYLE_MARGIN_V: s.margin_v = to_int(num); break;
      case WUFFS_SUBTITLE__STYLE_ENCODING: s.bidi_auto = num == -1; break;
    }
  }
  if (s.alignment < 1 || s.alignment > 9) s.alignment = 2;
  if (!(s.size > 0) || s.size > 10000) s.size = 16;
  if (!(s.scale_x > 0) || s.scale_x > 10000) s.scale_x = 100;
  if (!(s.scale_y > 0) || s.scale_y > 10000) s.scale_y = 100;
  if (!(s.outline >= 0) || s.outline > 1000) s.outline = 0;
  if (!(s.shadow >= 0) || s.shadow > 1000) s.shadow = 0;
  add_style(t, s);
}

enum { MAX_EMBEDDED_FONTS = 64, MAX_EMBEDDED_FONT_BYTES = 64 << 20 };

// Decode one [Fonts] entry: its data lines src (line breaks included,
// skipped by the decoder) through the Wuffs lexer. The name (a file name)
// is kept as a label only: nothing opens or looks it up. The decoded bytes
// reach the renderer only through the font gate (sub_font_acceptable,
// font.wuffs), like attached fonts.
static void add_embedded_font(struct sub_track* t, struct span name, struct span data) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L || !data.n || t->font_count >= MAX_EMBEDDED_FONTS) return;
  size_t total = 0;
  for (uint32_t i = 0; i < t->font_count; ++i) total += t->fonts[i].size;
  size_t cap = data.n / 4 * 3 + 3;
  if (total + cap > MAX_EMBEDDED_FONT_BYTES) return;
  uint8_t* bytes = malloc(cap);
  if (!bytes) return;
  uint64_t n = wuffs_subtitle__text_lexer__decode_font(L, slice_of(data), wuffs_base__make_slice_u8(bytes, cap));
  struct sub_embedded_font* grown = realloc(t->fonts, (t->font_count + 1) * sizeof *grown);
  if (!n || !grown) { free(bytes); if (grown) t->fonts = grown; return; }
  t->fonts = grown;
  struct sub_embedded_font* f = &t->fonts[t->font_count++];
  memset(f, 0, sizeof *f);
  size_t k = name.n < sizeof f->name - 1 ? name.n : sizeof f->name - 1;
  memcpy(f->name, name.p, k);
  f->data = bytes;
  f->size = (size_t)n;
}

// The script header through script.wuffs: [Script Info] keys, Style lines
// and [Fonts] entries (S records the Dialogue column order on the way).
// Other sections ([Graphics], [Aegisub Project Garbage], ...) are skipped
// by the reader.
static void parse_header(struct sub_track* t, struct span text, wuffs_subtitle__ass_script* S,
                         const volatile long* cancel) {
  const wuffs_base__slice_u8 src = slice_of(text);
  for (size_t guard = 0; guard <= text.n + 1; ++guard) {
    if (cancel && *cancel) break;
    const uint32_t item = wuffs_subtitle__ass_script__next_header_item(S, src);
    if (item == WUFFS_SUBTITLE__ITEM_END) break;
    if (item == WUFFS_SUBTITLE__ITEM_INFO) {
      const double v = fixed_number(wuffs_subtitle__ass_script__value_magnitude(S),
                                    wuffs_subtitle__ass_script__value_negative(S));
      const bool yes = wuffs_subtitle__ass_script__value_yes(S) != 0;
      switch (wuffs_subtitle__ass_script__info_key(S)) {
        case WUFFS_SUBTITLE__INFO_PLAY_RES_X: t->play_res_x = to_int(v); break;
        case WUFFS_SUBTITLE__INFO_PLAY_RES_Y: t->play_res_y = to_int(v); break;
        case WUFFS_SUBTITLE__INFO_LAYOUT_RES_X: t->layout_res_x = to_int(v); break;
        case WUFFS_SUBTITLE__INFO_LAYOUT_RES_Y: t->layout_res_y = to_int(v); break;
        case WUFFS_SUBTITLE__INFO_WRAP_STYLE: t->wrap_style = to_int(v); break;
        case WUFFS_SUBTITLE__INFO_SCALED_BORDER_AND_SHADOW: t->scaled_border_and_shadow = yes; break;
        case WUFFS_SUBTITLE__INFO_KERNING: t->kerning = yes; break;
      }
    } else if (item == WUFFS_SUBTITLE__ITEM_STYLE) {
      add_parsed_style(t, S, text);
    } else if (item == WUFFS_SUBTITLE__ITEM_FONT) {
      add_embedded_font(t,
          sub_span(text, wuffs_subtitle__ass_script__font_name_start(S), wuffs_subtitle__ass_script__font_name_end(S)),
          sub_span(text, wuffs_subtitle__ass_script__font_data_start(S), wuffs_subtitle__ass_script__font_data_end(S)));
    }
  }
  // VSFilter/libass PlayRes defaults: one given, derive the other; neither: 384x288.
  // to_int saturates at 1e9, so the derived value is computed in 64 bits and
  // clamped with the given one (no signed overflow on a hostile script).
  int64_t px = t->play_res_x, py = t->play_res_y;
  if (px <= 0 && py <= 0) { px = 384; py = 288; }
  else if (py <= 0) py = px == 1280 ? 1024 : px * 3 / 4;
  else if (px <= 0) px = py == 1024 ? 1280 : py * 4 / 3;
  t->play_res_x = (int)(px > 65536 ? 65536 : px);
  t->play_res_y = (int)(py > 65536 ? 65536 : py);
  // libass uses LayoutRes only when both are positive.
  if (t->layout_res_x <= 0 || t->layout_res_y <= 0 || t->layout_res_x > 65536 || t->layout_res_y > 65536)
    t->layout_res_x = t->layout_res_y = 0;
  if (t->wrap_style < 0 || t->wrap_style > 3) t->wrap_style = 0;
}

// ---------------- events

struct builder {
  struct sub_track* track;
  struct sub_event ev;
  struct sub_run cur;       // current run attributes
  const struct sub_style* base;
  wchar_t* text;            // owned buffer for every run's text
  size_t text_len, text_cap;
  size_t run_start;         // text offset where the current run starts
  struct sub_run* runs;
  uint32_t run_count, run_cap;
  bool truncated;
  int drawing;              // \p level: text is a drawing while > 0
  double now_ms;            // time (from start) that \t and karaoke resolve at
  double duration_ms;
  int k_type;               // karaoke of the current syllable (K_*)
  double k_start, k_dur, k_accum;  // ms from the event start
  uint32_t k_count;         // \k tags so far (the current syllable's number)
  bool animated;            // \t or karaoke seen
  bool clip_set, org_set;
  struct sub_path_op* paths;
  uint32_t path_count, path_cap;
};

enum { K_NONE, K_FILL, K_SWEEP, K_OUTLINE };

static void run_from_style(struct sub_run* r, const struct sub_style* s) {
  memset(r, 0, sizeof *r);
  r->kind = SUB_RUN_TEXT;
  memcpy(r->font, s->font, sizeof r->font);
  r->size = s->size;
  memcpy(r->colors, s->colors, sizeof r->colors);
  r->bold = s->bold; r->italic = s->italic; r->underline = s->underline; r->strike = s->strike;
  r->outline_x = r->outline_y = s->outline;
  r->shadow_x = r->shadow_y = s->shadow;
  r->scale_x = s->scale_x; r->scale_y = s->scale_y;
  r->spacing = s->spacing;
  r->border_style = s->border_style;
  r->frz = s->angle;
  r->karaoke_fill = -1;
}

static void push_run(struct builder* b, int kind) {
  if (b->run_count >= MAX_RUNS) { b->truncated = true; return; }
  struct sub_run* grown = realloc(b->runs, (b->run_count + 1) * sizeof *grown);
  if (!grown) { b->truncated = true; return; }
  b->runs = grown;
  b->run_cap = b->run_count + 1;
  struct sub_run r = b->cur;
  r.kind = kind;
  if (b->k_type != K_NONE) {
    r.karaoke_syllable = b->k_count;
    // Karaoke at now_ms: unfilled text shows the secondary colour.
    double done = b->k_dur > 0 ? (b->now_ms - b->k_start) / b->k_dur : (b->now_ms >= b->k_start ? 1 : 0);
    bool filled = b->k_type == K_SWEEP ? done >= 1 : b->now_ms >= b->k_start;
    if (b->k_type == K_SWEEP && done > 0 && done < 1) {
      r.karaoke_fill = (float)done;
    } else if (!filled) {
      r.colors[SUB_COLOR_PRIMARY] = r.colors[SUB_COLOR_SECONDARY];
      if (b->k_type == K_OUTLINE) r.colors[SUB_COLOR_OUTLINE] |= 0xFF000000u;
    }
  }
  // Offsets for now; fixed up to pointers once text stops growing.
  r.text = (const wchar_t*)(uintptr_t)b->run_start;
  r.length = kind == SUB_RUN_TEXT ? (uint32_t)(b->text_len - b->run_start) : 0;
  b->runs[b->run_count++] = r;
  b->run_start = b->text_len;
}

static void flush_text(struct builder* b) {
  if (b->text_len > b->run_start) push_run(b, SUB_RUN_TEXT);
}

static void put_char(struct builder* b, uint32_t cp) {
  if (b->drawing > 0) return;
  if (b->text_len + 2 >= b->text_cap) {
    if (b->text_cap >= MAX_EVENT_TEXT) { b->truncated = true; return; }
    size_t cap = b->text_cap ? b->text_cap * 2 : 128;
    wchar_t* grown = realloc(b->text, cap * sizeof *grown);
    if (!grown) { b->truncated = true; return; }
    b->text = grown;
    b->text_cap = cap;
  }
  if (cp >= 0x10000) {
    cp -= 0x10000;
    b->text[b->text_len++] = (wchar_t)(0xD800 + (cp >> 10));
    b->text[b->text_len++] = (wchar_t)(0xDC00 + (cp & 0x3FF));
  } else {
    b->text[b->text_len++] = (wchar_t)cp;
  }
}

static void hard_break(struct builder* b) {
  if (b->drawing > 0) return;
  flush_text(b);
  push_run(b, SUB_RUN_HARD_BREAK);
}

// Arguments of \tag(a,b,...) into nums; returns the count.
static size_t paren_args(struct span s, double* nums, size_t max, struct span* raw) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L || !s.n || s.p[0] != '(') return 0;
  wuffs_subtitle__text_lexer__split_args(L, slice_of(s), 0, s.n);
  uint32_t count = wuffs_subtitle__text_lexer__arg_count(L);
  struct span list[8];
  size_t n = 0;
  for (uint32_t i = 0; i < count && i < 8 && n < max; ++i, ++n) {
    uint64_t a = wuffs_subtitle__text_lexer__arg_start(L, i), b = wuffs_subtitle__text_lexer__arg_end(L, i);
    list[n] = (struct span){s.p + a, (size_t)(b - a)};
  }
  for (size_t i = 0; i < n; ++i) {
    if (raw) raw[i] = list[i];
    nums[i] = span_number(list[i], NULL);
  }
  return n;
}

// ---- Drawings (\p and vector \clip): commands lexed by drawing_token!.

static bool push_op(struct builder* b, int op, double x, double y) {
  if (b->path_count >= MAX_PATH_OPS) { b->truncated = true; return false; }
  if (b->path_count == b->path_cap) {
    uint32_t cap = b->path_cap ? b->path_cap * 2 : 64;
    struct sub_path_op* grown = realloc(b->paths, cap * sizeof *grown);
    if (!grown) { b->truncated = true; return false; }
    b->paths = grown;
    b->path_cap = cap;
  }
  b->paths[b->path_count++] = (struct sub_path_op){op, (float)x, (float)y};
  return true;
}

// Uniform cubic B-spline through pts[0 .. n) as cubics (libass converts
// s/p/c splines the same way); closed wraps around.
static void push_spline(struct builder* b, const double* pts, size_t n, bool closed) {
  if (n < 4 && !closed) {
    for (size_t i = 1; i < n; ++i) push_op(b, SUB_PATH_LINE, pts[2 * i], pts[2 * i + 1]);
    return;
  }
  if (n < 3) return;
  size_t segments = closed ? n : n - 3;
  for (size_t i = 0; i < segments; ++i) {
    const double* p0 = &pts[2 * (i % n)];
    const double* p1 = &pts[2 * ((i + 1) % n)];
    const double* p2 = &pts[2 * ((i + 2) % n)];
    const double* p3 = &pts[2 * ((i + 3) % n)];
    if (i == 0) push_op(b, SUB_PATH_LINE, (p0[0] + 4 * p1[0] + p2[0]) / 6, (p0[1] + 4 * p1[1] + p2[1]) / 6);
    push_op(b, SUB_PATH_CUBIC, (2 * p1[0] + p2[0]) / 3, (2 * p1[1] + p2[1]) / 3);
    push_op(b, SUB_PATH_CUBIC, (p1[0] + 2 * p2[0]) / 3, (p1[1] + 2 * p2[1]) / 3);
    push_op(b, SUB_PATH_CUBIC, (p1[0] + 4 * p2[0] + p3[0]) / 6, (p1[1] + 4 * p2[1] + p3[1]) / 6);
  }
}

// Append the drawing in s to b->paths; returns the number of ops added.
static uint32_t parse_drawing(struct builder* b, struct span s) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L) return 0;
  uint32_t first = b->path_count;
  int cmd = 0;
  double nums[6];
  int have = 0;
  double spline[2 * 256];
  size_t spline_n = 0;
  double cx = 0, cy = 0;
  bool open = false;
  wuffs_base__slice_u8 src = slice_of(s);
  uint64_t pos = 0;
  for (size_t guard = 0; guard <= s.n + 1; ++guard) {
    uint32_t tok = wuffs_subtitle__text_lexer__drawing_token(L, src, pos, s.n);
    pos = wuffs_subtitle__text_lexer__drawing_next(L);
    if (tok != 1 && cmd == 's' && spline_n) {
      bool closed = tok == 'c';
      push_spline(b, spline, spline_n, closed);
      spline_n = 0;
      if (closed) { cmd = 0; continue; }
    }
    if (tok == 0) break;
    if (tok != 1) {
      if (tok == 'p' && cmd == 's') continue;  // extends the spline
      if (tok == 'c') { if (open) push_op(b, SUB_PATH_CLOSE, cx, cy); open = false; cmd = 0; continue; }
      cmd = (int)tok;
      have = 0;
      if (cmd == 's') { spline[0] = cx; spline[1] = cy; spline_n = 1; }
      continue;
    }
    double v = (double)wuffs_subtitle__text_lexer__number_magnitude(L) / 1000.0;
    if (wuffs_subtitle__text_lexer__number_negative(L)) v = -v;
    if (have < 6) nums[have++] = v;
    if (cmd == 'm' || cmd == 'n') {
      if (have == 2) {
        if (cmd == 'm' && open) push_op(b, SUB_PATH_CLOSE, cx, cy);
        cx = nums[0]; cy = nums[1];
        push_op(b, SUB_PATH_MOVE, cx, cy);
        open = true;
        have = 0;
      }
    } else if (cmd == 'l') {
      if (have == 2) { cx = nums[0]; cy = nums[1]; push_op(b, SUB_PATH_LINE, cx, cy); have = 0; }
    } else if (cmd == 'b') {
      if (have == 6) {
        push_op(b, SUB_PATH_CUBIC, nums[0], nums[1]);
        push_op(b, SUB_PATH_CUBIC, nums[2], nums[3]);
        push_op(b, SUB_PATH_CUBIC, nums[4], nums[5]);
        cx = nums[4]; cy = nums[5];
        have = 0;
      }
    } else if (cmd == 's' || cmd == 'p') {
      if (have == 2) {
        if (spline_n < 256) { spline[2 * spline_n] = nums[0]; spline[2 * spline_n + 1] = nums[1]; spline_n++; }
        cx = nums[0]; cy = nums[1];
        have = 0;
        cmd = 's';
      }
    } else {
      have = 0;
    }
  }
  if (cmd == 's' && spline_n) push_spline(b, spline, spline_n, false);
  if (open) push_op(b, SUB_PATH_CLOSE, cx, cy);
  // A drawing must start with a move.
  if (b->path_count > first && b->paths[first].op != SUB_PATH_MOVE) {
    b->path_count = first;
    return 0;
  }
  return b->path_count - first;
}

static void push_drawing(struct builder* b, struct span s) {
  flush_text(b);
  uint32_t first = b->path_count;
  uint32_t n = parse_drawing(b, s);
  if (!n) return;
  if (b->run_count >= MAX_RUNS) { b->truncated = true; return; }
  b->cur.path_first = first;
  b->cur.path_count = n;
  b->cur.drawing_scale = (float)ldexp(1.0, 1 - (b->drawing > 30 ? 30 : b->drawing));
  push_run(b, SUB_RUN_DRAWING);
  b->cur.path_first = b->cur.path_count = 0;
  b->cur.drawing_scale = 0;
}

// ---- Override tags

// Set *field to v, or with k >= 0 (inside \t) move it the fraction k
// towards v.
static void setf(float* field, double v, double k) {
  if (k < 0) *field = (float)v;
  else *field = (float)(*field + (v - *field) * k);
}

static uint32_t lerp_color(uint32_t from, uint32_t to, double k, uint32_t mask) {
  uint32_t out = from & ~mask;
  for (int shift = 0; shift < 32; shift += 8) {
    if (!((mask >> shift) & 0xFF)) continue;
    double a = (from >> shift) & 0xFF, z = (to >> shift) & 0xFF;
    double v = k < 0 ? z : a + (z - a) * k;
    out |= ((uint32_t)(v + 0.5) & 0xFF) << shift;
  }
  return out;
}

static void color_tag(struct builder* b, int which, struct span v, double k) {
  bool ok;
  uint32_t c = span_color(v, &ok);
  if (!ok) {
    if (k >= 0) return;
    c = b->base->colors[which];
  }
  b->cur.colors[which] = lerp_color(b->cur.colors[which], c, k, 0x00FFFFFFu);
}

static void alpha_tag(struct builder* b, int which, struct span v, double k) {
  bool ok;
  uint32_t a = span_color(v, &ok) & 0xFF;
  if (!ok) {
    if (k >= 0) return;
    a = b->base->colors[which] >> 24;
  }
  b->cur.colors[which] = lerp_color(b->cur.colors[which], a << 24, k, 0xFF000000u);
}

// A numeric tag: the argument, or (no argument, outside \t) the style value.
static bool num_arg(struct span a, double k, double style_value, double* out) {
  if (a.n) { size_t used; double v = span_number(a, &used); if (!used) return false; *out = v; return true; }
  if (k >= 0) return false;
  *out = style_value;
  return true;
}

static void apply_tags(struct builder* b, struct span list, bool* positioned, double k);

// One override tag (without the backslash). k < 0: a plain tag; k in
// [0, 1]: inside \t, animatable tags move the fraction k towards their
// value and the others are ignored (as libass).
static void apply_tag(struct builder* b, struct span t, bool* positioned, double k) {
  struct span raw[8];
  double nums[8], v;
  const bool anim = k >= 0;
  t = trim(t);
  if (!t.n) return;
  if (!anim) flush_text(b);
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L) return;
  uint32_t tag = wuffs_subtitle__text_lexer__override_tag(L, slice_of(t));
  size_t size = wuffs_subtitle__text_lexer__override_size(L);
  uint32_t component = wuffs_subtitle__text_lexer__override_component(L);
  if (!size || size > t.n || component >= 4) return;
  struct span a = {t.p + size, t.n - size};
  if (tag == WUFFS_SUBTITLE__TAG_XBORD) { if (num_arg(a, k, b->base->outline, &v)) setf(&b->cur.outline_x, v < 0 ? 0 : v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_YBORD) { if (num_arg(a, k, b->base->outline, &v)) setf(&b->cur.outline_y, v < 0 ? 0 : v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_BORD) { if (num_arg(a, k, b->base->outline, &v)) { v = v < 0 ? 0 : v; setf(&b->cur.outline_x, v, k); setf(&b->cur.outline_y, v, k); } }
  else if (tag == WUFFS_SUBTITLE__TAG_XSHAD) { if (num_arg(a, k, b->base->shadow, &v)) setf(&b->cur.shadow_x, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_YSHAD) { if (num_arg(a, k, b->base->shadow, &v)) setf(&b->cur.shadow_y, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_SHAD) { if (num_arg(a, k, b->base->shadow, &v)) { v = v < 0 ? 0 : v; setf(&b->cur.shadow_x, v, k); setf(&b->cur.shadow_y, v, k); } }
  else if (tag == WUFFS_SUBTITLE__TAG_FSCX) { if (num_arg(a, k, b->base->scale_x, &v)) setf(&b->cur.scale_x, v < 0 ? 0 : v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FSCY) { if (num_arg(a, k, b->base->scale_y, &v)) setf(&b->cur.scale_y, v < 0 ? 0 : v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FSC) { if (!anim && !a.n) { b->cur.scale_x = b->base->scale_x; b->cur.scale_y = b->base->scale_y; } }
  else if (tag == WUFFS_SUBTITLE__TAG_FSP) { if (num_arg(a, k, b->base->spacing, &v)) setf(&b->cur.spacing, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FRX) { if (num_arg(a, k, 0, &v)) setf(&b->cur.frx, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FRY) { if (num_arg(a, k, 0, &v)) setf(&b->cur.fry, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FRZ) { if (num_arg(a, k, b->base->angle, &v)) setf(&b->cur.frz, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FAX) { if (num_arg(a, k, 0, &v)) setf(&b->cur.fax, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FAY) { if (num_arg(a, k, 0, &v)) setf(&b->cur.fay, v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_FS || tag == WUFFS_SUBTITLE__TAG_FS_RELATIVE) {
    if (!a.n) { if (!anim) b->cur.size = b->base->size; }
    else if (tag == WUFFS_SUBTITLE__TAG_FS_RELATIVE) { if (!anim) b->cur.size *= (float)(1 + span_number(a, NULL) / 10); }
    else { v = span_number(a, NULL); if (v > 0) setf(&b->cur.size, v, k); }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_FN) {
    if (anim) return;
    if (a.n) set_face(trim(a), b->cur.font);
    else memcpy(b->cur.font, b->base->font, sizeof b->cur.font);
  }
  else if (tag == WUFFS_SUBTITLE__TAG_FE) {
    // The initial font encoding controls bidi layout, not UTF decoding.
    if (!anim && !b->run_count && !b->text_len)
      b->ev.bidi_auto = a.n ? span_number(a, NULL) == -1 : b->base->bidi_auto;
  }
  else if (tag == WUFFS_SUBTITLE__TAG_FADE) {
    if (anim) return;
    size_t n = paren_args(a, nums, 7, NULL);
    if (n == 7) { b->ev.fade_mode = SUB_FADE_COMPLEX; for (int i = 0; i < 7; ++i) b->ev.fade[i] = to_int(nums[i]); }
    else if (n == 2) { b->ev.fade_mode = SUB_FADE_SIMPLE; b->ev.fade[0] = to_int(nums[0]); b->ev.fade[1] = to_int(nums[1]); }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_FAD) {
    if (!anim && paren_args(a, nums, 2, NULL) == 2) { b->ev.fade_mode = SUB_FADE_SIMPLE; b->ev.fade[0] = to_int(nums[0]); b->ev.fade[1] = to_int(nums[1]); }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_POS) {
    if (!anim && !*positioned && paren_args(a, nums, 2, NULL) == 2) {
      b->ev.has_pos = true; b->ev.pos_x = (float)nums[0]; b->ev.pos_y = (float)nums[1]; *positioned = true;
    }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_MOVE) {
    size_t n = anim ? 0 : paren_args(a, nums, 6, NULL);
    if (!*positioned && (n == 4 || n == 6)) {
      b->ev.has_pos = b->ev.has_move = true;
      b->ev.pos_x = (float)nums[0]; b->ev.pos_y = (float)nums[1];
      b->ev.move_x2 = (float)nums[2]; b->ev.move_y2 = (float)nums[3];
      if (n == 6) { b->ev.move_t1_ms = to_int(nums[4]); b->ev.move_t2_ms = to_int(nums[5]); }
      *positioned = true;
    }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_ORG) {
    if (!anim && !b->org_set && paren_args(a, nums, 2, NULL) == 2) {
      b->ev.has_org = true; b->ev.org_x = (float)nums[0]; b->ev.org_y = (float)nums[1]; b->org_set = true;
    }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_ICLIP || tag == WUFFS_SUBTITLE__TAG_CLIP) {
    bool inverse = tag == WUFFS_SUBTITLE__TAG_ICLIP;
    size_t n = paren_args(a, nums, 4, raw);
    if (n == 4) {
      if (anim && b->ev.clip_mode == SUB_CLIP_RECT) {
        setf(&b->ev.clip_x1, nums[0], k); setf(&b->ev.clip_y1, nums[1], k);
        setf(&b->ev.clip_x2, nums[2], k); setf(&b->ev.clip_y2, nums[3], k);
      } else if (!anim) {
        b->ev.clip_mode = SUB_CLIP_RECT; b->ev.clip_inverse = inverse;
        b->ev.clip_x1 = (float)nums[0]; b->ev.clip_y1 = (float)nums[1];
        b->ev.clip_x2 = (float)nums[2]; b->ev.clip_y2 = (float)nums[3];
      }
    } else if (!anim && (n == 1 || n == 2)) {
      int scale = n == 2 ? to_int(nums[0]) : 1;
      if (scale < 1) scale = 1;
      if (scale > 30) scale = 30;
      uint32_t first = b->path_count;
      uint32_t count = parse_drawing(b, raw[n - 1]);
      if (count) {
        b->ev.clip_mode = SUB_CLIP_VECTOR; b->ev.clip_inverse = inverse;
        b->ev.clip_first = first; b->ev.clip_count = count;
        b->ev.clip_scale = (float)ldexp(1.0, 1 - scale);
      }
    }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_BLUR) { if (num_arg(a, k, 0, &v)) setf(&b->cur.blur, v < 0 ? 0 : v > 100 ? 100 : v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_BE) { if (num_arg(a, k, 0, &v)) setf(&b->cur.be, v < 0 ? 0 : v > 100 ? 100 : v, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_AN) { int x = to_int(span_number(a, NULL)); if (!anim && x >= 1 && x <= 9 && !b->ev.alignment) b->ev.alignment = x; }
  else if (tag == WUFFS_SUBTITLE__TAG_ALPHA) { for (int i = 0; i < 4; ++i) alpha_tag(b, i, a, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_COMPONENT_ALPHA) { alpha_tag(b, (int)component, a, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_COMPONENT_COLOR) { color_tag(b, (int)component, a, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_PBO) { if (!anim) b->cur.pbo = (float)span_number(a, NULL); }
  else if (tag == WUFFS_SUBTITLE__TAG_KF || tag == WUFFS_SUBTITLE__TAG_KO ||
           tag == WUFFS_SUBTITLE__TAG_KT || tag == WUFFS_SUBTITLE__TAG_K) {
    if (anim) return;
    double cs = span_number(a, NULL);
    b->animated = true;
    if (tag == WUFFS_SUBTITLE__TAG_KT) { b->k_accum = cs * 10; return; }
    b->k_type = tag == WUFFS_SUBTITLE__TAG_KF ? K_SWEEP :
                tag == WUFFS_SUBTITLE__TAG_KO ? K_OUTLINE : K_FILL;
    b->k_start = b->k_accum;
    b->k_count++;
    b->k_dur = cs > 0 ? cs * 10 : 0;
    b->k_accum += b->k_dur;
  }
  else if (tag == WUFFS_SUBTITLE__TAG_T) {
    // \t([t1, t2,] [accel,] tags): animate from the current values.
    if (anim) return;
    size_t n = paren_args(a, nums, 8, raw);
    if (!n) return;
    b->animated = true;
    double t1 = 0, t2 = 0, accel = 1;
    if (n == 2) accel = nums[0];
    else if (n == 3) { t1 = nums[0]; t2 = nums[1]; }
    else if (n >= 4) { t1 = nums[0]; t2 = nums[1]; accel = nums[2]; }
    if (t1 == 0 && t2 == 0) t2 = b->duration_ms;
    double f;
    if (b->now_ms < t1) f = 0;
    else if (b->now_ms >= t2 || t2 <= t1) f = 1;
    else f = (b->now_ms - t1) / (t2 - t1);
    if (accel > 0 && accel != 1 && f > 0 && f < 1) f = pow(f, accel);
    apply_tags(b, raw[n - 1], positioned, f);
  }
  else if (tag == WUFFS_SUBTITLE__TAG_C) { color_tag(b, 0, a, k); }
  else if (tag == WUFFS_SUBTITLE__TAG_A) { int x = to_int(span_number(a, NULL)); if (!anim && x > 0 && !b->ev.alignment) b->ev.alignment = legacy_alignment(x); }
  else if (anim) { /* the rest is not animatable */ }
  else if (tag == WUFFS_SUBTITLE__TAG_B) { v = span_number(a, NULL); b->cur.bold = a.n ? (v == 1 || v >= 500) : b->base->bold; }
  else if (tag == WUFFS_SUBTITLE__TAG_I) { b->cur.italic = a.n ? span_number(a, NULL) != 0 : b->base->italic; }
  else if (tag == WUFFS_SUBTITLE__TAG_U) { b->cur.underline = a.n ? span_number(a, NULL) != 0 : b->base->underline; }
  else if (tag == WUFFS_SUBTITLE__TAG_S) { b->cur.strike = a.n ? span_number(a, NULL) != 0 : b->base->strike; }
  else if (tag == WUFFS_SUBTITLE__TAG_Q) { int x = to_int(span_number(a, NULL)); if (x >= 0 && x <= 3) b->ev.wrap_style = x; }
  else if (tag == WUFFS_SUBTITLE__TAG_R) {
    const struct sub_style* st = a.n ? find_style(b->track, a) : b->base;
    if (st) {
      float kf = b->cur.karaoke_fill;
      run_from_style(&b->cur, st);
      b->cur.karaoke_fill = kf;
    }
  }
  else if (tag == WUFFS_SUBTITLE__TAG_P) { b->drawing = to_int(span_number(a, NULL)); }
  // Unknown tags: ignored.
}

// The tags of a \t(...) list, through the nested lexer.
static void apply_tags(struct builder* b, struct span list, bool* positioned, double k) {
  wuffs_subtitle__text_lexer* L = nested_lexer();
  if (!L) return;
  wuffs_subtitle__text_lexer__start_text(L, slice_of(list), 0, list.n, 3);
  for (size_t guard = 0; guard <= list.n + 1; ++guard) {
    uint32_t kind = wuffs_subtitle__text_lexer__next_token(L, slice_of(list));
    if (kind == 0) break;
    if (kind != 5) continue;
    uint64_t s0 = wuffs_subtitle__text_lexer__token_start(L), s1 = wuffs_subtitle__text_lexer__token_end(L);
    if (s0 > s1 || s1 > list.n) break;
    apply_tag(b, (struct span){list.p + s0, (size_t)(s1 - s0)}, positioned, k);
  }
}

// Feed literal UTF-8 bytes.
static void put_text(struct builder* b, struct span s) {
  for (size_t i = 0; i < s.n;) {
    uint32_t cp;
    i += utf8_decode(s.p + i, s.n - i, &cp);
    put_char(b, cp);
  }
}

static struct span token_span(wuffs_subtitle__text_lexer* L, struct span s) {
  uint64_t a = wuffs_subtitle__text_lexer__token_start(L), e = wuffs_subtitle__text_lexer__token_end(L);
  if (a > e || e > s.n) return (struct span){s.p, 0};
  return (struct span){s.p + a, (size_t)(e - a)};
}

// ASS event text with override blocks, \N \n \h: tokens from the lexer.
static void parse_ass_text(struct builder* b, struct span s) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L) return;
  bool positioned = false;
  wuffs_subtitle__text_lexer__start_text(L, slice_of(s), 0, s.n, 0);
  for (size_t guard = 0; guard <= s.n + 1; ++guard) {
    uint32_t kind = wuffs_subtitle__text_lexer__next_token(L, slice_of(s));
    if (kind == 0) break;
    struct span tok = token_span(L, s);
    if (kind == 1 && b->drawing > 0) push_drawing(b, tok);
    else if (kind == 1) put_text(b, tok);
    else if (kind == 2) hard_break(b);
    else if (kind == 3) { if (b->ev.wrap_style == 2) hard_break(b); else put_char(b, ' '); }
    else if (kind == 4) put_char(b, 0xA0);
    else if (kind == 5) apply_tag(b, tok, &positioned, -1);
  }
}

static uint32_t html_color(struct span v, bool* ok) {
  // #RRGGBB, #RGB (parsed by the lexer) or a few names, into ASS BGR.
  v = trim(v);
  static const struct { const char* n; uint32_t rgb; } named[] = {
      {"white", 0xFFFFFF}, {"black", 0}, {"red", 0xFF0000}, {"green", 0x008000}, {"lime", 0x00FF00},
      {"blue", 0x0000FF}, {"yellow", 0xFFFF00}, {"cyan", 0x00FFFF}, {"aqua", 0x00FFFF},
      {"magenta", 0xFF00FF}, {"fuchsia", 0xFF00FF}, {"gray", 0x808080}, {"grey", 0x808080},
      {"silver", 0xC0C0C0}, {"orange", 0xFFA500}, {"purple", 0x800080}};
  uint32_t rgb = 0;
  *ok = false;
  if ((v.n == 7 || v.n == 4) && v.p[0] == '#') {
    uint32_t x = span_color(v, ok);
    if (*ok && v.n == 4) x = ((x >> 8) & 15) * 0x110000 + ((x >> 4) & 15) * 0x1100 + (x & 15) * 0x11;
    rgb = x & 0xFFFFFF;
  }
  if (!*ok) {
    for (size_t i = 0; i < sizeof named / sizeof *named; ++i) {
      if (span_ieq(v, named[i].n)) { rgb = named[i].rgb; *ok = true; break; }
    }
  }
  return ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
}

// SRT (FFmpeg srtdec: <b> <i> <u> <s> <font color/face/size>, {\anN}) and
// WebVTT (<b> <i> <u> <c> <v> <ruby>, timestamps, entities) markup, tokenized
// by the lexer in mode 1 (SRT) or 2 (WebVTT).
static void font_attributes(struct builder* b, struct span attrs) {
  wuffs_subtitle__text_lexer* L = lexer();
  size_t at = 0;
  for (int guard = 0; guard < 64 && at < attrs.n; ++guard) {
    wuffs_subtitle__text_lexer__attribute(L, slice_of(attrs), at, attrs.n);
    size_t next = (size_t)wuffs_subtitle__text_lexer__attribute_next(L);
    uint64_t ks = wuffs_subtitle__text_lexer__attribute_key_start(L), ke = wuffs_subtitle__text_lexer__attribute_key_end(L);
    uint64_t vs = wuffs_subtitle__text_lexer__attribute_value_start(L), ve = wuffs_subtitle__text_lexer__attribute_value_end(L);
    if (ks <= ke && ke <= attrs.n && vs <= ve && ve <= attrs.n) {
      struct span key = {attrs.p + ks, (size_t)(ke - ks)}, val = {attrs.p + vs, (size_t)(ve - vs)};
      if (span_ieq(key, "color")) {
        bool ok;
        uint32_t bgr = html_color(val, &ok);
        if (ok) b->cur.colors[0] = (b->cur.colors[0] & 0xFF000000) | bgr;
      } else if (span_ieq(key, "face")) {
        set_face(val, b->cur.font);
      } else if (span_ieq(key, "size")) {
        double v = span_number(val, NULL);
        if (v > 0 && v < 1000) b->cur.size = (float)v;
      }
    }
    if (next <= at) break;
    at = next;
  }
}

static void parse_markup_text(struct builder* b, struct span s, bool vtt) {
  wuffs_subtitle__text_lexer* L = lexer();
  if (!L) return;
  bool positioned = false;
  wuffs_subtitle__text_lexer__start_text(L, slice_of(s), 0, s.n, vtt ? 2 : 1);
  for (size_t guard = 0; guard <= s.n + 1; ++guard) {
    uint32_t kind = wuffs_subtitle__text_lexer__next_token(L, slice_of(s));
    if (kind == 0) break;
    struct span tok = token_span(L, s);
    if (kind == 1) {
      put_text(b, tok);
    } else if (kind == 2) {
      hard_break(b);
    } else if (kind == 5) {
      apply_tag(b, tok, &positioned, -1);
    } else if (kind == 7) {
      put_char(b, wuffs_subtitle__text_lexer__token_value(L));
    } else if (kind == 6) {
      bool close = wuffs_subtitle__text_lexer__token_close(L) != 0;
      uint64_t as = wuffs_subtitle__text_lexer__arg_start(L, 0), ae = wuffs_subtitle__text_lexer__arg_end(L, 0);
      struct span attrs = as <= ae && ae <= s.n ? (struct span){s.p + as, (size_t)(ae - as)} : (struct span){s.p, 0};
      flush_text(b);
      if (span_ieq(tok, "b")) b->cur.bold = !close;
      else if (span_ieq(tok, "i")) b->cur.italic = !close;
      else if (span_ieq(tok, "u")) b->cur.underline = !close;
      else if (span_ieq(tok, "s")) b->cur.strike = !close;
      else if (!vtt && span_ieq(tok, "font")) {
        if (close) {
          b->cur.colors[0] = b->base->colors[0];
          memcpy(b->cur.font, b->base->font, sizeof b->cur.font);
          b->cur.size = b->base->size;
        } else {
          font_attributes(b, attrs);
        }
      }
      // Other tags (<c>, <v>, <ruby>, <rt>, <lang>, timestamps): dropped.
    }
  }
}

static int cmp_events(const void* x, const void* y) {
  const struct sub_event* a = x;
  const struct sub_event* b = y;
  if (a->start_ns != b->start_ns) return a->start_ns < b->start_ns ? -1 : 1;
  if (a->read_order != b->read_order) return a->read_order < b->read_order ? -1 : 1;
  if (a->source_offset != b->source_offset) return a->source_offset < b->source_offset ? -1 : 1;
  return 0;
}

// A Fenwick tree of maximum end times, one slot per complete group of
// events. Group g (one-based) covers the last lowbit(g) groups through g.
// No bound on duration, overlap or arrival order is assumed. The tree
// costs at most 256 KiB for MAX_EVENTS and lives under the event lock.
enum { END_GROUP = 32 };

static void update_ends(struct sub_track* t, uint32_t first) {
  int64_t* ends = state_of(t)->end_groups;
  if (!ends) return;
  for (uint32_t g = first / END_GROUP + 1; g <= t->event_count / END_GROUP; ++g) {
    int64_t last = INT64_MIN;
    for (uint32_t i = (g - 1) * END_GROUP; i < g * END_GROUP; ++i)
      if (t->events[i].end_ns > last) last = t->events[i].end_ns;
    for (uint32_t p = g - 1; p > (g & (g - 1)); p &= p - 1)
      if (ends[p - 1] > last) last = ends[p - 1];
    ends[g - 1] = last;
  }
}

static bool append_event(struct sub_track* t, const struct sub_event* ev, bool sidecar) {
  if (t->event_count >= MAX_EVENTS) return false;
  struct state* st = state_of(t);
  if (t->event_count == t->event_capacity) {
    uint32_t cap = t->event_capacity ? t->event_capacity * 2 : 256;
    if (!charge(t, (cap - t->event_capacity) * sizeof *t->events)) return false;
    struct sub_event* grown = realloc(t->events, cap * sizeof *grown);
    if (!grown) return false;
    t->events = grown;
    // Optional. Preserve the exact linked-source storage allowance. A
    // missing summary always falls back to testing individual end times.
    if (st->storage) {
      free(st->end_groups);
      st->end_groups = NULL;
    } else if (!t->event_capacity || st->end_groups) {
      int64_t* ends = realloc(st->end_groups, (cap / END_GROUP) * sizeof *ends);
      if (!ends) free(st->end_groups);
      st->end_groups = ends;
    }
    t->event_capacity = cap;
  }
  // Sidecars remain private until EOF. Sort once there, avoiding quadratic
  // insertion cost for scripts arranged by layer rather than by time.
  if (sidecar) {
    t->events[t->event_count++] = *ev;
    return true;
  }
  // Embedded events remain searchable after each packet.
  uint32_t i = t->event_count;
  while (i > 0 && cmp_events(&t->events[i - 1], ev) > 0) --i;
  memmove(&t->events[i + 1], &t->events[i], (t->event_count - i) * sizeof *ev);
  t->events[i] = *ev;
  t->event_count++;
  update_ends(t, i);
  if (st->pgs.open_event >= (int64_t)i) st->pgs.open_event++;
  if (ev->bitmap_count) st->pgs.open_event = i;
  return true;
}

static bool finish_builder(struct builder* b) {
  flush_text(b);
  // Drop trailing breaks; empty events are skipped.
  while (b->run_count && b->runs[b->run_count - 1].kind == SUB_RUN_HARD_BREAK) b->run_count--;
  bool any = false;
  for (uint32_t i = 0; i < b->run_count; ++i)
    any |= (b->runs[i].kind == SUB_RUN_TEXT && b->runs[i].length) || b->runs[i].kind == SUB_RUN_DRAWING;
  if (!any) {
    free(b->runs); free(b->text); free(b->paths);
    b->runs = NULL; b->text = NULL; b->paths = NULL;
    return true;
  }
  for (uint32_t i = 0; i < b->run_count; ++i) {
    size_t offset = (size_t)(uintptr_t)b->runs[i].text;
    b->runs[i].text = b->text ? b->text + offset : NULL;
  }
  b->ev.runs = b->runs;
  b->ev.run_count = b->run_count;
  b->ev.paths = b->paths;
  b->ev.path_count = b->path_count;
  if (!b->ev.alignment) b->ev.alignment = b->base->alignment;
  return true;
}

static void free_built(struct builder* b) {
  free(b->runs);
  free(b->text);
  free(b->paths);
  free(b->ev.source);
}

// A sidecar owns its event immediately. A Matroska block waits for commit.
static bool commit_builder(struct builder* b, struct span source, struct sub_pending_block* block) {
  if (!finish_builder(b)) { free_built(b); return false; }
  if (b->truncated && state_of(b->track)->storage) { free_built(b); return false; }
  if (!b->ev.runs) return true;  // empty: dropped
  // Charge actual capacities, including drawing storage, slack in UTF-16
  // growth and trailing breaks trimmed from the logical run count.
  if (!charge(b->track, b->run_cap * sizeof *b->runs + b->text_cap * sizeof *b->text +
                         b->path_cap * sizeof *b->paths)) { free_built(b); return false; }
  // A moving event with a clip or an \org: those stay in screen (script)
  // coordinates while the text moves, so its raster depends on the time.
  if (b->ev.has_move && (b->ev.clip_mode != SUB_CLIP_NONE || b->ev.has_org)) b->animated = true;
  if (b->animated && source.n) {
    if (!charge(b->track, source.n)) { free_built(b); return false; }
    b->ev.animated = true;
    b->ev.source = malloc(source.n);
    if (b->ev.source) { memcpy(b->ev.source, source.p, source.n); b->ev.source_len = (uint32_t)source.n; }
    else if (state_of(b->track)->storage) { free_built(b); return false; }
    else b->ev.animated = false;
    b->ev.style_index = (int32_t)(b->base - b->track->styles);
  }
  if (block) block->event = b->ev;
  else if (!append_event(b->track, &b->ev, true)) { free_built(b); return false; }
  return true;
}

static void builder_init(struct builder* b, struct sub_track* t, const struct sub_style* style,
                         int64_t start, int64_t end, int64_t read_order, int32_t layer) {
  memset(b, 0, sizeof *b);
  b->track = t;
  b->base = style;
  run_from_style(&b->cur, style);
  b->ev.start_ns = start;
  b->ev.end_ns = end;
  b->ev.read_order = read_order;
  b->ev.layer = layer;
  b->ev.margin_l = style->margin_l;
  b->ev.margin_r = style->margin_r;
  b->ev.margin_v = style->margin_v;
  b->ev.wrap_style = t->wrap_style;
  b->ev.kerning = t->kerning;
  b->ev.bidi_auto = style->bidi_auto;
  b->duration_ms = end > start ? ((double)end - (double)start) / 1e6 : 0;
}

static const struct sub_style* ensure_style(struct sub_track* t, struct span name) {
  const struct sub_style* s = find_style(t, name);
  if (!s) { add_style(t, default_style()); s = find_style(t, name); }
  return s;
}

// The fields of a Dialogue line or Matroska block that script.wuffs read.
static struct span event_field(wuffs_subtitle__ass_script* S, struct span text, uint32_t k) {
  if (!wuffs_subtitle__ass_script__event_has(S, k)) return (struct span){NULL, 0};
  return sub_span(text, wuffs_subtitle__ass_script__event_start(S, k), wuffs_subtitle__ass_script__event_end(S, k));
}

static double event_number(wuffs_subtitle__ass_script* S, uint32_t k) {
  return fixed_number(wuffs_subtitle__ass_script__event_magnitude(S, k), wuffs_subtitle__ass_script__event_negative(S, k));
}

// One event from the fields S holds: style, layer, margins and text.
static bool add_script_event(struct sub_track* t, wuffs_subtitle__ass_script* S, struct span text,
                             int64_t start, int64_t end, int64_t read_order, struct sub_pending_block* block) {
  const struct sub_style* style = ensure_style(t, event_field(S, text, WUFFS_SUBTITLE__EVENT_STYLE));
  if (!style) return false;
  struct builder b;
  builder_init(&b, t, style, start, end, read_order, to_int(event_number(S, WUFFS_SUBTITLE__EVENT_LAYER)));
  int ml = to_int(event_number(S, WUFFS_SUBTITLE__EVENT_MARGIN_L));
  int mr = to_int(event_number(S, WUFFS_SUBTITLE__EVENT_MARGIN_R));
  int mv = to_int(event_number(S, WUFFS_SUBTITLE__EVENT_MARGIN_V));
  if (ml) b.ev.margin_l = ml;
  if (mr) b.ev.margin_r = mr;
  if (mv) b.ev.margin_v = mv;
  struct span body = event_field(S, text, WUFFS_SUBTITLE__EVENT_TEXT);
  parse_ass_text(&b, body);
  return commit_builder(&b, body, block);
}

// Matroska ASS blocks (ReadOrder, Layer, Style, Name, MarginL, MarginR,
// MarginV, Effect, Text), split by script.wuffs. Each block resets the
// event fields independently of the script's sidecar column order.
static bool add_ass_event(struct sub_track* t, struct span payload, int64_t start, int64_t end,
                          struct sub_pending_block* block) {
  wuffs_subtitle__ass_script* S = state_of(t)->ass;
  if (!S || wuffs_subtitle__ass_script__block(S, slice_of(payload)) != 1) return false;
  const double ro = event_number(S, WUFFS_SUBTITLE__EVENT_READ_ORDER);
  return add_script_event(t, S, payload, start, end, (int64_t)ro, block);
}

static bool add_markup_event(struct sub_track* t, struct span payload, int64_t start, int64_t end,
                             bool vtt, struct sub_pending_block* block) {
  struct state* st = state_of(t);
  const struct sub_style* style = ensure_style(t, (struct span){"Default", 7});
  if (!style) return false;
  struct builder b;
  builder_init(&b, t, style, start, end, st->arrivals, 0);
  parse_markup_text(&b, trim(payload), vtt);
  return commit_builder(&b, (struct span){NULL, 0}, block);
}

// ---------------- PGS (Wuffs)

static bool add_pgs_block(struct sub_track* t, const uint8_t* data, size_t size, int64_t pts,
                          struct sub_pending_block* block) {
  struct pgs_state* p = &state_of(t)->pgs;
  if (!p->decoder) {
    if (!charge(t, sizeof__wuffs_subtitle__pgs_decoder() + WUFFS_SUBTITLE__PGS_DECODER_ARENA_SIZE))
      return false;
    p->decoder = wuffs_subtitle__pgs_decoder__alloc();
    p->arena = malloc(WUFFS_SUBTITLE__PGS_DECODER_ARENA_SIZE);
    p->open_event = -1;
    if (!p->decoder || !p->arena) {
      free(p->decoder); p->decoder = NULL;
      free(p->arena); p->arena = NULL;
      return false;
    }
  }
  wuffs_base__slice_u8 arena = wuffs_base__make_slice_u8(p->arena, WUFFS_SUBTITLE__PGS_DECODER_ARENA_SIZE);
  wuffs_base__status status = wuffs_subtitle__pgs_decoder__decode(
      p->decoder, wuffs_base__make_slice_u8((uint8_t*)data, size), arena);
  bool ok = !status.repr;
  if (!wuffs_subtitle__pgs_decoder__display_set_ready(p->decoder)) return ok;
  // Even an empty display set replaces whatever was showing. Commit the
  // close and any new rectangles atomically after decoding all pixels.
  block->replace_pgs = true;
  block->event.start_ns = pts;
  uint32_t n = wuffs_subtitle__pgs_decoder__rect_count(p->decoder);
  if (!n) return ok;
  struct sub_event ev;
  memset(&ev, 0, sizeof ev);
  ev.start_ns = pts;
  ev.end_ns = INT64_MAX;
  ev.read_order = state_of(t)->arrivals;
  ev.alignment = 2;
  ev.video_w = (int)wuffs_subtitle__pgs_decoder__video_width(p->decoder);
  ev.video_h = (int)wuffs_subtitle__pgs_decoder__video_height(p->decoder);
  if (state_of(t)->storage) {
    // Reserve all rectangles before allocating even the first BGRA image.
    if (!charge(t, n * sizeof *ev.bitmaps)) return false;
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t w = wuffs_subtitle__pgs_decoder__rect_width(p->decoder, i);
      uint32_t h = wuffs_subtitle__pgs_decoder__rect_height(p->decoder, i);
      if (!w || !h || (uint64_t)w * h > (1u << 26) || !charge(t, (size_t)w * h * 4)) return false;
    }
  }
  ev.bitmaps = calloc(n, sizeof *ev.bitmaps);
  if (!ev.bitmaps) return false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t w = wuffs_subtitle__pgs_decoder__rect_width(p->decoder, i);
    uint32_t h = wuffs_subtitle__pgs_decoder__rect_height(p->decoder, i);
    if (!w || !h || (uint64_t)w * h > (1u << 26)) continue;
    uint8_t* rgba = malloc((size_t)w * h * 4);
    if (!rgba) { if (state_of(t)->storage) ok = false; continue; }
    if (wuffs_subtitle__pgs_decoder__render_rgba(p->decoder, i,
            wuffs_base__make_slice_u8(rgba, (size_t)w * h * 4), arena).repr) {
      free(rgba);
      ok = false;
      continue;
    }
    // Straight RGBA to premultiplied BGRA, in place.
    uint32_t* px = (uint32_t*)rgba;
    for (size_t k = 0; k < (size_t)w * h; ++k) {
      uint32_t r = rgba[4 * k], g = rgba[4 * k + 1], bl = rgba[4 * k + 2], a = rgba[4 * k + 3];
      r = (r * a + 127) / 255; g = (g * a + 127) / 255; bl = (bl * a + 127) / 255;
      px[k] = (a << 24) | (r << 16) | (g << 8) | bl;
    }
    struct sub_bitmap* bm = &ev.bitmaps[ev.bitmap_count++];
    bm->x = (int)wuffs_subtitle__pgs_decoder__rect_x(p->decoder, i);
    bm->y = (int)wuffs_subtitle__pgs_decoder__rect_y(p->decoder, i);
    bm->w = (int)w;
    bm->h = (int)h;
    bm->bgra = px;
    ev.forced |= wuffs_subtitle__pgs_decoder__rect_forced(p->decoder, i) != 0;
  }
  if (!ev.bitmap_count) { free(ev.bitmaps); return ok; }
  if (!ok && state_of(t)->storage) {
    for (uint32_t i = 0; i < ev.bitmap_count; ++i) free(ev.bitmaps[i].bgra);
    free(ev.bitmaps);
    return false;
  }
  block->event = ev;
  return ok;
}

// ---------------- public API

static void free_event(struct sub_event* e);

struct sub_event* sub_event_at(const struct sub_track* t, const struct sub_event* e, int64_t t_ns) {
  if (!t || !e || !e->animated || !e->source || e->style_index < 0 ||
      (uint32_t)e->style_index >= t->style_count)
    return NULL;
  const struct sub_style* style = &t->styles[e->style_index];
  struct builder b;
  builder_init(&b, (struct sub_track*)t, style, e->start_ns, e->end_ns, e->read_order, e->layer);
  b.ev.margin_l = e->margin_l;
  b.ev.margin_r = e->margin_r;
  b.ev.margin_v = e->margin_v;
  b.now_ms = ((double)t_ns - (double)e->start_ns) / 1e6;
  parse_ass_text(&b, (struct span){e->source, e->source_len});
  finish_builder(&b);
  if (!b.ev.runs) { free_built(&b); return NULL; }
  struct sub_event* out = malloc(sizeof *out);
  if (!out) { free_built(&b); return NULL; }
  *out = b.ev;
  out->animated = false;  // resolved: draw as is
  if (out->has_move) {
    // The \move position at t (as the renderer places moving events).
    double t1 = out->move_t1_ms, t2 = out->move_t2_ms;
    if (t1 <= 0 && t2 <= 0) { t1 = 0; t2 = b.duration_ms; }
    double k = b.now_ms <= t1 ? 0 : b.now_ms >= t2 ? 1 : (b.now_ms - t1) / (t2 - t1);
    out->pos_x = (float)(out->pos_x + k * (out->move_x2 - out->pos_x));
    out->pos_y = (float)(out->pos_y + k * (out->move_y2 - out->pos_y));
    out->has_move = false;
  }
  out->source = NULL;
  out->style_index = e->style_index;
  return out;
}

void sub_event_free(struct sub_event* e) {
  if (!e) return;
  free_event(e);
  free(e);
}

enum sub_codec sub_codec_from_matroska(const char* id) {
  if (!id) return SUB_CODEC_NONE;
  if (!strcmp(id, "S_TEXT/UTF8") || !strcmp(id, "S_TEXT/ASCII")) return SUB_CODEC_SRT;
  if (!strcmp(id, "S_TEXT/ASS") || !strcmp(id, "S_ASS") || !strcmp(id, "S_TEXT/SSA") || !strcmp(id, "S_SSA")) return SUB_CODEC_ASS;
  if (!strcmp(id, "S_TEXT/WEBVTT") || !strcmp(id, "D_WEBVTT/SUBTITLES") || !strcmp(id, "D_WEBVTT/CAPTIONS") ||
      !strcmp(id, "D_WEBVTT/DESCRIPTIONS")) return SUB_CODEC_WEBVTT;
  if (!strcmp(id, "S_HDMV/PGS")) return SUB_CODEC_PGS;
  return SUB_CODEC_NONE;
}

struct sub_track* sub_track_create(enum sub_codec codec, const uint8_t* codec_private, size_t private_size) {
  if (codec == SUB_CODEC_NONE) return NULL;
  struct sub_track* t = calloc(1, sizeof *t);
  struct state* st = calloc(1, sizeof *st);
  if (!t || !st) { free(t); free(st); return NULL; }
  t->state = st;
  st->pgs.open_event = -1;
  t->codec = codec;
  t->flag_enabled = true;
  t->scaled_border_and_shadow = true;
  if (codec == SUB_CODEC_ASS) {
    st->ass = wuffs_subtitle__ass_script__alloc();
    if (!st->ass) { sub_track_destroy(t); return NULL; }
  }
  if (codec == SUB_CODEC_ASS && codec_private && private_size) {
    // VSFilter defaults ScaledBorderAndShadow to no when the key is absent.
    t->scaled_border_and_shadow = false;
    parse_header(t, (struct span){(const char*)codec_private, private_size}, st->ass, NULL);
  } else {
    t->play_res_x = 384;
    t->play_res_y = 288;
  }
  if (!t->style_count) add_style(t, default_style());
  // The style table must be immutable once the track has been published.
  if (!t->style_count) { sub_track_destroy(t); return NULL; }
  return t;
}

static void free_event(struct sub_event* e) {
  if (e->run_count) free((void*)e->runs[0].text);
  free(e->runs);
  free(e->paths);
  free(e->source);
  for (uint32_t i = 0; i < e->bitmap_count; ++i) free(e->bitmaps[i].bgra);
  free(e->bitmaps);
}

void sub_track_retract_text(struct sub_track* t, const uint64_t* offsets, uint32_t count) {
  if (!t || !count || (t->codec != SUB_CODEC_ASS &&
      t->codec != SUB_CODEC_SRT && t->codec != SUB_CODEC_WEBVTT)) return;
  uint32_t kept = 0, first = t->event_count;
  for (uint32_t i = 0; i < t->event_count; i++) {
    struct sub_event* ev = &t->events[i];
    uint32_t j = 0;
    while (j < count && offsets[j] != ev->source_offset) ++j;
    if (j < count) {
      if (first > i) first = i;
      free_event(ev);
      continue;
    }
    if (kept != i) t->events[kept] = *ev;
    ++kept;
  }
  t->event_count = kept;
  update_ends(t, first);
}

void sub_track_destroy(struct sub_track* t) {
  if (!t) return;
  for (uint32_t i = 0; i < t->event_count; ++i) free_event(&t->events[i]);
  free(t->events);
  free(t->styles);
  for (uint32_t i = 0; i < t->font_count; ++i) free(t->fonts[i].data);
  free(t->fonts);
  struct state* st = state_of(t);
  if (st) {
    free(st->end_groups);
    free(st->ass);
    free(st->pgs.decoder);
    free(st->pgs.arena);
    free(st);
  }
  free(t);
}

void sub_track_prepare_block(struct sub_track* t, const uint8_t* data, size_t size, int64_t pts,
                             int64_t duration, struct sub_pending_block* block) {
  memset(block, 0, sizeof *block);
  struct state* st = state_of(t);
  if (st->storage && st->storage->exhausted) return;
  st->arrivals++;
  if (t->codec == SUB_CODEC_PGS) {
    block->ok = add_pgs_block(t, data, size, pts, block);
  } else {
    // A missing BlockDuration: shown for 5 s (text subtitles in Matroska
    // must carry one; this only bounds a damaged file).
    if (duration < 0) duration = INT64_C(5000000000);
    int64_t end = pts <= INT64_MAX - duration ? pts + duration : INT64_MAX;
    struct span payload = {(const char*)data, size};
    block->ok = t->codec == SUB_CODEC_ASS ? add_ass_event(t, payload, pts, end, block)
        : add_markup_event(t, payload, pts, end, t->codec == SUB_CODEC_WEBVTT, block);
  }
}

bool sub_track_commit_block(struct sub_track* t, struct sub_pending_block* block) {
  struct sub_event* ev = &block->event;
  if (block->replace_pgs) {
    struct pgs_state* p = &state_of(t)->pgs;
    block->previous_start_ns = INT64_MAX;
    if (p->open_event >= 0 && p->open_event < t->event_count) {
      struct sub_event* open = &t->events[p->open_event];
      block->previous_start_ns = open->start_ns;
      if (open->end_ns > ev->start_ns) {
        open->end_ns = ev->start_ns > open->start_ns ? ev->start_ns : open->start_ns;
        update_ends(t, (uint32_t)p->open_event);
      }
    }
    p->open_event = -1;
  }
  bool ok = block->ok;
  if ((ev->bitmap_count || ev->run_count) && !append_event(t, ev, false)) {
    free_event(ev);
    ok = false;
  }
  if (!ok) t->parse_failures++;
  return ok;
}

bool sub_track_add_block(struct sub_track* t, const uint8_t* data, size_t size, int64_t pts, int64_t duration) {
  if (!t || !data) return false;
  struct sub_pending_block block;
  sub_track_prepare_block(t, data, size, pts, duration, &block);
  return sub_track_commit_block(t, &block);
}

void sub_track_finish(struct sub_track* t) {
  if (!t) return;
  // Sibling tracks share a strict byte limit. Use only space left after
  // indexing every track, so the optional lookup cannot evict cues.
  struct state* st = state_of(t);
  if (st && st->storage && !st->end_groups && t->event_count >= END_GROUP) {
    size_t bytes = (t->event_capacity / END_GROUP) * sizeof *st->end_groups;
    if (st->storage->remaining >= bytes) {
      st->end_groups = malloc(bytes);
      if (st->end_groups) {
        st->storage->remaining -= bytes;
        update_ends(t, 0);
      }
    }
  }
  t->complete = true;
}

uint32_t sub_track_after(const struct sub_track* t, int64_t now) {
  uint32_t lo = 0, hi = t ? t->event_count : 0;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (t->events[mid].start_ns <= now) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

uint32_t sub_track_previous_active(const struct sub_track* t, int64_t now, uint32_t before) {
  if (!t || before > t->event_count) return 0;
  const struct state* st = t->state;
  const int64_t* ends = st ? st->end_groups : NULL;
  while (before) {
    if (ends && !(before % END_GROUP)) {
      uint32_t g = before / END_GROUP;
      if (ends[g - 1] <= now) {
        before = (g & (g - 1)) * END_GROUP;
        continue;
      }
    }
    const struct sub_event* ev = &t->events[before - 1];
    if (ev->start_ns <= now && now < ev->end_ns) return before;
    --before;
  }
  return 0;
}

uint32_t sub_track_active(const struct sub_track* t, int64_t now, uint32_t* idx, uint32_t cap) {
  uint32_t n = 0;
  if (!t) return 0;
  for (uint32_t i = 0; i < t->event_count && t->events[i].start_ns <= now; ++i) {
    if (now < t->events[i].end_ns && n < cap) idx[n++] = i;
  }
  // Insertion sort by layer then read_order.
  for (uint32_t i = 1; i < n; ++i) {
    uint32_t v = idx[i], j = i;
    while (j > 0) {
      const struct sub_event* a = &t->events[idx[j - 1]];
      const struct sub_event* b = &t->events[v];
      if (a->layer < b->layer || (a->layer == b->layer && a->read_order <= b->read_order)) break;
      idx[j] = idx[j - 1];
      --j;
    }
    idx[j] = v;
  }
  return n;
}

// ---------------- sidecar files

// SubRip cue blocks, read by script.wuffs (srt_reader).
static struct sub_track* parse_srt_file(struct span text, const volatile long* cancel) {
  struct sub_track* t = sub_track_create(SUB_CODEC_SRT, NULL, 0);
  if (!t) return NULL;
  wuffs_subtitle__srt_reader* R = wuffs_subtitle__srt_reader__alloc();
  if (!R) { sub_track_destroy(t); return NULL; }
  const wuffs_base__slice_u8 src = slice_of(text);
  for (size_t guard = 0; guard <= text.n + 1; ++guard) {
    if (cancel && *cancel) break;
    const uint32_t cue = wuffs_subtitle__srt_reader__next_cue(R, src);
    if (!cue) break;
    if (cue != 1) {  // a timing line whose times do not parse
      t->parse_failures++;
      continue;
    }
    const int64_t start = (int64_t)wuffs_subtitle__srt_reader__cue_from_ms(R) * 1000000;
    const int64_t end = (int64_t)wuffs_subtitle__srt_reader__cue_to_ms(R) * 1000000;
    state_of(t)->arrivals++;
    struct span body = sub_span(text, wuffs_subtitle__srt_reader__text_start(R), wuffs_subtitle__srt_reader__text_end(R));
    if (!add_markup_event(t, body, start, end > start ? end : start, false, NULL)) t->parse_failures++;
  }
  free(R);
  return t;
}

// An ASS/SSA script: the header, then every Dialogue line (script.wuffs).
static struct sub_track* parse_ass_file(struct span text, const volatile long* cancel) {
  struct sub_track* t = calloc(1, sizeof *t);
  struct state* st = calloc(1, sizeof *st);
  wuffs_subtitle__ass_script* S = wuffs_subtitle__ass_script__alloc();
  if (!t || !st || !S) { free(t); free(st); free(S); return NULL; }
  t->state = st;
  st->ass = S;
  st->pgs.open_event = -1;
  t->codec = SUB_CODEC_ASS;
  t->flag_enabled = true;
  parse_header(t, text, S, cancel);
  if (!t->style_count) add_style(t, default_style());
  const wuffs_base__slice_u8 src = slice_of(text);
  wuffs_subtitle__ass_script__start_dialogues(S);
  for (size_t guard = 0; guard <= text.n + 1; ++guard) {
    if (cancel && *cancel) break;
    const uint32_t line = wuffs_subtitle__ass_script__next_dialogue(S, src);
    if (!line) break;
    if (line != 1) {  // too few fields, or a bad Start or End
      t->parse_failures++;
      continue;
    }
    const int64_t start = (int64_t)wuffs_subtitle__ass_script__event_from_ms(S) * 1000000;
    const int64_t end = (int64_t)wuffs_subtitle__ass_script__event_to_ms(S) * 1000000;
    st->arrivals++;
    if (!add_script_event(t, S, text, start, end > start ? end : start, st->arrivals, NULL)) t->parse_failures++;
  }
  return t;
}

struct sub_track* sub_track_parse_file(enum sub_codec codec, const uint8_t* data, size_t size) {
  return sub_track_parse_file_cancellable(codec, data, size, NULL);
}

struct sub_track* sub_track_parse_file_cancellable(enum sub_codec codec, const uint8_t* data,
                                                   size_t size, const volatile long* cancel) {
  if (!data || size > (64u << 20) || (cancel && *cancel)) return NULL;
  char* utf8 = NULL;
  struct span text = {(const char*)data, size};
  wuffs_subtitle__text_lexer* L = lexer();
  wuffs_base__slice_u8 all = wuffs_base__make_slice_u8((uint8_t*)data, size);
  uint32_t bom = L ? wuffs_subtitle__text_lexer__utf16_bom(L, all) : 0;
  if (bom) {
    // UTF-16 with BOM to UTF-8, converted by the lexer.
    utf8 = malloc(size * 2 + 4);
    if (!utf8) return NULL;
    size_t o = (size_t)wuffs_subtitle__text_lexer__utf16_to_utf8(
        L, wuffs_base__make_slice_u8((uint8_t*)utf8, size * 2 + 4), all, bom == 2);
    text = (struct span){utf8, o};
  } else if (L && wuffs_subtitle__text_lexer__utf8_bom(L, all) == 3) {
    text = (struct span){(const char*)data + 3, size - 3};
  }
  struct sub_track* t = codec == SUB_CODEC_ASS ? parse_ass_file(text, cancel) : parse_srt_file(text, cancel);
  free(utf8);
  if (!t) return NULL;
  if (!t->event_count || (cancel && *cancel)) { sub_track_destroy(t); return NULL; }
  // Sidecar read_order is the unique arrival number, so ties in start
  // time stay in script order even with an unstable sort.
  for (uint32_t i = 1; i < t->event_count; ++i) {
    if (t->events[i - 1].start_ns > t->events[i].start_ns) {
      qsort(t->events, t->event_count, sizeof *t->events, cmp_events);
      break;
    }
  }
  update_ends(t, 0);
  if (cancel && *cancel) { sub_track_destroy(t); return NULL; }
  t->complete = true;
  return t;
}

bool sub_font_acceptable(const void* data, size_t size) {
  if (!data) return false;
  wuffs_subtitle__font_gate gate;
  if (wuffs_subtitle__font_gate__initialize(&gate, sizeof gate, WUFFS_VERSION, 0).repr) return false;
  return wuffs_subtitle__font_gate__check(&gate, wuffs_base__make_slice_u8((uint8_t*)data, size)) != 0;
}

bool sub_font_os2_style(const void* os2, size_t size, uint16_t* weight, uint16_t* selection) {
  if (!os2) return false;
  wuffs_subtitle__font_gate gate;
  if (wuffs_subtitle__font_gate__initialize(&gate, sizeof gate, WUFFS_VERSION, 0).repr) return false;
  const uint64_t style =
      wuffs_subtitle__font_gate__os2_style(&gate, wuffs_base__make_slice_u8((uint8_t*)os2, size));
  if (!(style >> 32)) return false;
  *weight = (uint16_t)(style >> 16);
  *selection = (uint16_t)style;
  return true;
}
