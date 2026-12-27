#include "bink_audio.h"

#include <stdlib.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__BINKA
#define WUFFS_NONMONOLITHIC
#include "wuffs-binka.c"
#include "wuffs-bink.c"
#include "wuffs-aac.c"
#include "../vp9/viewer/aac-pcm.h"

// Spans have cumulative sample counts as their clock, converted to
// nanoseconds with truncation by the Bink demultiplexer.
static const int64_t NS = INT64_C(1000000000);

static bool time_for(uint64_t samples, uint32_t rate, int64_t* ns) {
  uint64_t sec = samples / rate;
  if (sec >= (uint64_t)(INT64_MAX / NS)) return false;
  *ns = (int64_t)sec * NS + (int64_t)((samples % rate) * NS / rate);
  return true;
}

static uint64_t position_for(int64_t ns, uint32_t rate) {
  return (uint64_t)(ns / NS) * rate + (uint64_t)((ns % NS) * rate + (NS - 1)) / NS;
}

enum audio_decode_result bink_audio(FILE* file, const struct sound_stream* stream,
                                    int64_t start_ns, audio_emit_pcm emit, audio_continue live,
                                    void* context, int64_t* first, int64_t* end,
                                    const char** detail) {
  *detail = NULL;
  if (!stream || !stream->count) return AUDIO_DECODE_NO_TRACK;
  if (stream->wave_tag != 0xB1D0 || !stream->extra || stream->extra_size != 6 ||
      !wuffs_bink__signature(wuffs_base__make_slice_u8(stream->extra, 4))) {
    *detail = "Unsupported Bink audio configuration.";
    return AUDIO_DECODE_ERROR;
  }
  const uint32_t rate = stream->sample_rate;
  const unsigned channels = stream->channels;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct aac_pcm_output out = {0};
  uint8_t* packet = NULL;
  size_t capacity = 0;
  int16_t pcm[1920 * 2];
  wuffs_binka__decoder* dec = wuffs_binka__decoder__alloc();
  if (!dec) {
    *detail = "Cannot allocate Bink audio decoder.";
    goto done;
  }
  uint32_t block = wuffs_binka__decoder__configure(dec, rate, channels);
  if (!block) {
    *detail = "Invalid Bink audio rate or channel count.";
    goto done;
  }
  const unsigned stride = 2 * channels;
  uint64_t position = 0;
  size_t resume = 0;
  bool warming = false;
  if (emit) {
    *detail = aac_pcm_output_open(&out, rate, channels, NULL);
    if (*detail) goto done;
    out.keep_going = live;
    out.keep_context = context;
    // Keep the first packet for the origin. A seek then needs only
    // one previous transform for overlap and the resampler preroll.
    if (start_ns > 0) {
      uint64_t target = position_for(start_ns, rate);
      uint64_t lead = AAC_PCM_SEEK_PREROLL_SAMPLES + block;
      if (target > lead) {
        size_t lo = 0, hi = stream->count;
        while (lo < hi) {
          size_t mid = lo + (hi - lo) / 2;
          int64_t ns = stream->spans[mid].pts_ns;
          if (ns >= 0 && position_for(ns, rate) <= target - lead) lo = mid + 1;
          else hi = mid;
        }
        // Keep a full packet before the target packet, also when the
        // target is beyond the last (possibly short) transform.
        if (lo > 3) resume = lo - 2;
      }
    }
  }
  // A duration scan already has all but the last packet's duration
  // from the checked index. Only read the missing count from disk.
  size_t begin = emit ? 0 : stream->count - 1;
  if (begin) {
    if (stream->spans[begin].pts_ns < 0) goto invalid;
    position = position_for(stream->spans[begin].pts_ns, rate);
  }
  for (size_t i = begin; i < stream->count; ++i) {
    if (i == 1 && resume) {
      i = resume;
      if (stream->spans[i].pts_ns < 0) goto invalid;
      position = position_for(stream->spans[i].pts_ns, rate);
      warming = true;
      out.active = false;
      out.restarted = true;
    }
    if (live && !live(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    const struct sound_span* span = &stream->spans[i];
    int64_t ns;
    if (!span->end || !time_for(position, rate, &ns) || ns != span->pts_ns ||
        span->offset > INT64_MAX || span->size < 8 || span->size > 0x1000000) goto invalid;
    size_t read_size = emit ? span->size : 4;
    if (read_size > capacity) {
      uint8_t* p = realloc(packet, read_size);
      if (!p) {
        *detail = "Cannot allocate Bink audio packet.";
        goto done;
      }
      packet = p;
      capacity = read_size;
    }
    if (_fseeki64(file, (int64_t)span->offset, SEEK_SET) ||
        fread(packet, 1, read_size, file) != read_size) {
      *detail = "Cannot read Bink audio packet.";
      goto done;
    }
    uint32_t bytes = wuffs_bink__audio_bytes(wuffs_base__make_slice_u8(packet, 4));
    if (!bytes || bytes % stride) goto invalid;
    uint32_t frames = bytes / stride;
    // Each block has at least two 29-bit values per channel.
    if (((frames - 1) / block + 1) > (span->size - 4) / (8 * channels)) goto invalid;
    if (!emit) {
      position += frames;
      continue;
    }
    size_t offset = 4;
    while (frames) {
      if (live && !live(context)) {
        result = AUDIO_DECODE_STOPPED;
        goto done;
      }
      uint32_t used = wuffs_binka__decoder__decode(dec,
          wuffs_base__make_slice_u8(packet + offset, span->size - offset),
          wuffs_base__make_slice_u8((uint8_t*)pcm, sizeof pcm));
      if (!used || used > span->size - offset) goto invalid;
      offset += used;
      uint32_t n = frames < block ? frames : block;
      if (!warming) {
        for (uint32_t k = 0; k < n;) {
          uint32_t count = n - k > AAC_PCM_CHUNK ? AAC_PCM_CHUNK : n - k;
          if (!time_for(position + k, rate, &ns)) goto invalid;
          enum audio_decode_result step = aac_pcm_present_s16(
              &out, pcm + k * channels, count, position + k, ns, emit, context, detail);
          if (step != AUDIO_DECODE_COMPLETE) {
            result = step;
            goto done;
          }
          k += count;
        }
      }
      warming = false;
      position += n;
      frames -= n;
    }
    if (offset != span->size) goto invalid;
  }
  if (emit) {
    result = aac_pcm_finish(&out, emit, context, detail);
  } else {
    *first = 0;
    if (!time_for(position, rate, end)) goto invalid;
    result = AUDIO_DECODE_COMPLETE;
  }
  goto done;
invalid:
  *detail = "Invalid Bink audio packet or sample count.";
done:
  aac_pcm_output_close(&out);
  free(dec);
  free(packet);
  return result;
}
