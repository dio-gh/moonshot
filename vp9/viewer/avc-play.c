// Play H.264 video from MP4 sample tables or Matroska blocks. The Wuffs h264
// host decodes pictures on its own frame threads and returns them in output
// order. MP4 sample tables give the index directly: no pass over the media
// data. A Matroska index needs a pass over every Cluster, so playback from the
// start streams blocks from the scanner while the viewer builds the index in
// the background, and only seeks and reverse playback wait for it.
#include "avc-play.h"
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#include "video-file.h"
#include "picture-costs.h"
#include "../../mp4/mp4_avc.h"
#include "../../mp4/mp4_index.h"
#include "../../mp4/mp4_time.h"
#include "../../h264/h264_host.h"
#include "../../ebml/matroska_avc_aac.h"
#include "../../ebml/matroska_content.h"
#include "../../ebml/viewer_select.h"
#include "hdr-video.h"

#define NO_DISPLAY UINT32_MAX

enum {
  SAMPLE_LIMIT = 16 * 1024 * 1024,
  MAX_THREADS = 12,
  WINDOW_BYTES = 192 * 1024 * 1024,
  WINDOW_PICTURES = 120,
  SCAN_CHUNK = 64 * 1024,  // The scanner's largest sequential read.
};

typedef struct {
  uint64_t offset;
  int64_t pts;
  uint32_t size;
  uint32_t duration;  // MP4 media ticks. Zero for Matroska.
  uint32_t display;   // NO_DISPLAY outside the movie edit.
  uint32_t description;  // MP4 sample description, one-based. Zero for Matroska.
} sample_entry;

// An MP4 sample description's decoder configuration.
struct avc_description {
  uint8_t* config;  // AVCDecoderConfigurationRecord, or NULL when unusable.
  size_t config_size;
  unsigned length_width;
};

enum avc_container { AVC_MP4, AVC_MATROSKA };

// Restart check verdicts for a file session (checked_restart and the Cue
// path), keyed by restart sample (indexed) or block offset (Cues). A
// verdict is complete once the check pass settled: tainted pictures were
// shown up to tainted_pts at most (INT64_MIN: none), so the restart holds
// for every later target. A pass that stopped at a tainted picture only
// tells that targets up to tainted_pts fail. unsafe: long-term marking.
struct check_verdict {
  uint64_t key;
  int64_t tainted_pts;
  bool settled;
  bool unsafe;
  unsigned kind;  // VIEWER_RESTART_* of a settled verdict.
  // Indexed: long-term marking before the restart voids its strict verdict;
  // decoding restarts at the IDR (or first sample) fallback instead.
  bool has_fallback;
  uint64_t fallback;
};

struct verdict_cache {
  SRWLOCK lock;
  struct check_verdict* items;
  size_t count, capacity;
};

// Long-term marking known so far in a file session (long_term_before):
// samples [lo, hi) in decoding order were scanned; IDRs, resets (IDR or
// MMCO 5) and long-term markings found there, ascending.
struct sample_list {
  uint32_t* items;
  size_t count, capacity;
};

struct marking_state {
  SRWLOCK lock;
  bool active;
  uint32_t lo, hi;
  bool configured;  // The parameter sets of description were fed.
  uint32_t description;
  struct h264_marking_scan* scan;
  struct sample_list idrs, resets, marks;
};

struct avc_play_index {
  LONG references;
  struct verdict_cache verdicts;
  struct marking_state marking;
  struct video_file_stamp stamp;
  struct vp9_video_timing timing;
  sample_entry* samples;
  uint32_t sample_count;
  uint32_t* display;    // Display index to sample number (decode order).
  uint32_t* restart;    // Display index to the sample where decoding starts.
  uint32_t* keyframes;  // Display indices of sync samples, ascending.
  size_t keyframe_count;
  uint8_t* config;      // AVCDecoderConfigurationRecord.
  size_t config_size;
  unsigned length_width;
  // Every sample description of an MP4 track with more than one. A sample
  // of another description than the one before it first feeds its
  // configuration's parameter sets, as FFmpeg passes the new configuration
  // to its decoder with the sample (libavformat/mov.c, mov_read_packet).
  struct avc_description* descriptions;
  uint32_t description_count;
  h264_sps_info sps;
  size_t frame_bytes;
  enum avc_container container;
  uint64_t track;       // MP4 track ID or Matroska TrackNumber.
  // The MP4 track's presentation transform, axis-aligned: a picture point
  // (p, q) is shown at (a p + c q, b p + d q) with each of a, b, c, d being
  // -1, 0 or 1, then shifted to start at zero. The identity for Matroska.
  int8_t orient[4];
  // Set once a run finds the decoder's output order disagreeing with the
  // container's times (see emit). Restarts then begin one sync sample
  // earlier, so that the leading pictures of an open GOP, which the
  // container's order cannot place, have their references.
  volatile LONG by_output;
  // A Matroska track's ContentEncoding, which each reader undoes with its
  // own matroska_content.h decoder. Zero (no encoding) for MP4.
  struct matroska_codec_track content;
  // The container's colour description (hdr.md section 2): MP4 colr and HDR
  // boxes, or Matroska Colour. Zero code points when absent.
  struct vp9_container_color colour;
  struct hdr_container container_hdr;
};

static void mp4_colour(struct avc_play_index* idx, const mp4_track_info* info) {
  if (info->colour) {
    idx->colour = (struct vp9_container_color){info->matrix, info->full_range ? 2 : 0,
                                               info->transfer, info->primaries};
  }
  struct hdr_container* c = &idx->container_hdr;
  const mp4_hdr_boxes* b = &info->hdr;
  c->has_mdcv = b->has_mdcv;
  c->has_clli = b->has_clli;
  c->has_smdm = b->has_smdm;
  c->has_coll = b->has_coll;
  memcpy(c->mdcv, b->mdcv, sizeof c->mdcv);
  memcpy(c->clli, b->clli, sizeof c->clli);
  memcpy(c->smdm, b->smdm, sizeof c->smdm);
  memcpy(c->coll, b->coll, sizeof c->coll);
}

static void matroska_colour(struct vp9_container_color* colour, struct hdr_container* hdr,
                            const struct matroska_codec_track* track) {
  *colour = (struct vp9_container_color){track->colour_matrix, track->colour_range,
                                         track->colour_transfer, track->colour_primaries};
  *hdr = track->hdr;
}

struct avc_reverse_cache {
  struct avc_play_index* index;
  uint64_t first;
  uint64_t through;
  unsigned stored;
  struct vp9_play_frame pictures[WINDOW_PICTURES];
};

// ---------------- Index

// The usable configuration of an MP4 sample description, or NULL for the
// track's primary one.
static const struct avc_description* sample_description(const struct avc_play_index* idx,
                                                        uint32_t number) {
  if (!number || number > idx->description_count) return NULL;
  const struct avc_description* d = &idx->descriptions[number - 1];
  return d->config ? d : NULL;
}

void avc_play_index_retain(struct avc_play_index* idx) {
  if (idx) InterlockedIncrement(&idx->references);
}

void avc_play_index_release(struct avc_play_index* idx) {
  if (idx && InterlockedDecrement(&idx->references) == 0) {
    free(idx->samples);
    free(idx->display);
    free(idx->restart);
    free(idx->keyframes);
    free(idx->config);
    matroska_codec_track_free(&idx->content);
    for (uint32_t i = 0; i < idx->description_count; ++i) free(idx->descriptions[i].config);
    free(idx->descriptions);
    free(idx->verdicts.items);
    free(idx->marking.idrs.items);
    free(idx->marking.resets.items);
    free(idx->marking.marks.items);
    h264_marking_scan_free(idx->marking.scan);
    free(idx);
  }
}

typedef struct {
  int64_t pts;
  uint32_t sample;
} order_entry;

static int compare_order(const void* a, const void* b) {
  const order_entry* x = a;
  const order_entry* y = b;
  if (x->pts != y->pts) return x->pts < y->pts ? -1 : 1;
  return (x->sample > y->sample) - (x->sample < y->sample);
}

static int compare_u32(const void* a, const void* b) {
  uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
  return (x > y) - (x < y);
}

struct sps_probe {
  h264_sps_info* info;
  bool found;
};

static const char* probe_nal(void* context, uint8_t* nal, size_t size) {
  struct sps_probe* p = context;
  if (!p->found && size && (nal[0] & 31) == 7) p->found = !h264_probe_sps(nal, size, p->info);
  return NULL;
}

static int64_t ticks_ns(uint64_t ticks, uint32_t scale) {
  if (!scale || ticks / scale > (uint64_t)INT64_MAX / 1000000000u - 1) return INT64_MAX;
  return (int64_t)(ticks / scale) * 1000000000 + (int64_t)((ticks % scale) * 1000000000u / scale);
}

static size_t find_track(const mp4_index* mp4) {
  for (size_t i = 0; i < mp4_index_track_count(mp4); ++i) {
    mp4_track_info t;
    if (mp4_index_track(mp4, i, &t) &&
        (t.codec == MP4_TAG('a', 'v', 'c', '1') || t.codec == MP4_TAG('a', 'v', 'c', '3'))) return i;
  }
  return SIZE_MAX;
}

// Number the count samples not marked NO_DISPLAY in presentation order, by
// time and then decode order, and derive restarts and keyframes from the
// sync samples, which syncs lists in decode order.
static const char* order_samples(struct avc_play_index* idx, const uint32_t* syncs,
                                 size_t sync_count, uint64_t count) {
  order_entry* order = malloc((count ? count : 1) * sizeof(*order));
  idx->display = malloc((count ? count : 1) * sizeof(uint32_t));
  idx->restart = malloc((count ? count : 1) * sizeof(uint32_t));
  idx->keyframes = malloc((sync_count ? sync_count : 1) * sizeof(uint32_t));
  if (!order || !idx->display || !idx->restart || !idx->keyframes) {
    free(order);
    return "Cannot allocate the H.264 display index.";
  }
  size_t n = 0;
  for (uint32_t i = 0; i < idx->sample_count; ++i) {
    if (idx->samples[i].display != NO_DISPLAY) order[n++] = (order_entry){idx->samples[i].pts, i};
  }
  qsort(order, n, sizeof(*order), compare_order);
  for (size_t d = 0; d < n; ++d) {
    idx->display[d] = order[d].sample;
    idx->samples[order[d].sample].display = (uint32_t)d;
  }
  free(order);

  // Decoding for display d restarts at the latest sync sample that precedes
  // every sample shown at or after d, and is itself shown no later than d.
  // The second rule skips the leading pictures of an open GOP.
  uint32_t lowest = UINT32_MAX;
  for (uint64_t d = count; d-- > 0;) {
    if (idx->display[d] < lowest) lowest = idx->display[d];
    size_t lo = 0, hi = sync_count;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (syncs[mid] <= lowest) lo = mid + 1;
      else hi = mid;
    }
    uint32_t restart = 0;
    while (lo > 0) {
      uint32_t candidate = syncs[lo - 1];
      uint32_t shown = idx->samples[candidate].display;
      if (shown == NO_DISPLAY || shown <= d) {
        restart = candidate;
        break;
      }
      --lo;
    }
    idx->restart[d] = restart;
  }
  for (size_t i = 0; i < sync_count; ++i) {
    uint32_t shown = idx->samples[syncs[i]].display;
    if (shown != NO_DISPLAY) idx->keyframes[idx->keyframe_count++] = shown;
  }
  qsort(idx->keyframes, idx->keyframe_count, sizeof(uint32_t), compare_u32);
  idx->timing.count = count;
  return NULL;
}

// The track header's matrix (ISO/IEC 14496-12 8.3.2) as one of the eight
// axis-aligned transforms. FFmpeg's command line applies the same eight with
// transpose, hflip and vflip. Any other matrix, a rotation by some other
// angle, a scale or a shear, is not applied.
static int sign(int32_t v) {
  return (v > 0) - (v < 0);
}

static void set_orientation(struct avc_play_index* idx, const int32_t m[9]) {
  int a = sign(m[0]), b = sign(m[1]), c = sign(m[3]), d = sign(m[4]);
  bool straight = a && d && !b && !c, turned = b && c && !a && !d;
  if (!straight && !turned) a = d = 1, b = c = 0;
  idx->orient[0] = (int8_t)a;
  idx->orient[1] = (int8_t)b;
  idx->orient[2] = (int8_t)c;
  idx->orient[3] = (int8_t)d;
}

