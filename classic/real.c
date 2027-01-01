// RealMedia local files. Limit packet selection to the first DATA
// section. An adaptive file can describe multiple bitrates of the same
// content. Choose a physical stream actually present in this section,
// without following links, evaluating rules or combining variants.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__REAL
#include "wuffs-real.c"
#include "container.h"
#include "sound.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define rm_seek _fseeki64
#define rm_tell _ftelli64
#else
#define rm_seek fseeko
#define rm_tell ftello
#endif

#define RM(name) wuffs_real__decoder__##name
typedef wuffs_real__decoder parser;
typedef wuffs_base__slice_u8 bytes;

enum {
  MAX_STREAMS = 64, MAX_EXTRA = 256, MAX_SLICES = 256,
  MAX_PACKETS = 4 * 1024 * 1024, MAX_HEADER = 16 * 1024 * 1024,
};

struct stream {
  uint32_t number, rate;
  uint32_t width, height, fps;
  uint32_t sample_rate, channels, samples, block, rows, row_length;
  uint32_t length;
  uint8_t extra[MAX_EXTRA];
};

struct movie {
  FILE* file;
  bool (*live)(void*);
  void* context;
  parser d;
  struct stream streams[MAX_STREAMS];
  uint32_t count;
  uint64_t position, end;
  uint32_t remaining;
  struct stream* selected;
  bytes payload;
  bool canceled;
  uint8_t buffer[65536];
};

static bool running(struct movie* m) {
  if (m->live && !m->live(m->context)) m->canceled = true;
  return !m->canceled;
}

static bool signature(FILE* file, parser* d) {
  uint8_t b[10];
  return file && !rm_seek(file, 0, SEEK_SET) &&
      !RM(initialize)(d, sizeof(*d), WUFFS_VERSION, 0).repr &&
      fread(b, 1, sizeof b, file) == sizeof b &&
      RM(object_header)(d, wuffs_base__make_slice_u8(b, sizeof b)) &&
      RM(object_id)(d) == MP4_TAG('.','R','M','F') && RM(object_size)(d) >= 18;
}

bool classic_real_source(FILE* file) {
  fpos_t pos;
  parser d;
  if (!file || fgetpos(file, &pos)) return false;
  bool ok = signature(file, &d);
  return !fsetpos(file, &pos) && ok;
}

static bool remember(struct movie* m, uint32_t kind, size_t size) {
  parser* d = &m->d;
  uint32_t offset = RM(extra)(d), length = RM(extra_length)(d);
  if (!length || length > MAX_EXTRA || offset > size || length > size - offset) return true;
  struct stream s = {.number = RM(stream)(d), .rate = RM(rate)(d), .length = length};
  if (kind == WUFFS_REAL__RV20) {
    s.width = RM(width)(d);
    s.height = RM(height)(d);
    s.fps = RM(fps)(d);
    if (!vp9_play_valid_dimensions(s.width, s.height)) return true;
  } else {
    s.sample_rate = RM(audio_rate)(d);
    s.channels = RM(channels)(d);
    s.samples = RM(samples)(d);
    s.block = RM(block_size)(d);
    s.rows = RM(rows)(d);
    s.row_length = RM(row_length)(d);
    if (!s.sample_rate || !s.channels || s.channels > 2 || !s.block || !s.rows ||
        s.rows > 128 || !s.row_length || s.row_length % s.block ||
        s.row_length / s.block > 128) return true;
  }
  if (m->count >= MAX_STREAMS) return false;
  for (uint32_t i = 0; i < m->count; ++i) {
    if (m->streams[i].number == s.number) return false;
  }
  memcpy(s.extra, m->buffer + offset, length);
  m->streams[m->count++] = s;
  return true;
}

