// WMA carried in fragmented audio packets. The container owns
// the checked extents. Wuffs owns packet syntax, bit carry and synthesis.
#include "wma-audio.h"
#include "moon-trace.h"
#include <stdlib.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_NONMONOLITHIC
#define WUFFS_CONFIG__MODULE__WMA
#include "wuffs-wma.c"
#include "wuffs-aac.c"
#include "aac-pcm.h"

struct wma_reader {
  struct aac_pcm_output out;
  uint8_t packet[65536];
  // Maximum frames per packet, samples per frame, output channels.
#ifdef WUFFS_VIEWER_WMA_PRO
  int16_t pcm[32 * 2048 * 2];
  wuffs_wma__pro* pro;
#else
  int16_t pcm[15 * 2048 * 2];
#endif
  wuffs_wma__decoder* decoder;
  uint64_t position;
  uint64_t target;
  int64_t origin;
  bool skipped;
};

static const int64_t WMA_NS = INT64_C(1000000000);

static bool wma_clock(uint64_t samples, uint32_t rate, int64_t origin, int64_t* pts) {
  uint64_t sec = samples / rate;
  if (sec >= (uint64_t)(INT64_MAX / WMA_NS)) return false;
  int64_t elapsed = (int64_t)sec * WMA_NS + (int64_t)(samples % rate) * WMA_NS / rate;
  if (origin > INT64_MAX - elapsed) return false;
  *pts = origin + elapsed;
  return true;
}

static enum audio_decode_result wma_step(struct wma_reader* s, const struct sound_stream* t,
    int64_t start_ns, int64_t packet_pts, bool final, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail) {
  const uint32_t rate = t->sample_rate;
  uint32_t priming;
  size_t n;
  wuffs_base__status status;
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8(s->packet, t->block_align);
  wuffs_base__slice_u8 dst = wuffs_base__make_slice_u8((uint8_t*)s->pcm, sizeof s->pcm);
  // At least one complete frame restores the overlap after a parse-only
  // stretch. Leave room for a maximum packet and the resampler's history.
  bool synthesize = emit && (!s->position || s->position + 16 * 2048 >= s->target);
#ifdef WUFFS_VIEWER_WMA_PRO
  if (s->pro) {
    synthesize = emit && (!s->position || s->position + 33 * 2048 >= s->target);
    priming = wuffs_wma__pro__priming_samples(s->pro);
    status = final ? wuffs_wma__pro__finish(s->pro, dst, synthesize)
                   : wuffs_wma__pro__packet(s->pro, src, dst, synthesize);
    n = wuffs_wma__pro__sample_count(s->pro);
  } else
#endif
  {
    priming = wuffs_wma__decoder__priming_samples(s->decoder);
    status = final ? wuffs_wma__decoder__finish(s->decoder, dst, synthesize)
                   : wuffs_wma__decoder__packet(s->decoder, src, dst, synthesize);
    n = wuffs_wma__decoder__sample_count(s->decoder);
  }
  if (status.repr) {
    *detail = status.repr;
    return AUDIO_DECODE_ERROR;
  }
  if (!n) return AUDIO_DECODE_COMPLETE;
  if (!s->position) {
    s->origin = packet_pts == INT64_MIN ? 0 : packet_pts;
    // ASF timestamps are in milliseconds. One packet can include both
    // priming frames and the first samples presented to the listener.
    if (priming && packet_pts != INT64_MIN) {
      int64_t delay = (int64_t)((priming * 1000 + rate / 2) / rate) * 1000000;
      if (s->origin > INT64_MAX - delay) {
        *detail = "WMA audio exceeds the playback clock.";
        return AUDIO_DECODE_ERROR;
      }
      s->origin += delay;
    }
    s->out.origin_ns = s->origin;
    if (start_ns > s->origin) {
      uint64_t diff = (uint64_t)start_ns - (uint64_t)s->origin;
      uint64_t target = (diff / WMA_NS) * rate + (diff % WMA_NS) * rate / WMA_NS;
      if (target > AAC_PCM_SEEK_PREROLL_SAMPLES) s->target = target - AAC_PCM_SEEK_PREROLL_SAMPLES;
    }
  }
  if (synthesize && (!s->position || s->position + n > s->target)) {
    if (s->skipped) {
      s->out.active = false;
      s->out.restarted = true;
      s->skipped = false;
    }
    for (size_t i = 0; i < n;) {
      if (live && !live(context)) return AUDIO_DECODE_STOPPED;
      uint32_t count = (uint32_t)(n - i);
      if (count > AAC_PCM_CHUNK) count = AAC_PCM_CHUNK;
      int64_t pts;
      if (!wma_clock(s->position + i, rate, s->origin, &pts)) {
        *detail = "WMA audio exceeds the playback clock.";
        return AUDIO_DECODE_ERROR;
      }
      enum audio_decode_result ret = aac_pcm_present_s16(&s->out, s->pcm + i * t->channels,
          count, s->position + i, pts, emit, context, detail);
      if (ret != AUDIO_DECODE_COMPLETE) return ret;
      i += count;
    }
  } else {
    s->skipped = true;
  }
  s->position += n;
  return AUDIO_DECODE_COMPLETE;
}

