// Program stream extraction for MPEG-1/2. Keep the PES positions, not the
// elementary stream. A restart can then read just the spans of one picture.
#include "container.h"
#include "sound.h"
#ifdef WUFFS_VIEWER_TS
#include "transport.h"
#endif
#include "../mpeg2/mpeg2.h"

#include <stdlib.h>
#include <string.h>
#include "wuffs-mp4.c"
#include "wuffs-mp3.c"

enum {
  BUFFER_BYTES = 256 * 1024,
  MAX_PES = 6 + 65535,
  MAX_SPANS = 4 * 1024 * 1024,
  PROBE_BYTES = 1024 * 1024,
};

struct packets {
  FILE* file;
  wuffs_mp4__program_packet* parser;
  size_t pos, size;
  uint64_t base;
  bool eof;
  uint8_t bytes[BUFFER_BYTES];
};

struct span {
  uint64_t file, stream;
  uint32_t length, transport_bytes;
  uint64_t pts_plus_one;
};

struct directory {
  struct span* spans;
  size_t count, capacity;
  unsigned pid, stride;
};

static struct packets* start(FILE* file) {
  if (fseek(file, 0, SEEK_SET)) return NULL;
  struct packets* r = malloc(sizeof *r);
  if (!r) return NULL;
  r->file = file;
  r->parser = wuffs_mp4__program_packet__alloc();
  if (!r->parser) {
    free(r);
    return NULL;
  }
  r->base = r->pos = r->size = 0;
  r->eof = false;
  return r;
}

static void finish(struct packets* r) {
  if (r) free(r->parser);
  free(r);
}

// A positive result is a validated packet ID. Zero is clean EOF.
static int next(struct packets* r, struct span* s, const uint8_t** data) {
  if (r->eof) return 0;
  if (r->size - r->pos < MAX_PES && !feof(r->file)) {
    r->base += r->pos;
    r->size -= r->pos;
    memmove(r->bytes, r->bytes + r->pos, r->size);
    r->pos = 0;
    r->size += fread(r->bytes + r->size, 1, BUFFER_BYTES - r->size, r->file);
    if (ferror(r->file)) return -1;
  }
  size_t left = r->size - r->pos;
  if (!left) return 0;
  uint8_t* src = r->bytes + r->pos;
  if (!wuffs_mp4__program_packet__read_system(r->parser, wuffs_base__make_slice_u8(src, left)))
    return -1;
  uint32_t id = wuffs_mp4__program_packet__stream_id(r->parser);
  uint32_t n = wuffs_mp4__program_packet__size(r->parser);
  uint32_t payload = wuffs_mp4__program_packet__payload(r->parser);
  if (!n || n > left || payload > n) return -1;
  s->file = r->base + r->pos + payload;
  s->length = payload ? n - payload : 0;
  s->pts_plus_one = wuffs_mp4__program_packet__pts_plus_one(r->parser);
  *data = src + payload;
  r->pos += n;
  if (id == 0xB9) {
    r->eof = true;
    return 0;
  }
  return (int)id;
}

bool classic_program_source(FILE* file) {
  fpos_t saved;
  if (!file || fgetpos(file, &saved)) return false;
  uint8_t bytes[16];
  size_t n = fseek(file, 0, SEEK_SET) ? 0 : fread(bytes, 1, sizeof bytes, file);
  bool ok = false;
  if (wuffs_mp4__program_prefix(wuffs_base__make_slice_u8(bytes, n)) &&
      !mp4_file_type_prefix(bytes, n)) {
    struct packets* r = start(file);
    if (r) {
      // Only a pack at byte zero. An AVC recorder prefix and streams with
      // an AVC program map must continue to reach the AVC path.
      struct span s = {0};
      const uint8_t* p;
      if (next(r, &s, &p) == 0xBA) {
        uint8_t seq[4];
        size_t used = 0;
        int track = 0;
        while (r->base + r->pos < PROBE_BYTES) {
          int id = next(r, &s, &p);
          if (id <= 0) break;
          if ((id & 0xF0) != 0xE0) continue;
          if (!track) track = id;
          if (id != track) continue;
          size_t take = sizeof seq - used;
          if (take > s.length) take = s.length;
          memcpy(seq + used, p, take);
          used += take;
          if (used == sizeof seq) {
            ok = wuffs_mp4__program_packet__mpeg_video(
                r->parser, wuffs_base__make_slice_u8(seq, used)) != 0;
            break;
          }
        }
      }
      finish(r);
    }
  }
  return !fsetpos(file, &saved) && ok;
}

