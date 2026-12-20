// AV1 and VP9 packets from MP4 sample tables. See mp4-video.h. Each call opens
// the MP4 index of its own handle. At resume, walk to the bookmark and
// survey only the remaining table for the edit end. Neither reads payload.
#include "mp4-video.h"
#include "video-orient.h"

#include <stdlib.h>
#include <string.h>

#include "../../mp4/mp4_input.h"
#include "../../mp4/mp4_time.h"

#ifdef WUFFS_VIEWER_AV1
#define ACCEPT_AV1 true
#else
#define ACCEPT_AV1 false
#endif

// Long sample-table walks consult the caller's continuation this often.
enum { CHECK_INTERVAL = 4096 };

static enum vp9_video_result fail(const char* message) {
  fprintf(stderr, "mp4video: %s\n", message);
  return VP9_VIDEO_ERROR;
}

bool mp4_video_supported(const mp4_track_info* track, bool* is_av1) {
  // A decodable entry has a configuration, which an AV1 entry may leave empty.
  if (!track || track->handler != MP4_TAG('v', 'i', 'd', 'e') || !track->config_offset) return false;
  bool av1 = track->codec == MP4_TAG('a', 'v', '0', '1');
  if (av1 ? !ACCEPT_AV1 : track->codec != MP4_TAG('v', 'p', '0', '9')) return false;
  if (is_av1) *is_av1 = av1;
  return true;
}

size_t mp4_video_select(const mp4_index* index, bool* is_av1) {
  for (size_t i = 0; index && i < mp4_index_track_count(index); ++i) {
    mp4_track_info track;
    if (mp4_index_track(index, i, &track) && mp4_video_supported(&track, is_av1)) return i;
  }
  return SIZE_MAX;
}

bool mp4_video_source(FILE* source) {
  return mp4_has_file_type(source);
}

int64_t mp4_video_presentation_start(const mp4_track_info* track, uint32_t movie_scale) {
  int64_t start;
  if (!track || track->edit_start < 0 ||
      !mp4_time_ns(track->edit_start, track->timescale, track->edit_start, track->edit_delay,
                   movie_scale, &start) || start == INT64_MIN) {
    return INT64_MIN;
  }
  return start;
}

// The rule of the H.264 reader (mp4_avc.c): a sample is presented when its
// composition time lies inside the single movie edit, compared exactly in
// media and movie ticks.
static bool inside_edit(const mp4_track_info* track, uint32_t movie_scale, int64_t pts) {
  if (track->edit_start < 0) return true;
  if (pts < track->edit_start) return false;
  uint64_t ticks = (uint64_t)(pts - track->edit_start);
  uint64_t media_seconds = ticks / track->timescale;
  uint64_t edit_seconds = track->edit_duration / movie_scale;
  if (media_seconds != edit_seconds) return media_seconds < edit_seconds;
  // Each cross product consists of two values no wider than 32 bits.
  return (ticks % track->timescale) * movie_scale <
         (track->edit_duration % movie_scale) * track->timescale;
}

bool mp4_video_discarded(mp4_index* index, size_t track, uint64_t** ordinals, size_t* count) {
  *ordinals = NULL;
  *count = 0;
  mp4_track_info info;
  if (!mp4_index_track(index, track, &info)) return false;
  uint32_t movie_scale = mp4_index_timescale(index);
  mp4_cursor* cursor = mp4_index_cursor(index, track);
  if (!cursor) return false;
  uint64_t* list = NULL;
  size_t n = 0, capacity = 0;
  uint64_t end = 0;
  mp4_sample sample;
  int status;
  while ((status = mp4_cursor_next(cursor, &sample)) > 0) {
    if (sample.discard) {
      if (n == capacity) {
        size_t grown = capacity ? capacity * 2 : 16;
        uint64_t* more = realloc(list, grown * sizeof(*list));
        if (!more) {
          status = -1;
          break;
        }
        list = more;
        capacity = grown;
      }
      list[n++] = sample.ordinal;
    } else if (inside_edit(&info, movie_scale, sample.pts)) {
      end = (uint64_t)sample.ordinal + 1;
    }
  }
  mp4_cursor_free(cursor);
  // Samples after the last presented one are never delivered.
  while (n && list[n - 1] >= end) --n;
  if (status < 0 || !n) {
    free(list);
    return status >= 0;
  }
  *ordinals = list;
  *count = n;
  return true;
}

