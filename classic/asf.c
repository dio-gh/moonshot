// Seekable ASF file adapter. The Wuffs reader delimits all objects and
// payloads. Retain checked file spans so an index can reassemble each
// coded picture independently of the surrounding packets and streams.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__ASF
#include "wuffs-asf.c"
#include "container.h"
#include "sound.h"
#include "../avi/avi.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define asf_seek _fseeki64
#define asf_tell _ftelli64
#else
#define asf_seek fseeko
#define asf_tell ftello
#endif

#define ASF(name) wuffs_asf__decoder__##name
typedef wuffs_asf__decoder parser;
typedef wuffs_base__slice_u8 bytes;

enum { MAX_HEADER = 16 * 1024 * 1024, MAX_PACKET = 1024 * 1024, MAX_SPANS = 8 * 1024 * 1024 };

struct movie {
  parser decoder;
  uint8_t* header;
  size_t header_size;
  uint64_t data_size;
  uint32_t stream;
  int64_t shift;
  bool (*live)(void*);
  void* context;
  bool canceled;
};

struct span_list {
  struct sound_span* spans;
  size_t count, capacity;
};

static bool running(struct movie* m) {
  if (m->live && !m->live(m->context)) m->canceled = true;
  return !m->canceled;
}

static uint64_t header_size(FILE* file, parser* d) {
  uint8_t buf[30];
  if (ASF(initialize)(d, sizeof(*d), WUFFS_VERSION, 0).repr || asf_seek(file, 0, SEEK_SET) ||
      fread(buf, 1, sizeof buf, file) != sizeof buf) return 0;
  return ASF(header_size)(d, wuffs_base__make_slice_u8(buf, sizeof buf));
}

bool classic_asf_source(FILE* file) {
  parser d;
  fpos_t pos;
  if (!file || fgetpos(file, &pos)) return false;
  uint64_t n = header_size(file, &d);
  return !fsetpos(file, &pos) && n >= 30;
}

static bool open_movie(struct movie* m, FILE* file) {
  parser* d = &m->decoder;
  if (!file || !running(m)) return false;
  uint64_t n = header_size(file, d);
  if (n < 30 || n > MAX_HEADER || asf_seek(file, 0, SEEK_END)) return false;
  int64_t end = asf_tell(file);
  m->header_size = (size_t)n + 50;
  if (end < 0 || (uint64_t)end < m->header_size || asf_seek(file, 0, SEEK_SET)) return false;
  m->header = malloc(m->header_size);
  if (!m->header || fread(m->header, 1, m->header_size, file) != m->header_size ||
      !ASF(open)(d, wuffs_base__make_slice_u8(m->header, m->header_size)) ||
      !ASF(packet_size)(d) || ASF(packet_size)(d) > MAX_PACKET) return false;
  m->data_size = (uint64_t)end - m->header_size;
  if (m->data_size > ASF(data_size)(d)) m->data_size = ASF(data_size)(d);
  return running(m);
}

static bool describe(struct movie* m, uint32_t id, avi_track* track, bool video) {
  parser* d = &m->decoder;
  uint64_t pos = ASF(format_offset)(d, id);
  size_t size = ASF(format_size)(d, id);
  if (pos > m->header_size || size > m->header_size - pos) return false;
  uint8_t* src = m->header + pos;
  if (video) {
    if (!avi_vfw_header(track, src, size)) return false;
    track->extra = src + 40;
#ifdef WUFFS_VIEWER_VC1
    if (track->fourcc == MP4_TAG('W','M','V','1') || track->fourcc == MP4_TAG('W','M','V','2') ||
        track->fourcc == MP4_TAG('W','M','V','3') || track->fourcc == MP4_TAG('W','V','C','1'))
      track->codec = CLASSIC_VC1;
#endif
  } else {
    if (!avi_wave_header(track, src, size)) return false;
    if (track->extra_size) track->extra = src + 18;
  }
  return true;
}

static bool select_stream(struct movie* m, uint32_t id, const avi_track* t,
                          uint8_t** extra, size_t* length) {
  // Stream offset in 100 ns units, preroll in ms. Leave room for a
  // full 32-bit sample timestamp in the positive direction.
  uint64_t offset = ASF(time_offset)(&m->decoder, id);
  uint64_t preroll = ASF(preroll)(&m->decoder);
  if (offset > (INT64_MAX - UINT32_MAX * UINT64_C(1000000)) / 100 ||
      preroll > INT64_MAX / 1000000) return false;
  m->stream = id;
  m->shift = (int64_t)(offset * 100) - (int64_t)(preroll * 1000000);
  if (t->extra_size) {
    *extra = malloc(t->extra_size);
    if (!*extra) return false;
    memcpy(*extra, t->extra, t->extra_size);
    *length = t->extra_size;
  }
  return true;
}

