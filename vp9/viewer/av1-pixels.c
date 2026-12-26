/* The queue owns packed native samples, including the final chroma on odd
   dimensions. Only the UI thread needs a BGRA bitmap. No YUV picture is
   modified by sampling, scaling, saving a PNG or changing the viewport. */
#include "vp9window.h"
#include <stdlib.h>
#include <string.h>
#include "color-matrix.h"
#include "hdr-video.h"
#if defined(_WIN64) && defined(_M_X64) && defined(__clang__)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "av1_arch.h"
#define AV1_PIXELS_POOL 1
#endif

static bool valid(const struct vp9_play_frame* f) {
  if (!f || !f->i420 || !f->width || !f->height ||
      f->stride != f->width || f->storage_height != f->height ||
      (uint64_t)f->width * f->height > AV1_PLAY_PIXEL_LIMIT ||
      f->width > 8192 || f->height > 8192 || f->layout > 2 || f->color_range > 1 ||
      (f->color_space == 7 && (f->layout != 2 || !f->color_range)) ||
      f->depth < 8 || f->depth > 14) return false;
  size_t luma = (size_t)f->width * f->height;
  unsigned sx = f->layout != 2, sy = f->layout == 0;
  size_t chroma = (size_t)((f->width + sx) >> sx) * ((f->height + sy) >> sy);
  return f->bytes == (luma + 2 * chroma) * (f->depth == 8 ? 1 : 2);
}

static bool allocate_bitmap(struct bitmap* bitmap, size_t count) {
  if (count > bitmap->capacity) {
    uint32_t* p = realloc(bitmap->pixels, count * sizeof(*p));
    if (!p) return false;
    bitmap->pixels = p;
    bitmap->capacity = count;
  }
  return true;
}

unsigned av1_queue_limit(size_t frame_bytes, unsigned ahead) {
  if (ahead) return ahead;
  size_t n = frame_bytes ? (192u * 1024u * 1024u) / frame_bytes : 0;
  return n > 6 ? 6 : n < 2 ? 2 : (unsigned)n;
}

static void stored_frame(struct bitmap* bitmap, const struct vp9_play_frame* f) {
  bitmap->av1 = *f;
  bitmap->av1.i420 = (const uint8_t*)bitmap->pixels;
  bitmap->width = f->width;
  bitmap->height = f->height;
  bitmap->render_width = f->render_width ? f->render_width : f->width;
  bitmap->render_height = f->render_height ? f->render_height : f->height;
  bitmap->timestamp_ns = f->timestamp_ns;
  bitmap->view_width = bitmap->view_height = 0;
}

bool av1_store(struct bitmap* bitmap, const struct vp9_play_frame* f) {
  if (!valid(f) || !allocate_bitmap(bitmap, (f->bytes + 3) / 4)) return false;
  memcpy(bitmap->pixels, f->i420, f->bytes);
  stored_frame(bitmap, f);
  return true;
}

static unsigned clipped(int x, unsigned depth, unsigned max_full) {
  if (x <= 0) return 0;
  // Studio levels scale by 2^(depth - 8). For full range the white point is
  // 2^depth - 1, so preserve the Q8 matrix precision until after division.
  // AV1 supplies 8, 10 or 12 bits and H.264 8 to 14. At 14 bits every
  // product stays within 32 bits and chroma minus its center within 16.
  if (max_full) {
    x = (int)(((int64_t)x * 255 + (max_full >> 1)) / max_full);
    depth = 8;
  }
  x = (x + (1 << (depth - 1))) >> depth;
  return x > 255 ? 255u : (unsigned)x;
}

static uint32_t rgb(struct matrix m, int y, int r, int g, int b, unsigned depth, unsigned max_full) {
  int luma = m.y * (y - (m.y_offset << (depth - 8)));
  return 0xff000000u | (clipped(luma + r, depth, max_full) << 16) |
      (clipped(luma + g, depth, max_full) << 8) | clipped(luma + b, depth, max_full);
}

struct source {
  const uint8_t* bytes;
  size_t y, uv;
  uint32_t w, h, cw;
  struct matrix m;
  unsigned depth, max_full, sx, sy;
  bool identity;
};

static unsigned sample(const struct source* s, size_t i) {
  if (s->depth == 8) return s->bytes[i];
  uint16_t value;
  memcpy(&value, s->bytes + 2 * i, sizeof(value));  // Windows x64 is little-endian.
  return value;
}

static uint32_t one_pixel(const struct source* s, unsigned x, unsigned y) {
  size_t c = s->y + (size_t)(y >> s->sy) * s->cw + (x >> s->sx);
  unsigned yy = sample(s, (size_t)y * s->w + x);
  unsigned cb = sample(s, c), cr = sample(s, c + s->uv);
  if (s->identity) {
    unsigned peak = (1u << s->depth) - 1;
    return 0xff000000u | (((cr * 255 + peak / 2) / peak) << 16) |
        (((yy * 255 + peak / 2) / peak) << 8) | ((cb * 255 + peak / 2) / peak);
  }
  int center = 1 << (s->depth - 1);
  int u = (int)cb - center, v = (int)cr - center;
  return rgb(s->m, yy, v * s->m.red, u * s->m.green_cb + v * s->m.green_cr,
             u * s->m.blue, s->depth, s->max_full);
}