static bool append(struct directory* d, const struct span* s) {
  if (d->count == d->capacity) {
    if (d->count >= MAX_SPANS) return false;
    size_t n = d->capacity ? 2 * d->capacity : 256;
    struct span* p = realloc(d->spans, sizeof *p * n);
    if (!p) return false;
    d->capacity = n;
    d->spans = p;
  }
  d->spans[d->count++] = *s;
  return true;
}

void classic_program_release(struct classic_track* t) {
  struct directory* d = t->container;
  if (d) free(d->spans);
  free(d);
  t->container = NULL;
}

bool classic_program_read(FILE* file, const struct classic_track* t,
                          uint64_t bookmark, uint8_t* data, size_t size,
                          struct classic_program_buffer* buffer) {
  (void)buffer;
  const struct directory* d = t->container;
  if (!d) return false;
  size_t lo = 0, hi = d->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (d->spans[mid].stream <= bookmark) lo = mid + 1;
    else hi = mid;
  }
  if (!lo) return false;
  for (size_t i = lo - 1; size && i < d->count; ++i) {
    const struct span* s = &d->spans[i];
    uint64_t skip = bookmark - s->stream;
    if (skip >= s->length || s->file > INT64_MAX - skip) return false;
    size_t n = s->length - (size_t)skip;
    if (n > size) n = size;
#ifdef WUFFS_VIEWER_TS
    // A picture can cross several PES packets or share one with other
    // pictures. Validate each complete physical span before slicing it.
    // Cache one compacted PES in this playback pass, never in the index.
    if (s->transport_bytes) {
      if (buffer->last != i + 1) {
        size_t bytes = s->transport_bytes;
        if (bytes > VP9_PLAY_PACKET_LIMIT) return false;
        if (bytes > buffer->capacity) {
          size_t cap = buffer->capacity * 2;
          if (cap < bytes) cap = bytes;
          if (cap > VP9_PLAY_PACKET_LIMIT) cap = VP9_PLAY_PACKET_LIMIT;
          uint8_t* tmp = realloc(buffer->bytes, cap);
          if (!tmp) return false;
          buffer->bytes = tmp;
          buffer->capacity = cap;
        }
        buffer->last = 0;
        if (_fseeki64(file, (int64_t)s->file, SEEK_SET) ||
            fread(buffer->bytes, 1, bytes, file) != bytes ||
            classic_mpeg_sample(buffer->bytes, bytes, d->pid, d->stride) != s->length) return false;
        buffer->last = i + 1;
      }
      memcpy(data, buffer->bytes + skip, n);
    } else
#endif
    if (_fseeki64(file, (int64_t)(s->file + skip), SEEK_SET) || fread(data, 1, n, file) != n)
      return false;
    bookmark += n;
    data += n;
    size -= n;
  }
  return !size;
}

static int64_t pts_ns(int64_t ticks) {
  return (ticks / 90000) * 1000000000 + (ticks % 90000) * 1000000000 / 90000;
}