static enum vp9_video_result missing_track(const mp4_index* index) {
  for (size_t i = 0; i < mp4_index_track_count(index); ++i) {
    mp4_track_info track;
    if (mp4_index_track(index, i, &track) && track.handler == MP4_TAG('v', 'i', 'd', 'e')) {
      return VP9_VIDEO_UNSUPPORTED;
    }
  }
  return VP9_VIDEO_NO_TRACK;
}

enum vp9_video_result mp4_video_detect_codec(FILE* source, bool* is_av1,
    vp9_play_continue keep_going, void* context) {
  fpos_t position;
  if (!source || !is_av1 || fgetpos(source, &position)) return VP9_VIDEO_ERROR;
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  if (!keep_going || keep_going(context)) {
    mp4_index* index = mp4_index_open(source);
    if (index) {
      bool av1 = false;
      if (mp4_video_select(index, &av1) == SIZE_MAX) {
        result = missing_track(index);
      } else {
        *is_av1 = av1;
        result = VP9_VIDEO_COMPLETE;
      }
      mp4_index_free(index);
    }
  }
  if (fsetpos(source, &position)) return VP9_VIDEO_ERROR;
  return result;
}

struct track_source {
  mp4_index* index;
  mp4_cursor* cursor;
  mp4_track_info info;
  uint32_t movie_scale;
  bool is_av1;
  int64_t start_ns;  // mp4_video_presentation_start.
  int64_t last_pts;  // The latest delivered sample not marked discard, or INT64_MIN.
  uint64_t end;      // The ordinal after the last presented sample.
  uint8_t* packet;
  size_t capacity;
};

static void close_source(struct track_source* s) {
  mp4_cursor_free(s->cursor);
  mp4_index_free(s->index);
  free(s->packet);
}

// Select as the WebM demuxer does from a file start: the first supported
// track, where a track of the other codec means there is no track of this
// one. A bookmark instead names its track ID.
static enum vp9_video_result open_track(FILE* source, bool want_av1,
    const struct vp9_packet_location* location, struct track_source* s) {
  s->index = mp4_index_open(source);
  if (!s->index) return fail("cannot read the MP4 track index");
  size_t track = SIZE_MAX;
  if (location) {
    for (size_t i = 0; i < mp4_index_track_count(s->index); ++i) {
      if (mp4_index_track(s->index, i, &s->info) && s->info.id == location->track) {
        track = i;
        break;
      }
    }
    if (track == SIZE_MAX || !mp4_video_supported(&s->info, &s->is_av1) || s->is_av1 != want_av1) {
      return fail("video bookmark track changed");
    }
  } else {
    track = mp4_video_select(s->index, &s->is_av1);
    if (track == SIZE_MAX) return missing_track(s->index);
    if (s->is_av1 != want_av1) return VP9_VIDEO_NO_TRACK;
    mp4_index_track(s->index, track, &s->info);
  }
  s->movie_scale = mp4_index_timescale(s->index);
  s->start_ns = mp4_video_presentation_start(&s->info, s->movie_scale);
  s->end = UINT64_MAX;
  s->last_pts = INT64_MIN;
  s->cursor = mp4_index_cursor(s->index, track);
  return s->cursor ? VP9_VIDEO_COMPLETE : fail("cannot read the MP4 video sample table");
}

