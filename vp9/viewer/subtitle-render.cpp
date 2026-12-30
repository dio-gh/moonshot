// Subtitle renderer for the Moonshot viewer. See subtitle-render.h.
//
// Pipeline per event (once, then cached):
//   1. Resolve every run: font (the real face GDI selects, as VSFilter,
//      attached fonts included, falling back to Arial, then Segoe UI),
//      VSFilter cell-height em size from GDI's ascent and descent,
//      horizontal stretch (scale_x, scale_y, and frame aspect divided
//      by LayoutRes aspect or the storage aspect of anamorphic ASS),
//      spacing, outline, shadow.
//   2. Measure advances with GDI at a 2048 px reference em (near-linear,
//      unhinted widths), split paragraphs at hard breaks, wrap at spaces
//      (libass wrap styles 0..3), trim spaces at line ends, and stack lines
//      with per-line ascent/descent maxima.
//   3. Build outline paths per run segment, glyph by glyph from the same
//      GDI face (GetGlyphOutlineW, unhinted, cached per font); GDI+
//      AddString only for complex scripts and glyphs the face lacks. Group
//      consecutive segments with equal attributes.
//   4. Rasterize per group a fill coverage mask and an outline mask
//      (fill + round-join stroke of 2*outline), antialiased, then composite
//      into a premultiplied BGRA DIB in libass order: all shadows (outline
//      or fill shape, offset), all outlines (cut by the fill when the fill
//      is not opaque, so \1a gives hollow text), all fills. border_style 3
//      replaces outlines by one padded box per line (shadow: offset box).
// Override tags: \frx \fry \frz \fax \fay warp each run's flattened
// outline with libass's matrix (about \org, else the alignment anchor);
// \p drawings are paths built from the parsed commands; \be and \blur
// blur the border mask (the fill mask without a border); a \kf sweep splits
// the fill at its boundary; \clip and \iclip (rectangle or drawing) mask
// the finished raster. Positions of unpositioned events are taken without
// collision moves for \org and clips. Animated events (\t, karaoke) are
// resolved at paint time (sub_event_at): every state is a raster of the
// event's family, and the newest one shows until the next is ready.
// Steps 1-4 run on the renderer's worker thread, on a private copy of the
// event (a job). Per paint: select the active events and the lookahead
// (nearby starts forward, ends backward), queue a job for each without a
// raster, position each ready raster (alignment, margins, \pos, \move,
// collision stacking per layer) and composite it with GdiAlphaBlend; fades
// are its constant alpha.
//
// Sharing: the cache, the job queue and the font commands are guarded by
// sub_renderer::lock. The paint thread holds it for the whole draw (lookup,
// copies of new events, compositing: no rasterizing); the worker holds it
// only to pick a job, insert a raster and move evicted rasters out (it frees
// them after unlocking). Every GDI+ object (fonts, private font collection,
// string format, bitmaps) lives on the worker; the paint thread uses GDI
// (GdiAlphaBlend on its own memory DC) only. Each draw is an epoch: cache
// entries and jobs carry the last epoch that wanted them, and the worker
// evicts entries and drops jobs older than the latest epoch.
//
// No C++ standard library: the viewer's Clang does not accept the installed
// MSVC STL headers, so containers here are small malloc-backed arrays.
#define WIN32_LEAN_AND_MEAN
#include "subtitle-render.h"
#include "moon-trace.h"
#include "../../subtitle/subtitle_track.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <objidl.h>
#include <gdiplus.h>
#include <usp10.h>

namespace {

// GDI returns integral advances. A 2048-unit TrueType em (e.g. Arial)
// measured at half-size accumulates rounding across a long line.
constexpr int kRefEm = 2048;                 // GDI measuring em, pixels
constexpr uint32_t kMaxActive = 256;         // events drawn per paint
constexpr uint32_t kMaxRuns = 1024;          // runs per event
constexpr uint32_t kMaxChars = 8192;         // UTF-16 units per event
constexpr uint32_t kMaxGroups = 512;         // distinct attribute groups per event
constexpr uint32_t kMaxLines = 512;
constexpr int kMaxSide = 8192;               // event raster side
constexpr uint64_t kMaxPixels = 4096ull * 4096;
constexpr uint64_t kMaxCacheBytes = 384ull << 20;
constexpr uint64_t kMaxMaskBytes = 128ull << 20;  // coverage masks per event
constexpr uint32_t kMaxFonts = 64;
constexpr double kMaxEmPx = 2048;
constexpr double kMaxOutlinePx = 256;
constexpr double kMaxShadowPx = 1024;
// Synthetic italic: libass's oblique (0x5700 / 65536), which GDI+'s also
// matches within 0.002 (measured on Impact at 600 px).
constexpr double kItalicShear = 0x5700 / 65536.0;
constexpr double kPathEm = 256;              // em of the GDI+ outline paths
constexpr int64_t kLookaheadNs = 2000000000; // render events starting this soon
constexpr uint32_t kMaxLookahead = 48;       // upcoming events wanted per draw
constexpr uint32_t kSeekEvents = 8;          // speculative snapshots per seek
constexpr size_t kLookaheadCopyBytes = 2u << 20;   // lookahead copies per draw
constexpr uint64_t kMaxSnapshotPixels = 64ull << 20;  // PGS bytes copied per event
constexpr uint64_t kRetryEpochs = 30;        // a failed raster is retried after this many draws

template <typename T>
inline T mn(T a, T b) { return b < a ? b : a; }
template <typename T>
inline T mx(T a, T b) { return a < b ? b : a; }

double clampd(double v, double lo, double hi) {
  if (!(v >= lo)) return lo;  // also NaN
  if (!(v <= hi)) return hi;
  return v;
}

inline uint32_t div255(uint32_t v) { return (v + 128 + ((v + 128) >> 8)) >> 8; }

// A growable array of trivially copyable elements.
template <typename T>
struct vec {
  T* p = nullptr;
  size_t n = 0, cap = 0;
  vec() = default;
  vec(const vec&) = delete;
  vec& operator=(const vec&) = delete;
  ~vec() { free(p); }
  bool reserve(size_t c) {
    if (c <= cap) return true;
    size_t next = cap ? cap * 2 : 16;
    if (next < c) next = c;
    if (next > SIZE_MAX / sizeof(T)) return false;
    T* q = static_cast<T*>(realloc(p, next * sizeof(T)));
    if (!q) return false;
    p = q;
    cap = next;
    return true;
  }
  bool push(T v) {
    if (!reserve(n + 1)) return false;
    p[n++] = v;
    return true;
  }
  bool resize(size_t m) {  // new elements are zeroed
    if (!reserve(m)) return false;
    if (m > n) memset(static_cast<void*>(p + n), 0, (m - n) * sizeof(T));
    n = m;
    return true;
  }
  void release() {
    free(p);
    p = nullptr;
    n = cap = 0;
  }
  T& operator[](size_t i) { return p[i]; }
  const T& operator[](size_t i) const { return p[i]; }
  T& back() { return p[n - 1]; }
  size_t size() const { return n; }
  bool empty() const { return n == 0; }
};

// One GDI glyph outline cached in font_entry (see glyph_of).
struct glyph_slot {
  uint32_t key;           // UTF-16 + 1 or glyph id + 65537, 0 marks an empty slot
  uint32_t first, count;  // range in font_entry::gpts and gtypes
  bool missing;           // no outline in the GDI font: GDI+ draws it
  LONG ink_x;             // unhinted black box in kRefEm units
  UINT ink_width;
};

struct font_entry {
  wchar_t key[72];
  // GDI+ family: complex-script segments and glyphs the GDI font lacks
  // (GDI+ falls back to other fonts), and everything when GDI does not
  // know the family (gdi_outlines false). Owned.
  Gdiplus::FontFamily* family = nullptr;
  INT style = Gdiplus::FontStyleRegular;
  bool synth_bold = false, synth_italic = false;
  // GDI selected the face: metrics, advances and outlines all come from
  // the measure HFONT, as in VSFilter.
  bool gdi_outlines = false;
  double ascent_em = 0.905, descent_em = 0.212;  // cell ascent/descent per em
  double plus_ascent_em = 0.905;                 // the GDI+ family's cell ascent
  HFONT measure = nullptr;
  // GDI outlines in kPathEm units, x from the glyph origin and y down from
  // the cell top, cached on first use (open addressing, power-of-two size).
  vec<Gdiplus::PointF> gpts;
  vec<BYTE> gtypes;
  vec<glyph_slot> gslots;
  size_t gused = 0;
  double under_pos = -0.106, under_size = 0.073;  // em units, positive above baseline
  double strike_pos = 0.26, strike_size = 0.05;
  ~font_entry() {
    delete family;
    if (measure) DeleteObject(measure);
  }
};

struct pgs_piece {
  int x, y, w, h;  // relative to the video box
  HBITMAP dib;
};

// Identity of one event of one track.
struct event_key {
  const sub_track* track;
  uint32_t index;
  uint64_t source_offset;
  int64_t start_ns, end_ns, read_order;
  int32_t layer;
  uint32_t run_count, bitmap_count;
  uint64_t hash;
  // The unresolved event's hash: equal for every time state of an animated
  // event (\t, karaoke), whose hash changes with the state.
  uint64_t family;
};

bool same_event(const event_key& a, const event_key& b, bool same_index = true) {
  // Physical text packets keep their identity when earlier events arrive.
  if (a.source_offset != b.source_offset) return false;
  if (!same_index) {
    // Fallback: any raster of the same event, at any box size or time state.
    return a.track == b.track && a.start_ns == b.start_ns && a.end_ns == b.end_ns &&
           a.read_order == b.read_order && a.layer == b.layer && a.family == b.family;
  }
  return a.track == b.track && (a.source_offset || a.index == b.index) && a.start_ns == b.start_ns &&
         a.end_ns == b.end_ns && a.read_order == b.read_order && a.layer == b.layer &&
         a.run_count == b.run_count && a.bitmap_count == b.bitmap_count && a.hash == b.hash;
}

// What a raster of an event depends on besides the event.
struct raster_key {
  int box_w, box_h, play_x, play_y;
  uint32_t font_gen;  // bumped when attached fonts are added or cleared
  int layout_x, layout_y;  // LayoutRes, or storage for anamorphic ASS
};

bool same_raster(const raster_key& a, const raster_key& b) {
  return a.box_w == b.box_w && a.box_h == b.box_h && a.play_x == b.play_x &&
         a.play_y == b.play_y && a.font_gen == b.font_gen && a.layout_x == b.layout_x &&
         a.layout_y == b.layout_y;
}

// A queued seek and the currently selected picture can share one raster.
// Retargeting the queued seek need not supersede that selection as well.
struct hint_target {
  int64_t requested = 0;
  bool selected = false;
  bool superseded(int64_t previous, int64_t current) {
    selected = requested == current || (selected && previous == current);
    return !selected;
  }
};

struct cache_entry {
  event_key ev{};
  raster_key rk{};
  uint64_t epoch = 0;       // last draw that wanted it
  bool failed = false;      // over budget or out of memory: retried later
  bool speculative = false; // never substitute a guessed animation state
  hint_target hint;
  uint64_t fail_epoch = 0;
  uint64_t serial = 0;      // worker_total when it was inserted
  // Value.
  bool empty = true;
  double block_w = 0, block_h = 0;  // device pixels
  int bmp_x = 0, bmp_y = 0, bmp_w = 0, bmp_h = 0;  // raster origin in block coordinates
  HBITMAP dib = nullptr;
  vec<pgs_piece> pgs;
  uint64_t bytes = 0;
  ~cache_entry() {
    if (dib) DeleteObject(dib);
    for (size_t i = 0; i < pgs.size(); i++) DeleteObject(pgs[i].dib);
  }
};

struct run_info {
  bool visible;
  bool separate_rtl;
  font_entry* font;
  double em, hstretch, asc, desc, spacing;  // device px
  double ox, oy, shx, shy, bold_px;
  uint32_t colors[4];
  bool underline, strike;
  int border_style;
  double be, blur_px;  // \be passes, \blur Gaussian sigma (device px)
  double kfill;        // \kf sweep fraction, -1 none
  bool transformed;    // \frx \fry \frz \fax \fay
  double dsx, dsy;     // drawing units to device px (SUB_RUN_DRAWING)
};

struct item {
  uint32_t run, off;
  uint8_t len;
  bool space;
  bool hidden, split;
  BYTE level;
  double adv;  // device px including spacing
  double ext;  // unstretched glyph advance, device px, without spacing
};

struct range {
  uint32_t a, b;
};

struct line_info {
  uint32_t a, b;  // trimmed item range
  double width, asc, desc, top, x;
};

struct mask {
  int x = 0, y = 0, w = 0, h = 0;
  vec<uint8_t> a;
  uint8_t at(int px, int py) const {
    px -= x;
    py -= y;
    if (px < 0 || py < 0 || px >= w || py >= h) return 0;
    return a[(size_t)py * w + px];
  }
};

struct group {
  Gdiplus::GraphicsPath glyphs{Gdiplus::FillModeWinding};
  Gdiplus::GraphicsPath deco{Gdiplus::FillModeWinding};
  uint32_t colors[4] = {0, 0, 0, 0};
  double ox = 0, oy = 0, shx = 0, shy = 0, bold_px = 0;
  double be = 0, blur_px = 0;
  double split_x = 0;      // \kf: fill left of split_x primary, right secondary
  bool has_split = false;
  uint32_t k_syl = 0;      // \kf: the karaoke syllable whose sweep this is
  double kfill = -1;
  bool is_box = false;
  bool has_deco = false;
  bool has_ink = false;
  double ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;  // ink bounds, block coordinates
  mask fill, outline;
};

struct group_list {
  vec<group*> g;
  ~group_list() {
    for (size_t i = 0; i < g.size(); i++) delete g[i];
  }
};

bool same_attrs(const group& g, const run_info& ri, bool box_mode) {
  const double ox = box_mode ? 0 : ri.ox, oy = box_mode ? 0 : ri.oy;
  return !g.is_box && !g.has_split && ri.kfill < 0 &&
         memcmp(g.colors, ri.colors, sizeof g.colors) == 0 && g.ox == ox &&
         g.oy == oy && g.shx == (box_mode ? 0 : ri.shx) && g.shy == (box_mode ? 0 : ri.shy) &&
         g.bold_px == ri.bold_px && g.be == ri.be && g.blur_px == ri.blur_px;
}

uint64_t fnv(uint64_t h, const void* data, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}
template <typename T>
uint64_t fnv_v(uint64_t h, const T& v) {
  return fnv(h, &v, sizeof v);
}

size_t bounded_wcslen(const wchar_t* s, size_t cap) {
  size_t n = 0;
  while (n < cap && s[n]) n++;
  return n;
}

}  // namespace

namespace {

// The worker thread's rendering state. Only the worker touches it (after
// sub_renderer_create and before the worker exits).
struct worker_ctx {
  ULONG_PTR token = 0;
  bool ok = false;  // GDI+ and the measuring DC are up
  HDC measure_dc = nullptr;
  Gdiplus::StringFormat* format = nullptr;
  vec<font_entry*> fonts;
  uint64_t cache_bytes = 0;  // cache bytes when the current job was picked
  vec<uint32_t> scratch;     // BGRA mask canvas
  vec<int> dx;               // measuring buffer
  vec<Gdiplus::PointF> glyph_points;  // one placed glyph outline
  vec<BYTE> outline_bytes;            // GetGlyphOutlineW buffer
  // Fonts attached to the media file: a GDI+ private collection searched
  // before the installed fonts, and the same bytes registered with GDI
  // (AddFontMemResourceEx) for the measuring HFONTs. Copied bytes are owned
  // here until the fonts are cleared; borrowed bytes belong to the caller.
  Gdiplus::PrivateFontCollection* private_fonts = nullptr;
  vec<HANDLE> gdi_fonts;
  vec<void*> font_data;
};

struct pending_font {
  void* data;
  size_t size;
  bool owned;
};

// A private copy of one event (runs, text, PGS pixels in one allocation) to
// be rendered for one raster key.
struct job {
  event_key ev{};
  raster_key rk{};
  sub_event e{};
  void* block = nullptr;
  uint64_t epoch = 0;         // last draw that wanted it
  uint64_t active_epoch = 0;  // last draw that found the event active
  int prio_class = 1;         // 0 active, 1 lookahead
  int64_t prio = 0;           // active: layer order; lookahead: start - t
  hint_target hint;           // target of a speculative job (prio < 0)
  ~job() { free(block); }
};

}  // namespace

struct sub_renderer {
  CRITICAL_SECTION lock;
  CONDITION_VARIABLE wake;     // the worker waits for work
  CONDITION_VARIABLE settled;  // flush and clear_fonts wait for the worker
  HANDLE thread = nullptr;
  // Guarded by lock.
  bool quit = false;
  bool idle = false;           // the worker found nothing to do
  uint64_t epoch = 1;          // zero retires a hint, even before the first draw
  uint32_t font_gen = 0;
  vec<cache_entry*> cache;
  uint64_t cache_bytes = 0;
  vec<job*> jobs;              // waiting
  job* current = nullptr;      // being rendered
  bool current_cancelled = false;
  vec<cache_entry*> trash_entries;  // freed by the worker
  vec<job*> trash_jobs;
  vec<pending_font> pending_fonts;
  uint64_t clear_request = 0, clear_done = 0;
  uint64_t fonts_queued = 0;   // fonts queued since the last clear
  HWND notify = nullptr;
  uint64_t worker_total = 0;
  const sub_track* last_track = nullptr;
  int64_t last_time = 0;
  raster_key last_raster{};
  event_key seek[kSeekEvents]{};
  uint32_t seek_count = 0;
  // Paint thread only.
  HDC blit_dc = nullptr;
  HGDIOBJ blit_original = nullptr;
  sub_renderer_stats stats{};
  uint64_t seen_total = 0;
  // Worker only.
  worker_ctx w;
};

