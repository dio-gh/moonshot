// FLAC presentation shared by the viewer's Matroska (mkv-audio.c) and
// native FLAC (flac-audio.c) adapters: which streams play, FFmpeg's channel
// layouts, and its conversion of decoded samples to S16.
//
// Presentation follows FFmpeg 9.0.1 decoding with
// `-af aresample=48000:internal_sample_fmt=s16p`, adding `-ac 2` for two or
// more channels, as for AAC (aac-pcm.h). FFmpeg's FLAC decoder outputs S16
// for depths up to 16 bits and S32 above, both left-aligned, and
// libswresample converts S32 to its S16 internal format by keeping the top
// 16 bits (an arithmetic shift right by 16, without dither). Then every rate
// but 48 kHz is resampled, and two or more channels are mixed to stereo with
// FFmpeg's matrix for the FLAC channel assignment.
//
// Include after the Wuffs FLAC and AAC declarations and aac-pcm.h.
#ifndef MOONSHOT_VIEWER_FLAC_PCM_H
#define MOONSHOT_VIEWER_FLAC_PCM_H

#include "aac-pcm.h"

enum {
  FLAC_PCM_MAX_CHANNELS = 8,
};

// FFmpeg's FLAC channel layouts (libavcodec/flac.c) as AVChannel masks:
// mono, stereo, 3.0, quad, 5.0, 5.1, 6.1 and 7.1. RFC 9639 section 9.1.3
// names the same speakers, with FFmpeg calling the 5.0 and 5.1 surrounds
// side rather than back channels.
static inline uint64_t flac_pcm_layout(unsigned channels) {
  static const uint64_t layouts[FLAC_PCM_MAX_CHANNELS] = {
      UINT64_C(0x4), UINT64_C(0x3), UINT64_C(0x7), UINT64_C(0x33),
      UINT64_C(0x607), UINT64_C(0x60F), UINT64_C(0x70F), UINT64_C(0x63F)};
  return channels >= 1 && channels <= FLAC_PCM_MAX_CHANNELS ? layouts[channels - 1] : 0;
}