static void convert_full(uint32_t* out, const struct source* s, unsigned start_x) {
  if (!s->sy) {
    for (unsigned y = 0; y < s->h; ++y)
      for (unsigned x = start_x; x < s->w; ++x)
        out[(size_t)y * s->w + x] = one_pixel(s, x, y);
    return;
  }
  int center = 1 << (s->depth - 1);
  for (uint32_t y = 0; y < s->h; y += 2) {
    for (uint32_t x = start_x; x < s->w; x += 2) {
      size_t c = s->y + (size_t)(y / 2) * s->cw + x / 2;
      int u = (int)sample(s, c) - center;
      int v = (int)sample(s, c + s->uv) - center;
      int r = v * s->m.red, g = u * s->m.green_cb + v * s->m.green_cr, b = u * s->m.blue;
      size_t i = (size_t)y * s->w + x;
      out[i] = rgb(s->m, sample(s, i), r, g, b, s->depth, s->max_full);
      if (x + 1 < s->w)
        out[i+1] = rgb(s->m, sample(s, i+1), r, g, b, s->depth, s->max_full);
      if (y + 1 < s->h) {
        i += s->w;
        out[i] = rgb(s->m, sample(s, i), r, g, b, s->depth, s->max_full);
        if (x + 1 < s->w)
          out[i+1] = rgb(s->m, sample(s, i+1), r, g, b, s->depth, s->max_full);
      }
    }
  }
}

#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
#include <tmmintrin.h>
// For each group, eight U/V pairs cover two rows of sixteen Y samples.
// Keep even and odd luma in separate 32-bit lanes. The largest chroma
// term is 548*2048, the largest luma term is 298*4095 and green has two
// smaller terms. Only narrow after shifting, then saturate to a byte.
#define AVX2 __attribute__((target("avx2")))
static AVX2 __m256i chroma8(const uint8_t* p, bool high, __m256i center) {
  __m256i cells = high ? _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)p))
                      : _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)p));
  return _mm256_sub_epi32(cells, center);
}

static AVX2 __m256i pair16(__m256i even, __m256i odd, __m256i delta, __m128i shift) {
  return _mm256_packs_epi32(_mm256_sra_epi32(_mm256_add_epi32(even, delta), shift),
                            _mm256_sra_epi32(_mm256_add_epi32(odd, delta), shift));
}

static AVX2 void full_avx2(uint32_t* out, const struct source* s, unsigned end_x, bool high) {
  const size_t scale = high ? 2 : 1;
  const __m256i center = _mm256_set1_epi32(1 << (s->depth - 1));
  const __m256i y_scale = _mm256_set1_epi32(s->m.y);
  const int base = (128 - s->m.y_offset * s->m.y) * (1 << (s->depth - 8));
  const __m256i bias = _mm256_set1_epi32(base);
  const __m128i shift = _mm_cvtsi32_si128(s->depth);
  const __m256i shuffle = _mm256_setr_epi8(0,8,4,12,1,9,5,13,2,10,6,14,3,11,7,15,
                                           0,8,4,12,1,9,5,13,2,10,6,14,3,11,7,15);
  for (uint32_t y = 0; y < s->h; y += 2) {
    for (uint32_t x = 0; x < end_x; x += 16) {
      size_t c = s->y + (size_t)(y / 2) * s->cw + x / 2;
      __m256i u = chroma8(s->bytes + c * scale, high, center);
      __m256i v = chroma8(s->bytes + (c + s->uv) * scale, high, center);
      __m256i b = _mm256_add_epi32(bias, _mm256_mullo_epi32(u, _mm256_set1_epi32(s->m.blue)));
      __m256i r = _mm256_add_epi32(bias, _mm256_mullo_epi32(v, _mm256_set1_epi32(s->m.red)));
      __m256i g = _mm256_add_epi32(bias, _mm256_add_epi32(
          _mm256_mullo_epi32(u, _mm256_set1_epi32(s->m.green_cb)),
          _mm256_mullo_epi32(v, _mm256_set1_epi32(s->m.green_cr))));
      for (uint32_t row = y; row < y + 2 && row < s->h; ++row) {
        size_t i = (size_t)row * s->w + x;
        const uint8_t* p = s->bytes + i * scale;
        __m256i luma = high ? _mm256_loadu_si256((const __m256i*)p)
                           : _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)p));
        __m256i even = _mm256_mullo_epi32(_mm256_and_si256(luma, _mm256_set1_epi32(65535)), y_scale);
        __m256i odd = _mm256_mullo_epi32(_mm256_srli_epi32(luma, 16), y_scale);
        __m256i bg = _mm256_packus_epi16(pair16(even, odd, b, shift), pair16(even, odd, g, shift));
        __m256i ra = _mm256_packus_epi16(pair16(even, odd, r, shift), _mm256_set1_epi16(255));
        bg = _mm256_shuffle_epi8(bg, shuffle);
        ra = _mm256_shuffle_epi8(ra, shuffle);
        __m256i lo = _mm256_unpacklo_epi16(bg, ra);
        __m256i hi = _mm256_unpackhi_epi16(bg, ra);
        _mm256_storeu_si256((__m256i*)(out + i), _mm256_permute2x128_si256(lo, hi, 0x20));
        _mm256_storeu_si256((__m256i*)(out + i + 8), _mm256_permute2x128_si256(lo, hi, 0x31));
      }
    }
  }
}

// Exact factor-four downscaling. Output (x,y) samples source columns 4x+1
// and 4x+2 and rows 4y+1 and 4y+2, all at equal weight. Each row therefore
// uses sixteen adjacent chroma samples for eight output pixels. Narrow and
// clip each tap before adding, just as a complete BGRA conversion would.
typedef struct { __m256i b, g, r; } tap_row;

static AVX2 __m256i coefficients(int a, int b) {
  return _mm256_set1_epi32((int)((uint16_t)a | ((uint32_t)(uint16_t)b << 16)));
}

