// Seekable WAVE and AU files. Wuffs reads the container and converts the
// sample words. ADPCM and G.711 share the decoder linked by mp4-audio.c.
// Feed the same 48 kHz resampler and speaker matrix as the other adapters.
#include "wave-audio.h"
#include "moon-trace.h"

#include <stdlib.h>
#include <string.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__WAVE
#define WUFFS_NONMONOLITHIC
#include "wuffs-wave.c"
#include "wuffs-adpcm.c"
#include "wuffs-aac.c"
#include "aac-pcm.h"

#define D(name) wuffs_wave__decoder__##name
typedef wuffs_wave__decoder decoder;
static const int64_t NS = INT64_C(1000000000);

static wuffs_base__slice_u8 view(void* p, size_t n) {
  return wuffs_base__make_slice_u8(p, n);
}

unsigned wave_audio_kind(FILE* file) {
  uint8_t head[12];
  fpos_t pos;
  if (!file || fgetpos(file, &pos) || _fseeki64(file, 0, SEEK_SET)) return 0;
  size_t size = fread(head, 1, sizeof head, file);
  return fsetpos(file, &pos) ? 0 : wuffs_wave__signature(view(head, size));
}

bool wave_audio_detect(FILE* file) {
  return wave_audio_kind(file) != 0;
}

struct source {
  decoder header;
  struct aac_downmix_matrix matrix;
  uint64_t offset, size, frames;
  unsigned rate, channels, format, align, bits;
  size_t block_size, block_frames;
  bool adpcm, g711;
};

static bool timestamp(uint64_t position, unsigned rate, int64_t* value) {
  uint64_t seconds = position / rate;
  if (seconds >= (uint64_t)(INT64_MAX / NS)) return false;
  *value = (int64_t)seconds * NS + (int64_t)(position % rate) * NS / rate;
  return true;
}

static enum audio_decode_result open_source(struct source* s, FILE* f, audio_continue live,
                                            void* context, const char** detail) {
  *detail = NULL;
  if (live && !live(context)) return AUDIO_DECODE_STOPPED;
  if (!f || _fseeki64(f, 0, SEEK_END)) goto read_error;
  int64_t end = _ftelli64(f);
  decoder* d = &s->header;
  if (end < 0 || D(initialize)(d, sizeof(*d), WUFFS_VERSION, 0).repr) goto read_error;
  uint64_t pos = 0;
  for (size_t i = 0;; ++i) {
    if (i == 65536 || pos >= (uint64_t)end) goto invalid;
    if (live && !live(context)) return AUDIO_DECODE_STOPPED;
    uint8_t header[64];
    size_t n = (uint64_t)end - pos < sizeof header ? (size_t)(end - pos) : sizeof header;
    if (_fseeki64(f, (int64_t)pos, SEEK_SET) || fread(header, 1, n, f) != n) goto read_error;
    if (!i && !wuffs_wave__signature(view(header, n))) return AUDIO_DECODE_NO_TRACK;
    unsigned status = i ? D(next)(d, view(header, n)) : D(begin)(d, view(header, n), (uint64_t)end);
    if (status == WUFFS_WAVE__READY) break;
    if (status != WUFFS_WAVE__MORE || D(position)(d) <= pos) goto invalid;
    pos = D(position)(d);
  }
  s->offset = D(position)(d);
  s->size = D(length)(d);
  s->align = D(block_align)(d);
  s->format = D(format)(d);
  s->channels = D(channels)(d);
  s->rate = D(rate)(d);
  s->bits = D(bits)(d);
  if (!s->align || !s->channels || !s->rate ||
      s->offset > (uint64_t)end || s->size > (uint64_t)end - s->offset) goto invalid;
  if (s->channels > 1 && !aac_downmix_stereo_matrix(s->channels, D(channel_mask)(d), &s->matrix)) {
    *detail = "Unsupported WAVE or AU channel layout.";
    return AUDIO_DECODE_ERROR;
  }
  s->adpcm = s->format == WUFFS_WAVE__MS_ADPCM || s->format == WUFFS_WAVE__IMA_ADPCM;
  s->g711 = s->format == WUFFS_WAVE__ULAW || s->format == WUFFS_WAVE__ALAW;
  s->block_size = s->adpcm ? s->align : AAC_PCM_CHUNK * s->align;
  s->block_frames = (size_t)D(frames)(d, s->block_size);
  // ADPCM's predictor resets on every block. Count complete groups in a
  // short final block. A fact length cannot add or remove coded groups.
  uint64_t tail = D(frames)(d, s->size % s->block_size);
  uint64_t blocks = s->size / s->block_size;
  if (!s->block_frames || blocks > (UINT64_MAX - tail) / s->block_frames) goto invalid;
  s->frames = blocks * s->block_frames + tail;
  if (!s->frames) return AUDIO_DECODE_NO_TRACK;
  int64_t duration;
  if (!timestamp(s->frames, s->rate, &duration)) goto invalid;
  return AUDIO_DECODE_COMPLETE;

invalid:
  *detail = "Invalid or unsupported WAVE or AU audio.";
  return AUDIO_DECODE_ERROR;
read_error:
  *detail = "Reading the WAVE or AU header failed.";
  return AUDIO_DECODE_ERROR;
}