// FFmpeg's matrix for mixing a FLAC layout of two or more channels to mono,
// as its command line mixes a stream that grows from one channel to more:
// the output keeps the first frame's mono layout and libswresample
// rematrixes to it (rematrix.c's build_matrix for a front-center output,
// the normalization by the row sum above 1.0, and swri_rematrix_init's
// quantization and choice of mix). Both rows of the stereo downmixer hold
// the mono row, so its left output is the mono sample. FFmpeg resamples
// before it rematrixes here, as the output has fewer channels.
static inline bool flac_pcm_mono_matrix(unsigned channels, struct aac_downmix_matrix* m) {
  memset(m, 0, sizeof *m);
  uint64_t in = flac_pcm_layout(channels);
  if (channels < 2 || !in) return false;
  const double center_mix_level = (float)AAC_DOWNMIX_SQRT1_2;
  const double surround_mix_level = (float)AAC_DOWNMIX_SQRT1_2;
  const double lfe_mix_level = 0;
  double row[AAC_DOWNMIX_NAMED] = {0};
  if (in & AAC_DOWNMIX_BIT(AAC_DOWNMIX_FC)) row[AAC_DOWNMIX_FC] = 1.0;
  if (in & AAC_DOWNMIX_STEREO) {
    row[AAC_DOWNMIX_FL] += AAC_DOWNMIX_SQRT1_2;
    row[AAC_DOWNMIX_FR] += AAC_DOWNMIX_SQRT1_2;
    if (in & AAC_DOWNMIX_BIT(AAC_DOWNMIX_FC)) row[AAC_DOWNMIX_FC] = center_mix_level * sqrt(2);
  }
  if (in & AAC_DOWNMIX_BIT(AAC_DOWNMIX_BC)) {
    row[AAC_DOWNMIX_BC] += surround_mix_level * AAC_DOWNMIX_SQRT1_2;
  }
  if (in & AAC_DOWNMIX_BIT(AAC_DOWNMIX_BL)) {
    row[AAC_DOWNMIX_BL] += surround_mix_level * AAC_DOWNMIX_SQRT1_2;
    row[AAC_DOWNMIX_BR] += surround_mix_level * AAC_DOWNMIX_SQRT1_2;
  }
  if (in & AAC_DOWNMIX_BIT(AAC_DOWNMIX_SL)) {
    row[AAC_DOWNMIX_SL] += surround_mix_level * AAC_DOWNMIX_SQRT1_2;
    row[AAC_DOWNMIX_SR] += surround_mix_level * AAC_DOWNMIX_SQRT1_2;
  }
  if (in & AAC_DOWNMIX_BIT(AAC_DOWNMIX_LFE)) row[AAC_DOWNMIX_LFE] += lfe_mix_level;
  double weight[AAC_DOWNMIX_MAX_INPUTS] = {0};
  double sum = 0;
  for (unsigned j = 0; j < AAC_DOWNMIX_NAMED; ++j) {
    if (!(in & AAC_DOWNMIX_BIT(j))) continue;
    weight[aac_downmix_index(in, j)] = row[j];
    sum += fabs(row[j]);
  }
  if (sum > 1.0) {
    for (unsigned j = 0; j < channels; ++j) weight[j] /= sum;
  }
  int32_t native[AAC_DOWNMIX_MAX_INPUTS] = {0};
  double rem = 0;
  int64_t magnitude = 0;
  unsigned nonzero = 0;
  for (unsigned j = 0; j < channels; ++j) {
    double target = weight[j] * 32768 + rem;
    native[j] = (int32_t)lrintf((float)target);
    rem += target - native[j];
    magnitude += native[j] < 0 ? -native[j] : native[j];
    nonzero += weight[j] != 0;
  }
  int64_t used = 0;
  for (unsigned j = 0; j < channels; ++j) {
    int32_t c;
    if (nonzero <= 2) {
      c = weight[j] == 1.0 ? 32768 : native[j];  // copy, mix_1_1 or sum2
    } else {
      c = (int32_t)lrintf((float)(weight[j] * 32768));  // matrix32
    }
    m->coefficient[0][j] = m->coefficient[1][j] = c;
    used += c < 0 ? -c : c;
  }
  m->inputs = channels;
  m->layout = in;
  // The native paths saturate when their row exceeds 32768 in magnitude;
  // matrix32 never does, and the Wuffs downmixer always saturates.
  m->may_wrap = nonzero <= 2 ? magnitude <= 32768 && used > 32768 : used > 32768;
  return true;
}

// Whether a stream plays, and for two or more channels the stereo matrix.
// Returns NULL or the reason it does not.
static inline const char* flac_pcm_format(uint32_t rate, unsigned channels, uint32_t depth,
                                          struct aac_downmix_matrix* matrix) {
  memset(matrix, 0, sizeof *matrix);
  if (!rate || rate > 0xFFFFF) return "Invalid FLAC sample rate.";
  if (channels < 1 || channels > FLAC_PCM_MAX_CHANNELS || depth < 4 || depth > 32) {
    return "Unsupported FLAC channel count or bit depth.";
  }
  if (channels > 1 && !aac_downmix_stereo_matrix(channels, flac_pcm_layout(channels), matrix)) {
    return "Moonshot cannot downmix this FLAC channel layout to stereo.";
  }
  return NULL;
}

// The block size that a FLAC frame header gives (RFC 9639 section 9.1.1),
// or 0 when the bytes do not start a frame header.
static inline uint32_t flac_pcm_header_block(const uint8_t* p, size_t size) {
  // Heap-allocated: the struct is opaque in units without the Wuffs
  // implementation (flac-audio.c).
  wuffs_flac__frame_header* header = p ? wuffs_flac__frame_header__alloc() : NULL;
  if (!header) return 0;
  uint32_t block =
      wuffs_flac__frame_header__block_size(header, wuffs_base__make_slice_u8((uint8_t*)p, size));
  free(header);
  return block;
}