namespace {

void restore_blit(sub_renderer* r) {
  if (r->blit_dc && r->blit_original) SelectObject(r->blit_dc, r->blit_original);
}

// Requires the lock. Moves every raster and job to the trash (the worker
// frees them) and cancels the raster in progress.
void drop_all_locked(sub_renderer* r) {
  r->last_track = nullptr;
  r->seek_count = 0;
  for (size_t i = 0; i < r->cache.size(); i++) {
    if (!r->trash_entries.push(r->cache[i])) delete r->cache[i];
  }
  r->cache.n = 0;
  r->cache_bytes = 0;
  for (size_t i = 0; i < r->jobs.size(); i++) {
    if (!r->trash_jobs.push(r->jobs[i])) delete r->jobs[i];
  }
  r->jobs.n = 0;
  if (r->current) r->current_cancelled = true;
  r->idle = false;
  WakeConditionVariable(&r->wake);
}

// The real faces GDI selects under one family name, by style (bit 0 bold,
// bit 1 italic), each with its own weight (OS/2 usWeightClass), so that
// requesting exactly that weight and slant never synthesizes.
struct gdi_faces {
  wchar_t face[LF_FACESIZE];
  bool have[4];
  LONG weight[4];
};

// Attached fonts (AddFontMemResourceEx) cannot be enumerated, so probe
// the four styles and read what GDI actually selected.
bool find_faces(HDC dc, const wchar_t* name, gdi_faces* out) {
  memset(out, 0, sizeof *out);
  if (!dc || !name || !*name || wcslen(name) >= LF_FACESIZE) return false;
  for (int k = 0; k < 4; k++) {
    HFONT probe = CreateFontW(-kRefEm, 0, 0, 0, (k & 1) ? FW_BOLD : FW_NORMAL, (k & 2) ? TRUE : FALSE,
                              FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, name);
    if (!probe) continue;
    HGDIOBJ old = SelectObject(dc, probe);
    WCHAR face[LF_FACESIZE] = {0};
    // GDI finds the OS/2 table; Wuffs reads its fields (subtitle/font.wuffs).
    BYTE os2[64];
    uint16_t weight_class = 0, fs = 0;
    // The family must be the one named: otherwise GDI substituted another.
    if (GetTextFaceW(dc, LF_FACESIZE, face) && !_wcsicmp(face, name) &&
        GetFontData(dc, 0x322F534F /* 'OS/2' */, 0, os2, sizeof os2) == sizeof os2 &&
        sub_font_os2_style(os2, sizeof os2, &weight_class, &fs)) {
      const LONG weight = mn(mx((int)weight_class, 1), 1000);
      const int real = (weight >= FW_SEMIBOLD ? 1 : 0) | ((fs & 0x201) ? 2 : 0);  // italic, oblique
      if (!out->have[real]) {
        out->have[real] = true;
        out->weight[real] = weight;
        memcpy(out->face, face, sizeof out->face);
      }
    }
    SelectObject(dc, old);
    DeleteObject(probe);
  }
  return out->have[0] || out->have[1] || out->have[2] || out->have[3];
}

// Read one GGO_BEZIER outline (lines and cubic Beziers in 16.16 pixels at
// kRefEm, y up from the baseline) into f's cache: kPathEm units, y down
// from the cell top.
bool parse_outline(font_entry* f, const BYTE* p, DWORD size) {
  const double s = kPathEm / (double)kRefEm, top = f->ascent_em * kPathEm;
  auto point = [&](const POINTFX& q) {
    return Gdiplus::PointF((Gdiplus::REAL)((q.x.value + q.x.fract / 65536.0) * s),
                           (Gdiplus::REAL)(top - (q.y.value + q.y.fract / 65536.0) * s));
  };
  const BYTE* end = p + size;
  while (p < end) {
    if ((size_t)(end - p) < sizeof(TTPOLYGONHEADER)) return false;
    const auto* h = reinterpret_cast<const TTPOLYGONHEADER*>(p);
    if (h->dwType != TT_POLYGON_TYPE || h->cb < sizeof *h || h->cb > (size_t)(end - p)) return false;
    const BYTE* q = p + sizeof *h;
    const BYTE* last = p + h->cb;
    if (!f->gpts.push(point(h->pfxStart)) || !f->gtypes.push(Gdiplus::PathPointTypeStart)) return false;
    while (q < last) {
      const size_t head = offsetof(TTPOLYCURVE, apfx);
      if ((size_t)(last - q) < head) return false;
      const auto* c = reinterpret_cast<const TTPOLYCURVE*>(q);
      const size_t bytes = head + (size_t)c->cpfx * sizeof(POINTFX);
      if (bytes > (size_t)(last - q)) return false;
      BYTE type;
      if (c->wType == TT_PRIM_LINE) {
        type = Gdiplus::PathPointTypeLine;
      } else if (c->wType == TT_PRIM_CSPLINE && c->cpfx % 3 == 0) {
        type = Gdiplus::PathPointTypeBezier;
      } else {
        return false;
      }
      for (WORD k = 0; k < c->cpfx; k++) {
        if (!f->gpts.push(point(c->apfx[k])) || !f->gtypes.push(type)) return false;
      }
      q += bytes;
    }
    f->gtypes[f->gtypes.size() - 1] |= Gdiplus::PathPointTypeCloseSubpath;
    p = last;
  }
  return true;
}

// The cached GDI outline of one UTF-16 code unit in f, or null when the
// GDI font has no glyph for it (or GDI gives no outline): GDI+ then draws
// it, with its font fallback.
const glyph_slot* glyph_of(worker_ctx* r, font_entry* f, wchar_t ch, bool by_id = false) {
  if (!f->gdi_outlines || !f->measure || !r->measure_dc) return nullptr;
  if (!f->gslots.size() && !f->gslots.resize(64)) return nullptr;
  const uint32_t key = (uint32_t)ch + (by_id ? 65537u : 1u);
  size_t mask = f->gslots.size() - 1, h = (key * 2654435761u) & mask;
  for (; f->gslots[h].key; h = (h + 1) & mask) {
    if (f->gslots[h].key == key) return f->gslots[h].missing ? nullptr : &f->gslots[h];
  }
  if ((f->gused + 1) * 2 > f->gslots.size()) {
    vec<glyph_slot> bigger;
    if (!bigger.resize(f->gslots.size() * 2)) return nullptr;
    const size_t big_mask = bigger.size() - 1;
    for (size_t i = 0; i < f->gslots.size(); i++) {
      if (!f->gslots[i].key) continue;
      size_t g = (f->gslots[i].key * 2654435761u) & big_mask;
      while (bigger[g].key) g = (g + 1) & big_mask;
      bigger[g] = f->gslots[i];
    }
    glyph_slot* p = f->gslots.p;
    f->gslots.p = bigger.p;
    bigger.p = p;
    const size_t n = f->gslots.n, cap = f->gslots.cap;
    f->gslots.n = bigger.n;
    f->gslots.cap = bigger.cap;
    bigger.n = n;
    bigger.cap = cap;
    mask = f->gslots.size() - 1;
    for (h = (key * 2654435761u) & mask; f->gslots[h].key;) h = (h + 1) & mask;
  }
  glyph_slot slot = {key, (uint32_t)f->gpts.size(), 0, true, 0, 0};
  HGDIOBJ old = SelectObject(r->measure_dc, f->measure);
  WORD index = by_id ? ch : 0xFFFF;
  if ((by_id || GetGlyphIndicesW(r->measure_dc, &ch, 1, &index, GGI_MARK_NONEXISTING_GLYPHS) == 1) &&
      index != 0xFFFF) {
    GLYPHMETRICS gm;
    const MAT2 identity = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
    const UINT format = GGO_BEZIER | GGO_UNHINTED | GGO_GLYPH_INDEX;
    const DWORD size = GetGlyphOutlineW(r->measure_dc, index, format, &gm, 0, nullptr, &identity);
    if (size == 0) {
      slot.missing = false;  // a blank glyph
    } else if (size != GDI_ERROR && r->outline_bytes.resize(size) &&
               GetGlyphOutlineW(r->measure_dc, index, format, &gm, size, r->outline_bytes.p,
                                &identity) != GDI_ERROR &&
               parse_outline(f, r->outline_bytes.p, size)) {
      slot.missing = false;
      slot.ink_x = gm.gmptGlyphOrigin.x;
      slot.ink_width = gm.gmBlackBoxX;
    }
  }
  SelectObject(r->measure_dc, old);
  if (slot.missing) {
    f->gpts.n = slot.first;
    f->gtypes.n = slot.first;
  }
  slot.count = (uint32_t)f->gpts.size() - slot.first;
  f->gslots[h] = slot;
  f->gused++;
  return slot.missing ? nullptr : &f->gslots[h];
}

bool add_outline(worker_ctx* r, font_entry* f, Gdiplus::GraphicsPath& path,
                 const glyph_slot* g, double x, double y) {
  if (!g) return false;
  if (!g->count) return true;
  if (!r->glyph_points.resize(g->count)) return false;
  for (uint32_t i = 0; i < g->count; i++) {
    r->glyph_points[i] = f->gpts[g->first + i];
    r->glyph_points[i].X += (Gdiplus::REAL)x;
    r->glyph_points[i].Y += (Gdiplus::REAL)y;
  }
  Gdiplus::GraphicsPath glyph(r->glyph_points.p, f->gtypes.p + g->first, (INT)g->count,
                              Gdiplus::FillModeWinding);
  return path.AddPath(&glyph, FALSE) == Gdiplus::Ok;
}

// Add one glyph (len UTF-16 units) at x, path units: the GDI outline when
// the font has one, else GDI+'s AddString with its baseline on GDI's.
void add_glyph(worker_ctx* r, font_entry* f, Gdiplus::GraphicsPath& path, const wchar_t* text,
               uint32_t len, double x) {
  if (len == 1 && add_outline(r, f, path, glyph_of(r, f, text[0]), x, 0))
    return;
  path.AddString(text, (INT)len, f->family, f->style, (Gdiplus::REAL)kPathEm,
                 Gdiplus::PointF((Gdiplus::REAL)x,
                                 (Gdiplus::REAL)((f->ascent_em - f->plus_ascent_em) * kPathEm)),
                 r->format);
}

// Complex scripts with letter spacing need shaped glyph advances, which
// AddString does not expose. Work on one logical piece at a time. Reject
// a missing glyph or mixed script before publishing any partial path.
bool spaced_shape(worker_ctx* r, const run_info& ri, Gdiplus::GraphicsPath& path,
                  const wchar_t* text, int n, BYTE level, double lead) {
  font_entry* f = ri.font;
  if (!f->gdi_outlines || !f->measure || !r->measure_dc || n < 1 || n > (int)kMaxChars) return false;
  SCRIPT_CONTROL control{};
  SCRIPT_STATE state{};
  state.uBidiLevel = level;
  SCRIPT_ITEM part[3]{};
  int count = 0;
  if (FAILED(ScriptItemize(text, n, 2, &control, &state, part, &count)) || count != 1)
    return false;
  const int cap = n * 2 + 16;
  vec<WORD> glyphs, clusters;
  vec<SCRIPT_VISATTR> vis;
  vec<int> widths;
  vec<GOFFSET> offsets;
  if (!glyphs.resize(cap) || !vis.resize(cap) || !clusters.resize(n) ||
      !widths.resize(cap) || !offsets.resize(cap)) return false;
  HGDIOBJ old = SelectObject(r->measure_dc, f->measure);
  if (!old || old == HGDI_ERROR) return false;
  SCRIPT_CACHE cache = nullptr;
  SCRIPT_ANALYSIS a = part[0].a;
  int size = 0;
  const bool ready = SUCCEEDED(ScriptShape(r->measure_dc, &cache, text, n, cap, &a,
                                            glyphs.p, clusters.p, vis.p, &size)) &&
                     size > 0 && size <= cap &&
                     SUCCEEDED(ScriptPlace(r->measure_dc, &cache, glyphs.p, size, vis.p, &a,
                                            widths.p, offsets.p, nullptr));
  ScriptFreeCache(&cache);
  SelectObject(r->measure_dc, old);
  if (!ready) return false;
  Gdiplus::GraphicsPath shaped(Gdiplus::FillModeWinding);
  const double scale = kPathEm / kRefEm;
  const double spacing = ri.spacing * kPathEm / (ri.em * ri.hstretch);
  double pen = lead;
  for (int i = 0; i < size; i++) {
    if (i && vis[i].fClusterStart) pen += spacing;
    if (!glyphs[i] || !add_outline(r, f, shaped, glyph_of(r, f, glyphs[i], true),
                                   pen + offsets[i].du * scale, -(offsets[i].dv * scale))) return false;
    pen += widths[i] * scale;
  }
  return path.AddPath(&shaped, FALSE) == Gdiplus::Ok;
}

Gdiplus::FontFamily* try_family(const wchar_t* name,
                                Gdiplus::FontCollection* collection = nullptr) {
  if (!name || !*name) return nullptr;
  auto* f = new Gdiplus::FontFamily(name, collection);
  if (f->GetLastStatus() == Gdiplus::Ok && f->IsAvailable()) return f;
  delete f;
  return nullptr;
}

font_entry* get_font(worker_ctx* r, const wchar_t* requested, bool bold, bool italic) {
  wchar_t name[64];
  size_t n = requested ? bounded_wcslen(requested, 63) : 0;
  size_t s = 0;
  while (s < n && (requested[s] == L'@' || requested[s] == L' ')) s++;
  while (n > s && requested[n - 1] == L' ') n--;
  if (n > s) memcpy(name, requested + s, (n - s) * sizeof(wchar_t));
  name[n - s] = 0;
  wchar_t key[72];
  size_t k = 0;
  for (; name[k]; k++) key[k] = (wchar_t)towlower(name[k]);
  key[k++] = L'|';
  key[k++] = bold ? L'b' : L'-';
  key[k++] = italic ? L'i' : L'-';
  key[k] = 0;
  for (size_t i = 0; i < r->fonts.size(); i++) {
    if (!wcscmp(r->fonts[i]->key, key)) return r->fonts[i];
  }
  if (r->fonts.size() >= kMaxFonts) return r->fonts[0];  // font budget exhausted
  // GDI chooses the face, as in VSFilter. GDI+ misreports private
  // families: every style reads as available (a Regular request can draw
  // the Bold file while GDI measures the Regular one), CFF fonts get a
  // 1 em cell, and TrueType fonts added after a CFF one disappear.
  gdi_faces faces;
  bool gdi = find_faces(r->measure_dc, name, &faces);
  Gdiplus::FontFamily* family = nullptr;
  if (gdi && r->private_fonts) family = try_family(faces.face, r->private_fonts);
  if (gdi && !family) family = try_family(faces.face);
  if (!family && r->private_fonts) family = try_family(name, r->private_fonts);
  if (!family) family = try_family(name);
  if (!gdi && !family) {
    gdi = find_faces(r->measure_dc, L"Arial", &faces) ||
          find_faces(r->measure_dc, L"Segoe UI", &faces);
  }
  if (!family) family = try_family(L"Arial");
  if (!family) family = try_family(L"Segoe UI");
  if (!family) {
    const Gdiplus::FontFamily* generic = Gdiplus::FontFamily::GenericSansSerif();
    family = generic ? generic->Clone() : nullptr;
  }
  if (!family) return r->fonts.empty() ? nullptr : r->fonts[0];
  auto* entry = new font_entry();
  memcpy(entry->key, key, sizeof key);
  entry->family = family;
  const INT want = (bold ? Gdiplus::FontStyleBold : 0) | (italic ? Gdiplus::FontStyleItalic : 0);
  if (gdi) {
    // The real face for both attributes, else for one (synthesizing the
    // other), else the plain face. Only real faces are requested, so GDI
    // never synthesizes.
    const int order[7] = {want, want & 1, want & 2, 0, 1, 2, 3};
    int pick = 0;
    for (int k : order) {
      if (faces.have[k]) {
        pick = k;
        break;
      }
    }
    entry->gdi_outlines = true;
    entry->style = pick;
    entry->synth_bold = bold && !(pick & 1);
    entry->synth_italic = italic && !(pick & 2);
    const LONG weight = faces.have[pick] ? faces.weight[pick] : (pick & 1) ? FW_BOLD : FW_NORMAL;
    entry->measure = CreateFontW(-kRefEm, 0, 0, 0, weight, (pick & 2) ? TRUE : FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, faces.face);
  } else if (family->IsStyleAvailable(want)) {
    entry->style = want;
  } else {
    // Prefer the real face for one attribute and synthesize the other.
    const INT order[4] = {want & Gdiplus::FontStyleBold, want & Gdiplus::FontStyleItalic,
                          Gdiplus::FontStyleRegular, Gdiplus::FontStyleBoldItalic};
    entry->style = Gdiplus::FontStyleRegular;
    for (INT candidate : order) {
      if (family->IsStyleAvailable(candidate)) {
        entry->style = candidate;
        break;
      }
    }
    entry->synth_bold = bold && !(entry->style & Gdiplus::FontStyleBold);
    entry->synth_italic = italic && !(entry->style & Gdiplus::FontStyleItalic);
  }
  if (family) {
    const double em = family->GetEmHeight(entry->style);
    const double asc = family->GetCellAscent(entry->style);
    const double desc = family->GetCellDescent(entry->style);
    if (em > 0 && asc + desc > 0) {
      entry->ascent_em = entry->plus_ascent_em = asc / em;
      entry->descent_em = desc / em;
    }
  }
  if (!entry->gdi_outlines) {
    WCHAR face[LF_FACESIZE] = {0};
    family->GetFamilyName(face);
    entry->measure = CreateFontW(-kRefEm, 0, 0, 0,
        (entry->style & Gdiplus::FontStyleBold) ? FW_BOLD : FW_NORMAL,
        (entry->style & Gdiplus::FontStyleItalic) ? TRUE : FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
  }
  if (entry->measure && r->measure_dc) {
    HGDIOBJ old = SelectObject(r->measure_dc, entry->measure);
    // ASS sizes are cell heights over GDI's (Windows) ascent and descent,
    // as VSFilter and libass measure them.
    TEXTMETRICW tm;
    if (entry->gdi_outlines && GetTextMetricsW(r->measure_dc, &tm) && tm.tmAscent + tm.tmDescent > 0) {
      entry->ascent_em = tm.tmAscent / (double)kRefEm;
      entry->descent_em = tm.tmDescent / (double)kRefEm;
    }
    UINT size = GetOutlineTextMetricsW(r->measure_dc, 0, nullptr);
    if (size >= sizeof(OUTLINETEXTMETRICW)) {
      auto* otm = static_cast<OUTLINETEXTMETRICW*>(malloc(size));
      if (otm && GetOutlineTextMetricsW(r->measure_dc, size, otm)) {
        entry->under_pos = otm->otmsUnderscorePosition / (double)kRefEm;
        entry->under_size = mx(1, (int)otm->otmsUnderscoreSize) / (double)kRefEm;
        entry->strike_pos = otm->otmsStrikeoutPosition / (double)kRefEm;
        entry->strike_size = mx(1, (int)otm->otmsStrikeoutSize) / (double)kRefEm;
      }
      free(otm);
    }
    SelectObject(r->measure_dc, old);
  }
  if (!r->fonts.push(entry)) {
    delete entry;
    return r->fonts.empty() ? nullptr : r->fonts[0];
  }
  return entry;
}

void play_res(const sub_track* track, int* px, int* py) {
  int x = track->play_res_x > 0 ? track->play_res_x : 0;
  int y = track->play_res_y > 0 ? track->play_res_y : 0;
  if (!x && !y) {
    x = 384;
    y = 288;
  } else if (!y) {
    y = x == 1280 ? 1024 : mx(1, (int)((int64_t)x * 3 / 4));
  } else if (!x) {
    x = y == 1024 ? 1280 : mx(1, (int)mn<int64_t>((int64_t)y * 4 / 3, 1 << 30));
  }
  *px = x;
  *py = y;
}

uint64_t event_hash(const sub_event* e) {
  uint64_t h = 0xcbf29ce484222325ull;
  h = fnv_v(h, e->alignment);
  h = fnv_v(h, e->margin_l);
  h = fnv_v(h, e->margin_r);
  h = fnv_v(h, e->margin_v);
  h = fnv_v(h, e->wrap_style);
  h = fnv_v(h, (int)e->kerning);
  h = fnv_v(h, (int)e->bidi_auto);
  h = fnv_v(h, e->video_w);
  h = fnv_v(h, e->video_h);
  if (e->runs) {
    uint32_t chars = 0;
    const uint32_t count = mn(e->run_count, kMaxRuns);
    for (uint32_t i = 0; i < count; i++) {
      const sub_run* run = &e->runs[i];
      h = fnv_v(h, run->kind);
      h = fnv_v(h, run->length);
      if (run->text && run->length && chars < kMaxChars) {
        const uint32_t n = mn(run->length, kMaxChars - chars);
        h = fnv(h, run->text, n * sizeof(wchar_t));
        chars += n;
      }
      h = fnv(h, run->font, bounded_wcslen(run->font, 64) * sizeof(wchar_t));
      h = fnv_v(h, run->size);
      h = fnv(h, run->colors, sizeof run->colors);
      const uint32_t flags = (uint32_t)run->bold | (uint32_t)run->italic << 1 |
                             (uint32_t)run->underline << 2 | (uint32_t)run->strike << 3;
      h = fnv_v(h, flags);
      const float f[7] = {run->outline_x, run->outline_y, run->shadow_x, run->shadow_y,
                          run->scale_x, run->scale_y, run->spacing};
      h = fnv(h, f, sizeof f);
      h = fnv_v(h, run->border_style);
      const float g[11] = {run->frx, run->fry, run->frz, run->fax, run->fay, run->be, run->blur,
                           run->karaoke_fill, run->drawing_scale, run->pbo, (float)run->path_count};
      h = fnv(h, g, sizeof g);
      h = fnv_v(h, run->path_first);
      h = fnv_v(h, (int)run->karaoke_syllable);
    }
  }
  {
    const float f[8] = {(float)e->has_org, e->org_x, e->org_y, (float)e->clip_mode,
                        (float)e->clip_inverse, e->clip_x1, e->clip_y1, e->clip_scale};
    h = fnv(h, f, sizeof f);
    const float f2[4] = {e->clip_x2, e->clip_y2, (float)e->clip_first, (float)e->clip_count};
    h = fnv(h, f2, sizeof f2);
    const float f3[3] = {(float)e->has_pos, e->pos_x, e->pos_y};
    h = fnv(h, f3, sizeof f3);
    if (e->paths && e->path_count) h = fnv(h, e->paths, mn(e->path_count, 1u << 16) * sizeof *e->paths);
  }
  if (e->bitmaps) {
    for (uint32_t i = 0; i < e->bitmap_count && i < 64; i++) {
      const sub_bitmap* b = &e->bitmaps[i];
      const int v[4] = {b->x, b->y, b->w, b->h};
      h = fnv(h, v, sizeof v);
      if (b->bgra && b->w > 0 && b->h > 0) {
        const uint64_t total = (uint64_t)b->w * b->h;
        for (uint64_t k = 0; k < 32; k++) h = fnv_v(h, b->bgra[total * k / 32]);
        h = fnv_v(h, b->bgra[total - 1]);
      }
    }
  }
  return h;
}

HBITMAP create_dib(int w, int h, uint32_t** bits) {
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(info.bmiHeader);
  info.bmiHeader.biWidth = w;
  info.bmiHeader.biHeight = -h;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  void* p = nullptr;
  HBITMAP dib = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &p, nullptr, 0);
  if (!dib || !p) {
    if (dib) DeleteObject(dib);
    return nullptr;
  }
  *bits = static_cast<uint32_t*>(p);
  return dib;
}

// Composite colour (ASS 0xAABBGGRR) through coverage m, shifted by (dx, dy),
// optionally minus coverage `cut`, into the premultiplied canvas.
void composite(uint32_t* canvas, int cw, int ch, uint32_t ass_color, const mask& m,
               const mask* cut, int dx, int dy) {
  const uint32_t alpha = 255 - (ass_color >> 24);
  if (!alpha || m.w <= 0 || m.h <= 0) return;
  const uint32_t cr = ass_color & 0xff, cg = (ass_color >> 8) & 0xff, cb = (ass_color >> 16) & 0xff;
  const int x0 = mx(0, m.x + dx), x1 = mn(cw, m.x + m.w + dx);
  const int y0 = mx(0, m.y + dy), y1 = mn(ch, m.y + m.h + dy);
  for (int y = y0; y < y1; y++) {
    const uint8_t* row = &m.a[(size_t)(y - dy - m.y) * m.w];
    uint32_t* out = canvas + (size_t)y * cw;
    for (int x = x0; x < x1; x++) {
      uint32_t cov = row[x - dx - m.x];
      if (cut && cov) {
        const uint32_t c = cut->at(x - dx, y - dy);
        cov = cov > c ? cov - c : 0;
      }
      if (!cov) continue;
      const uint32_t sa = div255(cov * alpha);
      if (!sa) continue;
      const uint32_t d = out[x];
      const uint32_t inv = 255 - sa;
      const uint32_t b = div255(cb * sa) + div255((d & 0xff) * inv);
      const uint32_t g = div255(cg * sa) + div255(((d >> 8) & 0xff) * inv);
      const uint32_t rr = div255(cr * sa) + div255(((d >> 16) & 0xff) * inv);
      const uint32_t a = sa + div255((d >> 24) * inv);
      out[x] = mn(a, 255u) << 24 | mn(rr, 255u) << 16 | mn(g, 255u) << 8 | mn(b, 255u);
    }
  }
}

// Rasterize `paths` (filled, optionally stroked with radii rx, ry) as
// coverage into m over the rectangle `area` of the scratch canvas.
void rasterize(Gdiplus::Graphics& gfx, uint32_t* scratch, int sw, int sh, const RECT& area,
               Gdiplus::GraphicsPath* const* paths, int path_count, double rx, double ry,
               double bold_px, mask* m) {
  const int x0 = mx(0, (int)area.left), x1 = mn(sw, (int)area.right);
  const int y0 = mx(0, (int)area.top), y1 = mn(sh, (int)area.bottom);
  m->x = x0;
  m->y = y0;
  m->w = mx(0, x1 - x0);
  m->h = mx(0, y1 - y0);
  if (!m->w || !m->h || !m->a.resize((size_t)m->w * m->h)) {
    m->w = m->h = 0;
    return;
  }
  for (int y = y0; y < y1; y++) memset(scratch + (size_t)y * sw + x0, 0, (size_t)m->w * 4);
  Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
  Gdiplus::Pen* pen = nullptr;
  if (rx > 0 || ry > 0) {
    // A pen of width 2 scaled by the outline radii: elliptical when
    // \xbord and \ybord differ.
    rx = mx(rx, 0.01);
    ry = mx(ry, 0.01);
    if (fabs(rx - ry) < 1e-3) {
      pen = new Gdiplus::Pen(&white, (Gdiplus::REAL)(2 * rx));
    } else {
      pen = new Gdiplus::Pen(&white, 2.0f);
      pen->ScaleTransform((Gdiplus::REAL)rx, (Gdiplus::REAL)ry);
    }
    pen->SetLineJoin(Gdiplus::LineJoinRound);
    pen->SetStartCap(Gdiplus::LineCapRound);
    pen->SetEndCap(Gdiplus::LineCapRound);
  }
  Gdiplus::Pen* bold = nullptr;
  if (bold_px > 0) {
    bold = new Gdiplus::Pen(&white, (Gdiplus::REAL)(2 * bold_px));
    bold->SetLineJoin(Gdiplus::LineJoinRound);
  }
  for (int i = 0; i < path_count; i++) {
    if (!paths[i]) continue;
    gfx.FillPath(&white, paths[i]);
    if (bold) gfx.DrawPath(bold, paths[i]);
    if (pen) gfx.DrawPath(pen, paths[i]);
  }
  gfx.Flush(Gdiplus::FlushIntentionSync);
  delete pen;
  delete bold;
  for (int y = 0; y < m->h; y++) {
    const uint32_t* row = scratch + (size_t)(y + y0) * sw + x0;
    uint8_t* out = &m->a[(size_t)y * m->w];
    for (int x = 0; x < m->w; x++) out[x] = (uint8_t)(row[x] >> 24);
  }
}

bool render_pgs(worker_ctx* r, const sub_event* e, int box_w, int box_h, cache_entry* c) {
  if (!e->bitmaps || e->video_w <= 0 || e->video_h <= 0) return true;
  const double sx = (double)box_w / e->video_w, sy = (double)box_h / e->video_h;
  const uint32_t count = mn(e->bitmap_count, 64u);
  for (uint32_t i = 0; i < count; i++) {
    const sub_bitmap* b = &e->bitmaps[i];
    if (!b->bgra || b->w <= 0 || b->h <= 0 || b->w > 16384 || b->h > 16384) continue;
    const double fx0 = floor(b->x * sx + 0.5), fy0 = floor(b->y * sy + 0.5);
    const double fx1 = floor(((double)b->x + b->w) * sx + 0.5);
    const double fy1 = floor(((double)b->y + b->h) * sy + 0.5);
    if (!(fx1 > fx0 && fy1 > fy0)) continue;
    if (fx1 - fx0 > kMaxSide || fy1 - fy0 > kMaxSide) continue;
    if (fx0 < -kMaxSide || fy0 < -kMaxSide || fx0 > 4 * kMaxSide || fy0 > 4 * kMaxSide) continue;
    const int w = (int)(fx1 - fx0), h = (int)(fy1 - fy0);
    const uint64_t bytes = (uint64_t)w * h * 4;
    if (r->cache_bytes + c->bytes + bytes > kMaxCacheBytes) return false;
    uint32_t* bits = nullptr;
    HBITMAP dib = create_dib(w, h, &bits);
    if (!dib) return false;
    if (w == b->w && h == b->h) {
      memcpy(bits, b->bgra, bytes);
    } else {
      Gdiplus::Bitmap source(b->w, b->h, b->w * 4, PixelFormat32bppPARGB,
                             reinterpret_cast<BYTE*>(b->bgra));
      Gdiplus::Bitmap target(w, h, w * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(bits));
      Gdiplus::Graphics gfx(&target);
      Gdiplus::ImageAttributes edges;
      edges.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
      gfx.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
      gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
      gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      gfx.DrawImage(&source, Gdiplus::Rect(0, 0, w, h), 0, 0, b->w, b->h, Gdiplus::UnitPixel,
                    &edges);
      gfx.Flush(Gdiplus::FlushIntentionSync);
    }
    if (!c->pgs.push(pgs_piece{(int)fx0, (int)fy0, w, h, dib})) {
      DeleteObject(dib);
      return false;
    }
    c->bytes += bytes;
    c->empty = false;
  }
  return true;
}

// Direction marks affect the Unicode bidi algorithm but have no glyph or
// letter spacing. ZWJ and ZWNJ must still reach the shaping engine.
bool bidi_mark(wchar_t c) {
  return c == 0x061C || c == 0x200E || c == 0x200F ||
         (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}

// Encoding -1 asks for paragraph direction across style changes. Resolve
// before wrapping, reorder after wrapping. Keep one item per scalar and
// one object replacement character per drawing. The UTF-16 scratch space
// is bounded by the event budgets kMaxChars + kMaxRuns.
bool bidi_levels(const sub_event* ev, vec<item>& items, uint32_t a, uint32_t b) {
  if (b <= a) return true;
  vec<wchar_t> text;
  for (uint32_t i = a; i < b; i++) {
    const item& x = items[i];
    if (!x.len && !text.push(0xFFFC)) return false;
    for (uint32_t u = 0; u < x.len; u++)
      if (!text.push(ev->runs[x.run].text[x.off + u])) return false;
  }
  const int n = (int)text.size();
  vec<WORD> types;
  vec<SCRIPT_ITEM> scripts;
  if (!types.resize(n) || !scripts.resize(n + 2)) return false;
  SCRIPT_CONTROL control{};
  SCRIPT_STATE state{};
  if (GetStringTypeW(CT_CTYPE2, text.p, n, types.p)) {
    // P2: isolate contents do not determine the base direction.
    int isolates = 0;
    for (int i = 0; i < n; i++) {
      if (text[i] >= 0x2066 && text[i] <= 0x2068) isolates++;
      if (text[i] == 0x2069 && isolates) isolates--;
      if (isolates) continue;
      if (types[i] == C2_RIGHTTOLEFT) { state.uBidiLevel = 1; break; }
      if (types[i] == C2_LEFTTORIGHT) break;
    }
  }
  int count = 0;
  if (FAILED(ScriptItemize(text.p, n, n + 1, &control, &state, scripts.p, &count)) ||
      count <= 0 || count > n)
    return true;  // leave the paragraph in its original order
  int offset = 0, script = 0;
  for (uint32_t i = a; i < b; i++) {
    while (script + 1 < count && scripts[script + 1].iCharPos <= offset) script++;
    items[i].level = scripts[script].a.s.uBidiLevel;
    // Boundary-neutral ESC has no directional effect. Keep its visible
    // placeholder beside the preceding scalar instead of moving a .notdef
    // box to the other edge of a numeric run.
    if (i > a && text[offset] == 0x001B) items[i].level = items[i - 1].level;
    offset += items[i].len ? items[i].len : 1;
  }
  return true;
}

// In legacy ASS encoding, nonzero spacing puts simple RTL letters into
// separate logical pieces, in the same order as separate style runs.
// Do not separate combining marks, join controls or mixed runs.
bool separate_rtl_widths(HDC dc, const wchar_t* text, int n, int* dx) {
  if (!n || text[0] < 0x80) return false;
  vec<WORD> types, glyphs;
  vec<int> widths;
  if (!types.resize(n) || !glyphs.resize(n) || !widths.resize(n)) return false;
  if (!GetStringTypeW(CT_CTYPE2, text, n, types.p)) return false;
  for (int i = 0; i < n; i++) if (types[i] != C2_RIGHTTOLEFT || bidi_mark(text[i])) return false;
  if (!GetStringTypeW(CT_CTYPE3, text, n, types.p)) return false;
  for (int i = 0; i < n; i++)
    if (types[i] & (C3_NONSPACING | C3_DIACRITIC | C3_VOWELMARK | C3_HIGHSURROGATE | C3_LOWSURROGATE))
      return false;
  if (GetGlyphIndicesW(dc, text, n, glyphs.p, GGI_MARK_NONEXISTING_GLYPHS) != (DWORD)n) return false;
  for (int i = 0; i < n; i++) if (glyphs[i] == 0xFFFF || !glyphs[i]) return false;
  if (!GetCharWidthI(dc, 0, n, glyphs.p, widths.p)) return false;
  int sum = 0;
  for (int i = 0; i < n; i++) {
    if (widths[i] < 0 || widths[i] > INT32_MAX - sum) return false;
    widths[i] = sum += widths[i];
  }
  memcpy(dx, widths.p, n * sizeof(int));
  return true;
}

// L2 reorders pieces, not individual UTF-16 units. Each piece keeps its
// original logical order for GDI+ to shape cursive and combining text.
// Split off spaces so a trailing RTL space ends up left of its word.
bool bidi_line(vec<item>& items, uint32_t a, uint32_t b) {
  uint32_t k = a;
  while (k < b && !items[k].level) k++;
  if (k == b) return true;
  vec<range> pieces;
  vec<BYTE> levels;
  vec<int> order;
  vec<item> visual;
  if (!visual.reserve(b - a)) return false;
  for (uint32_t i = a; i < b;) {
    uint32_t j = i + 1;
    while (j < b && items[j].run == items[i].run &&
           items[j].level == items[i].level && items[j].space == items[i].space &&
           items[j].hidden == items[i].hidden) j++;
    if (!pieces.push(range{i, j}) || !levels.push(items[i].level)) return false;
    i = j;
  }
  if (!order.resize(pieces.size())) return false;
  if (FAILED(ScriptLayout((int)levels.size(), levels.p, order.p, nullptr))) return true;
  for (size_t i = 0; i < order.size(); i++) {
    if ((size_t)order[i] >= pieces.size()) return false;
    const range p = pieces[order[i]];
    for (uint32_t j = p.a; j < p.b; j++) {
      if (!visual.push(items[j])) return false;
      visual.back().split = j == p.a;
    }
  }
  if (visual.size() != b - a) return false;
  memcpy(items.p + a, visual.p, visual.size() * sizeof(item));
  return true;
}

// GDI+ may select a fallback face while adding a path. If GDI measured
// .notdef instead, the line's advances and baseline disagree with the ink.
// Prefer a face that covers a whole missing run. Never replace available
// glyphs of the requested face or split an individual grapheme here.
font_entry* covered_face(worker_ctx* r, const sub_run* run, uint32_t n, font_entry* base) {
  if (!base || !base->measure || !r->measure_dc || !n) return base;
  const wchar_t* t = run->text;
  bool probe = false, korean = false, cjk = false, indic = false;
  for (uint32_t i = 0; i < n; i++) {
    const wchar_t ch = t[i];
    if (ch >= 0xD800 && ch < 0xE000) return base;
    if (ch >= 0x80 && !bidi_mark(ch)) probe = true;
    if ((ch >= 0xAC00 && ch <= 0xD7AF) || (ch >= 0x1100 && ch <= 0x11FF)) korean = true;
    if (ch >= 0x3000 && ch <= 0x9FFF) cjk = true;
    if (ch >= 0x0900 && ch < 0x0E00) indic = true;
  }
  if (!probe) return base;
  vec<WORD> indices;
  if (!indices.resize(n)) return base;
  auto has = [&](font_entry* f, bool want_present) {
    if (!f || !f->measure) return false;
    HGDIOBJ old = SelectObject(r->measure_dc, f->measure);
    if (!old || old == HGDI_ERROR) return false;
    DWORD got = GetGlyphIndicesW(r->measure_dc, t, (int)n, indices.p,
                                 GGI_MARK_NONEXISTING_GLYPHS);
    SelectObject(r->measure_dc, old);
    if (got != n) return false;
    bool any = false;
    for (uint32_t i = 0; i < n; i++) {
      if (t[i] <= L' ' || bidi_mark(t[i]) || (t[i] >= 0x200B && t[i] <= 0x200D)) continue;
      if ((indices[i] != 0xFFFF && indices[i] != 0) != want_present) return false;
      any = true;
    }
    return any;
  };
  if (!has(base, false)) return base;
  const wchar_t* preferred = korean ? L"Malgun Gothic" : cjk ? L"Yu Gothic UI Semibold" :
                             indic ? L"Nirmala UI" : L"Arial";
  const wchar_t* faces[] = {preferred, cjk ? L"Microsoft YaHei" : L"Tahoma", L"Segoe UI"};
  for (const wchar_t* name : faces) {
    font_entry* f = get_font(r, name, run->bold, run->italic);
    if (f != base && has(f, true)) return f;
  }
  return base;
}

// Resolve the drawing parameters of one run. sx, sy: device px per script
// px; gx: the horizontal glyph scale (see render_text).
run_info resolve_run(worker_ctx* r, const sub_run* run, uint32_t n, double sx, double sy, double gx) {
  run_info ri;
  memset(&ri, 0, sizeof ri);
  ri.hstretch = 1;
  ri.border_style = 1;
  const double scale_x = clampd(run->scale_x, 0, 10000) / 100;
  const double scale_y = clampd(run->scale_y, 0, 10000) / 100;
  const double size = clampd(run->size, 0, 1e7);
  ri.font = get_font(r, run->font, run->bold, run->italic);
  if (run->kind == SUB_RUN_TEXT && run->text) ri.font = covered_face(r, run, n, ri.font);
  if (!ri.font) return ri;
  const double cell_em = ri.font->ascent_em + ri.font->descent_em;
  // VSFilter: Fontsize is the cell height (ascent + descent).
  ri.em = mn(size * sy * scale_y / cell_em, kMaxEmPx);
  ri.hstretch = scale_y > 0 ? clampd(gx * scale_x / (sy * scale_y), 0, 100) : 0;
  ri.visible = ri.em >= 0.05 && ri.hstretch > 1e-3;
  ri.asc = ri.font->ascent_em * ri.em;
  ri.desc = ri.font->descent_em * ri.em;
  ri.spacing = clampd(run->spacing * sx * scale_x, -kMaxEmPx, kMaxEmPx);
  ri.ox = clampd(run->outline_x * sx, 0, kMaxOutlinePx);
  ri.oy = clampd(run->outline_y * sy, 0, kMaxOutlinePx);
  if (ri.ox < 0.01) ri.ox = 0;
  if (ri.oy < 0.01) ri.oy = 0;
  ri.shx = clampd(run->shadow_x * sx, -kMaxShadowPx, kMaxShadowPx);
  ri.shy = clampd(run->shadow_y * sy, -kMaxShadowPx, kMaxShadowPx);
  // Synthetic bold widens outlines by em / 64 in all, as libass's
  // FT_Outline_Embolden (an Impact stem at 600 px: libass +7 px, GDI+ +10).
  ri.bold_px = ri.font->synth_bold ? ri.em / 128 : 0;
  memcpy(ri.colors, run->colors, sizeof ri.colors);
  ri.underline = run->underline;
  ri.strike = run->strike;
  ri.border_style = run->border_style;
  return ri;
}

bool has_content(const vec<item>& it, uint32_t a, uint32_t b) {
  for (uint32_t i = a; i < b; i++) {
    if (!it[i].space) return true;
  }
  return false;
}

// Wrap items [p0, p1) into lines (untrimmed ranges) following libass.
void wrap_paragraph(worker_ctx* w, const sub_event* ev, const vec<run_info>& runs,
                    const vec<item>& it, const vec<double>& pre, uint32_t p0, uint32_t p1,
                    double max_w, int style, vec<range>& out) {
  // Fit the ink between margins. The last advance includes \fsp and the
  // two outside bearings can absorb several more pixels. Keep the full
  // advances for alignment, pen placement and karaoke. Only the candidate
  // endpoints need glyph metrics, cached with their outlines for drawing.
  auto edge = [&](const item& v, bool right) {
    const run_info& ri = runs[v.run];
    if (v.len == 1 && ri.visible) {
      const glyph_slot* g = glyph_of(w, ri.font, ev->runs[v.run].text[v.off]);
      if (g && g->count)
        return (g->ink_x + (right ? (double)g->ink_width : 0)) * ri.em * ri.hstretch / kRefEm;
    }
    return right ? v.ext * ri.hstretch : 0.0;
  };
  auto width = [&](uint32_t a, uint32_t b) {
    while (a < b && it[a].space) a++;
    while (b > a && it[b - 1].space) b--;
    if (a == b) return 0.0;
    return pre[b - 1] - pre[a] + edge(it[b - 1], true) - edge(it[a], false);
  };
  const size_t first = out.size();
  if (style == 2 || !(max_w > 0) || width(p0, p1) <= max_w) {
    out.push(range{p0, p1});
    return;
  }
  uint32_t a = p0;
  while (out.size() - first < kMaxLines) {
    while (a < p1 && it[a].space) a++;
    if (a >= p1) break;
    if (width(a, p1) <= max_w) {
      out.push(range{a, p1});
      break;
    }
    uint32_t best = UINT32_MAX, over = UINT32_MAX;
    for (uint32_t s = a + 1; s < p1; s++) {
      if (!it[s].space || it[s - 1].space) continue;
      if (width(a, s) <= max_w) {
        best = s;
      } else {
        over = s;
        break;
      }
    }
    // A first word wider than the line overflows on its own line.
    const uint32_t b = best != UINT32_MAX ? best : over != UINT32_MAX ? over : p1;
    if (!out.push(range{a, b})) return;
    a = b;
    if (b >= p1) break;
  }
  if (out.size() == first) {
    out.push(range{p0, p1});
    return;
  }
  if (style != 0 && style != 3) return;
  // Balance: move last words down while the top line stays at least as
  // wide (style 0) or until the bottom line is at least as wide (style 3).
  const size_t lines = out.size() - first;
  bool changed = true;
  for (size_t pass = 0; changed && pass < 2 * lines + 4; pass++) {
    changed = false;
    for (size_t j = first; j + 1 < out.size(); j++) {
      const uint32_t a1 = out[j].a, b1 = out[j].b, b2 = out[j + 1].b;
      const double l1 = width(a1, b1);
      const double l2 = width(out[j + 1].a, b2);
      if (!(l1 > l2)) continue;
      uint32_t e = b1;
      while (e > a1 && it[e - 1].space) e--;
      uint32_t s = e;
      while (s > a1 && !it[s - 1].space) s--;  // start of the last word
      if (s <= a1 || !has_content(it, a1, s)) continue;
      uint32_t cut = s;
      while (cut > a1 && it[cut - 1].space) cut--;
      const double l1n = width(a1, cut);
      const double l2n = width(s, b2);
      if (l2n > max_w && l2 <= max_w) continue;
      if (style == 0 && l1n < l2n) continue;
      out[j].b = cut;
      out[j + 1].a = s;
      changed = true;
    }
  }
}

int halign_of(int alignment) {  // 0 left, 1 centre, 2 right
  const int a = (alignment >= 1 && alignment <= 9) ? alignment : 2;
  return (a - 1) % 3;
}
int valign_of(int alignment) {  // 0 bottom, 1 middle, 2 top
  const int a = (alignment >= 1 && alignment <= 9) ? alignment : 2;
  return (a - 1) / 3;
}

group* new_group(group_list& groups) {
  if (groups.g.size() >= kMaxGroups) return nullptr;
  auto* g = new group();
  if (!groups.g.push(g)) {
    delete g;
    return nullptr;
  }
  return g;
}

// The drawing commands ops[0 .. n) into path: point (x, y) maps to
// (x0 + x * kx, y0 + y * ky).
void add_drawing(Gdiplus::GraphicsPath& path, const sub_path_op* ops, uint32_t n, double x0,
                 double y0, double kx, double ky) {
  auto pt = [&](const sub_path_op& o) {
    return Gdiplus::PointF((Gdiplus::REAL)clampd(x0 + o.x * kx, -1e6, 1e6),
                           (Gdiplus::REAL)clampd(y0 + o.y * ky, -1e6, 1e6));
  };
  Gdiplus::PointF cur(0, 0);
  bool open = false;
  for (uint32_t i = 0; i < n; i++) {
    const sub_path_op& o = ops[i];
    if (o.op == SUB_PATH_MOVE) {
      if (open) path.CloseFigure();
      path.StartFigure();
      cur = pt(o);
      open = true;
    } else if (o.op == SUB_PATH_LINE && open) {
      const Gdiplus::PointF q = pt(o);
      path.AddLine(cur, q);
      cur = q;
    } else if (o.op == SUB_PATH_CUBIC && open && i + 2 < n && ops[i + 1].op == SUB_PATH_CUBIC &&
               ops[i + 2].op == SUB_PATH_CUBIC) {
      const Gdiplus::PointF q1 = pt(o), q2 = pt(ops[i + 1]), q3 = pt(ops[i + 2]);
      path.AddBezier(cur, q1, q2, q3);
      cur = q3;
      i += 2;
    } else if (o.op == SUB_PATH_CLOSE && open) {
      path.CloseFigure();
      open = false;
    }
  }
  if (open) path.CloseFigure();
}

// libass glyph transform (ass_render.c calc_transform_matrix): shear
// \fax about the run's top line and \fay about its start, then \frz, \frx,
// \fry about the origin (ox, oy) with libass's perspective distance.
struct warp_params {
  double fax, fay, top, left;
  double cz, sz, cx, sx, cy, sy;
  double ox, oy, dist;
};

warp_params make_warp(const sub_run* run, double top, double left, double ox, double oy,
                      double scale) {
  const double kPi = 3.14159265358979323846;
  warp_params w;
  w.fax = clampd(run->fax, -100, 100);
  w.fay = clampd(run->fay, -100, 100);
  w.top = top;
  w.left = left;
  const double frx = clampd(run->frx, -1e6, 1e6) * kPi / 180;
  const double fry = clampd(run->fry, -1e6, 1e6) * kPi / 180;
  const double frz = clampd(run->frz, -1e6, 1e6) * kPi / 180;
  w.sx = -sin(frx); w.cx = cos(frx);
  w.sy = sin(fry);  w.cy = cos(fry);
  w.sz = -sin(frz); w.cz = cos(frz);
  w.ox = ox;
  w.oy = oy;
  // libass works in 1/64 px here: 20000 / 64 device px per script px
  // (fitted against libass's \fry45 and \frx45 output: 308..318).
  w.dist = 20000.0 / 64 * scale;
  return w;
}

void warp_point(const warp_params& w, double& x, double& y) {
  double x0 = x + w.fax * (y - w.top);
  double y0 = y + w.fay * (x - w.left);
  x0 -= w.ox;
  y0 -= w.oy;
  const double x2 = x0 * w.cz - y0 * w.sz, y2 = x0 * w.sz + y0 * w.cz;
  const double y3 = y2 * w.cx, z3 = y2 * w.sx;
  const double x4 = x2 * w.cy - z3 * w.sy, z4 = x2 * w.sy + z3 * w.cy;
  const double z = mx(z4 + w.dist, w.dist * 1e-3);
  x = w.ox + x4 * w.dist / z;
  y = w.oy + y3 * w.dist / z;
}

// Replace path by its flattened, warped copy.
bool warp_path(Gdiplus::GraphicsPath& path, const warp_params& w) {
  path.Flatten(nullptr, 0.2f);
  Gdiplus::PathData data;
  if (path.GetPathData(&data) != Gdiplus::Ok || data.Count <= 0) return false;
  for (INT i = 0; i < data.Count; i++) {
    double x = data.Points[i].X, y = data.Points[i].Y;
    warp_point(w, x, y);
    data.Points[i].X = (Gdiplus::REAL)clampd(x, -1e6, 1e6);
    data.Points[i].Y = (Gdiplus::REAL)clampd(y, -1e6, 1e6);
  }
  Gdiplus::GraphicsPath warped(data.Points, data.Types, data.Count, Gdiplus::FillModeWinding);
  path.Reset();
  path.AddPath(&warped, FALSE);
  return true;
}

// Box blur passes (separable) approximating a Gaussian of sigma px, or
// \be's [1 2 1] passes; m keeps its bounds (padded by the caller).
void blur_mask(mask& m, double sigma, int be_passes, vec<uint16_t>& tmp) {
  if (m.w <= 0 || m.h <= 0) return;
  const size_t n = (size_t)m.w * m.h;
  if (!tmp.resize(n)) return;
  auto pass = [&](int radius, bool binomial) {
    // Horizontal into tmp (x 256), vertical back into m.
    for (int y = 0; y < m.h; y++) {
      const uint8_t* row = &m.a[(size_t)y * m.w];
      uint16_t* out = &tmp[(size_t)y * m.w];
      if (binomial) {
        for (int x = 0; x < m.w; x++) {
          const int a = x > 0 ? row[x - 1] : 0, b = row[x], c = x + 1 < m.w ? row[x + 1] : 0;
          out[x] = (uint16_t)((a + 2 * b + c) * 64);
        }
      } else {
        const int win = 2 * radius + 1;
        int sum = 0;
        for (int x = -radius; x <= radius; x++) sum += (x >= 0 && x < m.w) ? row[x] : 0;
        for (int x = 0; x < m.w; x++) {
          out[x] = (uint16_t)(sum * 256 / win);
          const int add = x + radius + 1, sub = x - radius;
          sum += (add < m.w ? row[add] : 0) - (sub >= 0 ? row[sub] : 0);
        }
      }
    }
    for (int x = 0; x < m.w; x++) {
      if (binomial) {
        for (int y = 0; y < m.h; y++) {
          const int a = y > 0 ? tmp[(size_t)(y - 1) * m.w + x] : 0, b = tmp[(size_t)y * m.w + x];
          const int c = y + 1 < m.h ? tmp[(size_t)(y + 1) * m.w + x] : 0;
          m.a[(size_t)y * m.w + x] = (uint8_t)mn((a + 2 * b + c + 512) / 1024, 255);
        }
      } else {
        const int win = 2 * radius + 1;
        int sum = 0;
        for (int y = -radius; y <= radius; y++) sum += (y >= 0 && y < m.h) ? tmp[(size_t)y * m.w + x] : 0;
        for (int y = 0; y < m.h; y++) {
          m.a[(size_t)y * m.w + x] = (uint8_t)mn((sum / win + 128) / 256, 255);
          const int add = y + radius + 1, sub = y - radius;
          sum += (add < m.h ? tmp[(size_t)add * m.w + x] : 0) - (sub >= 0 ? tmp[(size_t)sub * m.w + x] : 0);
        }
      }
    }
  };
  for (int i = 0; i < be_passes; i++) pass(1, true);
  if (sigma > 0.05) {
    // Three boxes: w = sqrt(12 sigma^2 / 3 + 1).
    // Rounded down: libass's \blur3 reaches 6 px past the ink at 8 bits
    // (FFmpeg's ass filter); radius 2 boxes reach 6, radius 3 reach 8.
    const int radius = mx(1, (int)((sqrt(4 * sigma * sigma + 1) - 1) / 2));
    for (int i = 0; i < 3; i++) pass(radius, false);
  }
}

bool render_text(worker_ctx* r, const sub_event* e, int box_w, int box_h, int px, int py,
                 int layout_x, int layout_y, cache_entry* c) {
  if (!e->runs || !e->run_count) return true;
  // Glyph widths use gx, the vertical scale times libass's pixel aspect: 1
  // (square pixels), or frame aspect / effective layout aspect. The
  // 384x288 PlayRes of converted SRT/WebVTT does not by itself
  // stretch glyphs on 16:9. Positions, margins, wrap width, outline, shadow
  // and drawings keep sx, as in libass (checked against it at 1920x1080).
  const double sx = (double)box_w / px, sy = (double)box_h / py;
  const double par = layout_x > 0 && layout_y > 0
                         ? clampd((double)box_w * layout_y / ((double)box_h * layout_x), 1e-3, 1e3)
                         : 1;
  const double gx = sy * par;
  const uint32_t run_count = mn(e->run_count, kMaxRuns);
  vec<run_info> runs;
  vec<item> items;
  vec<uint32_t> breaks;  // item index of each paragraph end
  vec<uint32_t> break_runs;
  if (!runs.resize(run_count)) return false;
  uint32_t chars = 0;
  for (uint32_t i = 0; i < run_count; i++) {
    const sub_run* run = &e->runs[i];
    const uint32_t n = mn(run->length, kMaxChars - chars);
    runs[i] = resolve_run(r, run, n, sx, sy, gx);
    run_info& rx = runs[i];
    rx.be = clampd(run->be, 0, 100);
    rx.blur_px = clampd(run->blur, 0, 100) * sy;
    rx.kfill = run->karaoke_fill > 0 && run->karaoke_fill < 1 ? run->karaoke_fill : -1;
    rx.transformed = run->frx != 0 || run->fry != 0 || run->frz != 0 || run->fax != 0 || run->fay != 0;
    if (run->kind == SUB_RUN_DRAWING) {
      // A drawing: one item as wide as its extent, standing on the baseline.
      if (!e->paths || run->path_first > e->path_count ||
          run->path_count > e->path_count - run->path_first || !(run->drawing_scale > 0))
        continue;
      const double scale_x = clampd(run->scale_x, 0, 10000) / 100;
      const double scale_y = clampd(run->scale_y, 0, 10000) / 100;
      rx.dsx = run->drawing_scale * sx * scale_x;
      rx.dsy = run->drawing_scale * sy * scale_y;
      double max_x = 0, max_y = 0;
      for (uint32_t k = 0; k < run->path_count; k++) {
        const sub_path_op& o = e->paths[run->path_first + k];
        max_x = mx(max_x, clampd(o.x, -1e6, 1e6));
        max_y = mx(max_y, clampd(o.y, -1e6, 1e6));
      }
      rx.visible = rx.dsx > 0 && rx.dsy > 0;
      rx.hstretch = 1;
      rx.spacing = 0;
      rx.asc = clampd((max_y - run->pbo) * rx.dsy, 0, 1e6);
      rx.desc = 0;
      item itm{};
      itm.run = i;
      itm.off = 0;
      itm.len = 0;
      itm.space = false;
      itm.ext = itm.adv = rx.visible ? clampd(max_x * rx.dsx, 0, 1e6) : 0;
      if (!items.push(itm)) return false;
      continue;
    }
    if (run->kind == SUB_RUN_HARD_BREAK) {
      if (!breaks.push((uint32_t)items.size()) || !break_runs.push(i)) return false;
      continue;
    }
    if (run->kind != SUB_RUN_TEXT || !run->text || !run->length || chars >= kMaxChars) continue;
    const run_info& ri = runs[i];
    chars += n;
    if (!r->dx.resize(n)) return false;
    memset(r->dx.p, 0, n * sizeof(int));
    int missing_advance = 0;
    int ascii[95];
    bool plain_ascii = false;
    if (ri.font && ri.font->measure && ri.visible) {
      HGDIOBJ old = SelectObject(r->measure_dc, ri.font->measure);
      SIZE size;
      if (!GetTextExtentExPointW(r->measure_dc, run->text, (int)n, 0, nullptr, r->dx.p, &size))
        memset(r->dx.p, 0, n * sizeof(int));
      // Literal ESC is text, never an escape sequence. GDI measures it as
      // a short space even when the renderer draws the font's .notdef box.
      if (wmemchr(run->text, 0x001B, n))
        GetCharWidthI(r->measure_dc, 0, 1, nullptr, &missing_advance);
      // On mixed-script lines LPK can kern even without "Kerning: yes".
      // Arial, for example, shortens a space before A from 569 to 456
      // units. The effect accumulates across the line. In paragraph mode
      // ASCII pieces are drawn glyph by glyph at their nominal advances.
      if (e->bidi_auto && !e->kerning && ri.font->gdi_outlines)
        plain_ascii = GetCharWidth32W(r->measure_dc, 0x20, 0x7E, ascii) != FALSE;
      if (e->kerning && n > 1) {
        // "Kerning: yes": kerned advances (GCP_USEKERNING), cumulative like
        // GetTextExtentExPointW's.
        vec<int> adv;
        if (adv.resize(n)) {
          GCP_RESULTSW gcp;
          memset(&gcp, 0, sizeof gcp);
          gcp.lStructSize = sizeof gcp;
          gcp.lpDx = adv.p;
          gcp.nGlyphs = n;
          if (GetCharacterPlacementW(r->measure_dc, run->text, (int)n, 0, &gcp, GCP_USEKERNING)) {
            int64_t sum = 0;
            for (uint32_t k = 0; k < n; k++) {
              sum += adv[k];
              r->dx[k] = (int)mn<int64_t>(INT32_MAX, mx<int64_t>(0, sum));
            }
          }
        }
      }
      if (!e->bidi_auto && ri.spacing != 0 && ri.font->gdi_outlines)
        rx.separate_rtl = separate_rtl_widths(r->measure_dc, run->text, (int)n, r->dx.p);
      SelectObject(r->measure_dc, old);
    }
    int prev = 0;
    for (uint32_t k = 0; k < n;) {
      uint8_t len = 1;
      const wchar_t ch = run->text[k];
      if (ch >= 0xD800 && ch < 0xDC00 && k + 1 < n && run->text[k + 1] >= 0xDC00 &&
          run->text[k + 1] < 0xE000)
        len = 2;
      const int end = r->dx[k + len - 1];
      const int width = ch == 0x001B && missing_advance > 0 ? missing_advance :
                        plain_ascii && ch >= 0x20 && ch <= 0x7E ? mx(0, ascii[ch - 0x20]) :
                        end > prev ? end - prev : 0;
      const double ext = width * ri.em / kRefEm;
      prev = mx(prev, end);
      item itm{};
      itm.run = i;
      itm.off = k;
      itm.len = len;
      itm.hidden = bidi_mark(ch);
      itm.space = itm.hidden || ch == L' ' || ch == 0x200B || ch == L'\t';
      itm.ext = ri.visible && !itm.hidden ? ext : 0;
      itm.adv = ri.visible && !itm.hidden ? ext * ri.hstretch + ri.spacing : 0;
      if (!items.push(itm)) return false;
      k += len;
    }
  }
  if (items.empty()) return true;
  bool any_visible = false;
  for (size_t i = 0; i < items.size(); i++) {
    if (!items[i].space && runs[items[i].run].visible) any_visible = true;
  }
  if (!any_visible) return true;
  vec<double> pre;
  if (!pre.resize(items.size() + 1)) return false;
  for (size_t i = 0; i < items.size(); i++) pre[i + 1] = pre[i] + items[i].adv;

  // Paragraphs and lines.
  const int wrap = (e->wrap_style >= 0 && e->wrap_style <= 3) ? e->wrap_style : 0;
  const double max_w = ((double)px - e->margin_l - e->margin_r) * sx;
  vec<range> ranges;
  vec<int> range_break;  // break run ending each line's paragraph, or -1
  uint32_t p0 = 0;
  for (size_t k = 0; k <= breaks.size() && ranges.size() < kMaxLines; k++) {
    const uint32_t p1 = k < breaks.size() ? breaks[k] : (uint32_t)items.size();
    if (e->bidi_auto && !bidi_levels(e, items, p0, p1)) return false;
    const size_t before = ranges.size();
    wrap_paragraph(r, e, runs, items, pre, p0, p1, max_w, wrap, ranges);
    for (size_t j = before; j < ranges.size(); j++)
      range_break.push(k < breaks.size() ? (int)break_runs[k] : -1);
    p0 = p1;
  }
  if (ranges.size() > kMaxLines) ranges.n = kMaxLines;
  if (range_break.size() < ranges.size()) return false;
  vec<line_info> lines;
  double last_asc = 0, last_desc = 0;
  double block_w = 0, block_h = 0;
  for (size_t j = 0; j < ranges.size(); j++) {
    uint32_t a = ranges[j].a, b = ranges[j].b;
    while (a < b && items[a].space) a++;
    while (b > a && items[b - 1].space) b--;
    line_info l = {a, b, pre[b] - pre[a], 0, 0, 0, 0};
    if (e->bidi_auto && !bidi_line(items, a, b)) return false;
    bool metrics = false;
    for (uint32_t i = a; i < b; i++) {
      const run_info& ri = runs[items[i].run];
      if (!ri.visible) continue;
      l.asc = mx(l.asc, ri.asc);
      l.desc = mx(l.desc, ri.desc);
      metrics = true;
    }
    if (!metrics) {
      const int br = range_break[j];
      if (br >= 0 && runs[br].visible) {
        l.asc = runs[br].asc;
        l.desc = runs[br].desc;
      } else {
        l.asc = last_asc;
        l.desc = last_desc;
      }
    }
    last_asc = l.asc;
    last_desc = l.desc;
    l.top = block_h;
    block_h += l.asc + l.desc;
    block_w = mx(block_w, l.width);
    if (!lines.push(l)) return false;
  }
  const int ha = halign_of(e->alignment), va = valign_of(e->alignment);
  for (size_t j = 0; j < lines.size(); j++) lines[j].x = (block_w - lines[j].width) * ha * 0.5;
  c->block_w = block_w;
  c->block_h = block_h;
  // Script coordinates to block coordinates, through the anchor: the block
  // is placed so that its alignment point is at \pos (or the margins'
  // point; collision moves are not known here).
  const double anchor_bx = block_w * ha * 0.5;
  const double anchor_by = va == 2 ? 0 : va == 1 ? block_h / 2 : block_h;
  double anchor_sx, anchor_sy;
  if (e->has_pos) {
    anchor_sx = clampd(e->pos_x, -1e7, 1e7) * sx;
    anchor_sy = clampd(e->pos_y, -1e7, 1e7) * sy;
  } else {
    const double ml = clampd(e->margin_l, -1e6, 1e6) * sx, mr = clampd(e->margin_r, -1e6, 1e6) * sx;
    const double mv = clampd(e->margin_v, -1e6, 1e6) * sy;
    anchor_sx = ha == 0 ? ml : ha == 2 ? box_w - mr : (ml + (box_w - mr)) / 2;
    anchor_sy = va == 0 ? box_h - mv : va == 2 ? mv : box_h / 2.0;
  }
  auto to_block_x = [&](double script_x) { return anchor_bx + clampd(script_x, -1e7, 1e7) * sx - anchor_sx; };
  auto to_block_y = [&](double script_y) { return anchor_by + clampd(script_y, -1e7, 1e7) * sy - anchor_sy; };
  const double org_x = e->has_org ? to_block_x(e->org_x) : anchor_bx;
  const double org_y = e->has_org ? to_block_y(e->org_y) : anchor_by;

  // Box mode follows the first visible run.
  bool box_mode = false;
  for (size_t i = 0; i < items.size(); i++) {
    if (runs[items[i].run].visible) {
      box_mode = runs[items[i].run].border_style == 3;
      break;
    }
  }

  // Paths.
  group_list groups;
  // \kf: each syllable's extent over all its runs and lines (libass sweeps
  // one x across a syllable, wrapped or split by \N or style changes).
  uint32_t syllables = 0;
  for (uint32_t k = 0; k < e->run_count; k++) syllables = mx(syllables, e->runs[k].karaoke_syllable);
  syllables = mn(syllables, e->run_count) + 1;  // at most one new syllable per run
  // kt0: the transformed (screen) ink left edge; libass measures the sweep
  // before \fr/\fa and applies it from the transformed bitmap's left edge.
  vec<double> kx0, kx1, kt0;
  if (!kx0.resize(syllables) || !kx1.resize(syllables) || !kt0.resize(syllables)) return false;
  for (uint32_t k = 0; k < syllables; k++) {
    kt0[k] = 1e300;
    kx0[k] = 1e300;
    kx1[k] = -1e300;
  }
  for (size_t li = 0; li < lines.size(); li++) {
    const line_info& l = lines[li];
    double pen_x = l.x;
    const double baseline = l.top + l.asc;
    int box_run = -1;
    for (uint32_t i = l.a; i < l.b;) {
      const uint32_t run_index = items[i].run;
      uint32_t j = i;
      double seg_ext = 0;
      while (j < l.b && items[j].run == run_index &&
             (j == i || !items[j].split) && items[j].hidden == items[i].hidden) {
        seg_ext += items[j].adv;
        j++;
      }
      const run_info& ri = runs[run_index];
      if (!ri.visible || items[i].hidden) {
        i = j;
        continue;
      }
      if (box_run < 0) box_run = (int)run_index;
      group* g = nullptr;
      if (!groups.g.empty() && same_attrs(*groups.g.back(), ri, box_mode)) {
        g = groups.g.back();
      } else if ((g = new_group(groups)) != nullptr) {
        memcpy(g->colors, ri.colors, sizeof g->colors);
        g->ox = box_mode ? 0 : ri.ox;
        g->oy = box_mode ? 0 : ri.oy;
        g->shx = box_mode ? 0 : ri.shx;
        g->shy = box_mode ? 0 : ri.shy;
        g->bold_px = ri.bold_px;
        g->be = ri.be;
        g->blur_px = ri.blur_px;
        if (ri.kfill >= 0) {
          g->has_split = true;
          g->k_syl = e->runs[run_index].karaoke_syllable < syllables ? e->runs[run_index].karaoke_syllable : 0;
          g->kfill = ri.kfill;
        }
      } else {
        // Attribute budget exhausted: merge into the last text group.
        for (size_t k = groups.g.size(); k-- > 0 && !g;) {
          if (!groups.g[k]->is_box) g = groups.g[k];
        }
      }
      if (!g) {
        pen_x += seg_ext;
        i = j;
        continue;
      }
      const sub_run* run = &e->runs[run_index];
      if (run->kind == SUB_RUN_DRAWING) {
        Gdiplus::GraphicsPath path(Gdiplus::FillModeWinding);
        add_drawing(path, e->paths + run->path_first, run->path_count, pen_x,
                    baseline - ri.asc, ri.dsx, ri.dsy);
        if (ri.transformed)
          warp_path(path, make_warp(run, baseline - ri.asc, pen_x, org_x, org_y, sy));
        g->glyphs.AddPath(&path, FALSE);
        if (g->has_split && ri.kfill >= 0 && run->karaoke_syllable == g->k_syl) {
          kx0[g->k_syl] = mn(kx0[g->k_syl], pen_x);
          kx1[g->k_syl] = mx(kx1[g->k_syl], pen_x + seg_ext);
        }
        pen_x += seg_ext;
        i = j;
        continue;
      }
      Gdiplus::GraphicsPath path(Gdiplus::FillModeWinding);
      // Outlines at a fixed em, scaled by the transform: GDI+ caches glyph
      // outlines per size, so window resizes and size changes stay cheap.
      const Gdiplus::REAL em = (Gdiplus::REAL)kPathEm;
      const double f = ri.em / kPathEm;
      // Simple scripts: glyph by glyph from the GDI outlines of the face
      // GDI measured, at its advances (kerned with "Kerning: yes").
      // Complex scripts and combining marks need GDI+'s shaping of the
      // whole segment.
      bool complex = false;
      for (uint32_t k = i; k < j && !complex; k++) {
        for (uint32_t u = 0; u < items[k].len; u++) {
          const wchar_t ch = run->text[items[k].off + u];
          if ((ch >= 0x0300 && ch < 0x0370) || (ch >= 0x0590 && ch < 0x1100) ||
              (ch >= 0x1780 && ch < 0x18B0) || (ch >= 0x1A00 && ch < 0x1AB0) || ch == 0x200C ||
              ch == 0x200D || (ch >= 0x20D0 && ch < 0x2100) || (ch >= 0xA800 && ch < 0xABFF) ||
              (ch >= 0xFB1D && ch < 0xFE00) || (ch >= 0xFE20 && ch < 0xFE30) || (ch >= 0xFE70 && ch < 0xFF00))
            complex = true;
        }
      }
      if (complex && !ri.separate_rtl) {
        uint32_t first = i;
        while (first < j && items[first].space) first++;
        if (first < j) {
          const uint32_t off = items[first].off;
          const uint32_t end = items[j - 1].off + items[j - 1].len;
          double lead = 0;
          for (uint32_t k = i; k < first; k++) lead += items[k].ext;
          if (!ri.spacing || !spaced_shape(r, ri, path, run->text + off, (int)(end - off),
                                           items[first].level, lead / f))
            path.AddString(run->text + off, (INT)(end - off), ri.font->family, ri.font->style, em,
                           Gdiplus::PointF((Gdiplus::REAL)(lead / f),
                                           (Gdiplus::REAL)((ri.font->ascent_em -
                                                            ri.font->plus_ascent_em) * kPathEm)),
                           r->format);
        }
      } else {
        double u = 0;
        for (uint32_t k = i; k < j; k++) {
          if (!items[k].space) add_glyph(r, ri.font, path, run->text + items[k].off, items[k].len, u / f);
          u += items[k].ext + ri.spacing / ri.hstretch;
        }
      }
      const double shear = ri.font->synth_italic ? kItalicShear : 0;
      Gdiplus::Matrix m((Gdiplus::REAL)(ri.hstretch * f), 0, (Gdiplus::REAL)(-ri.hstretch * shear * f),
                        (Gdiplus::REAL)f,
                        (Gdiplus::REAL)(pen_x + ri.hstretch * shear * ri.asc),
                        (Gdiplus::REAL)(baseline - ri.asc));
      path.Transform(&m);
      if (g->has_split && ri.kfill >= 0 && run->karaoke_syllable == g->k_syl) {
        // libass sweeps \kf from the syllable's ink left edge over its
        // advance (measured against FFmpeg's ass filter: 476..816 px for
        // advances 469..811 and ink 475..807).
        Gdiplus::RectF ink;
        double off = 0;
        if (path.GetBounds(&ink) == Gdiplus::Ok && ink.Width > 0) off = mx(0.0, ink.X - pen_x);
        kx0[g->k_syl] = mn(kx0[g->k_syl], pen_x + off);
        kx1[g->k_syl] = mx(kx1[g->k_syl], pen_x + seg_ext + off);
      }
      // Transformed runs carry their decorations in the glyph path.
      Gdiplus::GraphicsPath* deco = ri.transformed ? &path : &g->deco;
      if (ri.underline) {
        const double t = mx(1.0, ri.font->under_size * ri.em);
        deco->AddRectangle(Gdiplus::RectF((Gdiplus::REAL)pen_x,
            (Gdiplus::REAL)(baseline - ri.font->under_pos * ri.em - t / 2),
            (Gdiplus::REAL)seg_ext, (Gdiplus::REAL)t));
        g->has_deco = !ri.transformed || g->has_deco;
      }
      if (ri.strike) {
        const double t = mx(1.0, ri.font->strike_size * ri.em);
        deco->AddRectangle(Gdiplus::RectF((Gdiplus::REAL)pen_x,
            (Gdiplus::REAL)(baseline - ri.font->strike_pos * ri.em - t / 2),
            (Gdiplus::REAL)seg_ext, (Gdiplus::REAL)t));
        g->has_deco = !ri.transformed || g->has_deco;
      }
      if (ri.transformed) {
        warp_path(path, make_warp(run, baseline - ri.asc, pen_x, org_x, org_y, sy));
        Gdiplus::RectF ink;
        if (g->has_split && ri.kfill >= 0 && run->karaoke_syllable == g->k_syl &&
            path.GetBounds(&ink) == Gdiplus::Ok && ink.Width > 0)
          kt0[g->k_syl] = mn(kt0[g->k_syl], (double)ink.X);
      }
      g->glyphs.AddPath(&path, FALSE);
      pen_x += seg_ext;
      i = j;
    }
    if (box_mode && box_run >= 0) {
      const run_info& ri = runs[box_run];
      group* g = nullptr;
      for (size_t k = 0; k < groups.g.size(); k++) {
        group* candidate = groups.g[k];
        if (candidate->is_box && !memcmp(candidate->colors, ri.colors, sizeof ri.colors) &&
            candidate->shx == ri.shx && candidate->shy == ri.shy) {
          g = candidate;
          break;
        }
      }
      if (!g && (g = new_group(groups)) != nullptr) {
        memcpy(g->colors, ri.colors, sizeof g->colors);
        g->shx = ri.shx;
        g->shy = ri.shy;
        g->is_box = true;
      }
      if (g) {
        g->glyphs.AddRectangle(Gdiplus::RectF((Gdiplus::REAL)(l.x - ri.ox),
            (Gdiplus::REAL)(l.top - ri.oy), (Gdiplus::REAL)(l.width + 2 * ri.ox),
            (Gdiplus::REAL)(l.asc + l.desc + 2 * ri.oy)));
      }
    }
  }
  if (groups.g.empty()) return true;
  for (size_t k = 0; k < groups.g.size(); k++) {
    group& g = *groups.g[k];
    if (!g.has_split) continue;
    const uint32_t r = g.k_syl;
    if (kx1[r] >= kx0[r]) g.split_x = (kt0[r] < 1e299 ? kt0[r] : kx0[r]) + g.kfill * (kx1[r] - kx0[r]);
    else g.has_split = false;  // nothing drawn for the syllable
  }

  // Ink extents in block coordinates.
  double ex0 = 1e300, ey0 = 1e300, ex1 = -1e300, ey1 = -1e300;
  for (size_t k = 0; k < groups.g.size(); k++) {
    group& g = *groups.g[k];
    Gdiplus::RectF b, d;
    g.glyphs.GetBounds(&b);
    if (g.has_deco) {
      g.deco.GetBounds(&d);
      if (!(b.Width > 0 && b.Height > 0)) b = d;
      else if (d.Width > 0 && d.Height > 0) Gdiplus::RectF::Union(b, b, d);
    }
    if (!(b.Width > 0 && b.Height > 0)) continue;
    const double blur_pad = g.be + (g.blur_px > 0 ? 3 * g.blur_px + 2 : 0);
    const double pad_x = g.ox + g.bold_px + 2 + blur_pad, pad_y = g.oy + g.bold_px + 2 + blur_pad;
    g.has_ink = true;
    g.ix0 = b.X - pad_x;
    g.iy0 = b.Y - pad_y;
    g.ix1 = (double)b.X + b.Width + pad_x;
    g.iy1 = (double)b.Y + b.Height + pad_y;
    ex0 = mn(ex0, mn(g.ix0, g.ix0 + g.shx));
    ey0 = mn(ey0, mn(g.iy0, g.iy0 + g.shy));
    ex1 = mx(ex1, mx(g.ix1, g.ix1 + g.shx));
    ey1 = mx(ey1, mx(g.iy1, g.iy1 + g.shy));
  }
  if (!(ex1 > ex0 && ey1 > ey0)) return true;
  int bx0 = (int)clampd(floor(ex0), -1e9, 1e9), by0 = (int)clampd(floor(ey0), -1e9, 1e9);
  int bx1 = (int)clampd(ceil(ex1), -1e9, 1e9), by1 = (int)clampd(ceil(ey1), -1e9, 1e9);
  // Crop oversized rasters on the side away from the alignment anchor.
  const int side_w = mn(kMaxSide, box_w * 2 + 512);
  const int side_h = mn(kMaxSide, box_h * 2 + 512);
  auto crop = [](int& lo, int& hi, int side, int anchor_mode, double block) {
    if (hi - lo <= side) return;
    if (anchor_mode == 0) {
      hi = lo + side;
    } else if (anchor_mode == 2) {
      lo = hi - side;
    } else {
      const int mid = (int)clampd(block / 2, -1e9, 1e9);
      lo = mid - side / 2;
      hi = lo + side;
    }
  };
  const int vmode = va == 0 ? 2 : va == 2 ? 0 : 1;
  crop(bx0, bx1, side_w, ha, block_w);
  crop(by0, by1, side_h, vmode, block_h);
  while ((uint64_t)(bx1 - bx0) * (uint64_t)(by1 - by0) > kMaxPixels) {
    if (by1 - by0 > bx1 - bx0) crop(by0, by1, (by1 - by0) / 2, vmode, block_h);
    else crop(bx0, bx1, (bx1 - bx0) / 2, ha, block_w);
  }
  const int w = bx1 - bx0, h = by1 - by0;
  if (w <= 0 || h <= 0) return true;
  const uint64_t bytes = (uint64_t)w * h * 4;
  if (r->cache_bytes + bytes > kMaxCacheBytes) return false;
  if (!r->scratch.resize((size_t)w * h)) return false;
  uint32_t* bits = nullptr;
  HBITMAP dib = create_dib(w, h, &bits);
  if (!dib) return false;

  // Coverage masks.
  {
    Gdiplus::Bitmap canvas(w, h, w * 4, PixelFormat32bppPARGB,
                           reinterpret_cast<BYTE*>(r->scratch.p));
    Gdiplus::Graphics gfx(&canvas);
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    gfx.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    gfx.TranslateTransform((Gdiplus::REAL)-bx0, (Gdiplus::REAL)-by0);
    uint64_t mask_bytes = 0;
    for (size_t k = 0; k < groups.g.size(); k++) {
      group& g = *groups.g[k];
      if (!g.has_ink) continue;
      const RECT area = {(LONG)floor(clampd(g.ix0 - bx0, 0, w)),
                         (LONG)floor(clampd(g.iy0 - by0, 0, h)),
                         (LONG)ceil(clampd(g.ix1 - bx0, 0, w)),
                         (LONG)ceil(clampd(g.iy1 - by0, 0, h))};
      // Bound the masks kept for one event (many large distinct runs).
      const uint64_t area_bytes = (uint64_t)(area.right - area.left) * (area.bottom - area.top);
      mask_bytes += area_bytes * ((g.ox > 0 || g.oy > 0) ? 2 : 1);
      if (mask_bytes > kMaxMaskBytes) break;
      Gdiplus::GraphicsPath* paths[2] = {&g.glyphs, g.has_deco ? &g.deco : nullptr};
      if (g.is_box) {
        rasterize(gfx, r->scratch.p, w, h, area, paths, 1, 0, 0, 0, &g.outline);
        continue;
      }
      rasterize(gfx, r->scratch.p, w, h, area, paths, 2, 0, 0, g.bold_px, &g.fill);
      if (g.ox > 0 || g.oy > 0)
        rasterize(gfx, r->scratch.p, w, h, area, paths, 2, g.ox, g.oy, g.bold_px, &g.outline);
      // \be and \blur soften the border when there is one, else the fill
      // (libass).
      if (g.be > 0 || g.blur_px > 0) {
        vec<uint16_t> tmp;
        blur_mask(g.outline.w ? g.outline : g.fill, g.blur_px, (int)mn(g.be, 100.0), tmp);
      }
    }
  }
  if (r->scratch.cap > (8u << 20)) r->scratch.release();

  // Shadows, outlines, fills.
  for (size_t k = 0; k < groups.g.size(); k++) {
    const group& g = *groups.g[k];
    if (g.shx == 0 && g.shy == 0) continue;
    // VSFilter: no shadow for an invisible fill without a border.
    if (!g.outline.w && (g.colors[SUB_COLOR_PRIMARY] >> 24) == 0xff) continue;
    const mask& shape = g.outline.w ? g.outline : g.fill;
    composite(bits, w, h, g.colors[SUB_COLOR_BACK], shape, nullptr, (int)lround(g.shx),
              (int)lround(g.shy));
  }
  for (size_t k = 0; k < groups.g.size(); k++) {
    const group& g = *groups.g[k];
    if (!g.outline.w) continue;
    const bool cut = !g.is_box && (g.colors[SUB_COLOR_PRIMARY] >> 24) != 0;
    composite(bits, w, h, g.colors[SUB_COLOR_OUTLINE], g.outline, cut ? &g.fill : nullptr, 0, 0);
  }
  for (size_t k = 0; k < groups.g.size(); k++) {
    const group& g = *groups.g[k];
    if (!g.fill.w) continue;
    if (!g.has_split) {
      composite(bits, w, h, g.colors[SUB_COLOR_PRIMARY], g.fill, nullptr, 0, 0);
      continue;
    }
    // \kf: primary left of the sweep, secondary right of it.
    const int split = (int)lround(clampd(g.split_x - bx0, -1e6, 1e6));
    mask left, right;
    left.x = right.x = g.fill.x;
    left.y = right.y = g.fill.y;
    left.w = right.w = g.fill.w;
    left.h = right.h = g.fill.h;
    if (!left.a.resize(g.fill.a.size()) || !right.a.resize(g.fill.a.size())) continue;
    for (int y = 0; y < g.fill.h; y++) {
      for (int x = 0; x < g.fill.w; x++) {
        const size_t at = (size_t)y * g.fill.w + x;
        const bool is_left = g.fill.x + x < split;
        left.a[at] = is_left ? g.fill.a[at] : 0;
        right.a[at] = is_left ? 0 : g.fill.a[at];
      }
    }
    composite(bits, w, h, g.colors[SUB_COLOR_PRIMARY], left, nullptr, 0, 0);
    composite(bits, w, h, g.colors[SUB_COLOR_SECONDARY], right, nullptr, 0, 0);
  }
  // \clip and \iclip, in script coordinates mapped like \org.
  if (e->clip_mode == SUB_CLIP_RECT) {
    double x1 = to_block_x(mn(e->clip_x1, e->clip_x2)) - bx0, x2 = to_block_x(mx(e->clip_x1, e->clip_x2)) - bx0;
    double y1 = to_block_y(mn(e->clip_y1, e->clip_y2)) - by0, y2 = to_block_y(mx(e->clip_y1, e->clip_y2)) - by0;
    const int cx1 = (int)clampd(lround(x1), 0, w), cx2 = (int)clampd(lround(x2), 0, w);
    const int cy1 = (int)clampd(lround(y1), 0, h), cy2 = (int)clampd(lround(y2), 0, h);
    for (int y = 0; y < h; y++) {
      for (int x = 0; x < w; x++) {
        const bool inside = x >= cx1 && x < cx2 && y >= cy1 && y < cy2;
        if (inside == e->clip_inverse) bits[(size_t)y * w + x] = 0;
      }
    }
  } else if (e->clip_mode == SUB_CLIP_VECTOR && e->paths && e->clip_first <= e->path_count &&
             e->clip_count <= e->path_count - e->clip_first && e->clip_scale > 0) {
    Gdiplus::GraphicsPath clip(Gdiplus::FillModeWinding);
    const double ks = e->clip_scale;
    add_drawing(clip, e->paths + e->clip_first, e->clip_count, to_block_x(0) - bx0,
                to_block_y(0) - by0, ks * sx, ks * sy);
    Gdiplus::Bitmap cov(w, h, PixelFormat32bppPARGB);
    {
      Gdiplus::Graphics cg(&cov);
      cg.Clear(Gdiplus::Color(0, 0, 0, 0));
      cg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
      cg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
      cg.FillPath(&white, &clip);
    }
    Gdiplus::BitmapData bd;
    Gdiplus::Rect all(0, 0, w, h);
    if (cov.LockBits(&all, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &bd) == Gdiplus::Ok) {
      for (int y = 0; y < h; y++) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(bd.Scan0) +
                                                               (ptrdiff_t)y * bd.Stride);
        uint32_t* out = bits + (size_t)y * w;
        for (int x = 0; x < w; x++) {
          uint32_t a = row[x] >> 24;
          if (e->clip_inverse) a = 255 - a;
          if (a == 255) continue;
          const uint32_t d = out[x];
          out[x] = div255((d >> 24) * a) << 24 | div255(((d >> 16) & 0xff) * a) << 16 |
                   div255(((d >> 8) & 0xff) * a) << 8 | div255((d & 0xff) * a);
        }
      }
      cov.UnlockBits(&bd);
    }
  }
  c->dib = dib;
  c->bmp_x = bx0;
  c->bmp_y = by0;
  c->bmp_w = w;
  c->bmp_h = h;
  c->bytes = bytes;
  c->empty = false;
  return true;
}