static bool open_movie(struct movie* m, uint32_t kind) {
  FILE* f = m->file;
  parser* d = &m->d;
  if (!running(m) || !signature(f, d) || rm_seek(f, 0, SEEK_END)) return false;
  int64_t end = rm_tell(f);
  if (end < 0) return false;
  uint64_t at = RM(object_size)(d);
  for (unsigned i = 0; i < 512 && at <= MAX_HEADER && at + 10 <= (uint64_t)end; ++i) {
    uint8_t* b = m->buffer;
    if (!running(m) || rm_seek(f, (int64_t)at, SEEK_SET) || fread(b, 1, 10, f) != 10 ||
        !RM(object_header)(d, wuffs_base__make_slice_u8(b, 10))) return false;
    uint32_t n = RM(object_size)(d);
    uint32_t id = RM(object_id)(d);
    if (id == MP4_TAG('D','A','T','A')) {
      if (n < 18 || fread(b + 10, 1, 8, f) != 8 ||
          !RM(data_header)(d, wuffs_base__make_slice_u8(b, 18))) return false;
      m->remaining = RM(packets)(d);
      // Some muxers include the object header twice in this count.
      // Independently bound every packet by both the object and file.
      m->position = at + 18;
      m->end = at + n < (uint64_t)end ? at + n : (uint64_t)end;
      return m->remaining && m->remaining <= MAX_PACKETS;
    }
    if (at + n > (uint64_t)end) return false;
    if (id == MP4_TAG('M','D','P','R') && n <= sizeof m->buffer) {
      if (fread(b + 10, 1, n - 10, f) != n - 10) return false;
      if (RM(descriptor)(d, wuffs_base__make_slice_u8(b, n)) == kind &&
          !remember(m, kind, n)) return false;
    }
    at += n;
  }
  return false;
}

// Keep the FILE at the next packet. Return 1 with a bounded payload,
// zero at the end of the declared packet count, or -1 on failure.
static int next(struct movie* m, uint64_t requested) {
  while (m->count && m->remaining) {
    parser* d = &m->d;
    uint8_t* b = m->buffer;
    if (!running(m) || m->position + 12 > m->end || fread(b, 1, 12, m->file) != 12) return -1;
    uint32_t n = RM(packet)(d, wuffs_base__make_slice_u8(b, 12));
    uint32_t header = RM(packet_header)(d);
    if (n <= header || header < 12 || m->position + n > m->end ||
        fread(b + 12, 1, n - 12, m->file) != n - 12) return -1;
    m->remaining--;
    m->position += n;
    uint32_t id = RM(stream)(d);
    if (!m->selected && (!requested || requested == id + 1)) {
      for (uint32_t i = 0; i < m->count; ++i) {
        if (m->streams[i].number == id) {
          m->selected = &m->streams[i];
          break;
        }
      }
    }
    if (m->selected && m->selected->number == id) {
      m->payload = wuffs_base__make_slice_u8(b + header, n - header);
      return 1;
    }
  }
  return 0;
}

struct slice {
  uint64_t offset;
  uint32_t length;
  bool last;
};

struct index {
  struct slice* slices;
  size_t count, capacity;
};

static bool append(struct index* idx, struct slice s) {
  if (idx->count == idx->capacity) {
    size_t n = idx->capacity ? 2 * idx->capacity : 256;
    if (n > MAX_PACKETS) return false;
    struct slice* p = realloc(idx->slices, n * sizeof(*p));
    if (!p) return false;
    idx->slices = p;
    idx->capacity = n;
  }
  idx->slices[idx->count++] = s;
  return true;
}

void classic_real_release(struct classic_track* track) {
  struct index* idx = track ? track->container : NULL;
  if (idx) {
    free(idx->slices);
    free(idx);
    track->container = NULL;
  }
}

// Assemble the same packet-local table during extraction and random
// access. The decoder sees a frame with its slice boundaries intact.
static bool assemble(parser* d, FILE* f, const struct index* idx, uint64_t first,
                     uint8_t* data, size_t size) {
  if (!idx || first >= idx->count || !data || size > VP9_PLAY_PACKET_LIMIT ||
      (first && !idx->slices[first - 1].last)) return false;
  const struct slice* s = idx->slices + first;
  uint32_t count = 0;
  size_t length = 0;
  do {
    if (count == MAX_SLICES || first + count >= idx->count) return false;
    length += s[count].length;
  } while (!s[count++].last);
  size_t header = 1 + 8 * count;
  if (size != length + header) return false;
  if (!f) memmove(data + header, data, length);
  uint32_t at = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (!RM(write_slice)(d, wuffs_base__make_slice_u8(data, header), count, i, at)) return false;
    if (f && (rm_seek(f, (int64_t)s[i].offset, SEEK_SET) ||
        fread(data + header + at, 1, s[i].length, f) != s[i].length)) return false;
    at += s[i].length;
  }
  return true;
}

bool classic_real_read(FILE* file, const struct classic_track* track, uint64_t bookmark,
                       uint8_t* data, size_t size) {
  parser d;
  return file && track && !RM(initialize)(&d, sizeof d, WUFFS_VERSION, 0).repr &&
      assemble(&d, file, track->container, bookmark, data, size);
}

