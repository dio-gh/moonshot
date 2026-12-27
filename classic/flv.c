// FLV v1 local tag walker. Only header-derived file extents are used,
// including for indexed reads. Script metadata and attachments are inert.
#include "flv.h"
#include "wuffs-mp4.c"
#include "wuffs-mp3.c"
#include "wuffs-aac.c"
#include "../vp9/viewer/aac-pcm.h"

#include <stdlib.h>
#include <string.h>

enum {
  MAX_CONFIG = 1024 * 1024,
  MAX_AUDIO = 4 * 1024 * 1024,
  MAX_PROBE = 4 * 1024 * 1024,
};

struct tags {
  FILE* file;
  wuffs_mp4__flv_tag* tag;
  uint8_t* storage;
  size_t capacity;
  uint64_t position;
  uint8_t* data;
  uint64_t offset;
  size_t size;
  unsigned kind, codec, mode;
  int64_t pts;
};

static wuffs_base__slice_u8 input(uint8_t* bytes, size_t n) {
  return wuffs_base__make_slice_u8(bytes, n);
}

static unsigned header(FILE* file) {
  uint8_t bytes[9];
  if (!file || fseek(file, 0, SEEK_SET) || fread(bytes, 1, 9, file) != 9) return 0;
  return wuffs_mp4__flv_header(input(bytes, 9));
}

bool classic_flv_source(FILE* file) {
  fpos_t pos;
  if (!file || fgetpos(file, &pos)) return false;
  unsigned skip = header(file);
  return !fsetpos(file, &pos) && skip != 0;
}

static bool begin(struct tags* r, FILE* file) {
  unsigned offset = header(file);
  uint8_t first[4];
  if (!offset || _fseeki64(file, offset, SEEK_SET) || fread(first, 1, 4, file) != 4 ||
      !wuffs_mp4__flv_first(input(first, 4))) return false;
  r->position = (uint64_t)offset + 4;
  r->file = file;
  r->tag = wuffs_mp4__flv_tag__alloc();
  return r->tag != NULL;
}

static void finish(struct tags* r) {
  free(r->storage);
  free(r->tag);
}

static int64_t signed_ms(uint32_t x) {
  return x < 0x80000000u ? (int64_t)x : (int64_t)x - INT64_C(4294967296);
}

// 1 for a complete tag, 0 for EOF exactly between tags, -1 otherwise.
static int next_tag(struct tags* r) {
  uint8_t h[11];
  size_t n = fread(h, 1, sizeof h, r->file);
  if (!n && !ferror(r->file)) return 0;
  if (n != sizeof h) return -1;
  n = wuffs_mp4__flv_tag__header(r->tag, input(h, sizeof h));
  if (n < 4 || n > VP9_PLAY_PACKET_LIMIT + 4) return -1;
  if (n > r->capacity) {
    size_t cap = r->capacity ? r->capacity : 4096;
    while (cap < n) cap *= 2;
    uint8_t* p = realloc(r->storage, cap);
    if (!p) return -1;
    r->storage = p;
    r->capacity = cap;
  }
  if (fread(r->storage, 1, n, r->file) != n) return -1;
  uint32_t skip = wuffs_mp4__flv_tag__body(r->tag, input(r->storage, n));
  if (!skip || --skip > n - 4) return -1;
  r->kind = wuffs_mp4__flv_tag__tag_type(r->tag);
  r->mode = wuffs_mp4__flv_tag__mode(r->tag);
  r->codec = wuffs_mp4__flv_tag__codec(r->tag);
  r->pts = (signed_ms(wuffs_mp4__flv_tag__dts(r->tag)) +
            signed_ms(wuffs_mp4__flv_tag__offset_ms(r->tag))) * INT64_C(1000000);
  r->offset = r->position + sizeof h + skip;
  r->data = r->storage + skip;
  r->size = n - 4 - skip;
  r->position += sizeof h + n;
  return 1;
}