// The WebM demuxer reports Matroska Colour and CodecPrivate. Report the MP4
// equivalents: an nclx (or nclc) colr box, else the vpcC colour fields, and
// the complete av1C record. MP4 has no unspecified range: a zero flag is left
// to the bitstream, as an absent Matroska Range is, since writers store zero
// for an unknown range.
static enum vp9_video_result describe(struct track_source* s, struct vp9_track_metadata* metadata) {
  const mp4_track_info* info = &s->info;
  memset(metadata, 0, sizeof(*metadata));
  video_orientation(metadata->orient, info->display);
  metadata->item_width = info->item_width;
  metadata->item_height = info->item_height;
  metadata->color.matrix = 2;  // Unspecified.
  if (info->colour) {
    metadata->color = (struct vp9_container_color){info->matrix, info->full_range ? 2 : 0,
                                                   info->transfer, info->primaries};
  } else if (!s->is_av1) {
    uint8_t vpcc[12];
    if (info->config_size != sizeof(vpcc) ||
        !mp4_index_read(s->index, info->config_offset, vpcc, sizeof(vpcc))) {
      return fail("cannot read the vpcC configuration");
    }
    // The colour fields, read by index.wuffs.
    uint16_t primaries, transfer, matrix;
    bool full_range;
    if (!mp4_vpcc_colour(vpcc, sizeof(vpcc), &primaries, &transfer, &matrix, &full_range)) {
      return fail("invalid vpcC configuration");
    }
    metadata->color = (struct vp9_container_color){matrix, full_range ? 2 : 0, transfer, primaries};
  }
  // HDR boxes of the entry, as coded (hdr/hdr_container.h).
  metadata->hdr.has_mdcv = info->hdr.has_mdcv;
  metadata->hdr.has_clli = info->hdr.has_clli;
  metadata->hdr.has_smdm = info->hdr.has_smdm;
  metadata->hdr.has_coll = info->hdr.has_coll;
  memcpy(metadata->hdr.mdcv, info->hdr.mdcv, sizeof metadata->hdr.mdcv);
  memcpy(metadata->hdr.clli, info->hdr.clli, sizeof metadata->hdr.clli);
  memcpy(metadata->hdr.smdm, info->hdr.smdm, sizeof metadata->hdr.smdm);
  memcpy(metadata->hdr.coll, info->hdr.coll, sizeof metadata->hdr.coll);
  if (s->is_av1) {
    if (info->config_size > sizeof(metadata->private_data)) {
      return fail("selected AV1 av1C configuration exceeds 4096 bytes");
    }
    if (!mp4_index_read(s->index, info->config_offset, metadata->private_data, info->config_size)) {
      return fail("cannot read the av1C configuration");
    }
    metadata->private_size = info->config_size;
  }
  return VP9_VIDEO_COMPLETE;
}

struct sample_survey {
  struct track_source* source;
  vp9_play_continue keep_going;
  void* context;
  int64_t last, previous;
  uint32_t duration;
  uint64_t end;
};

static bool survey_sample(void* context, const mp4_sample* sample) {
  struct sample_survey* q = context;
  const struct track_source* s = q->source;
  // Keep the same cancellation cadence across the prefix and suffix.
  if (!((sample->ordinal + 1) % CHECK_INTERVAL) && q->keep_going && !q->keep_going(q->context)) {
    return false;
  }
  if (sample->discard || !inside_edit(&s->info, s->movie_scale, sample->pts)) return true;
  q->end = (uint64_t)sample->ordinal + 1;
  if (sample->pts >= q->last) {
    q->previous = q->last;
    q->last = sample->pts;
    q->duration = sample->duration;
  }
  return true;
}