// Convert frames [start, start + frames) of a decoded FLAC block, planar
// right-justified samples in little-endian 64-bit cells, to interleaved S16.
static inline void flac_pcm_to_s16(const uint8_t* cells, unsigned channels, uint32_t depth,
                                   uint32_t block, uint32_t start, uint32_t frames,
                                   int16_t* pcm) {
  for (unsigned c = 0; c < channels; ++c) {
    const uint8_t* cell = cells + ((size_t)c * block + start) * 8;
    for (uint32_t i = 0; i < frames; ++i, cell += 8) {
      uint32_t low = cell[0] | ((uint32_t)cell[1] << 8) | ((uint32_t)cell[2] << 16) |
                     ((uint32_t)cell[3] << 24);
      uint32_t aligned = depth <= 16 ? low << (16 - depth) << 16 : low << (32 - depth);
      pcm[(size_t)i * channels + c] = (int16_t)(uint16_t)(aligned >> 16);
    }
  }
}

// The sample rate, channel count, block size and coded number (a frame
// number, or a sample number when p[1] & 1 marks variable blocking) that a
// FLAC frame header gives (RFC 9639 section 9.1), its CRC-8 checked.
// stream_rate stands for rate code 0, STREAMINFO's. False when the bytes do
// not start a valid header.
static inline bool flac_pcm_header_format(const uint8_t* p, size_t size, uint32_t stream_rate,
                                          uint32_t* rate, unsigned* channels, uint32_t* block,
                                          uint64_t* number, bool* variable) {
  // Parsed by the Wuffs flac package (frame-header.wuffs).
  wuffs_flac__frame_header* header = p ? wuffs_flac__frame_header__alloc() : NULL;
  bool ok = header && wuffs_flac__frame_header__parse(
                          header, wuffs_base__make_slice_u8((uint8_t*)p, size), stream_rate);
  *block = 0;
  if (ok) {
    *rate = wuffs_flac__frame_header__rate(header);
    *channels = wuffs_flac__frame_header__channels(header);
    *block = wuffs_flac__frame_header__block(header);
    *number = wuffs_flac__frame_header__number(header);
    if (variable) *variable = wuffs_flac__frame_header__variable_blocking(header) != 0;
  }
  free(header);
  return ok;
}

// The 48 kHz frames that a resampler run started at a segment's first of
// samples frames at rate has written when the segment ends: those whose
// filter taps the input determines (resampler.pull, which needs length + 1
// frames before writing any). FFmpeg's command line drops the rest when the
// format changes, as it rebuilds its filter graph.
static inline uint64_t flac_pcm_segment_frames(uint32_t rate, uint64_t samples) {
  if (rate == AAC_PCM_SAMPLE_RATE) return samples;
  uint64_t length = aac_pcm_restart_lead(rate);
  if (samples < length + 1) return 0;
  uint64_t n = samples - length / 2;
  // ceil(n * 48000 / rate). Even one Hz is valid.
  if (n / rate >= UINT64_MAX / AAC_PCM_SAMPLE_RATE) return UINT64_MAX;
  return n / rate * AAC_PCM_SAMPLE_RATE +
         (n % rate * AAC_PCM_SAMPLE_RATE + rate - 1) / rate;
}

// Following a FLAC stream whose sample rate or channel count changes
// between frames (RFC 9639 section 9). As in FFmpeg's mono and stereo
// output, each change drops the resampler's pending output and keeps the
// first segment's output layout. Surround maps later frames to those
// speakers or mixes down to the front pair when they cannot fit. A mono
// stream that grows mixes to mono (mono), and a stereo one that shrinks to
// one channel mixes up to stereo, before resampling above 24 kHz
// (prescale). Each segment's resampler grid starts at its first sample,
// position start, and its time at origin_ns: zero_ns, the first segment's,
// plus base, the 48 kHz frames the earlier segments wrote, so that rounding
// does not build up over segments. The caller owns the aac_pcm_output.
struct flac_pcm_follower {
  bool open;
  uint32_t rate;
  unsigned channels;
  uint32_t depth;
  uint64_t start;
  uint64_t base;
  int64_t zero_ns;
  int64_t origin_ns;
  unsigned layout;
  bool mono;
  bool prescale;
  bool expand;
  struct aac_pcm_placement placement;
  audio_emit_pcm emit;
  audio_continue keep_going;
  void* context;
  int16_t wide[AAC_PCM_CHUNK * 2];
  int16_t mixed[AAC_PCM_CHUNK];
};

