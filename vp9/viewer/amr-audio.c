// Standalone RFC 4867 storage. Both decoders and the 48 kHz
// resampler are the same modules linked by mp4-audio.c.
#include "amr-audio.h"
#include "moon-trace.h"

#include <stdlib.h>

#include "wuffs-amr.c"
#ifdef WUFFS_VIEWER_AMR_WB
#include "wuffs-amrwb.c"
#endif
#include "wuffs-aac.c"
#include "aac-pcm.h"

enum { CHANNELS = 6, WIDE = 0x10000, PERIOD_NS = 20000000 };

struct speech_decoder {
  wuffs_amr__decoder* narrow;
#ifdef WUFFS_VIEWER_AMR_WB
  wuffs_amrwb__decoder* wide;
#endif
};

static bool open_decoder(struct speech_decoder* d, bool wide) {
#ifdef WUFFS_VIEWER_AMR_WB
  if (wide) {
    d->wide = wuffs_amrwb__decoder__alloc();
    return d->wide != NULL;
  }
#else
  (void)wide;
#endif
  d->narrow = wuffs_amr__decoder__alloc();
  return d->narrow != NULL;
}

static uint32_t stored_length(struct speech_decoder* d, uint8_t tag) {
#ifdef WUFFS_VIEWER_AMR_WB
  if (d->wide) return wuffs_amrwb__decoder__stored_length(d->wide, tag);
#endif
  return wuffs_amr__decoder__stored_length(d->narrow, tag);
}

static uint32_t decode(struct speech_decoder* d, wuffs_base__slice_u8 src,
                       wuffs_base__slice_u8 dst) {
#ifdef WUFFS_VIEWER_AMR_WB
  if (d->wide) return wuffs_amrwb__decoder__stored(d->wide, src, dst);
#endif
  return wuffs_amr__decoder__stored(d->narrow, src, dst);
}

static wuffs_base__slice_u8 view(void* p, size_t size) {
  return wuffs_base__make_slice_u8(p, size);
}

static unsigned header(FILE* file) {
  if (!file || _fseeki64(file, 0, SEEK_SET)) return 0;
  uint8_t bytes[19];
  size_t n = fread(bytes, 1, sizeof bytes, file);
#ifdef WUFFS_VIEWER_AMR_WB
  unsigned wide = wuffs_amrwb__storage_header(view(bytes, n));
  if (wide) return WIDE | wide;
#endif
  return wuffs_amr__storage_header(view(bytes, n));
}

unsigned amr_audio_kind(FILE* file) {
  fpos_t saved;
  if (!file || fgetpos(file, &saved)) return 0;
  unsigned tag = header(file);
  if (fsetpos(file, &saved) || !tag) return 0;
  return (tag & WIDE) ? 2 : 1;
}

bool amr_audio_detect(FILE* file) {
  return amr_audio_kind(file) != 0;
}

// RFC 3551 section 4.1 lists the channel order in each frame-block.
// Interleave in ascending speaker-mask order for the shared mixer.
static unsigned column(unsigned channels, unsigned ch) {
  if (channels == 4 && (ch == 1 || ch == 2)) return 3 - ch;
  if (channels == 6 && (ch == 1 || ch == 3)) return 4 - ch;
  return ch;
}

static enum audio_decode_result read_stream(FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, int64_t* end, const char** detail) {
  *detail = NULL;
  if (live && !live(context)) return AUDIO_DECODE_STOPPED;
  unsigned head = header(file);
  if (!head) return AUDIO_DECODE_NO_TRACK;
  unsigned channels = head & 255;
  bool wide = (head & WIDE) != 0;
  unsigned samples = wide ? 320 : 160;
  if (!channels || channels > CHANNELS || _fseeki64(file, (head >> 8) & 255, SEEK_SET)) {
    *detail = "Invalid AMR storage header.";
    return AUDIO_DECODE_ERROR;
  }
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct aac_pcm_output out = {0};
  uint8_t frame[61];
  int16_t mono[320], pcm[CHANNELS * 320];
  struct speech_decoder states[CHANNELS] = {0};
  for (unsigned i = 0; i < channels; ++i) {
    if (!open_decoder(&states[i], wide)) {
      *detail = "Cannot allocate AMR speech decoders.";
      goto done;
    }
  }
  struct aac_downmix_matrix matrix = {0};
  if (emit) {
    static const unsigned masks[] = {0, 4, 3, 7, 0x107, 0x607, 0x1C7};
    if (channels > 1 && !aac_downmix_stereo_matrix(channels, masks[channels], &matrix)) {
      *detail = "Unsupported AMR channel layout.";
      goto done;
    }
    *detail = aac_pcm_output_open(&out, samples * 50, channels, channels == 1 ? NULL : &matrix);
    if (*detail) goto done;
    out.keep_going = live;
    out.keep_context = context;
  }