static const char* index_samples(struct avc_play_index* idx, mp4_index* mp4, size_t track,
                                 vp9_play_continue keep_going, void* context, bool* cancelled) {
  mp4_track_info info;
  if (!mp4_index_track(mp4, track, &info)) return "Cannot read the MP4 H.264 track.";
  mp4_avc_reader* reader = NULL;
  const char* error = mp4_avc_open(mp4, track, &reader);
  if (error) return error;
  idx->length_width = mp4_avc_length_width(reader);
  set_orientation(idx, info.display);
  mp4_colour(idx, &info);
  idx->config = malloc(info.config_size);
  idx->config_size = info.config_size;
  if (!idx->config || !mp4_index_read(mp4, info.config_offset, idx->config, info.config_size)) {
    mp4_avc_free(reader);
    return "Cannot read the AVC decoder configuration.";
  }
  if (info.descriptions > 1) {
    idx->descriptions = calloc(info.descriptions, sizeof(*idx->descriptions));
    if (!idx->descriptions) {
      mp4_avc_free(reader);
      return "Cannot allocate the AVC decoder configurations.";
    }
    idx->description_count = info.descriptions;
    for (uint32_t i = 0; i < info.descriptions; ++i) {
      mp4_description d;
      struct avc_description* e = &idx->descriptions[i];
      if (!mp4_index_description(mp4, track, i + 1, &d) ||
          (d.codec != MP4_TAG('a', 'v', 'c', '1') && d.codec != MP4_TAG('a', 'v', 'c', '3')) ||
          d.config_size < 7 || !(e->config = malloc(d.config_size))) {
        continue;
      }
      e->config_size = d.config_size;
      if (!mp4_index_read(mp4, d.config_offset, e->config, d.config_size) ||
          avc_visit_config(e->config, e->config_size, &e->length_width, NULL, NULL)) {
        free(e->config);
        e->config = NULL;
      }
    }
  }
  size_t capacity = 0, sync_count = 0, sync_capacity = 0, in_edit = 0;
  uint32_t* syncs = NULL;
  // The last displayed sample in media ticks, to round its end time once.
  int64_t last_ticks = INT64_MIN;
  uint32_t last_ticks_duration = 0;
  for (;;) {
    mp4_avc_packet packet;
    int status = mp4_avc_next(reader, &packet, &error);
    if (status <= 0) break;
    if ((idx->sample_count & 0xFFFF) == 0 && keep_going && !keep_going(context)) {
      *cancelled = true;
      break;
    }
    if (idx->sample_count >= 0x7FFFFFFF) {
      error = "Too many H.264 samples.";
      break;
    }
    if (idx->sample_count == capacity) {
      size_t n = capacity ? capacity * 2 : 4096;
      sample_entry* s = realloc(idx->samples, n * sizeof(*s));
      if (!s) {
        error = "Cannot allocate the H.264 sample index.";
        break;
      }
      idx->samples = s;
      capacity = n;
    }
    if (packet.sample.sync) {
      if (sync_count == sync_capacity) {
        size_t n = sync_capacity ? sync_capacity * 2 : 256;
        uint32_t* s = realloc(syncs, n * sizeof(*s));
        if (!s) {
          error = "Cannot allocate the H.264 sync index.";
          break;
        }
        syncs = s;
        sync_capacity = n;
      }
      syncs[sync_count++] = idx->sample_count;
    }
    idx->samples[idx->sample_count++] = (sample_entry){packet.sample.offset, packet.pts_ns,
        packet.sample.size, packet.sample.duration, packet.in_edit ? 0 : NO_DISPLAY,
        packet.sample.description};
    in_edit += packet.in_edit;
    if (packet.in_edit && packet.sample.pts > last_ticks) {
      last_ticks = packet.sample.pts;
      last_ticks_duration = packet.sample.duration;
    }
  }
  mp4_avc_free(reader);
  if (!error && !*cancelled && !idx->sample_count) error = "The MP4 H.264 track has no samples.";
  if (!error && !*cancelled) error = order_samples(idx, syncs, sync_count, in_edit);
  free(syncs);
  if (error || *cancelled) return error;

  uint64_t count = idx->timing.count;
  if (count) {
    const sample_entry* last = &idx->samples[idx->display[count - 1]];
    int64_t duration = ticks_ns(last->duration, info.timescale);
    if (duration <= 0 || duration == INT64_MAX) {
      duration = count > 1 ? last->pts - idx->samples[idx->display[count - 2]].pts : 0;
      if (duration <= 0) duration = 33333333;
    }
    idx->timing.first_pts_ns = idx->samples[idx->display[0]].pts;
    idx->timing.end_pts_ns = last->pts > INT64_MAX - duration ? INT64_MAX : last->pts + duration;
    // Sample times round down to nanoseconds. Round the end once, from media
    // ticks, so it is not one nanosecond early with timescales such as 90 kHz
    // and a tenth seek that lands on a picture boundary finds that picture.
    int64_t end_ns;
    if (last_ticks_duration && last_ticks <= INT64_MAX - last_ticks_duration &&
        mp4_time_ns(last_ticks + last_ticks_duration, info.timescale, info.edit_start,
                    info.edit_delay, mp4_index_timescale(mp4), &end_ns) && end_ns > last->pts) {
      idx->timing.end_pts_ns = end_ns;
    }
    if (info.edit_start >= 0) {
      int64_t edit_end = ticks_ns(info.edit_delay + info.edit_duration, mp4_index_timescale(mp4));
      if (edit_end > last->pts && edit_end < idx->timing.end_pts_ns) idx->timing.end_pts_ns = edit_end;
    }
  }
  return NULL;
}

// The SPS gives the picture size and the reverse window budget. An avc3 MP4
// or a Matroska track may carry its parameter sets in the samples only.
static const char* probe_picture(struct avc_play_index* idx, FILE* source) {
  struct sps_probe probe = {&idx->sps, false};
  avc_visit_config(idx->config, idx->config_size, NULL, probe_nal, &probe);
  if (!probe.found && idx->sample_count) {
    const sample_entry* s = &idx->samples[0];
    uint8_t* data = s->size && s->size <= SAMPLE_LIMIT ? malloc(s->size) : NULL;
    struct matroska_frame_decoder content;
    matroska_frame_decoder_init(&content, &idx->content, SAMPLE_LIMIT);
    const uint8_t* frame;
    size_t size;
    if (data && !_fseeki64(source, (int64_t)s->offset, SEEK_SET) &&
        fread(data, 1, s->size, source) == s->size &&
        !matroska_frame_decode(&content, data, s->size, &frame, &size)) {
      // The NAL visitors leave the sample unchanged.
      avc_visit_sample((uint8_t*)frame, size, idx->length_width, probe_nal, &probe);
    }
    matroska_frame_decoder_free(&content);
    free(data);
  }
  if (!probe.found) return "Missing or unsupported H.264 sequence parameter set.";
  unsigned w = idx->sps.width, h = idx->sps.height;
  if (!vp9_play_valid_dimensions(w, h)) return "Unsupported H.264 picture size.";
  unsigned format = idx->sps.chroma_format, sx = format != 3, sy = format < 2;
  idx->frame_bytes = ((size_t)w * h + 2 * (size_t)((w + sx) >> sx) * ((h + sy) >> sy)) *
                     (idx->sps.bit_depth > 8 ? 2 : 1);
  return NULL;
}

static enum vp9_video_result build_mp4_index(FILE* source, struct avc_play_index* idx,
    vp9_play_continue keep_going, void* context, bool* cancelled, const char** detail) {
  const char* refusal = NULL;
  mp4_index* mp4 = mp4_index_open_checked(source, &refusal);
  if (!mp4) {
    *detail = refusal ? refusal : "Could not read the MP4 track index.";
    return VP9_VIDEO_ERROR;
  }
  size_t track = find_track(mp4);
  if (track == SIZE_MAX) {
    mp4_index_free(mp4);
    *detail = "No H.264 video track in this MP4.";
    return VP9_VIDEO_NO_TRACK;
  }
  mp4_track_info info;
  if (mp4_index_track(mp4, track, &info)) idx->track = info.id;
  const char* error = index_samples(idx, mp4, track, keep_going, context, cancelled);
  mp4_index_free(mp4);
  if (!error && !*cancelled) error = probe_picture(idx, source);
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}

// ---------------- Matroska

static bool matroska_source(FILE* source) {
  static const uint8_t magic[4] = {0x1A, 0x45, 0xDF, 0xA3};
  uint8_t head[4];
  fpos_t position;
  if (!source || fgetpos(source, &position)) return false;
  bool found = !fseek(source, 0, SEEK_SET) && fread(head, 1, 4, source) == 4 &&
               !memcmp(head, magic, 4);
  return !fsetpos(source, &position) && found;
}

struct late_choice {
  // The first track of each rank: 2 for a disabled track, plus 1 for a
  // non-default one.
  uint64_t first[4];
};

static bool late_track(void* opaque, const struct matroska_codec_track* track) {
  struct late_choice* c = opaque;
  unsigned rank = 2u * !track->enabled + !track->flag_default;
  if (!c->first[rank]) c->first[rank] = track->number;
  return true;
}

enum vp9_video_result avc_play_matroska_track(FILE* source, uint64_t* track,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct viewer_video_choice choice;
  enum vp9_video_result result = viewer_detect_video(source, &choice, keep_going, context);
  if (result == VP9_VIDEO_COMPLETE && choice.codec == VIEWER_VIDEO_AVC) {
    *track = choice.track;
    return VP9_VIDEO_COMPLETE;
  }
  if (result != VP9_VIDEO_ERROR) {
    *detail = "No enabled H.264 video track is selected in this Matroska file.";
    return result == VP9_VIDEO_COMPLETE ? VP9_VIDEO_NO_TRACK : result;
  }
  *detail = "Cannot read a supported video track from this file.";
  if ((keep_going && !keep_going(context)) || !matroska_source(source)) return VP9_VIDEO_ERROR;
  // Only the packet scanner follows the SeekHead to an Info or Tracks element
  // stored after the Clusters. It selects among H.264 tracks alone, by the
  // same rule: the first enabled default track, else the first enabled one,
  // else, as FFmpeg ignores FlagEnabled, the first disabled default track
  // or the first disabled one.
  fpos_t position;
  if (fgetpos(source, &position) || fseek(source, 0, SEEK_SET)) return VP9_VIDEO_ERROR;
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .metadata_only = true,
                                          .codec_mask = UINT32_C(1) << MATROSKA_AVC,
                                          .map_disabled = true,
                                          .allow_header_stripping = true,
                                          .allow_zlib = true};
  struct late_choice c = {0};
  bool okay = matroska_scan_with_options(source, &options, &c, late_track, NULL);
  if (fsetpos(source, &position) || !okay) return VP9_VIDEO_ERROR;
  for (unsigned rank = 0; rank < 4; ++rank) {
    if (c.first[rank]) {
      *track = c.first[rank];
      return VP9_VIDEO_COMPLETE;
    }
  }
  return VP9_VIDEO_ERROR;
}

// The scanner calls back between its own sequential reads of source. Read the
// CodecPrivate range and restore the position the scanner continues from.
static const char* read_matroska_config(FILE* source, const struct matroska_codec_track* track,
                                        uint8_t** config, size_t* size, unsigned* length_width) {
  if (track->codec != MATROSKA_AVC) return "The selected Matroska track is not H.264.";
  int64_t resume = _ftelli64(source);
  size_t bytes = (size_t)track->private_size;
  uint8_t* data = bytes && bytes == track->private_size ? malloc(bytes) : NULL;
  // A CodecPrivate that ContentEncodings cover comes decoded.
  if (data && track->private_data) memcpy(data, track->private_data, bytes);
  bool read = resume >= 0 && data && track->private_offset <= INT64_MAX &&
              (track->private_data ||
               (!_fseeki64(source, (int64_t)track->private_offset, SEEK_SET) &&
                fread(data, 1, bytes, source) == bytes));
  if (resume < 0 || _fseeki64(source, resume, SEEK_SET) || !read) {
    free(data);
    return "Cannot read the Matroska H.264 decoder configuration.";
  }
  const char* error = avc_visit_config(data, bytes, length_width, NULL, NULL);
  if (error) {
    free(data);
    return error;
  }
  free(*config);
  *config = data;
  *size = bytes;
  return NULL;
}

struct matroska_build {
  struct avc_play_index* idx;
  FILE* source;
  size_t capacity;
  uint32_t* syncs;
  size_t sync_count, sync_capacity;
  uint64_t default_duration;
  vp9_play_continue keep_going;
  void* context;
  bool cancelled;
  bool have_track;
  const char* error;
  // A compressed track's frames are decoded to find those that fail.
  struct matroska_frame_decoder content;
  uint8_t* stored;
  size_t stored_capacity;
  // The previous block's time, for a laced frame without one.
  int64_t previous_pts;
  bool have_pts;
};

// A laced frame after one of no ticks has no timestamp in FFmpeg either
// (the scanner's time_laces). As the VP9 viewer does, it is shown at the
// previous picture's time, in decoding order; ffplay instead spaces such
// pictures by its guessed frame rate. Only the first frame cannot borrow.
static bool block_pts(const struct matroska_codec_packet* p, int64_t* previous, bool* have,
                      int64_t* pts) {
  if (p->has_pts) {
    *previous = p->pts_ns;
    *have = true;
  }
  *pts = *previous;
  return *have;
}

static bool index_track(void* opaque, const struct matroska_codec_track* track) {
  struct matroska_build* b = opaque;
  struct avc_play_index* idx = b->idx;
  if (b->have_track) {
    b->error = "Duplicate Matroska H.264 track.";
    return false;
  }
  b->have_track = true;
  b->default_duration = track->default_duration_ns;
  matroska_colour(&idx->colour, &idx->container_hdr, track);
  matroska_frame_decoder_init(&b->content, track, SAMPLE_LIMIT);
  // Samples decode after the scan, with the index's own copy.
  if (!matroska_codec_track_copy(&idx->content, track)) {
    b->error = "Cannot allocate the Matroska H.264 track.";
    return false;
  }
  b->error = read_matroska_config(b->source, track, &idx->config, &idx->config_size,
                                  &idx->length_width);
  return !b->error;
}

