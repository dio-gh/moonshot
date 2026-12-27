#include "cook_audio.h"

#include <stdlib.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__COOK
#define WUFFS_NONMONOLITHIC
#include "wuffs-cook.c"
#include "wuffs-aac.c"
#include "../vp9/viewer/aac-pcm.h"

static const int64_t NS = INT64_C(1000000000);

static bool time_for(uint64_t samples, uint32_t rate, int64_t* ns) {
  uint64_t sec = samples / rate;
  if (sec >= (uint64_t)(INT64_MAX / NS)) return false;
  *ns = (int64_t)sec * NS + (int64_t)((samples % rate) * NS / rate);
  return true;
}

enum audio_decode_result cook_audio(FILE* file, const struct sound_stream* stream,
                                    int64_t start_ns, audio_emit_pcm emit, audio_continue live,
                                    void* context, int64_t* first, int64_t* end,
                                    const char** detail) {
  *detail = NULL;
  if (!stream || stream->count <= 2) return AUDIO_DECODE_NO_TRACK;
  const uint32_t rate = stream->sample_rate;
  const uint16_t size = stream->block_align;
  if (stream->wave_tag != 0xC00C || stream->channels != 1 || !stream->extra ||
      !rate || rate > 65535 || !size || stream->count > UINT32_MAX || !stream->spans) {
    *detail = "Unsupported RealAudio Cook stream.";
    return AUDIO_DECODE_ERROR;
  }
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct aac_pcm_output out = {0};
  uint8_t* src = NULL;
  int16_t pcm[AAC_PCM_CHUNK];
  wuffs_cook__decoder* dec = wuffs_cook__decoder__alloc();
  if (!dec) {
    *detail = "Cannot allocate RealAudio Cook decoder.";
    goto done;
  }
  uint32_t block = wuffs_cook__decoder__configure(
      dec, wuffs_base__make_slice_u8(stream->extra, stream->extra_size));
  if (!block || block > AAC_PCM_CHUNK) {
    *detail = "Unsupported RealAudio Cook configuration.";
    goto done;
  }

  // The first two access units prime the decoder. Keep the physical
  // packet clock, then advance by sample count. Repeated millisecond
  // rounding would lose part of a sample block in every packet group.
  int64_t origin = stream->spans[0].pts_ns;
  if (origin == INT64_MIN) origin = 0;
  int64_t delay, duration;
  if (!time_for(2 * block, rate, &delay) ||
      !time_for((uint64_t)stream->count * block, rate, &duration) ||
      origin < 0 || origin > INT64_MAX - duration) {
    *detail = "Invalid RealAudio Cook timeline.";
    goto done;
  }
  if (!emit) {
    *first = origin + delay;
    *end = origin + duration;
    result = AUDIO_DECODE_COMPLETE;
    goto done;
  }

  *detail = aac_pcm_output_open(&out, rate, 1, NULL);
  if (*detail) goto done;
  out.origin_ns = origin + delay;
  out.keep_going = live;
  out.keep_context = context;
  src = malloc(size);
  if (!src) {
    *detail = "Cannot allocate RealAudio Cook packet.";
    goto done;
  }

  // One block restores overlap and gain. Retain the shared
  // resampler's preroll as well, at the original sample grid.
  size_t begin = 0;
  if (start_ns > out.origin_ns) {
    int64_t delta = start_ns - out.origin_ns;
    uint64_t target = (uint64_t)(delta / NS) * rate + (uint64_t)(delta % NS) * rate / NS;
    uint64_t limit = (uint64_t)(stream->count - 2) * block;
    if (target > limit) target = limit;
    if (target > AAC_PCM_SEEK_PREROLL_SAMPLES + block) {
      begin = 1 + (size_t)((target - AAC_PCM_SEEK_PREROLL_SAMPLES) / block);
      out.restarted = true;
    }
  }
  for (size_t i = begin; i < stream->count; ++i) {
    if (live && !live(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    const struct sound_span* span = &stream->spans[i];
    if (!span->end || span->size != size || span->offset > INT64_MAX ||
        _fseeki64(file, (int64_t)span->offset, SEEK_SET) || fread(src, 1, size, file) != size) {
      *detail = "Cannot read RealAudio Cook packet.";
      goto done;
    }
    if (wuffs_cook__decoder__decode(dec, wuffs_base__make_slice_u8(src, size),
            wuffs_base__make_slice_u8((uint8_t*)pcm, sizeof pcm), i) != block) {
      *detail = "Invalid RealAudio Cook packet.";
      goto done;
    }
    if (i < 2 || i == begin) continue;
    uint64_t position = (uint64_t)(i - 2) * block;
    int64_t offset;
    if (!time_for(position, rate, &offset)) {
      *detail = "RealAudio Cook timestamp out of range.";
      goto done;
    }
    result = aac_pcm_present_s16(&out, pcm, block, position, out.origin_ns + offset,
                                  emit, context, detail);
    if (result != AUDIO_DECODE_COMPLETE) goto done;
    result = AUDIO_DECODE_ERROR;
  }
  result = aac_pcm_finish(&out, emit, context, detail);
done:
  aac_pcm_output_close(&out);
  free(dec);
  free(src);
  return result;
}
