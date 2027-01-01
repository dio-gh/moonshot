// Seekable AVI host. Playback walks physical chunks, with no up-front
// packet scan. The random-access index can use complete flat AVI 1.0 or
// OpenDML tables. Otherwise it walks the same chunks as playback.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif

#define WUFFS_IMPLEMENTATION
#ifdef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__AVI
#else
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-avi.c"

#include "avi.h"
#include "../classic/container.h"
#include "../vp9/viewer/video-track.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define avi_seek _fseeki64
#define avi_tell _ftelli64
#else
#define avi_seek fseeko
#define avi_tell ftello
#endif

#define D(name) wuffs_avi__decoder__##name
typedef wuffs_avi__decoder decoder;
typedef wuffs_base__slice_u8 bytes;

static bool init_decoder(decoder* d) {
  return !D(initialize)(d, sizeof(*d), WUFFS_VERSION, 0).repr;
}

static bytes view(const uint8_t* src, size_t length) {
  return wuffs_base__make_slice_u8((uint8_t*)src, length);
}

bool avi_source(FILE* file) {
  fpos_t pos;
  uint8_t buf[12];
  if (!file || fgetpos(file, &pos) || avi_seek(file, 0, SEEK_SET)) return false;
  size_t n = fread(buf, 1, sizeof(buf), file);
  return !fsetpos(file, &pos) && wuffs_avi__signature(view(buf, n));
}

uint32_t avi_video_codec(uint32_t fourcc) {
  decoder d;
  if (!init_decoder(&d)) return CLASSIC_NONE;
  switch (D(video_codec)(&d, fourcc)) {
    case WUFFS_AVI__VIDEO_VP8: return CLASSIC_VP8;
    case WUFFS_AVI__VIDEO_MPEG4: return CLASSIC_MPEG4;
    case WUFFS_AVI__VIDEO_H263: return CLASSIC_H263;
    case WUFFS_AVI__VIDEO_MJPEG: return CLASSIC_MJPEG;
    case WUFFS_AVI__VIDEO_MPEG2: return CLASSIC_MPEG2;
    case WUFFS_AVI__VIDEO_UTVIDEO: return CLASSIC_UTVIDEO;
    default: return CLASSIC_NONE;
  }
}

bool avi_vfw_header(avi_track* t, const uint8_t* src, size_t length) {
  decoder d;
  if (!t || !src || !init_decoder(&d) || !D(bitmap)(&d, view(src, length))) return false;
  t->width = D(width)(&d);
  t->height = D(height)(&d);
  t->fourcc = D(fourcc)(&d);
  t->codec = avi_video_codec(t->fourcc);
  t->extra_size = length - 40;
  return true;
}

bool avi_wave_header(avi_track* t, const uint8_t* src, size_t length) {
  decoder d;
  if (!t || !src || !init_decoder(&d) || !D(wave)(&d, view(src, length))) return false;
  t->wave_tag = D(wave_tag)(&d);
  t->channels = D(channels)(&d);
  t->sample_rate = D(sample_rate)(&d);
  t->avg_bytes_per_sec = D(avg_bytes_per_sec)(&d);
  t->block_align = D(block_align)(&d);
  t->bits = D(bits)(&d);
  t->channel_mask = D(channel_mask)(&d);
  t->extra_size = D(extra)(&d);
  return true;
}

static bool matches(const avi_track* track, uint32_t role) {
  return (track->video && role == WUFFS_AVI__VIDEO) ||
         (track->audio && role == WUFFS_AVI__AUDIO);
}

