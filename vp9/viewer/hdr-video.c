// HDR metadata glue: copies between the C structures and the Wuffs hdr
// package, which parses every payload (hdr/metadata.wuffs).
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#include "wuffs-hdr.c"

#include "hdr-video.h"

#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Each occupied cache slot owns a reference. A frame takes its own under
// the cache lock before a concurrent miss can evict the converter. Its
// workers only read the instance and finish before the frame releases it.
#define HDR_CONVERTERS 8
struct hdr_converter {
  volatile LONG references;
  wuffs_hdr__converter instance;
};
static struct {
  uint32_t key;
  struct hdr_converter* converter;
} converters[HDR_CONVERTERS];
static size_t next_converter;
static SRWLOCK converters_lock = SRWLOCK_INIT;

static void release_converter(struct hdr_converter* c) {
  if (c && !InterlockedDecrement(&c->references)) free(c);
}

static struct hdr_converter* converter_for(uint32_t depth, uint32_t full, uint32_t matrix,
                                            uint32_t transfer, uint32_t primaries, uint32_t peak) {
  // The peak only matters as its EETF table: 1000, 2000, 4000 or else.
  uint32_t table = peak == 0 ? 3 : peak <= 1000 ? 0 : peak <= 2000 ? 1 : peak <= 4000 ? 2 : 3;
  uint32_t key = 1u | depth << 1 | full << 5 | matrix << 6 | transfer << 11 | primaries << 17 |
                 table << 23;
  struct hdr_converter* found = NULL;
  AcquireSRWLockExclusive(&converters_lock);
  size_t i = 0;
  for (; i < HDR_CONVERTERS && converters[i].key; ++i) {
    if (converters[i].key == key) {
      found = converters[i].converter;
      break;
    }
  }
  if (!found) {
    static const uint32_t peaks[4] = {1000, 2000, 4000, 0};
    struct hdr_converter* c = calloc(1, sizeof(*c));
    if (c && !wuffs_hdr__converter__initialize(&c->instance, sizeof(c->instance), WUFFS_VERSION,
                                               WUFFS_INITIALIZE__ALREADY_ZEROED).repr &&
        !wuffs_hdr__converter__configure(&c->instance, depth, full, matrix, transfer, primaries,
                                         peaks[table]).repr) {
      c->references = 1;
      i = next_converter;
      next_converter = (i + 1) % HDR_CONVERTERS;
      release_converter(converters[i].converter);
      converters[i].key = key;
      converters[i].converter = c;
      found = c;
    } else {
      free(c);
    }
  }
  if (found) InterlockedIncrement(&found->references);
  ReleaseSRWLockExclusive(&converters_lock);
  return found;
}

bool hdr_frame_begin(struct hdr_frame* h, const struct vp9_play_frame* f, uint32_t* out) {
  bool hdr = f->transfer == 16 || f->transfer == 18;
  if (!hdr_frame_converts(f)) return false;
  uint32_t matrix;
  switch (f->color_space) {
    case 1: case 3: matrix = 5; break;  // BT.601 (VP9 3: SMPTE 170M)
    case 2: matrix = 1; break;  // BT.709
    case 4: matrix = 7; break;  // SMPTE 240M
    case 8: matrix = 4; break;  // FCC
    case 9: matrix = 8; break;  // YCgCo
    case 10: matrix = 12; break;  // Chromaticity-derived non-constant luminance
    default: matrix = 9; break;  // BT.2020 non-constant luminance
  }
  // PQ and HLG are BT.2100 signals: unspecified primaries are BT.2020.
  uint32_t primaries = f->primaries == 9 || (hdr && f->primaries == 2) ? 9 : 1;
  uint32_t peak = f->hdr.has_luminance ? (uint32_t)(((uint64_t)f->hdr.max_luminance + 9999) / 10000) : 0;
  h->converter = converter_for(f->depth, f->color_range != 0, matrix, hdr ? f->transfer : 1,
                               primaries, peak);
  h->hdr10 = false;
  h->f = f;
  h->out = out;
  return h->converter != NULL;
}

void hdr_frame_end(struct hdr_frame* h) {
  release_converter(h->converter);
  h->converter = NULL;
}

bool hdr_frame_rows(const struct hdr_frame* h, uint32_t first, uint32_t end) {
  const struct vp9_play_frame* f = h->f;
  wuffs_hdr__converter* c = &h->converter->instance;
  size_t bps = f->depth == 8 ? 1 : 2;
  unsigned sx = f->layout != 2, sy = f->layout == 0;
  size_t cw = (f->width + sx) >> sx, ch = (f->height + sy) >> sy;
  size_t luma = (size_t)f->width * f->height;
  for (uint32_t y = first; y < end && y < f->height; ++y) {
    const uint8_t* row = f->i420 + (size_t)y * f->width * bps;
    const uint8_t* cb = f->i420 + (luma + (size_t)(y >> sy) * cw) * bps;
    const uint8_t* cr = cb + cw * ch * bps;
    wuffs_base__status st = wuffs_hdr__converter__convert_row(
        c, wuffs_base__make_slice_u8((uint8_t*)(h->out + (size_t)y * f->width), f->width * 4u),
        wuffs_base__make_slice_u8((uint8_t*)row, f->width * bps),
        wuffs_base__make_slice_u8((uint8_t*)cb, cw * bps),
        wuffs_base__make_slice_u8((uint8_t*)cr, cw * bps), f->width, sx, h->hdr10);
    if (st.repr) return false;
  }
  return true;
}