// A compressed block that does not decode, or decodes to nothing, is left out
// of the index, as FFmpeg's matroskadec drops it (matroska_decode_buffer,
// matroska_parse_frame). The scanner calls
// back between its own sequential reads, so the read restores the position.
static bool undecodable_block(struct matroska_build* b, const struct matroska_codec_packet* p,
                              bool* drop) {
  *drop = false;
  if (p->size > b->stored_capacity) {
    uint8_t* grown = realloc(b->stored, (size_t)p->size);
    if (!grown) {
      b->error = "Cannot allocate an H.264 sample buffer.";
      return false;
    }
    b->stored = grown;
    b->stored_capacity = (size_t)p->size;
  }
  int64_t resume = _ftelli64(b->source);
  bool read = resume >= 0 && p->offset <= INT64_MAX &&
              !_fseeki64(b->source, (int64_t)p->offset, SEEK_SET) &&
              fread(b->stored, 1, (size_t)p->size, b->source) == p->size;
  if (resume < 0 || _fseeki64(b->source, resume, SEEK_SET) || !read) {
    b->error = "Cannot read an H.264 sample.";
    return false;
  }
  const uint8_t* frame;
  size_t size;
  const char* error = matroska_frame_decode(&b->content, b->stored, (size_t)p->size, &frame, &size);
  if (error == matroska_frame_undecodable) {
    *drop = true;
  } else if (error) {
    b->error = error;
    return false;
  }
  return true;
}

static bool index_packet(void* opaque, const struct matroska_codec_packet* p) {
  struct matroska_build* b = opaque;
  struct avc_play_index* idx = b->idx;
  if ((idx->sample_count & 0xFFF) == 0 && b->keep_going && !b->keep_going(b->context)) {
    b->cancelled = true;
    return false;
  }
  int64_t pts;
  if (!block_pts(p, &b->previous_pts, &b->have_pts, &pts) || !p->size || p->size > SAMPLE_LIMIT) {
    b->error = "Invalid or oversized Matroska H.264 block.";
    return false;
  }
  if (matroska_frame_may_drop(&idx->content)) {
    bool drop;
    if (!undecodable_block(b, p, &drop)) return false;
    if (drop) return true;
  }
  if (idx->sample_count >= 0x7FFFFFFF) {
    b->error = "Too many H.264 samples.";
    return false;
  }
  if (idx->sample_count == b->capacity) {
    size_t n = b->capacity ? b->capacity * 2 : 4096;
    sample_entry* s = realloc(idx->samples, n * sizeof(*s));
    if (!s) {
      b->error = "Cannot allocate the H.264 sample index.";
      return false;
    }
    idx->samples = s;
    b->capacity = n;
  }
  if (p->random_access) {
    if (b->sync_count == b->sync_capacity) {
      size_t n = b->sync_capacity ? b->sync_capacity * 2 : 256;
      uint32_t* s = realloc(b->syncs, n * sizeof(*s));
      if (!s) {
        b->error = "Cannot allocate the H.264 sync index.";
        return false;
      }
      b->syncs = s;
      b->sync_capacity = n;
    }
    b->syncs[b->sync_count++] = idx->sample_count;
  }
  idx->samples[idx->sample_count++] = (sample_entry){p->offset, pts, (uint32_t)p->size, 0, 0, 0};
  return true;
}

// Block timestamps are presentation times, as FFmpeg's matroskadec reads
// them: (Cluster Timestamp + signed Block delta) x TimestampScale. Every block
// of the track is one picture, presented in timestamp order. The last one
// lasts DefaultDuration, else the interval before it.
static enum vp9_video_result build_matroska_index(FILE* source, struct avc_play_index* idx,
    vp9_play_continue keep_going, void* context, bool* cancelled, const char** detail) {
  enum vp9_video_result result = avc_play_matroska_track(source, &idx->track, keep_going,
                                                         context, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  idx->container = AVC_MATROSKA;
  if (fseek(source, 0, SEEK_SET)) {
    *detail = "Cannot read the Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  struct matroska_build b = {.idx = idx, .source = source, .keep_going = keep_going,
                             .context = context};
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .only_track = idx->track,
                                          .allow_header_stripping = true,
                                          .allow_zlib = true};
  bool okay = matroska_scan_with_options(source, &options, &b, index_track, index_packet);
  if (b.have_track) matroska_frame_decoder_free(&b.content);
  free(b.stored);
  *cancelled = b.cancelled;
  const char* error = b.error;
  if (!error && !b.cancelled && (!okay || !b.have_track)) {
    error = "Cannot read the Matroska H.264 blocks.";
  }
  if (!error && !b.cancelled && !idx->sample_count) error = "The Matroska H.264 track has no blocks.";
  if (!error && !b.cancelled) error = order_samples(idx, b.syncs, b.sync_count, idx->sample_count);
  free(b.syncs);
  if (!error && !b.cancelled) {
    uint64_t count = idx->timing.count;
    const sample_entry* last = &idx->samples[idx->display[count - 1]];
    int64_t duration = b.default_duration && b.default_duration <= INT64_MAX ?
        (int64_t)b.default_duration : 0;
    if (!duration) duration = count > 1 ? last->pts - idx->samples[idx->display[count - 2]].pts : 0;
    if (duration <= 0) duration = 33333333;
    idx->timing.first_pts_ns = idx->samples[idx->display[0]].pts;
    idx->timing.end_pts_ns = last->pts > INT64_MAX - duration ? INT64_MAX : last->pts + duration;
    error = probe_picture(idx, source);
  }
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}

enum vp9_video_result avc_play_build_index(FILE* source, struct avc_play_index** out,
    vp9_play_continue keep_going, void* context, const char** detail) {
  *out = NULL;
  struct video_file_stamp stamp;
  if (!file_stamp(source, &stamp)) {
    *detail = "H.264 playback requires a regular MP4 or Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  struct avc_play_index* idx = calloc(1, sizeof(*idx));
  if (!idx) {
    *detail = "Cannot allocate the H.264 index.";
    return VP9_VIDEO_ERROR;
  }
  idx->references = 1;
  idx->orient[0] = idx->orient[3] = 1;
  idx->stamp = stamp;
  bool cancelled = false;
  const char* error = NULL;
  enum vp9_video_result result = matroska_source(source)
      ? build_matroska_index(source, idx, keep_going, context, &cancelled, &error)
      : build_mp4_index(source, idx, keep_going, context, &cancelled, &error);
  if (result == VP9_VIDEO_COMPLETE && !cancelled && !same_file(source, &idx->stamp)) {
    error = "The file changed while building the H.264 index.";
    result = VP9_VIDEO_ERROR;
  }
  if (result != VP9_VIDEO_COMPLETE || cancelled) {
    avc_play_index_release(idx);
    *detail = error && !cancelled ? error : "H.264 indexing stopped.";
    return result == VP9_VIDEO_COMPLETE ? VP9_VIDEO_ERROR : result;
  }
  *out = idx;
  return VP9_VIDEO_COMPLETE;
}

static const char* profile_name(unsigned profile) {
  switch (profile) {
    case 66: return "Baseline";
    case 77: return "Main";
    case 88: return "Extended";
    case 100: return "High";
    case 110: return "High 10";
    case 122: return "High 4:2:2";
    case 244: return "High 4:4:4 Predictive";
    default: return NULL;
  }
}

bool avc_play_index_describe(const struct avc_play_index* idx, char* text, size_t capacity) {
  if (!idx || !text || !capacity) return false;
  const char* profile = profile_name(idx->sps.profile);
  char unknown[24];
  if (!profile) {
    snprintf(unknown, sizeof unknown, "profile %u", idx->sps.profile);
    profile = unknown;
  }
  int n = snprintf(text, capacity, "H.264 %s, %ux%u, %s track %llu", profile,
                   idx->sps.width, idx->sps.height,
                   idx->container == AVC_MATROSKA ? "Matroska" : "MP4",
                   (unsigned long long)idx->track);
  return n > 0 && (size_t)n < capacity;
}

enum vp9_video_result avc_play_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct avc_play_index* idx = NULL;
  enum vp9_video_result result = avc_play_build_index(source, &idx, keep_going, context, detail);
  if (idx) *timing = idx->timing;
  avc_play_index_release(idx);
  return result;
}

bool avc_play_index_timing(const struct avc_play_index* idx, struct vp9_video_timing* timing) {
  if (!idx || !timing) return false;
  *timing = idx->timing;
  return true;
}

bool avc_play_index_adjacent_keyframe(const struct avc_play_index* idx,
    uint64_t current_frame, bool next, uint64_t* frame) {
  if (!idx || current_frame >= idx->timing.count || !frame) return false;
  const uint64_t boundary = current_frame + next;
  size_t lo = 0, hi = idx->keyframe_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (idx->keyframes[mid] < boundary) lo = mid + 1;
    else hi = mid;
  }
  if (next ? lo == idx->keyframe_count : lo == 0) return false;
  *frame = idx->keyframes[next ? lo : lo - 1];
  return true;
}

bool avc_play_index_frame_at_time(const struct avc_play_index* idx, int64_t pts, uint64_t* frame) {
  if (!idx || !idx->timing.count || !frame) return false;
  uint64_t lo = 0, hi = idx->timing.count;
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    if (idx->samples[idx->display[mid]].pts <= pts) lo = mid + 1;
    else hi = mid;
  }
  *frame = lo ? lo - 1 : 0;
  return true;
}

bool avc_play_index_frame_interval(const struct avc_play_index* idx, uint64_t frame,
                                   int64_t* pts, int64_t* end_ns) {
  if (!idx || frame >= idx->timing.count || !pts || !end_ns) return false;
  *pts = idx->samples[idx->display[frame]].pts;
  *end_ns = frame + 1 < idx->timing.count ? idx->samples[idx->display[frame + 1]].pts
                                          : idx->timing.end_pts_ns;
  return true;
}

// ---------------- Decoding

struct avc_run {
  const struct avc_play_index* idx;
  h264_host* host;
  vp9_play_display display;
  vp9_play_continue keep_going;
  void* context;
  uint64_t first;
  uint64_t expect;
  // Display indices follow the decoder's output order from base, the number
  // of shown samples ahead of the restart in decoding order, once the MP4
  // composition times or Matroska timestamps disagree with it (by_output).
  uint64_t base;
  uint64_t outputs;
  bool by_output;
  bool shown;
  bool started;
  bool stopped;
  const char* error;
  uint8_t* packed;
  size_t packed_capacity;
  // A run without an index: the last picture presented.
  int64_t last_pts;
  uint64_t last_tag;
  // A run without an index that seeks by time (avc_play_seek_time): from the
  // Cluster start_cluster, blocks before skip_before are not decoded, and
  // pictures before the one at from_pts, and skip_equal pictures sharing its
  // time, are not shown. Shown pictures are numbered from number_base.
  bool seeking;
  uint64_t start_cluster;
  uint64_t skip_before;
  int64_t from_pts;
  uint64_t skip_equal;
  uint64_t dropped;
  uint64_t number_base;
  // Display indices (and times) of non-reference pictures whose decode was
  // skipped, reported in display order when output reaches them.
  uint64_t skipped_index[AVC_SKIPPED_PENDING];
  int64_t skipped_pts[AVC_SKIPPED_PENDING];
  unsigned skipped_count;
  bool skipped_any;  // A decode was skipped: output order matched the index.
  bool fields;  // A picture came from fields: no decode-level skipping.
  // Container colour (from the index, or the streamed track) and HDR SEI
  // (hdr.md section 2.5): unit holds the current access unit's SEI, latch
  // the coded video sequence's, and snapshots each access unit's latch by
  // tag, so a picture shows with its own metadata after reordering.
  struct vp9_container_color colour;
  struct hdr_container container_hdr;
  struct hdr_latch latch, unit;
  bool unit_idr;
  struct hdr_snapshots snapshots;
  // A seek by time: whether its restart block is an IDR access unit.
  bool restart_unit_seen;
  struct viewer_seek_info* info;  // Updated as the run learns it, or NULL.
  // A check pass (check_restart): nothing is shown. It decodes from the
  // restart sample check_restart (indexed) or the planned block (streamed)
  // with strict reference accounting until the host settles, and fails the
  // restart when a tainted picture would show (time check_pts or later).
  bool checking;
  bool vcl_seen;
  int check_state;  // CHECK_PENDING, CHECK_SAFE or CHECK_UNSAFE.
  unsigned check_kind;  // VIEWER_RESTART_* once safe.
  uint32_t check_sei;
  uint32_t check_restart;
  int64_t check_pts;
  int64_t check_tainted;  // The latest tainted picture shown so far, or INT64_MIN.
  bool check_unsafe;
};

enum { CHECK_PENDING, CHECK_SAFE, CHECK_UNSAFE, CHECK_FALLBACK, CHECK_STEPS = 4 };

bool avc_play_restart_checks = true;