static bool frames(struct movie* m, struct classic_track* track, classic_packet_fn packet) {
  parser* d = &m->d;
  struct index* idx = track->container;
  struct classic_sample sample = {0};
  uint8_t* frame = NULL;
  uint32_t total = 0, used = 0, number = 0;
  size_t capacity = 0;
  int step;
  bool ok = false;
  do {
    bytes payload = m->payload;
    while (payload.len) {
      if (!RM(fragment)(d, payload)) goto done;
      uint32_t header = RM(slice_header)(d);
      uint32_t size = RM(slice_size)(d);
      bool last = RM(last)(d) != 0;
      if (!size || header > payload.len || size > payload.len - header) goto done;
      uint64_t pos = m->position - payload.len + header;
      if (!used) {
        total = RM(frame_size)(d);
        number = RM(sequence)(d);
        if (!total || total > VP9_PLAY_PACKET_LIMIT - 1 - 8 * MAX_SLICES) goto done;
        size_t need = total + 1 + 8 * MAX_SLICES;
        if (need > capacity) {
          uint8_t* p = realloc(frame, need);
          if (!p) goto done;
          frame = p;
          capacity = need;
        }
        // Choose the occurrence of the 13-bit display time closest to
        // the millisecond packet clock, including across wraparound.
        int64_t pts = RM(timestamp)(d);
        uint32_t tr = RM(temporal_reference)(d,
            wuffs_base__make_slice_u8(track->extra, track->extra_len),
            wuffs_base__make_slice_u8(payload.ptr + header, size));
        if (tr < 8192) pts += (int64_t)((tr + 4096 - (uint32_t)pts) & 8191) - 4096;
        sample = (struct classic_sample){.offset = pos, .data = frame, .bookmark = idx->count,
            .pts_ns = pts * 1000000, .key = RM(key)(d) != 0,
            .duration_ns = track->default_duration_ns};
      }
      if (number != RM(sequence)(d) || total != RM(frame_size)(d) ||
          used != RM(frame_offset)(d) || size > total - used || last != (size == total - used) ||
          idx->count - sample.bookmark >= MAX_SLICES ||
          !append(idx, (struct slice){pos, size, last})) goto done;
      memcpy(frame + used, payload.ptr + header, size);
      used += size;
      payload.ptr += header + size;
      payload.len -= header + size;
      if (last) {
        used = 0;
        sample.size = total + 1 + 8 * (size_t)(idx->count - sample.bookmark);
        if (!assemble(d, NULL, idx, sample.bookmark, frame, sample.size)) goto done;
        if (!packet(m->context, &sample)) {
          ok = true;
          goto done;
        }
      }
    }
  } while ((step = next(m, 0)) == 1);
  ok = !step && !used && idx->count;
done:
  free(frame);
  return ok;
}

enum vp9_video_result classic_real_extract(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  struct movie* m = calloc(1, sizeof(*m));
  if (!m) return VP9_VIDEO_ERROR;
  m->file = file;
  m->live = live;
  m->context = context;
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  if (!track || !open_movie(m, WUFFS_REAL__RV20)) goto done;
  uint64_t requested = 0;
#ifdef VIEWER_VIDEO_TRACKS
  requested = viewer_video_request().track;
#endif
  int step = next(m, requested);
  if (step < 0) goto done;
  if (!step) {
    result = VP9_VIDEO_NO_TRACK;
    goto done;
  }
  const struct stream* s = m->selected;
  track->codec = CLASSIC_RV20;
  track->fourcc = MP4_TAG('R','V','2','0');
  track->width = s->width;
  track->height = s->height;
  track->indirect = true;
  if (s->fps) track->default_duration_ns = UINT64_C(65536000000000) / s->fps;
  track->extra = malloc(s->length);
  if (!track->extra) goto done;
  memcpy(track->extra, s->extra, s->length);
  track->extra_len = s->length;
  if (packet) {
    track->container = calloc(1, sizeof(struct index));
    if (!track->container || !frames(m, track, packet)) goto done;
  }
  result = VP9_VIDEO_COMPLETE;
done:
  if (result == VP9_VIDEO_ERROR && !m->canceled && detail) *detail = "Invalid RealMedia video data.";
  free(m);
  return result;
}