static AVX2 __m256i dots(__m256i a, __m256i b, __m256i weight, __m256i bias, bool high) {
  __m256i pair = high ? _mm256_unpackhi_epi16(a, b) : _mm256_unpacklo_epi16(a, b);
  return _mm256_add_epi32(_mm256_madd_epi16(pair, weight), bias);
}

static AVX2 __m256i clip_taps(__m256i low, __m256i high) {
  __m256i cells = _mm256_packs_epi32(_mm256_srai_epi32(low, 8), _mm256_srai_epi32(high, 8));
  return _mm256_min_epi16(_mm256_max_epi16(cells, _mm256_setzero_si256()), _mm256_set1_epi16(255));
}

// A row of sixteen 8-bit YUV values, already matched to their chroma.
// Signed 16-bit cells hold each sample and coefficient. Accumulate in
// 32-bit lanes and narrow only after Q8 rounding and clipping.
static AVX2 tap_row colors16(const struct source* s, __m256i luma, __m256i u, __m256i v) {
  __m256i b = coefficients(s->m.y, s->m.blue);
  __m256i r = coefficients(s->m.y, s->m.red);
  __m256i g = coefficients(s->m.green_cb, s->m.green_cr);
  __m256i offset = _mm256_set1_epi32(128 - s->m.y * s->m.y_offset);
  __m256i gy = coefficients(s->m.y, 0);
  __m256i g0 = dots(luma, luma, gy, offset, false);
  __m256i g1 = dots(luma, luma, gy, offset, true);
  return (tap_row){
      clip_taps(dots(luma, u, b, offset, false), dots(luma, u, b, offset, true)),
      clip_taps(dots(u, v, g, g0, false), dots(u, v, g, g1, true)),
      clip_taps(dots(luma, v, r, offset, false), dots(luma, v, r, offset, true))};
}

static AVX2 tap_row taps16(const struct source* s, uint32_t x, uint32_t y) {
  size_t c = s->y + (size_t)(y / 2) * s->cw + x / 2;
  __m256i center = _mm256_set1_epi16(128);
  __m256i u = _mm256_sub_epi16(_mm256_cvtepu8_epi16(
      _mm_loadu_si128((const __m128i*)(s->bytes + c))), center);
  __m256i v = _mm256_sub_epi16(_mm256_cvtepu8_epi16(
      _mm_loadu_si128((const __m128i*)(s->bytes + c + s->uv))), center);
  __m256i source = _mm256_loadu_si256((const __m256i*)(s->bytes + (size_t)y * s->w + x));
  __m256i shuffle = _mm256_setr_epi8(1,-1,2,-1,5,-1,6,-1,9,-1,10,-1,13,-1,14,-1,
                                    1,-1,2,-1,5,-1,6,-1,9,-1,10,-1,13,-1,14,-1);
  __m256i luma = _mm256_shuffle_epi8(source, shuffle);
  return colors16(s, luma, u, v);
}

// At full size 4:4:4 uses one Cb and Cr per pixel. 4:2:2 repeats each
// pair horizontally. Both use the same dot products as the quarter view.
static AVX2 __m256i chroma16(const uint8_t* p, bool repeat) {
  __m128i x = repeat ? _mm_loadl_epi64((const __m128i*)p)
                     : _mm_loadu_si128((const __m128i*)p);
  return _mm256_cvtepu8_epi16(repeat ? _mm_unpacklo_epi8(x, x) : x);
}

static AVX2 void full_color8(uint32_t* out, const struct source* s, unsigned end_x) {
  const __m256i center = _mm256_set1_epi16(128);
  for (uint32_t y = 0; y < s->h; ++y) {
    for (uint32_t x = 0; x < end_x; x += 16) {
      size_t i = (size_t)y * s->w + x;
      size_t c = s->y + (size_t)y * s->cw + (x >> s->sx);
      __m256i u = chroma16(s->bytes + c, s->sx != 0);
      __m256i v = chroma16(s->bytes + c + s->uv, s->sx != 0);
      __m256i luma = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(s->bytes + i)));
      tap_row color = s->identity ? (tap_row){u, luma, v} :
          colors16(s, luma, _mm256_sub_epi16(u, center), _mm256_sub_epi16(v, center));
      __m256i br = _mm256_packus_epi16(color.b, color.r);
      __m256i ga = _mm256_packus_epi16(color.g, _mm256_set1_epi16(255));
      __m256i bg = _mm256_unpacklo_epi8(br, ga);
      __m256i ra = _mm256_unpackhi_epi8(br, ga);
      __m256i lo = _mm256_unpacklo_epi16(bg, ra);
      __m256i hi = _mm256_unpackhi_epi16(bg, ra);
      _mm256_storeu_si256((__m256i*)(out + i), _mm256_permute2x128_si256(lo, hi, 0x20));
      _mm256_storeu_si256((__m256i*)(out + i + 8), _mm256_permute2x128_si256(lo, hi, 0x31));
    }
  }
}

static AVX2 __m256i average4(__m256i a, __m256i b) {
  __m256i total = _mm256_madd_epi16(_mm256_add_epi16(a, b), _mm256_set1_epi16(1));
  return _mm256_srli_epi32(_mm256_add_epi32(total, _mm256_set1_epi32(2)), 2);
}