bool avi_seek_packet(FILE* file, const avi_index* index, size_t stream, size_t ordinal) {
  if (!file || !index || stream >= index->track_count) return false;
  const avi_track* t = index->tracks + stream;
  if (ordinal >= t->count) return false;
  const avi_packet* p = t->packets + ordinal;
  decoder d;
  uint8_t buf[8];
  return p->offset >= 8 && p->offset <= INT64_MAX &&
      !avi_seek(file, (int64_t)(p->offset - 8), SEEK_SET) &&
      fread(buf, 1, sizeof(buf), file) == sizeof(buf) && init_decoder(&d) &&
      D(chunk)(&d, view(buf, sizeof(buf)), UINT64_MAX, false) &&
      D(size)(&d) == p->size && D(stream)(&d) == stream && matches(t, D(role)(&d));
}

bool avi_read_packet(FILE* file, const avi_index* index, size_t stream, size_t ordinal,
                     uint8_t* dst, size_t capacity) {
  if (!avi_seek_packet(file, index, stream, ordinal)) return false;
  size_t size = index->tracks[stream].packets[ordinal].size;
  return !size || (dst && size <= capacity && fread(dst, 1, size, file) == size);
}

void avi_close(avi_index* index) {
  if (!index) return;
  for (size_t i = 0; i < index->track_count; ++i) {
    free(index->tracks[i].packets);
    free(index->tracks[i].extra);
  }
  free(index->tracks);
  free(index);
}

enum {
  TRACK_LIMIT = 100,        // Two decimal digits.
  MOVIE_LIMIT = 4096,
  CHUNK_LIMIT = 1 << 24,
  PACKET_LIMIT = 1 << 23,   // Total retained slots across tracks.
  EXTRA_LIMIT = 1 << 20,
  WINDOW = 1 << 20,
  PREFIX = 32 << 10,
};

typedef struct {
  uint64_t data, end;
  uint32_t role, stream, size;
} chunk;

typedef struct {
  chunk media, old_index;
} movie;

typedef struct {
  FILE* file;
  vp9_play_continue live;
  void* context;
  bool canceled;
  uint64_t length;
  decoder parser;
  // Bounded look-ahead amortizes interleaved audio and video reads. No
  // operation depends on the FILE position surviving a callback.
  uint64_t base;
  size_t used, read_ahead;
  uint8_t window[WINDOW];
  unsigned chunks;
  avi_index* index;
  chunk tables[TRACK_LIMIT];
  size_t capacity[TRACK_LIMIT], allocated;
  uint64_t units[TRACK_LIMIT];
  uint32_t duration[TRACK_LIMIT];
  movie movies[MOVIE_LIMIT];
  size_t movie_count;
  // Callback delivery uses the selected video only.
  classic_packet_fn packet;
  size_t selected;
  uint8_t* large;
  size_t large_capacity;
  bool stopped;
} reader;

static bool alive(reader* r) {
  if (!r->canceled && r->live && !r->live(r->context)) r->canceled = true;
  return !r->canceled;
}

static uint8_t* access_bytes(reader* r, uint64_t pos, size_t size) {
  if (pos > r->length || size > r->length - pos || size > WINDOW) return NULL;
  size_t keep = 0;
  if (r->base <= pos && pos - r->base < r->used) {
    size_t skip = (size_t)(pos - r->base);
    keep = r->used - skip;
    if (size <= keep) return r->window + skip;
    // A chunk crosses the read boundary. Retain its prefix instead of
    // rereading it, especially when the packet is itself near a window.
    memmove(r->window, r->window + skip, keep);
  }
  r->used = 0;
  int64_t resume = (int64_t)(pos + keep);
  if (!alive(r) || (avi_tell(r->file) != resume && avi_seek(r->file, resume, SEEK_SET))) return NULL;
  size_t n = size > r->read_ahead ? size : r->read_ahead;
  if (r->length - pos < n) n = (size_t)(r->length - pos);
  r->base = pos;
  r->used = keep + fread(r->window + keep, 1, n - keep, r->file);
  return r->used == n ? r->window : NULL;
}