static void check_done(struct avc_run* r, int state) {
  r->check_state = state;
  r->stopped = true;
}

// After each access unit of a check pass: whether to go on.
static bool check_after_unit(struct avc_run* r) {
  if (!r->checking || r->stopped) return !r->stopped;
  int state = h264_host_strict_state(r->host);
  if (state == H264_STRICT_UNSAFE) r->check_unsafe = true, check_done(r, CHECK_UNSAFE);
  else if (state == H264_STRICT_SETTLED) r->check_kind = VIEWER_RESTART_STRICT, check_done(r, CHECK_SAFE);
  return !r->stopped;
}

volatile long avc_play_check_passes;  // Check passes run (--seek-test --repeat).

// CHECK_SAFE or CHECK_UNSAFE from an earlier pass, or CHECK_PENDING.
static int verdict_lookup(struct verdict_cache* c, uint64_t key, int64_t target, unsigned* kind,
                          uint64_t* fallback) {
  int state = CHECK_PENDING;
  AcquireSRWLockShared(&c->lock);
  for (size_t i = 0; i < c->count; ++i) {
    const struct check_verdict* v = &c->items[i];
    if (v->key != key) continue;
    if (v->has_fallback && fallback) {
      *fallback = v->fallback;
      state = CHECK_FALLBACK;
      break;
    }
    if (v->unsafe || target <= v->tainted_pts) state = CHECK_UNSAFE;
    else if (v->settled) state = CHECK_SAFE, *kind = v->kind;
    break;
  }
  ReleaseSRWLockShared(&c->lock);
  return state;
}

static void verdict_store(struct verdict_cache* c, uint64_t key, const struct avc_run* r,
                          bool has_fallback, uint64_t fallback) {
  struct check_verdict v = {.key = key, .tainted_pts = r->check_tainted,
                            .settled = r->check_state == CHECK_SAFE, .unsafe = r->check_unsafe,
                            .kind = r->check_kind, .has_fallback = has_fallback,
                            .fallback = fallback};
  // IDR and recovery SEI restarts are known from their first unit.
  if (r->check_kind == VIEWER_RESTART_IDR || r->check_kind == VIEWER_RESTART_RECOVERY_SEI) {
    v.tainted_pts = INT64_MIN;
  }
  AcquireSRWLockExclusive(&c->lock);
  size_t i = 0;
  while (i < c->count && c->items[i].key != key) ++i;
  if (i == c->count && c->count == c->capacity && c->capacity < 65536) {
    size_t n = c->capacity ? c->capacity * 2 : 16;
    struct check_verdict* grown = realloc(c->items, n * sizeof(*grown));
    if (grown) c->items = grown, c->capacity = n;
  }
  if (i < c->capacity) {
    if (i == c->count) ++c->count;
    c->items[i] = v;
  }
  ReleaseSRWLockExclusive(&c->lock);
}

static void sei_hook(void* context, const uint8_t* rbsp, size_t size) {
  hdr_latch_sei(&((struct avc_run*)context)->unit, rbsp, size);
}

static void unit_begin(struct avc_run* r) {
  memset(&r->unit, 0, sizeof r->unit);
  r->unit_idr = false;
}

// H.264 D.2: the HDR SEI messages persist to the end of the coded video
// sequence, which begins at an IDR access unit.
static void unit_end(struct avc_run* r, uint64_t tag) {
  if (!r->restart_unit_seen) {
    r->restart_unit_seen = true;
    if (r->info && r->unit_idr) r->info->proven = true;
  }
  if (r->unit_idr) memset(&r->latch, 0, sizeof r->latch);
  hdr_latch_merge(&r->latch, &r->unit);
  hdr_snapshot_store(&r->snapshots, tag, &r->latch);
}

avc_play_skip_query avc_play_skip_nonref = NULL;
vp9_play_display avc_play_skip_display = NULL;

// Whether every slice of the access unit has nal_ref_idc 0: no later picture
// reads it, so its decode can be skipped. The NAL header byte only.
static const char* reference_nal(void* context, uint8_t* nal, size_t size) {
  unsigned* flags = context;
  if (!size) return NULL;
  unsigned type = nal[0] & 31;
  if (type == 1 || type == 5) *flags |= (nal[0] >> 5) & 3 ? 2u : 1u;
  return NULL;
}

static bool skipped_at(const struct avc_run* r, uint64_t index, int64_t* pts) {
  for (unsigned i = 0; i < r->skipped_count; ++i) {
    if (r->skipped_index[i] == index) {
      *pts = r->skipped_pts[i];
      return true;
    }
  }
  return false;
}

static bool take_skipped(struct avc_run* r, uint64_t index, int64_t* pts) {
  for (unsigned i = 0; i < r->skipped_count; ++i) {
    if (r->skipped_index[i] != index) continue;
    *pts = r->skipped_pts[i];
    r->skipped_index[i] = r->skipped_index[r->skipped_count - 1];
    r->skipped_pts[i] = r->skipped_pts[--r->skipped_count];
    return true;
  }
  return false;
}

// Output has reached index through: report the skipped pictures before it.
static bool pass_skipped(struct avc_run* r, uint64_t through) {
  int64_t pts;
  while (r->expect < through && take_skipped(r, r->expect, &pts)) {
    const struct vp9_play_frame skipped = {
      .timestamp_ns = pts, .index = r->expect, .codec = VP9_PLAY_CODEC_H264, .skipped = true,
    };
    ++r->expect;
    if (!r->display(r->context, &skipped)) {
      r->stopped = true;
      return false;
    }
  }
  return true;
}

static bool alive(struct avc_run* r) {
  if (r->stopped) return false;
  if (r->keep_going && !r->keep_going(r->context)) r->stopped = true;
  return !r->stopped;
}

static const char* feed_nal(void* context, uint8_t* nal, size_t size) {
  struct avc_run* r = context;
  if (size && (nal[0] & 31) == 5) r->unit_idr = true;
  if (r->checking && !r->vcl_seen && size && ((nal[0] & 31) == 1 || (nal[0] & 31) == 5)) {
    r->vcl_seen = true;
    // An IDR restart, or a recovery point SEI with exact_match_flag 1,
    // broken_link_flag 0 and recovery_frame_cnt 0 (H.264 D.2.8): exact.
    r->check_sei = h264_host_unit_recovery(r->host);
    if ((nal[0] & 31) == 5 || r->check_sei == 0x81000000u) {
      r->check_kind = (nal[0] & 31) == 5 ? VIEWER_RESTART_IDR : VIEWER_RESTART_RECOVERY_SEI;
      check_done(r, CHECK_SAFE);
      return NULL;
    }
  }
  if (r->checking && r->stopped) return NULL;
  return h264_host_nal(r->host, nal, size);
}

// --costs only (picture-costs.h): the type of an access unit's first slice.
// Reads nal_unit_type, nal_ref_idc, first_mb_in_slice and slice_type, which
// the Wuffs decoder parses again for the actual decode.
static unsigned cost_ue(uint64_t window, unsigned* used) {
  unsigned zeros = 0;
  while (zeros < 24 && *used + zeros < 64 && !((window >> (63 - *used - zeros)) & 1)) ++zeros;
  if (zeros >= 24 || *used + 2 * zeros + 1 > 64) return UINT32_MAX;
  uint64_t value = (window << *used) >> (63 - 2 * zeros);
  *used += 2 * zeros + 1;
  return (unsigned)(value - 1);
}

static const char* cost_nal(void* context, uint8_t* nal, size_t size) {
  char* type = context;
  unsigned kind = size ? nal[0] & 31 : 0;
  if (*type || (kind != 1 && kind != 5)) return NULL;
  uint64_t window = 0;
  unsigned bytes = 0, zeros = 0;
  for (size_t i = 1; i < size && bytes < 8; ++i) {
    if (zeros >= 2 && nal[i] == 3) {
      zeros = 0;
      continue;
    }
    zeros = nal[i] ? 0 : zeros + 1;
    window |= (uint64_t)nal[i] << (56 - 8 * bytes++);
  }
  unsigned used = 0;
  unsigned first_mb = cost_ue(window, &used);
  unsigned slice = first_mb == UINT32_MAX ? UINT32_MAX : cost_ue(window, &used);
  char letter = kind == 5 ? 'K' : slice == UINT32_MAX ? '?' : "PBIPI"[slice % 5];
  *type = ((nal[0] >> 5) & 3) || letter == '?' ? letter : (char)(letter + 32);
  return NULL;
}

static uint32_t color_space(unsigned matrix, unsigned height, unsigned depth) {
  switch (matrix) {
    case 1: return 2;          // BT.709
    case 5: case 6: return 1;  // BT.601
    case 7: return 4;          // SMPTE 240M
    case 9: return 5;          // BT.2020 non-constant luminance
    // FCC and YCgCo (luma and chroma depths are equal: H.264 E.2.1, YCgCo
    // and not YCgCo-R) take the exact conversion (hdr.md 3.2), which reads
    // up to 12 bits; 13 and 14 bits keep the default below (hdr.md 7).
    case 4: if (depth <= 12) return 8; break;
    case 8: if (depth <= 12) return 9; break;
  }
  return height >= 720 ? 2 : 1;
}

// Copy a w x h plane of cell-byte samples, transformed by the orientation
// o (see avc_play_index.orient) into the packed plane dst, whose width is
// the transformed one. Tiles keep the transposing reads and writes cached.
static void orient_plane(uint8_t* dst, const uint8_t* src, size_t stride, unsigned w, unsigned h,
                         unsigned cell, const int8_t o[4]) {
  const int a = o[0], b = o[1], c = o[2], d = o[3];
  const int64_t out_w = (int64_t)abs(a) * w + (int64_t)abs(c) * h;
  const int64_t ox = (a < 0 ? (int64_t)w - 1 : 0) + (c < 0 ? (int64_t)h - 1 : 0);
  const int64_t oy = (b < 0 ? (int64_t)w - 1 : 0) + (d < 0 ? (int64_t)h - 1 : 0);
  const int64_t step_p = a + b * out_w, step_q = c + d * out_w;
  enum { TILE = 32 };
  for (unsigned q0 = 0; q0 < h; q0 += TILE) {
    unsigned q1 = h - q0 < TILE ? h : q0 + TILE;
    for (unsigned p0 = 0; p0 < w; p0 += TILE) {
      unsigned p1 = w - p0 < TILE ? w : p0 + TILE;
      for (unsigned q = q0; q < q1; ++q) {
        const uint8_t* s = src + (size_t)q * stride;
        int64_t at = oy * out_w + ox + (int64_t)p0 * step_p + (int64_t)q * step_q;
        if (cell == 1) {
          for (unsigned x = p0; x < p1; ++x, at += step_p) dst[at] = s[x];
        } else {
          for (unsigned x = p0; x < p1; ++x, at += step_p) memcpy(dst + 2 * at, s + 2 * x, 2);
        }
      }
    }
  }
}