// Six source samples per destination pixel. The two central horizontal
// taps are at 6i+2 and 6i+3, both in chroma cell 3i+1. Eight output
// pixels consume 48 bytes of Y and 24 of each chroma plane, with no
// loads outside that interval, even on the last row.
static AVX2 __m128i sixth_luma(const uint8_t* p) {
  __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p),
      _mm_setr_epi8(2,3,8,9,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1));
  __m128i b = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(p + 8)),
      _mm_setr_epi8(-1,-1,-1,-1,6,7,12,13,-1,-1,-1,-1,-1,-1,-1,-1));
  return _mm_or_si128(a, b);
}

static AVX2 __m256i sixth_chroma(const uint8_t* p) {
  __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p),
      _mm_setr_epi8(1,1,4,4,7,7,10,10,-1,-1,-1,-1,-1,-1,-1,-1));
  __m128i b = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(p + 8)),
      _mm_setr_epi8(5,5,8,8,11,11,14,14,-1,-1,-1,-1,-1,-1,-1,-1));
  return _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_unpacklo_epi64(a, b)), _mm256_set1_epi16(128));
}

static AVX2 __m256i sixth_row(const uint8_t* p) {
  return _mm256_cvtepu8_epi16(_mm_unpacklo_epi64(sixth_luma(p), sixth_luma(p + 24)));
}

static AVX2 void integer_rows(uint32_t* out, const struct source* s, unsigned tw, unsigned first,
                             unsigned end, bool sixth) {
  for (uint32_t j = first; j < end; ++j) {
    for (uint32_t i = 0; i < tw; i += 8) {
      tap_row a, b;
      if (sixth) {
        size_t c = s->y + (size_t)(3 * j + 1) * s->cw + 3 * i;
        const uint8_t* p = s->bytes + (size_t)(6 * j + 2) * s->w + 6 * i;
        __m256i u = sixth_chroma(s->bytes + c), v = sixth_chroma(s->bytes + c + s->uv);
        a = colors16(s, sixth_row(p), u, v);
        b = colors16(s, sixth_row(p + s->w), u, v);
      } else {
        a = taps16(s, i * 4, j * 4 + 1);
        b = taps16(s, i * 4, j * 4 + 2);
      }
      __m256i blue = average4(a.b, b.b);
      __m256i green = _mm256_slli_epi32(average4(a.g, b.g), 8);
      __m256i red = _mm256_slli_epi32(average4(a.r, b.r), 16);
      __m256i bgra = _mm256_or_si256(_mm256_or_si256(blue, green),
          _mm256_or_si256(red, _mm256_set1_epi32((int)0xff000000u)));
      _mm256_storeu_si256((__m256i*)(out + (size_t)j * tw + i), bgra);
    }
  }
}
#endif

static uint64_t tap(const struct source* s, uint32_t x, uint32_t y) {
  uint32_t p = one_pixel(s, x, y);
  return (p & 255) | ((uint64_t)(p & 0xff00) << 8) |
         ((uint64_t)(p & 0xff0000) << 16) | ((uint64_t)(p & 0xff000000) << 24);
}

static unsigned q8(unsigned i, unsigned extent, unsigned dest) {
  int64_t q = ((2LL * i + 1) * extent * 128 + dest / 2) / dest - 128;
  if (q < 0) return 0;
  unsigned last = (extent - 1) << 8;
  return (uint64_t)q > last ? last : (unsigned)q;
}

static uint64_t horizontal(const struct source* s, unsigned xq, unsigned y) {
  unsigned x = xq >> 8, w = xq & 255;
  uint64_t left = tap(s, x, y);
  return w ? left * (256 - w) + tap(s, x + 1, y) * w : left * 256;
}

#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
// For irregular downscales gather eight pairs of adjacent Y taps per
// source row. An even X reuses one chroma sample, an odd X needs two.
// The width check leaves at least four destination columns on the right:
// with a source step of two or more this leaves >=4 bytes in *each*
// chroma row for the final 32-bit load. The edge uses the scalar walk.
static AVX2 __m256i sparse_chroma(const uint8_t* src, __m256i x, __m256i shift) {
  __m256i pair = _mm256_i32gather_epi32((const int*)src, x, 1);
  __m256i right = _mm256_srlv_epi32(pair, shift);
  __m256i mask = _mm256_set1_epi32(255);
  __m256i taps = _mm256_or_si256(_mm256_and_si256(pair, mask),
      _mm256_slli_epi32(_mm256_and_si256(right, mask), 16));
  return _mm256_sub_epi16(taps, _mm256_set1_epi16(128));
}

static AVX2 tap_row sparse_taps(const struct source* s, unsigned y, __m256i x) {
  const uint8_t* chroma = s->bytes + s->y + (size_t)(y / 2) * s->cw;
  __m256i index = _mm256_srli_epi32(x, 1);
  __m256i shift = _mm256_slli_epi32(_mm256_and_si256(x, _mm256_set1_epi32(1)), 3);
  __m256i u = sparse_chroma(chroma, index, shift);
  __m256i v = sparse_chroma(chroma + s->uv, index, shift);
  __m256i luma = _mm256_i32gather_epi32((const int*)(s->bytes + (size_t)y * s->w), x, 1);
  luma = _mm256_shuffle_epi8(luma, _mm256_setr_epi8(
      0,-1,1,-1,4,-1,5,-1,8,-1,9,-1,12,-1,13,-1,0,-1,1,-1,4,-1,5,-1,8,-1,9,-1,12,-1,13,-1));
  return colors16(s, luma, u, v);
}

static AVX2 __m256i sparse_blend(__m256i a, __m256i b, __m256i wx, __m256i wy) {
  a = _mm256_madd_epi16(a, wx);
  b = _mm256_madd_epi16(b, wx);
  __m256i vertical = _mm256_mullo_epi32(_mm256_sub_epi32(b, a), wy);
  __m256i total = _mm256_add_epi32(_mm256_slli_epi32(a, 8), vertical);
  return _mm256_srli_epi32(_mm256_add_epi32(total, _mm256_set1_epi32(32768)), 16);
}

