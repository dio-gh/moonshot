// ITU-T H.222.0. The Wuffs packet reader checks framing, PSI and PES
// syntax. Each scan keeps one selected PID, one PES in flight and its
// original file extents. Indexed reads revalidate and compact the span.
#include "transport.h"

#include <stdlib.h>
#include <string.h>
#include "wuffs-mp4.c"
#include "wuffs-aacframe.c"
#include "wuffs-mp3.c"

enum {
  TS_START = 1u << 21,
  TS_RESET = 1u << 26,
  TS_BAD = 1u << 27,
  TS_SPANS = 4 * 1024 * 1024,
  TS_BATCH = 1024,
  TS_PROBE = 4 * 1024 * 1024,
};

static unsigned packet_size(FILE* file) {
  uint8_t bytes[816];
  if (!file || fseek(file, 0, SEEK_SET)) return 0;
  size_t n = fread(bytes, 1, sizeof bytes, file);
  return wuffs_mp4__transport_prefix(wuffs_base__make_slice_u8(bytes, n));
}

bool classic_transport_source(FILE* file) {
  fpos_t pos;
  if (!file || fgetpos(file, &pos)) return false;
  unsigned stride = packet_size(file);
  return !fsetpos(file, &pos) && stride != 0;
}

struct continuity {
  unsigned counter;
  bool seen;
  uint8_t prev[188];
};

static int accept_packet(struct continuity* c, unsigned header, const uint8_t* src) {
  if (header & TS_BAD) return -1;
  if (header & TS_RESET) c->seen = false;
  if ((header & 255) == 188) return 0;
  unsigned next = (header >> 22) & 15;
  if (c->seen && ((c->counter + 1) & 15) != next) {
    if (c->counter == next && !memcmp(c->prev, src, 188)) return 0;
    return -1;
  }
  c->seen = true;
  c->counter = next;
  memcpy(c->prev, src, 188);
  return 1;
}

// Replay one bounded run of transport packets. The cached offsets do
// not authorize reads outside the sample, even after a file change.
static size_t unpack_sample(uint8_t* bytes, size_t span, unsigned pid, unsigned stride, bool require_pts) {
  if (!bytes || !span || span > VP9_PLAY_PACKET_LIMIT || pid < 16 || pid >= 8191 ||
      (stride != 188 && stride != 192 && stride != 204) || span % stride) return 0;
  uint8_t* p = bytes + (stride == 192 ? 4 : 0);
  struct continuity c = {0};
  size_t size = 0;
  for (size_t i = 0; i < span; i += stride) {
    uint32_t h = wuffs_mp4__transport_packet(wuffs_base__make_slice_u8(p + i, 188));
    if (!h) return 0;
    if (((h >> 8) & 8191) != pid) {
      if (!i || i + stride == span) return 0;
      continue;
    }
    int use = accept_packet(&c, h, p + i);
    if (use < 0 || (!use && (!i || i + stride == span))) return 0;
    if (!use) continue;
    if (!!(h & TS_START) != (i == 0)) return 0;
    unsigned skip = h & 255;
    if (skip >= 188 || size + 188 - skip > span) return 0;
    memmove(bytes + size, p + i + skip, 188 - skip);
    size += 188 - skip;
  }
  wuffs_mp4__transport* reader = wuffs_mp4__transport__alloc();
  if (!reader) return 0;
  size_t header = wuffs_mp4__transport__pes_header(reader,
      wuffs_base__make_slice_u8(bytes, size), false);
  bool stamped = wuffs_mp4__transport__pts_plus_one(reader) != 0;
  free(reader);
  if (!header || header >= size || (require_pts && !stamped)) return 0;
  memmove(bytes, bytes + header, size - header);
  return size - header;
}

size_t classic_transport_sample(uint8_t* bytes, size_t span, unsigned pid, unsigned stride) {
  return unpack_sample(bytes, span, pid, stride, true);
}

size_t classic_mpeg_sample(uint8_t* bytes, size_t span, unsigned pid, unsigned stride) {
  return unpack_sample(bytes, span, pid, stride, false);
}