// ASS \fade alpha (0 opaque .. 255 transparent) at `now` ms.
double interpolate_alpha(double now, double t1, double t2, double t3, double t4, double a1,
                         double a2, double a3) {
  if (now < t1) return a1;
  if (now < t2) {
    const double cf = (now - t1) / (t2 - t1);
    return a1 * (1 - cf) + a2 * cf;
  }
  if (now < t3) return a2;
  if (now < t4) {
    const double cf = (now - t3) / (t4 - t3);
    return a2 * (1 - cf) + a3 * cf;
  }
  return a3;
}

int fade_alpha(const sub_event* e, double now, double duration) {
  double a = 0;
  if (e->fade_mode == SUB_FADE_SIMPLE) {
    const double in = mx(0, e->fade[0]), out = mx(0, e->fade[1]);
    a = interpolate_alpha(now, 0, in, duration - out, duration, 255, 0, 255);
  } else if (e->fade_mode == SUB_FADE_COMPLEX) {
    a = interpolate_alpha(now, e->fade[3], e->fade[4], e->fade[5], e->fade[6],
                          clampd(e->fade[0], 0, 255), clampd(e->fade[1], 0, 255),
                          clampd(e->fade[2], 0, 255));
  }
  return 255 - (int)lround(clampd(a, 0, 255));
}