static AVX2 unsigned sparse_span(uint32_t* out, const struct source* s, const unsigned* grid,
                                 unsigned tw, unsigned y, unsigned fraction) {
  __m256i wy = _mm256_set1_epi32((int)fraction);
  unsigned i = 0;
  for (; i + 12 <= tw; i += 8) {
    __m256i xq = _mm256_loadu_si256((const __m256i*)(grid + i));
    __m256i x = _mm256_srli_epi32(xq, 8);
    __m256i w = _mm256_and_si256(xq, _mm256_set1_epi32(255));
    __m256i wx = _mm256_or_si256(_mm256_sub_epi32(_mm256_set1_epi32(256), w),
                                _mm256_slli_epi32(w, 16));
    tap_row a = sparse_taps(s, y, x), b = fraction ? sparse_taps(s, y + 1, x) : a;
    __m256i blue = sparse_blend(a.b, b.b, wx, wy);
    __m256i green = _mm256_slli_epi32(sparse_blend(a.g, b.g, wx, wy), 8);
    __m256i red = _mm256_slli_epi32(sparse_blend(a.r, b.r, wx, wy), 16);
    __m256i bgra = _mm256_or_si256(_mm256_or_si256(blue, green),
        _mm256_or_si256(red, _mm256_set1_epi32((int)0xff000000u)));
    _mm256_storeu_si256((__m256i*)(out + i), bgra);
  }
  return i;
}
#endif

// Match the renderer's integer Q8 horizontal and Q16 vertical weights,
// including clamped edges, conversion *before* interpolation and one rounding.
// Each 16-bit lane reaches at most 65280 horizontally, each vertical pair
// stays below 2^24 after rounding. Skipping zero-weight taps is exact.
static void sparse_rows(uint32_t* out, const struct source* s, unsigned tw, unsigned th,
                        unsigned first, unsigned end, unsigned visible_width) {
  const uint64_t pair = UINT64_C(0x0000ffff0000ffff);
  const uint64_t bias = UINT64_C(0x0000800000008000);
  out += (size_t)first * tw;
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
  unsigned grid[4096];
  bool fast = s->depth == 8 && s->sy && tw >= 12 && tw <= 4096 && tw <= visible_width / 2 &&
              IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE);
  if (fast) {
    for (unsigned i = 0; i < tw; ++i) grid[i] = q8(i, visible_width, tw);
  }
#endif
  for (unsigned j = first; j < end; ++j) {
    unsigned yq = q8(j, s->h, th);
    unsigned y = yq >> 8, w = yq & 255;
    unsigned i = 0;
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
    if (fast) {
      i = sparse_span(out, s, grid, tw, y, w);
      out += i;
    }
#endif
    for (; i < tw; ++i) {
      unsigned xq = q8(i, visible_width, tw);
      uint64_t a = horizontal(s, xq, y);
      uint64_t b = w ? horizontal(s, xq, y + 1) : a;
      uint64_t br = ((a & pair) * (256 - w) + (b & pair) * w + bias) >> 16;
      uint64_t ga = (((a >> 16) & pair) * (256 - w) + ((b >> 16) & pair) * w + bias) >> 16;
      *out++ = (uint32_t)((br & 0xff) | ((ga & 0xff) << 8) |
                          ((br >> 16) & 0xff0000) | ((ga >> 8) & 0xff000000));
    }
  }
}

static void convert_sparse(uint32_t* out, const struct source* s, unsigned tw, unsigned th) {
  sparse_rows(out, s, tw, th, 0, th, s->w);
}

// A VP9 preview can read only the source taps it needs, even from the
// padded 8-bit decoder surface. Use the actual strides for plane addresses,
// but clamp sampling to the visible width. Never allocate a full BGRA frame.
bool vp9_preview_i420(struct bitmap* out, const struct vp9_play_frame* f, int tw, int th) {
  if (!out || !f || !f->i420 || f->depth || f->layout ||
      !vp9_play_valid_dimensions(f->width, f->height) ||
      ((f->width | f->height | f->stride | f->storage_height) & 1) ||
      f->stride < f->width || f->storage_height < f->height ||
      f->stride > VP9_PLAY_DIMENSION_LIMIT || f->storage_height > VP9_PLAY_DIMENSION_LIMIT ||
      tw <= 0 || th <= 0 || !vp9_play_valid_dimensions((uint32_t)tw, (uint32_t)th) ||
      !allocate_bitmap(out, (size_t)tw * th)) return false;
  size_t luma = (size_t)f->stride * f->storage_height;
  struct source s = {.bytes = f->i420, .w = f->stride, .h = f->height, .cw = f->stride / 2,
                     .y = luma, .uv = luma / 4, .sx = 1, .sy = 1, .depth = 8,
                     .m = color_matrix(f->color_space, f->color_range != 0)};
  sparse_rows(out->pixels, &s, tw, th, 0, th, f->width);
  out->width = (unsigned)tw;
  out->height = (unsigned)th;
  return true;
}

#include "av1-half.inc"

