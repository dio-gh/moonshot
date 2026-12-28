// Standalone Monkey's Audio. The Wuffs decoder parses the descriptor
// and seek table, restores each independent frame and checks its CRC.
// Only complete, validated frames reach the shared presentation path.
#include "ape-audio.h"
#include "moon-trace.h"

#include <stdlib.h>
#include <string.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__APE
#define WUFFS_NONMONOLITHIC
#include "wuffs-ape.c"
#include "wuffs-aac.c"
#include "aac-pcm.h"

#define D(name) wuffs_ape__decoder__##name
typedef wuffs_ape__decoder decoder;
static const int64_t NS = INT64_C(1000000000);

static wuffs_base__slice_u8 view(void* p, size_t n) {
  return wuffs_base__make_slice_u8(p, n);
}

bool ape_audio_detect(FILE* file) {
  fpos_t saved;
  if (!file || fgetpos(file, &saved) || _fseeki64(file, 0, SEEK_SET)) return false;
  uint8_t bytes[4];
  size_t size = fread(bytes, 1, sizeof bytes, file);
  return !fsetpos(file, &saved) && wuffs_ape__signature(view(bytes, size));
}

struct source {
  decoder* d;
  uint8_t* entries;
  size_t entries_size;
  uint8_t* data;
  size_t capacity;
  int16_t* pcm;
  unsigned rate, channels, block;
  uint32_t count;
  struct aac_pcm_output out;
};

static int64_t timestamp(uint64_t position, unsigned rate) {
  return (int64_t)(position / rate) * NS + (int64_t)(position % rate) * NS / rate;
}

static bool select_frame(struct source* s, uint32_t frame) {
  size_t pos = 4 * (size_t)frame;
  return frame < s->count &&
         D(select_frame)(s->d, view(s->entries + pos, s->entries_size - pos), frame);
}

static enum audio_decode_result run(struct source* s, FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, int64_t* end, const char** detail) {
  if (live && !live(context)) return AUDIO_DECODE_STOPPED;
  if (!file || _fseeki64(file, 0, SEEK_END)) goto read_error;
  int64_t size = _ftelli64(file);
  if (size < 0 || _fseeki64(file, 0, SEEK_SET)) goto read_error;
  uint8_t header[4096];
  size_t n = (uint64_t)size < sizeof header ? (size_t)size : sizeof header;
  if (fread(header, 1, n, file) != n) goto read_error;
  if (!wuffs_ape__signature(view(header, n))) return AUDIO_DECODE_NO_TRACK;
  decoder* d = s->d = D(alloc)();
  if (!d) goto allocation;
  if (!D(header)(d, view(header, n), (uint64_t)size)) goto invalid;
  s->channels = D(channels)(d);
  s->rate = D(rate)(d);
  s->count = D(frames)(d);
  s->block = D(blocks)(d);
  uint64_t duration = D(duration)(d);
  MS_TRACE(AUDIO_APE_TRACK, s->rate, s->channels, s->count, duration);
  if (!s->rate || duration / s->rate >= (uint64_t)(INT64_MAX / NS)) goto invalid;
  s->entries_size = 4 * (size_t)s->count;
  s->entries = malloc(s->entries_size);
  if (!s->entries) goto allocation;
  if (_fseeki64(file, (int64_t)D(seek_table)(d), SEEK_SET) ||
      fread(s->entries, 1, s->entries_size, file) != s->entries_size) goto read_error;
  for (uint32_t i = 0; i < s->count; ++i) {
    if (!(i % 4096) && live && !live(context)) return AUDIO_DECODE_STOPPED;
    if (!select_frame(s, i)) goto invalid;
  }
  if (end) *end = timestamp(duration, s->rate);
  if (!emit) return AUDIO_DECODE_COMPLETE;