static bool copy_bytes(reader* r, uint64_t pos, uint8_t* dst, size_t size) {
  while (size) {
    size_t n = size > WINDOW ? WINDOW : size;
    if (r->base <= pos && pos - r->base < r->used) {
      size_t available = r->used - (size_t)(pos - r->base);
      if (available < n) n = available;
    }
    const uint8_t* p = access_bytes(r, pos, n);
    if (!p) return false;
    memcpy(dst, p, n);
    pos += n;
    dst += n;
    size -= n;
  }
  return true;
}

// Advance a cursor within its parent only after Wuffs has established that
// the whole chunk including any pad byte fits. Never descend into unknown
// lists, or into the contents of handler-specific metadata.
static bool next_chunk(reader* r, uint64_t* cursor, uint64_t end, chunk* c) {
  decoder* d = &r->parser;
  uint64_t pos = *cursor;
  if (pos >= end || end > r->length || ++r->chunks > CHUNK_LIMIT ||
      (!(r->chunks % 1024) && !alive(r))) return false;
  size_t n = end - pos < 12 ? (size_t)(end - pos) : 12;
  const uint8_t* header = access_bytes(r, pos, n);
  if (!header || !D(chunk)(d, view(header, n), end - pos, !pos)) return false;
  *cursor += D(span)(d);
  c->role = D(role)(d);
  c->stream = D(stream)(d);
  c->size = D(size)(d);
  c->end = *cursor - (c->size & 1);
  c->data = c->end - c->size;
  return true;
}

static bool zero_padding(reader* r, uint64_t pos, uint64_t end) {
  if (pos == end) return true;
  if (pos > end || end - pos > (256 << 10)) return false;
  size_t n = (size_t)(end - pos);
  const uint8_t* p = access_bytes(r, pos, n);
  return p && wuffs_avi__zeroes(view(p, n));
}

static bool prefix(reader* r, chunk c, size_t n, bytes* out) {
  if (n > c.size) return false;
  const uint8_t* p = access_bytes(r, c.data, n);
  if (!p) return false;
  *out = view(p, n);
  return true;
}

static bool format(reader* r, avi_track* t, chunk fmt) {
  if (!t->video && !t->audio) return true;
  if (!fmt.size || fmt.size > EXTRA_LIMIT) return false;
  uint8_t* buf = malloc(fmt.size);
  if (!buf) return false;
  bool ok = copy_bytes(r, fmt.data, buf, fmt.size);
  size_t skip = 0;
  if (ok && t->video) {
    ok = avi_vfw_header(t, buf, fmt.size);
    skip = 40;
  } else if (ok) {
    ok = avi_wave_header(t, buf, fmt.size);
    skip = 18;
  }
  if (ok && t->extra_size) {
    memmove(buf, buf + skip, t->extra_size);
    t->extra = buf;
  } else {
    free(buf);
  }
  return ok;
}

static bool stream_header(reader* r, chunk list) {
  size_t slot = r->index->track_count;
  if (slot >= TRACK_LIMIT) return false;
  avi_track* t = r->index->tracks + slot;
  ++r->index->track_count;
  chunk h = {0}, fmt = {0}, prop = {0};
  for (uint64_t cursor = list.data; cursor < list.end;) {
    chunk c;
    if (!next_chunk(r, &cursor, list.end, &c)) return false;
    if (c.role == WUFFS_AVI__DESCRIPTION) {
      if (h.data) return false;
      h = c;
    } else if (c.role == WUFFS_AVI__FORMAT) {
      if (fmt.data) return false;
      fmt = c;
    } else if (c.role == WUFFS_AVI__INDEX) {
      r->tables[slot] = c;
    } else if (c.role == WUFFS_AVI__PROPERTIES) {
      prop = c;
    }
  }
  decoder* d = &r->parser;
  bytes buf;
  if (!prefix(r, h, 48, &buf) || !D(stream_header)(d, buf)) return false;
  t->audio = D(role)(d) == WUFFS_AVI__AUDIO;
  t->video = D(role)(d) == WUFFS_AVI__VIDEO;
  t->scale = D(scale)(d);
  t->rate = D(rate)(d);
  t->start = D(start)(d);
  r->duration[slot] = D(duration)(d);
  t->sample_size = D(sample_size)(d);
  t->language = D(language)(d);
  t->disabled = D(disabled)(d) != 0;
  if (t->video && prefix(r, prop, 36, &buf) && D(properties)(d, buf)) {
    t->aspect_x = D(aspect_x)(d);
    t->aspect_y = D(aspect_y)(d);
  }
  return format(r, t, fmt);
}