struct placed {
  cache_entry* c;
  const sub_event* e;
  double x, y;    // block top-left, canvas pixels
  double w, h;    // block size, canvas pixels
  double kx, ky;  // stretch of a raster made for another box size (1 when exact)
  bool positioned;
  int dir;  // -1 up, +1 down
  int alpha;
};

struct active_key {
  int64_t read_order;
  int32_t layer;
  uint32_t index;
};

int compare_active(const void* pa, const void* pb) {
  const active_key* a = static_cast<const active_key*>(pa);
  const active_key* b = static_cast<const active_key*>(pb);
  if (a->layer != b->layer) return a->layer < b->layer ? -1 : 1;
  if (a->read_order != b->read_order) return a->read_order < b->read_order ? -1 : 1;
  return a->index < b->index ? -1 : a->index > b->index ? 1 : 0;
}

// Preserve the first kMaxActive in paint order even for extremely dense
// overlaps. The largest retained key heads a fixed-size max heap. Every
// match counts, including those outside the compositing limit.
uint32_t select_active(const sub_track* track, int64_t t, active_key* out, sub_renderer_stats& stats) {
  const sub_event* ev = track->events;
  const uint32_t next = sub_track_after(track, t);
  for (uint32_t before = next; (before = sub_track_previous_active(track, t, before)) != 0;) {
    const uint32_t i = --before;
    const active_key key{ev[i].read_order, ev[i].layer, i};
    ++stats.active_total;
    uint32_t pos = 0;
    if (stats.active < kMaxActive) {
      pos = stats.active++;
      while (pos && compare_active(&out[(pos - 1) / 2], &key) < 0) {
        out[pos] = out[(pos - 1) / 2];
        pos = (pos - 1) / 2;
      }
    } else {
      if (compare_active(&key, &out[0]) >= 0) continue;
      while (2 * pos + 1 < kMaxActive) {
        uint32_t child = 2 * pos + 1;
        if (child + 1 < kMaxActive && compare_active(&out[child], &out[child + 1]) < 0) ++child;
        if (compare_active(&key, &out[child]) >= 0) break;
        out[pos] = out[child];
        pos = child;
      }
    }
    out[pos] = key;
  }
  if (stats.active > 1) qsort(out, stats.active, sizeof(active_key), compare_active);
  return next;
}

