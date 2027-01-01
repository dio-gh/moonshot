// Packet adapter over the shared ISO BMFF index. The Wuffs sample-entry
// reader resolves mp4v's object type and bounds its DecoderSpecificInfo.
#include "container.h"
#include "../mp4/mp4_time.h"
#include "../vp9/viewer/video-orient.h"
#include "../vp9/viewer/video-track.h"

#include <stdlib.h>
#include <string.h>

enum classic_kind classic_iso_codec(const mp4_track_info* t) {
  if (!t || t->handler != MP4_TAG('v','i','d','e') || !t->width || !t->height) return CLASSIC_NONE;
  switch (t->codec) {
    case MP4_TAG('m','p','4','v'):
      // MP4 Registration Authority, ObjectTypeIndication.
      if (t->object_type == 0x20) return CLASSIC_MPEG4;
      if (t->object_type == 0x6C) return CLASSIC_MJPEG;
      if (t->object_type == 0x6A || (t->object_type >= 0x60 && t->object_type <= 0x65))
        return CLASSIC_MPEG2;
      return CLASSIC_NONE;
    case MP4_TAG('s','2','6','3'):
    case MP4_TAG('h','2','6','3'):
    case MP4_TAG('H','2','6','3'):
      return CLASSIC_H263;
    case MP4_TAG('j','p','e','g'):
    case MP4_TAG('m','j','p','a'):
    case MP4_TAG('M','J','P','G'):
    case MP4_TAG('m','j','p','g'):
      return CLASSIC_MJPEG;
    case MP4_TAG('v','p','0','8'):
    case MP4_TAG('V','P','8','0'):
      return CLASSIC_VP8;
    case MP4_TAG('m','1','v',' '):
    case MP4_TAG('m','2','v',' '):
    case MP4_TAG('m','2','v','1'):
      return CLASSIC_MPEG2;
    default:
      return CLASSIC_NONE;
  }
}

static bool describe(mp4_index* index, const mp4_track_info* t, struct classic_track* track) {
  track->width = t->width;
  track->height = t->height;
  track->fourcc = t->codec;
  track->sar_num = t->sar_num;
  track->sar_den = t->sar_den;
  video_orientation(track->orient, t->display);
  track->color = (struct vp9_container_color){2, 0, 2, 2};
  if (t->colour) {
    track->color = (struct vp9_container_color){t->matrix, t->full_range ? 2 : 0,
                                                t->transfer, t->primaries};
  }
  if (!t->config_size) return true;
  if (track->codec == CLASSIC_VP8) {
    // vpcC is a container color description. VP8 initializes in-band.
    uint8_t bytes[12];
    uint16_t primaries, transfer, matrix;
    bool full;
    if (!t->colour && t->config_size == sizeof bytes &&
        mp4_index_read(index, t->config_offset, bytes, sizeof bytes) &&
        mp4_vpcc_colour(bytes, sizeof bytes, &primaries, &transfer, &matrix, &full)) {
      track->color = (struct vp9_container_color){matrix, full ? 2 : 0, transfer, primaries};
    }
    return true;
  }
  if (t->config_size > 1024 * 1024) return false;
  track->extra = malloc(t->config_size);
  if (!track->extra || !mp4_index_read(index, t->config_offset, track->extra, t->config_size))
    return false;
  track->extra_len = t->config_size;
  return true;
}

struct movie_edit {
  const mp4_track_info* track;
  uint32_t movie_scale;
  vp9_play_continue live;
  void* context;
  uint64_t end;
  int64_t minimum_pts;
  mp4_sample last;
  uint64_t extent;
  struct classic_movie_seek* request;
};

static bool presented(const struct movie_edit* e, const mp4_sample* s) {
  return !s->discard && mp4_inside_edit(e->track, e->movie_scale, s->pts);
}

// Find the last presented sample in decode order. A reference picture
// outside the edit can still be needed by a later B-picture inside it.
static bool visit(void* context, const mp4_sample* s) {
  struct movie_edit* e = context;
  if (!(s->ordinal % 4096) && e->live && !e->live(e->context)) return false;
  if (s->offset > UINT64_MAX - s->size) return false;
  if (e->extent < s->offset + s->size) e->extent = s->offset + s->size;
  if (s->size && presented(e, s)) {
    if (!e->end || e->last.pts < s->pts) e->last = *s;
    e->end = (uint64_t)s->ordinal + 1;
    if (s->pts < e->minimum_pts) e->minimum_pts = s->pts;
  }
  return true;
}

static bool sample_time(const struct movie_edit* e, const mp4_sample* s, struct classic_sample* out) {
  const mp4_track_info* t = e->track;
  // Match the edited cursor's alignment for a single media edit too.
  // A positive composition offset can delay even the earliest visible
  // B-picture. Place that picture at the end of the leading empty edits,
  // still testing membership against the original media interval.
  int64_t origin = t->edit_start >= 0 && !t->fragmented ? e->minimum_pts : t->edit_start;
  if (!mp4_time_ns(s->pts, t->timescale, origin, t->edit_delay,
                   e->movie_scale, &out->pts_ns)) return false;
  if (!s->duration) return true;
  int64_t end, cut;
  if (s->pts > INT64_MAX - s->duration ||
      !mp4_time_ns(s->pts + s->duration, t->timescale, origin, t->edit_delay,
                   e->movie_scale, &end)) return false;
  if (!out->discard && t->edit_start >= 0 && t->edit_duration <= INT64_MAX &&
      mp4_time_ns((int64_t)t->edit_duration, e->movie_scale, -1, t->edit_delay,
                  e->movie_scale, &cut) && cut < end) end = cut;
  if (end > out->pts_ns) out->duration_ns = (uint64_t)end - (uint64_t)out->pts_ns;
  return true;
}