static bool emit(struct avc_run* r, const h264_picture* p) {
  const struct avc_play_index* idx = r->idx;
  if (r->checking) {
    if (p->tainted && p->pts > r->check_tainted) r->check_tainted = p->pts;
    if (p->tainted && p->pts >= r->check_pts) check_done(r, CHECK_UNSAFE);
    return !r->stopped;
  }
  uint64_t d;
  int64_t pts;
  if (idx) {
    if (p->tag >= idx->sample_count) {
      r->error = "Invalid H.264 output picture.";
      return false;
    }
    if (idx->samples[p->tag].display == NO_DISPLAY) return true;
    d = idx->samples[p->tag].display;
    // H.264 output order (C.4.5.3) decides which picture comes next. A
    // stream whose composition times disagree with it, such as one muxed
    // without a ctts box whose pictures are reordered, is presented as the
    // decoder orders it, like FFmpeg does: the k-th picture out of the
    // decoder at the k-th presentation time. That switch is possible while
    // the displayed numbering still counts outputs from the restart.
    // Pictures whose decode was skipped are reported in their place later.
    uint64_t next = r->expect;
    for (int64_t ignored; r->started && next < d && skipped_at(r, next, &ignored);) ++next;
    bool in_step = r->started ? d == next : d <= r->first;
    if (!r->by_output && !r->skipped_any && !in_step &&
        (r->shown ? r->expect == r->base + r->outputs : r->base + r->outputs <= r->first)) {
      InterlockedExchange((volatile LONG*)&idx->by_output, 1);
      r->by_output = true;
      r->started = true;
      r->expect = r->base + r->outputs;
    }
    if (r->by_output) d = r->expect;
    if (d >= idx->timing.count) {
      r->error = "H.264 output exceeds the indexed display count.";
      return false;
    }
    ++r->outputs;
    pts = idx->samples[idx->display[d]].pts;
  } else {
    if (r->seeking) {
      if (p->pts < r->from_pts || (p->pts == r->from_pts && r->skip_equal)) {
        if (p->pts == r->from_pts) --r->skip_equal;
        ++r->dropped;
        return true;
      }
      r->seeking = false;
    }
    // A run without an index numbers pictures as they leave the decoder. That
    // agrees with the index only in its order: by time, then decode order.
    if (r->started && (p->pts < r->last_pts || (p->pts == r->last_pts && p->tag < r->last_tag))) {
      r->error = "H.264 output order disagrees with the Matroska timestamps.";
      return false;
    }
    r->last_pts = p->pts;
    r->last_tag = p->tag;
    d = r->started ? r->expect : 0;
    pts = p->pts;
  }
  if (!r->started) {
    r->started = true;
    r->expect = d;
    if (d > r->first) {
      r->error = "H.264 restart does not reach the requested picture.";
      return false;
    }
  }
  if (p->interlaced) r->fields = true;
  if (r->skipped_count && !pass_skipped(r, d)) return false;
  if (d != r->expect) {
    r->error = idx && idx->container == AVC_MATROSKA
        ? "H.264 output order disagrees with the Matroska timestamps."
        : "H.264 output order disagrees with the MP4 composition times.";
    return false;
  }
  r->expect = d + 1;
  if (d < r->first) return true;
  r->shown = true;
  // Effective colour (hdr.md section 2.1): VUI, else the container. An
  // alternative transfer SEI that FFmpeg names replaces the transfer.
  const struct hdr_snapshot* snapshot = hdr_snapshot_find(&r->snapshots, p->tag);
  const struct hdr_latch* own = snapshot ? &snapshot->latch : &r->latch;
  uint32_t transfer = hdr_effective_code(HDR_CODE_TRANSFER, p->transfer, r->colour.transfer);
  if (own->has_transfer && own->transfer <= 18 && own->transfer != 2) {
    transfer = own->transfer;
  }
  uint32_t primaries = hdr_effective_code(HDR_CODE_PRIMARIES, p->primaries, r->colour.primaries);
  uint32_t matrix = hdr_effective_code(HDR_CODE_MATRIX, p->matrix, r->colour.matrix);
  struct vp9_hdr_metadata container_hdr, hdr;
  hdr_container_metadata(&r->container_hdr, &container_hdr);
  hdr_effective_metadata(&own->metadata, &container_hdr, &hdr);
  // Monochrome arrives as 4:2:0 with mid-grey chroma, as FFmpeg presents it.
  unsigned layout = p->chroma_format == 3 ? 2 : p->chroma_format == 2 ? 1 : 0;
  unsigned sx = layout != 2, sy = layout == 0, cell = p->bit_depth > 8 ? 2 : 1;
  unsigned w = p->width, h = p->height, cw = (w + sx) >> sx, ch = (h + sy) >> sy;
  if (!vp9_play_valid_dimensions(w, h)) {
    r->error = "Unsupported H.264 picture size.";
    return false;
  }
  if (p->bit_depth < 8 || p->bit_depth > 14 || p->chroma_format > 3) {
    r->error = "Unsupported H.264 picture format.";
    return false;
  }
  size_t bytes = ((size_t)w * h + 2 * (size_t)cw * ch) * cell;
  if (bytes > r->packed_capacity) {
    uint8_t* packed = realloc(r->packed, bytes);
    if (!packed) {
      r->error = "Cannot allocate an H.264 output picture.";
      return false;
    }
    r->packed = packed;
    r->packed_capacity = bytes;
  }
  // Samples above 8 bits are two-byte little-endian, and strides count bytes.
  // An MP4 track header may turn or mirror the picture. Turned 4:2:2 would
  // need its chroma resampled, so it is shown as coded.
  static const int8_t upright[4] = {1, 0, 0, 1};
  const int8_t* orient = idx ? idx->orient : upright;
  bool turned = orient[1] != 0;
  if (turned && layout == 1) orient = upright, turned = false;
  uint8_t* o = r->packed;
  size_t row = (size_t)w * cell, chroma_row = (size_t)cw * cell;
  if (orient[0] == 1 && orient[3] == 1) {
    for (unsigned y = 0; y < h; ++y, o += row) {
      memcpy(o, p->plane[0] + (size_t)y * p->stride[0], row);
    }
    for (int c = 1; c < 3; ++c) {
      for (unsigned y = 0; y < ch; ++y, o += chroma_row) {
        memcpy(o, p->plane[c] + (size_t)y * p->stride[c], chroma_row);
      }
    }
  } else {
    orient_plane(o, p->plane[0], p->stride[0], w, h, cell, orient);
    o += (size_t)w * h * cell;
    for (int c = 1; c < 3; ++c, o += (size_t)cw * ch * cell) {
      orient_plane(o, p->plane[c], p->stride[c], cw, ch, cell, orient);
    }
  }
  unsigned sar_w = p->sar_width, sar_h = p->sar_height;
  if (turned) {
    unsigned t = w;
    w = h, h = t;
    sar_w = p->sar_height, sar_h = p->sar_width;
  }
  // matrix_coefficients 0 is GBR, allowed only in 4:4:4 (H.264 E.2.1). FFmpeg
  // then outputs planar RGB (gbrp), and RGB has no studio range, so show it
  // as full range like FFmpeg does. Elsewhere 0 falls back to the default.
  bool gbr = matrix == 0 && layout == 2;
  uint32_t render_width = w;
  if (sar_w && sar_h && sar_w != sar_h) {
    uint64_t scaled = ((uint64_t)w * sar_w + sar_h / 2) / sar_h;
    if (scaled >= 1 && scaled <= 4 * VP9_PLAY_DIMENSION_LIMIT) render_width = (uint32_t)scaled;
  }
  const struct vp9_play_frame frame = {
    .i420 = r->packed, .width = w, .height = h, .stride = w, .storage_height = h,
    .render_width = render_width, .render_height = h,
    .color_space = gbr ? 7 : color_space(matrix, turned ? w : h, p->bit_depth),
    .color_range = gbr || (p->range_present ? p->full_range : r->colour.range == 2),
    .timestamp_ns = pts, .index = d + r->number_base, .depth = p->bit_depth, .layout = layout,
    .bytes = bytes, .codec = VP9_PLAY_CODEC_H264,
    .transfer = transfer, .primaries = primaries, .matrix = matrix, .hdr = hdr,
    .container_colour = !gbr && (color_space(matrix, turned ? w : h, p->bit_depth) !=
                                     color_space(p->matrix, turned ? w : h, p->bit_depth) ||
                                 (!p->range_present && r->colour.range == 2 && !p->full_range)),
  };
  if (r->display(r->context, &frame)) return true;
  r->stopped = true;
  return false;
}

static bool take_outputs(struct avc_run* r) {
  h264_picture p;
  while (h264_host_output(r->host, &p)) {
    bool more = emit(r, &p);
    h264_host_release(r->host, &p);
    if (!more) return false;
  }
  return true;
}

static unsigned thread_count(unsigned threads) {
  return threads < 1 ? 1 : threads > MAX_THREADS ? MAX_THREADS : threads;
}

// The display converts 8 to 14 bits in every chroma layout, so accept every
// format the decoder implements instead of its 8-bit 4:2:0 default.
static h264_host* create_host(unsigned threads) {
  h264_host* host = h264_host_create(thread_count(threads), 0);
  if (host) {
    h264_host_set_max_bit_depth(host, 14);
    h264_host_set_allow_422(host, true);
    h264_host_set_allow_444(host, true);
  }
  return host;
}

static enum vp9_video_result run(FILE* source, unsigned threads, struct avc_run* r,
                                 const char** detail);

// The sync sample before sample restart in decoding order, or 0.
static uint32_t previous_sync(const struct avc_play_index* idx, uint32_t restart) {
  for (uint32_t i = restart; i-- > 0;) {
    uint32_t display = idx->samples[i].display;
    if (display == NO_DISPLAY) continue;
    size_t lo = 0, hi = idx->keyframe_count;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (idx->keyframes[mid] < display) lo = mid + 1;
      else hi = mid;
    }
    if (lo < idx->keyframe_count && idx->keyframes[lo] == display) return i;
  }
  return 0;
}

// A restart at a non-IDR I picture holds only once a check pass finds that
// no shown picture can differ from a decode started further back (strict
// reference accounting in the host). Otherwise decoding starts one sync
// sample earlier, and checks again, up to CHECK_STEPS times, then at the
// first sample. avc_play_seek_time steps through the same sync samples.
// The NAL units of sample i (its description's parameter sets first when
// with_config) to the marking scan; flags collects what its slices mark.
struct marking_visit {
  h264_marking_scan* scan;
  unsigned flags;
  const char* error;
};

static const char* marking_nal(void* context, uint8_t* nal, size_t size) {
  struct marking_visit* v = context;
  unsigned flags = 0;
  const char* error = h264_marking_scan_nal(v->scan, nal, size, &flags);
  if (error) return error;
  v->flags |= flags;
  return NULL;
}

volatile long avc_play_marking_reads;  // Samples the long-term scan read (--seek-test).

static bool list_push(struct sample_list* l, uint32_t value) {
  if (l->count && l->items[l->count - 1] >= value) return true;  // Already known.
  if (l->count == l->capacity) {
    size_t n = l->capacity ? l->capacity * 2 : 64;
    uint32_t* grown = realloc(l->items, n * sizeof(*grown));
    if (!grown) return false;
    l->items = grown;
    l->capacity = n;
  }
  l->items[l->count++] = value;
  return true;
}

// The latest item below limit, or UINT32_MAX.
static uint32_t list_last_below(const struct sample_list* l, uint32_t limit) {
  size_t lo = 0, hi = l->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (l->items[mid] < limit) lo = mid + 1;
    else hi = mid;
  }
  return lo ? l->items[lo - 1] : UINT32_MAX;
}

// The marking flags of sample i's slices (its description's parameter
// sets first when they change), through the Wuffs slice header parser.
static const char* marking_flags(struct marking_state* m, FILE* source,
    const struct avc_play_index* idx, struct matroska_frame_decoder* content, uint32_t i,
    uint8_t** sample, size_t* capacity, unsigned* flags) {
  const sample_entry* s = &idx->samples[i];
  struct marking_visit v = {.scan = m->scan};
  const struct avc_description* active = sample_description(idx, s->description);
  unsigned width = active ? active->length_width : idx->length_width;
  const char* error = NULL;
  if (!m->configured || s->description != m->description) {
    m->configured = true;
    m->description = s->description;
    error = active ? avc_visit_config(active->config, active->config_size, NULL, marking_nal, &v)
                   : avc_visit_config(idx->config, idx->config_size, NULL, marking_nal, &v);
    if (error) return error;
  }
  if (!s->size || s->size > SAMPLE_LIMIT) return "H.264 sample exceeds the packet budget.";
  if (s->size > *capacity) {
    uint8_t* data = realloc(*sample, s->size);
    if (!data) return "Cannot allocate an H.264 sample buffer.";
    *sample = data;
    *capacity = s->size;
  }
  const uint8_t* frame;
  size_t total;
  InterlockedIncrement((volatile LONG*)&avc_play_marking_reads);
  if (_fseeki64(source, (int64_t)s->offset, SEEK_SET) || fread(*sample, 1, s->size, source) != s->size) {
    return "Cannot read an H.264 sample.";
  }
  error = matroska_frame_decode(content, *sample, s->size, &frame, &total);
  if (error) return error;
  v.flags = 0;
  error = avc_visit_sample((uint8_t*)frame, total, width, marking_nal, &v);
  *flags = v.flags;
  return error;
}

// Whether a long-term frame may be held when decoding reaches sample
// restart: one was marked (long_term_reference_flag of an IDR, MMCO 3 or 6)
// at or after the latest IDR or MMCO 5 before it. *idr is the latest IDR
// before the restart, or 0. A decode from further back evicts other
// short-term frames while a long-term frame is held, which a check pass from
// the restart cannot see. Only slice headers are parsed. The file session
// keeps what was scanned (idx->marking): a restart inside the scanned range
// needs no reads, a later one continues from its end, and a range restarts
// only at an IDR outside it, so the file is read at most about once.
static bool long_term_before(FILE* source, const struct avc_play_index* idx, uint32_t restart,
                             uint32_t* idr) {
  struct marking_state* m = (struct marking_state*)&idx->marking;  // Mutable, locked.
  AcquireSRWLockExclusive(&m->lock);
  struct matroska_frame_decoder content;
  matroska_frame_decoder_init(&content, &idx->content, SAMPLE_LIMIT);
  uint8_t* sample = NULL;
  size_t capacity = 0;
  const char* error = NULL;
  if (!m->scan && !(m->scan = h264_marking_scan_create())) error = "Cannot allocate the H.264 scan.";
  // The latest IDR before the restart: known within the scanned range,
  // else read from the sync samples' slices.
  uint32_t found = 0;
  for (uint32_t i = restart; !error && i;) {
    if (m->active && i > m->lo && i <= m->hi) {
      uint32_t k = list_last_below(&m->idrs, i);
      if (k != UINT32_MAX && k >= m->lo) {
        found = k;
        break;
      }
      i = m->lo;
      continue;
    }
    uint32_t s = previous_sync(idx, i);
    if (m->active && s >= m->lo && s < m->hi) {
      i = s + 1;  // Answered by the range.
      continue;
    }
    unsigned flags = 0;
    error = marking_flags(m, source, idx, &content, s, &sample, &capacity, &flags);
    if (!error && (flags & H264_MARK_IDR)) {
      found = s;
      break;
    }
    i = s;
  }
  *idr = found;
  if (!error && !(m->active && m->lo <= found && found <= m->hi)) {
    m->active = true;
    m->lo = m->hi = found;
    m->idrs.count = m->resets.count = m->marks.count = 0;
  }
  while (!error && m->hi < restart) {
    unsigned flags = 0;
    error = marking_flags(m, source, idx, &content, m->hi, &sample, &capacity, &flags);
    if (error) break;
    bool okay = (!(flags & H264_MARK_IDR) || list_push(&m->idrs, m->hi)) &&
                (!(flags & (H264_MARK_IDR | H264_MARK_RESET)) || list_push(&m->resets, m->hi)) &&
                (!(flags & H264_MARK_LONG_TERM) || list_push(&m->marks, m->hi));
    if (!okay) error = "Cannot allocate the H.264 scan.";
    else ++m->hi;
  }
  bool held = true;  // Unknown counts as held.
  if (error) {
    m->active = false;
  } else {
    uint32_t reset = list_last_below(&m->resets, restart);
    uint32_t mark = list_last_below(&m->marks, restart);
    held = mark != UINT32_MAX && mark >= found && (reset == UINT32_MAX || mark >= reset);
  }
  free(sample);
  matroska_frame_decoder_free(&content);
  ReleaseSRWLockExclusive(&m->lock);
  return held;
}