bool classic_flv_avc(FILE* file) {
  fpos_t pos;
  if (!file || fgetpos(file, &pos)) return false;
  struct tags r = {0};
  bool avc = false;
  if (begin(&r, file)) {
    while (r.position < MAX_PROBE && next_tag(&r) == 1) {
      if (r.kind == 9 && !(r.mode & WUFFS_MP4__FLV_IGNORE) && r.size) {
        avc = r.codec == 7;
        break;
      }
    }
  }
  finish(&r);
  return !fsetpos(file, &pos) && avc;
}

const char* classic_flv_video(FILE* file, flv_emit emit, void* context,
                              vp9_play_continue live, void* opaque) {
  struct tags r = {0};
  const char* error = begin(&r, file) ? NULL : "Invalid FLV header.";
  while (!error) {
    if (live && !live(opaque)) {
      error = "FLV scan stopped.";
      break;
    }
    int tag = next_tag(&r);
    if (tag < 0) error = "Invalid FLV video tag.";
    if (tag <= 0) break;
    if (r.kind != 9 || (r.mode & WUFFS_MP4__FLV_IGNORE) || !r.size) continue;
    if (r.codec != 7) {
      error = "FLV stream changed its video codec.";
      break;
    }
    bool config = (r.mode & WUFFS_MP4__FLV_CONFIG) != 0;
    if (config && r.size > MAX_CONFIG) {
      error = "Oversized FLV AVC configuration.";
      break;
    }
    error = emit(context, config, (r.mode & WUFFS_MP4__FLV_KEY) != 0,
                 r.offset, r.pts, r.data, r.size);
  }
  finish(&r);
  return error;
}

// Native VP6 payloads have one adjustment byte per packet. Deliver it
// as track configuration. One picture of lookahead gives its duration.
enum vp9_video_result classic_flv_extract(FILE* file, struct classic_track* t,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  struct tags r = {0};
  struct classic_sample prior = {0};
  size_t capacity = 0;
  uint8_t* data = NULL;
  enum vp9_video_result result = VP9_VIDEO_NO_TRACK;
  *detail = begin(&r, file) ? NULL : "Invalid FLV header.";
  while (!*detail) {
    if (live && !live(context)) {
      *detail = "FLV scan stopped.";
      break;
    }
    int tag = next_tag(&r);
    if (tag < 0) *detail = "Invalid FLV video tag.";
    if (tag <= 0) {
      if (!tag && prior.size) packet(context, &prior);
      break;
    }
    if (r.kind != 9 || (r.mode & WUFFS_MP4__FLV_IGNORE) || !r.size) continue;
    if (r.codec != 4) {
      if (prior.size) *detail = "FLV stream changed its video codec.";
      else result = VP9_VIDEO_UNSUPPORTED;
      break;
    }
    unsigned adjust = wuffs_mp4__flv_tag__adjust(r.tag);
    if (!t->extra) {
      t->codec = CLASSIC_VP6;
      t->fourcc = MP4_TAG('V','P','6','F');
      t->orient[0] = t->orient[3] = 1;
      t->default_duration_ns = 33333333;
      t->extra = malloc(1);
      if (!t->extra) {
        *detail = "Cannot allocate FLV video configuration.";
        break;
      }
      t->extra_len = 1;
      t->extra[0] = (uint8_t)adjust;
      result = VP9_VIDEO_COMPLETE;
      if (!packet) break;
    } else if (adjust != t->extra[0]) {
      *detail = "FLV stream changed its picture adjustment.";
      break;
    }
    if (prior.size) {
      if (r.pts > prior.pts_ns) {
        prior.duration_ns = (uint64_t)(r.pts - prior.pts_ns);
        t->default_duration_ns = prior.duration_ns;
      }
      if (!packet(context, &prior)) break;
    }
    if (r.size > capacity) {
      size_t cap = capacity ? 2 * capacity : 4096;
      if (cap < r.size) cap = r.size;
      uint8_t* p = realloc(data, cap);
      if (!p) {
        *detail = "Cannot allocate FLV video packet.";
        break;
      }
      data = p;
      capacity = cap;
    }
    memcpy(data, r.data, r.size);
    prior = (struct classic_sample){.data = data, .size = r.size, .offset = r.offset,
        .pts_ns = r.pts, .duration_ns = t->default_duration_ns,
        .key = (r.mode & WUFFS_MP4__FLV_KEY) != 0};
  }
  free(data);
  finish(&r);
  return *detail ? VP9_VIDEO_ERROR : result;
}

