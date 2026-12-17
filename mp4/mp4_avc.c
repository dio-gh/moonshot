#include "mp4_avc.h"
#include "mp4_time.h"

#include <stdlib.h>

enum { MP4_AVC_SAMPLE_LIMIT = 16 * 1024 * 1024 };

struct mp4_avc_reader {
  const mp4_index* index;
  mp4_cursor* cursor;
  mp4_track_info track;
  mp4_sample current;
  uint32_t movie_scale;
  unsigned length_width;
  uint8_t* config;
  uint8_t* sample;
  size_t sample_capacity;
  bool have_current;
  // The track's index, and the sample description whose configuration the
  // last sample used. config keeps the track's primary configuration, and
  // switched the one of a later description.
  size_t number;
  uint32_t description;
  uint8_t* switched;
  size_t switched_size;
};

const char*
mp4_avc_open(const mp4_index* index, size_t track, mp4_avc_reader** out) {
  if (!out) return "Missing AVC reader output.";
  *out = NULL;
  mp4_track_info info;
  if (!index || !mp4_index_track(index, track, &info) ||
      (info.codec != MP4_TAG('a', 'v', 'c', '1') &&
       info.codec != MP4_TAG('a', 'v', 'c', '3'))) {
    return "Selected MP4 track is not AVC.";
  }
  if (info.config_size < 7) return "Missing AVC decoder configuration.";
  mp4_avc_reader* reader = calloc(1, sizeof(*reader));
  if (!reader) return "Cannot allocate MP4 AVC reader.";
  reader->track = info;
  reader->movie_scale = mp4_index_timescale(index);
  reader->index = index;
  reader->number = track;
  // The primary description is the one whose configuration the track reports.
  for (uint32_t i = 1; i <= info.descriptions; i++) {
    mp4_description d;
    if (mp4_index_description(index, track, i, &d) && d.config_offset == info.config_offset &&
        d.config_size == info.config_size) {
      reader->description = i;
      break;
    }
  }
  reader->config = malloc(info.config_size);
  reader->cursor = mp4_index_cursor(index, track);
  const char* error = NULL;
  if (!reader->config || !reader->cursor) {
    error = "Cannot allocate MP4 AVC track state.";
  } else if (!mp4_index_read(index, info.config_offset, reader->config, info.config_size)) {
    error = "Cannot read AVC decoder configuration.";
  } else {
    error = avc_visit_config(reader->config, info.config_size, &reader->length_width, NULL, NULL);
  }
  if (error) {
    mp4_avc_free(reader);
    return error;
  }
  *out = reader;
  return NULL;
}

void
mp4_avc_free(mp4_avc_reader* reader) {
  if (!reader) return;
  mp4_cursor_free(reader->cursor);
  free(reader->config);
  free(reader->switched);
  free(reader->sample);
  free(reader);
}

unsigned
mp4_avc_length_width(const mp4_avc_reader* reader) {
  return reader ? reader->length_width : 0;
}

const char*
mp4_avc_config(mp4_avc_reader* reader, avc_nal_visitor visit, void* context) {
  if (!reader) return "Missing MP4 AVC reader.";
  return avc_visit_config(reader->config, reader->track.config_size, NULL, visit, context);
}

static bool
inside_edit(const mp4_track_info* track, uint32_t movie_scale, int64_t pts) {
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

int
mp4_avc_next(mp4_avc_reader* reader, mp4_avc_packet* packet, const char** error) {
  if (error) *error = NULL;
  if (!reader || !packet) {
    if (error) *error = "Missing MP4 AVC reader or packet output.";
    return -1;
  }
  reader->have_current = false;
  int status = mp4_nal_timing_next(reader->cursor, &reader->track, reader->movie_scale, packet, error);
  if (status > 0) {
    reader->current = packet->sample;
    reader->have_current = true;
  }
  return status;
}

int
mp4_nal_timing_next(mp4_cursor* cursor, const mp4_track_info* track, uint32_t movie_scale,
                    mp4_avc_packet* packet, const char** error) {
  if (error) *error = NULL;
  if (!cursor || !track || !movie_scale || !track->timescale || !packet) {
    if (error) *error = "Invalid MP4 video timing.";
    return -1;
  }
  mp4_avc_packet next = {0};
  int status;
  // Empty samples in the sample table have no NALs to feed.
  do {
    status = mp4_cursor_next(cursor, &next.sample);
  } while (status > 0 && !next.sample.size);
  if (status <= 0) {
    if (status < 0 && error) *error = "Invalid MP4 video sample table.";
    return status;
  }
  if (!mp4_time_ns(next.sample.dts, track->timescale, track->edit_start,
                   track->edit_delay, movie_scale, &next.dts_ns) ||
      !mp4_time_ns(next.sample.pts, track->timescale, track->edit_start,
                   track->edit_delay, movie_scale, &next.pts_ns)) {
    if (error) *error = "MP4 video timestamp is outside the nanosecond clock range.";
    return -1;
  }
  // A sample marked discard (overlapping track fragments) is decoded and
  // not shown, as FFmpeg's decoder drops its picture.
  next.in_edit = !next.sample.discard && inside_edit(track, movie_scale, next.sample.pts);
  *packet = next;
  return 1;
}

// When a sample uses another sample description of the track, take its
// configuration and visit its parameter sets first, as FFmpeg passes the
// new configuration to its decoder with the sample.
static const char*
switch_description(mp4_avc_reader* reader, avc_nal_visitor visit, void* context) {
  uint32_t number = reader->current.description;
  if (reader->track.descriptions < 2 || !number || number == reader->description) return NULL;
  mp4_description d;
  if (!mp4_index_description(reader->index, reader->number, number, &d) ||
      (d.codec != MP4_TAG('a', 'v', 'c', '1') && d.codec != MP4_TAG('a', 'v', 'c', '3')) ||
      d.config_size < 7) {
    return "Missing AVC decoder configuration.";
  }
  uint8_t* config = malloc(d.config_size);
  if (!config) return "Cannot allocate MP4 AVC track state.";
  unsigned width = 0;
  const char* error = NULL;
  if (!mp4_index_read(reader->index, d.config_offset, config, d.config_size)) {
    error = "Cannot read AVC decoder configuration.";
  } else {
    error = avc_visit_config(config, d.config_size, &width, NULL, NULL);
  }
  if (!error && visit) error = avc_visit_config(config, d.config_size, NULL, visit, context);
  if (error) {
    free(config);
    return error;
  }
  free(reader->switched);
  reader->switched = config;
  reader->switched_size = d.config_size;
  reader->length_width = width;
  reader->description = number;
  return NULL;
}

const char*
mp4_avc_sample(mp4_avc_reader* reader, avc_nal_visitor visit, void* context) {
  if (!reader || !reader->have_current) return "No selected MP4 AVC sample.";
  const char* switched = switch_description(reader, visit, context);
  if (switched) return switched;
  size_t size = reader->current.size;
  if (!size || size > MP4_AVC_SAMPLE_LIMIT) return "MP4 AVC sample exceeds the packet budget.";
  if (reader->sample_capacity < size) {
    uint8_t* sample = realloc(reader->sample, size);
    if (!sample) return "Cannot allocate MP4 AVC sample buffer.";
    reader->sample = sample;
    reader->sample_capacity = size;
  }
  if (!mp4_index_read(reader->index, reader->current.offset, reader->sample, size)) {
    return "Cannot read MP4 AVC sample.";
  }
  const char* error = avc_visit_sample(reader->sample, size, reader->length_width, NULL, NULL);
  if (error || !visit) return error;
  return avc_visit_sample(reader->sample, size, reader->length_width, visit, context);
}