template <typename T>
void swap_vec(vec<T>& a, vec<T>& b) {
  T* p = a.p;
  const size_t n = a.n, cap = a.cap;
  a.p = b.p;
  a.n = b.n;
  a.cap = b.cap;
  b.p = p;
  b.n = n;
  b.cap = cap;
}

event_key make_key(const sub_track* track, uint32_t index, const sub_event* e) {
  event_key k;
  k.track = track;
  k.index = index;
  k.source_offset = e->source_offset;
  k.start_ns = e->start_ns;
  k.end_ns = e->end_ns;
  // A serial confirmation replaces a provisional Matroska text offset
  // with its true ordinal. Layout uses the current ordinal, but the
  // identical glyphs must stay drawable on the confirmation frame.
  k.read_order = e->source_offset && (track->codec == SUB_CODEC_SRT ||
                 track->codec == SUB_CODEC_WEBVTT) ? 0 : e->read_order;
  k.layer = e->layer;
  k.run_count = e->run_count;
  k.bitmap_count = e->bitmap_count;
  k.hash = event_hash(e);
  k.family = k.hash;
  return k;
}

bool bitmap_copyable(const sub_bitmap* b) {
  return b->bgra && b->w > 0 && b->h > 0 && b->w <= 16384 && b->h <= 16384;
}