#ifdef WUFFS_VIEWER_COOK
// The genr interleaver sends a group as rows. Visit each column in
// order, taking its even rows first and its odd rows second. A span
// addresses one whole compressed codeword in the original file.
static bool deinterleave(struct movie* m, struct sound_stream* out) {
  const struct stream* s = m->selected;
  const uint32_t columns = s->row_length / s->block;
  uint32_t row = 0;
  size_t capacity = 0;
  uint64_t offsets[128];
  int64_t pts = 0;
  int step;
  do {
    if (m->payload.len != s->row_length || row >= s->rows) return false;
    if (!row) pts = (int64_t)RM(timestamp)(&m->d) * 1000000;
    offsets[row++] = m->position - m->payload.len;
    if (row == s->rows) {
      size_t need = out->count + columns * row;
      if (need > MAX_PACKETS) return false;
      if (need > capacity) {
        capacity = capacity ? 2 * capacity : need;
        if (capacity > MAX_PACKETS) capacity = MAX_PACKETS;
        struct sound_span* spans = realloc(out->spans, capacity * sizeof(*spans));
        if (!spans) return false;
        out->spans = spans;
      }
      uint32_t n = 0;
      for (uint32_t x = 0; x < columns; ++x) {
        for (uint32_t parity = 0; parity < 2; ++parity) {
          for (uint32_t y = parity; y < row; y += 2) {
            int64_t time = pts;
            if (n) {
              time = s->samples ? pts + (int64_t)n * s->samples * 1000000000 /
                                            (s->sample_rate * s->channels) : INT64_MIN;
            }
            out->spans[out->count++] = (struct sound_span){
                offsets[y] + x * s->block, s->block, true, time};
            ++n;
          }
        }
      }
      row = 0;
    }
  } while ((step = next(m, 0)) == 1);
  return !step && !row && out->count;
}

// An adaptive descriptor can describe variants outside this DATA section.
// Catalogue physical video streams only, in first-packet order, within a
// bounded prefix. Do not fetch a variant or interpret adaptation rules.
static void real_videos(FILE* file, struct video_choices* tracks,
                        audio_continue live, void* context) {
  struct movie* m = calloc(1, sizeof(*m));
  if (!m) return;
  m->file = file;
  m->live = live;
  m->context = context;
  if (open_movie(m, WUFFS_REAL__RV20) && m->count > 1) {
    uint64_t limit = m->position + 1024 * 1024;
    if (m->end > limit) m->end = limit;
    if (m->remaining > 512) m->remaining = 512;
    while (tracks->count < m->count && next(m, 0) == 1) {
      video_choice_add(tracks, m->selected->number + 1, NULL);
      m->selected = NULL;
    }
  }
  free(m);
}

enum audio_decode_result classic_real_audio(FILE* file, uint64_t requested, struct sound_stream* stream,
    struct audio_choices* choices, audio_continue live, void* context, const char** detail) {
  if (choices) {
    *choices = (struct audio_choices){0};
    real_videos(file, &choices->video, live, context);
    choices->video_present = choices->video.count > 0;
  }
  struct movie* m = calloc(1, sizeof(*m));
  if (!m) return AUDIO_DECODE_ERROR;
  m->file = file;
  m->live = live;
  m->context = context;
  struct sound_stream sound = {0};
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  if (!open_movie(m, WUFFS_REAL__COOK)) goto done;
  int step = next(m, requested);
  if (step < 0) goto done;
  result = AUDIO_DECODE_NO_TRACK;
  if (!step) goto done;
  const struct stream* s = m->selected;
  // Physical stream zero is valid, so use one-based choice IDs.
  sound.id = s->number + 1;
  sound.wave_tag = 0xC00C;
  sound.bits = 16;
  sound.channels = (uint16_t)s->channels;
  sound.sample_rate = s->sample_rate;
  sound.block_align = (uint16_t)s->block;
  sound.avg_bytes_per_sec = s->rate / 8;
  if (sound.channels != 1) goto done;
  const wchar_t* label = L"Cook";
  if (choices) {
    choices->tracks[0] = (struct audio_choice){
        .id = sound.id, .codec = label, .channels = sound.channels};
    choices->count = 1;
  }
  if (stream) {
    result = AUDIO_DECODE_ERROR;
    sound.extra = malloc(s->length);
    if (!sound.extra) goto done;
    memcpy(sound.extra, s->extra, s->length);
    sound.extra_size = s->length;
    if (!deinterleave(m, &sound)) goto done;
    *stream = sound;
    sound.extra = NULL;
    sound.spans = NULL;
  }
  result = AUDIO_DECODE_COMPLETE;
done:
  if (m->canceled) result = AUDIO_DECODE_STOPPED;
  if (result == AUDIO_DECODE_ERROR && detail) *detail = "Invalid RealMedia audio data.";
  free(sound.extra);
  free(sound.spans);
  free(m);
  return result;
}
#endif
