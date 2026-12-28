// Standalone ATSC A/52 syncframes. The Wuffs frame header reader groups
// dependent substreams and supplies the access unit's size and duration.
// Decoding and presentation use the same path as AC-3 in Matroska and MP4.
#include "ac3-audio.h"
#include "moon-trace.h"

#include <stdlib.h>
#include <string.h>

#define WUFFS_NONMONOLITHIC
#include "wuffs-ac3.c"
#include "wuffs-aac.c"
#include "aac-pcm.h"
#include "ac3-pcm.h"

#define H(name) wuffs_ac3__frame_header__##name
enum {
  // At most eight 4096-byte syncframes in the header reader's unit.
  LOOKAHEAD = 8 * 4096 + 17,
  WINDOW = 256 * 1024,
};
static const int64_t NS = INT64_C(1000000000);

static bool independent(wuffs_ac3__frame_header* h) {
  return H(stream_type)(h) != 1 && !H(substream_id)(h);
}

unsigned ac3_audio_kind(FILE* file) {
  fpos_t pos;
  if (!file || fgetpos(file, &pos) || _fseeki64(file, 0, SEEK_SET)) return 0;
  uint8_t bytes[32];
  size_t n = fread(bytes, 1, sizeof bytes, file);
  if (fsetpos(file, &pos)) return 0;
  wuffs_ac3__frame_header* h = H(alloc)();
  unsigned kind = 0;
  if (h && !H(parse)(h, wuffs_base__make_slice_u8(bytes, n)).repr && independent(h))
    kind = H(bitstream_id)(h) <= 10 ? 1 : 2;
  free(h);
  return kind;
}

bool ac3_audio_detect(FILE* file) {
  return ac3_audio_kind(file) != 0;
}

struct source {
  uint64_t size, offset, base, position;
  uint32_t rate;
  size_t used;
  uint8_t buffer[WINDOW];
  wuffs_ac3__frame_header* header;
  struct ac3_pcm_decoder audio;
  struct aac_pcm_output out;
};

static const uint8_t* read_unit(struct source* s, FILE* file, size_t* length) {
  uint64_t remaining = s->size - s->offset;
  size_t need = remaining < LOOKAHEAD ? (size_t)remaining : LOOKAHEAD;
  if (s->offset < s->base || s->offset + need > s->base + s->used) {
    size_t read = remaining < WINDOW ? (size_t)remaining : WINDOW;
    if (_fseeki64(file, (int64_t)s->offset, SEEK_SET) ||
        fread(s->buffer, 1, read, file) != read) return NULL;
    s->used = read;
    s->base = s->offset;
  }
  uint8_t* p = s->buffer + (size_t)(s->offset - s->base);
  if (H(probe_unit)(s->header, wuffs_base__make_slice_u8(p, need)).repr ||
      !independent(s->header)) return NULL;
  *length = H(unit_size)(s->header);
  return *length && *length <= need ? p : NULL;
}

static bool time_at(uint64_t samples, uint32_t rate, int64_t* time) {
  if (!rate || samples / rate >= (uint64_t)(INT64_MAX / NS)) return false;
  *time = (int64_t)(samples / rate) * NS + (int64_t)(samples % rate) * NS / rate;
  return true;
}

static enum audio_decode_result present(struct source* s, audio_emit_pcm emit, void* context,
                                        const char** detail) {
  for (uint32_t k = 0; k < s->audio.samples;) {
    uint32_t count = s->audio.samples - k;
    if (count > AAC_PCM_CHUNK) count = AAC_PCM_CHUNK;
    int64_t pts;
    if (!time_at(s->position + k, s->rate, &pts)) {
      *detail = "AC-3 exceeds the playback clock.";
      return AUDIO_DECODE_ERROR;
    }
    enum audio_decode_result result = aac_pcm_present(
        &s->out, s->audio.words, k, count, s->position + k, pts, emit, context, detail);
    if (result != AUDIO_DECODE_COMPLETE) return result;
    k += count;
  }
  return AUDIO_DECODE_COMPLETE;
}