static bool headers(reader* r, chunk list) {
  bool main = false;
  for (uint64_t cursor = list.data; cursor < list.end;) {
    chunk c;
    if (!next_chunk(r, &cursor, list.end, &c)) return false;
    if (c.role == WUFFS_AVI__MAIN) {
      bytes buf;
      if (main || !prefix(r, c, 56, &buf) || !D(main_header)(&r->parser, buf)) return false;
      // Edited files can assign a different logical order. Do not silently
      // play them in physical order or follow overlapping index entries.
      if (D(must_use_index)(&r->parser)) return false;
      main = true;
    } else if (c.role == WUFFS_AVI__STREAM) {
      if (!main || !stream_header(r, c)) return false;
    }
  }
  return main && r->index->track_count;
}

static bool directory(reader* r, bool probe) {
  bool have_headers = false;
  if (!alive(r) || !r->file || avi_seek(r->file, 0, SEEK_END)) return false;
  int64_t file_size = avi_tell(r->file);
  if (file_size < 12 || !init_decoder(&r->parser)) return false;
  r->length = (uint64_t)file_size;
  for (uint64_t pos = 0; pos < r->length;) {
    chunk riff;
    bool first = !pos;
    if (!first && zero_padding(r, pos, r->length)) break;
    if (!next_chunk(r, &pos, r->length, &riff)) return false;
    if (!first && riff.role == WUFFS_AVI__PADDING) continue;
    if (riff.role != (first ? WUFFS_AVI__AVI : WUFFS_AVI__AVIX)) return false;
    movie* m = NULL;
    for (uint64_t cursor = riff.data; cursor < riff.end;) {
      chunk c;
      if (!next_chunk(r, &cursor, riff.end, &c)) return false;
      if (c.role == WUFFS_AVI__HEADERS) {
        if (!first || have_headers || !headers(r, c)) return false;
        have_headers = true;
      } else if (c.role == WUFFS_AVI__MOVIE) {
        if (!have_headers || r->movie_count == MOVIE_LIMIT) return false;
        m = &r->movies[r->movie_count++];
        m->media = c;
        if (probe) return alive(r);
      } else if (c.role == WUFFS_AVI__OLD_INDEX && m) {
        m->old_index = c;
      }
    }
    if (!m) return false;
  }
  return r->movie_count && alive(r);
}

static bool add_packet(reader* r, size_t slot, uint64_t offset, uint32_t size, bool key) {
  avi_track* t = r->index->tracks + slot;
  if (t->count == r->capacity[slot]) {
    size_t old = t->count, grow = old ? old : 128;
    if (grow > PACKET_LIMIT - r->allocated) return false;
    avi_packet* packets = realloc(t->packets, (old + grow) * sizeof(*packets));
    if (!packets) return false;
    t->packets = packets;
    r->capacity[slot] += grow;
    r->allocated += grow;
  }
  // With fixed sample sizes carry any partial block across chunks.
  // Variable-sized samples each consume one tick, including video gaps.
  uint64_t tick = t->sample_size ? r->units[slot] / t->sample_size : r->units[slot];
  t->packets[t->count++] = (avi_packet){offset, tick + t->start, size, key};
  r->units[slot] += t->sample_size ? size : 1;
  return true;
}