// Walk the remaining table. Delivery ends after the last sample inside the
// edit, or the last one not marked discard of a track timed by several
// edits, so samples after it are never decoded. With metadata, report as
// DefaultDuration the last presented sample's duration, clipped to the edit,
// so a player ends the last picture where the H.264 reader does. As there, a
// final duration of 0 takes the previous picture interval, or 1/30 s for a
// single picture.
static enum vp9_video_result survey(struct track_source* s, vp9_play_continue keep_going,
    void* context, struct vp9_track_metadata* metadata) {
  const mp4_track_info* info = &s->info;
  struct sample_survey q = {.source = s, .keep_going = keep_going, .context = context,
                            .last = INT64_MIN, .previous = INT64_MIN};
  int status = mp4_cursor_visit_remaining(s->cursor, survey_sample, &q);
  if (status < 0) return fail("invalid MP4 video sample table");
  if (status > 0) return VP9_VIDEO_ERROR;
  if (!q.end) return fail("no remaining video sample lies inside the MP4 edit");
  s->end = q.end;
  int64_t last = q.last, previous = q.previous;
  uint32_t duration = q.duration;
  int64_t start, stop, edit_end, before;
  if (metadata &&
      mp4_time_ns(last, info->timescale, info->edit_start, info->edit_delay, s->movie_scale, &start)) {
    bool timed = duration && last <= INT64_MAX - duration &&
                 mp4_time_ns(last + duration, info->timescale, info->edit_start, info->edit_delay,
                             s->movie_scale, &stop) && stop > start;
    if (!timed) {
      uint64_t interval = 33333333;
      if (previous != INT64_MIN &&
          mp4_time_ns(previous, info->timescale, info->edit_start, info->edit_delay,
                      s->movie_scale, &before) && start > before &&
          (uint64_t)start - (uint64_t)before <= INT64_MAX) {
        interval = (uint64_t)start - (uint64_t)before;
      }
      timed = start <= INT64_MAX - (int64_t)interval;
      stop = timed ? start + (int64_t)interval : start;
    }
    if (!timed) return VP9_VIDEO_COMPLETE;
    if (info->edit_start >= 0 && info->edit_duration <= INT64_MAX &&
        mp4_time_ns((int64_t)info->edit_duration, s->movie_scale, -1, info->edit_delay,
                    s->movie_scale, &edit_end) && edit_end > start && edit_end < stop) {
      stop = edit_end;
    }
    metadata->default_duration_ns = (uint64_t)stop - (uint64_t)start;
  }
  return VP9_VIDEO_COMPLETE;
}

// The time of a delivered sample. A sample before the edit is only decoded:
// keep its time before the presentation start, which rounding could reach
// with a media timescale above 1 GHz. A sample marked discard (an
// overlapping track fragment) is decoded and not presented: it takes the
// previous sample's time, so the indexed times never fall back, and
// video-play.c hides its picture.
static bool sample_time(struct track_source* s, const mp4_sample* sample, int64_t* pts) {
  if (!mp4_time_ns(sample->pts, s->info.timescale, s->info.edit_start, s->info.edit_delay,
                   s->movie_scale, pts)) {
    return false;
  }
  if (sample->pts < s->info.edit_start && s->start_ns > INT64_MIN && *pts >= s->start_ns) {
    *pts = s->start_ns - 1;
  }
  if (sample->discard && s->last_pts != INT64_MIN) {
    *pts = s->last_pts;
  } else if (!sample->discard) {
    s->last_pts = *pts;
  }
  return true;
}

// Deliver pending, when given, then every following sample.
static enum vp9_video_result deliver(struct track_source* s, const mp4_sample* pending,
    uint64_t number, vp9_play_packet packet, vp9_play_located_packet located,
    vp9_play_continue keep_going, void* context) {
  for (;; ++number) {
    mp4_sample sample;
    if (pending) {
      sample = *pending;
      pending = NULL;
    } else {
      int status = mp4_cursor_next(s->cursor, &sample);
      if (status == 0) return VP9_VIDEO_COMPLETE;
      if (status < 0) return fail("invalid MP4 video sample table");
    }
    if (sample.ordinal >= s->end) return VP9_VIDEO_COMPLETE;
    if (keep_going && !keep_going(context)) return VP9_VIDEO_ERROR;
    if (sample.size > VP9_PLAY_PACKET_LIMIT) return fail("packet exceeds the 16 MiB input budget");
    if (sample.size > s->capacity) {
      uint8_t* data = realloc(s->packet, sample.size);
      if (!data) return fail("allocating packet buffer failed");
      s->packet = data;
      s->capacity = sample.size;
    }
    int64_t pts;
    if (!mp4_index_read(s->index, sample.offset, s->packet, sample.size)) {
      return fail("cannot read an MP4 video sample");
    }
    if (!sample_time(s, &sample, &pts)) {
      return fail("selected packet timestamp overflows signed nanoseconds");
    }
    bool more;
    if (located) {
      const struct vp9_packet_location location = {
        .offset = sample.offset, .track = s->info.id, .mp4 = true, .sample = sample.ordinal,
#ifdef WUFFS_VIEWER_AV1
        .is_av1 = s->is_av1,
#endif
      };
      more = located(context, s->packet, sample.size, number, pts, &location);
    } else {
      more = packet(context, s->packet, sample.size, number, pts);
    }
    if (!more) return VP9_VIDEO_ERROR;
  }
}