struct scan {
  wuffs_mp4__transport* reader;
  unsigned pid, stride;
  struct continuity continuity;
  uint64_t start, ticks;
  size_t capacity, used;
  uint32_t span;
  uint8_t* data;
  bool timed, found, stopped, audio;
  bool mpeg, probe;
  transport_emit emit;
  void* opaque;
  struct sound_stream* stream;
  struct audio_choices* choices;
  size_t audio_capacity, first;
  uint64_t wanted;
  uint64_t base;
  size_t position, available;
  bool eof, pull;
  const uint8_t* payload;
  size_t length;
  int64_t pts;
  uint8_t prefix[6];
  unsigned prefix_length;
  int64_t prefix_pts;
};

// Map a 33-bit PTS to its closest epoch, allowing B-picture reordering.
static int64_t timestamp(struct scan* s, uint64_t stamp) {
  if (!stamp) return INT64_MIN;
  const uint64_t wrap = UINT64_C(1) << 33;
  uint64_t value = stamp - 1;
  if (!s->timed) {
    s->ticks = value;
    s->timed = true;
  } else {
    uint64_t delta = (value - s->ticks) & (wrap - 1);
    if (delta < wrap / 2) s->ticks += delta;
    else if (wrap - delta <= s->ticks) s->ticks -= wrap - delta;
    else return INT64_MIN;
  }
  if (s->ticks > UINT64_C(90000) * 10000000) return INT64_MIN;
  return (int64_t)((s->ticks / 90000) * 1000000000 + (s->ticks % 90000) * 1000000000 / 90000);
}

static bool audio_format(struct scan* s, uint8_t* bytes, size_t n) {
  wuffs_base__slice_u8 input = wuffs_base__make_slice_u8(bytes, n);
  unsigned tag, rate, channels;
  const wchar_t* codec;
  if (wuffs_mp4__transport__sound_type(s->reader) == 15) {
    static const unsigned rates[] = {96000, 88200, 64000, 48000, 44100, 32000,
        24000, 22050, 16000, 12000, 11025, 8000, 7350};
    wuffs_aacframe__adts_header* h = wuffs_aacframe__adts_header__alloc();
    if (!h) return false;
    bool valid = wuffs_aacframe__adts_header__parse(h, input) != 0;
    unsigned index = wuffs_aacframe__adts_header__rate_index(h);
    channels = wuffs_aacframe__adts_header__channel_configuration(h);
    free(h);
    if (!valid || index >= sizeof rates / sizeof rates[0]) return false;
    rate = rates[index];
    if (channels == 7) channels = 8;
    tag = 0x1600;
    codec = L"AAC";
  } else {
    wuffs_mp3__decoder* d = wuffs_mp3__decoder__alloc();
    if (!d) return false;
    uint32_t word = wuffs_mp3__decoder__header_at(d, input, 0);
    unsigned layer = wuffs_mp3__decoder__header_layer(d, word);
    channels = wuffs_mp3__decoder__header_channels(d, word);
    rate = wuffs_mp3__decoder__header_sample_rate(d, word);
    free(d);
    if (!word || (layer != 2 && layer != 3)) return false;
    tag = layer == 3 ? 0x55 : 0x50;
    codec = layer == 3 ? L"MP3" : L"MP2";
  }
  if (s->choices) {
    s->choices->tracks[0] = (struct audio_choice){
        .id = s->pid, .codec = codec, .channels = channels};
    s->choices->count = 1;
  }
  if (s->stream) {
    s->stream->id = s->pid;
    s->stream->wave_tag = (uint16_t)tag;
    s->stream->channels = (uint16_t)channels;
    s->stream->sample_rate = rate;
  }
  return true;
}

static bool audio_span(struct scan* s, uint64_t pos, uint32_t length) {
  struct sound_stream* t = s->stream;
  if (!t) return true;
  if (t->count == s->audio_capacity) {
    if (t->count >= TS_SPANS) return false;
    size_t n = t->count ? 2 * t->count : 256;
    struct sound_span* p = realloc(t->spans, n * sizeof *p);
    if (!p) return false;
    t->spans = p;
    s->audio_capacity = n;
  }
  t->spans[t->count++] = (struct sound_span){pos, length, false, INT64_MIN};
  return true;
}

