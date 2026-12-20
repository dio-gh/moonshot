/* The caller has already checked valid(f). In particular, packed cells are
   tightly contiguous, width and height are bounded, and GBR requires 444. */
static bool half_geometry(const struct vp9_play_frame* f, int tw, int th) {
  return f->layout == 0 && tw > 0 && th > 0 &&
         2u * (unsigned)tw == f->width && 2u * (unsigned)th == f->height;
}

/* Source centers are 2*x + 1/2 and 2*y + 1/2. All four taps have the
   same U and V in the existing nearest-chroma converter. Round and clip
   the four colors individually, then average the resulting bytes. A
   rounded horizontal average followed by another rounding would differ. */
static uint32_t half_mean(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
  const uint32_t rb = 0x00ff00ffu;
  const uint32_t g = 0x0000ff00u;
  uint32_t rb_sum = (a & rb) + (b & rb) + (c & rb) + (d & rb) + 0x00020002u;
  uint32_t g_sum = (a & g) + (b & g) + (c & g) + (d & g) + 0x00000200u;
  return 0xff000000u | ((rb_sum >> 2) & rb) | ((g_sum >> 2) & g);
}

static void half_scalar(uint32_t* out, const struct source* s, unsigned first) {
  const int center = 1 << (s->depth - 1);
  for (unsigned y = 0; y < s->h / 2; ++y) {
    for (unsigned x = first; x < s->cw; ++x) {
      size_t dst = (size_t)y * s->cw + x;
      size_t i = ((size_t)y * s->w + x) * 2;
      size_t j = i + s->w;
      int u = (int)sample(s, s->y + dst) - center;
      int v = (int)sample(s, s->y + s->uv + dst) - center;
      int r = v * s->m.red;
      int g = u * s->m.green_cb + v * s->m.green_cr;
      int b = u * s->m.blue;
      out[dst] = half_mean(
          rgb(s->m, sample(s, i),     r, g, b, s->depth, s->max_full),
          rgb(s->m, sample(s, i + 1), r, g, b, s->depth, s->max_full),
          rgb(s->m, sample(s, j),     r, g, b, s->depth, s->max_full),
          rgb(s->m, sample(s, j + 1), r, g, b, s->depth, s->max_full));
    }
  }
}

#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
/* One vector covers eight output pixels and sixteen samples on each luma
   row. Each dword holds the two 16-bit cells needed for one dot product. */
static AVX2 __m256i half_luma16(const uint8_t* src, bool wide) {
  return wide ? _mm256_loadu_si256((const __m256i*)src)
              : _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)src));
}

static AVX2 __m128i half_chroma8(const uint8_t* src, bool wide) {
  return wide ? _mm_loadu_si128((const __m128i*)src)
              : _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)src), _mm_setzero_si128());
}

/* The existing pair16 helper rounds using a prebiased chroma delta.
   Within each 128-bit lane, its four even and four odd results remain
   separate. Pack to unsigned bytes before summing. The permutation
   groups the four clipped taps that contribute to each output pixel.
   Saturating maddubs cannot saturate here (largest partial sum 510).
   The following madd reaches 1020 and the single bias raises it to 1022. */
static AVX2 __m256i half_reduce(__m256i top, __m256i bottom) {
  const __m256i taps = _mm256_setr_epi8(
      0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15,
      0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15);
  __m256i bytes = _mm256_shuffle_epi8(_mm256_packus_epi16(top, bottom), taps);
  __m256i pairs = _mm256_maddubs_epi16(bytes, _mm256_set1_epi8(1));
  __m256i total = _mm256_madd_epi16(pairs, _mm256_set1_epi16(1));
  return _mm256_srli_epi32(_mm256_add_epi32(total, _mm256_set1_epi32(2)), 2);
}

typedef struct {
  __m256i tl, tr, bl, br;
} half_block;

static AVX2 __m256i half_channel(half_block y, __m256i delta, __m128i shift) {
  return half_reduce(pair16(y.tl, y.tr, delta, shift),
                     pair16(y.bl, y.br, delta, shift));
}