static bool decode_block(struct source* s, wuffs_adpcm__decoder* adpcm,
                         uint8_t* src, size_t size, int16_t* dst, size_t frames) {
  size_t count = frames * s->channels;
  wuffs_base__slice_u8 in = view(src, size), out = view(dst, 2 * count);
  switch (s->format) {
    case WUFFS_WAVE__MS_ADPCM:
      return wuffs_adpcm__decoder__decode_ms(adpcm, in, out, s->channels, s->align) == frames;
    case WUFFS_WAVE__IMA_ADPCM:
      return wuffs_adpcm__decoder__decode_ima_wav(adpcm, in, out, s->channels, s->align,
                                                  s->bits) == frames;
    case WUFFS_WAVE__ULAW:
    case WUFFS_WAVE__ALAW:
      return wuffs_adpcm__decoder__expand_g711(adpcm, in, out, s->format == WUFFS_WAVE__ALAW) == count;
    default:
      return D(pcm)(&s->header, in, out) == count;
  }
}

static enum audio_decode_result play(struct source* s, FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, const char** detail) {
  struct aac_pcm_output out = {0};
  uint8_t* data = malloc(s->block_size);
  int16_t* pcm = malloc(sizeof(*pcm) * s->block_frames * s->channels);
  wuffs_adpcm__decoder* adpcm = s->adpcm || s->g711 ? wuffs_adpcm__decoder__alloc() : NULL;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  if (!data || !pcm || ((s->adpcm || s->g711) && !adpcm)) {
    *detail = "Could not allocate WAVE or AU audio buffers.";
    goto done;
  }
  *detail = aac_pcm_output_open(&out, s->rate, s->channels, s->channels > 1 ? &s->matrix : NULL);
  if (*detail) goto done;
  out.keep_going = live;
  out.keep_context = context;
  // Always supply the origin. Then jump to a complete earlier block and
  // rebuild enough real history to match the continuous resampler at the
  // requested sample. Keep the absolute source frame grid throughout.
  uint64_t resume = 0;
  if (start_ns > 0) {
    uint64_t target = (uint64_t)(start_ns / NS) * s->rate +
                      (uint64_t)(start_ns % NS) * s->rate / (uint64_t)NS;
    if (target > s->frames) target = s->frames;
    if (target > AAC_PCM_SEEK_PREROLL_SAMPLES) {
      resume = (target - AAC_PCM_SEEK_PREROLL_SAMPLES) / s->block_frames;
    }
  }
  if (_fseeki64(file, (int64_t)s->offset, SEEK_SET)) goto read_error;
  uint64_t pos = 0, at = 0;
  MS_TRACE(AUDIO_WAVE_TRACK, s->rate, s->channels, s->frames, s->block_size);
  MS_TRACE(AUDIO_WAVE_SEEK, start_ns, resume, s->offset, s->block_frames);
  while (pos < s->frames) {
    if (live && !live(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    size_t size = s->size - at < s->block_size ? (size_t)(s->size - at) : s->block_size;
    size_t frames = (size_t)D(frames)(&s->header, size);
    MS_TRACE(AUDIO_WAVE_BLOCK, pos, at, size, frames);
    if (fread(data, 1, size, file) != size) goto read_error;
    if (!frames || frames > s->block_frames || !decode_block(s, adpcm, data, size, pcm, frames)) {
      *detail = "Invalid WAVE or AU audio block.";
      goto done;
    }
    for (size_t k = 0; k < frames;) {
      if (live && !live(context)) {
        result = AUDIO_DECODE_STOPPED;
        goto done;
      }
      size_t n = frames - k > AAC_PCM_CHUNK ? AAC_PCM_CHUNK : frames - k;
      int64_t pts;
      if (!timestamp(pos + k, s->rate, &pts)) goto read_error;
      enum audio_decode_result step = aac_pcm_present_s16(
          &out, pcm + k * s->channels, (uint32_t)n, pos + k, pts, emit, context, detail);
      if (step != AUDIO_DECODE_COMPLETE) {
        result = step;
        goto done;
      }
      k += n;
    }
    pos += frames;
    at += size;
    // At very high rates one input block is shorter than the filter.
    // Do not jump before the origin is emitted, or overlap its output
    // with the silent history the resampler supplies after a restart.
    uint64_t lead = aac_pcm_resampling(&out) ? aac_pcm_restart_lead(s->rate) : 0;
    if (resume && pos > lead && resume * s->block_frames > pos + lead) {
      pos = resume * s->block_frames;
      at = resume * s->block_size;
      resume = 0;
      out.active = false;
      out.restarted = true;
      if (_fseeki64(file, (int64_t)(s->offset + at), SEEK_SET)) goto read_error;
    }
  }
  result = aac_pcm_finish(&out, emit, context, detail);
  goto done;

read_error:
  *detail = "Reading WAVE or AU audio failed.";
done:
  aac_pcm_output_close(&out);
  free(adpcm);
  free(data);
  free(pcm);
  return result;
}

enum audio_decode_result wave_play_native_audio_from(FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, const char** detail) {
  struct source s = {0};
  if (!emit || !detail) return AUDIO_DECODE_ERROR;
  enum audio_decode_result result = open_source(&s, file, live, context, detail);
  if (result != AUDIO_DECODE_COMPLETE) return result;
  return play(&s, file, start_ns, emit, live, context, detail);
}

enum audio_decode_result wave_play_native_audio(FILE* file, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail) {
  return wave_play_native_audio_from(file, INT64_MIN, emit, live, context, detail);
}

bool wave_scan_native_audio(FILE* file, audio_continue live, void* context,
                            int64_t* first, int64_t* end) {
  struct source s = {0};
  const char* detail;
  if (!first || !end || open_source(&s, file, live, context, &detail) != AUDIO_DECODE_COMPLETE) {
    return false;
  }
  *first = 0;
  return timestamp(s.frames, s.rate, end);
}