struct resolved_event {
  sub_event* p;
  ~resolved_event() { sub_event_free(p); }
};

// Copy event e into a new job: exactly what the rasterizer reads (runs up to
// kMaxRuns, text up to kMaxChars, bitmaps up to 64 with their pixels).
// Returns nullptr when out of memory or when the copy would exceed *budget
// (budget nullptr: no limit; the first copy against a full budget may exceed
// it, so a large PGS event still gets rendered ahead of time).
job* make_job(const event_key& ev, const raster_key& rk, const sub_event* e, size_t* budget) {
  const uint32_t run_n = e->runs ? mn(e->run_count, kMaxRuns) : 0;
  const uint32_t bmp_n = e->bitmaps ? mn(e->bitmap_count, 64u) : 0;
  size_t chars = 0;
  for (uint32_t i = 0; i < run_n; i++) {
    const sub_run* run = &e->runs[i];
    if (run->kind != SUB_RUN_TEXT || !run->text || !run->length || chars >= kMaxChars) continue;
    chars += mn<size_t>(run->length, kMaxChars - chars);
  }
  uint64_t pixels = 0;
  for (uint32_t i = 0; i < bmp_n; i++) {
    const sub_bitmap* b = &e->bitmaps[i];
    if (!bitmap_copyable(b)) continue;
    const uint64_t bytes = (uint64_t)b->w * b->h * 4;
    if (pixels + bytes <= kMaxSnapshotPixels) pixels += bytes;
  }
  const uint32_t path_n = e->paths ? mn(e->path_count, 1u << 16) : 0;
  const size_t total = bmp_n * sizeof(sub_bitmap) + run_n * sizeof(sub_run) +
                       path_n * sizeof(sub_path_op) + (size_t)pixels + chars * sizeof(wchar_t);
  if (budget) {
    if (total > *budget && *budget != kLookaheadCopyBytes) return nullptr;
    *budget -= mn(total, *budget);
  }
  auto* j = new job();
  j->ev = ev;
  j->rk = rk;
  j->e = *e;
  j->e.runs = nullptr;
  j->e.run_count = run_n;
  j->e.bitmaps = nullptr;
  j->e.bitmap_count = bmp_n;
  j->e.paths = nullptr;
  j->e.path_count = path_n;
  j->e.source = nullptr;
  if (!total) return j;
  j->block = malloc(total);
  if (!j->block) {
    delete j;
    return nullptr;
  }
  // Pointer-aligned structures first, then pixels (4-byte), then text.
  uint8_t* p = static_cast<uint8_t*>(j->block);
  sub_bitmap* bitmaps = reinterpret_cast<sub_bitmap*>(p);
  p += bmp_n * sizeof(sub_bitmap);
  sub_run* runs = reinterpret_cast<sub_run*>(p);
  p += run_n * sizeof(sub_run);
  if (path_n) {
    j->e.paths = reinterpret_cast<sub_path_op*>(p);
    memcpy(p, e->paths, path_n * sizeof(sub_path_op));
    p += path_n * sizeof(sub_path_op);
  }
  if (bmp_n) j->e.bitmaps = bitmaps;
  if (run_n) j->e.runs = runs;
  uint64_t copied = 0;
  for (uint32_t i = 0; i < bmp_n; i++) {
    const sub_bitmap* b = &e->bitmaps[i];
    bitmaps[i] = *b;
    bitmaps[i].bgra = nullptr;
    if (!bitmap_copyable(b)) continue;
    const uint64_t bytes = (uint64_t)b->w * b->h * 4;
    if (copied + bytes > kMaxSnapshotPixels) continue;
    memcpy(p, b->bgra, (size_t)bytes);
    bitmaps[i].bgra = reinterpret_cast<uint32_t*>(p);
    p += bytes;
    copied += bytes;
  }
  wchar_t* text = reinterpret_cast<wchar_t*>(p);
  chars = 0;
  for (uint32_t i = 0; i < run_n; i++) {
    const sub_run* run = &e->runs[i];
    runs[i] = *run;
    runs[i].text = nullptr;
    if (run->kind != SUB_RUN_TEXT || !run->text || !run->length || chars >= kMaxChars) continue;
    const uint32_t n = (uint32_t)mn<size_t>(run->length, kMaxChars - chars);
    memcpy(text, run->text, n * sizeof(wchar_t));
    runs[i].text = text;
    runs[i].length = n;
    // Keep the budget charged for a high surrogate cut at the snapshot
    // limit, but never send half a scalar to a shaping or measurement API.
    if (text[n - 1] >= 0xD800 && text[n - 1] < 0xDC00) --runs[i].length;
    text += n;
    chars += n;
  }
  return j;
}