static const char* finish_packet(struct scan* s) {
  if (!s->used) return NULL;
  size_t skip = wuffs_mp4__transport__pes_header(s->reader,
      wuffs_base__make_slice_u8(s->data, s->used), s->audio);
  if (!skip || skip >= s->used) return "Invalid transport PES header.";
  uint64_t stamp = wuffs_mp4__transport__pts_plus_one(s->reader);
  if (s->mpeg) {
    s->payload = s->data + skip;
    s->length = s->used - skip;
    s->used = 0;
    return NULL;
  }
  int64_t pts = timestamp(s, stamp);
  if ((stamp || !s->audio) && pts == INT64_MIN) return "Invalid transport timestamp.";
  uint8_t* payload = s->data + skip;
  size_t length = s->used - skip;
  s->used = 0;
  if (!s->audio) {
    s->found = true;
    return s->emit(s->opaque, s->pid, s->stride, s->start, s->span, pts, payload, length);
  }
  if (!s->found) {
    // Audio frames need not begin and end in the same PES. Keep only the
    // incomplete first header (7 bytes for ADTS, 4 for MPEG audio). Once
    // complete, prepend the saved bytes in the consumed PES header space.
    unsigned need = wuffs_mp4__transport__sound_type(s->reader) == 15 ? 7 : 4;
    if (!s->prefix_length) s->prefix_pts = pts;
    if (s->prefix_length + length < need) {
      memcpy(s->prefix + s->prefix_length, payload, length);
      s->prefix_length += (unsigned)length;
    } else {
      if (skip < s->prefix_length) return "Invalid transport PES header.";
      payload -= s->prefix_length;
      length += s->prefix_length;
      memcpy(payload, s->prefix, s->prefix_length);
      if (!audio_format(s, payload, length)) return "Unsupported transport audio format.";
      s->prefix_length = 0;
      s->found = true;
      if (s->pull) pts = s->prefix_pts;
    }
  }
  if (s->pull) {
    if (!s->found) return NULL;
    s->payload = payload;
    s->length = length;
    s->pts = pts;
    return NULL;
  }
  struct sound_stream* t = s->stream;
  if (!t) return NULL;
  // Remove the PES header, which may span more than one TS packet.
  size_t out = s->first;
  for (size_t i = s->first; i < t->count; i++) {
    struct sound_span part = t->spans[i];
    if (part.size <= skip) {
      skip -= part.size;
      continue;
    }
    part.offset += skip;
    part.size -= (uint32_t)skip;
    skip = 0;
    part.pts_ns = pts;
    part.end = i + 1 == t->count;
    t->spans[out++] = part;
  }
  if (skip || out == s->first) return "Invalid transport audio spans.";
  t->count = s->first = out;
  return NULL;
}