enum vp9_video_result classic_iso_extract(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  return classic_iso_extract_from(file, track, packet, live, context, detail, NULL);
}

// The sample table is only a hint. The player independently verifies
// the first coded picture before accepting a proposed restart.
static bool sync_before(void* context, const mp4_sample* s) {
  struct movie_edit* e = context;
  if (!(s->ordinal % 4096) && e->live && !e->live(e->context)) return false;
  if (s->sync && s->size && presented(e, s)) {
    struct classic_sample sample = {0};
    if (!sample_time(e, s, &sample)) return false;
    if (sample.pts_ns <= e->request->target) e->request->ordinal = s->ordinal;
  }
  return true;
}

// Keep a contiguous read window across nearby audio and video chunks.
// Retain the unread prefix of a crossing sample instead of rereading it.
struct window {
  uint64_t offset;
  uint8_t* data;
  size_t size, capacity;
};

static const uint8_t* payload(mp4_index* index, struct movie_edit* e,
                              struct window* w, const mp4_sample* s) {
  uint64_t offset = s->offset;
  size_t left = 0;
  if (w->offset <= offset && offset - w->offset < w->size) {
    size_t pos = (size_t)(offset - w->offset);
    left = w->size - pos;
    if (left >= s->size) return w->data + pos;
    memmove(w->data, w->data + pos, left);
  }
  if (offset > e->extent || s->size > e->extent - offset) return NULL;
  // Avoid speculative reads for scattered or backwards chunk runs.
  // Increase lookahead only after seeing a nearby forward packet.
  size_t n = 65536;
  if (w->size) {
    bool nearby = offset >= w->offset && offset - w->offset <= w->size + 65536;
    if (!nearby) n = s->size;
    else if (s->ordinal >= 4) n = 1048576;
  }
  if (n > e->extent - offset) n = (size_t)(e->extent - offset);
  if (n < s->size) n = s->size;
  if (e->request) {
    size_t* budget = e->request->budget;
    if (n - left > *budget) n = s->size;
    if (n - left > *budget) return NULL;
    *budget -= n - left;
  }
  if (w->capacity < n) {
    uint8_t* p = realloc(w->data, n);
    if (!p) return NULL;
    w->data = p;
    w->capacity = n;
  }
  if (!mp4_index_read(index, offset + left, w->data + left, n - left)) return NULL;
  w->offset = offset;
  w->size = n;
  return w->data;
}

enum vp9_video_result classic_iso_extract_from(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail,
    struct classic_movie_seek* request) {
  if (!file || !track || (live && !live(context))) return VP9_VIDEO_ERROR;
  const char* error = NULL;
  mp4_index* index = mp4_index_open_live(file, &error, live, context, NULL);
  mp4_cursor* cursor = NULL;
  struct window window = {0};
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  if (!index) {
    if (!error) error = "Cannot read the movie track index.";
    goto done;
  }
  mp4_track_info t;
  bool video = false;
  size_t i = 0;
  for (; i < mp4_index_track_count(index); ++i) {
    if (!mp4_index_track(index, i, &t)) goto done;
    if (!viewer_video_accept(t.id)) continue;
    video |= t.handler == MP4_TAG('v','i','d','e');
    track->codec = classic_iso_codec(&t);
    if (track->codec) break;
    // A provisional table cannot override an earlier decodable track.
    if (request && video) break;
  }
  if (!track->codec) {
    result = video ? VP9_VIDEO_UNSUPPORTED : VP9_VIDEO_NO_TRACK;
    goto done;
  }
  if (!describe(index, &t, track)) {
    error = "Cannot read the video decoder configuration.";
    goto done;
  }
  if (!packet) {
    result = VP9_VIDEO_COMPLETE;
    goto done;
  }
  struct movie_edit e = {.track = &t, .movie_scale = mp4_index_timescale(index), .live = live,
                         .context = context, .minimum_pts = INT64_MAX, .request = request};
  cursor = mp4_index_cursor(index, i);
  if (!cursor || mp4_cursor_visit_remaining(cursor, visit, &e) != 0 || !e.end) {
    error = "Cannot find video samples inside the movie edit.";
    goto done;
  }
  if (request) {
    struct classic_sample last = {0};
    if (!sample_time(&e, &e.last, &last) || last.duration_ns > INT64_MAX ||
        last.pts_ns > INT64_MAX - (int64_t)last.duration_ns ||
        (!request->origin && mp4_cursor_visit_remaining(cursor, sync_before, &e) != 0)) {
      error = "Cannot find a provisional movie restart.";
      goto done;
    }
    request->end = last.pts_ns + (int64_t)last.duration_ns;
  }
  for (uint64_t n = 0; n < e.end; ++n) {
    if (live && (!request || n >= request->ordinal || !(n % 4096)) && !live(context)) goto done;
    mp4_sample s;
    if (mp4_cursor_next(cursor, &s) != 1 || s.size > VP9_PLAY_PACKET_LIMIT) {
      error = "Invalid or oversized movie sample.";
      goto done;
    }
    if (!s.size || (request && n < request->ordinal)) continue;
    struct classic_sample out = {.offset = s.offset, .size = s.size,
                                 .key = s.sync, .discard = !presented(&e, &s)};
    if (!sample_time(&e, &s, &out) || !(out.data = payload(index, &e, &window, &s))) {
      error = "Cannot time or read a movie sample.";
      goto done;
    }
    if (!packet(context, &out)) break;
  }
  result = VP9_VIDEO_COMPLETE;
done:
  if (error && detail) *detail = error;
  mp4_cursor_free(cursor);
  mp4_index_free(index);
  free(window.data);
  return result;
}