bool avc_play_index_long_term_held(const struct avc_play_index* idx, FILE* source,
                                   int64_t time_ns, bool* held) {
  uint64_t d;
  if (!idx || !avc_play_index_frame_at_time(idx, time_ns, &d)) return false;
  uint32_t restart = idx->restart[d], idr;
  *held = restart && long_term_before(source, idx, restart, &idr);
  return true;
}

static uint32_t checked_restart(FILE* source, unsigned threads, struct avc_run* r, uint32_t restart) {
  const struct avc_play_index* idx = r->idx;
  struct verdict_cache* cache = (struct verdict_cache*)&idx->verdicts;  // Mutable, locked.
  int64_t shown = idx->samples[idx->display[r->first]].pts;
  for (unsigned step = 0; restart; ++step) {
    if (step == CHECK_STEPS) return 0;
    unsigned kind;
    uint64_t fallback = 0;
    int known = verdict_lookup(cache, restart, shown, &kind, &fallback);
    if (known == CHECK_FALLBACK) return (uint32_t)fallback;
    if (known == CHECK_SAFE) return restart;
    if (known == CHECK_UNSAFE) {
      restart = previous_sync(idx, restart);
      continue;
    }
    struct avc_run c = {.idx = idx, .display = r->display, .keep_going = r->keep_going,
                        .context = r->context, .first = r->first, .checking = true,
                        .check_restart = restart, .check_pts = shown, .check_tainted = INT64_MIN};
    const char* ignored;
    InterlockedIncrement((volatile LONG*)&avc_play_check_passes);
    if (run(source, threads, &c, &ignored) != VP9_VIDEO_COMPLETE) return restart;  // Canceled.
    uint32_t idr = 0;
    if (c.check_state == CHECK_SAFE && c.check_kind == VIEWER_RESTART_STRICT &&
        long_term_before(source, idx, restart, &idr)) {
      verdict_store(cache, restart, &c, true, idr);
      return idr;
    }
    verdict_store(cache, restart, &c, false, 0);
    if (c.check_state == CHECK_SAFE) return restart;
    restart = previous_sync(idx, restart);
  }
  return restart;
}

static enum vp9_video_result run(FILE* source, unsigned threads, struct avc_run* r,
                                 const char** detail) {
  const struct avc_play_index* idx = r->idx;
  if (!source || !r->display) {
    *detail = "Invalid H.264 playback request.";
    return VP9_VIDEO_ERROR;
  }
  if (!same_file(source, &idx->stamp)) {
    *detail = "The file changed since the H.264 index was built.";
    return VP9_VIDEO_ERROR;
  }
  if (r->first >= idx->timing.count) {
    if (!idx->timing.count && !r->first) return VP9_VIDEO_COMPLETE;
    *detail = "Invalid H.264 playback range.";
    return VP9_VIDEO_ERROR;
  }
  r->host = create_host(threads);
  if (!r->host) {
    *detail = "Cannot allocate the H.264 decoder.";
    return VP9_VIDEO_ERROR;
  }
  h264_host_set_strict(r->host, r->checking);
  r->colour = idx->colour;
  r->container_hdr = idx->container_hdr;
  h264_host_set_sei_hook(r->host, sei_hook, r);
  uint8_t* sample = NULL;
  size_t capacity = 0;
  struct matroska_frame_decoder content;
  matroska_frame_decoder_init(&content, &idx->content, SAMPLE_LIMIT);
  uint32_t restart = r->checking ? r->check_restart : idx->restart[r->first];
  if (restart && !r->checking && avc_play_restart_checks) restart = checked_restart(source, threads, r, restart);
  if (restart && !r->checking && InterlockedCompareExchange((volatile LONG*)&idx->by_output, 0, 0)) {
    // The sync sample before the restart: the latest whose display index
    // in the restart table is lower.
    uint64_t d = r->first;
    while (d > 0 && idx->restart[d] >= restart) --d;
    restart = idx->restart[d] < restart ? idx->restart[d] : 0;
    r->by_output = true;
  }
  for (uint32_t i = 0; i < restart; ++i) r->base += idx->samples[i].display != NO_DISPLAY;
  if (r->by_output) {
    r->started = true;
    r->expect = r->base;
  }
  // The configuration of the restart sample's description.
  const struct avc_description* active = sample_description(idx, idx->samples[restart].description);
  uint32_t description = idx->samples[restart].description;
  unsigned width = active ? active->length_width : idx->length_width;
  const char* error = active ? avc_visit_config(active->config, active->config_size, NULL, feed_nal, r)
                             : avc_visit_config(idx->config, idx->config_size, NULL, feed_nal, r);
  for (uint32_t i = restart; !error && i < idx->sample_count && alive(r); ++i) {
    const sample_entry* s = &idx->samples[i];
    if (s->description != description) {
      description = s->description;
      active = sample_description(idx, description);
      if (active) {
        width = active->length_width;
        error = avc_visit_config(active->config, active->config_size, NULL, feed_nal, r);
        if (error) break;
      }
    }
    if (!s->size || s->size > SAMPLE_LIMIT) {
      error = "H.264 sample exceeds the packet budget.";
      break;
    }
    if (s->size > capacity) {
      uint8_t* data = realloc(sample, s->size);
      if (!data) {
        error = "Cannot allocate an H.264 sample buffer.";
        break;
      }
      sample = data;
      capacity = s->size;
    }
    if (_fseeki64(source, (int64_t)s->offset, SEEK_SET) ||
        fread(sample, 1, s->size, source) != s->size) {
      error = "Cannot read an H.264 sample.";
      break;
    }
    // Matroska ContentEncodings: header stripping, zlib, bzlib, LZO1X.
    const uint8_t* frame;
    size_t total;
    error = matroska_frame_decode(&content, sample, s->size, &frame, &total);
    if (error) break;
    uint8_t* data = (uint8_t*)frame;  // The NAL visitors leave it unchanged.
    error = avc_visit_sample(data, total, width, NULL, NULL);
    char cost_type[2] = {0, 0};
    double cost_begin = 0;
    if (!error && picture_costs_file) {
      avc_visit_sample(data, total, width, cost_nal, cost_type);
      cost_begin = picture_costs_now();
    }
    // A non-reference picture the window will surely show late is not
    // decoded at all (avc_play_skip_nonref). Its display index is reported
    // as skipped when output reaches it. Not in output-order numbering (see
    // emit), where a sample's container index is not the one it shows at.
    if (!error && avc_play_skip_nonref && !r->checking && r->display == avc_play_skip_display && r->started && !r->fields &&
        !r->by_output &&
        s->display != NO_DISPLAY &&
        s->display > r->first && s->display >= r->expect &&
        r->skipped_count < AVC_SKIPPED_PENDING) {
      unsigned reference = 0;
      avc_visit_sample(data, total, width, reference_nal, &reference);
      if (reference == 1 && avc_play_skip_nonref(r->context, s->display)) {
        r->skipped_index[r->skipped_count] = s->display;
        r->skipped_pts[r->skipped_count++] = s->pts;
        r->skipped_any = true;
        continue;
      }
    }
    unit_begin(r);
    if (!error) error = h264_host_begin_unit(r->host, s->pts, i);
    if (!error) error = avc_visit_sample(data, total, width, feed_nal, r);
    if (!error) unit_end(r, i);
    if (!error) error = h264_host_end_unit(r->host);
    if (!error && picture_costs_file) {
      if (!cost_type[0]) cost_type[0] = '-';
      picture_costs_note('h', cost_type, total, picture_costs_now() - cost_begin);
    }
    if (!error && !take_outputs(r)) break;
    if (!error && !check_after_unit(r)) break;
  }
  matroska_frame_decoder_free(&content);
  bool ended = !error && !r->error && !r->stopped;
  if (ended) {
    error = h264_host_drain(r->host);
    if (!error) take_outputs(r);
    if (!error && !r->error && !r->stopped && r->skipped_count) pass_skipped(r, UINT64_MAX);
  }
  h264_host_free(r->host);
  r->host = NULL;
  free(sample);
  free(r->packed);
  r->packed = NULL;
  r->packed_capacity = 0;
  if (r->error) error = r->error;
  if (r->checking) {
    // The track ended first: every picture was examined.
    if (r->check_state == CHECK_PENDING && !r->stopped) {
      r->check_state = error ? CHECK_UNSAFE : CHECK_SAFE;
      r->check_kind = VIEWER_RESTART_STRICT;
    }
    if (r->check_state != CHECK_PENDING) return VP9_VIDEO_COMPLETE;
    *detail = "H.264 seek canceled.";
    return VP9_VIDEO_ERROR;
  }
  if (error) {
    *detail = error;
    return VP9_VIDEO_ERROR;
  }
  if (r->stopped) {
    *detail = "H.264 playback stopped.";
    return VP9_VIDEO_ERROR;
  }
  if (!r->started || r->expect != idx->timing.count) {
    *detail = "H.264 track ended before the indexed display count.";
    return VP9_VIDEO_ERROR;
  }
  return VP9_VIDEO_COMPLETE;
}

// ---------------- Matroska playback without an index

struct stream_state {
  struct avc_run* run;
  FILE* source;
  uint8_t* config;
  size_t config_size;
  unsigned length_width;
  uint64_t blocks;
  bool have_track;
  const char* error;
  // The track's ContentEncoding, undone block by block.
  struct matroska_frame_decoder content;
  int64_t previous_pts;
  bool have_pts;
};

static bool stream_track(void* opaque, const struct matroska_codec_track* track) {
  struct stream_state* s = opaque;
  if (s->have_track) {
    s->error = "Duplicate Matroska H.264 track.";
    return false;
  }
  s->have_track = true;
  matroska_colour(&s->run->colour, &s->run->container_hdr, track);
  matroska_frame_decoder_init(&s->content, track, SAMPLE_LIMIT);
  s->error = read_matroska_config(s->source, track, &s->config, &s->config_size, &s->length_width);
  if (!s->error) s->error = avc_visit_config(s->config, s->config_size, NULL, feed_nal, s->run);
  return !s->error;
}

// The scanner lends each block from its sequential read of the file, so a
// slow disk serves the first picture after reading little more than the
// first Cluster.
static bool stream_block(void* opaque, const struct matroska_codec_packet* p) {
  struct stream_state* s = opaque;
  struct avc_run* r = s->run;
  if (!alive(r)) return false;
  if (p->offset < r->skip_before) return true;
  int64_t pts;
  if (!block_pts(p, &s->previous_pts, &s->have_pts, &pts) || !p->size || p->size > SAMPLE_LIMIT ||
      !p->data) {
    s->error = "Invalid or oversized Matroska H.264 block.";
    return false;
  }
  if (s->blocks >= 0x7FFFFFFF) {
    s->error = "Too many H.264 samples.";
    return false;
  }
  const uint8_t* frame;
  size_t size;
  const char* error = matroska_frame_decode(&s->content, p->data, (size_t)p->size, &frame, &size);
  // A frame that does not inflate is dropped, as FFmpeg's matroskadec does.
  if (error == matroska_frame_undecodable) return true;
  if (error) {
    s->error = error;
    return false;
  }
  uint8_t* data = (uint8_t*)frame;  // The NAL visitors leave it unchanged.
  error = avc_visit_sample(data, size, s->length_width, NULL, NULL);
  unit_begin(r);
  if (!error) error = h264_host_begin_unit(r->host, pts, s->blocks);
  if (!error) error = avc_visit_sample(data, size, s->length_width, feed_nal, r);
  if (!error) unit_end(r, s->blocks);
  if (!error) error = h264_host_end_unit(r->host);
  ++s->blocks;
  if (error) {
    s->error = error;
    return false;
  }
  return take_outputs(r) && check_after_unit(r);
}

