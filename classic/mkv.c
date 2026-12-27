// Matroska and WebM packets. Use the same TrackNumber that won selection
// against the other players. The scanner owns the sequential input.
#include "container.h"
#include "../avi/avi.h"
#include "../ebml/matroska_classic.h"
#include "../ebml/matroska_content.h"
#include "../ebml/viewer_select.h"

#include <stdlib.h>
#include <string.h>

struct movie {
  struct classic_track* track;
  classic_packet_fn packet;
  void* context;
  vp9_play_continue live;
  bool stopped;
};

static void display_size(const struct matroska_codec_track* t, struct classic_track* track) {
  uint64_t w = t->display_width, h = t->display_height;
  if ((!w && !h) || w > UINT32_MAX || h > UINT32_MAX) return;
  if (!t->display_unit) {
    if (!w) w = track->width;
    if (!h) h = track->height;
  } else {
    // Physical units or display aspect ratio. Keep the coded height.
    if (t->display_unit > 3 || !w || !h) return;
    w = (w * track->height + h / 2) / h;
    h = track->height;
  }
  if (w && h && w <= 4 * VP9_PLAY_DIMENSION_LIMIT && h <= 4 * VP9_PLAY_DIMENSION_LIMIT) {
    track->render_width = (uint32_t)w;
    track->render_height = (uint32_t)h;
  }
}

static bool describe(void* context, const struct matroska_codec_track* t) {
  struct movie* m = context;
  struct classic_track* track = m->track;
  if (track->codec || t->codec != MATROSKA_CLASSIC || t->type != 1 ||
      t->pixel_width > UINT32_MAX || t->pixel_height > UINT32_MAX ||
      t->default_duration_ns > INT64_MAX || t->private_size > 1024 * 1024 ||
      (t->private_size && !t->private_data)) return false;
  track->width = (uint32_t)t->pixel_width;
  track->height = (uint32_t)t->pixel_height;
  const uint8_t* config = t->private_data;
  size_t size = (size_t)t->private_size;
  switch (matroska_classic_id(t->codec_id)) {
    case MKV_VP8: track->codec = CLASSIC_VP8; break;
    case MKV_MPEG4: track->codec = CLASSIC_MPEG4; break;
    case MKV_MPEG12: track->codec = CLASSIC_MPEG2; break;
    case MKV_H263: track->codec = CLASSIC_H263; break;
    case MKV_MJPEG: track->codec = CLASSIC_MJPEG; break;
    case MKV_VFW: {
      avi_track vfw = {0};
      if (size < 40 || !avi_vfw_header(&vfw, config, size) || !vfw.codec ||
          vfw.extra_size > size - 40) return false;
      track->codec = (enum classic_kind)vfw.codec;
      track->fourcc = vfw.fourcc;
      if (!track->width) track->width = vfw.width;
      if (!track->height) track->height = vfw.height;
      track->decode_times = true;
      config += 40;
      size = vfw.extra_size;
      break;
    }
    default: return false;
  }
  if (size) {
    track->extra = malloc(size);
    if (!track->extra) return false;
    memcpy(track->extra, config, size);
    track->extra_len = size;
  }
  if (t->encoding_count) {
    // Keep only the immutable frame-scope settings for indexed rereads.
    struct matroska_codec_track settings = *t;
    settings.private_data = NULL;
    settings.private_size = 0;
    struct matroska_codec_track* saved = malloc(sizeof(*saved));
    if (!saved || !matroska_codec_track_copy(saved, &settings)) {
      free(saved);
      return false;
    }
    track->container = saved;
  }
  display_size(t, track);
  track->default_duration_ns = t->default_duration_ns;
  track->color = (struct vp9_container_color){t->colour_matrix, t->colour_range,
                                              t->colour_transfer, t->colour_primaries};
  return true;
}

void classic_mkv_release(struct classic_track* track) {
  if (track && track->container) {
    matroska_codec_track_free(track->container);
    free(track->container);
    track->container = NULL;
  }
}

struct classic_mkv_reader {
  struct matroska_frame_decoder decoder;
};

void classic_mkv_reader_free(struct classic_mkv_reader* reader) {
  if (reader) {
    matroska_frame_decoder_free(&reader->decoder);
    free(reader);
  }
}

bool classic_mkv_expand(const struct classic_track* track, const uint8_t** bytes,
                        size_t* size, struct classic_mkv_reader** reader) {
  if (!track->container) return true;
  // Shared indexes hold only immutable settings. Each player owns a
  // separate decoder and can reuse its buffers across packets.
  if (!*reader) {
    *reader = malloc(sizeof(**reader));
    if (!*reader) return false;
    matroska_frame_decoder_init(&(*reader)->decoder, track->container, VP9_PLAY_PACKET_LIMIT);
  }
  const uint8_t* frame;
  size_t length;
  if (matroska_frame_decode(&(*reader)->decoder, *bytes, *size, &frame, &length)) return false;
  *bytes = frame;
  *size = length;
  return true;
}

static bool deliver(void* context, const struct matroska_codec_packet* p) {
  struct movie* m = context;
  if ((m->live && !m->live(m->context)) || !p->has_pts || !p->lace_count ||
      p->size > VP9_PLAY_PACKET_LIMIT || (p->size && !p->data)) return false;
  struct classic_sample s = {
      .offset = p->offset, .size = (size_t)p->size, .data = p->data, .key = p->random_access,
      .pts_ns = p->pts_ns, .duration_ns = p->duration_ns > 0
          ? (uint64_t)p->duration_ns / p->lace_count : m->track->default_duration_ns,
  };
  m->stopped = !m->packet(m->context, &s);
  return !m->stopped;
}

enum vp9_video_result classic_mkv_extract(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail) {
  if (!file || !track || (live && !live(context))) return VP9_VIDEO_ERROR;
  struct viewer_video_choice choice;
  enum vp9_video_result selected = viewer_detect_video(file, &choice, live, context);
  if (selected != VP9_VIDEO_COMPLETE) return selected;
  if (choice.codec != VIEWER_VIDEO_CLASSIC || !choice.track) return VP9_VIDEO_NO_TRACK;
  return classic_mkv_extract_from(file, track, packet, live, context, detail,
                                  choice.track, 0, NULL);
}

enum vp9_video_result classic_mkv_extract_from(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail,
    uint64_t number, uint64_t cluster, size_t* budget) {
  if (!file || !track || !number || (live && !live(context))) return VP9_VIDEO_ERROR;
  struct movie m = {.track = track, .packet = packet, .live = live, .context = context};
  const struct matroska_scan_options options = {
      .only_track = number, .map_classic = true, .chunk_size = 65536,
      .start_cluster_offset = cluster, .read_budget = budget,
      .codec_mask = UINT32_C(1) << MATROSKA_CLASSIC, .metadata_only = !packet,
      .read_live = live, .read_context = context, .read_payloads = true,
      .allow_header_stripping = true, .allow_zlib = true,
  };
  if (fseek(file, 0, SEEK_SET) ||
      (!matroska_scan_with_options(file, &options, &m, describe, deliver) && !m.stopped) ||
      !track->codec) {
    if (detail) *detail = "Cannot read the selected Matroska video track.";
    return VP9_VIDEO_ERROR;
  }
  return VP9_VIDEO_COMPLETE;
}