// Requires the lock.
cache_entry* find_entry(sub_renderer* r, const event_key& ev, const raster_key& rk) {
  for (size_t i = 0; i < r->cache.size(); i++) {
    cache_entry* c = r->cache[i];
    if (same_raster(c->rk, rk) && same_event(c->ev, ev)) return c;
  }
  return nullptr;
}

// Requires the lock. The nearest raster of the same event made for another
// box size or font set, to stretch until the exact one is ready. The event
// index may differ: an event the indexer inserted earlier in the track
// shifts the later ones.
cache_entry* find_fallback(sub_renderer* r, const event_key& ev, const raster_key& rk) {
  cache_entry* best = nullptr;
  double best_d = 1e300;
  for (size_t i = 0; i < r->cache.size(); i++) {
    cache_entry* c = r->cache[i];
    if (c->failed || c->speculative || c->rk.play_x != rk.play_x || c->rk.play_y != rk.play_y ||
        c->rk.layout_x != rk.layout_x || c->rk.layout_y != rk.layout_y ||
        c->rk.box_w <= 0 || c->rk.box_h <= 0 || !same_event(c->ev, ev, false))
      continue;
    const double d = fabs(log((double)rk.box_w / c->rk.box_w)) +
                     fabs(log((double)rk.box_h / c->rk.box_h)) +
                     (c->rk.font_gen == rk.font_gen ? 0 : 1e-6);
    if (d < best_d || (d == best_d && best && c->serial > best->serial)) {
      best = c;
      best_d = d;
    }
  }
  return best;
}

// Requires the lock.
job* find_job(sub_renderer* r, const event_key& ev, const raster_key& rk) {
  if (r->current && !r->current_cancelled && same_raster(r->current->rk, rk) &&
      same_event(r->current->ev, ev))
    return r->current;
  for (size_t i = 0; i < r->jobs.size(); i++) {
    job* j = r->jobs[i];
    if (same_raster(j->rk, rk) && same_event(j->ev, ev)) return j;
  }
  return nullptr;
}

// Requires the lock.
void fill_stats_locked(sub_renderer* r) {
  r->stats.rendered = (uint32_t)(r->worker_total - r->seen_total);
  r->seen_total = r->worker_total;
  r->stats.queued = (uint32_t)(r->jobs.size() + (r->current ? 1 : 0));
  r->stats.cache_bytes = r->cache_bytes;
  r->stats.cache_entries = (uint32_t)r->cache.size();
  r->stats.worker_total = r->worker_total;
}

// ---------------------------------------------------------------------------
// Worker thread.

void worker_start(worker_ctx* w) {
  Gdiplus::GdiplusStartupInput input;
  if (Gdiplus::GdiplusStartup(&w->token, &input, nullptr) != Gdiplus::Ok) {
    w->token = 0;
    return;
  }
  w->measure_dc = CreateCompatibleDC(nullptr);
  const Gdiplus::StringFormat* typographic = Gdiplus::StringFormat::GenericTypographic();
  w->format = typographic ? typographic->Clone() : new Gdiplus::StringFormat();
  if (!w->measure_dc || !w->format) return;
  w->format->SetFormatFlags(w->format->GetFormatFlags() | Gdiplus::StringFormatFlagsNoWrap |
                            Gdiplus::StringFormatFlagsNoClip |
                            Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
  w->ok = true;
}

void drop_font_entries(worker_ctx* w) {
  for (size_t i = 0; i < w->fonts.size(); i++) delete w->fonts[i];
  w->fonts.n = 0;
}

void worker_clear_fonts(worker_ctx* w) {
  drop_font_entries(w);  // they may refer to the private collection
  delete w->private_fonts;
  w->private_fonts = nullptr;
  for (size_t i = 0; i < w->gdi_fonts.size(); i++) RemoveFontMemResourceEx(w->gdi_fonts[i]);
  w->gdi_fonts.release();
  for (size_t i = 0; i < w->font_data.size(); i++) free(w->font_data[i]);
  w->font_data.release();
}

bool worker_add_font(worker_ctx* w, const pending_font& f) {
  // The only registration path for both Matroska attachments and ASS
  // embedded fonts. Check the actual buffer here, outside the paint lock,
  // before passing it to either Windows font API.
  if (!sub_font_acceptable(f.data, f.size)) {
    if (f.owned) free(f.data);
    return false;
  }
  if (f.owned && !w->font_data.push(f.data)) {
    free(f.data);
    return false;
  }
  DWORD installed = 0;
  HANDLE gdi = AddFontMemResourceEx(f.data, (DWORD)f.size, nullptr, &installed);
  if (gdi && !w->gdi_fonts.push(gdi)) {
    RemoveFontMemResourceEx(gdi);
    gdi = nullptr;
  }
  if (!w->ok) return gdi != nullptr;
  if (!w->private_fonts) w->private_fonts = new Gdiplus::PrivateFontCollection();
  const bool added = w->private_fonts && w->private_fonts->AddMemoryFont(f.data, (INT)f.size) == Gdiplus::Ok;
  return added || gdi != nullptr;
}

void worker_stop(worker_ctx* w) {
  worker_clear_fonts(w);
  delete w->format;
  w->format = nullptr;
  if (w->measure_dc) DeleteDC(w->measure_dc);
  w->measure_dc = nullptr;
  w->scratch.release();
  w->dx.release();
  w->ok = false;
  if (w->token) Gdiplus::GdiplusShutdown(w->token);
  w->token = 0;
}

cache_entry* render_job(worker_ctx* w, const job* j) {
  auto* c = new cache_entry();
  c->ev = j->ev;
  c->rk = j->rk;
  if (!w->ok) return c;  // no GDI+: nothing to draw
  const sub_event* e = &j->e;
  const bool ok = (e->bitmap_count && e->bitmaps)
                      ? render_pgs(w, e, j->rk.box_w, j->rk.box_h, c)
                      : render_text(w, e, j->rk.box_w, j->rk.box_h, j->rk.play_x, j->rk.play_y,
                                    j->rk.layout_x, j->rk.layout_y, c);
  if (!ok) {  // over budget or out of memory: an empty marker, retried later
    delete c;
    c = new cache_entry();
    c->ev = j->ev;
    c->rk = j->rk;
    c->failed = true;
  }
  return c;
}

DWORD WINAPI worker_main(void* param) {
  auto* r = static_cast<sub_renderer*>(param);
  worker_ctx* w = &r->w;
  MS_TRACE(SUB_WORKER, 0, 0, 0, 0);
  worker_start(w);
  MS_TRACE(SUB_WORKER_READY, w->ok, 0, 0, 0);
  vec<cache_entry*> dead_entries;
  vec<job*> dead_jobs;
  auto free_dead = [&] {
    for (size_t i = 0; i < dead_entries.size(); i++) delete dead_entries[i];
    dead_entries.n = 0;
    for (size_t i = 0; i < dead_jobs.size(); i++) delete dead_jobs[i];
    dead_jobs.n = 0;
  };
  EnterCriticalSection(&r->lock);
  while (!r->quit) {
    // 1. Font commands, between rasters.
    if (r->clear_done != r->clear_request || r->pending_fonts.size()) {
      const uint64_t request = r->clear_request;
      const bool clear = r->clear_done != request;
      vec<pending_font> adds;
      swap_vec(adds, r->pending_fonts);
      LeaveCriticalSection(&r->lock);
      MS_TRACE(SUB_FONTS, request, clear, adds.size(), 0);
      if (clear) worker_clear_fonts(w);
      bool changed = clear;
      for (size_t i = 0; i < adds.size(); i++) changed |= worker_add_font(w, adds[i]);
      // Families resolved before may now resolve to the new fonts.
      if (changed) drop_font_entries(w);
      MS_TRACE(SUB_FONTS_END, request, clear, adds.size(), changed);
      EnterCriticalSection(&r->lock);
      if (!changed) continue;  // leave valid rasters in place on rejection
      r->clear_done = request;
      // Queued jobs will be rendered with the new font set; finished rasters
      // stay usable as fallbacks until their re-rendered versions are ready.
      r->font_gen++;
      for (size_t i = 0; i < r->jobs.size(); i++) r->jobs[i]->rk.font_gen = r->font_gen;
      WakeAllConditionVariable(&r->settled);
      HWND notify = r->notify;
      if (notify) {
        LeaveCriticalSection(&r->lock);
        InvalidateRect(notify, nullptr, FALSE);
        EnterCriticalSection(&r->lock);
      }
      continue;
    }
    // 2. Evict rasters and drop jobs the latest draw did not want.
    const uint64_t epoch = r->epoch;
    for (size_t i = 0; i < r->cache.size();) {
      cache_entry* c = r->cache[i];
      const bool stale = c->epoch < epoch || (c->failed && epoch - c->fail_epoch > kRetryEpochs);
      if (stale && dead_entries.push(c)) {
        r->cache_bytes -= c->bytes;
        r->cache[i] = r->cache.back();
        r->cache.n--;
      } else {
        i++;
      }
    }
    for (size_t i = 0; i < r->jobs.size();) {
      job* j = r->jobs[i];
      if (j->epoch < epoch && dead_jobs.push(j)) {
        r->jobs[i] = r->jobs.back();
        r->jobs.n--;
      } else {
        i++;
      }
    }
    while (r->trash_entries.size() && dead_entries.push(r->trash_entries.back())) r->trash_entries.n--;
    while (r->trash_jobs.size() && dead_jobs.push(r->trash_jobs.back())) r->trash_jobs.n--;
    // 3. Pick: active events in layer order, then the lookahead by start
    // time while the cache has room.
    job* best = nullptr;
    size_t best_i = 0;
    const bool room = r->cache_bytes < kMaxCacheBytes / 2;
    for (size_t i = 0; i < r->jobs.size(); i++) {
      job* j = r->jobs[i];
      if (j->prio_class != 0 && !room) continue;
      if (!best || j->prio_class < best->prio_class ||
          (j->prio_class == best->prio_class && j->prio < best->prio)) {
        best = j;
        best_i = i;
      }
    }
    if (!best) {
      if (dead_entries.empty() && dead_jobs.empty()) {
        r->idle = true;
        WakeAllConditionVariable(&r->settled);
        SleepConditionVariableCS(&r->wake, &r->lock, INFINITE);
        continue;
      }
      LeaveCriticalSection(&r->lock);
      free_dead();
      EnterCriticalSection(&r->lock);
      continue;
    }
    r->jobs[best_i] = r->jobs.back();
    r->jobs.n--;
    r->current = best;
    r->current_cancelled = false;
    w->cache_bytes = r->cache_bytes;
    LeaveCriticalSection(&r->lock);
    free_dead();
    MS_TRACE(SUB_RASTER, best->e.start_ns, best->e.end_ns, best->rk.box_w, best->rk.box_h);
    cache_entry* c = render_job(w, best);
    MS_TRACE(SUB_RASTER_END, best->e.start_ns, best->e.end_ns, c->failed, c->bytes);
    EnterCriticalSection(&r->lock);
    HWND notify = nullptr;
    if (r->current_cancelled || r->quit || !r->cache.push(c)) {
      if (!dead_entries.push(c)) delete c;
    } else {
      c->epoch = best->epoch;
      c->speculative = best->prio < 0;
      c->hint = best->hint;
      c->fail_epoch = r->epoch;
      r->cache_bytes += c->bytes;
      r->worker_total++;
      c->serial = r->worker_total;
      if (best->active_epoch == r->epoch) notify = r->notify;
    }
    r->current = nullptr;
    r->current_cancelled = false;
    if (!dead_jobs.push(best)) delete best;
    if (notify) {
      LeaveCriticalSection(&r->lock);
      InvalidateRect(notify, nullptr, FALSE);
      EnterCriticalSection(&r->lock);
    }
  }
  r->idle = true;
  WakeAllConditionVariable(&r->settled);
  LeaveCriticalSection(&r->lock);
  free_dead();
  worker_stop(w);
  return 0;
}

bool queue_font(sub_renderer* r, const void* data, size_t size, bool copy) {
  if (!r || !data || !size || size > (64u << 20)) return false;
  void* p = const_cast<void*>(data);
  if (copy) {
    p = malloc(size);
    if (!p) return false;
    memcpy(p, data, size);
  }
  EnterCriticalSection(&r->lock);
  const bool ok = r->pending_fonts.push(pending_font{p, size, copy});
  if (ok) {
    r->fonts_queued++;
    r->idle = false;
    WakeConditionVariable(&r->wake);
  }
  LeaveCriticalSection(&r->lock);
  if (!ok && copy) free(p);
  return ok;
}

}  // namespace

extern "C" struct sub_renderer* sub_renderer_create(void) {
  auto* r = new sub_renderer();
  InitializeCriticalSection(&r->lock);
  InitializeConditionVariable(&r->wake);
  InitializeConditionVariable(&r->settled);
  r->blit_dc = CreateCompatibleDC(nullptr);
  if (r->blit_dc) r->thread = CreateThread(nullptr, 0, worker_main, r, 0, nullptr);
  if (!r->thread) {
    if (r->blit_dc) DeleteDC(r->blit_dc);
    DeleteCriticalSection(&r->lock);
    delete r;
    return nullptr;
  }
  return r;
}

extern "C" bool sub_renderer_add_font(struct sub_renderer* r, const void* data, size_t size) {
  return queue_font(r, data, size, true);
}

extern "C" bool sub_renderer_add_font_borrowed(struct sub_renderer* r, const void* data,
                                               size_t size) {
  return queue_font(r, data, size, false);
}

static void clear_fonts(struct sub_renderer* r, bool wait) {
  if (!r) return;
  MS_TRACE(SUB_CLEAR_FONTS, wait, 0, 0, 0);
  EnterCriticalSection(&r->lock);
  // Fonts not yet registered are simply dropped.
  for (size_t i = 0; i < r->pending_fonts.size(); i++) {
    if (r->pending_fonts[i].owned) free(r->pending_fonts[i].data);
  }
  r->pending_fonts.n = 0;
  if (r->fonts_queued) {
    r->fonts_queued = 0;
    ++r->clear_request;
    r->idle = false;
    WakeConditionVariable(&r->wake);
  }
  // A prior asynchronous switch can still own the old source's fonts even
  // if the new source did not queue any. Always wait for it at close.
  while (wait && r->clear_done != r->clear_request && !r->quit)
    SleepConditionVariableCS(&r->settled, &r->lock, INFINITE);
  LeaveCriticalSection(&r->lock);
  MS_TRACE(SUB_CLEAR_FONTS_END, wait, 0, 0, 0);
}

extern "C" void sub_renderer_clear_fonts(struct sub_renderer* r) {
  clear_fonts(r, true);
}

extern "C" void sub_renderer_switch_source(struct sub_renderer* r) {
  sub_renderer_reset(r);
  clear_fonts(r, false);
}

extern "C" void sub_renderer_destroy(struct sub_renderer* r) {
  if (!r) return;
  EnterCriticalSection(&r->lock);
  r->quit = true;
  r->notify = nullptr;
  WakeAllConditionVariable(&r->wake);
  LeaveCriticalSection(&r->lock);
  // The worker finishes the raster in progress, then releases its fonts and
  // GDI+.
  MS_TRACE(SUB_WORKER_JOIN, 0, 0, 0, 0);
  WaitForSingleObject(r->thread, INFINITE);
  MS_TRACE(SUB_WORKER_JOIN_END, 0, 0, 0, 0);
  CloseHandle(r->thread);
  restore_blit(r);
  for (size_t i = 0; i < r->cache.size(); i++) delete r->cache[i];
  for (size_t i = 0; i < r->trash_entries.size(); i++) delete r->trash_entries[i];
  for (size_t i = 0; i < r->jobs.size(); i++) delete r->jobs[i];
  for (size_t i = 0; i < r->trash_jobs.size(); i++) delete r->trash_jobs[i];
  for (size_t i = 0; i < r->pending_fonts.size(); i++) {
    if (r->pending_fonts[i].owned) free(r->pending_fonts[i].data);
  }
  if (r->blit_dc) DeleteDC(r->blit_dc);
  DeleteCriticalSection(&r->lock);
  delete r;
}

extern "C" void sub_renderer_reset(struct sub_renderer* r) {
  if (!r) return;
  EnterCriticalSection(&r->lock);
  drop_all_locked(r);
  LeaveCriticalSection(&r->lock);
}

extern "C" void sub_renderer_flush(struct sub_renderer* r) {
  if (!r) return;
  EnterCriticalSection(&r->lock);
  while (!r->idle && !r->quit) SleepConditionVariableCS(&r->settled, &r->lock, INFINITE);
  LeaveCriticalSection(&r->lock);
}

extern "C" void sub_renderer_set_notify(struct sub_renderer* r, HWND window) {
  if (!r) return;
  EnterCriticalSection(&r->lock);
  r->notify = window;
  LeaveCriticalSection(&r->lock);
}

extern "C" void sub_renderer_get_stats(const struct sub_renderer* r,
                                       struct sub_renderer_stats* stats) {
  if (!stats) return;
  if (!r) {
    memset(stats, 0, sizeof *stats);
    return;
  }
  *stats = r->stats;
}