// The full-size display conversion runs in bands of rows on the system thread
// pool, as vp9_bitmap_convert does. Each band is a source whose planes start
// at an even row, so every pixel is computed exactly as in one pass.
#ifdef AV1_PIXELS_POOL
struct full_job {
  uint32_t* out;
  uint8_t* copy;
  bool stream_copy;
  struct source s;
  unsigned avx2_end;  // Columns [0, avx2_end) use the AVX2 path.
  bool half;  // One output pixel per 2x2 source square.
  unsigned sparse_w, sparse_h;  // Nonzero: sparse rows of a tw x th box instead.
  unsigned sparse_step;         // Exact AVX2 decimation by 4 or 6. Otherwise use Q8.
  const struct hdr_frame* hdr;  // Nonnull: HDR rows instead.
  volatile LONG hdr_failed;
  uint32_t rows, band_rows, bands;
  volatile LONG next_band;
};

static void full_band(const struct full_job* job, uint32_t first, uint32_t end) {
  struct source s = job->s;
  size_t scale = s.depth == 8 ? 1 : 2;
  size_t luma_skip = (size_t)first * s.w;
  s.bytes += luma_skip * scale;
  s.y = s.y - luma_skip + (size_t)(first >> s.sy) * s.cw;
  s.h = end - first;
  if (job->half) {
    // All starts are even and both extents are exact multiples of two.
    // The local Y and UV addresses already point to corresponding rows.
    half_rows(job->out + luma_skip / 4, &s, job->avx2_end);
    return;
  }
  uint32_t* out = job->out + luma_skip;
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
  if (job->avx2_end) {
    if (s.sy) full_avx2(out, &s, job->avx2_end, s.depth > 8);
    else full_color8(out, &s, job->avx2_end);
  }
#endif
  if (job->avx2_end != s.w) convert_full(out, &s, job->avx2_end);
}

#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
// At 8K a native backup is nearly 50 MB. The playing view reads the
// decoder surface, and the backup may never be read unless resized or
// exported. Stream only complete cache lines within this worker's band.
static AVX2 void stream_band(uint8_t* dst, const uint8_t* src, size_t n) {
  size_t i = ((size_t)0 - (uintptr_t)dst) & 63;
  if (n < i + 128) {
    memcpy(dst, src, n);
    return;
  }
  if (i) memcpy(dst, src, i);
  for (; n - i >= 128; i += 128) {
    for (size_t j = 0; j < 128; j += 32) {
      _mm256_stream_si256((__m256i*)(dst + i + j), _mm256_loadu_si256((const __m256i*)(src + i + j)));
    }
  }
  // Every worker must order its own streaming writes before publishing
  // completion, including the producer that participates in the pool.
  _mm_sfence();
  if (i != n) memcpy(dst + i, src + i, n - i);
}
#endif

static void copy_band(const struct full_job* job, size_t offset, size_t n) {
  uint8_t* dst = job->copy + offset;
  const uint8_t* src = job->s.bytes + offset;
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
  if (job->stream_copy) {
    stream_band(dst, src, n);
    return;
  }
#endif
  memcpy(dst, src, n);
}

static void full_bands(struct full_job* job) {
  for (;;) {
    LONG band = InterlockedIncrement(&job->next_band) - 1;
    if ((uint32_t)band >= job->bands) return;
    uint32_t first = (uint32_t)band * job->band_rows;
    uint32_t end = first + job->band_rows < job->rows ? first + job->band_rows : job->rows;
    if (job->hdr) {
      if (!hdr_frame_rows(job->hdr, first, end)) InterlockedExchange(&job->hdr_failed, 1);
    } else if (job->sparse_w) {
      const struct source* s = &job->s;
      if (job->copy) {
        // Every band owns distinct source rows in the queue's native
        // backup, even at nonintegral scale ratios or odd dimensions.
        // Convert from the immutable decoder surface, never a neighbor's
        // possibly unfinished backup. Keep the native copy for PNG/resize.
        size_t y0 = (size_t)first * s->h / job->sparse_h;
        size_t y1 = (size_t)end * s->h / job->sparse_h;
        copy_band(job, y0 * s->w, (y1 - y0) * s->w);
        size_t uv0 = (y0 + 1) / 2, uv1 = (y1 + 1) / 2;
        for (size_t p = 0; p < 2; ++p) {
          size_t i = s->y + p * s->uv + uv0 * s->cw;
          copy_band(job, i, (uv1 - uv0) * s->cw);
        }
      }
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
      if (job->sparse_step)
        integer_rows(job->out, s, job->sparse_w, first, end, job->sparse_step == 6);
      else
#endif
        sparse_rows(job->out, s, job->sparse_w, job->sparse_h, first, end, s->w);
    } else {
      full_band(job, first, end);
    }
  }
}

static void CALLBACK full_work(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  full_bands(context);
}

static bool run_bands(struct full_job* job, uint32_t threads, uint32_t cap);

// Returns false (nothing converted) when one thread should do it.
static bool full_parallel(uint32_t* out, const struct source* s, unsigned avx2_end) {
  struct full_job job = {.out = out, .s = *s, .avx2_end = avx2_end, .rows = s->h};
  return run_bands(&job, vp9_bitmap_convert_thread_count(), 8);
}

static bool half_parallel(uint32_t* out, const struct source* s, unsigned avx2_end) {
  // Avoid pool setup for small views. Larger pictures share the same
  // even-row source partition and worker cap as the full conversion.
  if (s->y < 1920u * 1080) return false;
  struct full_job job = {.out = out, .s = *s, .avx2_end = avx2_end, .rows = s->h, .half = true};
  return run_bands(&job, vp9_bitmap_convert_thread_count(), 8);
}