static bool mp3_info(struct sound_stream* t, struct tags* r) {
  wuffs_mp3__decoder* d = wuffs_mp3__decoder__alloc();
  if (!d) return false;
  uint32_t h = wuffs_mp3__decoder__header_at(d, input(r->data, r->size), 0);
  bool ok = h && wuffs_mp3__decoder__header_layer(d, h) == 3;
  if (ok) {
    t->wave_tag = 0x55;
    t->sample_rate = wuffs_mp3__decoder__header_sample_rate(d, h);
    t->channels = (uint16_t)wuffs_mp3__decoder__header_channels(d, h);
  }
  free(d);
  return ok;
}

enum audio_decode_result classic_flv_audio(FILE* file, uint64_t id, struct sound_stream* stream,
    struct audio_choices* choices, audio_continue live, void* context, const char** detail) {
  struct sound_stream t = {0};
  struct tags r = {0};
  size_t capacity = 0;
  unsigned codec = 0;
  enum audio_decode_result result = AUDIO_DECODE_NO_TRACK;
  *detail = NULL;
  if (stream) *stream = t;
  if (choices) *choices = (struct audio_choices){0};
  if (id > 1) return result;
  if (!begin(&r, file)) *detail = "Invalid FLV header.";
  while (!*detail) {
    if (live && !live(context)) {
      result = AUDIO_DECODE_STOPPED;
      break;
    }
    int tag = next_tag(&r);
    if (tag < 0) *detail = "Invalid FLV audio tag.";
    if (tag <= 0) break;
    if (r.kind != 8 || (r.mode & WUFFS_MP4__FLV_IGNORE) || !r.size) continue;
    if (codec && codec != r.codec) {
      *detail = "FLV stream changed its audio codec.";
      break;
    }
    codec = r.codec;
    if (codec != 2 && codec != 14 && codec != 10) break;
    if (r.mode & WUFFS_MP4__FLV_CONFIG) {
      struct aac_pcm_format format;
      if (t.extra) {
        if (r.size != t.extra_size || memcmp(r.data, t.extra, r.size))
          *detail = "FLV stream changed its AAC configuration.";
      } else if (!aac_pcm_config(r.data, r.size, &format) || !(t.extra = malloc(r.size))) {
        *detail = "Invalid FLV AAC configuration.";
      } else {
        memcpy(t.extra, r.data, r.size);
        t.extra_size = r.size;
        t.wave_tag = 0xFF;
        t.channels = (uint16_t)format.channels;
        t.sample_rate = format.rate;
      }
      continue;
    }
    if (!t.id) {
      if (codec == 10 ? !t.extra : !mp3_info(&t, &r)) {
        *detail = "Missing FLV audio configuration.";
        break;
      }
      t.id = 1;
      if (choices) {
        choices->tracks[0] = (struct audio_choice){
            .id = t.id, .codec = codec == 10 ? L"AAC" : L"MP3", .channels = t.channels};
        choices->count = 1;
      }
      result = AUDIO_DECODE_COMPLETE;
      if (!stream) break;
    }
    if (t.count == capacity) {
      if (t.count >= MAX_AUDIO) {
        *detail = "Too many FLV audio packets.";
        break;
      }
      capacity = capacity ? capacity * 2 : 256;
      struct sound_span* spans = realloc(t.spans, capacity * sizeof *spans);
      if (!spans) {
        *detail = "Cannot allocate FLV audio index.";
        break;
      }
      t.spans = spans;
    }
    t.spans[t.count++] = (struct sound_span){r.offset, (uint32_t)r.size, true, r.pts};
  }
  finish(&r);
  if (*detail) result = AUDIO_DECODE_ERROR;
  if (stream && result == AUDIO_DECODE_COMPLETE) {
    *stream = t;
  } else {
    free(t.spans);
    free(t.extra);
  }
  return result;
}
