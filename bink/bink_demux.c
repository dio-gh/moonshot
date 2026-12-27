// BIKi host. The video index keeps direct payload offsets. Audio uses
// the same walk, retaining only the selected track's packet extents.
#include "wuffs-bink.c"
#include "../classic/container.h"
#include "../classic/sound.h"
#include <stdlib.h>
#include <string.h>

#define D(name) wuffs_bink__directory__##name
typedef wuffs_base__slice_u8 bytes;

struct reader {
  FILE* file;
  wuffs_bink__directory* dir;
  uint8_t header[44 + 12 * 256];
  uint32_t count, tracks, rate, scale;
  uint64_t size, start;
  uint8_t* offsets;
  uint8_t* frame;
  uint32_t capacity;
};

static bytes view(uint8_t* src, size_t size) {
  return wuffs_base__make_slice_u8(src, size);
}

bool classic_bink_source(FILE* file) {
  fpos_t pos;
  uint8_t header[4];
  if (!file || fgetpos(file, &pos) || _fseeki64(file, 0, SEEK_SET)) return false;
  size_t n = fread(header, 1, sizeof(header), file);
  return !fsetpos(file, &pos) && wuffs_bink__signature(view(header, n));
}

static void release(struct reader* r) {
  free(r->dir);
  free(r->offsets);
  free(r->frame);
}

static bool start(struct reader* r, FILE* file) {
  r->file = file;
  if (!file || _fseeki64(file, 0, SEEK_END)) return false;
  int64_t n = _ftelli64(file);
  if (n < 52 || n > UINT32_MAX || _fseeki64(file, 0, SEEK_SET) ||
      fread(r->header, 1, 44, file) != 44) return false;
  r->size = (uint64_t)n;
  r->dir = D(alloc)();
  if (!r->dir || !D(header)(r->dir, view(r->header, 44), r->size)) return false;
  r->count = D(count)(r->dir);
  r->tracks = D(tracks)(r->dir);
  r->rate = D(rate)(r->dir);
  r->scale = D(scale)(r->dir);
  // The frame count is bounded by the Wuffs header parser. The clock
  // bounds keep every timestamp and end time within signed nanoseconds.
  if (r->rate > r->scale * UINT64_C(1000000000) ||
      r->scale > r->rate * UINT64_C(1024)) return false;
  uint32_t extra = 12 * r->tracks;
  uint32_t table = 4 * (r->count + 1);
  r->start = 44 + extra + table;
  if (r->start >= r->size || fread(r->header + 44, 1, extra, file) != extra) return false;
  r->offsets = malloc(table);
  return r->offsets && fread(r->offsets, 1, table, file) == table;
}

static int64_t timestamp(uint64_t ticks, uint32_t rate) {
  return (int64_t)((ticks / rate) * UINT64_C(1000000000) +
                   (ticks % rate) * UINT64_C(1000000000) / rate);
}

struct output {
  classic_packet_fn video;
  struct sound_stream* audio;
  uint32_t slot;
  uint64_t samples;
  vp9_play_continue live;
  void* context;
  bool stopped;
};

static bool record(struct output* out, uint64_t offset, uint8_t* packet, uint32_t size) {
  struct sound_stream* s = out->audio;
  uint32_t raw = wuffs_bink__audio_bytes(view(packet, size));
  unsigned stride = 2 * s->channels;
  if (!raw || raw % stride || raw > VP9_PLAY_PACKET_LIMIT) return false;
  uint64_t next = out->samples + raw / stride;
  if (next / s->sample_rate > 9223372035) return false;
  s->spans[s->count++] = (struct sound_span){
      offset, size, true, timestamp(out->samples, s->sample_rate)};
  out->samples = next;
  return true;
}

static bool walk(struct reader* r, struct output* out) {
  for (uint32_t i = 0; i < r->count; ++i) {
    if (out->live && !out->live(out->context)) {
      out->stopped = true;
      return false;
    }
    uint32_t n = D(extent)(r->dir, view(r->offsets + 4 * i, 8));
    uint64_t address = D(offset)(r->dir);
    bool key = D(key)(r->dir) != 0;
    if (!n || n > VP9_PLAY_PACKET_LIMIT || (!i && (!key || address < r->start)) ||
        address + n > r->size || (i + 1 == r->count && address + n != r->size)) return false;
    if (n > r->capacity) {
      uint32_t capacity = r->capacity * 2;
      if (capacity > VP9_PLAY_PACKET_LIMIT) capacity = VP9_PLAY_PACKET_LIMIT;
      if (capacity < n) capacity = n;
      uint8_t* p = realloc(r->frame, capacity);
      if (!p) return false;
      r->frame = p;
      r->capacity = capacity;
    }
    if ((address != r->start && _fseeki64(r->file, (int64_t)address, SEEK_SET)) ||
        fread(r->frame, 1, n, r->file) != n) return false;
    r->start = address + n;
    uint32_t pos = 0;
    for (uint32_t j = 0; j < r->tracks; ++j) {
      uint32_t size = wuffs_bink__audio_length(view(r->frame + pos, n - pos));
      if (size == UINT32_MAX) return false;
      pos += 4;
      if (out->audio && out->slot == j && size &&
          !record(out, address + pos, r->frame + pos, size)) return false;
      pos += size;
    }
    if (pos >= n) return false;
    if (out->video) {
      int64_t pts = timestamp((uint64_t)i * r->scale, r->rate);
      int64_t end = timestamp((uint64_t)(i + 1) * r->scale, r->rate);
      struct classic_sample s = {
          .data = r->frame + pos, .size = n - pos, .offset = address + pos,
          .pts_ns = pts, .duration_ns = (uint64_t)(end - pts), .key = key};
      if (!out->video(out->context, &s)) return true;
    }
  }
  return true;
}