// Rows of a sparse box are independent of each other.
static bool sparse_parallel(uint32_t* out, const struct source* s, unsigned tw, unsigned th,
                            unsigned step, uint8_t* copy, bool stream_copy) {
  struct full_job job = {.out = out, .s = *s, .sparse_w = tw, .sparse_h = th, .rows = th,
                         .sparse_step = step, .copy = copy, .stream_copy = stream_copy};
  return run_bands(&job, vp9_bitmap_convert_thread_count(), copy ? 16 : 8);
}

// HDR rows (hdr.md section 3), all of them on the pool. Returns false when
// one thread should do it; *ok reports whether every row converted.
static bool hdr_parallel(const struct hdr_frame* h, uint32_t rows, bool* ok) {
  struct full_job job = {.hdr = h, .rows = rows};
  // Every worker: HDR conversion costs far more per pixel than SDR.
  if (!run_bands(&job, vp9_bitmap_convert_thread_count(), 64)) return false;
  *ok = !job.hdr_failed;
  return true;
}

static bool run_bands(struct full_job* job_pointer, uint32_t threads, uint32_t cap) {
  struct full_job job = *job_pointer;
  if (threads > cap) threads = cap;
  if (threads < 2 || job.rows < 128) return false;
  uint32_t bands = (job.rows + 63) / 64;
  if (bands > 4 * threads) bands = 4 * threads;
  // Even band starts keep 4:2:0 chroma rows aligned for full bands.
  job.band_rows = ((job.rows + bands - 1) / bands + 1) & ~1u;
  // A 16-row 1080p band reads 64 rows of 8K luma plus its chroma.
  // Keep the source warm for sampling after the native copy.
  if (job.stream_copy) job.band_rows = 16;
  job.bands = (job.rows + job.band_rows - 1) / job.band_rows;
  PTP_WORK work = CreateThreadpoolWork(full_work, &job, NULL);
  if (!work) return false;
  for (uint32_t i = 1; i < threads && i < job.bands; ++i) SubmitThreadpoolWork(work);
  full_bands(&job);
  // full_bands returns only after every band has been claimed. Join
  // active helpers but cancel the unstarted calls, which can do no work.
  // A conversion scheduled on this same pool can be its only worker.
  WaitForThreadpoolWorkCallbacks(work, TRUE);
  CloseThreadpoolWork(work);
  job_pointer->hdr_failed = job.hdr_failed;
  return true;
}
#endif

void av1_view_size(const struct vp9_play_frame* f, int tw, int th, uint32_t* w, uint32_t* h) {
  bool sparse = tw > 0 && th > 0 && (uint64_t)tw * th <= (uint64_t)f->width * f->height / 8;
  bool scaled = half_geometry(f, tw, th) ||
      (sparse && (!hdr_frame_converts(f) ||
                  ((unsigned)tw <= f->width / 2 && (unsigned)th <= f->height / 2)));
  *w = scaled ? (uint32_t)tw : f->width;
  *h = scaled ? (uint32_t)th : f->height;
}

bool av1_store_view(struct bitmap* bitmap, const struct vp9_play_frame* f, int tw, int th) {
  return av1_store_output(bitmap, f, tw, th, false);
}

static unsigned sparse_step(const struct source* s, unsigned w, unsigned h) {
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
  if (s->sy && s->depth == 8 && !(w & 7) && IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)) {
    if (w * 4 == s->w && h * 4 == s->h) return 4;
    if (w * 6 == s->w && h * 6 == s->h) return 6;
  }
#else
  (void)s; (void)w; (void)h;
#endif
  return 0;
}

bool av1_store_output(struct bitmap* bitmap, const struct vp9_play_frame* f, int tw, int th,
                      bool hdr10) {
  if (!valid(f)) return false;
  size_t native = (f->bytes + 3) / 4;
  uint32_t vw = 0, vh = 0;
  if (tw > 0 && th > 0) av1_view_size(f, tw, th, &vw, &vh);
  size_t view = (size_t)vw * vh;
  if (!allocate_bitmap(bitmap, native + view)) return false;
  bitmap->view_hdr10 = false;
#ifdef AV1_PIXELS_POOL
  size_t luma = (size_t)f->width * f->height;
  if (f->depth == 8 && !f->layout && view && view <= luma / 8 && luma >= 1920u * 1080 &&
      !hdr_frame_converts(f)) {
    struct source s = {.bytes = f->i420, .w = f->width, .h = f->height, .cw = (f->width + 1) / 2,
                       .sx = 1, .sy = 1, .y = luma, .uv = (f->bytes - luma) / 2, .depth = 8,
                       .m = color_matrix(f->color_space, f->color_range != 0)};
    bool stream_copy = false;
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
    stream_copy = f->codec == VP9_PLAY_CODEC_IMPLIED && luma > 4096u * 2160 &&
                  IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE);
#endif
    if (sparse_parallel(bitmap->pixels + native, &s, vw, vh, sparse_step(&s, vw, vh),
                        (uint8_t*)bitmap->pixels, stream_copy)) {
      stored_frame(bitmap, f);
      bitmap->view_offset = (uint32_t)native;
      bitmap->view_width = vw;
      bitmap->view_height = vh;
      return true;
    }
  }
#endif
  if (!av1_store(bitmap, f)) return false;
  if (view) {
    hdr10 = hdr10 && hdr_frame_can_output_pq(f);
    // Capacity suffices, so av1_convert writes in place without reallocating.
    struct bitmap out = {.pixels = bitmap->pixels + native, .capacity = view};
    if (av1_convert_output(&out, &bitmap->av1, tw, th, hdr10) && out.pixels == bitmap->pixels + native &&
        out.width == vw && out.height == vh) {
      bitmap->view_offset = (uint32_t)native;
      bitmap->view_hdr10 = hdr10;
      bitmap->view_width = vw;
      bitmap->view_height = vh;
    }
  }
  return true;
}