static AVX2 void half_avx2(uint32_t* out, const struct source* s, unsigned end) {
  const bool wide = s->depth > 8;
  const size_t cell = wide ? 2 : 1;
  const __m256i center = _mm256_set1_epi16((short)(1 << (s->depth - 1)));
  const __m256i even = coefficients(s->m.y, 0), odd = coefficients(0, s->m.y);
  const __m256i cb = coefficients(s->m.blue, 0);
  const __m256i cr = coefficients(0, s->m.red);
  const __m256i cg = coefficients(s->m.green_cb, s->m.green_cr);
  const __m128i shift = _mm_cvtsi32_si128((int)s->depth);
  const int offset = (128 - s->m.y * s->m.y_offset) * (1 << (s->depth - 8));
  const __m256i bias = _mm256_set1_epi32(offset);
  for (unsigned y = 0; y < s->h / 2; ++y) {
    for (unsigned x = 0; x < end; x += 8) {
      size_t dst = (size_t)y * s->cw + x;
      const uint8_t* luma = s->bytes + ((size_t)y * s->w + x) * 2 * cell;
      const uint8_t* chroma = s->bytes + (s->y + dst) * cell;
      __m128i u = half_chroma8(chroma, wide);
      __m128i v = half_chroma8(chroma + s->uv * cell, wide);
      __m256i uv = _mm256_set_m128i(_mm_unpackhi_epi16(u, v), _mm_unpacklo_epi16(u, v));
      uv = _mm256_sub_epi16(uv, center);
      __m256i db = _mm256_add_epi32(_mm256_madd_epi16(uv, cb), bias);
      __m256i dg = _mm256_add_epi32(_mm256_madd_epi16(uv, cg), bias);
      __m256i dr = _mm256_add_epi32(_mm256_madd_epi16(uv, cr), bias);
      __m256i top = half_luma16(luma, wide);
      __m256i bottom = half_luma16(luma + s->w * cell, wide);
      half_block block = {
          _mm256_madd_epi16(top, even), _mm256_madd_epi16(top, odd),
          _mm256_madd_epi16(bottom, even), _mm256_madd_epi16(bottom, odd)};
      __m256i b = half_channel(block, db, shift);
      __m256i g = half_channel(block, dg, shift);
      __m256i r = half_channel(block, dr, shift);
      __m256i bg = _mm256_or_si256(b, _mm256_slli_epi32(g, 8));
      __m256i ra = _mm256_or_si256(_mm256_slli_epi32(r, 16), _mm256_set1_epi32((int)0xff000000u));
      _mm256_storeu_si256((__m256i*)(out + dst), _mm256_or_si256(bg, ra));
    }
  }
}

#endif

static void half_rows(uint32_t* out, const struct source* s, unsigned x) {
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
  if (x) half_avx2(out, s, x);
#endif
  if (x != s->cw) half_scalar(out, s, x);
}

#ifdef AV1_PIXELS_POOL
static bool half_parallel(uint32_t* out, const struct source* s, unsigned avx2_end);
#endif

static bool half_convert(struct bitmap* out, const struct vp9_play_frame* f,
                         unsigned w, unsigned h, bool parallel) {
  if (!allocate_bitmap(out, (size_t)w * h)) return false;
  struct source s = {
    .bytes = f->i420, .w = f->width, .h = f->height, .cw = w, .sx = 1, .sy = 1,
    .y = (size_t)f->width * f->height, .uv = (size_t)w * h,
    .m = color_matrix(f->color_space, f->color_range != 0),
    .depth = f->depth,
    .max_full = f->depth > 8 && f->color_range ? (1u << f->depth) - 1 : 0,
  };
  unsigned x = 0;
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && !defined(WUFFS_CONFIG__AVOID_CPU_ARCH)
  // Wide full-range requires the scalar 1023/4095 denominator.
  if (!s.max_full && w >= 8 && IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)) {
    x = w & ~7u;
  }
#endif
#ifdef AV1_PIXELS_POOL
  if (!parallel || !half_parallel(out->pixels, &s, x))
#else
  (void)parallel;
#endif
    half_rows(out->pixels, &s, x);
  out->width = w;
  out->height = h;
  return true;
}