static bool prepare_seek(sub_renderer* r, const sub_track* track, int64_t t, int64_t selected,
                         const sub_event* draft,
                         const raster_key* opening = nullptr) {
  if (!r || !track) return true;
  if (!TryEnterCriticalSection(&r->lock)) {
    MS_TRACE(SUB_PREPARE_BUSY, t, draft != nullptr, 0, 0);
    return false;
  }
  const int64_t previous = r->last_time;
  if (opening) {
    // A real paint, if already serviced, wins over the startup hint.
    if (r->last_track) {
      LeaveCriticalSection(&r->lock);
      return true;
    }
    r->last_track = track;
    r->last_time = t;
    r->last_raster = *opening;
    r->last_raster.font_gen = r->font_gen;
    MS_TRACE(SUB_OPENING, t, opening->box_w, opening->box_h, track->event_count);
  } else if (!draft && track == r->last_track) {
    // The decoder can select A, then receive a request for B before A's
    // paint. Keep A until painted and let its repaint carry B's hint.
    r->last_time = selected;
  }
  const raster_key& rk = r->last_raster;
  // Supersede only speculative work outside the selected picture.
  // Never authorize a fallback from a hint. Only an exact draw can
  // promote it, even if a series of seeks never allows a paint.
  bool cleanup = false;
  for (size_t i = 0; i < r->cache.size(); i++) {
    cache_entry* c = r->cache[i];
    if (c->speculative && c->hint.superseded(previous, r->last_time)) {
      c->epoch = 0;
      cleanup = true;
    }
  }
  if (r->current && r->current->prio < 0 && r->current->hint.superseded(previous, r->last_time))
    r->current->epoch = 0;
  for (size_t i = 0; i < r->jobs.size();) {
    job* j = r->jobs[i];
    if (j->prio < 0 && j->hint.superseded(previous, r->last_time)) {
      r->jobs[i] = r->jobs.back();
      r->jobs.n--;
      delete j;
    } else i++;
  }
  r->seek_count = 0;
  if (track == r->last_track && (opening || draft || t != r->last_time) && rk.font_gen == r->font_gen) {
    size_t budget = 64u << 10;
    uint32_t before = draft ? UINT32_MAX : sub_track_after(track, t);
    for (uint32_t n = 0; n < (draft ? 1u : kSeekEvents) && budget; n++) {
      const sub_event* e = draft;
      if (!draft) {
        before = sub_track_previous_active(track, t, before);
        if (!before) break;
        e = &track->events[--before];
      }
      // Reuse the draw path's animation resolver only for small scripts.
      // Never speculate on an unconfirmed open-ended bitmap. make_job
      // charges every rectangle, path op and run against the same hard cap.
      if (e->run_count > 32 || e->path_count > 256 || e->bitmap_count > 64 ||
          (e->bitmap_count && !track->complete && e->end_ns == INT64_MAX) ||
          (e->animated && (draft || e->source_len > 512 || track->style_count > 64))) continue;
      resolved_event resolved{e->animated ? sub_event_at(track, e, t) : nullptr};
      if (e->animated && !resolved.p) continue;
      const sub_event* state = resolved.p ? resolved.p : e;
      event_key key = make_key(track, before, state);
      if (resolved.p) {
        key.family = make_key(track, before, e).hash;
        key.source_offset = e->source_offset;
      }
      if (cache_entry* c = find_entry(r, key, rk)) {
        c->epoch = r->epoch;
        if (c->speculative) c->hint.requested = t;
        r->seek[r->seek_count++] = key;
        continue;
      }
      job* j = find_job(r, key, rk);
      if (!j) {
        j = make_job(key, rk, state, &budget);
        if (!j) continue;
        if (!r->jobs.push(j)) {
          delete j;
          continue;
        }
        j->prio = -1;  // After visible text, before ordinary lookahead.
      }
      j->epoch = r->epoch;
      if (j->prio < 0) j->hint.requested = t;
      r->seek[r->seek_count++] = key;
    }
  }
  if (cleanup || r->seek_count) {
    r->idle = false;
    WakeConditionVariable(&r->wake);
  }
  MS_TRACE(SUB_PREPARE, t, draft != nullptr, r->seek_count, r->jobs.size());
  LeaveCriticalSection(&r->lock);
  return true;
}

extern "C" void sub_renderer_prepare_opening(struct sub_renderer* r, const sub_track* track,
                                               int64_t t, int width, int height) {
  if (!r || !track || width <= 0 || height <= 0 || width > 32768 || height > 32768) return;
  int px, py;
  play_res(track, &px, &py);
  const raster_key opening = {width, height, px, py, 0, track->layout_res_x, track->layout_res_y};
  prepare_seek(r, track, t, t, nullptr, &opening);
}

extern "C" bool sub_renderer_prepare_seek(struct sub_renderer* r, const sub_track* track,
                                           int64_t t, int64_t selected) {
  return !track || !track->events || prepare_seek(r, track, t, selected, nullptr);
}

extern "C" void sub_renderer_prepare_draft(struct sub_renderer* r, const sub_track* track,
                                            const sub_event* draft) {
  if (draft && draft->source_offset) prepare_seek(r, track, draft->start_ns, 0, draft);
}

extern "C" int sub_renderer_draw(struct sub_renderer* r, HDC canvas, RECT box,
                                 const struct sub_track* track, int64_t t) {
  return sub_renderer_draw_video(r, canvas, box, track, t, 0, 0, 0);
}

extern "C" int sub_renderer_draw_video(struct sub_renderer* r, HDC canvas, RECT box,
                                       const struct sub_track* track, int64_t t,
                                       uint32_t storage_w, uint32_t storage_h, int reverse) {
  if (!r) return 0;
  MS_TRACE(SUB_DRAW, t, track ? track->track_number : 0, track ? track->event_count : 0, reverse);
  r->stats = sub_renderer_stats{};
  const int64_t box_w64 = (int64_t)box.right - box.left, box_h64 = (int64_t)box.bottom - box.top;
  if (!track || !track->events || !track->event_count) {
    EnterCriticalSection(&r->lock);
    if (r->cache.size() || r->jobs.size() || r->current) drop_all_locked(r);
    fill_stats_locked(r);
    LeaveCriticalSection(&r->lock);
    MS_TRACE(SUB_DRAW_END, t, 0, 0, 0);
    return 0;
  }
  if (box_w64 <= 0 || box_h64 <= 0 || box_w64 > 32768 || box_h64 > 32768) return 0;
  const int box_w = (int)box_w64, box_h = (int)box_h64;
  int px, py;
  play_res(track, &px, &py);

  active_key active[kMaxActive];
  const uint32_t next = select_active(track, t, active, r->stats);
  const sub_event* events = track->events;
  const uint32_t event_count = track->event_count;

  // Keep the effective layout in the raster key. A change of storage
  // aspect at a fixed output size must also invalidate fallback rasters.
  int lx = track->layout_res_x, ly = track->layout_res_y;
  if (track->codec == SUB_CODEC_ASS && (lx <= 0 || ly <= 0) && storage_w && storage_h &&
      storage_w <= INT_MAX && storage_h <= INT_MAX) {
    lx = (int)storage_w;
    ly = (int)storage_h;
  }
  EnterCriticalSection(&r->lock);
  const uint64_t epoch = ++r->epoch;
  MS_TRACE(SUB_DRAW_LAYOUT, t, epoch, r->stats.active, r->stats.active_total);
  const raster_key rk = {box_w, box_h, px, py, r->font_gen, lx, ly};
  // A status repaint of the old picture must not evict the seek hint.
  // The actual landing always goes through normal selection below.
  if (r->last_track != track || r->last_time != t || !same_raster(r->last_raster, rk))
    r->seek_count = 0;
  r->last_track = track;
  r->last_time = t;
  r->last_raster = rk;
  for (uint32_t i = 0; i < r->seek_count; i++) {
    if (cache_entry* c = find_entry(r, r->seek[i], rk)) c->epoch = epoch;
    else if (job* j = find_job(r, r->seek[i], rk)) j->epoch = epoch;
  }
  bool work = false;
  vec<placed> list;
  for (uint32_t ai = 0; ai < r->stats.active; ai++) {
    const uint32_t index = active[ai].index;
    const sub_event* e = &events[index];
    // \t and karaoke: the event's state at t (parsed again, cheap); its
    // rasters share the event's family, so the last one shows until the
    // worker has the new state.
    resolved_event resolved{e->animated ? sub_event_at(track, e, t) : nullptr};
    const sub_event* state = resolved.p ? resolved.p : e;
    event_key key = make_key(track, index, state);
    if (resolved.p) {
      key.family = make_key(track, index, e).hash;
      key.source_offset = e->source_offset;
    }
    cache_entry* c = find_entry(r, key, rk);
    double kx = 1, ky = 1;
    if (c) {
      c->epoch = epoch;
      c->speculative = false;
      r->stats.active_serial = mx(r->stats.active_serial, c->serial);
    } else {
      // Not ready: queue (or re-prioritize) its job, draw a stretched raster
      // of another box size meanwhile if there is one.
      job* j = find_job(r, key, rk);
      if (!j) {
        j = make_job(key, rk, state, nullptr);
        if (j && !r->jobs.push(j)) {
          delete j;
          j = nullptr;
        }
        if (j) {
          work = true;
          r->stats.copied++;
        }
      }
      if (j) {
        j->epoch = epoch;
        j->active_epoch = epoch;
        j->prio_class = 0;
        j->prio = (int64_t)ai;
      }
      r->stats.pending++;
      c = find_fallback(r, key, rk);
      if (!c) continue;
      c->epoch = epoch;
      kx = (double)box_w / c->rk.box_w;
      ky = (double)box_h / c->rk.box_h;
      r->stats.fallback++;
    }
    if (c->empty) continue;

    placed p = {c, e, 0, 0, c->block_w * kx, c->block_h * ky, kx, ky, false, -1, 255};
    const double now = (double)((uint64_t)t - (uint64_t)e->start_ns) / 1e6;
    const double duration =
        e->end_ns == INT64_MAX ? 1e300 : ((double)e->end_ns - (double)e->start_ns) / 1e6;
    if (c->pgs.size()) {
      p.x = box.left;
      p.y = box.top;
      p.positioned = true;
      list.push(p);
      continue;
    }
    p.alpha = fade_alpha(e, now, duration);
    const double sx = (double)box_w / px, sy = (double)box_h / py;
    const int ha = halign_of(e->alignment), va = valign_of(e->alignment);
    const double bw = p.w, bh = p.h;
    if (e->has_pos || e->has_move) {
      double x = clampd(e->pos_x, -1e7, 1e7), y = clampd(e->pos_y, -1e7, 1e7);
      if (e->has_move) {
        double t1 = e->move_t1_ms, t2 = e->move_t2_ms;
        if (t1 <= 0 && t2 <= 0) {
          t1 = 0;
          t2 = duration;
        }
        const double k = now <= t1 ? 0 : now >= t2 ? 1 : (now - t1) / (t2 - t1);
        x += k * (clampd(e->move_x2, -1e7, 1e7) - x);
        y += k * (clampd(e->move_y2, -1e7, 1e7) - y);
      }
      x = box.left + x * sx;
      y = box.top + y * sy;
      p.x = x - bw * ha * 0.5;
      p.y = va == 2 ? y : va == 1 ? y - bh / 2 : y - bh;
      p.positioned = true;
    } else {
      const double ml = clampd(e->margin_l, -1e6, 1e6) * sx;
      const double mr = clampd(e->margin_r, -1e6, 1e6) * sx;
      const double mv = clampd(e->margin_v, -1e6, 1e6) * sy;
      if (ha == 0) p.x = box.left + ml;
      else if (ha == 2) p.x = box.right - mr - bw;
      else p.x = box.left + (ml + (box_w - mr)) / 2 - bw / 2;
      if (va == 0) p.y = box.bottom - mv - bh;
      else if (va == 2) p.y = box.top + mv;
      else p.y = box.top + (box_h - bh) / 2;
      p.dir = va == 2 ? 1 : -1;
    }
    list.push(p);
  }

  // A reverse traversal enters [start,end) just below end. Only starts
  // are sorted, so an old end cannot terminate the search. Bound the
  // number inspected as well as the bytes copied. Active selection above
  // stays exact even if a very long overlapping cue misses this hint.
  size_t budget = kLookaheadCopyBytes;
  const int64_t horizon = t > INT64_MAX - kLookaheadNs ? INT64_MAX : t + kLookaheadNs;
  const int64_t lower = t < INT64_MIN + kLookaheadNs ? INT64_MIN : t - kLookaheadNs;
  const uint32_t available = reverse ? next : event_count - next;
  uint32_t ahead = 0;
  for (uint32_t n = 0; n < available && n < kMaxLookahead; n++) {
    const uint32_t i = reverse ? next - 1 - n : next + n;
    const sub_event* e = &events[i];
    if (reverse) {
      if (e->end_ns > t || e->end_ns < lower) continue;
    } else if (e->start_ns > horizon) break;
    if (!(e->end_ns > e->start_ns)) continue;  // never active
    ahead++;
    const event_key key = make_key(track, i, e);
    cache_entry* c = find_entry(r, key, rk);
    if (c) {
      c->epoch = epoch;
      continue;
    }
    job* j = find_job(r, key, rk);
    if (!j) {
      j = make_job(key, rk, e, &budget);
      if (j && !r->jobs.push(j)) {
        delete j;
        j = nullptr;
      }
      if (!j) continue;
      work = true;
      r->stats.copied++;
    }
    j->epoch = epoch;
    if (j->active_epoch != epoch) {
      j->prio_class = 1;
      j->prio = reverse ? t - e->end_ns : e->start_ns - t;
    }
  }
  r->stats.lookahead = ahead;
  // Anything for the worker to evict, drop or retry?
  for (size_t i = 0; i < r->cache.size() && !work; i++) {
    const cache_entry* c = r->cache[i];
    work = c->epoch != epoch || (c->failed && epoch - c->fail_epoch > kRetryEpochs);
  }
  for (size_t i = 0; i < r->jobs.size() && !work; i++) work = r->jobs[i]->epoch != epoch;
  // A queued job the idle worker skipped (lookahead while the cache was
  // full) may have become active or have room now.
  if (!work && r->idle) {
    const bool room = r->cache_bytes < kMaxCacheBytes / 2;
    for (size_t i = 0; i < r->jobs.size() && !work; i++) work = room || r->jobs[i]->prio_class == 0;
  }
  if (work) {
    r->idle = false;
    WakeConditionVariable(&r->wake);
  }

  // Collisions: unpositioned events of one layer never overlap; each one
  // moves away from the earlier ones (up for bottom and middle alignment,
  // down for top), in layer then read_order order.
  for (size_t i = 0; i < list.size(); i++) {
    placed& p = list[i];
    if (p.positioned) continue;
    for (size_t guard = 0; guard <= i; guard++) {
      bool moved = false;
      for (size_t j = 0; j < i; j++) {
        const placed& q = list[j];
        if (q.positioned || q.e->layer != p.e->layer) continue;
        const double pw = p.w, ph = p.h;
        const double qw = q.w, qh = q.h;
        if (p.x < q.x + qw && q.x < p.x + pw && p.y < q.y + qh && q.y < p.y + ph) {
          p.y = p.dir < 0 ? q.y - ph : q.y + qh;
          moved = true;
        }
      }
      if (!moved) break;
    }
  }

  // Composite, clipped to the video box.
  int drawn = 0;
  for (size_t i = 0; canvas && i < list.size(); i++) {
    const placed& p = list[i];
    if (p.alpha <= 0) continue;
    const BLENDFUNCTION blend = {AC_SRC_OVER, 0, (BYTE)mn(p.alpha, 255), AC_SRC_ALPHA};
    const bool exact = p.kx == 1 && p.ky == 1;
    // (dx, dy): destination of the raster's top-left; integers when exact.
    auto blit = [&](HBITMAP dib, double dx, double dy, int w, int h) -> bool {
      int64_t X0, Y0, X1, Y1;
      if (exact) {
        X0 = (int64_t)dx;
        Y0 = (int64_t)dy;
        X1 = X0 + w;
        Y1 = Y0 + h;
      } else {
        X0 = (int64_t)floor(clampd(dx, -1e9, 1e9) + 0.5);
        Y0 = (int64_t)floor(clampd(dy, -1e9, 1e9) + 0.5);
        X1 = (int64_t)floor(clampd(dx + w * p.kx, -1e9, 1e9) + 0.5);
        Y1 = (int64_t)floor(clampd(dy + h * p.ky, -1e9, 1e9) + 0.5);
      }
      if (X1 <= X0 || Y1 <= Y0) return false;
      const int64_t x0 = mx<int64_t>(X0, box.left), y0 = mx<int64_t>(Y0, box.top);
      const int64_t x1 = mn<int64_t>(X1, box.right), y1 = mn<int64_t>(Y1, box.bottom);
      if (x1 <= x0 || y1 <= y0) return false;
      int sx0, sy0, sx1, sy1;
      if (exact) {
        sx0 = (int)(x0 - X0);
        sy0 = (int)(y0 - Y0);
        sx1 = (int)(x1 - X0);
        sy1 = (int)(y1 - Y0);
      } else {
        const double fx = (double)w / (double)(X1 - X0), fy = (double)h / (double)(Y1 - Y0);
        sx0 = (int)clampd(floor((double)(x0 - X0) * fx), 0, w);
        sy0 = (int)clampd(floor((double)(y0 - Y0) * fy), 0, h);
        sx1 = (int)clampd(ceil((double)(x1 - X0) * fx), 0, w);
        sy1 = (int)clampd(ceil((double)(y1 - Y0) * fy), 0, h);
        if (sx1 <= sx0 || sy1 <= sy0) return false;
      }
      HGDIOBJ old = SelectObject(r->blit_dc, dib);
      if (!r->blit_original) r->blit_original = old;
      GdiAlphaBlend(canvas, (int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0), r->blit_dc, sx0,
                    sy0, sx1 - sx0, sy1 - sy0, blend);
      return true;
    };
    bool any = false;
    if (p.c->pgs.size()) {
      for (size_t k = 0; k < p.c->pgs.size(); k++) {
        const pgs_piece& piece = p.c->pgs[k];
        any |= blit(piece.dib, (double)box.left + piece.x * p.kx, (double)box.top + piece.y * p.ky,
                    piece.w, piece.h);
      }
    } else if (p.c->dib) {
      const double fx = clampd(floor(p.x + 0.5), -1e9, 1e9), fy = clampd(floor(p.y + 0.5), -1e9, 1e9);
      any = blit(p.c->dib, fx + p.c->bmp_x * p.kx, fy + p.c->bmp_y * p.ky, p.c->bmp_w, p.c->bmp_h);
    }
    drawn += any;
  }
  restore_blit(r);
  fill_stats_locked(r);
  LeaveCriticalSection(&r->lock);
  r->stats.drawn = (uint32_t)drawn;
  MS_TRACE(SUB_DRAW_END, t, drawn, r->stats.pending, r->stats.fallback);
  return drawn;
}