// A program stream need not have a map. Offer only streams with a
// sequence header in the bounded probe, including a split header.
static void program_videos(FILE* file, struct video_choices* tracks,
                           audio_continue live, void* context) {
  struct packets* r = start(file);
  if (!r) return;
  uint8_t prefix[16][4], used[16] = {0};
  unsigned first = 0;
  while (r->base + r->pos < PROBE_BYTES && (!live || live(context))) {
    struct span s = {0};
    const uint8_t* data;
    int id = next(r, &s, &data);
    if (id <= 0) break;
    if ((id & 0xF0) != 0xE0) continue;
    if (!first) first = (unsigned)id;
    unsigned n = (unsigned)id & 15;
    if (used[n] == sizeof prefix[n]) continue;
    size_t take = sizeof prefix[n] - used[n];
    if (take > s.length) take = s.length;
    memcpy(prefix[n] + used[n], data, take);
    used[n] += (uint8_t)take;
    if (used[n] == sizeof prefix[n] && wuffs_mp4__program_packet__mpeg_video(
            r->parser, wuffs_base__make_slice_u8(prefix[n], sizeof prefix[n]))) {
      if (first == (unsigned)id) tracks->selected = tracks->count;
      video_choice_add(tracks, (unsigned)id, NULL);
    }
  }
  finish(r);
}

// A program stream carries the elementary audio continuously. The initial
// PTS is the origin. Subsequent frame times follow from the sample count.
// Choose the first MPEG audio stream unless a specific PES ID was requested.
enum audio_decode_result classic_program_audio(FILE* file, uint64_t id,
    struct sound_stream* stream, struct audio_choices* choices, audio_continue live,
    void* context, const char** detail) {
  *detail = NULL;
  if (choices) {
    *choices = (struct audio_choices){0};
    program_videos(file, &choices->video, live, context);
    choices->video_present = choices->video.count > 0;
  }
  struct packets* r = start(file);
  if (stream) *stream = (struct sound_stream){0};
  enum audio_decode_result result = AUDIO_DECODE_NO_TRACK;
  wuffs_mp3__decoder* d = wuffs_mp3__decoder__alloc();
  uint8_t bytes[4];
  size_t used = 0, cap = 0;
  if (!r || !d) *detail = "Could not allocate the program audio reader.";
  while (!*detail) {
    if (live && !live(context)) {
      result = AUDIO_DECODE_STOPPED;
      break;
    }
    struct span s = {0};
    const uint8_t* data;
    int current = next(r, &s, &data);
    if (current < 0) *detail = "Invalid program stream audio packet.";
    if (current <= 0) break;
    if ((current & 0xE0) != 0xC0 || !s.length) continue;
    if (!id) id = (uint64_t)current;
    if ((uint64_t)current != id) continue;
    if (stream) {
      if (stream->count == cap) {
        if (cap >= MAX_SPANS) {
          *detail = "Program audio directory exceeds its limit.";
          break;
        }
        cap = cap ? cap * 2 : 256;
        struct sound_span* p = realloc(stream->spans, cap * sizeof *p);
        if (!p) {
          *detail = "Cannot allocate program audio spans.";
          break;
        }
        stream->spans = p;
      }
      stream->spans[stream->count++] = (struct sound_span){
          s.file, s.length, true, s.pts_plus_one ? pts_ns((int64_t)s.pts_plus_one - 1) : INT64_MIN};
    }
    if (used == sizeof bytes) continue;
    size_t take = sizeof bytes - used;
    if (take > s.length) take = s.length;
    memcpy(bytes + used, data, take);
    used += take;
    if (used < sizeof bytes) continue;
    uint32_t h = wuffs_mp3__decoder__header_at(d, wuffs_base__make_slice_u8(bytes, used), 0);
    unsigned layer = wuffs_mp3__decoder__header_layer(d, h);
    if (layer != 2 && layer != 3) break;
    unsigned channels = wuffs_mp3__decoder__header_channels(d, h);
    if (choices) {
      choices->tracks[0] = (struct audio_choice){
          .id = id, .codec = layer == 2 ? L"MP2" : L"MP3", .channels = channels};
      choices->count = 1;
    }
    result = AUDIO_DECODE_COMPLETE;
    if (!stream) break;
    stream->id = id;
    stream->wave_tag = layer == 2 ? 0x50 : 0x55;
    stream->channels = (uint16_t)channels;
    stream->sample_rate = wuffs_mp3__decoder__header_sample_rate(d, h);
  }
  finish(r);
  free(d);
  if (*detail) result = AUDIO_DECODE_ERROR;
  if (stream && result != AUDIO_DECODE_COMPLETE) {
    free(stream->spans);
    *stream = (struct sound_stream){0};
  }
  return result;
}