static void export_metadata(const wuffs_hdr__metadata* m, struct vp9_hdr_metadata* out) {
  if (wuffs_hdr__metadata__has_mastering(m)) {
    out->has_primaries = true;
    out->has_luminance = true;
    for (uint32_t i = 0; i < 3; ++i) {
      out->primary_x[i] = (uint16_t)wuffs_hdr__metadata__primary_x(m, i);
      out->primary_y[i] = (uint16_t)wuffs_hdr__metadata__primary_y(m, i);
    }
    out->white_x = (uint16_t)wuffs_hdr__metadata__white_x(m);
    out->white_y = (uint16_t)wuffs_hdr__metadata__white_y(m);
    out->max_luminance = wuffs_hdr__metadata__max_luminance(m);
    out->min_luminance = wuffs_hdr__metadata__min_luminance(m);
  }
  if (wuffs_hdr__metadata__has_light(m)) {
    out->has_light = true;
    out->max_cll = (uint16_t)wuffs_hdr__metadata__max_cll(m);
    out->max_fall = (uint16_t)wuffs_hdr__metadata__max_fall(m);
  }
}

static bool init(wuffs_hdr__metadata* m) {
  return !wuffs_hdr__metadata__initialize(m, sizeof *m, WUFFS_VERSION,
                                          WUFFS_INITIALIZE__DEFAULT_OPTIONS).repr;
}

static wuffs_base__slice_u8 bytes(const uint8_t* p, size_t n) {
  return wuffs_base__make_slice_u8((uint8_t*)p, n);
}

void hdr_latch_sei(struct hdr_latch* latch, const uint8_t* rbsp, size_t size) {
  wuffs_hdr__metadata m;
  if (!latch || !rbsp || !init(&m)) return;
  wuffs_hdr__metadata__sei_messages(&m, bytes(rbsp, size));
  export_metadata(&m, &latch->metadata);
  if (wuffs_hdr__metadata__has_transfer(&m)) {
    latch->has_transfer = true;
    latch->transfer = wuffs_hdr__metadata__transfer(&m);
  }
}

void hdr_latch_av1(struct hdr_latch* latch, const uint8_t* mdcv24, const uint8_t* cll4) {
  wuffs_hdr__metadata m;
  if (!latch || !init(&m)) return;
  if (mdcv24) wuffs_hdr__metadata__av1_mastering(&m, bytes(mdcv24, 24));
  if (cll4) wuffs_hdr__metadata__light_level(&m, bytes(cll4, 4));
  export_metadata(&m, &latch->metadata);
}

static void light_matroska(const struct hdr_container* c, struct vp9_hdr_metadata* out);

// A Matroska mastering element's value, or -1 (FFmpeg's default) when absent.
static double float_value(const struct hdr_container* c, int i) {
  if (c->mastering_width[i] == 4) {
    uint32_t bits = (uint32_t)c->mastering_bits[i];
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
  }
  if (c->mastering_width[i] == 8) {
    double d;
    memcpy(&d, &c->mastering_bits[i], sizeof d);
    return d;
  }
  return -1;
}