// Return native pixels for the renderer unless we can fuse the exact
// half-scale result or skip at least half the conversions by sampling sparsely.
bool av1_convert(struct bitmap* out, const struct vp9_play_frame* f, int tw, int th) {
  return av1_convert_output(out, f, tw, th, false);
}

static bool convert_view(struct bitmap* out, const struct vp9_play_frame* f, int tw, int th,
                         bool hdr10, bool parallel, bool preview) {
  if (!valid(f) || (hdr10 && !hdr_frame_can_output_pq(f))) return false;
  // A small preview can afford four taps per output pixel. Keep its
  // intermediate bounded even when that is no cheaper than a full view.
  bool sample_view = preview && tw > 0 && th > 0 &&
                     (unsigned)tw <= f->width / 2 && (unsigned)th <= f->height / 2;
  out->width = out->height = 0;
  out->view_hdr10 = hdr10;
  // PQ, HLG and BT.2020 pictures use the exact conversion of hdr.md
  // section 3. Small viewports require only nonzero interpolation taps.
  struct hdr_frame hdr;
  if (hdr_frame_begin(&hdr, f, NULL)) {
    if (sample_view) {
      hdr.width = (unsigned)tw;
      hdr.height = (unsigned)th;
    } else av1_view_size(f, tw, th, &hdr.width, &hdr.height);
    if (!allocate_bitmap(out, (size_t)hdr.width * hdr.height)) {
      hdr_frame_end(&hdr);
      return false;
    }
    hdr.out = out->pixels;
    hdr.hdr10 = hdr10;
    bool ok = false;
#ifdef AV1_PIXELS_POOL
    if (!parallel || !hdr_parallel(&hdr, hdr.height, &ok))
#endif
      ok = hdr_frame_rows(&hdr, 0, hdr.height);
    hdr_frame_end(&hdr);
    if (!ok) return false;
    out->width = hdr.width;
    out->height = hdr.height;
    return true;
  }
  // No approximation of a picture that needs the exact conversion (FCC and
  // YCgCo have no other path).
  if (hdr_frame_converts(f)) return false;
  if (half_geometry(f, tw, th)) return half_convert(out, f, (unsigned)tw, (unsigned)th, parallel);
  bool sparse = sample_view ||
      (tw > 0 && th > 0 && (uint64_t)tw * th <= (uint64_t)f->width * f->height / 8);
  uint32_t w = sparse ? (uint32_t)tw : f->width, h = sparse ? (uint32_t)th : f->height;
  if (!allocate_bitmap(out, (size_t)w * h)) return false;
  unsigned sx = f->layout != 2, sy = f->layout == 0;
  unsigned cw = (f->width + sx) >> sx, ch = (f->height + sy) >> sy;
  struct source s = {
    .bytes = f->i420, .w = f->width, .h = f->height, .cw = cw, .sx = sx, .sy = sy,
    .y = (size_t)f->width * f->height,
    .uv = (size_t)cw * ch, .identity = f->color_space == 7,
    .m = color_matrix(f->color_space, f->color_range != 0),
    .depth = f->depth,
    .max_full = f->depth > 8 && f->color_range ? (1u << f->depth) - 1 : 0,
  };
  if (sparse) {
    unsigned step = sparse_step(&s, w, h);
#ifdef AV1_PIXELS_POOL
    if (parallel && sparse_parallel(out->pixels, &s, w, h, step, NULL, false)) {
      out->width = w;
      out->height = h;
      return true;
    }
#endif
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
    if (step) integer_rows(out->pixels, &s, w, 0, h, step == 6);
    else
#else
    (void)step;
#endif
      convert_sparse(out->pixels, &s, w, h);
  } else {
    unsigned x = 0;
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
    // The full-resolution export/probe path is an independent scalar oracle.
    if (tw > 0 && th > 0 && (s.sy || s.depth == 8) && !s.max_full && w >= 16 &&
        IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)) {
      x = w & ~15u;
    }
#endif
#ifdef AV1_PIXELS_POOL
    // Display conversions only: export and --probe stay single-threaded.
    bool done = parallel && tw > 0 && th > 0 && full_parallel(out->pixels, &s, x);
#else
    bool done = false;
#endif
    if (!done) {
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
      if (x) {
        if (s.sy) full_avx2(out->pixels, &s, x, s.depth > 8);
        else full_color8(out->pixels, &s, x);
      }
#endif
      if (x != w) convert_full(out->pixels, &s, x);
    }
  }
  out->width = w;
  out->height = h;
  return true;
}

bool av1_convert_output(struct bitmap* out, const struct vp9_play_frame* f, int tw, int th,
                        bool hdr10) {
  return convert_view(out, f, tw, th, hdr10, true, false);
}

// Keep preview work on the calling thread without changing playback's worker limit.
bool av1_convert_single(struct bitmap* out, const struct vp9_play_frame* f, int tw, int th) {
  return convert_view(out, f, tw, th, false, false, false);
}

bool av1_preview_view(struct bitmap* out, const struct vp9_play_frame* f, int tw, int th) {
  return convert_view(out, f, tw, th, false, false, true);
}

#ifdef WUFFS_AV1_EXTRACT
bool vp9_bitmap_convert(struct bitmap* out, const struct vp9_play_frame* f) {
  return av1_convert(out, f, 0, 0);
}

void vp9_bitmap_convert_threads(unsigned threads) { (void)threads; }
unsigned vp9_bitmap_convert_thread_count(void) { return 1; }
#endif