static inline bool flac_pcm_time_at(uint64_t position, uint32_t rate, int64_t* ns) {
  uint64_t whole = position / rate;
  if (whole > (uint64_t)(INT64_MAX / INT64_C(1000000000)) - 1) return false;
  *ns = (int64_t)whole * INT64_C(1000000000) +
        (int64_t)((position % rate) * UINT64_C(1000000000) / rate);
  return true;
}

// The time of sample position in the segment. False past the clock range.
static inline bool flac_pcm_follower_time(const struct flac_pcm_follower* f, uint64_t position,
                                          int64_t* ns) {
  int64_t offset;
  if (position < f->start) return false;
  if (!flac_pcm_time_at(position - f->start, f->rate, &offset) ||
      (f->origin_ns > 0 && offset > INT64_MAX - f->origin_ns)) {
    return false;
  }
  *ns = f->origin_ns + offset;
  return true;
}

// Emit the left channel of the stereo downmixer's output, whose rows both
// hold the mono row.
static inline bool flac_pcm_emit_mono(void* context, const int16_t* pcm, size_t frames,
                                      unsigned layout, int64_t pts) {
  struct flac_pcm_follower* f = context;
  (void)layout;
  if (frames > AAC_PCM_CHUNK) return false;
  for (size_t i = 0; i < frames; ++i) f->mixed[i] = pcm[2 * i];
  return f->emit(f->context, f->mixed, frames, f->layout, pts);
}

// A later segment can have fewer speakers than the original surround
// layout. Preserve each named position and explicitly silence unused ones.
// A segment that needs other speakers has already been downmixed to L/R.
static inline bool flac_pcm_expand(void* context, const int16_t* pcm, size_t frames,
                                    unsigned layout, int64_t pts) {
  struct flac_pcm_follower* f = context;
  (void)layout;
  return aac_pcm_place(&f->placement, pcm, frames, pts, f->emit, f->context);
}

static inline audio_emit_pcm flac_pcm_follower_emit(struct flac_pcm_follower* f) {
  return f->mono ? flac_pcm_emit_mono : f->expand ? flac_pcm_expand : f->emit;
}

static inline void* flac_pcm_follower_context(struct flac_pcm_follower* f) {
  return (f->mono || f->expand) ? f : f->context;
}