  s->pcm = malloc(sizeof(*s->pcm) * s->block * s->channels);
  if (!s->pcm) goto allocation;
  struct aac_downmix_matrix matrix;
  if (s->channels == 2 && !aac_downmix_stereo_matrix(2, 3, &matrix)) goto invalid;
  *detail = aac_pcm_output_open(&s->out, s->rate, s->channels, s->channels == 2 ? &matrix : NULL);
  if (*detail) return AUDIO_DECODE_ERROR;
  s->out.keep_going = live;
  s->out.keep_context = context;
  // Retain the origin and sufficient input history for a phase-exact
  // resampler restart. No preceding entropy or predictor state survives
  // a frame boundary in this format.
  uint32_t resume = 0;
  if (start_ns > 0) {
    uint64_t at = (uint64_t)(start_ns / NS) * s->rate +
                  (uint64_t)(start_ns % NS) * s->rate / (uint64_t)NS;
    if (at > duration) at = duration;
    if (at > AAC_PCM_SEEK_PREROLL_SAMPLES) {
      resume = (uint32_t)((at - AAC_PCM_SEEK_PREROLL_SAMPLES) / s->block);
    }
  }
  MS_TRACE(AUDIO_APE_SEEK, start_ns, resume, s->block, 0);
  for (uint32_t i = 0; i < s->count;) {
    if (live && !live(context)) return AUDIO_DECODE_STOPPED;
    if (!select_frame(s, i)) goto invalid;
    size_t bytes = (size_t)D(size)(d);
    MS_TRACE(AUDIO_APE_PACKET, i, bytes, 0, 0);
    if (bytes > s->capacity) {
      uint8_t* larger = realloc(s->data, bytes);
      if (!larger) goto allocation;
      s->data = larger;
      s->capacity = bytes;
    }
    if (_fseeki64(file, (int64_t)D(offset)(d), SEEK_SET) ||
        fread(s->data, 1, bytes, file) != bytes) goto read_error;
    wuffs_base__slice_u8 frame = view(s->data, bytes);
    if (!D(begin)(d, frame)) goto invalid;
    uint32_t length = D(left)(d);
    for (uint32_t k = 0; k < length;) {
      if (live && !live(context)) return AUDIO_DECODE_STOPPED;
      uint32_t count = length - k > 1024 ? 1024 : length - k;
      if (!D(decode)(d, frame, view(s->pcm + k * s->channels, 2 * count * s->channels), count)) {
        *detail = "Invalid Monkey's Audio frame or checksum.";
        return AUDIO_DECODE_ERROR;
      }
      k += count;
    }
    if (D(left)(d)) goto invalid;
    uint64_t origin = (uint64_t)i * s->block;
    for (uint32_t k = 0; k < length;) {
      if (live && !live(context)) return AUDIO_DECODE_STOPPED;
      uint32_t count = length - k > AAC_PCM_CHUNK ? AAC_PCM_CHUNK : length - k;
      enum audio_decode_result result = aac_pcm_present_s16(
          &s->out, s->pcm + k * s->channels, count, origin + k,
          timestamp(origin + k, s->rate), emit, context, detail);
      if (result != AUDIO_DECODE_COMPLETE) return result;
      k += count;
    }
    ++i;
    uint64_t lead = aac_pcm_resampling(&s->out) ? aac_pcm_restart_lead(s->rate) : 0;
    uint64_t pos = origin + length;
    if (resume > i && pos > lead && (uint64_t)resume * s->block > pos + lead) {
      i = resume;
      resume = 0;
      s->out.active = false;
      s->out.restarted = true;
    }
  }
  return aac_pcm_finish(&s->out, emit, context, detail);

allocation:
  *detail = "Could not allocate Monkey's Audio buffers.";
  return AUDIO_DECODE_ERROR;
invalid:
  *detail = "Invalid or unsupported Monkey's Audio.";
  return AUDIO_DECODE_ERROR;
read_error:
  *detail = "Could not read the Monkey's Audio stream.";
  return AUDIO_DECODE_ERROR;
}

static enum audio_decode_result with_source(FILE* file, int64_t start_ns, audio_emit_pcm emit,
    audio_continue live, void* context, int64_t* end, const char** detail) {
  *detail = NULL;
  struct source s = {0};
  enum audio_decode_result result = run(&s, file, start_ns, emit, live, context, end, detail);
  free(s.d);
  free(s.entries);
  free(s.pcm);
  free(s.data);
  aac_pcm_output_close(&s.out);
  return result;
}

enum audio_decode_result ape_play_native_audio_from(FILE* file, int64_t start_ns,
    audio_emit_pcm emit, audio_continue live, void* context, const char** detail) {
  if (!emit || !detail) return AUDIO_DECODE_ERROR;
  return with_source(file, start_ns, emit, live, context, NULL, detail);
}

enum audio_decode_result ape_play_native_audio(FILE* file, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail) {
  return ape_play_native_audio_from(file, INT64_MIN, emit, live, context, detail);
}

bool ape_scan_native_audio(FILE* file, audio_continue live, void* context,
                           int64_t* first, int64_t* end) {
  const char* detail;
  if (!first || !end ||
      with_source(file, INT64_MIN, NULL, live, context, end, &detail) != AUDIO_DECODE_COMPLETE) {
    return false;
  }
  *first = 0;
  return true;
}