static const char* collect(struct scan* s, FILE* file, uint8_t* buffer, vp9_play_continue live,
                           void* context) {
  if (!s->stride) {
    s->stride = packet_size(file);
    if (!s->stride || fseek(file, 0, SEEK_SET)) return "Invalid transport prefix.";
  }
  unsigned lead = s->stride == 192 ? 4 : 0;
  while (!s->eof) {
    if (live && !live(context)) {
      s->stopped = true;
      return "Transport scan stopped.";
    }
    if (s->position == s->available) {
      s->base += s->available;
      s->position = 0;
      s->available = fread(buffer, 1, TS_BATCH * s->stride, file);
      if (ferror(file) || s->available % s->stride) return "Incomplete transport packet.";
      if (!s->available) {
        s->eof = true;
        const char* error = finish_packet(s);
        if (!error && s->prefix_length) return "Incomplete transport audio header.";
        return error;
      }
    }
    uint64_t base = s->base;
    while (s->position < s->available) {
      size_t pos = s->position;
      s->position += s->stride;
      uint8_t* p = buffer + pos + lead;
      wuffs_base__slice_u8 packet = wuffs_base__make_slice_u8(p, 188);
      unsigned h = wuffs_mp4__transport_packet(packet);
      if (!h || !wuffs_mp4__transport__observe(s->reader, h, packet))
        return "Invalid transport packet or program map.";
      if (!s->pid) {
        if (!wuffs_mp4__transport__have_map(s->reader)) {
          if (base + pos >= TS_PROBE) return "Missing transport program map.";
          continue;
        }
        if (s->choices) {
          struct video_choices* tracks = &s->choices->video;
          unsigned preferred = wuffs_mp4__transport__video_pid(s->reader);
          if (!preferred) preferred = wuffs_mp4__transport__mpeg_video_pid(s->reader);
          for (unsigned i = 0; i < VIDEO_CHOICE_LIMIT; ++i) {
            unsigned id = wuffs_mp4__transport__picture_pid(s->reader, i);
            if (!id) break;
            video_choice_add(tracks, id, NULL);
          }
          bool found = false;
          for (unsigned i = 0; i < tracks->count; ++i) {
            if (tracks->tracks[i].id == preferred) {
              tracks->selected = i;
              found = true;
            }
          }
          if (!found) tracks->count = 0;
          s->choices->video_present = found;
        }
        s->pid = s->audio ? wuffs_mp4__transport__audio_pid(s->reader)
                : s->mpeg ? wuffs_mp4__transport__mpeg_video_pid(s->reader)
                          : wuffs_mp4__transport__video_pid(s->reader);
        if (s->probe) return NULL;
        if (!s->pid || (s->wanted && s->pid != s->wanted)) {
          s->eof = true;
          return NULL;
        }
      }
      if (((h >> 8) & 8191) != s->pid) continue;
      if (s->mpeg && (h & TS_START) && s->used) {
        // A retransmission must not end the current PES. Leave a new
        // start unconsumed until the caller has copied the old payload.
        struct continuity look = s->continuity;
        if (!accept_packet(&look, h, p)) continue;
        s->position = pos;
        return finish_packet(s);
      }
      if ((h & TS_RESET) && s->audio && !s->found && (s->prefix_length || s->used))
        return "Interrupted transport audio header.";
      int use = accept_packet(&s->continuity, h, p);
      if (use < 0) return "Transport payload is scrambled, missing or damaged.";
      if (!use) continue;
      if (h & TS_START) {
        const char* error = finish_packet(s);
        if (error) return error;
        s->start = base + pos;
      } else if (!s->used) {
        if (s->audio && (s->found || s->prefix_length))
          return "Extra bytes after a transport audio packet.";
        continue;
      }
      uint64_t span = base + pos + s->stride - s->start;
      unsigned off = h & 255;
      if (off >= 188 || span > VP9_PLAY_PACKET_LIMIT) return "Oversized transport sample.";
      s->span = (uint32_t)span;
      unsigned length = 188 - off;
      if (s->used + length > s->capacity) {
        size_t n = s->capacity ? 2 * s->capacity : 65536;
        if (n > VP9_PLAY_PACKET_LIMIT) return "Oversized transport PES.";
        uint8_t* data = realloc(s->data, n);
        if (!data) return "Cannot allocate transport payload.";
        s->data = data;
        s->capacity = n;
      }
      if (s->audio && !s->pull && !audio_span(s, base + pos + lead + off, length))
        return "Transport audio directory exceeds its limit.";
      memcpy(s->data + s->used, p + off, length);
      s->used += length;
      if (s->audio && s->used >= 6) {
        unsigned extent = wuffs_mp4__transport_audio_extent(
            wuffs_base__make_slice_u8(s->data, s->used));
        if (s->used >= extent) {
          const char* error = finish_packet(s);
          if (error || (s->found && (!s->stream || s->pull))) return error;
        }
      }
    }
  }
  return NULL;
}

struct ts_audio {
  struct scan scan;
  struct sound_stream metadata;
  FILE* file;
  audio_continue live;
  void* context;
  uint8_t buffer[204 * TS_BATCH];
};

void classic_transport_end(struct ts_audio* audio) {
  if (!audio) return;
  free(audio->scan.reader);
  free(audio->scan.data);
  free(audio);
}

struct ts_audio* classic_transport_begin(FILE* file, uint64_t id, audio_continue live,
                                         void* context, const char** detail) {
  *detail = NULL;
  struct ts_audio* audio = calloc(1, sizeof *audio);
  if (!audio || !(audio->scan.reader = wuffs_mp4__transport__alloc())) {
    *detail = "Cannot allocate transport audio scanner.";
    classic_transport_end(audio);
    return NULL;
  }
  audio->scan.stride = packet_size(file);
  if (!audio->scan.stride || fseek(file, 0, SEEK_SET)) {
    *detail = "Invalid transport prefix.";
    classic_transport_end(audio);
    return NULL;
  }
  audio->file = file;
  audio->live = live;
  audio->context = context;
  audio->scan.audio = true;
  audio->scan.pull = true;
  audio->scan.stream = &audio->metadata;
  audio->scan.wanted = id;
  return audio;
}