static enum audio_decode_result run(struct source* s, FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, int64_t* end, const char** detail) {
  if (live && !live(context)) return AUDIO_DECODE_STOPPED;
  if (!file || _fseeki64(file, 0, SEEK_END)) goto read_error;
  int64_t size = _ftelli64(file);
  if (size < 0) goto read_error;
  if (!size) return AUDIO_DECODE_NO_TRACK;
  s->size = (uint64_t)size;
  s->header = H(alloc)();
  if (!s->header) {
    *detail = "Could not allocate the AC-3 header reader.";
    return AUDIO_DECODE_ERROR;
  }
  struct audio_seek_history* history = NULL;
  if (emit) {
    *detail = ac3_pcm_open(&s->audio);
    if (*detail) return AUDIO_DECODE_ERROR;
    history = audio_seek_history_open(file, AUDIO_POINT_AC3_RAW, 0, sizeof__wuffs_ac3__decoder());
  }
  uint64_t threshold = 0;
  MS_TRACE(AUDIO_AC3_RAW, start_ns, size, emit != NULL, history != NULL);
  bool skipped = false;
  int64_t duration = 0;
  while (s->offset < s->size) {
    if (live && !live(context)) return AUDIO_DECODE_STOPPED;
    size_t length;
    const uint8_t* data = read_unit(s, file, &length);
    if (!data) {
      *detail = "Invalid or incomplete AC-3 syncframe.";
      return AUDIO_DECODE_ERROR;
    }
    uint32_t rate = H(sample_rate)(s->header), frames = H(blocks)(s->header) * 256;
    MS_TRACE(AUDIO_AC3_FRAME, s->offset, length, rate, frames);
    bool first = !s->position;
    if (first) s->rate = rate;
    if (!rate || s->rate != rate || !frames || !time_at(s->position + frames, rate, &duration)) {
      *detail = "Invalid or changing AC-3 clock.";
      return AUDIO_DECODE_ERROR;
    }
    if (emit) {
      bool discard = !first && s->position + frames <= threshold;
      *detail = ac3_pcm_packet(&s->audio, data, length, discard);
      if (*detail) return AUDIO_DECODE_ERROR;
      if (s->audio.samples != frames || s->audio.rate != rate) {
        *detail = "The AC-3 decoder and syncframe header disagree.";
        return AUDIO_DECODE_ERROR;
      }
      if (first) {
        struct aac_downmix_matrix matrix;
        unsigned channels = s->audio.channels;
        if (channels > 1 && !aac_downmix_stereo_matrix(channels, s->audio.mask, &matrix)) {
          *detail = "Unsupported AC-3 channel layout.";
          return AUDIO_DECODE_ERROR;
        }
        *detail = aac_pcm_output_open(&s->out, rate, channels, channels > 1 ? &matrix : NULL);
        if (*detail) return AUDIO_DECODE_ERROR;
        if (start_ns > 0) {
          uint64_t sample = (uint64_t)(start_ns / NS) * rate +
                            (uint64_t)(start_ns % NS) * rate / NS;
          if (sample > AAC_PCM_SEEK_PREROLL_SAMPLES) threshold = sample - AAC_PCM_SEEK_PREROLL_SAMPLES;
        }
      }
      if (!discard) {
        if (skipped) {
          s->out.active = false;
          s->out.restarted = true;
          skipped = false;
        }
        enum audio_decode_result step = present(s, emit, context, detail);
        if (step != AUDIO_DECODE_COMPLETE) return step;
      } else {
        skipped = true;
      }
    }
    s->offset += length;
    s->position += frames;
    if (history) {
      // The decoder carries dither and overlap history across syncframes.
      // Resume only from a completed decode on this pinned file. A missing
      // checkpoint costs replay, never newly seeded dither at a seek.
      struct audio_seek_point p = {.offset = s->offset, .position = s->position, .ready_ns = duration};
      audio_seek_save(history, p, s->audio.decoder);
      if (first && threshold && time_at(threshold, rate, &p.ready_ns) &&
          audio_seek_resume(history, &p, s->audio.decoder)) {
        MS_TRACE(AUDIO_AC3_JUMP, s->offset, p.offset, p.position, p.ready_ns);
        s->position = p.position;
        s->offset = p.offset;
        skipped = true;
      }
    }
  }
  if (end) *end = duration;
  return emit && !skipped ? aac_pcm_finish(&s->out, emit, context, detail) : AUDIO_DECODE_COMPLETE;

read_error:
  *detail = "Could not read the AC-3 stream.";
  return AUDIO_DECODE_ERROR;
}

static enum audio_decode_result with_source(FILE* file, int64_t start_ns, audio_emit_pcm emit,
    audio_continue live, void* context, int64_t* end, const char** detail) {
  *detail = NULL;
  struct source* s = calloc(1, sizeof(*s));
  if (!s) {
    *detail = "Could not allocate the AC-3 source.";
    return AUDIO_DECODE_ERROR;
  }
  enum audio_decode_result result = run(s, file, start_ns, emit, live, context, end, detail);
  free(s->header);
  ac3_pcm_close(&s->audio);
  aac_pcm_output_close(&s->out);
  free(s);
  return result;
}

enum audio_decode_result ac3_play_native_audio_from(FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, const char** detail) {
  if (!emit || !detail) return AUDIO_DECODE_ERROR;
  return with_source(file, start_ns, emit, live, context, NULL, detail);
}

enum audio_decode_result ac3_play_native_audio(FILE* file, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail) {
  return ac3_play_native_audio_from(file, INT64_MIN, emit, live, context, detail);
}

bool ac3_scan_native_audio(FILE* file, audio_continue live, void* context,
                           int64_t* first, int64_t* end) {
  const char* detail;
  if (!first || !end ||
      with_source(file, INT64_MIN, NULL, live, context, end, &detail) != AUDIO_DECODE_COMPLETE) {
    return false;
  }
  *first = 0;
  return true;
}