static void reset_packets(reader* r) {
  for (size_t i = 0; i < r->index->track_count; ++i) {
    r->units[i] = 0;
    r->index->tracks[i].count = 0;
  }
}

// Require each flat index to describe a dense, sequential tiling of movi.
// Some cameras use an absolute offset and zero-fill up to a sector boundary.
// When used, a packet must also pass avi_seek_packet's physical header test.
static bool old_indexes(reader* r) {
  decoder* d = &r->parser;
  for (size_t i = 0; i < r->movie_count; ++i) {
    movie* m = &r->movies[i];
    uint64_t pos = m->media.data, base = pos - 4;
    chunk table = m->old_index;
    if (!table.size || table.size % 16) return false;
    for (uint64_t at = table.data; at < table.end; at += 16) {
      if (!((at - table.data) % 65536) && !alive(r)) return false;
      const uint8_t* src = access_bytes(r, at, 16);
      if (!src || !D(old_entry)(d, view(src, 16), base)) return false;
      if (at == table.data && D(position)(d) != pos + 8) {
        base = 0;
        if (!D(old_entry)(d, view(src, 16), base)) return false;
      }
      uint32_t slot = D(stream)(d), size = D(size)(d);
      uint64_t end = pos + 8 + size + (size & 1);
      if (D(position)(d) != pos + 8 || end > m->media.end || slot >= r->index->track_count ||
          !matches(r->index->tracks + slot, D(role)(d)) ||
          !add_packet(r, slot, pos + 8, size, D(key)(d))) return false;
      pos = end;
    }
    if (!zero_padding(r, pos, m->media.end)) {
      // Some MJPEG cameras also leave arbitrary sector fill after the
      // final audio block. Accept that bounded suffix only for their
      // absolute index, with all advertised stream lengths accounted for.
      if (!D(camera)(d) || base || r->movie_count != 1 ||
          m->media.end - pos > 65536) return false;
      for (size_t j = 0; j < r->index->track_count; ++j) {
        const avi_track* t = r->index->tracks + j;
        uint64_t stride = t->sample_size ? t->sample_size : 1;
        if (!r->duration[j] || r->units[j] != stride * r->duration[j]) return false;
      }
      m->media.end = pos;
    }
  }
  return alive(r);
}

// A super index may reference only standard indexes. Limit graph depth
// and reference count. No metadata address is followed outside this file.
static bool stream_table(reader* r, size_t slot, chunk table, bool nested) {
  decoder d;
  bytes buf;
  avi_track* t = r->index->tracks + slot;
  if (!init_decoder(&d) || !prefix(r, table, 24, &buf) ||
      !D(index_header)(&d, buf, table.size) || D(index_stream)(&d) != slot ||
      !matches(t, D(index_role)(&d))) return false;
  uint32_t width = D(index_width)(&d), count = D(index_count)(&d);
  if (!count || (width == 16 && (nested || count > 65536))) return false;
  uint64_t cursor = table.data + 24;
  for (uint32_t i = 0; i < count; ++i, cursor += width) {
    if (!(i % 4096) && !alive(r)) return false;
    const uint8_t* p = access_bytes(r, cursor, width);
    if (!p || !D(index_entry)(&d, view(p, width))) return false;
    uint64_t pos = D(position)(&d);
    uint32_t size = D(size)(&d);
    if (width == 16) {
      chunk child;
      if (!next_chunk(r, &pos, r->length, &child) || child.role != WUFFS_AVI__STREAM_INDEX ||
          child.stream != slot || child.size != size - 8 ||
          !stream_table(r, slot, child, true)) return false;
    } else {
      if (pos > r->length || size > r->length - pos ||
          (t->count && pos <= t->packets[t->count - 1].offset) ||
          !add_packet(r, slot, pos, size, D(key)(&d))) return false;
    }
  }
  return true;
}