enum vp9_video_result mp4_video_extract(FILE* source, bool want_av1, vp9_play_packet packet,
    vp9_play_located_packet located, vp9_play_continue keep_going, void* context,
    struct vp9_track_metadata* metadata) {
  if (!source || (!packet && !located)) return VP9_VIDEO_ERROR;
  struct track_source s = {0};
  enum vp9_video_result result = open_track(source, want_av1, NULL, &s);
  if (result == VP9_VIDEO_COMPLETE && metadata) result = describe(&s, metadata);
  if (result == VP9_VIDEO_COMPLETE && (metadata || s.info.edit_start >= 0 || !s.info.edits_simple)) {
    result = survey(&s, keep_going, context, metadata);
  }
  if (result == VP9_VIDEO_COMPLETE) result = deliver(&s, NULL, 0, packet, located, keep_going, context);
  close_source(&s);
  return result;
}

enum vp9_video_result mp4_video_extract_from(FILE* source, bool want_av1,
    const struct vp9_packet_location* location, uint64_t packet_number, vp9_play_packet packet,
    vp9_play_located_packet located, vp9_play_continue keep_going, void* context) {
  if (!source || (!packet && !located) || !location || !location->mp4 || !location->track) {
    return VP9_VIDEO_ERROR;
  }
#ifdef WUFFS_VIEWER_AV1
  if (location->is_av1 != want_av1) return VP9_VIDEO_ERROR;
#endif
  struct track_source s = {0};
  enum vp9_video_result result = open_track(source, want_av1, location, &s);
  mp4_sample sample = {0};
  for (uint64_t skipped = 0; result == VP9_VIDEO_COMPLETE; ++skipped) {
    // The skipped prefix was already validated by this cursor. The
    // bookmark is deliverable only if some sample at or after it is
    // presented. Even an out-of-edit bookmark can start decoder preroll.
    if (skipped == location->sample && (s.info.edit_start >= 0 || !s.info.edits_simple)) {
      result = survey(&s, keep_going, context, NULL);
      if (result != VP9_VIDEO_COMPLETE) break;
      if (location->sample >= s.end) {
        result = fail("video bookmark points past available packets");
        break;
      }
    }
    int status = mp4_cursor_next(s.cursor, &sample);
    if (status <= 0) {
      result = fail(status ? "invalid MP4 video sample table"
                           : "video bookmark points past available packets");
    } else if (skipped == location->sample) {
      break;
    } else if ((skipped + 1) % CHECK_INTERVAL == 0 && keep_going && !keep_going(context)) {
      result = VP9_VIDEO_ERROR;
    } else if (!sample.discard) {
      // The time a later sample marked discard takes.
      int64_t pts;
      if (!sample_time(&s, &sample, &pts)) {
        result = fail("selected packet timestamp overflows signed nanoseconds");
      }
    }
  }
  if (result == VP9_VIDEO_COMPLETE && sample.offset != location->offset) {
    result = fail("video bookmark no longer points to its sample");
  }
  if (result == VP9_VIDEO_COMPLETE) {
    result = deliver(&s, &sample, packet_number, packet, located, keep_going, context);
  }
  close_source(&s);
  return result;
}