// Start the segment of a frame at position, in rate and channels, ending
// the one before it, unless the format stays. With out NULL only the
// timing follows, as when counting samples. Once open, the first segment's
// layout determines whether later segments can pass through. The endpoint
// may have more speakers than this stream's fixed output.
static inline bool flac_pcm_follow(struct flac_pcm_follower* f, struct aac_pcm_output* out,
                                   uint32_t rate, unsigned channels, uint64_t position,
                                   enum audio_decode_result* result, const char** detail) {
  *result = AUDIO_DECODE_COMPLETE;
  if (f->open && rate == f->rate && channels == f->channels) return true;
  struct aac_downmix_matrix matrix;
  const char* error = flac_pcm_format(rate, channels, f->depth, &matrix);
  int64_t origin_ns = f->zero_ns;
  uint64_t base = 0;
  if (f->open) {
    uint64_t frames = position < f->start ? 0 : flac_pcm_segment_frames(f->rate, position - f->start);
    int64_t offset;
    base = f->base + frames;
    if (base < frames || !flac_pcm_time_at(base, AAC_PCM_SAMPLE_RATE, &offset) ||
        (f->zero_ns > 0 && offset > INT64_MAX - f->zero_ns)) {
      *detail = "FLAC audio exceeds the playback clock range.";
      *result = AUDIO_DECODE_ERROR;
      return false;
    }
    origin_ns = f->zero_ns + offset;
    if (out && out->fractional && out->active &&
        wuffs_aac__fractional_resampler__next_output_frame(out->fractional) < frames) {
      // The final interpolated phase may have waited for one more sample.
      // Resolve it before the outgoing segment loses its layout and clock.
      wuffs_aac__fractional_resampler__end_segment(out->fractional);
      *result = aac_pcm_resample(out, NULL, 0, flac_pcm_follower_emit(f),
                                 flac_pcm_follower_context(f), detail);
      if (*result != AUDIO_DECODE_COMPLETE) return false;
    }
  }
  // The emitted layout stays the first segment's.
  unsigned width = channels;
  bool mono = false, prescale = false, mix = channels > 1;
  if (!error && f->open && audio_pcm_channels(f->layout) == 1 && channels > 1) {
    mono = flac_pcm_mono_matrix(channels, &matrix);
    if (!mono) error = "Moonshot cannot downmix this FLAC channel layout to mono.";
  } else if (!error && f->open && channels == 1 && audio_pcm_channels(f->layout) > 1 &&
             !(audio_pcm_mask(f->layout) & 4)) {
    // swr_init's resample_first: 2 / 1 - 1 < 48000 / rate - 1.
    if (rate < 24000) {
      aac_pcm_upmix_matrix(&matrix);
      mix = true;
    } else {
      prescale = true;
      width = 2;
      if (!aac_downmix_stereo_matrix(2, flac_pcm_layout(2), &matrix)) {
        error = "Moonshot cannot downmix this FLAC channel layout to stereo.";
      }
    }
  }
  struct aac_pcm_output next = {0};
  bool expand = false;
  if (!error && out) {
    const struct aac_downmix_matrix* input = mix || prescale ? &matrix : NULL;
    uint32_t target = audio_pcm_mask(f->layout);
    error = f->open ? aac_pcm_output_for_speakers(&next, rate, width, input, target)
                    : aac_pcm_output_open(&next, rate, width, input);
    if (!error && f->open && (mono ? 1u : next.layout) != f->layout) {
      expand = aac_pcm_placement_init(&f->placement, next.layout, f->layout);
      if (!expand) error = "Unsupported FLAC channel layout change.";
    }
  }
  if (error) {
    aac_pcm_output_close(&next);
    *detail = error;
    return false;
  }
  if (out) {
    bool restarted = out->restarted;
    aac_pcm_output_close(out);
    *out = next;
    out->keep_going = f->keep_going;
    out->keep_context = f->context;
    out->origin_ns = origin_ns;
    out->restarted = restarted;
    if (!f->open) f->layout = next.layout;
  }
  f->mono = mono;
  f->expand = expand;
  f->prescale = prescale;
  f->open = true;
  f->rate = rate;
  f->channels = channels;
  f->origin_ns = origin_ns;
  f->base = base;
  f->start = position;
  return true;
}

// Present frames of interleaved S16 in the segment's format, at most
// AAC_PCM_CHUNK, from sample position on.
static inline enum audio_decode_result flac_pcm_present(struct flac_pcm_follower* f,
                                                        struct aac_pcm_output* out,
                                                        const int16_t* pcm, uint32_t frames,
                                                        uint64_t position, const char** detail) {
  int64_t begin_ns;
  if (!flac_pcm_follower_time(f, position, &begin_ns)) {
    *detail = "FLAC audio exceeds the playback clock range.";
    return AUDIO_DECODE_ERROR;
  }
  if (f->prescale) {
    // rematrix.c's copy_s16 with the -3 dB weight, into both channels.
    struct aac_downmix_matrix up;
    aac_pcm_upmix_matrix(&up);
    int32_t weight = up.coefficient[0][0];
    for (uint32_t i = 0; i < frames; ++i) {
      int16_t y = (int16_t)((pcm[i] * weight + 16384) >> 15);
      f->wide[2 * i] = f->wide[2 * i + 1] = y;
    }
    pcm = f->wide;
  }
  return aac_pcm_present_s16(out, pcm, frames, position - f->start, begin_ns,
                             flac_pcm_follower_emit(f), flac_pcm_follower_context(f), detail);
}

// Flush the segment's active resampler run.
static inline enum audio_decode_result flac_pcm_finish(struct flac_pcm_follower* f,
                                                       struct aac_pcm_output* out,
                                                       const char** detail) {
  return aac_pcm_finish(out, flac_pcm_follower_emit(f), flac_pcm_follower_context(f), detail);
}

#endif
