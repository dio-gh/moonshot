// Included by the viewer's audio decoder translation unit.

struct amr_stream {
  union {
    wuffs_amr__decoder narrow;
#ifdef WUFFS_VIEWER_AMR_WB
    wuffs_amrwb__decoder wide;
#endif
  } decoder;
  uint32_t limit;
  uint32_t max_bytes;
  bool wide;
  int16_t pcm[15 * 320];
};

static struct amr_stream* amr_open(uint32_t frames_per_sample, bool wide) {
  if (!frames_per_sample || frames_per_sample > 15) return NULL;
  struct amr_stream* s = malloc(sizeof *s);
  if (!s) return NULL;
  s->limit = frames_per_sample;
  s->wide = wide;
  s->max_bytes = (wide ? 61u : 32u) * frames_per_sample;
  if (wide) {
#ifdef WUFFS_VIEWER_AMR_WB
    if (!wuffs_amrwb__decoder__initialize(
            &s->decoder.wide, sizeof s->decoder.wide, WUFFS_VERSION, 0).repr) return s;
#endif
    free(s);
    return NULL;
  }
  if (wuffs_amr__decoder__initialize(
          &s->decoder.narrow, sizeof s->decoder.narrow, WUFFS_VERSION, 0).repr) {
    free(s);
    return NULL;
  }
  return s;
}

static void amr_close(struct amr_stream* s) {
  free(s);
}

// Return 8 or 16 kHz mono samples, zero on malformed or unsupported input.
// With a null pcm, inspect only. Otherwise borrow PCM until the next call.
static uint32_t amr_packet(struct amr_stream* s, const uint8_t* src, size_t size,
                           const int16_t** pcm) {
  if (!s || !src || !size || size > s->max_bytes) return 0;
  // The viewer's native PCM is little-endian S16.
  wuffs_base__slice_u8 input = wuffs_base__make_slice_u8((uint8_t*)src, size);
  wuffs_base__slice_u8 output = wuffs_base__make_slice_u8((uint8_t*)s->pcm, pcm ? sizeof s->pcm : 0);
  uint32_t count;
#ifdef WUFFS_VIEWER_AMR_WB
  if (s->wide) {
    count = wuffs_amrwb__decoder__packet(&s->decoder.wide, input, output, s->limit);
  } else
#endif
  {
    count = wuffs_amr__decoder__packet(&s->decoder.narrow, input, output, s->limit);
  }
  if (pcm) *pcm = count ? s->pcm : NULL;
  return count;
}