// Reconstruct the unwrapped 90 kHz clock nearest to the predicted stamp.
// Restrict the number of frames and rates before any time arithmetic.
static int64_t unwrap(int64_t expected, uint64_t stamp) {
  int64_t mod = INT64_C(1) << 33;
  int64_t diff = (int64_t)stamp - expected % mod;
  if (diff > mod / 2) diff -= mod;
  else if (diff < -mod / 2) diff += mod;
  return expected + diff;
}

static void aspect_ratio(struct classic_track* t, uint32_t a) {
  if (a == 18 || a == 19 || a == 20) {
    t->sar_num = (a == 18 ? 4 : a == 19 ? 16 : 221) * t->height;
    t->sar_den = (a == 18 ? 3 : a == 19 ? 9 : 100) * t->width;
  } else if (a > 1 && a < 15) {
    // ISO/IEC 11172-2 pixel height relative to width.
    static const uint16_t height[] = {0, 10000, 6735, 7031, 7615, 8055, 8437, 8935,
                                      9157, 9815, 10255, 10695, 10950, 11575, 12015};
    t->sar_num = 10000;
    t->sar_den = height[a];
  }
}

enum vp9_video_result classic_program_extract(FILE* file, struct classic_track* t,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  *detail = NULL;
  struct packets* r = NULL;
#ifdef WUFFS_VIEWER_TS
  struct ts_video* ts = NULL;
  if (classic_transport_source(file)) {
    ts = classic_mpeg_begin(file, live, context);
    if (!ts) {
      *detail = "Could not allocate the MPEG transport reader.";
      return VP9_VIDEO_ERROR;
    }
  } else
#endif
  {
    r = start(file);
    if (!r) {
      *detail = "Could not allocate the program stream reader.";
      return VP9_VIDEO_ERROR;
    }
  }
  struct directory* d = calloc(1, sizeof *d);
  t->indirect = true;
  t->container = d;
  uint8_t* data = NULL;
  size_t cap = 0, pos = 0, len = 0, scan = 0, mark = 0;
  uint32_t num = 0, den = 0, aspect = 0;
  uint64_t offset = 0;
  int video = 0;
  int64_t count = 0, group = 0, origin = 0;
  bool eof = false;
  if (!d) *detail = "Could not allocate the MPEG packet directory.";
  while (!*detail) {
    if (live && !live(context)) {
      *detail = "Program stream scan cancelled.";
      break;
    }
    // Retry an incomplete picture only after doubling its available bytes.
    // The total number of bytes inspected this way is linear in input size.
    if (!eof && (!len || len < scan)) {
      struct span s = {0};
      const uint8_t* payload;
      int id;
#ifdef WUFFS_VIEWER_TS
      if (ts) {
        *detail = classic_mpeg_next(ts, &s.file, &s.transport_bytes, &s.pts_plus_one,
                                    &d->pid, &d->stride, &payload, &s.length);
        if (*detail) break;
        id = s.length ? 0xE0 : 0;
      } else
#endif
      id = next(r, &s, &payload);
      if (id < 0) {
        *detail = "Invalid program stream packet.";
        break;
      }
      if (id) {
        if ((id & 0xF0) != 0xE0) continue;
#ifdef WUFFS_VIEWER_TS
        if (!ts && !viewer_video_accept((unsigned)id)) continue;
#else
        if (!viewer_video_accept((unsigned)id)) continue;
#endif
        if (!video) video = id;
        if (id != video) continue;
        s.stream = offset + len;
        if (!s.length || !append(d, &s) || len + s.length > VP9_PLAY_PACKET_LIMIT * 2u) {
          *detail = "Program stream picture or packet directory exceeds its limit.";
          break;
        }
        if (cap - pos < len + s.length) {
          if (pos) memmove(data, data + pos, len);
          pos = 0;
          if (cap < len + s.length) {
            size_t n = cap ? cap * 2 : MAX_PES;
            if (n < len + s.length) n = len + s.length;
            if (n > VP9_PLAY_PACKET_LIMIT * 2u) n = VP9_PLAY_PACKET_LIMIT * 2u;
            uint8_t* tmp = realloc(data, n);
            if (!tmp) {
              *detail = "Cannot allocate MPEG video input.";
              break;
            }
            data = tmp;
            cap = n;
          }
        }
        memcpy(data + pos + len, payload, s.length);
        len += s.length;
        if (len < scan) continue;
      } else {
        eof = true;
      }
    }
    if (!len && eof) break;
    uint32_t tr = 0, type = 0;
    size_t n = mpeg2_packet_size(data + pos, len, eof, &num, &den, &t->width, &t->height,
                                 &aspect, &tr, &type);
    if (!n && !eof && len <= VP9_PLAY_PACKET_LIMIT) {
      scan = len * 2;
      if (scan > VP9_PLAY_PACKET_LIMIT + 4) scan = VP9_PLAY_PACKET_LIMIT + 4;
      continue;
    }
    if (!n || n > len || n > VP9_PLAY_PACKET_LIMIT || !num || !den ||
        num < den || num > den * UINT64_C(1024) || count >= 5000000) {
      *detail = "Invalid or unsupported MPEG picture framing.";
      break;
    }
    if (!type && eof) break;
    if (!count) {
      size_t config = mpeg2_config_size(data + pos, n);
      if (!config || config > n || !(t->extra = malloc(config))) {
        *detail = "Missing or oversized MPEG video configuration.";
        break;
      }
      memcpy(t->extra, data + pos, config);
      t->extra_len = config;
    }
    t->codec = CLASSIC_MPEG2;
    aspect_ratio(t, aspect);
    uint64_t duration = (UINT64_C(1000000000) * den + num / 2) / num;
    t->default_duration_ns = duration;
    if (!packet) break;
    // The PES timestamp names the first picture beginning in that payload.
    // temporal_reference fills missing stamps in presentation order.
    uint64_t stamp = 0;
    while (mark < d->count && d->spans[mark].stream <= offset) {
      if (d->spans[mark].pts_plus_one) stamp = d->spans[mark].pts_plus_one;
      ++mark;
    }
    if (type == 1) group = count;
    int64_t relative = ((group + tr) * 90000 * den + num / 2) / num;
    int64_t ticks = origin + relative;
    if (stamp) {
      ticks = count ? unwrap(ticks, stamp - 1) : (int64_t)stamp - 1;
      if (ticks < -90000 || ticks > INT64_C(90000) * 10000000) {
        *detail = "Program stream timestamp discontinuity.";
        break;
      }
      origin = ticks - relative;
    }
    struct classic_sample sample = {
        .data = data + pos, .size = n, .bookmark = offset, .pts_ns = pts_ns(ticks),
        .duration_ns = duration, .key = type == 1};
    if (!packet(context, &sample)) break;
    ++count;
    offset += n;
    pos += n;
    len -= n;
    scan = 0;
  }
  finish(r);
#ifdef WUFFS_VIEWER_TS
  classic_mpeg_end(ts);
#endif
  free(data);
  if (*detail) return VP9_VIDEO_ERROR;
  return t->codec == CLASSIC_MPEG2 ? VP9_VIDEO_COMPLETE : VP9_VIDEO_NO_TRACK;
}