static enum vp9_video_result run_stream(FILE* source, unsigned threads, struct avc_run* r,
                                        const char** detail) {
  if (!source || !r->display) {
    *detail = "Invalid H.264 playback request.";
    return VP9_VIDEO_ERROR;
  }
  uint64_t track = 0;
  enum vp9_video_result result = avc_play_matroska_track(source, &track, r->keep_going,
                                                         r->context, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  if (fseek(source, 0, SEEK_SET)) {
    *detail = "Cannot read the Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  r->host = create_host(threads);
  if (!r->host) {
    *detail = "Cannot allocate the H.264 decoder.";
    return VP9_VIDEO_ERROR;
  }
  h264_host_set_strict(r->host, r->checking);
  h264_host_set_sei_hook(r->host, sei_hook, r);
  struct stream_state s = {.run = r, .source = source};
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .only_track = track,
                                          .read_payloads = true, .allow_header_stripping = true,
                                          .allow_zlib = true,
                                          .start_cluster_offset = r->start_cluster};
  bool okay = matroska_scan_with_options(source, &options, &s, stream_track, stream_block);
  const char* error = s.error;
  if (!error && !r->error && !r->stopped && (!okay || !s.have_track)) {
    error = "Cannot read the Matroska H.264 blocks.";
  }
  if (!error && !r->error && !r->stopped) {
    error = h264_host_drain(r->host);
    if (!error) take_outputs(r);
  }
  h264_host_free(r->host);
  r->host = NULL;
  free(s.config);
  matroska_frame_decoder_free(&s.content);
  free(r->packed);
  r->packed = NULL;
  r->packed_capacity = 0;
  if (r->error) error = r->error;
  if (r->checking) {
    // The track ended first: every picture was examined.
    if (r->check_state == CHECK_PENDING && !r->stopped) {
      r->check_state = error ? CHECK_UNSAFE : CHECK_SAFE;
      r->check_kind = VIEWER_RESTART_STRICT;
    }
    if (r->check_state != CHECK_PENDING) return VP9_VIDEO_COMPLETE;
    *detail = "H.264 seek canceled.";
    return VP9_VIDEO_ERROR;
  }
  if (error) {
    *detail = error;
    return VP9_VIDEO_ERROR;
  }
  if (r->stopped) {
    *detail = "H.264 playback stopped.";
    return VP9_VIDEO_ERROR;
  }
  if (!r->started || r->expect + r->dropped != s.blocks) {
    *detail = "The Matroska H.264 track ended before every block was presented.";
    return VP9_VIDEO_ERROR;
  }
  return VP9_VIDEO_COMPLETE;
}

enum vp9_video_result avc_play_from(FILE* source, unsigned threads,
    const struct avc_play_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct avc_play_index* own = NULL;
  if (!idx) {
    if (first) {
      *detail = "Invalid H.264 playback range.";
      return VP9_VIDEO_ERROR;
    }
    if (matroska_source(source)) {
      struct avc_run r = {.display = display, .keep_going = keep_going, .context = context};
      return run_stream(source, threads, &r, detail);
    }
    enum vp9_video_result result = avc_play_build_index(source, &own, keep_going, context, detail);
    if (result != VP9_VIDEO_COMPLETE) return result;
    idx = own;
  }
  struct avc_run r = {.idx = idx, .display = display, .keep_going = keep_going,
                      .context = context, .first = first};
  enum vp9_video_result result = run(source, threads, &r, detail);
  avc_play_index_release(own);
  return result;
}

// ---------------- Seeking by time without an index

enum { PLAN_PACKET_LIMIT = 1 << 20, CUE_LIMIT = 1 << 22 };

struct avc_cue_table {
  LONG references;
  struct verdict_cache verdicts;
  uint64_t track;
  struct matroska_cue* cues;  // The track's Cues by time.
  size_t count;
  int64_t first_pts;
  int64_t end_pts;
};

typedef struct {
  uint64_t offset;
  uint64_t cluster;
  int64_t pts;
  bool sync;
} plan_packet;

struct plan_scan {
  int64_t time;
  plan_packet* packets;
  size_t count, capacity;
  unsigned syncs_after;  // Random-access blocks after time.
  unsigned syncs_wanted;
  int64_t previous_pts;
  bool have_pts;
  bool bad;
  bool done;
  vp9_play_continue keep_going;
  void* context;
  bool cancelled;
};

static bool plan_track(void* opaque, const struct matroska_codec_track* track) {
  (void)opaque;
  (void)track;
  return true;
}

static bool plan_packet_seen(void* opaque, const struct matroska_codec_packet* p) {
  struct plan_scan* scan = opaque;
  if ((scan->count & 0x3FF) == 0 && scan->keep_going && !scan->keep_going(scan->context)) {
    scan->cancelled = true;
    return false;
  }
  int64_t pts;
  if (!block_pts(p, &scan->previous_pts, &scan->have_pts, &pts) || !p->size ||
      p->size > SAMPLE_LIMIT || scan->count >= PLAN_PACKET_LIMIT) {
    scan->bad = true;
    return false;
  }
  if (scan->count == scan->capacity) {
    size_t n = scan->capacity ? scan->capacity * 2 : 1024;
    plan_packet* grown = realloc(scan->packets, n * sizeof(*grown));
    if (!grown) {
      scan->bad = true;
      return false;
    }
    scan->packets = grown;
    scan->capacity = n;
  }
  scan->packets[scan->count++] = (plan_packet){p->offset, p->cluster_offset, pts, p->random_access};
  if (p->random_access && pts > scan->time && ++scan->syncs_after == scan->syncs_wanted) {
    scan->done = true;
    return false;
  }
  return true;
}

// Block headers of the track from the Cluster at `cluster` (zero: the first)
// through the syncs_wanted-th random-access block after time, or the end.
static bool plan_window(FILE* source, uint64_t track, uint64_t cluster, int64_t time,
                        unsigned syncs_wanted, struct plan_scan* scan) {
  *scan = (struct plan_scan){.time = time, .syncs_wanted = syncs_wanted,
                             .keep_going = scan->keep_going, .context = scan->context,
                             .packets = scan->packets, .capacity = scan->capacity};
  if (_fseeki64(source, 0, SEEK_SET)) return false;
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .only_track = track,
                                          .allow_header_stripping = true, .allow_zlib = true,
                                          .start_cluster_offset = cluster};
  bool okay = matroska_scan_with_options(source, &options, scan, plan_track, plan_packet_seen);
  return !scan->bad && !scan->cancelled && (okay || scan->done) && scan->count;
}

static int compare_cue_time(const void* a, const void* b) {
  const struct matroska_cue* x = a;
  const struct matroska_cue* y = b;
  if (x->time_ns != y->time_ns) return x->time_ns < y->time_ns ? -1 : 1;
  return (x->cluster_offset > y->cluster_offset) - (x->cluster_offset < y->cluster_offset);
}

struct cue_collect {
  uint64_t track;
  struct avc_cue_table* table;
  size_t capacity;
  bool may_drop;
  bool failed;
};

static bool collect_track(void* opaque, const struct matroska_codec_track* track) {
  struct cue_collect* c = opaque;
  if (track->number == c->track) c->may_drop = matroska_frame_may_drop(track);
  return true;
}

static bool collect_track_cue(void* opaque, const struct matroska_cue* cue) {
  struct cue_collect* c = opaque;
  struct avc_cue_table* t = c->table;
  if (cue->track != c->track || cue->time_ns > (uint64_t)INT64_MAX || !cue->cluster_offset) {
    return true;
  }
  if (t->count == c->capacity) {
    size_t n = c->capacity ? c->capacity * 2 : 1024;
    struct matroska_cue* grown = n <= CUE_LIMIT ? realloc(t->cues, n * sizeof(*grown)) : NULL;
    if (!grown) {
      c->failed = true;
      return false;
    }
    t->cues = grown;
    c->capacity = n;
  }
  t->cues[t->count++] = *cue;
  return true;
}

void avc_cue_table_retain(struct avc_cue_table* table) {
  if (table) InterlockedIncrement(&table->references);
}

void avc_cue_table_release(struct avc_cue_table* table) {
  if (!table || InterlockedDecrement(&table->references)) return;
  free(table->cues);
  free(table->verdicts.items);
  free(table);
}

void avc_cue_table_span(const struct avc_cue_table* table, int64_t* first_pts, int64_t* end_pts) {
  *first_pts = table ? table->first_pts : 0;
  *end_pts = table ? table->end_pts : INT64_MIN;
}

bool avc_cue_table_adjacent(const struct avc_cue_table* table, int64_t pts, bool next,
                            int64_t* time_ns) {
  bool found = false;
  for (size_t i = 0; table && time_ns && i < table->count; ++i) {
    if (table->cues[i].time_ns > INT64_MAX) continue;
    int64_t t = (int64_t)table->cues[i].time_ns;
    if (next ? t > pts && (!found || t < *time_ns) : t < pts && (!found || t > *time_ns)) {
      *time_ns = t;
      found = true;
    }
  }
  return found;
}

enum vp9_video_result avc_play_cue_table(FILE* source, struct avc_cue_table** out,
    vp9_play_continue keep_going, void* context, const char** detail) {
  *out = NULL;
  if (!matroska_source(source)) return VP9_VIDEO_UNSUPPORTED;
  uint64_t track = 0;
  enum vp9_video_result result = avc_play_matroska_track(source, &track, keep_going, context,
                                                         detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  struct avc_cue_table* t = calloc(1, sizeof(*t));
  if (!t) {
    *detail = "Cannot allocate the Cue table.";
    return VP9_VIDEO_ERROR;
  }
  t->references = 1;
  t->track = track;
  t->end_pts = INT64_MIN;
  double duration = -1;
  uint64_t scale = 1000000;
  struct cue_collect c = {.track = track, .table = t};
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .metadata_only = true,
      .on_cue = collect_track_cue, .only_track = track, .allow_header_stripping = true,
      .allow_zlib = true, .info_duration = &duration, .timestamp_scale = &scale};
  bool okay = !_fseeki64(source, 0, SEEK_SET) &&
              matroska_scan_with_options(source, &options, &c, collect_track, NULL);
  result = VP9_VIDEO_UNSUPPORTED;
  if (okay && !c.failed && !c.may_drop && t->count) {
    qsort(t->cues, t->count, sizeof(*t->cues), compare_cue_time);
    // The first picture is the earliest of the first GOPs (order_samples).
    struct plan_scan scan = {.keep_going = keep_going, .context = context};
    if (plan_window(source, track, 0, INT64_MIN, 3, &scan)) {
      t->first_pts = INT64_MAX;
      for (size_t i = 0; i < scan.count; ++i) {
        if (scan.packets[i].pts < t->first_pts) t->first_pts = scan.packets[i].pts;
      }
      if (duration > 0 && duration * (double)scale < 9.2e18) {
        t->end_pts = (int64_t)(duration * (double)scale);
      }
      result = VP9_VIDEO_COMPLETE;
    } else if (scan.cancelled) {
      result = VP9_VIDEO_ERROR;
      *detail = "Cue table canceled.";
    }
    free(scan.packets);
  }
  _fseeki64(source, 0, SEEK_SET);
  if (result == VP9_VIDEO_COMPLETE) *out = t;
  else avc_cue_table_release(t);
  return result;
}

struct seek_start {
  uint64_t restart_offset;
  bool proven;           // The window reached back to the first Cluster.
  uint64_t cluster;      // Zero: the first Cluster.
  uint64_t skip_before;  // The restart block's offset.
  int64_t from_pts;      // The time of the picture shown at the requested time.
  uint64_t skip_equal;
};

// The index's restart for the picture at time, from a window that starts at
// a Cue's Cluster (or the first Cluster). False: widen the window.
static bool plan_restart(const struct plan_scan* w, int64_t time, bool from_start, unsigned step,
                         struct seek_start* out) {
  const plan_packet* p = w->packets;
  size_t n = w->count;
  bool have_target = false;
  int64_t target = 0;
  for (size_t i = 0; i < n; ++i) {
    if (p[i].pts <= time && (!have_target || p[i].pts > target)) target = p[i].pts, have_target = true;
  }
  if (!have_target) {
    // Before the first picture, the first picture is shown (frame_at_time).
    if (!from_start) return false;
    target = p[0].pts;
    for (size_t i = 1; i < n; ++i) if (p[i].pts < target) target = p[i].pts;
  }
  // The shown picture: the last block of that time in decoding order.
  size_t d = 0;
  for (size_t i = 0; i < n; ++i) if (p[i].pts == target) d = i;
  size_t lowest = d;
  for (size_t i = 0; i < lowest; ++i) {
    if (p[i].pts > target) {
      lowest = i;
      break;
    }
  }
  size_t restart = SIZE_MAX;
  for (size_t i = lowest + 1; i-- > 0;) {
    if (p[i].sync && p[i].pts <= target) {
      restart = i;
      break;
    }
  }
  if (restart == SIZE_MAX) {
    // order_samples restarts at the first sample when no sync sample fits.
    if (!from_start) return false;
    restart = 0;
  }
  out->restart_offset = p[restart].offset;
  // A restart that failed its check: the sync block before it (checked_restart).
  for (unsigned k = 0; k < step && restart; ++k) {
    size_t prev = SIZE_MAX;
    for (size_t i = restart; i-- > 0;) {
      if (p[i].sync) {
        prev = i;
        break;
      }
    }
    if (prev == SIZE_MAX && !from_start) return false;
    restart = prev == SIZE_MAX ? 0 : prev;
  }
  if (step >= CHECK_STEPS) {
    if (!from_start) return false;
    restart = 0;
  }
  out->proven = from_start;
  out->cluster = from_start && restart == 0 ? 0 : p[restart].cluster;
  out->skip_before = from_start && restart == 0 ? 0 : p[restart].offset;
  out->from_pts = target;
  out->skip_equal = 0;
  for (size_t i = restart; i < d; ++i) out->skip_equal += p[i].pts == target;
  return true;
}