// Merge the per-stream tables without allocating a second packet array.
// The packet regions must cover the movies, except for actual index chunks
// and padding. This excludes missing, duplicated or overlapping entries.
// Fall back to the physical walk for unusually many streams or nested lists.
static bool open_dml_indexes(reader* r) {
  size_t next[TRACK_LIMIT] = {0};
  size_t tracks = r->index->track_count;
  if (tracks > 8) return false;
  for (size_t i = 0; i < tracks; ++i) {
    if (!stream_table(r, i, r->tables[i], false)) return false;
  }
  unsigned check = 0;
  for (size_t i = 0; i < r->movie_count; ++i) {
    chunk list = r->movies[i].media;
    for (uint64_t at = list.data; at < list.end;) {
      if (!(check++ % 4096) && !alive(r)) return false;
      const avi_packet* first = NULL;
      size_t source = 0;
      for (size_t j = 0; j < tracks; ++j) {
        const avi_track* t = r->index->tracks + j;
        if (next[j] == t->count) continue;
        const avi_packet* p = t->packets + next[j];
        if (!first || p->offset < first->offset) {
          source = j;
          first = p;
        }
      }
      if (!first || first->offset > at + 8) {
        chunk c;
        if (!next_chunk(r, &at, list.end, &c) ||
            (c.role != WUFFS_AVI__STREAM_INDEX && c.role != WUFFS_AVI__PADDING)) return false;
      } else {
        if (first->offset != at + 8) return false;
        at = first->offset + first->size + (first->size & 1);
        if (at > list.end) return false;
        ++next[source];
      }
    }
  }
  for (size_t j = 0; j < tracks; ++j) {
    if (next[j] != r->index->tracks[j].count) return false;
  }
  return alive(r);
}

static bool deliver(reader* r, const avi_track* t, chunk c, bool key) {
  if (!alive(r) || c.size > VP9_PLAY_PACKET_LIMIT) return false;
  uint64_t tick = t->start + r->units[r->selected]++;
  uint64_t start = wuffs_avi__time_ns(tick, t->scale, t->rate);
  uint64_t end = wuffs_avi__time_ns(tick + 1, t->scale, t->rate);
  if (end > INT64_MAX || start >= end) return false;
  const struct classic_avi_slot slot = {tick, t->scale, t->rate, wuffs_avi__time_ns};
  struct classic_sample s = {0};
  s.avi = &slot;
  s.offset = c.data;
  s.size = c.size;
  s.pts_ns = (int64_t)start;
  s.duration_ns = end - start;
  s.key = key;
  if (c.size > WINDOW) {
    if (c.size > r->large_capacity) {
      uint8_t* p = realloc(r->large, c.size);
      if (!p) return false;
      r->large = p;
      r->large_capacity = c.size;
    }
    if (!copy_bytes(r, c.data, r->large, c.size)) return false;
    s.data = r->large;
  } else if (c.size) {
    s.data = access_bytes(r, c.data, c.size);
    if (!s.data) return false;
  }
  if (!r->packet(r->context, &s)) r->stopped = true;
  return true;
}

static bool walk(reader* r, chunk list, bool record) {
  for (uint64_t at = list.data; !r->stopped && at < list.end;) {
    chunk c;
    if (!next_chunk(r, &at, list.end, &c)) return false;
    if (c.role == WUFFS_AVI__RECORD) {
      if (record || !walk(r, c, true)) return false;
    } else if (c.role == WUFFS_AVI__VIDEO || c.role == WUFFS_AVI__AUDIO) {
      if (c.stream >= r->index->track_count) return false;
      const avi_track* t = r->index->tracks + c.stream;
      if (!matches(t, c.role)) return false;
      bool key = c.size && (t->audio || t->codec == CLASSIC_MJPEG || t->codec == CLASSIC_UTVIDEO);
      if (r->packet) {
        if (c.stream == r->selected && !deliver(r, t, c, key)) return false;
      } else if (!add_packet(r, c.stream, c.data, c.size, key)) {
        return false;
      }
    }
  }
  return true;
}