enum audio_decode_result classic_transport_next(struct ts_audio* audio, struct sound_stream* metadata,
    const uint8_t** data, size_t* length, int64_t* pts_ns, const char** detail) {
  struct scan* s = &audio->scan;
  *data = NULL;
  *length = s->length = 0;
  *pts_ns = INT64_MIN;
  *detail = collect(s, audio->file, audio->buffer, audio->live, audio->context);
  if (s->stopped) return AUDIO_DECODE_STOPPED;
  if (*detail) return AUDIO_DECODE_ERROR;
  if (!s->found) return AUDIO_DECODE_NO_TRACK;
  if (metadata) *metadata = audio->metadata;
  if (s->length) {
    *data = s->payload;
    *length = s->length;
    *pts_ns = s->pts;
  }
  return AUDIO_DECODE_COMPLETE;
}

static void choose_video(wuffs_mp4__transport* reader) {
#ifdef VIEWER_VIDEO_TRACKS
  uint64_t id = viewer_video_request().track;
  // An out-of-range request must not alias a valid PID or the default.
  wuffs_mp4__transport__choose_video(reader, id < 8191 ? (uint32_t)id : 8191);
#else
  (void)reader;
#endif
}

static const char* scan_source(struct scan* s, FILE* file, vp9_play_continue live, void* context) {
  s->reader = wuffs_mp4__transport__alloc();
  if (s->reader && !s->audio) choose_video(s->reader);
  uint8_t* buffer = malloc(204 * TS_BATCH);
  const char* error = s->reader && buffer ? collect(s, file, buffer, live, context)
                                         : "Cannot allocate transport scanner.";
  free(buffer);
  free(s->data);
  free(s->reader);
  return error;
}

const char* classic_transport_video(FILE* file, transport_emit emit, void* context,
                                   vp9_play_continue live, void* opaque) {
  struct scan s = {.emit = emit, .opaque = context};
  const char* error = scan_source(&s, file, live, opaque);
  return error ? error : s.found ? NULL : "No AVC access units in this transport stream.";
}

bool classic_transport_mpeg_source(FILE* file) {
  fpos_t pos;
  if (!file || fgetpos(file, &pos)) return false;
  struct scan s = {.mpeg = true, .probe = true};
  bool ok = packet_size(file) && !scan_source(&s, file, NULL, NULL) && s.pid;
  return !fsetpos(file, &pos) && ok;
}

struct ts_video {
  struct scan scan;
  FILE* file;
  vp9_play_continue live;
  void* context;
  uint8_t buffer[204 * TS_BATCH];
};

struct ts_video* classic_mpeg_begin(FILE* file, vp9_play_continue live, void* context) {
  struct ts_video* v = calloc(1, sizeof *v);
  if (!v) return NULL;
  v->scan.reader = wuffs_mp4__transport__alloc();
  if (!v->scan.reader) {
    free(v);
    return NULL;
  }
  v->scan.mpeg = true;
  choose_video(v->scan.reader);
  v->file = file;
  v->live = live;
  v->context = context;
  return v;
}

void classic_mpeg_end(struct ts_video* v) {
  if (!v) return;
  free(v->scan.reader);
  free(v->scan.data);
  free(v);
}

const char* classic_mpeg_next(struct ts_video* v, uint64_t* pos, uint32_t* span, uint64_t* stamp,
    unsigned* pid, unsigned* stride, const uint8_t** bytes, uint32_t* length) {
  struct scan* s = &v->scan;
  *length = 0;
  s->length = 0;
  const char* error = collect(s, v->file, v->buffer, v->live, v->context);
  if (error || !s->length) return error;
  *pos = s->start;
  *span = s->span;
  *stamp = wuffs_mp4__transport__pts_plus_one(s->reader);
  *pid = s->pid;
  *stride = s->stride;
  *bytes = s->payload;
  *length = (uint32_t)s->length;
  return NULL;
}

enum audio_decode_result classic_transport_audio(FILE* file, uint64_t id,
    struct sound_stream* stream, struct audio_choices* choices, audio_continue live,
    void* context, const char** detail) {
  if (stream) *stream = (struct sound_stream){0};
  if (choices) *choices = (struct audio_choices){0};
  struct scan s = {.audio = true, .stream = stream, .choices = choices, .wanted = id};
  *detail = scan_source(&s, file, live, context);
  if (*detail && stream) {
    free(stream->spans);
    *stream = (struct sound_stream){0};
  }
  if (s.stopped) return AUDIO_DECODE_STOPPED;
  if (*detail) return AUDIO_DECODE_ERROR;
  return s.found ? AUDIO_DECODE_COMPLETE : AUDIO_DECODE_NO_TRACK;
}