bool avc_play_index_restart_offset(const struct avc_play_index* idx, int64_t time_ns,
                                   uint64_t* offset) {
  uint64_t d;
  if (!avc_play_index_frame_at_time(idx, time_ns, &d)) return false;
  *offset = idx->samples[idx->restart[d]].offset;
  return true;
}

enum vp9_video_result avc_play_seek_time(FILE* source, unsigned threads,
    const struct avc_cue_table* table, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  if (!table || !table->count || !display) {
    *detail = "Invalid H.264 seek request.";
    return VP9_VIDEO_ERROR;
  }
  // The latest Cue at or before the time; the window starts one Cue earlier
  // and widens a Cue at a time while the restart is not inside it.
  size_t lo = 0, hi = table->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if ((int64_t)table->cues[mid].time_ns <= time_ns) lo = mid + 1;
    else hi = mid;
  }
  size_t cue = lo;  // Cues [0, cue) are at or before the time.
  struct plan_scan scan = {.keep_going = keep_going, .context = context};
  struct seek_start start, first_start;
  bool planned = false, checked = false;
  for (unsigned step = 0; step <= CHECK_STEPS; ++step) {
    planned = false;
    for (unsigned tries = 0; !planned && tries < 8; ++tries) {
      // Cue index of the window start: two before the time's on the first try.
      size_t back = (size_t)tries + 2;
      bool from_start = cue < back;
      uint64_t cluster = from_start ? 0 : table->cues[cue - back].cluster_offset;
      if (!plan_window(source, table->track, cluster, time_ns, 2, &scan)) break;
      planned = plan_restart(&scan, time_ns, from_start, step, &start);
      if (from_start) break;
    }
    if (!planned && !scan.cancelled && !(keep_going && !keep_going(context))) {
      // Plan from the first Cluster (the index's own view of the start).
      planned = plan_window(source, table->track, 0, time_ns, 2, &scan) &&
                plan_restart(&scan, time_ns, true, step, &start);
    }
    if (!planned) break;
    if (!step) first_start = start;
    if (!start.cluster && !start.skip_before) {
      if (info) info->restart_kind = VIEWER_RESTART_FIRST_BLOCK;
      break;  // From the first block.
    }
    if (!avc_play_restart_checks) break;
    // The restart holds once a check pass finds it exact (checked_restart).
    struct verdict_cache* cache = (struct verdict_cache*)&table->verdicts;  // Mutable, locked.
    unsigned kind = VIEWER_RESTART_STRICT;
    int known = verdict_lookup(cache, start.skip_before, start.from_pts, &kind, NULL);
    if (known == CHECK_SAFE) {
      checked = true;
      if (info) info->restart_kind = kind;
      break;
    }
    if (known == CHECK_UNSAFE) {
      if (info) ++info->steps_back;
      continue;
    }
    if (_fseeki64(source, 0, SEEK_SET)) break;
    struct avc_run c = {.display = display, .keep_going = keep_going, .context = context,
                        .seeking = true, .start_cluster = start.cluster,
                        .skip_before = start.skip_before, .from_pts = start.from_pts,
                        .checking = true, .check_pts = start.from_pts, .check_tainted = INT64_MIN};
    const char* ignored;
    InterlockedIncrement((volatile LONG*)&avc_play_check_passes);
    if (run_stream(source, threads, &c, &ignored) != VP9_VIDEO_COMPLETE) {
      planned = false;
      scan.cancelled = true;
      break;
    }
    verdict_store(cache, start.skip_before, &c, false, 0);
    if (info) info->recovery_sei = c.check_sei;
    if (c.check_state == CHECK_SAFE) {
      checked = true;
      if (info) info->restart_kind = c.check_kind;
      break;
    }
    if (info) ++info->steps_back;
  }
  bool cancelled = scan.cancelled;
  free(scan.packets);
  if (!planned) {
    *detail = cancelled ? "H.264 seek canceled." : "Cannot plan an H.264 seek from the Cues.";
    return VP9_VIDEO_ERROR;
  }
  if (_fseeki64(source, 0, SEEK_SET)) {
    *detail = "Cannot read the Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  struct avc_run r = {.display = display, .keep_going = keep_going, .context = context,
                      .seeking = true, .start_cluster = start.cluster,
                      .skip_before = start.skip_before, .from_pts = start.from_pts,
                      .skip_equal = start.skip_equal, .number_base = number_base,
                      .info = info};
  // Known before the pass plays: the player checks it when the index arrives
  // (against the index's restart before its own checks, the same candidate).
  if (info) {
    // A strict verdict counts once the index tells whether a long-term frame
    // may be held at the restart (long_term_before): until then unverified.
    info->proven = info->restart_kind == VIEWER_RESTART_STRICT ? false : start.proven || checked;
    info->restart_offset = first_start.restart_offset;
  }
  return run_stream(source, threads, &r, detail);
}

// ---------------- Reverse windows

void avc_reverse_cache_clear(struct avc_reverse_cache** cache) {
  if (!cache || !*cache) return;
  for (unsigned i = 0; i < (*cache)->stored; ++i) free((void*)(*cache)->pictures[i].i420);
  avc_play_index_release((*cache)->index);
  free(*cache);
  *cache = NULL;
}

enum vp9_video_result avc_play_remember(FILE* source, unsigned threads,
    const struct avc_play_index* idx, uint64_t first, struct avc_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  avc_reverse_cache_clear(cache);
  return avc_play_from(source, threads, idx, first, display, keep_going, context, detail);
}

// A reverse window never decodes inter pictures backwards. Decode from the
// restart in coding order and retain only the requested tail, all of which
// shares that restart.
static struct avc_reverse_cache* window_for(struct avc_play_index* idx, uint64_t through) {
  if (!idx || through >= idx->timing.count) return NULL;
  struct avc_reverse_cache* c = calloc(1, sizeof(*c));
  if (!c) return NULL;
  c->index = idx;
  avc_play_index_retain(idx);
  c->through = through;
  uint32_t restart = idx->restart[through];
  uint64_t low = through;
  while (low > 0 && idx->restart[low - 1] == restart) --low;
  size_t pictures = idx->frame_bytes ? WINDOW_BYTES / idx->frame_bytes : WINDOW_PICTURES;
  if (pictures > WINDOW_PICTURES) pictures = WINDOW_PICTURES;
  if (pictures < 1) pictures = 1;
  c->first = through - low + 1 > pictures ? through + 1 - pictures : low;
  return c;
}

struct capture {
  struct avc_reverse_cache* cache;
  vp9_play_display display;
  vp9_play_continue keep_going;
  void* context;
  bool ready;
  bool failed;
};

static bool capture_alive(void* opaque) {
  struct capture* cp = opaque;
  return !cp->keep_going || cp->keep_going(cp->context);
}

static bool capture_picture(void* opaque, const struct vp9_play_frame* f) {
  struct capture* cp = opaque;
  struct avc_reverse_cache* c = cp->cache;
  if (f->index <= c->through && !cp->failed) {
    uint8_t* p = malloc(f->bytes);
    if (!p || f->index != c->first + c->stored || c->stored == WINDOW_PICTURES) {
      free(p);
      cp->failed = true;
    } else {
      memcpy(p, f->i420, f->bytes);
      struct vp9_play_frame* dst = &c->pictures[c->stored++];
      *dst = *f;
      dst->i420 = p;
      cp->ready = f->index == c->through;
    }
  }
  if (cp->display) return f->index < c->through || cp->display(cp->context, f);
  return f->index < c->through && !cp->failed;
}

enum vp9_video_result avc_play_seek_for_reverse(FILE* source, unsigned threads,
    struct avc_play_index* idx, uint64_t first, struct avc_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  avc_reverse_cache_clear(cache);
  if (!cache || !(*cache = window_for(idx, first)))
    return avc_play_from(source, threads, idx, first, display, keep_going, context, detail);
  struct capture cp = {*cache, display, keep_going, context, false, false};
  enum vp9_video_result result = avc_play_from(source, threads, idx, (*cache)->first,
      capture_picture, capture_alive, &cp, detail);
  if (!cp.ready) avc_reverse_cache_clear(cache);
  return result;
}

// The next reverse window decodes on its own thread while the caller shows
// the current one, so a GOP boundary costs no display time. Only the worker
// touches the source and the decoder meanwhile; caller callbacks stay on the
// calling thread.
struct prefetch {
  FILE* source;
  unsigned threads;
  const struct avc_play_index* idx;
  struct avc_reverse_cache* cache;
  volatile LONG cancelled;
  bool ready, failed;
  const char* detail;
};

static bool prefetch_alive(void* opaque) {
  struct prefetch* job = opaque;
  return !InterlockedCompareExchange(&job->cancelled, 0, 0);
}

static void prepare_window(struct prefetch* job, vp9_play_continue alive, void* alive_context) {
  struct capture cp = {job->cache, NULL, alive, alive_context, false, false};
  avc_play_from(job->source, job->threads, job->idx, job->cache->first, capture_picture,
                capture_alive, &cp, &job->detail);
  job->ready = cp.ready;
  job->failed = cp.failed;
}

static unsigned __stdcall prefetch_thread(void* opaque) {
  prepare_window(opaque, prefetch_alive, opaque);
  return 0;
}

enum vp9_video_result avc_play_reverse_cached(FILE* source, unsigned threads,
    const struct avc_play_index* idx, uint64_t first, bool loop,
    struct avc_reverse_cache** cache, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct avc_reverse_cache* c = cache ? *cache : NULL;
  if (cache) *cache = NULL;
  if (!idx || first >= idx->timing.count || !display) {
    avc_reverse_cache_clear(&c);
    *detail = "Invalid H.264 reverse range.";
    return VP9_VIDEO_ERROR;
  }
  if (!same_file(source, &idx->stamp)) {
    avc_reverse_cache_clear(&c);
    *detail = "The file changed since the H.264 index was built.";
    return VP9_VIDEO_ERROR;
  }
  if (c && (idx != c->index || first < c->first || first > c->through)) avc_reverse_cache_clear(&c);
  bool starting = true;
  for (;;) {
    if (!c) {
      c = window_for((struct avc_play_index*)idx, first);
      if (!c) {
        *detail = "Cannot allocate an H.264 reverse window.";
        return VP9_VIDEO_ERROR;
      }
      struct capture cp = {c, NULL, keep_going, context, false, false};
      avc_play_from(source, threads, idx, c->first, capture_picture, capture_alive, &cp, detail);
      if (!cp.ready) {
        if (cp.failed) *detail = "Cannot retain an H.264 reverse picture.";
        avc_reverse_cache_clear(&c);
        return VP9_VIDEO_ERROR;
      }
    }
    uint64_t low = c->first;
    bool more = low || loop;
    uint64_t next = (low ? low : idx->timing.count) - 1;
    struct prefetch job = {source, threads, idx, NULL, 0, false, false, NULL};
    HANDLE worker = NULL;
    if (more && (job.cache = window_for((struct avc_play_index*)idx, next))) {
      uint64_t needed = job.cache->through - job.cache->first + 1;
      if (starting && 2 * (first - low + 1) < needed) {
        // A short first window cannot cover the next window's decoding.
        // Prepare that window before showing any timed picture.
        prepare_window(&job, keep_going, context);
      } else {
        worker = (HANDLE)_beginthreadex(NULL, 0, prefetch_thread, &job, 0, NULL);
        if (!worker) avc_reverse_cache_clear(&job.cache);
      }
    }
    starting = false;
    bool shown = true;
    for (uint64_t pos = first;; --pos) {
      if ((keep_going && !keep_going(context)) || !display(context, &c->pictures[pos - low])) {
        shown = false;
        break;
      }
      if (pos == low) break;
    }
    if (worker) {
      if (!shown) InterlockedExchange(&job.cancelled, 1);
      while (WaitForSingleObject(worker, 10) == WAIT_TIMEOUT) {
        if (shown && keep_going && !keep_going(context)) {
          shown = false;
          InterlockedExchange(&job.cancelled, 1);
        }
      }
      CloseHandle(worker);
    }
    avc_reverse_cache_clear(&c);
    if (!shown) {
      avc_reverse_cache_clear(&job.cache);
      *detail = "H.264 reverse stopped.";
      return VP9_VIDEO_ERROR;
    }
    if (!more) return VP9_VIDEO_COMPLETE;
    first = next;
    if (job.cache && job.ready) {
      c = job.cache;  // Otherwise decode the window in this thread.
    } else {
      avc_reverse_cache_clear(&job.cache);
    }
  }
}