static enum audio_decode_result wma_run(struct wma_reader* s, FILE* file,
    const struct sound_stream* t, int64_t start_ns, audio_emit_pcm emit,
    audio_continue live, void* context, int64_t* first, int64_t* end, const char** detail) {
  wuffs_base__slice_u8 config = wuffs_base__make_slice_u8(t->extra, t->extra_size);
  wuffs_base__status status;
#ifdef WUFFS_VIEWER_WMA_PRO
  if (s->pro) {
    status = wuffs_wma__pro__configure(s->pro, t->sample_rate,
        t->channels, t->avg_bytes_per_sec, t->block_align, config);
  } else
#endif
  {
    status = t->wave_tag == 0x160
        ? wuffs_wma__decoder__configure_v1(s->decoder, t->sample_rate,
              t->channels, t->avg_bytes_per_sec, t->block_align, config)
        : wuffs_wma__decoder__configure(s->decoder, t->sample_rate,
              t->channels, t->avg_bytes_per_sec, t->block_align, config);
  }
  if (status.repr) {
    *detail = status.repr;
    return AUDIO_DECODE_ERROR;
  }
  if (emit) {
    *detail = aac_pcm_output_open(&s->out, t->sample_rate, t->channels, NULL);
    if (*detail) return AUDIO_DECODE_ERROR;
  }
  size_t fill = 0;
  int64_t pts = INT64_MIN;
  MS_TRACE(AUDIO_WMA_SEEK, start_ns, t->wave_tag == 0x162, t->count, t->block_align);
  for (size_t i = 0; i < t->count; i++) {
    const struct sound_span* span = &t->spans[i];
    MS_TRACE(AUDIO_WMA_SPAN, i, span->offset, span->size, span->pts_ns);
    if (live && !live(context)) return AUDIO_DECODE_STOPPED;
    if (span->offset > INT64_MAX || _fseeki64(file, (int64_t)span->offset, SEEK_SET)) {
      *detail = "Cannot seek to WMA packet.";
      return AUDIO_DECODE_ERROR;
    }
    if (!fill) pts = span->pts_ns;
    uint32_t left = span->size;
    while (left) {
      if (live && !live(context)) return AUDIO_DECODE_STOPPED;
      size_t take = t->block_align - fill;
      if (take > left) take = left;
      if (fread(s->packet + fill, 1, take, file) != take) {
        *detail = "Cannot read WMA packet.";
        return AUDIO_DECODE_ERROR;
      }
      left -= (uint32_t)take;
      fill += take;
      if (fill == t->block_align) {
        enum audio_decode_result ret = wma_step(s, t, start_ns, pts, false, emit, live, context, detail);
        if (ret != AUDIO_DECODE_COMPLETE) return ret;
        fill = 0;
      }
    }
    if (span->end && fill) {
      *detail = "Truncated WMA packet.";
      return AUDIO_DECODE_ERROR;
    }
  }
  if (fill) {
    *detail = "Truncated WMA packet.";
    return AUDIO_DECODE_ERROR;
  }
  enum audio_decode_result ret = wma_step(s, t, start_ns, pts, true, emit, live, context, detail);
  if (ret != AUDIO_DECODE_COMPLETE) return ret;
  if (!s->position) return AUDIO_DECODE_NO_TRACK;
  if (emit) return aac_pcm_finish(&s->out, emit, context, detail);
  *first = s->origin;
  if (!wma_clock(s->position, t->sample_rate, s->origin, end)) {
    *detail = "WMA audio exceeds the playback clock.";
    return AUDIO_DECODE_ERROR;
  }
  return AUDIO_DECODE_COMPLETE;
}

enum audio_decode_result wma_audio(FILE* file, const struct sound_stream* stream,
    int64_t start_ns, audio_emit_pcm emit, audio_continue live, void* context,
    int64_t* first, int64_t* end, const char** detail) {
  *detail = NULL;
  if (!stream || !stream->count) return AUDIO_DECODE_NO_TRACK;
  bool supported = stream->wave_tag == 0x160 || stream->wave_tag == 0x161;
#ifdef WUFFS_VIEWER_WMA_PRO
  supported = supported || stream->wave_tag == 0x162;
#endif
  if (!supported) return AUDIO_DECODE_NO_TRACK;
  if (!stream->spans || !stream->extra || !stream->block_align) {
    *detail = "Incomplete WMA stream description.";
    return AUDIO_DECODE_ERROR;
  }
  struct wma_reader* s = calloc(1, sizeof(*s));
#ifdef WUFFS_VIEWER_WMA_PRO
  if (s && stream->wave_tag == 0x162) {
    s->pro = wuffs_wma__pro__alloc();
    if (!s->pro) {
      free(s);
      *detail = "Cannot allocate WMA Pro decoder.";
      return AUDIO_DECODE_ERROR;
    }
  } else
#endif
  if (!s || !(s->decoder = wuffs_wma__decoder__alloc())) {
    free(s);
    *detail = "Cannot allocate WMA decoder.";
    return AUDIO_DECODE_ERROR;
  }
  enum audio_decode_result ret = wma_run(s, file, stream, start_ns, emit, live,
                                         context, first, end, detail);
  aac_pcm_output_close(&s->out);
  free(s->decoder);
#ifdef WUFFS_VIEWER_WMA_PRO
  free(s->pro);
#endif
  free(s);
  return ret;
}