enum vp9_video_result classic_bink_extract(FILE* file, struct classic_track* t,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  struct reader r = {0};
  struct output out = {.video = packet, .live = live, .context = context};
  *detail = NULL;
  if (!start(&r, file)) {
    *detail = "Invalid Bink directory.";
  } else {
    t->codec = CLASSIC_BINK;
    t->fourcc = MP4_TAG('B','I','K','i');
    t->width = D(width)(r.dir);
    t->height = D(height)(r.dir);
    t->default_duration_ns = (uint64_t)timestamp(r.scale, r.rate);
    if (!vp9_play_valid_dimensions(t->width, t->height)) {
      *detail = "Invalid Bink picture size.";
    } else if (!(t->extra = malloc(4))) {
      *detail = "Cannot allocate Bink configuration.";
    } else {
      t->render_width = t->width * D(horizontal_scale)(r.dir);
      t->render_height = t->height * D(vertical_scale)(r.dir);
      t->extra_len = 4;
      memcpy(t->extra, r.header + 36, 4);
      if (packet && !walk(&r, &out))
        *detail = out.stopped ? "Bink scan canceled." : "Invalid Bink frame.";
    }
  }
  release(&r);
  return *detail ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}

enum audio_decode_result classic_bink_audio(FILE* file, uint64_t id,
    struct sound_stream* stream, struct audio_choices* choices, audio_continue live,
    void* context, const char** detail) {
  struct reader r = {0};
  struct output out = {.audio = stream, .live = live, .context = context};
  *detail = NULL;
  if (stream) *stream = (struct sound_stream){0};
  if (choices) *choices = (struct audio_choices){0};
  enum audio_decode_result result = AUDIO_DECODE_NO_TRACK;
  if (!start(&r, file)) *detail = "Invalid Bink directory.";
  // Ordinals are unique even when game-specific track IDs are reused.
  if (!id) id = 1;
  for (uint32_t j = 0; !*detail && j < r.tracks; ++j) {
    bytes info = view(r.header + 44 + 4 * (r.tracks + j), 4);
    uint16_t channels = wuffs_bink__audio_channels(info);
    uint16_t rate = wuffs_bink__audio_rate(info);
    bool dct = wuffs_bink__audio_dct(info);
    if (!rate) {
      *detail = "Invalid Bink audio sample rate.";
      break;
    }
    if (choices) {
      if (choices->count < AUDIO_CHOICE_LIMIT) {
        choices->tracks[choices->count++] = (struct audio_choice){
            .id = j + 1, .codec = dct ? L"Bink DCT" : L"Bink RDFT", .channels = channels};
        if (j + 1 == id) choices->selected = j;
      } else choices->incomplete = true;
    }
    if (j + 1 != id) continue;
    result = AUDIO_DECODE_COMPLETE;
    if (!stream) continue;
    out.slot = j;
    stream->id = id;
    stream->channels = channels;
    stream->sample_rate = rate;
    stream->wave_tag = dct ? 0xB1D0 : 0xB1D1;
    stream->extra = malloc(6);
    stream->spans = malloc((size_t)r.count * sizeof(*stream->spans));
    if (!stream->extra || !stream->spans) {
      *detail = "Cannot allocate Bink audio directory.";
      break;
    }
    stream->extra_size = 6;
    memcpy(stream->extra, r.header, 4);
    memcpy(stream->extra + 4, info.ptr + 2, 2);
  }
  if (!*detail && stream && result == AUDIO_DECODE_COMPLETE) {
    if (!walk(&r, &out)) {
      if (out.stopped) result = AUDIO_DECODE_STOPPED;
      else *detail = "Invalid Bink audio frame.";
    } else if (!stream->count) result = AUDIO_DECODE_NO_TRACK;
  }
  release(&r);
  if (*detail) result = AUDIO_DECODE_ERROR;
  if (stream && result != AUDIO_DECODE_COMPLETE) {
    free(stream->extra);
    free(stream->spans);
    *stream = (struct sound_stream){0};
  }
  return result;
}