  // The predictive decoder has no fixed random-access interval.
  // Decode the entire prefix for exact history, skipping the expensive
  // resampling and mixing apart from the origin and filter preroll.
  int64_t skip = 0;
  if (start_ns > 0) {
    int64_t lead = (AAC_PCM_SEEK_PREROLL_SAMPLES + samples - 1) / samples;
    skip = start_ns / PERIOD_NS - lead;
  }
  int64_t blocks = 0;
  MS_TRACE(AUDIO_AMR_RAW, start_ns, channels, wide, skip);
  for (;;) {
    if (live && !live(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    for (unsigned ch = 0; ch < channels; ++ch) {
      int tag = fgetc(file);
      if (tag == EOF) {
        if (ferror(file) || ch) goto invalid;
        goto finish;
      }
      frame[0] = (uint8_t)tag;
      uint32_t length = stored_length(&states[ch], frame[0]);
      if (!length || length > sizeof frame || fread(frame + 1, 1, length - 1, file) != length - 1) {
        goto invalid;
      }
      MS_TRACE(AUDIO_AMR_BLOCK, blocks, ch, length, emit != NULL);
      if (!emit) continue;
      if (decode(&states[ch], view(frame, length), view(mono, sizeof mono)) != samples) {
        goto invalid;
      }
      unsigned dst = column(channels, ch);
      for (unsigned i = 0; i < samples; ++i) pcm[i * channels + dst] = mono[i];
    }
    if (blocks >= INT64_MAX / PERIOD_NS) goto invalid;
    if (emit && (!blocks || blocks >= skip)) {
      if (blocks == skip && skip > 1) {
        out.active = false;
        out.restarted = true;
      }
      enum audio_decode_result step = aac_pcm_present_s16(
          &out, pcm, samples, (uint64_t)blocks * samples, blocks * PERIOD_NS,
          emit, context, detail);
      if (step != AUDIO_DECODE_COMPLETE) {
        result = step;
        goto done;
      }
    }
    ++blocks;
  }

finish:
  if (!blocks) result = AUDIO_DECODE_NO_TRACK;
  else if (emit) result = aac_pcm_finish(&out, emit, context, detail);
  else {
    *end = blocks * PERIOD_NS;
    result = AUDIO_DECODE_COMPLETE;
  }
  goto done;
invalid:
  *detail = "Invalid or incomplete AMR frame-block.";
done:
  aac_pcm_output_close(&out);
  for (unsigned i = 0; i < channels; ++i) {
    free(states[i].narrow);
#ifdef WUFFS_VIEWER_AMR_WB
    free(states[i].wide);
#endif
  }
  return result;
}

bool amr_scan_native_audio(FILE* file, audio_continue live, void* context,
                           int64_t* first, int64_t* end) {
  const char* detail;
  if (!first || !end ||
      read_stream(file, 0, NULL, live, context, end, &detail) != AUDIO_DECODE_COMPLETE) return false;
  *first = 0;
  return true;
}

enum audio_decode_result amr_play_native_audio_from(FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, const char** detail) {
  if (!emit || !detail) return AUDIO_DECODE_ERROR;
  if (start_ns > 0) {
    int64_t end;
    enum audio_decode_result result = read_stream(file, 0, NULL, live, context, &end, detail);
    if (result != AUDIO_DECODE_COMPLETE) return result;
    if (start_ns > end) start_ns = end;
  }
  return read_stream(file, start_ns, emit, live, context, NULL, detail);
}

enum audio_decode_result amr_play_native_audio(FILE* file, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail) {
  return amr_play_native_audio_from(file, INT64_MIN, emit, live, context, detail);
}