static bool scan(reader* r) {
  r->read_ahead = WINDOW;
  // Only an oversized camera RIFF may need an absolute table to resolve
  // sector padding. Re-read all physical chunks up to that boundary.
  if (r->packet && D(camera)(&r->parser)) {
    old_indexes(r);
    reset_packets(r);
    if (!alive(r)) return false;
  }
  for (size_t i = 0; !r->stopped && i < r->movie_count; ++i) {
    if (!walk(r, r->movies[i].media, false)) return false;
  }
  return r->stopped || alive(r);
}

static void finish(reader* r) {
  if (!r) return;
  avi_close(r->index);
  free(r->large);
  free(r);
}

static reader* begin(FILE* file, vp9_play_continue live, void* context) {
  reader* r = calloc(1, sizeof(*r));
  if (!r) return NULL;
  r->file = file;
  r->read_ahead = PREFIX;
  r->live = live;
  r->context = context;
  r->index = calloc(1, sizeof(*r->index));
  if (r->index) {
    r->index->tracks = calloc(TRACK_LIMIT, sizeof(avi_track));
    if (r->index->tracks) return r;
  }
  finish(r);
  return NULL;
}

avi_index* avi_open(FILE* file, bool (*keep_going)(void*), void* context) {
  reader* r = begin(file, keep_going, context);
  avi_index* result = NULL;
  if (r && directory(r, false)) {
    bool ok = old_indexes(r);
    if (!ok && alive(r)) {
      reset_packets(r);
      ok = open_dml_indexes(r);
    }
    if (!ok && alive(r)) {
      reset_packets(r);
      ok = scan(r);
    }
    if (ok) {
      result = r->index;
      r->index = NULL;
    }
  }
  finish(r);
  return result;
}

enum vp9_video_result classic_avi_extract(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  reader* r = begin(file, live, context);
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  const char* error = "invalid or unsupported AVI structure";
  if (r && track && directory(r, !packet)) {
    result = VP9_VIDEO_NO_TRACK;
    for (size_t i = 0; i < r->index->track_count; ++i) {
      avi_track* t = r->index->tracks + i;
      if (!t->video || t->disabled || !viewer_video_accept(i + 1)) continue;
      result = VP9_VIDEO_UNSUPPORTED;
      if (!t->codec) continue;
      uint64_t duration = wuffs_avi__time_ns(1, t->scale, t->rate);
      bool size_ok = t->codec == CLASSIC_VP8 ? vp8_play_valid_dimensions(t->width, t->height)
                                             : vp9_play_valid_dimensions(t->width, t->height);
      if (!duration || duration > INT64_MAX || !size_ok) {
        error = "invalid AVI video size or clock";
        result = VP9_VIDEO_ERROR;
        break;
      }
      track->codec = (enum classic_kind)t->codec;
      track->fourcc = t->fourcc;
      track->width = t->width;
      track->height = t->height;
      track->default_duration_ns = duration;
      track->decode_times = true;
      track->extra = t->extra;
      track->extra_len = t->extra_size;
      t->extra = NULL;
      if (t->aspect_x && t->aspect_y) {
        track->sar_num = t->aspect_x * t->height;
        track->sar_den = t->aspect_y * t->width;
      }
      r->selected = i;
      r->packet = packet;
      if (packet && (!scan(r) || !r->units[i])) {
        error = "invalid AVI video data";
        result = VP9_VIDEO_ERROR;
      } else {
        result = VP9_VIDEO_COMPLETE;
      }
      break;
    }
  }
  if (detail) {
    *detail = NULL;
    if (result == VP9_VIDEO_UNSUPPORTED) *detail = "unsupported AVI video codec";
    if (result == VP9_VIDEO_ERROR) *detail = r && r->canceled ? "AVI read canceled" : error;
  }
  finish(r);
  return result;
}