static bool append(struct span_list* list, struct sound_span span) {
  if (list->count == list->capacity) {
    size_t n = list->capacity ? 2 * list->capacity : 256;
    if (n > MAX_SPANS) return false;
    struct sound_span* spans = realloc(list->spans, n * sizeof(*spans));
    if (!spans) return false;
    list->spans = spans;
    list->capacity = n;
  }
  list->spans[list->count++] = span;
  return true;
}

bool classic_asf_read(FILE* file, const struct classic_track* track, uint64_t bookmark,
                      uint8_t* data, size_t size) {
  const struct span_list* list = track ? track->container : NULL;
  if (!list || !file || !data || !size || bookmark >= list->count ||
      (bookmark && !list->spans[bookmark - 1].end)) return false;
  for (size_t i = (size_t)bookmark; i < list->count; ++i) {
    const struct sound_span* span = &list->spans[i];
    if (span->size > size || asf_seek(file, (int64_t)span->offset, SEEK_SET) ||
        fread(data, 1, span->size, file) != span->size) return false;
    data += span->size;
    size -= span->size;
    if (span->end) return !size;
  }
  return false;
}

void classic_asf_release(struct classic_track* track) {
  struct span_list* list = track ? track->container : NULL;
  if (list) {
    free(list->spans);
    free(list);
    track->container = NULL;
  }
}

// Require consecutive fragments of a single media object. The first
// fragment fixes the timestamp, key flag and final allocation size.
static bool scan(struct movie* m, FILE* file, struct span_list* list,
                 classic_packet_fn packet, uint64_t duration) {
  parser* d = &m->decoder;
  uint32_t step = ASF(packet_size)(d);
  uint8_t* input = malloc(step);
  uint8_t* frame = NULL;
  size_t capacity = 0;
  bool ok = false;
  struct classic_sample s = {0};
  uint32_t number = 0, used = 0;
  if (!input) return false;
  bytes src = wuffs_base__make_slice_u8(input, step);
  for (uint64_t at = 0; at + step <= m->data_size; at += step) {
    if (!running(m) || fread(input, 1, step, file) != step) goto done;
    // Lost fixed packet framing. Keep only the validated prefix, as for
    // truncation. A byte search here can rediscover repeated portions
    // of damaged files, including stale non-key video fragments.
    if (!ASF(packet)(d, src)) break;
    for (;;) {
      uint32_t status = ASF(next_payload)(d, src);
      if (status == WUFFS_ASF__END) break;
      if (status != WUFFS_ASF__PAYLOAD) goto done;
      if (ASF(stream)(d) != m->stream) continue;
      uint64_t pos = ASF(position)(d);
      uint32_t size = ASF(length)(d);
      uint32_t offset = ASF(fragment_offset)(d);
      uint32_t object = ASF(object_size)(d);
      if (!size || pos > step || size > step - pos) goto done;
      uint64_t absolute = m->header_size + at + pos;
      if (!offset) {
        if (used || !object || object > VP9_PLAY_PACKET_LIMIT) goto done;
        if (packet && object > capacity) {
          uint8_t* grown = realloc(frame, object);
          if (!grown) goto done;
          frame = grown;
          capacity = object;
        }
        number = ASF(object_number)(d);
        s = (struct classic_sample){
            .offset = absolute, .size = object, .data = frame, .key = ASF(key)(d) != 0,
            .pts_ns = m->shift + (int64_t)ASF(timestamp)(d) * 1000000,
            .duration_ns = duration, .bookmark = list->count,
        };
        // A final delayed reference has no following decode slot. If
        // AverageTimePerFrame is absent, use the last observed spacing.
        if (packet && !duration && list->count) {
          int64_t previous = list->spans[list->count - 1].pts_ns;
          if (s.pts_ns > previous) s.duration_ns = (uint64_t)s.pts_ns - (uint64_t)previous;
        }
      }
      if (number != ASF(object_number)(d) || used != offset || (object && object != s.size) ||
          size > s.size - used) goto done;
      if (packet) memcpy(frame + used, input + pos, size);
      used += size;
      if (!append(list, (struct sound_span){absolute, size, used == s.size, s.pts_ns})) goto done;
      if (used == s.size) {
        used = 0;
        if (packet && !packet(m->context, &s)) {
          ok = true;
          goto done;
        }
      }
    }
  }
  // A file truncated in the last object still has a playable prefix.
  if (used) list->count = (size_t)s.bookmark;
  ok = list->count != 0;
done:
  free(input);
  free(frame);
  return ok;
}