void hdr_container_metadata(const struct hdr_container* c, struct vp9_hdr_metadata* out) {
  memset(out, 0, sizeof *out);
  wuffs_hdr__metadata m;
  if (!c || !init(&m)) return;
  // MP4: mp4_index keeps only the first mastering box and the first light
  // level box of a sample entry, so at most one of each pair is present.
  if (c->has_mdcv) {
    wuffs_hdr__metadata__mastering_sei(&m, bytes(c->mdcv, sizeof c->mdcv));
  } else if (c->has_smdm) {
    wuffs_hdr__metadata__smdm(&m, bytes(c->smdm, sizeof c->smdm));
  }
  if (c->has_clli) {
    wuffs_hdr__metadata__light_level(&m, bytes(c->clli, sizeof c->clli));
  } else if (c->has_coll) {
    wuffs_hdr__metadata__coll(&m, bytes(c->coll, sizeof c->coll));
  }
  export_metadata(&m, out);
  // Matroska: each part on its own, with FFmpeg's validity tests on the
  // float values; canonical chromaticities must also fit 16 bits.
  if (out->has_primaries || out->has_luminance) {
    light_matroska(c, out);
    return;
  }
  bool primaries = true;
  uint32_t xy[8];
  for (int i = 0; i < 8; ++i) {
    xy[i] = c->mastering_width[i]
        ? wuffs_hdr__metadata__float_scaled(&m, c->mastering_bits[i], c->mastering_width[i], 50000) : 0;
    primaries = primaries && float_value(c, i) > 0 && xy[i] <= 65535;
  }
  if (primaries) {
    out->has_primaries = true;
    for (int i = 0; i < 3; ++i) {
      out->primary_x[i] = (uint16_t)xy[2 * i];
      out->primary_y[i] = (uint16_t)xy[2 * i + 1];
    }
    out->white_x = (uint16_t)xy[6];
    out->white_y = (uint16_t)xy[7];
  }
  double max = float_value(c, 8), min = float_value(c, 9);
  if (max > min && min >= 0) {
    uint32_t lmax = wuffs_hdr__metadata__float_scaled(&m, c->mastering_bits[8], c->mastering_width[8], 10000);
    uint32_t lmin = wuffs_hdr__metadata__float_scaled(&m, c->mastering_bits[9], c->mastering_width[9], 10000);
    if (lmax != 0xFFFFFFFF && lmin != 0xFFFFFFFF) {
      out->has_luminance = true;
      out->max_luminance = lmax;
      out->min_luminance = lmin;
    }
  }
  light_matroska(c, out);
}

static void light_matroska(const struct hdr_container* c, struct vp9_hdr_metadata* out) {
  if (!out->has_light && ((c->has_max_cll && c->max_cll) || (c->has_max_fall && c->max_fall))) {
    out->has_light = true;
    out->max_cll = (uint16_t)(c->max_cll > 65535 ? 65535 : c->max_cll);
    out->max_fall = (uint16_t)(c->max_fall > 65535 ? 65535 : c->max_fall);
  }
}

void hdr_latch_merge(struct hdr_latch* latch, const struct hdr_latch* unit) {
  const struct vp9_hdr_metadata* u = &unit->metadata;
  struct vp9_hdr_metadata* l = &latch->metadata;
  if (u->has_primaries || u->has_luminance) {
    l->has_primaries = u->has_primaries;
    l->has_luminance = u->has_luminance;
    memcpy(l->primary_x, u->primary_x, sizeof l->primary_x);
    memcpy(l->primary_y, u->primary_y, sizeof l->primary_y);
    l->white_x = u->white_x;
    l->white_y = u->white_y;
    l->max_luminance = u->max_luminance;
    l->min_luminance = u->min_luminance;
  }
  if (u->has_light) {
    l->has_light = true;
    l->max_cll = u->max_cll;
    l->max_fall = u->max_fall;
  }
  if (unit->has_transfer) {
    latch->has_transfer = true;
    latch->transfer = unit->transfer;
  }
}

struct hdr_snapshot* hdr_snapshot_store(struct hdr_snapshots* ring, uint64_t key,
                                        const struct hdr_latch* latch) {
  struct hdr_snapshot* s = &ring->slot[ring->next++ % HDR_SNAPSHOTS];
  memset(s, 0, sizeof *s);
  s->valid = true;
  s->key = key;
  s->latch = *latch;
  return s;
}

const struct hdr_snapshot* hdr_snapshot_find(const struct hdr_snapshots* ring, uint64_t key) {
  for (size_t i = 1; i <= HDR_SNAPSHOTS; ++i) {
    const struct hdr_snapshot* s = &ring->slot[(ring->next - i) % HDR_SNAPSHOTS];
    if (s->valid && s->key == key) return s;
  }
  return NULL;
}

void hdr_effective_metadata(const struct vp9_hdr_metadata* bitstream,
                            const struct vp9_hdr_metadata* container, struct vp9_hdr_metadata* out) {
  struct vp9_hdr_metadata r = *container;
  if (bitstream->has_primaries || bitstream->has_luminance) {
    r.has_primaries = bitstream->has_primaries;
    r.has_luminance = bitstream->has_luminance;
    memcpy(r.primary_x, bitstream->primary_x, sizeof r.primary_x);
    memcpy(r.primary_y, bitstream->primary_y, sizeof r.primary_y);
    r.white_x = bitstream->white_x;
    r.white_y = bitstream->white_y;
    r.max_luminance = bitstream->max_luminance;
    r.min_luminance = bitstream->min_luminance;
  }
  if (bitstream->has_light) {
    r.has_light = true;
    r.max_cll = bitstream->max_cll;
    r.max_fall = bitstream->max_fall;
  }
  *out = r;
}

// H.273 code points with a defined meaning for each kind (primaries,
// transfer, matrix); anything else (0 for primaries and transfer, 3, and
// the reserved ranges) means unspecified, as FFmpeg's frames report it.