enum vp9_video_result classic_asf_extract(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  struct movie m = {.live = live, .context = context};
  parser* d = &m.decoder;
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  if (!track || !open_movie(&m, file)) goto done;
  result = VP9_VIDEO_NO_TRACK;
  for (uint32_t i = 0; i < ASF(stream_count)(d); ++i) {
    uint32_t id = ASF(stream_number)(d, i);
    if (ASF(kind)(d, id) != WUFFS_ASF__VIDEO || !viewer_video_accept(id)) continue;
    result = VP9_VIDEO_UNSUPPORTED;
    avi_track t = {0};
    if (!describe(&m, id, &t, true) || !t.codec || !vp9_play_valid_dimensions(t.width, t.height))
      continue;
    result = VP9_VIDEO_ERROR;
    if (!select_stream(&m, id, &t, &track->extra, &track->extra_len)) break;
    track->codec = (enum classic_kind)t.codec;
    track->fourcc = t.fourcc;
    track->width = t.width;
    track->height = t.height;
    track->indirect = true;
    // ASF carries decoding times for reordered VC-1. Let the picture
    // inspector decide whether the sequence actually delays anchors.
    track->decode_times = t.codec == CLASSIC_VC1;
    uint64_t duration = ASF(frame_time)(d, id);
    if (duration <= INT64_MAX / 100) track->default_duration_ns = duration * 100;
    if (packet) {
      track->container = calloc(1, sizeof(struct span_list));
      if (!track->container || !scan(&m, file, track->container, packet, track->default_duration_ns))
        break;
    }
    result = VP9_VIDEO_COMPLETE;
    break;
  }
done:
  free(m.header);
  if (detail && result == VP9_VIDEO_ERROR && !m.canceled) *detail = "Invalid or unsupported ASF video data.";
  if (detail && result == VP9_VIDEO_UNSUPPORTED) *detail = "Unsupported ASF video codec.";
  return result;
}

enum audio_decode_result classic_asf_audio(FILE* file, uint64_t requested, struct sound_stream* stream,
    struct audio_choices* choices, audio_continue live, void* context, const char** detail) {
  struct movie m = {.live = live, .context = context};
  parser* d = &m.decoder;
  struct span_list list = {0};
  struct sound_stream sound = {0};
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  if (choices) *choices = (struct audio_choices){0};
  if (!open_movie(&m, file)) goto done;
  for (uint32_t i = 0; i < ASF(stream_count)(d); ++i) {
    uint32_t id = ASF(stream_number)(d, i);
    avi_track t = {0};
    if (choices && ASF(kind)(d, id) == WUFFS_ASF__VIDEO && describe(&m, id, &t, true) &&
        t.codec && vp9_play_valid_dimensions(t.width, t.height)) {
      choices->video_present = true;
      video_choice_add(&choices->video, id, NULL);
    }
    if (ASF(kind)(d, id) != WUFFS_ASF__AUDIO || !describe(&m, id, &t, false)) continue;
    const wchar_t* label = classic_sound_label(t.wave_tag, t.bits, t.channels,
                                               t.block_align, t.sample_rate);
    if (!label || ASF(spread)(d, id) > 1) continue;
    if (choices && choices->count < AUDIO_CHOICE_LIMIT) {
      if (id == requested) choices->selected = choices->count;
      choices->tracks[choices->count++] = (struct audio_choice){
          .id = id, .codec = label, .channels = t.channels, .channel_mask = t.channel_mask};
    }
    if (sound.id || (requested && requested != id)) continue;
    sound = (struct sound_stream){.id = id, .wave_tag = t.wave_tag, .channels = t.channels,
        .bits = t.bits, .block_align = t.block_align, .sample_rate = t.sample_rate,
        .avg_bytes_per_sec = t.avg_bytes_per_sec, .channel_mask = t.channel_mask};
    if (!select_stream(&m, id, &t, &sound.extra, &sound.extra_size)) goto done;
  }
  if (!sound.id) {
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  if (stream) {
    if (!scan(&m, file, &list, NULL, 0)) goto done;
    sound.spans = list.spans;
    sound.count = list.count;
    *stream = sound;
    list.spans = NULL;
    sound.extra = NULL;
  }
  result = AUDIO_DECODE_COMPLETE;
done:
  free(m.header);
  free(list.spans);
  free(sound.extra);
  if (m.canceled) return AUDIO_DECODE_STOPPED;
  if (detail && result == AUDIO_DECODE_ERROR) *detail = "Invalid or unsupported ASF audio data.";
  return result;
}
