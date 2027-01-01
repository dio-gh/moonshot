// Play AVC and HEVC from MP4 or Matroska, and AVC from MPEG-PS. The Wuffs
// decoder host owns its workers and returns pictures in presentation
// order. MP4 sample tables give the index directly: no pass over the media
// data. A Matroska index needs a pass over every Cluster, so playback from the
// start streams blocks from the scanner while the viewer builds the index in
// the background, and only seeks and reverse playback wait for it.
#include "avc-play.h"
#include "moon-trace.h"
#include "video-orient.h"
#include "media-prefix.h"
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
#include "../../hevc/hevc_host.h"
#include "../../hevc/hevc_framing.h"
#include "../../ebml/matroska_avc_aac.h"
#include "../../ebml/matroska_content.h"
#include "../../ebml/viewer_select.h"
#include "hdr-video.h"
#include "player-stage.h"
#ifdef WUFFS_VIEWER_IVF
#include "../../ivf/ivf.h"
#endif
#ifdef WUFFS_VIEWER_SUBTITLES
// Keep the demuxer usable without a renderer or a subtitle index.
static __declspec(thread) avc_text_source text_source;

void avc_bind_text_source(avc_text_source source) {
  text_source = source;
}
#endif

#define NO_DISPLAY UINT32_MAX

enum {
  SAMPLE_LIMIT = 16 * 1024 * 1024,
  MAX_THREADS = 12,
  B_TRIAL_SAMPLES = 288,  // 256 display pictures plus reorder and worker lead.
  WINDOW_BYTES = 192 * 1024 * 1024,
  WINDOW_PICTURES = 120,
  OPENING_PACKETS = 256,
  RANK_STRIDE = 256,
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
  uint8_t* config;  // Decoder configuration, or NULL when unusable.
  size_t config_size;
  unsigned length_width;
};

enum avc_container { AVC_MP4, AVC_MATROSKA, AVC_PROGRAM, AVC_FLV, AVC_IVF };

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
  uint32_t* sync_samples;  // Same visible keys in decoding order.
  uint32_t* rank;  // Number of visible samples before each RANK_STRIDE group, if edited.
  size_t keyframe_count;
  uint8_t* config;      // Decoder configuration.
  size_t config_size;
  unsigned length_width;
  // Every sample description of an MP4 track with more than one. A sample
  // of another description than the one before it first feeds its
  // configuration's parameter sets, as FFmpeg passes the new configuration
  // to its decoder with the sample (libavformat/mov.c, mov_read_packet).
  struct avc_description* descriptions;
  uint32_t description_count;
  bool hevc;
  bool linear_hevc;  // A single MP4 description and one ordered PTS per sample.
  h264_sps_info sps;  // Common sizing and profile fields used by the index.
  size_t frame_bytes;
  enum avc_container container;
  unsigned transport_stride;  // 0 for PS, otherwise the physical TS packet size.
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
  volatile LONG keep_reference_b;  // A previous walk needed a reference B picture.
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
  size_t retained;
  // Absolute index modulo WINDOW_PICTURES selects a slot. The newest
  // picture is full. A nonzero patch length on an earlier slot records
  // how to reconstruct it in place from the next picture's bytes.
  size_t patch[WINDOW_PICTURES];
  uint8_t* scratch;
  size_t capacity;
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
    free(idx->sync_samples);
    free(idx->rank);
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

static int compare_order(void* context, const void* a, const void* b) {
  const sample_entry* samples = context;
  uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
  if (samples[x].pts != samples[y].pts) return samples[x].pts < samples[y].pts ? -1 : 1;
  return (x > y) - (x < y);
}

static int compare_u32(const void* a, const void* b) {
  uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
  return (x > y) - (x < y);
}

// Keep transport differences at the NAL boundary. HEVC framing is checked
// by Wuffs. Only a Matroska track can use the legacy private-record form.
struct hevc_visit {
  avc_nal_visitor visit;
  void* context;
  const char* error;
};

static bool hevc_visitor(void* opaque, uint8_t* nal, size_t size) {
  struct hevc_visit* v = opaque;
  if (v->visit) v->error = v->visit(v->context, nal, size);
  return !v->error;
}

// H.264 and H.265 Annex B use the same byte-stream start code scanner.
// The scanner only splits units. Their headers and payload still go to
// the corresponding codec. AVC byte streams require an explicit choice
// of framing for the track, never a guess on an individual sample.
static const char* avc_annex_b(uint8_t* data, size_t size, avc_nal_visitor visit, void* context) {
  struct hevc_visit v = {visit, context, NULL};
  if (!hevc_read_annex_b_sample(data, size, hevc_visitor, &v))
    return v.error ? v.error : "Invalid Annex B AVC sample.";
  return NULL;
}

static const char* visit_config(bool hevc, bool matroska, uint8_t* data, size_t size,
                                unsigned* width, avc_nal_visitor visit, void* context) {
  if (!hevc) {
    if (matroska && !size) {
      if (width) *width = 0;
      return NULL;
    }
    return avc_visit_config(data, size, width, visit, context);
  }
  if (!size && !matroska) {
    // Explicitly empty hev1 hvcC only. index_samples checks the box
    // identity and probe_picture checks the entire first access unit.
    if (width) *width = 0;
    return NULL;
  }
  struct hevc_visit v = {visit, context, NULL};
  unsigned n = 0;
  if (!hevc_read_hvcc(data, size, matroska, &n, hevc_visitor, &v)) {
    // A small set of non-standard hev1 descriptions carry Annex B in
    // both hvcC and the samples. The index admits that form only with a
    // four-byte start code and a VPS. Never guess framing per sample.
    if (matroska || v.error || !hevc_read_annex_b_sample(data, size, hevc_visitor, &v)) {
      return v.error ? v.error : "Invalid HEVC decoder configuration.";
    }
    n = 0;  // A length prefix has width 1, 2 or 4. Zero selects Annex B.
  }
  if (width) *width = n;
  return NULL;
}

static const char* visit_sample(bool hevc, bool matroska, uint8_t* data, size_t size,
                                unsigned width, avc_nal_visitor visit, void* context) {
  if (!hevc) return width ? avc_visit_sample(data, size, width, visit, context)
                          : avc_annex_b(data, size, visit, context);
  struct hevc_visit v = {visit, context, NULL};
  bool ok = matroska ? hevc_read_matroska_sample(data, size, width, hevc_visitor, &v)
                     : width ? hevc_read_sample(data, size, width, hevc_visitor, &v)
                             : hevc_read_annex_b_sample(data, size, hevc_visitor, &v);
  if (!ok) {
    return v.error ? v.error : "Invalid HEVC sample.";
  }
  return NULL;
}

struct sps_probe {
  h264_sps_info* info;
  bool hevc;
  bool found;
  bool inband;
  unsigned phase;
  bool allow_aud;
};

static const char* probe_nal(void* context, uint8_t* nal, size_t size) {
  struct sps_probe* p = context;
  if (p->found && !p->inband) return NULL;
  if (p->hevc) {
    unsigned type;
    bool first;
    const char* error = hevc_probe_nal(nal, size, &type, &first);
    if (error) return error;
    if (p->inband) {
      // Require in-band VPS, SPS, PPS and IRAP at a fresh start. An
      // Annex B record in IVF can begin with an access unit delimiter.
      if (p->allow_aud && !p->phase && type == 35) return NULL;
      if (p->phase == 0 && type != 32) return "Missing in-band HEVC VPS.";
      if (p->phase < 3 && type == 32 + p->phase) ++p->phase;
      if (type <= 31 && p->phase < 4) {
        if (p->phase != 3 || !first || type < 16 || type > 21) return "Missing in-band HEVC IRAP.";
        p->phase = 4;
      }
    }
    if (type != 33 || p->found) return NULL;
    hevc_sps_info s;
    if (!hevc_probe_sps(nal, size, &s)) {
      *p->info = (h264_sps_info){.width = s.width, .height = s.height, .profile = s.profile,
        .level = s.level, .chroma_format = s.chroma_format,
        .sar_width = s.sar_width, .sar_height = s.sar_height,
        .bit_depth = s.bit_depth > s.chroma_bit_depth ? s.bit_depth : s.chroma_bit_depth};
      p->found = true;
    }
  } else if (size) {
    unsigned type = nal[0] & 31;
    if (type == 7 && !p->found) p->found = !h264_probe_sps(nal, size, p->info);
    if (p->inband && p->phase < 4) {
      if (type == 7 && p->found) p->phase = 1;
      if (type == 8 && p->phase == 1) p->phase = 2;
      if (type >= 1 && type <= 5) {
        if (type != 5 || p->phase != 2) return "Missing in-band AVC SPS, PPS or IDR.";
        p->phase = 4;
      }
    }
  }
  return NULL;
}

static bool mp4_is_hevc(uint32_t codec) {
  return codec == MP4_TAG('h','v','c','1') || codec == MP4_TAG('h','e','v','1');
}

bool avc_play_supported_mp4(uint32_t codec) {
  return mp4_is_hevc(codec) || codec == MP4_TAG('a','v','c','1') || codec == MP4_TAG('a','v','c','3');
}

static int64_t ticks_ns(uint64_t ticks, uint32_t scale) {
  if (!scale || ticks / scale > (uint64_t)INT64_MAX / 1000000000u - 1) return INT64_MAX;
  return (int64_t)(ticks / scale) * 1000000000 + (int64_t)((ticks % scale) * 1000000000u / scale);
}

static size_t find_track(const mp4_index* mp4) {
  for (size_t i = 0; i < mp4_index_track_count(mp4); ++i) {
    mp4_track_info t;
    if (mp4_index_track(mp4, i, &t) && viewer_video_accept(t.id) &&
        t.handler == MP4_TAG('v','i','d','e') && avc_play_supported_mp4(t.codec)) return i;
  }
  return SIZE_MAX;
}

// Number the count samples not marked NO_DISPLAY in presentation order, by
// time and then decode order, and derive restarts and keyframes from the
// sync samples, which syncs lists in decode order.
static const char* order_samples(struct avc_play_index* idx, const uint32_t* syncs,
                                 size_t sync_count, uint64_t count) {
  MS_TRACE(NAL_ORDER, idx->sample_count, count, sync_count, idx->hevc);
  idx->display = malloc((count ? count : 1) * sizeof(uint32_t));
  idx->restart = malloc((count ? count : 1) * sizeof(uint32_t));
  idx->keyframes = malloc((sync_count ? sync_count : 1) * sizeof(uint32_t));
  idx->sync_samples = malloc((sync_count ? sync_count : 1) * sizeof(uint32_t));
  if (count < idx->sample_count)
    idx->rank = malloc((1 + idx->sample_count / RANK_STRIDE) * sizeof(uint32_t));
  if (!idx->display || !idx->restart || !idx->keyframes ||
      !idx->sync_samples || (count < idx->sample_count && !idx->rank)) {
    return "Cannot allocate the AVC/HEVC display index.";
  }
  // Most samples arrive in order or behind a few future references.
  // Sort just the display map, inserting after equal timestamps to keep
  // decode order. Bound the work even on arbitrarily permuted edits.
  size_t n = 0;
  bool local = true;
  for (uint32_t i = 0; i < idx->sample_count; ++i) {
    if (idx->rank && !(i % RANK_STRIDE)) idx->rank[i / RANK_STRIDE] = (uint32_t)n;
    if (idx->samples[i].display != NO_DISPLAY) {
      size_t j = n;
      while (local && j && idx->samples[i].pts < idx->samples[idx->display[j - 1]].pts) {
        idx->display[j] = idx->display[j - 1];
        --j;
        if (n - j == 16) local = false;
      }
      idx->display[j] = i;
      ++n;
    }
  }
  if (!local) qsort_s(idx->display, n, sizeof(uint32_t), compare_order, idx->samples);
  idx->linear_hevc = idx->hevc && idx->container == AVC_MP4 && count == idx->sample_count &&
                     !idx->description_count && idx->length_width;
  for (size_t d = 0; d < n; ++d) {
    uint32_t sample = idx->display[d];
    if (idx->linear_hevc &&
        (sample != d || (d && idx->samples[d].pts <= idx->samples[d - 1].pts))) idx->linear_hevc = false;
    idx->samples[sample].display = (uint32_t)d;
  }

  // Decoding for display d restarts at the latest sync sample that precedes
  // every sample shown at or after d, and is itself shown no later than d.
  // The second rule skips the leading pictures of an open GOP.
  // Both limits decrease monotonically on this walk. A sync point
  // rejected here cannot qualify for any earlier display index.
  size_t lo = sync_count;
  for (uint64_t d = count; d-- > 0;) {
    while (lo && syncs[lo - 1] > idx->display[d]) --lo;
    uint32_t restart = 0;
    while (lo > 0) {
      uint32_t candidate = syncs[lo - 1];
      uint32_t shown = idx->samples[candidate].display;
      if (shown == NO_DISPLAY
              ? (!idx->hevc || idx->samples[candidate].pts <= idx->samples[idx->display[d]].pts)
              : shown <= d) {
        restart = candidate;
        break;
      }
      --lo;
    }
    idx->restart[d] = restart;
  }
  bool sorted = true;
  for (size_t i = 0; i < sync_count; ++i) {
    uint32_t shown = idx->samples[syncs[i]].display;
    if (shown != NO_DISPLAY) {
      if (idx->keyframe_count && shown < idx->keyframes[idx->keyframe_count - 1]) sorted = false;
      idx->sync_samples[idx->keyframe_count] = syncs[i];
      idx->keyframes[idx->keyframe_count++] = shown;
    }
  }
  if (!sorted) qsort(idx->keyframes, idx->keyframe_count, sizeof(uint32_t), compare_u32);
  idx->timing.count = count;
  MS_TRACE(NAL_ORDERED, idx->keyframe_count, local, sorted, idx->linear_hevc);
  return NULL;
}

static const char* index_samples(struct avc_play_index* idx, mp4_index* mp4, size_t track,
                                 vp9_play_continue keep_going, void* context, bool* cancelled) {
  mp4_track_info info;
  if (!mp4_index_track(mp4, track, &info)) return "Cannot read the MP4 AVC/HEVC track.";
  idx->hevc = mp4_is_hevc(info.codec);
  const char* error = NULL;
  mp4_cursor* reader = mp4_index_cursor(mp4, track);
  if (!reader) return "Cannot read the MP4 video sample table.";
  video_orientation(idx->orient, info.display);
  mp4_colour(idx, &info);
  bool inband = !info.config_size && info.config_offset && info.descriptions == 1 &&
                info.codec == MP4_TAG('h','e','v','1');
  idx->config = info.config_size ? malloc(info.config_size) : NULL;
  idx->config_size = info.config_size;
  if (!inband && (!idx->config ||
                  !mp4_index_read(mp4, info.config_offset, idx->config, info.config_size))) {
    mp4_cursor_free(reader);
    return "Cannot read the MP4 video configuration.";
  }
  error = visit_config(idx->hevc, false, idx->config, idx->config_size, &idx->length_width, NULL, NULL);
  if (error) {
    mp4_cursor_free(reader);
    return error;
  }
  if (info.descriptions > 1) {
    idx->descriptions = calloc(info.descriptions, sizeof(*idx->descriptions));
    if (!idx->descriptions) {
      mp4_cursor_free(reader);
      return "Cannot allocate the MP4 video configurations.";
    }
    idx->description_count = info.descriptions;
    for (uint32_t i = 0; i < info.descriptions; ++i) {
      mp4_description d;
      struct avc_description* e = &idx->descriptions[i];
      if (!mp4_index_description(mp4, track, i + 1, &d) ||
          (!avc_play_supported_mp4(d.codec) || mp4_is_hevc(d.codec) != idx->hevc) ||
          d.config_size < 7 || !(e->config = malloc(d.config_size))) {
        continue;
      }
      e->config_size = d.config_size;
      if (!mp4_index_read(mp4, d.config_offset, e->config, d.config_size) ||
          visit_config(idx->hevc, false, e->config, e->config_size, &e->length_width, NULL, NULL)) {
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
    int status = mp4_nal_timing_next(reader, &info, mp4_index_timescale(mp4), &packet, &error);
    if (status > 0 && idx->hevc && idx->description_count &&
        !sample_description(idx, packet.sample.description)) {
      error = "Missing HEVC sample description.";
      break;
    }
    if (status <= 0) break;
    if ((idx->sample_count & 0xFFFF) == 0 && keep_going && !keep_going(context)) {
      *cancelled = true;
      break;
    }
    if (idx->sample_count >= 0x7FFFFFFF) {
      error = "Too many AVC/HEVC samples.";
      break;
    }
    if (idx->sample_count == capacity) {
      size_t n = capacity ? capacity * 2 : 4096;
      sample_entry* s = realloc(idx->samples, n * sizeof(*s));
      if (!s) {
        error = "Cannot allocate the AVC/HEVC sample index.";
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
          error = "Cannot allocate the AVC/HEVC sync index.";
          break;
        }
        syncs = s;
        sync_capacity = n;
      }
      syncs[sync_count++] = idx->sample_count;
    }
    MS_TRACE(NAL_INDEX_SAMPLE, idx->sample_count, packet.sample.offset, packet.sample.size, packet.pts_ns);
    MS_TRACE(NAL_ISO_SAMPLE, packet.sample.duration, packet.sample.description,
             packet.sample.sync, packet.in_edit);
    idx->samples[idx->sample_count++] = (sample_entry){packet.sample.offset, packet.pts_ns,
        packet.sample.size, packet.sample.duration, packet.in_edit ? 0 : NO_DISPLAY,
        packet.sample.description};
    in_edit += packet.in_edit;
    if (packet.in_edit && packet.sample.pts > last_ticks) {
      last_ticks = packet.sample.pts;
      last_ticks_duration = packet.sample.duration;
    }
  }
  mp4_cursor_free(reader);
  if (!error && !*cancelled && !idx->sample_count) error = "The MP4 AVC/HEVC track has no samples.";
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

static const char* sample_payload(const struct avc_play_index* idx,
    struct matroska_frame_decoder* content, uint8_t* sample, size_t span,
    const uint8_t** frame, size_t* total);

// For in-band configuration the AVC path accepts empty Matroska
// CodecPrivate, while HEVC uses the empty hev1 configuration rules.
static bool matroska_config(const struct avc_play_index* idx) {
  return idx->container == AVC_IVF ? !idx->hevc : idx->container != AVC_MP4;
}

// The SPS gives the picture size and the reverse window budget. An avc3/hev1 MP4
// or a Matroska track may carry its parameter sets in the samples only.
static const char* probe_picture(struct avc_play_index* idx, FILE* source) {
  struct sps_probe probe = {.info = &idx->sps, .hevc = idx->hevc,
                            .inband = !idx->config_size, .allow_aud = idx->container == AVC_IVF};
  const struct avc_description* active =
      idx->sample_count ? sample_description(idx, idx->samples[0].description) : NULL;
  visit_config(idx->hevc, matroska_config(idx),
               active ? active->config : idx->config, active ? active->config_size : idx->config_size,
               NULL, probe_nal, &probe);
  if (!probe.found && idx->sample_count) {
    const sample_entry* s = &idx->samples[0];
    uint8_t* data = s->size && s->size <= SAMPLE_LIMIT ? malloc(s->size) : NULL;
    struct matroska_frame_decoder content;
    matroska_frame_decoder_init(&content, &idx->content, SAMPLE_LIMIT);
    const uint8_t* frame;
    size_t size;
    if (data && !_fseeki64(source, (int64_t)s->offset, SEEK_SET) &&
        fread(data, 1, s->size, source) == s->size &&
        !sample_payload(idx, &content, data, s->size, &frame, &size)) {
      // The NAL visitors leave the sample unchanged.
      const char* error = visit_sample(idx->hevc, idx->container == AVC_MATROSKA,
          (uint8_t*)frame, size, active ? active->length_width : idx->length_width,
          probe_nal, &probe);
      if (probe.inband && (error || probe.phase != 4)) probe.found = false;
    }
    matroska_frame_decoder_free(&content);
    free(data);
  }
  if (!probe.found) return "Missing or unsupported AVC/HEVC sequence parameter set.";
  unsigned w = idx->sps.width, h = idx->sps.height;
  MS_TRACE(NAL_SPS, w, h, idx->sps.bit_depth, idx->sps.profile);
  if (!vp9_play_valid_dimensions(w, h)) return "Unsupported AVC/HEVC picture size.";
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
    *detail = "No AVC/HEVC video track in this MP4.";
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
  fpos_t position;
  if (!source || fgetpos(source, &position)) return false;
  bool found = !fseek(source, 0, SEEK_SET) && viewer_read_ebml_prefix(source);
  return !fsetpos(source, &position) && found;
}

struct late_choice {
  // The first track of each rank: 2 for a disabled track, plus 1 for a
  // non-default one.
  uint64_t first[4];
};

static bool late_track(void* opaque, const struct matroska_codec_track* track) {
  struct late_choice* c = opaque;
  if (!viewer_video_accept(track->number)) return true;
  unsigned rank = 2u * !track->enabled + !track->flag_default;
  if (!c->first[rank]) c->first[rank] = track->number;
  return true;
}

enum vp9_video_result avc_play_matroska_track(FILE* source, uint64_t* track,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct viewer_video_choice choice;
  enum vp9_video_result result = viewer_detect_video(source, &choice, keep_going, context);
  if (result == VP9_VIDEO_COMPLETE &&
      (choice.codec == VIEWER_VIDEO_AVC || choice.codec == VIEWER_VIDEO_HEVC)) {
    *track = choice.track;
    return VP9_VIDEO_COMPLETE;
  }
  if (result != VP9_VIDEO_ERROR) {
    *detail = "No enabled AVC/HEVC video track is selected in this Matroska file.";
    return result == VP9_VIDEO_COMPLETE ? VP9_VIDEO_NO_TRACK : result;
  }
  *detail = "Cannot read a supported video track from this file.";
  if ((keep_going && !keep_going(context)) || !matroska_source(source)) return VP9_VIDEO_ERROR;
  // Only the packet scanner follows the SeekHead to an Info or Tracks element
  // stored after the Clusters. It selects among AVC and HEVC tracks alone, by the
  // same rule: the first enabled default track, else the first enabled one,
  // else, as FFmpeg ignores FlagEnabled, the first disabled default track
  // or the first disabled one.
  fpos_t position;
  if (fgetpos(source, &position) || fseek(source, 0, SEEK_SET)) return VP9_VIDEO_ERROR;
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .metadata_only = true,
                                          .allow_inband_avc = true,
                                          .read_live = keep_going, .read_context = context,
                                          .codec_mask = (UINT32_C(1) << MATROSKA_AVC) |
                                                        (UINT32_C(1) << MATROSKA_HEVC),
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
  if (track->codec != MATROSKA_AVC && track->codec != MATROSKA_HEVC) {
    return "The selected Matroska track is neither AVC nor HEVC.";
  }
  // Some capture tools mux a byte stream without CodecPrivate into a
  // V_MPEG4/ISO/AVC track. Require the first decoded access unit to
  // supply its own SPS and PPS. Never override an explicit avcC.
  if (track->codec == MATROSKA_AVC && !track->private_size) {
    *length_width = 0;
    return NULL;
  }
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
    return "Cannot read the Matroska AVC/HEVC decoder configuration.";
  }
  const char* error = visit_config(track->codec == MATROSKA_HEVC, true, data, bytes, length_width, NULL, NULL);
  if (error) {
    free(data);
    return error;
  }
  free(*config);
  *config = data;
  *size = bytes;
  return NULL;
}

struct packet_build {
  void (*progress)(void*, uint64_t);
  void* observer;
  uint64_t watermark;
  uint32_t sample_limit;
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
  struct packet_build* b = opaque;
  struct avc_play_index* idx = b->idx;
  if (b->have_track) {
    b->error = "Duplicate Matroska AVC/HEVC track.";
    return false;
  }
  b->have_track = true;
  idx->hevc = track->codec == MATROSKA_HEVC;
  b->default_duration = track->default_duration_ns;
  matroska_colour(&idx->colour, &idx->container_hdr, track);
  matroska_frame_decoder_init(&b->content, track, SAMPLE_LIMIT);
  // Samples decode after the scan, with the index's own copy.
  if (!matroska_codec_track_copy(&idx->content, track)) {
    b->error = "Cannot allocate the Matroska AVC/HEVC track.";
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
static bool undecodable_block(struct packet_build* b, const struct matroska_codec_packet* p,
                              bool* drop) {
  *drop = false;
  if (p->size > b->stored_capacity) {
    uint8_t* grown = realloc(b->stored, (size_t)p->size);
    if (!grown) {
      b->error = "Cannot allocate an AVC/HEVC sample buffer.";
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
    b->error = "Cannot read an AVC/HEVC sample.";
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

static bool append_packet(struct packet_build* b, uint64_t offset, int64_t pts, uint32_t size,
                          bool sync) {
  struct avc_play_index* idx = b->idx;
  if (idx->sample_count >= b->sample_limit) {
    b->error = "Too many AVC/HEVC samples.";
    return false;
  }
  if (idx->sample_count == b->capacity) {
    size_t n = b->capacity ? b->capacity * 2 : 4096;
    sample_entry* s = realloc(idx->samples, n * sizeof(*s));
    if (!s) {
      b->error = "Cannot allocate the AVC/HEVC sample index.";
      return false;
    }
    idx->samples = s;
    b->capacity = n;
  }
  if (sync) {
    if (b->sync_count == b->sync_capacity) {
      size_t n = b->sync_capacity ? b->sync_capacity * 2 : 256;
      uint32_t* s = realloc(b->syncs, n * sizeof(*s));
      if (!s) {
        b->error = "Cannot allocate the AVC/HEVC sync index.";
        return false;
      }
      b->syncs = s;
      b->sync_capacity = n;
    }
    b->syncs[b->sync_count++] = idx->sample_count;
  }
  MS_TRACE(NAL_INDEX_SAMPLE, idx->sample_count, offset, size, pts);
  if (sync) MS_TRACE(NAL_INDEX_SYNC, idx->sample_count, idx->track, idx->container, 0);
  idx->samples[idx->sample_count++] = (sample_entry){offset, pts, size, 0, 0, 0};
  return true;
}

static bool index_live(void* opaque) {
  struct packet_build* b = opaque;
  if (!b->cancelled && b->keep_going && !b->keep_going(b->context)) {
    MS_TRACE(NAL_INDEX_CANCEL, b->idx->sample_count, b->watermark, b->idx->hevc, 0);
    b->cancelled = true;
  }
  return !b->cancelled;
}

static bool index_packet(void* opaque, const struct matroska_codec_packet* p) {
  struct packet_build* b = opaque;
  struct avc_play_index* idx = b->idx;
  if (!index_live(b)) return false;
  int64_t pts;
  if (!block_pts(p, &b->previous_pts, &b->have_pts, &pts) || !p->size || p->size > SAMPLE_LIMIT) {
    b->error = "Invalid or oversized Matroska AVC/HEVC block.";
    return false;
  }
  // A separate handle validates the Cluster directory. Hint at the
  // headers we have reached without making the directory trust a packet.
  if (b->progress && p->offset > b->watermark && p->offset - b->watermark >= SCAN_CHUNK) {
    b->watermark = p->offset;
    b->progress(b->observer, b->watermark);
  }
  if (matroska_frame_may_drop(&idx->content)) {
    bool drop;
    if (!undecodable_block(b, p, &drop)) return false;
    if (drop) return true;
  }
  return append_packet(b, p->offset, pts, (uint32_t)p->size, p->random_access);
}

static const char* finish_packet_index(struct packet_build* b, FILE* source) {
  struct avc_play_index* idx = b->idx;
  if (!idx->sample_count) return "No video packets to index.";
  const char* error = order_samples(idx, b->syncs, b->sync_count, idx->sample_count);
  if (!error) {
    uint64_t count = idx->timing.count;
    const sample_entry* last = &idx->samples[idx->display[count - 1]];
    int64_t duration = b->default_duration && b->default_duration <= INT64_MAX ?
        (int64_t)b->default_duration : 0;
    if (!duration) duration = count > 1 ? last->pts - idx->samples[idx->display[count - 2]].pts : 0;
    if (duration <= 0) duration = 33333333;
    idx->timing.first_pts_ns = idx->samples[idx->display[0]].pts;
    idx->timing.end_pts_ns = last->pts > INT64_MAX - duration ? INT64_MAX : last->pts + duration;
    error = probe_picture(idx, source);
  }
  return error;
}

#include "avc-program.inc"

#ifdef WUFFS_VIEWER_IVF
static enum ivf_codec ivf_nal_codec(FILE* source) {
  enum ivf_codec codec = ivf_probe(source, NULL);
  return codec == IVF_HEVC || codec == IVF_H264 ? codec : IVF_NONE;
}

// One Annex B access unit per record. IVF has neither decoder
// configuration nor sync flags. Only advertise random access at an
// IDR/IRAP carrying its own parameter sets. Non-sync packets still go
// through the ordinary sample and decoder checks during playback.
static bool ivf_nal_sync(bool hevc, const struct ivf_packet* p) {
  h264_sps_info info;
  struct sps_probe probe = {.info = &info, .hevc = hevc, .inband = true, .allow_aud = true};
  return !visit_sample(hevc, false, p->bytes, p->length, 0, probe_nal, &probe) &&
         probe.found && probe.phase == 4;
}

static bool ivf_nal_index_packet(void* opaque, const struct ivf_packet* p) {
  struct packet_build* b = opaque;
  if (!p->length || p->length > SAMPLE_LIMIT) {
    b->error = "Invalid or oversized IVF AVC/HEVC access unit.";
    return false;
  }
  bool sync = ivf_nal_sync(b->idx->hevc, p);
  if (!b->idx->sample_count && !sync) {
    b->error = "IVF requires an initial Annex B AVC/HEVC access point with parameter sets.";
    return false;
  }
  b->default_duration = b->idx->sample_count ? 0 : p->tick_ns;
  return append_packet(b, p->position, p->pts_ns, (uint32_t)p->length, sync);
}

static enum vp9_video_result build_ivf_nal_index(FILE* source, enum ivf_codec codec,
    struct avc_play_index* idx, uint32_t limit, vp9_play_continue live, void* context,
    const char** detail) {
  idx->container = AVC_IVF;
  idx->track = 1;
  idx->hevc = codec == IVF_HEVC;
  struct packet_build b = {.idx = idx, .sample_limit = limit < (1u << 22) ? limit : (1u << 22),
                           .keep_going = live, .context = context};
  enum vp9_video_result result = ivf_read(source, codec, ivf_nal_index_packet, index_live, &b, detail);
  if (result == VP9_VIDEO_COMPLETE) {
    const char* error = b.error ? b.error : finish_packet_index(&b, source);
    if (error) {
      *detail = error;
      result = VP9_VIDEO_ERROR;
    }
  }
  free(b.syncs);
  return result;
}
#endif

#ifdef WUFFS_VIEWER_FLV
#include "../../classic/flv.h"

static const char* flv_config(uint8_t** config, size_t* length, unsigned* width,
                              uint8_t* bytes, size_t size) {
  if (*config) {
    return size == *length && !memcmp(*config, bytes, size) ? NULL :
        "FLV stream changed its AVC configuration.";
  }
  const char* error = visit_config(false, false, bytes, size, width, NULL, NULL);
  if (error) return error;
  *config = malloc(size);
  if (!*config) return "Cannot allocate FLV AVC configuration.";
  memcpy(*config, bytes, size);
  *length = size;
  return NULL;
}

static const char* flv_index_picture(void* context, bool configuration, bool key,
    uint64_t offset, int64_t pts, uint8_t* bytes, size_t size) {
  struct packet_build* b = context;
  struct avc_play_index* idx = b->idx;
  if (configuration)
    return flv_config(&idx->config, &idx->config_size, &idx->length_width, bytes, size);
  if (!idx->config) return "Missing FLV AVC configuration.";
  return append_packet(b, offset, pts, (uint32_t)size, key) ? NULL : b->error;
}

static enum vp9_video_result build_flv_index(FILE* source, struct avc_play_index* idx,
    uint32_t limit, vp9_play_continue live, void* context, const char** detail) {
  idx->container = AVC_FLV;
  idx->track = 1;
  struct packet_build b = {.idx = idx, .sample_limit = limit < (1u << 22) ? limit : (1u << 22)};
  const char* error = classic_flv_video(source, flv_index_picture, &b, live, context);
  if (!error) error = finish_packet_index(&b, source);
  free(b.syncs);
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}
#endif

// Block timestamps are presentation times, as FFmpeg's matroskadec reads
// them: (Cluster Timestamp + signed Block delta) x TimestampScale. Every block
// of the track is one picture, presented in timestamp order. The last one
// lasts DefaultDuration, else the interval before it.
static enum vp9_video_result build_matroska_index(FILE* source, struct avc_play_index* idx,
    uint32_t sample_limit, vp9_play_continue keep_going, void* context, bool* cancelled,
    const char** detail, void (*progress)(void*, uint64_t), void* observer) {
  enum vp9_video_result result = avc_play_matroska_track(source, &idx->track, keep_going,
                                                         context, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  idx->container = AVC_MATROSKA;
  if (fseek(source, 0, SEEK_SET)) {
    *detail = "Cannot read the Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  struct packet_build b = {.idx = idx, .source = source, .keep_going = keep_going,
                             .context = context, .sample_limit = sample_limit,
                             .progress = progress, .observer = observer};
  // A few thousand large samples may span hundreds of MiB. Check for
  // cancellation before each refill as well as before processing packets.
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .only_track = idx->track,
                                          .read_live = keep_going ? index_live : NULL,
                                          .read_context = &b,
                                          .allow_inband_avc = true,
                                          .sparse_blocks = true,
                                          .allow_header_stripping = true,
                                          .allow_zlib = true};
  bool okay = matroska_scan_with_options(source, &options, &b, index_track, index_packet);
  if (b.have_track) matroska_frame_decoder_free(&b.content);
  free(b.stored);
  *cancelled = b.cancelled;
  const char* error = b.error;
  if (!error && !b.cancelled && (!okay || !b.have_track)) {
    error = "Cannot read the Matroska AVC/HEVC blocks.";
  }
  if (!error && !b.cancelled && !idx->sample_count) error = "The Matroska AVC/HEVC track has no blocks.";
  if (!error && !b.cancelled) error = finish_packet_index(&b, source);
  free(b.syncs);
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}

enum vp9_video_result avc_play_build_index(FILE* source, struct avc_play_index** out,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return avc_play_build_bounded_index(source, out, 0x7FFFFFFF, keep_going, context, detail,
                                      NULL, NULL);
}

enum vp9_video_result avc_play_build_bounded_index(FILE* source, struct avc_play_index** out,
    uint32_t matroska_limit, vp9_play_continue keep_going, void* context, const char** detail,
    void (*progress)(void*, uint64_t), void* observer) {
  if (matroska_limit > 0x7FFFFFFF) matroska_limit = 0x7FFFFFFF;
  *out = NULL;
  struct video_file_stamp stamp;
  if (!file_stamp(source, &stamp)) {
    *detail = "AVC/HEVC playback requires a regular file.";
    return VP9_VIDEO_ERROR;
  }
  struct avc_play_index* idx = calloc(1, sizeof(*idx));
  if (!idx) {
    *detail = "Cannot allocate the AVC/HEVC index.";
    return VP9_VIDEO_ERROR;
  }
  idx->references = 1;
  idx->orient[0] = idx->orient[3] = 1;
  idx->stamp = stamp;
  bool cancelled = false;
  const char* error = NULL;
#ifdef WUFFS_VIEWER_IVF
  enum ivf_codec ivf_nal = ivf_nal_codec(source);
#endif
  enum vp9_video_result result = matroska_source(source)
      ? build_matroska_index(source, idx, matroska_limit, keep_going, context, &cancelled, &error,
                             progress, observer)
      : avc_system_source(source)
      ? build_program_index(source, idx, matroska_limit, keep_going, context, &error)
#ifdef WUFFS_VIEWER_FLV
      : classic_flv_source(source)
      ? build_flv_index(source, idx, matroska_limit, keep_going, context, &error)
#endif
#ifdef WUFFS_VIEWER_IVF
      : ivf_nal != IVF_NONE
      ? build_ivf_nal_index(source, ivf_nal, idx, matroska_limit, keep_going, context, &error)
#endif
      : build_mp4_index(source, idx, keep_going, context, &cancelled, &error);
  if (result == VP9_VIDEO_COMPLETE && !cancelled && !same_file(source, &idx->stamp)) {
    error = "The file changed while building the AVC/HEVC index.";
    result = VP9_VIDEO_ERROR;
  }
  MS_TRACE(NAL_INDEX_RESULT, idx->hevc, idx->container, result, cancelled);
  if (result != VP9_VIDEO_COMPLETE || cancelled) {
    avc_play_index_release(idx);
    *detail = error && !cancelled ? error : "AVC/HEVC indexing stopped.";
    return result == VP9_VIDEO_COMPLETE ? VP9_VIDEO_ERROR : result;
  }
  MS_TRACE(NAL_INDEX_READY, idx->track, idx->sample_count, idx->timing.count, idx->keyframe_count);
  MOONSHOT_STAGE(42, idx->sample_count, idx->timing.count, idx->keyframe_count, idx->hevc, idx->container);
  *out = idx;
  return VP9_VIDEO_COMPLETE;
}

static const char* profile_name(unsigned profile, bool hevc) {
  if (hevc) {
    switch (profile) {
      case 1: return "Main";
      case 2: return "Main 10";
      case 3: return "Main Still Picture";
      case 4: return "Range Extensions";
      default: return NULL;
    }
  }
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

bool avc_play_index_is_h264(const struct avc_play_index* idx) {
  return idx && !idx->hevc;
}

bool avc_play_index_describe(const struct avc_play_index* idx, char* text, size_t capacity) {
  if (!idx || !text || !capacity) return false;
  const char* profile = profile_name(idx->sps.profile, idx->hevc);
  char unknown[24];
  if (!profile) {
    snprintf(unknown, sizeof unknown, "profile %u", idx->sps.profile);
    profile = unknown;
  }
  int n = snprintf(text, capacity, "%s %s, %ux%u, %s track %llu", idx->hevc ? "HEVC" : "H.264", profile,
                   idx->sps.width, idx->sps.height,
                   idx->container == AVC_MATROSKA ? "Matroska" :
                   idx->container == AVC_FLV ? "FLV" :
                   idx->container == AVC_IVF ? "IVF" :
                   idx->transport_stride ? "MPEG-TS" : idx->container == AVC_PROGRAM ? "MPEG-PS" : "MP4",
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

// A running decoder reconstructs every reference and non-reference picture.
// An indexed seek can elide unused pictures before its first output. Leave
// short walks alone, require a full batch ahead and cap the repeated prefix
// at a quarter of the remaining walk. A bounded look at display order avoids
// restarting low-delay streams where the savings are unlikely. This is only
// a prediction. The ordinary seek path still validates the restart and all
// dependencies, including CRA leading pictures.
bool avc_play_index_prefers_restart(const struct avc_play_index* idx, uint64_t position,
                                    uint64_t target) {
  if (!idx || !idx->hevc || idx->timing.count != idx->sample_count ||
      (idx->container != AVC_MP4 && idx->container != AVC_MATROSKA) ||
      idx->content.encoding_count || idx->content.compression != MATROSKA_COMPRESSION_NONE ||
      idx->description_count || idx->linear_hevc || target >= idx->timing.count ||
      position >= target || target - position < 64 ||
      InterlockedCompareExchange((volatile LONG*)&idx->by_output, 0, 0)) return false;
  uint32_t restart = idx->restart[target];
  if (idx->restart[position] != restart) return false;
  uint32_t key = idx->samples[restart].display;
  if (key > position || position - key + 1 > (target - position) / 4) return false;
  for (uint64_t i = position + 1; i < position + 32; ++i) {
    if (idx->display[i] > idx->display[i + 1]) {
      MS_TRACE(SEEK_PREROLL_PREFERRED, position, target, key, restart);
      return true;
    }
  }
  return false;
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

// A single indexed operation owns this window. A nested restart check
// can lend its last sample to playback, without caching across files,
// seeks, or changes of generation. Only raw file bytes may be reused.
struct sample_input {
  uint8_t* data;
  size_t capacity, valid;
  uint64_t offset;
  bool lookahead;
};

static const char* read_sample(FILE* source, const struct avc_play_index* idx, uint32_t i,
                               uint32_t end, struct sample_input* input, uint8_t** sample) {
  const sample_entry* s = &idx->samples[i];
  if (!s->size || s->size > SAMPLE_LIMIT) return "AVC/HEVC sample exceeds the packet budget.";
  if (s->offset > idx->stamp.size || s->size > idx->stamp.size - s->offset)
    return "Cannot read an AVC/HEVC sample.";
  if (s->offset >= input->offset && s->size <= input->valid &&
      s->offset - input->offset <= input->valid - s->size) {
    MS_TRACE(NAL_READ_HIT, i, s->offset, s->size, input->valid);
    *sample = input->data + (size_t)(s->offset - input->offset);
    return NULL;
  }
  // Keep the scanner's read granularity on dense runs. Limit both the
  // number of entries examined and intervening bytes read. Never widen
  // across a large gap or a backwards jump, or beyond the indexed file.
  size_t span = s->size, gaps = 0;
  size_t budget = input->lookahead ? 2 * 1024 * 1024 : SCAN_CHUNK;
  size_t gap_budget = input->lookahead ? 64 * 1024 : 4096;
  unsigned entries = input->lookahead ? 64 : 16;
  if (idx->container != AVC_PROGRAM) {
    for (uint32_t j = i + 1; j < end && j - i < entries && span < budget; ++j) {
      const sample_entry* next = &idx->samples[j];
      uint64_t pos = s->offset + span;
      if (next->offset < pos || next->offset - pos > gap_budget - gaps ||
          !next->size || next->offset > idx->stamp.size ||
          next->size > idx->stamp.size - next->offset) break;
      size_t gap = (size_t)(next->offset - pos);
      if (gap > budget - span || next->size > budget - span - gap) break;
      gaps += gap;
      span += gap + next->size;
    }
  }
  if (span > input->capacity) {
    MS_TRACE(NAL_BUFFER, i, input->capacity, span, gaps);
    uint8_t* data = realloc(input->data, span);
    if (!data && span > s->size) {
      span = s->size;
      data = input->capacity >= span ? input->data : realloc(input->data, span);
    }
    if (!data) return "Cannot allocate an AVC/HEVC sample buffer.";
    input->data = data;
    input->capacity = span;
  }
  input->valid = 0;
  MS_TRACE(NAL_READ, i, s->offset, s->size, span);
  if (_fseeki64(source, (int64_t)s->offset, SEEK_SET)) return "Cannot read an AVC/HEVC sample.";
  size_t n = fread(input->data, 1, span, source);
  MS_TRACE(NAL_READ_DONE, i, s->offset, n, span);
  if (n < s->size && span > s->size) {
    // An intervening page could be unreadable. Retry the requested
    // sample alone, as if we had not attempted read-ahead.
    clearerr(source);
    MS_TRACE(NAL_READ_RETRY, i, s->offset, s->size, n);
    if (_fseeki64(source, (int64_t)s->offset, SEEK_SET)) return "Cannot read an AVC/HEVC sample.";
    n = fread(input->data, 1, s->size, source);
    MS_TRACE(NAL_READ_DONE, i, s->offset, n, s->size);
  }
  if (n < s->size) return "Cannot read an AVC/HEVC sample.";
  // The program stream reader compacts PES payloads in place.
  if (idx->container != AVC_PROGRAM) input->offset = s->offset, input->valid = n;
  *sample = input->data;
  return NULL;
}

struct avc_run {
  const struct avc_play_index* idx;
  struct sample_input* check_input;
  h264_host* host;
  hevc_host* hevc;
  bool is_hevc;  // Also true for HEVC restart checks, which need no decoder.
  bool inband_avc;
  bool ivf_stream;
  // Out-of-band HEVC SEI applies at the start of each coded sequence.
  struct hdr_latch config_latch;
  bool configuring;
  vp9_play_display display;
  vp9_play_continue keep_going;
  void* context;
  uint64_t first;
  uint64_t expect;
  // Display indices follow the decoder's output order from base once
  // composition times or Matroska timestamps disagree with it (by_output).
  // Count shown samples before the restart and any leading CRA pictures
  // that playback from that restart cannot produce.
  uint64_t base;
  uint64_t outputs;
  bool from_origin;
  bool by_output;
  bool shown;
  bool reordered_preroll, retry_preroll;
  bool trial_b, retry_b;
  bool single_picture;
  uint32_t last_render_width, last_render_height;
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
  uint64_t selected_track;
  size_t* window_budget;
  const struct viewer_cue* local_cue;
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
  bool end_sequence;  // After HEVC EOS the next IRAP starts a new CVS.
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

enum { CHECK_PENDING, CHECK_SAFE, CHECK_UNSAFE, CHECK_FALLBACK, CHECK_MISSING };
enum { CHECK_STEPS = 4 };

bool avc_play_restart_checks = true;
bool avc_play_recover_zeros = false;

static void check_done(struct avc_run* r, int state) {
  MS_TRACE(NAL_CHECK, r->check_pts, state, r->check_kind, r->is_hevc);
  r->check_state = state;
  r->stopped = true;
}

// After each access unit of a check pass: whether to go on.
static bool check_after_unit(struct avc_run* r) {
  if (!r->checking || r->stopped) return !r->stopped;
  if (r->is_hevc) {
    // A check pass ends at the first VCL NAL. An empty sync sample cannot
    // authorize a later, unrelated start.
    r->check_unsafe = true;
    check_done(r, CHECK_UNSAFE);
    return false;
  }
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
  if (r->check_kind == VIEWER_RESTART_IDR || r->check_kind == VIEWER_RESTART_IRAP ||
      r->check_kind == VIEWER_RESTART_RECOVERY_SEI) {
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
  struct avc_run* r = context;
  hdr_latch_sei(r->configuring ? &r->config_latch : &r->unit, rbsp, size);
}

static void unit_begin(struct avc_run* r) {
  memset(&r->unit, 0, sizeof r->unit);
  r->unit_idr = r->end_sequence;
  r->end_sequence = false;
}

// H.264 Annex D and H.265 Annex D. The HDR messages persist to the
// end of a coded video sequence. unit_idr marks the start of one.
static void unit_end(struct avc_run* r, uint64_t tag) {
  if (!r->restart_unit_seen) {
    r->restart_unit_seen = true;
    if (r->info && r->unit_idr) r->info->proven = true;
  }
  if (r->unit_idr) r->latch = r->config_latch;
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
  if (r->is_hevc) {
    if (r->checking && r->stopped) return NULL;
    unsigned type;
    bool first;
    const char* error = hevc_probe_nal(nal, size, &type, &first);
    if (error) return error;
    MS_TRACE(NAL_HEVC_HEADER, type, first, size, r->checking);
    if (type == 36 || type == 37) r->end_sequence = true;
    if (type <= 31) {
      // H.265 Table 7-1 and 7.4.2.4. An access point must begin with
      // the first slice of a BLA, IDR or CRA picture. The container's
      // sync bit alone does not establish this.
      if (r->configuring) return "HEVC configuration contains a coded slice.";
      bool irap = first && type >= 16 && type <= 21;
      if (r->checking) {
        r->check_kind = VIEWER_RESTART_IRAP;
        r->check_unsafe = !irap;
        check_done(r, irap ? CHECK_SAFE : CHECK_UNSAFE);
        return NULL;
      }
      // A random access CRA starts a new CVS. A continuous CRA does
      // not, so retain the current HDR latch across that boundary.
      if (irap && (type != 21 || !r->restart_unit_seen)) r->unit_idr = true;
    }
    return r->checking ? NULL : hevc_host_nal(r->hevc, nal, size);
  }
  MS_TRACE(NAL_AVC_HEADER, size ? nal[0] & 31 : 0, size ? (nal[0] >> 5) & 3 : 0, size, r->checking);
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

static uint32_t color_space(unsigned matrix, unsigned height, unsigned depth, unsigned primaries) {
  switch (matrix) {
    case 1: return 2;          // BT.709
    case 5: case 6: return 1;  // BT.601
    case 7: return 4;          // SMPTE 240M
    case 9: return 5;          // BT.2020 non-constant luminance
    case 4: return 8;          // FCC
    case 8: return 9;          // YCgCo
    case 12:
      if ((primaries == 1 || primaries == 9) && (depth == 8 || depth == 10 || depth == 12)) return 10;
      break;
  }
  return height >= 720 ? 2 : 1;
}

static uint32_t display_width(unsigned w, unsigned sar_w, unsigned sar_h) {
  if (sar_w && sar_h && sar_w != sar_h) {
    uint64_t scaled = ((uint64_t)w * sar_w + sar_h / 2) / sar_h;
    if (scaled >= 1 && scaled <= 4 * VP9_PLAY_DIMENSION_LIMIT) return (uint32_t)scaled;
  }
  return w;
}

static bool emit(struct avc_run* r, const h264_picture* p, bool shared_storage) {
  const struct avc_play_index* idx = r->idx;
  MS_TRACE(NAL_OUTPUT, p->tag, p->pts, r->checking, p->plane[0] != NULL);
  if (r->checking) {
    if (p->tainted && p->pts > r->check_tainted) r->check_tainted = p->pts;
    if (p->tainted && p->pts >= r->check_pts) check_done(r, CHECK_UNSAFE);
    return !r->stopped;
  }
  uint64_t d;
  int64_t pts;
  if (idx) {
    if (p->tag >= idx->sample_count) {
      r->error = "Invalid AVC/HEVC output picture.";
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
    // At the origin, the first visible decoder output is display 0,
    // even during seek preroll. If its composition rank is nonzero
    // we must make the same switch to output order as linear playback.
    // A later random-access cut may lack earlier leading pictures.
    bool in_step = r->started ? d == next : r->from_origin ? d == 0 : d <= r->first;
    if (!r->by_output && !r->skipped_any && !in_step &&
        (r->shown ? r->expect == r->base + r->outputs : r->base + r->outputs <= r->first)) {
      MS_TRACE(NAL_REORDER, r->first, d, next, r->outputs);
      InterlockedExchange((volatile LONG*)&idx->by_output, 1);
      r->by_output = true;
      r->started = true;
      r->expect = r->base + r->outputs;
    }
    if (r->by_output) d = r->expect;
    if (d >= idx->timing.count) {
      r->error = "AVC/HEVC output exceeds the indexed display count.";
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
      if (r->local_cue && p->pts != r->from_pts) {
        r->error = "Local AVC/HEVC restart missed its target picture.";
        return false;
      }
      r->seeking = false;
    }
    // A run without an index numbers pictures as they leave the decoder. That
    // agrees with the index only in its order: by time, then decode order.
    if (r->started && (p->pts < r->last_pts || (p->pts == r->last_pts && p->tag < r->last_tag))) {
      r->error = r->ivf_stream ? "AVC/HEVC output order disagrees with the IVF timestamps." :
                                "AVC/HEVC output order disagrees with the Matroska timestamps.";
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
      r->error = "AVC/HEVC restart does not reach the requested picture.";
      return false;
    }
  }
  if (p->interlaced) r->fields = true;
  if (r->skipped_count && !pass_skipped(r, d)) return false;
  if (d != r->expect) {
    r->error = idx && idx->container == AVC_MATROSKA
        ? "AVC/HEVC output order disagrees with the Matroska timestamps."
        : idx && idx->container == AVC_IVF
        ? "AVC/HEVC output order disagrees with the IVF timestamps."
        : "AVC/HEVC output order disagrees with the MP4 composition times.";
    return false;
  }
  r->expect = d + 1;
  if (d < r->first) return true;
  // The host can omit disposable pictures even if they have to wait for
  // reordering. Before the first callback, prove that all of them have
  // already gone by. If the container and actual display order disagree,
  // replay once with only immediately proven omissions (avc_play_from).
  if (r->reordered_preroll && !r->shown &&
      (!p->plane[0] || (r->is_hevc ? hevc_host_preroll_pending(r->hevc)
                                   : h264_host_preroll_pending(r->host)))) {
    MS_TRACE(NAL_RETRY_PREROLL, r->first, d, r->outputs, r->by_output);
    MOONSHOT_STAGE(41, r->first, d, r->outputs, 0, 0);
    r->retry_preroll = r->stopped = true;
    return false;
  }
  if (!p->plane[0]) {
    r->error = "AVC/HEVC preroll reached the presentation interval.";
    return false;
  }
  if (!r->shown) MOONSHOT_STAGE(33, r->first, d, p->tag, r->by_output, r->outputs);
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
    r->error = "Unsupported AVC/HEVC picture size.";
    return false;
  }
  if (p->bit_depth < 8 || p->bit_depth > 14 || p->chroma_format > 3) {
    r->error = "Unsupported AVC/HEVC picture format.";
    return false;
  }
  size_t bytes = ((size_t)w * h + 2 * (size_t)cw * ch) * cell;
  // Samples above 8 bits are two-byte little-endian, and strides count bytes.
  // An MP4 track header may turn or mirror the picture. Turned 4:2:2 would
  // need its chroma resampled, so it is shown as coded.
  static const int8_t upright[4] = {1, 0, 0, 1};
  const int8_t* orient = idx ? idx->orient : upright;
  bool turned = orient[1] != 0;
  if (turned && layout == 1) orient = upright, turned = false;
  size_t row = (size_t)w * cell, chroma_row = (size_t)cw * cell;
  // Both hosts lease a single allocation through the synchronous callback.
  // Borrow it only for a tight visible subimage. HEVC depth promotion can
  // place planes in separate allocations. The queue still owns its copy.
  bool identity = orient[0] == 1 && orient[3] == 1;
  bool borrow = shared_storage && identity && p->stride[0] == row &&
      p->stride[1] == chroma_row && p->stride[2] == chroma_row &&
      p->plane[1] == p->plane[0] + row * h &&
      p->plane[2] == p->plane[1] + chroma_row * ch;
  if (!borrow && bytes > r->packed_capacity) {
    uint8_t* packed = realloc(r->packed, bytes);
    if (!packed) {
      r->error = "Cannot allocate an AVC/HEVC output picture.";
      return false;
    }
    r->packed = packed;
    r->packed_capacity = bytes;
  }
  uint8_t* o = r->packed;
  if (!borrow && identity) {
    for (unsigned y = 0; y < h; ++y, o += row) {
      memcpy(o, p->plane[0] + (size_t)y * p->stride[0], row);
    }
    for (int c = 1; c < 3; ++c) {
      for (unsigned y = 0; y < ch; ++y, o += chroma_row) {
        memcpy(o, p->plane[c] + (size_t)y * p->stride[c], chroma_row);
      }
    }
  } else if (!borrow) {
    video_orient_plane(o, p->plane[0], p->stride[0], w, h, cell, orient, false);
    o += (size_t)w * h * cell;
    for (int c = 1; c < 3; ++c, o += (size_t)cw * ch * cell) {
      video_orient_plane(o, p->plane[c], p->stride[c], cw, ch, cell, orient, false);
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
  uint32_t render_width = display_width(w, sar_w, sar_h);
  r->last_render_width = render_width;
  r->last_render_height = h;
  const struct vp9_play_frame frame = {
    .i420 = borrow ? p->plane[0] : r->packed, .width = w, .height = h, .stride = w, .storage_height = h,
    .render_width = render_width, .render_height = h,
    .color_space = gbr ? 7 : color_space(matrix, turned ? w : h, p->bit_depth, primaries),
    .color_range = gbr || (p->range_present ? p->full_range : r->colour.range == 2),
    .timestamp_ns = pts, .index = d + r->number_base, .depth = p->bit_depth, .layout = layout,
    .bytes = bytes, .codec = r->is_hevc ? VP9_PLAY_CODEC_HEVC : VP9_PLAY_CODEC_H264,
    .transfer = transfer, .primaries = primaries, .matrix = matrix, .hdr = hdr,
    .container_colour = !gbr && (color_space(matrix, turned ? w : h, p->bit_depth, primaries) !=
                                     color_space(p->matrix, turned ? w : h, p->bit_depth, primaries) ||
                                 (!p->range_present && r->colour.range == 2 && !p->full_range)),
  };
  if (r->local_cue && !d) {
    // Keep the entire speculative pass bounded. Only normal playback
    // beyond the first confirmed picture can read to the end of the file.
    if (!alive(r)) return false;
    *r->window_budget = SIZE_MAX;
  }
  MS_TRACE(NAL_DISPLAY, frame.index, pts, p->tag, borrow);
  if (r->display(r->context, &frame)) return true;
  r->stopped = true;
  return false;
}

static bool emit_hevc(struct avc_run* r, const hevc_picture* p) {
  // The host and the AVC presenter use byte strides. Borrow all three
  // planes until the display callback returns. The renderer uses one
  // precision for all components, so promote without losing any bits
  // when the SPS signals unequal luma and chroma depths.
  h264_picture common = {
    .width = p->width, .height = p->height, .pts = p->pts, .tag = p->tag,
    .sar_width = p->sar_width, .sar_height = p->sar_height, .full_range = p->full_range,
    .range_present = p->range_present, .matrix = p->matrix, .primaries = p->primaries,
    .transfer = p->transfer, .chroma_format = p->chroma_format, .tainted = p->tainted,
    .bit_depth = p->bit_depth > p->chroma_bit_depth ? p->bit_depth : p->chroma_bit_depth,
  };
  if (!p->plane[0]) return emit(r, &common, false);
  if (!vp9_play_valid_dimensions(p->width, p->height) || common.bit_depth > 14 ||
      p->bit_depth < 8 || p->chroma_bit_depth < 8 || p->chroma_format > 3) {
    r->error = "Unsupported HEVC picture format.";
    return false;
  }
  uint16_t* promoted[3] = {NULL};
  bool valid = true;
  for (unsigned c = 0; c < 3; ++c) {
    unsigned depth = c ? p->chroma_bit_depth : p->bit_depth;
    size_t w = c && p->chroma_format != 3 ? (p->width + 1) / 2 : p->width;
    size_t h = c && p->chroma_format < 2 ? (p->height + 1) / 2 : p->height;
    if (!p->plane[c] || p->stride[c] < w * (depth > 8 ? 2 : 1) || p->stride[c] > SIZE_MAX / h) {
      r->error = "Invalid HEVC display plane.";
      valid = false;
      break;
    }
    if (depth == common.bit_depth) {
      common.plane[c] = p->plane[c];
      common.stride[c] = p->stride[c];
      continue;
    }
    promoted[c] = malloc(w * h * sizeof(uint16_t));
    if (!promoted[c]) {
      r->error = "Cannot allocate HEVC display plane.";
      valid = false;
      break;
    }
    for (size_t y = 0; y < h; ++y) {
      const uint8_t* src = p->plane[c] + y * p->stride[c];
      for (size_t x = 0; x < w; ++x) {
        unsigned value = depth == 8 ? src[x] : (unsigned)src[x * 2] | ((unsigned)src[x * 2 + 1] << 8);
        promoted[c][y * w + x] = (uint16_t)(value << (common.bit_depth - depth));
      }
    }
    common.plane[c] = (uint8_t*)promoted[c];
    common.stride[c] = w * 2;
  }
  bool more = valid && emit(r, &common, p->bit_depth == p->chroma_bit_depth);
  for (unsigned c = 0; c < 3; ++c) free(promoted[c]);
  return more;
}

static bool take_outputs(struct avc_run* r) {
  if (r->is_hevc) {
    if (r->checking) return true;
    hevc_picture p;
    while (hevc_host_output(r->hevc, &p)) {
      bool more = emit_hevc(r, &p);
      hevc_host_release(r->hevc, &p);
      if (!more) return false;
    }
    return true;
  }
  h264_picture p;
  while (h264_host_output(r->host, &p)) {
    bool more = emit(r, &p, true);
    h264_host_release(r->host, &p);
    if (!more) return false;
  }
  return true;
}

static const char* finish_decoder(struct avc_run* r) {
  MS_TRACE(NAL_FINISH, r->is_hevc, r->checking, r->outputs, r->stopped);
  const char* error;
  if (r->is_hevc && r->checking) {
    check_done(r, CHECK_UNSAFE);
    return NULL;
  }
  if (r->hevc) {
    // At EOF the worker pool can still own several pictures. Deliver
    // them as each becomes ready, then join and surface any late error.
    error = hevc_host_finish_input(r->hevc);
    if (error || !take_outputs(r)) return error;
    error = hevc_host_drain(r->hevc);
  } else {
    error = h264_host_drain(r->host);
  }
  MS_TRACE(NAL_DRAINED, r->is_hevc, error != NULL, r->outputs, r->stopped);
  if (!error) take_outputs(r);
  return error;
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

static bool open_decoder(struct avc_run* r, unsigned threads, bool hevc) {
  MS_TRACE(NAL_CREATE, hevc, threads, r->checking, r->single_picture);
  r->is_hevc = hevc;
  if (hevc) {
    // Random access can be proven from the first VCL header. In
    // particular, avoid allocating a second host and a pool per check.
    if (r->checking) return true;
    r->hevc = hevc_host_create(threads ? threads : 1, 0);
    if (!r->hevc) return false;
    hevc_host_set_sei_hook(r->hevc, sei_hook, r);
  } else {
    r->host = create_host(threads);
    if (!r->host) return false;
    h264_host_set_strict(r->host, r->checking);
    h264_host_set_sei_hook(r->host, sei_hook, r);
  }
  return true;
}

static void close_decoder(struct avc_run* r) {
  MS_TRACE(NAL_CLOSE, r->first, r->outputs, r->checking, r->stopped);
  MOONSHOT_STAGE(34, r->first, r->outputs, r->checking, r->retry_preroll, r->stopped);
  if (r->hevc) hevc_host_free(r->hevc);
  if (r->host) h264_host_free(r->host);
  r->hevc = NULL;
  r->host = NULL;
  MS_TRACE(NAL_CLOSED, r->first, r->outputs, r->check_state, r->check_kind);
  MOONSHOT_STAGE(35, r->first, r->outputs, r->checking, r->check_state, r->check_kind);
}

static const char* configure(struct avc_run* r, bool matroska, uint8_t* data, size_t size) {
  MS_TRACE(NAL_CONFIG, r->is_hevc, matroska, size, r->checking);
  r->inband_avc = !r->is_hevc && !size;
  r->configuring = r->is_hevc;
  if (r->configuring) memset(&r->config_latch, 0, sizeof r->config_latch);
  const char* error = visit_config(r->is_hevc, matroska, data, size, NULL, feed_nal, r);
  r->configuring = false;
  return error;
}

// An incomplete write may have stopped mid-slice. H.265 7.4.2.1
// forbids 00 00 00 within a NAL, and a NAL cannot end in 00. Treat
// that suffix as part of a hole only if the entire next indexed sample
// is independently verified absent. Never extend this to a search.
static bool missing_edge(FILE* source, const sample_entry* next, struct avc_run* r,
                         uint8_t* data, size_t size) {
  if (size < 3 || !mp4_zero_sample(data + size - 3, 3) ||
      !next->size || next->size > SAMPLE_LIMIT ||
      _fseeki64(source, (int64_t)next->offset, SEEK_SET)) return false;
  uint8_t block[4096];
  for (size_t left = next->size; left;) {
    size_t n = left < sizeof block ? left : sizeof block;
    if (!alive(r) || fread(block, 1, n, source) != n || !mp4_zero_sample(block, n)) return false;
    left -= n;
  }
  return true;
}

// An all-zero MP4 sample cannot hold a length-prefixed HEVC access
// unit. H.265 7.1 leaves recovery from non-conforming input unspecified.
// The GUI keeps an explicit hole in the presentation timeline. A marker
// is not a decoded picture and the tiny surface is never a reference.
static bool missing_video(struct avc_run* r, const sample_entry* s, uint8_t reason) {
  const struct avc_play_index* idx = r->idx;
  if (!r->started && r->base == s->display && r->first >= s->display) {
    r->started = true;
    r->expect = r->base;
  }
  if (!r->started || r->by_output || r->expect != s->display) {
    r->error = "Cannot establish timing across missing HEVC samples.";
    return false;
  }
  ++r->expect;
  ++r->outputs;
  if (s->display < r->first) return true;
  static const uint8_t black[] = {16, 16, 16, 16, 128, 128};
  // A seek straight into a hole has no recent frame. Preserve the
  // track orientation and sample aspect from the indexed SPS instead.
  if (!r->last_render_width) {
    const h264_sps_info* sps = &idx->sps;
    bool turned = idx->orient[1] && sps->chroma_format != 2;
    r->last_render_width = turned ? display_width(sps->height, sps->sar_height, sps->sar_width)
                                  : display_width(sps->width, sps->sar_width, sps->sar_height);
    r->last_render_height = turned ? sps->width : sps->height;
  }
  const struct vp9_play_frame marker = {
    .missing = true, .missing_reason = reason,
    .timestamp_ns = s->pts, .index = s->display + r->number_base,
    .i420 = black, .width = 2, .height = 2, .stride = 2, .storage_height = 2,
    .bytes = sizeof black, .depth = 8, .codec = VP9_PLAY_CODEC_HEVC,
    .render_width = r->last_render_width, .render_height = r->last_render_height,
  };
  r->shown = true;
  if (r->display(r->context, &marker)) return true;
  r->stopped = true;
  return false;
}

// After a hole, only restart on a verified IDR (H.265 3.67, Table
// 7-1 and 8.3.2). Require VPS, SPS and PPS before the first slice.
// A fresh decoder still has to resolve and validate their actual IDs.
struct hevc_restart {
  unsigned sets, idr;
};

static const char* inspect_restart(void* context, uint8_t* nal, size_t size) {
  struct hevc_restart* probe = context;
  unsigned type;
  bool first;
  const char* error = hevc_probe_nal(nal, size, &type, &first);
  if (error) return error;
  if (type >= 32 && type <= 34) probe->sets |= 1u << (type - 32);
  if (type <= 31) {
    if (probe->sets != 7 || (!probe->idr ? (!first || (type != 19 && type != 20))
                                         : (first || type != probe->idr))) {
      return "No independent HEVC IDR after missing data.";
    }
    probe->idr = type;
  }
  return NULL;
}

static const char* resume_hevc(struct avc_run* r, unsigned threads, uint8_t* data, size_t size) {
  const struct avc_play_index* idx = r->idx;
  struct hevc_restart probe = {0};
  const char* error = visit_config(true, false, idx->config, idx->config_size,
                                    NULL, inspect_restart, &probe);
  if (!error) error = visit_sample(true, false, data, size, idx->length_width, inspect_restart, &probe);
  if (error) return error;
  if (!probe.idr) return "Missing HEVC IDR after sample loss.";
  if (!open_decoder(r, threads, true)) return "Cannot restart the HEVC decoder.";
  r->restart_unit_seen = false;
  r->end_sequence = false;
  memset(&r->snapshots, 0, sizeof r->snapshots);
  memset(&r->latch, 0, sizeof r->latch);
  return configure(r, false, idx->config, idx->config_size);
}

static const char* feed_sample(struct avc_run* r, int64_t pts, uint64_t tag,
                               uint8_t* data, size_t size, unsigned width) {
  const char* error = NULL;
  // Tell the host about units which the presenter will discard. For
  // indexed playback require both the container display number and the
  // decoder's output order to precede the target, since they can disagree.
  // Skip slice entropy only on discarded, unused pictures. This includes
  // HEVC reference B pictures proven dead by the active lists and DPB.
  // Parameter sets, slice headers, reference marking and SEI still apply.
  uint64_t preroll = 0;
  if (!r->checking && !r->shown) {
    if (r->idx && tag < r->idx->sample_count && r->idx->samples[tag].display < r->first &&
        r->base + r->outputs < r->first) {
      preroll = r->reordered_preroll ? UINT64_MAX : r->first - (r->base + r->outputs);
    } else if (r->seeking && pts < r->from_pts) {
      preroll = UINT64_MAX;
    }
  }
  MS_TRACE(NAL_FEED, tag, pts, size, preroll);
  if (!r->shown) MOONSHOT_STAGE(32, r->first, tag, pts, preroll, r->checking);
  unit_begin(r);
  if (r->is_hevc) {
    if (!r->checking) error = hevc_host_begin_unit(r->hevc, pts, tag);
    if (!error && r->single_picture) hevc_host_single_picture(r->hevc);
    if (!error && preroll) hevc_host_preroll(r->hevc, preroll);
    if (!error) error = visit_sample(true, r->idx ? r->idx->container == AVC_MATROSKA : !r->ivf_stream,
                                     data, size, width, feed_nal, r);
    if (!error && !r->checking) {
      unit_end(r, tag);
      error = hevc_host_end_unit(r->hevc);
      // Leading RASLs associated with a CRA at a random-access start
      // are suppressed by the decoder. Count them only for the streamed
      // path's one-picture-per-block accounting, never as displayed.
      if (!error && !r->idx && hevc_host_unit_hidden(r->hevc)) ++r->dropped;
    }
  } else {
    if (r->inband_avc && !r->restart_unit_seen) {
      h264_sps_info info;
      struct sps_probe probe = {.info = &info, .inband = true};
      error = avc_annex_b(data, size, probe_nal, &probe);
      if (error || probe.phase != 4) return "Missing in-band AVC SPS, PPS or IDR.";
    }
    error = h264_host_begin_unit(r->host, pts, tag);
    if (!error && preroll) h264_host_preroll(r->host, preroll);
    // On long indexed AVC walks, try omitting B pictures used only by
    // discarded pictures. Keep a normal tail near the target. List checks
    // before dispatch and the DPB gate before emit are the proof.
    if (!error && preroll == UINT64_MAX && r->trial_b && !r->by_output &&
        tag < r->idx->sample_count && r->idx->samples[tag].display < r->first &&
        r->first - r->idx->samples[tag].display > 16)
      h264_host_preroll_b(r->host);
    if (!error) error = visit_sample(false, false, data, size, width, feed_nal, r);
    if (!error) unit_end(r, tag);
    if (!error) error = h264_host_end_unit(r->host);
  }
  MS_TRACE(NAL_FED, tag, error != NULL, r->checking, r->stopped);
  return error;
}

// Look ahead only in the same immutable bytes the caller will feed. No
// additional reads, scan beyond the indexed target, or speculative decode.
static bool plan_hevc_batch(struct avc_run* r, const struct sample_input* input,
                            uint32_t first, uint32_t* end, unsigned width) {
  const uint8_t* samples[64];
  uint32_t sizes[64];
  unsigned count = 0;
  for (; first + count < *end && count < 64; ++count) {
    const sample_entry* s = &r->idx->samples[first + count];
    if (!s->size || s->size > input->valid || s->offset < input->offset ||
        s->offset - input->offset > input->valid - s->size) break;
    samples[count] = input->data + (size_t)(s->offset - input->offset);
    sizes[count] = s->size;
  }
  *end = first + count;
  return count >= 12 && hevc_host_plan_preroll(r->hevc, first, samples, sizes, count,
                                              width, r->idx->container == AVC_MATROSKA);
}

static enum vp9_video_result run(FILE* source, unsigned threads, struct avc_run* r,
                                 const char** detail);

// The sync sample before sample restart in decoding order, or 0.
static uint32_t previous_sync(const struct avc_play_index* idx, uint32_t restart) {
  size_t lo = 0, hi = idx->keyframe_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (idx->sync_samples[mid] < restart) lo = mid + 1;
    else hi = mid;
  }
  return lo ? idx->sync_samples[lo - 1] : 0;
}

// A following random access point can signal no_output_of_prior_pics
// while the picture still waits in the DPB. Exclude edited-out units
// and any other sync within the maximum 16-picture reorder window.
static bool isolated_restart(const struct avc_play_index* idx, uint32_t restart) {
  if (idx->sample_count != idx->timing.count) return false;
  uint32_t end = idx->sample_count - restart > 17 ? restart + 17 : idx->sample_count;
  return previous_sync(idx, end) <= restart;
}

static uint32_t shown_before(const struct avc_play_index* idx, uint32_t restart) {
  if (!idx->rank) return restart;
  uint32_t base = idx->rank[restart / RANK_STRIDE];
  for (uint32_t i = restart - restart % RANK_STRIDE; i < restart; ++i)
    base += idx->samples[i].display != NO_DISPLAY;
  return base;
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
    uint32_t end, struct sample_input* input, unsigned* flags) {
  const sample_entry* s = &idx->samples[i];
  struct marking_visit v = {.scan = m->scan};
  const struct avc_description* active = sample_description(idx, s->description);
  unsigned width = active ? active->length_width : idx->length_width;
  const char* error = NULL;
  if (!m->configured || s->description != m->description) {
    m->configured = true;
    m->description = s->description;
    error = active ? avc_visit_config(active->config, active->config_size, NULL, marking_nal, &v)
                   : visit_config(false, idx->container != AVC_MP4, idx->config, idx->config_size,
                                  NULL, marking_nal, &v);
    if (error) return error;
  }
  const uint8_t* frame;
  size_t total;
  uint8_t* sample;
  InterlockedIncrement((volatile LONG*)&avc_play_marking_reads);
  error = read_sample(source, idx, i, end, input, &sample);
  if (error) return error;
  error = sample_payload(idx, content, sample, s->size, &frame, &total);
  if (error) return error;
  v.flags = 0;
  error = visit_sample(false, false, (uint8_t*)frame, total, width, marking_nal, &v);
  *flags = v.flags;
  return error;
}

static __declspec(thread) bool marking_locked;

bool avc_play_marking_locked(void) {
  return marking_locked;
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
                             uint32_t* idr, struct avc_run* run) {
  struct marking_state* m = (struct marking_state*)&idx->marking;  // Mutable, locked.
  MOONSHOT_STAGE(37, run ? run->first : 0, restart, 0, 0, 0);
  MS_TRACE(AVC_MARK_WAIT, restart, run != NULL, 0, 0);
  AcquireSRWLockExclusive(&m->lock);
  bool outer = marking_locked;
  marking_locked = true;
  MS_TRACE(AVC_MARK_LOCKED, restart, m->active, m->lo, m->hi);
  struct matroska_frame_decoder content;
  matroska_frame_decoder_init(&content, &idx->content, SAMPLE_LIMIT);
  struct sample_input input = {0};
  const char* error = NULL;
  if (!m->scan && !(m->scan = h264_marking_scan_create())) error = "Cannot allocate the AVC/HEVC scan.";
  // The latest IDR before the restart: known within the scanned range,
  // else read from the sync samples' slices.
  uint32_t found = 0;
  for (uint32_t i = restart; !error && i;) {
    if (run && !alive(run)) break;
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
    error = marking_flags(m, source, idx, &content, s, s + 1, &input, &flags);
    if (!error && (flags & H264_MARK_IDR)) {
      found = s;
      break;
    }
    i = s;
  }
  *idr = found;
  if (!error && !(run && run->stopped) && !(m->active && m->lo <= found && found <= m->hi)) {
    m->active = true;
    m->lo = m->hi = found;
    m->idrs.count = m->resets.count = m->marks.count = 0;
  }
  while (!error && m->hi < restart) {
    if (run && !alive(run)) break;
    unsigned flags = 0;
    error = marking_flags(m, source, idx, &content, m->hi, restart, &input, &flags);
    if (error) break;
    bool okay = (!(flags & H264_MARK_IDR) || list_push(&m->idrs, m->hi)) &&
                (!(flags & (H264_MARK_IDR | H264_MARK_RESET)) || list_push(&m->resets, m->hi)) &&
                (!(flags & H264_MARK_LONG_TERM) || list_push(&m->marks, m->hi));
    if (!okay) error = "Cannot allocate the AVC/HEVC scan.";
    else ++m->hi;
  }
  bool held = true;  // Unknown counts as held.
  if (error) {
    m->active = false;
  } else if (!(run && run->stopped)) {
    uint32_t reset = list_last_below(&m->resets, restart);
    uint32_t mark = list_last_below(&m->marks, restart);
    held = mark != UINT32_MAX && mark >= found && (reset == UINT32_MAX || mark >= reset);
  }
  free(input.data);
  matroska_frame_decoder_free(&content);
  marking_locked = outer;
  ReleaseSRWLockExclusive(&m->lock);
  MS_TRACE(AVC_MARK_DONE, restart, found, held, error != NULL);
  MOONSHOT_STAGE(38, run ? run->first : 0, restart, found, held, error != NULL);
  return held;
}

bool avc_play_index_long_term_held(const struct avc_play_index* idx, FILE* source,
                                   int64_t time_ns, bool* held, vp9_play_continue live, void* context) {
  uint64_t d;
  if (!idx || !avc_play_index_frame_at_time(idx, time_ns, &d)) return false;
  uint32_t restart = idx->restart[d], idr;
  struct avc_run scan = {.keep_going = live, .context = context};
  if (!alive(&scan)) return false;
  *held = !idx->hevc && restart && long_term_before(source, idx, restart, &idr, &scan);
  return !scan.stopped;
}

static uint32_t checked_restart(FILE* source, unsigned threads, struct avc_run* r, uint32_t restart,
                                struct sample_input* input) {
  const struct avc_play_index* idx = r->idx;
  struct verdict_cache* cache = (struct verdict_cache*)&idx->verdicts;  // Mutable, locked.
  int64_t shown = idx->samples[idx->display[r->first]].pts;
  for (unsigned step = 0; restart; ++step) {
    if (step == CHECK_STEPS) return 0;
    unsigned kind;
    uint64_t fallback = 0;
    int known = verdict_lookup(cache, restart, shown, &kind, &fallback);
    MS_TRACE(NAL_RESTART_CHECK, r->first, restart, known, step);
    MOONSHOT_STAGE(36, r->first, restart, known, step, fallback);
    if (known == CHECK_FALLBACK) return (uint32_t)fallback;
    if (known == CHECK_SAFE) return restart;
    if (known == CHECK_UNSAFE) {
      restart = previous_sync(idx, restart);
      continue;
    }
    struct avc_run c = {.idx = idx, .check_input = input, .display = r->display, .keep_going = r->keep_going,
                        .context = r->context, .first = r->first, .checking = true,
                        .check_restart = restart, .check_pts = shown, .check_tainted = INT64_MIN};
    const char* ignored;
    InterlockedIncrement((volatile LONG*)&avc_play_check_passes);
    if (run(source, threads, &c, &ignored) != VP9_VIDEO_COMPLETE) return restart;  // Canceled.
    // A missing sync sample starts a gap, never a cached IRAP verdict.
    if (c.check_state == CHECK_MISSING) return restart;
    uint32_t idr = 0;
    if (!idx->hevc && c.check_state == CHECK_SAFE && c.check_kind == VIEWER_RESTART_STRICT &&
        long_term_before(source, idx, restart, &idr, r)) {
      if (r->stopped) return restart;  // A cancelled scan cannot establish a verdict.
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
    *detail = "Invalid AVC/HEVC playback request.";
    return VP9_VIDEO_ERROR;
  }
  if (!same_file(source, &idx->stamp)) {
    *detail = "The file changed since the AVC/HEVC index was built.";
    return VP9_VIDEO_ERROR;
  }
  if (r->first >= idx->timing.count) {
    if (!idx->timing.count && !r->first) return VP9_VIDEO_COMPLETE;
    *detail = "Invalid AVC/HEVC playback range.";
    return VP9_VIDEO_ERROR;
  }
  MS_TRACE(NAL_BEGIN, r->first, r->checking ? r->check_restart : idx->restart[r->first],
           idx->timing.count, threads);
  MOONSHOT_STAGE(30, idx->timing.count, r->first, r->checking ? r->check_restart : idx->restart[r->first],
                 threads, r->checking);
  if (!open_decoder(r, threads, idx->hevc)) {
    *detail = "Cannot allocate the video decoder.";
    return VP9_VIDEO_ERROR;
  }
  r->colour = idx->colour;
  r->container_hdr = idx->container_hdr;
  struct sample_input own = {0};
  struct sample_input* input = r->check_input ? r->check_input : &own;
  struct matroska_frame_decoder content;
  matroska_frame_decoder_init(&content, &idx->content, SAMPLE_LIMIT);
  uint32_t restart = r->checking ? r->check_restart : idx->restart[r->first];
  if (restart && !r->checking && avc_play_restart_checks)
    restart = checked_restart(source, threads, r, restart, input);
  if (restart && !r->checking && InterlockedCompareExchange((volatile LONG*)&idx->by_output, 0, 0)) {
    // The sync sample before the restart: the latest whose display index
    // in the restart table is lower.
    uint64_t lo = 0, hi = r->first;
    while (lo < hi) {
      uint64_t mid = lo + (hi - lo) / 2;
      if (idx->restart[mid] < restart) lo = mid + 1;
      else hi = mid;
    }
    restart = lo ? idx->restart[lo - 1] : 0;
    // The check above established only the original restart. The
    // preceding sync label can itself require an earlier fallback.
    if (restart && avc_play_restart_checks) restart = checked_restart(source, threads, r, restart, input);
    r->by_output = true;
  }
  // A restart check never numbers output. All Matroska blocks and all
  // samples of an untrimmed movie have a display number. Counting those
  // before a distant restart need not walk the entire index on every seek.
  if (!r->checking) r->base = shown_before(idx, restart);
  r->from_origin = !restart;
  // An exact HEVC restart may have leading pictures numbered before it.
  // Account for those below and verify the first output with the DPB.
  bool recover = avc_play_recover_zeros && idx->linear_hevc && !r->by_output;
  bool preview_tail = false;
  bool planned = false;
  uint32_t batch_end = 0;
  r->single_picture = r->single_picture && !r->by_output &&
                      (r->base == r->first || (r->hevc && restart && !recover &&
                       r->base < r->first && r->first - r->base < 16)) &&
                      idx->samples[restart].display == r->first && isolated_restart(idx, restart) &&
                      !InterlockedCompareExchange((volatile LONG*)&idx->by_output, 0, 0);
  MS_TRACE(NAL_RESTART, r->first, restart, r->base, r->by_output);
  MS_TRACE(NAL_MODE, r->checking, r->single_picture, r->reordered_preroll, r->is_hevc);
  MOONSHOT_STAGE(31, r->base, r->first, restart, r->by_output, r->checking);
  if (r->by_output) {
    r->reordered_preroll = false;
    r->started = true;
    r->expect = r->base;
  }
  if (recover) r->reordered_preroll = false;
  // Bound the *whole* walk, not just its prefix. A reference marked
  // early can stay live until the last picture and force a late retry.
  r->trial_b = !idx->hevc && idx->container == AVC_MP4 && !avc_play_skip_nonref &&
               idx->sample_count == idx->timing.count && r->reordered_preroll &&
               r->first > r->base && r->first - r->base >= 64 && r->first - r->base <= 256 &&
               !InterlockedCompareExchange((volatile LONG*)&idx->keep_reference_b, 0, 0);
  bool gap = false;
  // The configuration of the restart sample's description.
  const struct avc_description* active = sample_description(idx, idx->samples[restart].description);
  uint32_t description = idx->samples[restart].description;
  unsigned width = active ? active->length_width : idx->length_width;
  const char* error = active ? configure(r, false, active->config, active->config_size)
                             : configure(r, matroska_config(idx), idx->config, idx->config_size);
  for (uint32_t i = restart; !error && i < idx->sample_count && alive(r); ++i) {
    // Bound actual input as well as display distance. No speculative
    // packet or read-ahead beyond this window before the first output.
    bool trial = r->trial_b && !r->shown;
    if (trial && i - restart >= B_TRIAL_SAMPLES) {
      r->retry_preroll = r->retry_b = r->stopped = true;
      break;
    }
    const sample_entry* s = &idx->samples[i];
    if (preview_tail && (i - restart > 16 || s->description != description)) {
      r->retry_preroll = r->stopped = true;
      break;
    }
    if (s->description != description) {
      description = s->description;
      active = sample_description(idx, description);
      if (active) {
        width = active->length_width;
        error = configure(r, false, active->config, active->config_size);
        if (error) break;
      }
    }
    uint8_t* sample;
    uint32_t end = r->checking || recover || i == restart ? i + 1 : idx->sample_count;
    if (trial && end - restart > B_TRIAL_SAMPLES) end = restart + B_TRIAL_SAMPLES;
    // Let the first reference start immediately. Group only known
    // preroll on a direct, unedited timeline. A change of sample
    // description or a composition time at/after the target ends a run.
    bool batch = false;
    if (r->hevc && !r->checking && !recover && !preview_tail && !r->shown &&
        r->reordered_preroll && i > restart && i >= batch_end &&
        r->base >= idx->samples[restart].display &&
        idx->timing.count == idx->sample_count && width &&
        (idx->container == AVC_MP4 || idx->container == AVC_MATROSKA) &&
        !idx->content.encoding_count && idx->content.compression == MATROSKA_COMPRESSION_NONE &&
        !InterlockedCompareExchange((volatile LONG*)&idx->by_output, 0, 0)) {
      batch_end = i;
      while (batch_end < end && batch_end - i < 64 &&
             idx->samples[batch_end].description == description &&
             idx->samples[batch_end].display < r->first) ++batch_end;
      if (batch_end - i >= 12) {
        batch = input->lookahead = true;
        end = batch_end;
      }
    }
    error = read_sample(source, idx, i, end, input, &sample);
    input->lookahead = false;
    if (error) break;
    if (batch) {
      if (!alive(r)) break;
      if (plan_hevc_batch(r, input, i, &batch_end, width)) planned = true;
    }
    // Matroska ContentEncodings: header stripping, zlib, bzlib, LZO1X.
    const uint8_t* frame;
    size_t total;
    error = sample_payload(idx, &content, sample, s->size, &frame, &total);
    if (error) break;
    uint8_t* data = (uint8_t*)frame;  // The NAL visitors leave it unchanged.
    if (recover && i) {
      const bool sync = idx->restart[i] == i;
      const bool zero = mp4_zero_sample(data, total);
      bool absent = zero;
      // Check a possible restart even inside a gap. Otherwise a torn
      // sync sample fails on a walk from the previous GOP but becomes
      // a confirmed edge on a direct seek to that very sample.
      if ((!gap || sync) && !absent && i + 1 < idx->sample_count) {
        absent = missing_edge(source, s + 1, r, data, total);
        if (r->stopped) break;
      }
      if (absent && r->checking) {
        check_done(r, CHECK_MISSING);
        break;
      }
      if (absent && !gap) {
        MS_TRACE(NAL_GAP, i, s->pts, s->offset, s->size);
        error = finish_decoder(r);
        if (error || r->error || r->stopped) break;
        close_decoder(r);
        gap = true;
      }
      if (gap) {
        // The entire run up to the next indexed sync point lacks
        // usable references. No scan or buffering across the hole.
        if (absent || !sync) {
          uint8_t reason = zero ? VP9_PLAY_GAP_ZERO : absent ? VP9_PLAY_GAP_EDGE : VP9_PLAY_GAP_DEPENDENT;
          MS_TRACE(NAL_MISSING, i, s->pts, reason, idx->restart[i]);
          if (!missing_video(r, s, reason)) break;
          continue;
        }
        MS_TRACE(NAL_RECOVER, i, s->pts, s->offset, s->size);
        error = resume_hevc(r, threads, data, total);
        if (error) break;
        gap = false;
      }
    }
    error = visit_sample(idx->hevc, idx->container == AVC_MATROSKA, data, total, width, NULL, NULL);
    double cost_begin = !error && picture_costs_file && !r->checking ? picture_costs_now() : 0;
    // A non-reference picture the window will surely show late is not
    // decoded at all (avc_play_skip_nonref). Its display index is reported
    // as skipped when output reaches it. Not in output-order numbering (see
    // emit), where a sample's container index is not the one it shows at.
    if (!error && !idx->hevc && avc_play_skip_nonref && !r->checking && r->display == avc_play_skip_display && r->started && !r->fields &&
        !r->by_output &&
        s->display != NO_DISPLAY &&
        s->display > r->first && s->display >= r->expect &&
        r->skipped_count < AVC_SKIPPED_PENDING) {
      unsigned reference = 0;
      visit_sample(false, false, data, total, width, reference_nal, &reference);
      if (reference == 1 && avc_play_skip_nonref(r->context, s->display)) {
        MS_TRACE(NAL_SKIP, i, s->display, s->pts, r->expect);
        r->skipped_index[r->skipped_count] = s->display;
        r->skipped_pts[r->skipped_count++] = s->pts;
        r->skipped_any = true;
        continue;
      }
    }
    if (!error) {
      error = feed_sample(r, s->pts, i, data, total, width);
      // Recheck failed prediction guards by replaying the ordinary
      // decode once. A missing packet or I/O error cannot benefit.
      if (error && planned && !r->shown && !r->stopped) r->retry_preroll = true;
    }
    if (!error && preview_tail) {
      bool leading = hevc_host_unit_suppressed_rasl(r->hevc);
      if (leading ? (s->display >= r->first || s->pts >= idx->samples[restart].pts)
                  : (r->base != r->first || s->display <= r->first ||
                     s->pts <= idx->samples[restart].pts)) {
        r->retry_preroll = r->stopped = true;
        break;
      }
    }
    // A random-access CRA suppresses leading RASLs. Each one inside
    // the movie edit would have preceded the CRA during continuous
    // playback. Preserve its ordinal even if emit switches to output
    // numbering later. No such picture is suppressed for a normal IDR.
    if (!error && restart && r->hevc && !r->outputs && s->display != NO_DISPLAY &&
        hevc_host_unit_suppressed_rasl(r->hevc)) {
      MS_TRACE(NAL_RASL, i, s->display, r->base, r->first);
      if (r->base >= r->first) {
        // The container placed the target in this GOP, but it belongs
        // to the suppressed interval. Retry from the previous sync.
        if (r->by_output) {
          error = "HEVC restart does not reach the requested picture.";
        } else {
          InterlockedExchange((volatile LONG*)&idx->by_output, 1);
          r->retry_preroll = r->stopped = true;
        }
        break;
      }
      // The first output must follow the missing leading pictures.
      // Otherwise emit must switch numbering on that very output.
      r->started = true;
      r->expect = ++r->base;
    }
    if (!error && picture_costs_file && !r->checking) {
      char cost_type[2] = {r->hevc ? hevc_host_unit_type(r->hevc) : h264_host_unit_type(r->host), 0};
      if (!cost_type[0]) cost_type[0] = '-';
      picture_costs_note(r->hevc ? 'H' : 'h', cost_type, total, picture_costs_now() - cost_begin);
    }
    // At a complete IDR (H.264 8.2.1) or a no-leading-pictures IRAP
    // (H.265 7.4.2.4) the first picture cannot be overtaken. End input
    // here and let finish_decoder join the workers, drain the DPB and
    // surface errors as usual. CRA and RADL-capable IDR may instead
    // need later headers to establish the same order as regular decode.
    if (!error && r->single_picture) {
      r->single_picture = false;
      if (r->base == r->first &&
          (r->hevc ? hevc_host_unit_closed_irap(r->hevc) : h264_host_unit_closed_idr(r->host))) {
        alive(r);
        break;
      }
      if (r->hevc && !recover) preview_tail = hevc_host_preview_tail(r->hevc);
    }
    if (!error && preview_tail && hevc_host_output_pending(r->hevc)) {
      MS_TRACE(NAL_PREVIEW_BUMP, restart, i, r->base, r->first);
      alive(r);
      break;
    }
    if (!error && !take_outputs(r)) break;
    if (!error && !check_after_unit(r)) break;
  }
  matroska_frame_decoder_free(&content);
  if (preview_tail && !r->stopped && (r->base != r->first ||
      InterlockedCompareExchange((volatile LONG*)&idx->by_output, 0, 0))) {
    r->retry_preroll = r->stopped = true;
  }
  bool ended = !error && !r->error && !r->stopped;
  if (ended && !gap) {
    error = finish_decoder(r);
    if (!error && !r->error && !r->stopped && r->skipped_count) pass_skipped(r, UINT64_MAX);
  }
  if (r->trial_b && !r->shown) {
    if (error && h264_host_preroll_conflict(r->host)) {
      // If withdrawn before replay this is an ordinary stopped request.
      error = NULL;
      r->retry_preroll = r->retry_b = r->stopped = true;
    }
    if (r->retry_preroll) InterlockedExchange((volatile LONG*)&idx->keep_reference_b, 1);
  }
  close_decoder(r);
  free(own.data);
  free(r->packed);
  r->packed = NULL;
  r->packed_capacity = 0;
  if (r->error) error = r->error;
  if (preview_tail && error && !r->shown && !r->stopped) r->retry_preroll = true;
  if (r->checking) {
    // The track ended first: every picture was examined.
    if (r->check_state == CHECK_PENDING && !r->stopped) {
      r->check_state = error ? CHECK_UNSAFE : CHECK_SAFE;
      r->check_kind = VIEWER_RESTART_STRICT;
    }
    if (r->check_state != CHECK_PENDING) return VP9_VIDEO_COMPLETE;
    *detail = "AVC/HEVC seek canceled.";
    return VP9_VIDEO_ERROR;
  }
  if (error) {
    *detail = error;
    return VP9_VIDEO_ERROR;
  }
  if (r->stopped) {
    *detail = "AVC/HEVC playback stopped.";
    return VP9_VIDEO_ERROR;
  }
  if (!r->started || r->expect != idx->timing.count) {
    *detail = "AVC/HEVC track ended before the indexed display count.";
    return VP9_VIDEO_ERROR;
  }
  return VP9_VIDEO_COMPLETE;
}

// ---------------- Matroska playback without an index

struct stream_state {
  struct avc_run* run;
  unsigned threads;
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
  if (s->run->local_cue && (track->number != s->run->selected_track ||
      track->rescaled_time || track->codec_delay_ns || matroska_frame_may_drop(track))) {
    s->error = "Incompatible local AVC/HEVC track.";
    return false;
  }
  if (s->have_track) {
    s->error = "Duplicate Matroska AVC/HEVC track.";
    return false;
  }
  if (s->run->local_cue && !track->private_data) {
    // read_matroska_config reads CodecPrivate outside the scanner.
    if (track->private_size > *s->run->window_budget) {
      s->error = "Local AVC/HEVC configuration exceeds the read budget.";
      return false;
    }
    *s->run->window_budget -= (size_t)track->private_size;
  }
  s->have_track = true;
  matroska_colour(&s->run->colour, &s->run->container_hdr, track);
  matroska_frame_decoder_init(&s->content, track, SAMPLE_LIMIT);
  s->error = read_matroska_config(s->source, track, &s->config, &s->config_size, &s->length_width);
  if (!s->error && !open_decoder(s->run, s->threads, track->codec == MATROSKA_HEVC)) {
    s->error = "Cannot allocate the video decoder.";
  }
  if (!s->error) s->error = configure(s->run, true, s->config, s->config_size);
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
  if (r->local_cue && !s->blocks && (p->offset != r->skip_before ||
      p->cluster_offset != r->start_cluster || p->track != r->selected_track ||
      !p->random_access || !p->has_pts || p->pts_ns != r->local_cue->time_ns ||
      p->lace_count != 1)) {
    s->error = "Local AVC/HEVC Cue misses its random-access block.";
    return false;
  }
  int64_t pts;
  if (!block_pts(p, &s->previous_pts, &s->have_pts, &pts) || !p->size || p->size > SAMPLE_LIMIT ||
      !p->data) {
    s->error = "Invalid or oversized Matroska AVC/HEVC block.";
    return false;
  }
  if (s->blocks >= 0x7FFFFFFF) {
    s->error = "Too many AVC/HEVC samples.";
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
  error = visit_sample(r->is_hevc, true, data, size, s->length_width, NULL, NULL);
  if (!error) error = feed_sample(r, pts, s->blocks, data, size, s->length_width);
  if (r->local_cue && r->checking && !s->blocks && (error || r->check_state != CHECK_SAFE)) {
    // A later VCL unit cannot validate the Block named by this Cue.
    check_done(r, CHECK_UNSAFE);
  }
  ++s->blocks;
  if (error) {
    s->error = error;
    return false;
  }
  return take_outputs(r) && check_after_unit(r);
}

#ifdef WUFFS_VIEWER_FLV
// Present directly from a bounded tag reader while a seek index is built.
static const char* flv_stream_picture(void* context, bool configuration, bool key,
    uint64_t offset, int64_t pts, uint8_t* bytes, size_t size) {
  (void)key;
  (void)offset;
  struct stream_state* s = context;
  struct avc_run* r = s->run;
  if (!alive(r)) return "FLV playback stopped.";
  if (configuration) {
    bool first = !s->config;
    const char* error = flv_config(&s->config, &s->config_size, &s->length_width, bytes, size);
    return error || !first ? error : configure(r, false, bytes, size);
  }
  if (!s->config) return "Missing FLV AVC configuration.";
  if (s->blocks >= (1u << 22)) return "Too many FLV samples.";
  const char* error = feed_sample(r, pts, s->blocks++, bytes, size, s->length_width);
  if (error) return error;
  return take_outputs(r) ? NULL : "FLV playback stopped.";
}

static enum vp9_video_result run_flv(FILE* source, unsigned threads, struct avc_run* r,
                                     const char** detail) {
  struct stream_state s = {.run = r};
  if (!r->display || !open_decoder(r, threads, false)) {
    *detail = "Cannot start FLV AVC playback.";
    return VP9_VIDEO_ERROR;
  }
  const char* error = classic_flv_video(source, flv_stream_picture, &s, r->keep_going, r->context);
  if (!error && !r->error && !r->stopped) error = finish_decoder(r);
  close_decoder(r);
  free(r->packed);
  free(s.config);
  if (r->error) error = r->error;
  if (!error && (r->stopped || !r->started || r->expect != s.blocks)) {
    error = "FLV stream ended before all pictures were presented.";
  }
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}
#endif

#ifdef WUFFS_VIEWER_IVF
static bool ivf_nal_live(void* opaque) {
  return alive(((struct stream_state*)opaque)->run);
}

static bool ivf_nal_stream_packet(void* opaque, const struct ivf_packet* p) {
  struct stream_state* s = opaque;
  struct avc_run* r = s->run;
  if (!p->length || p->length > SAMPLE_LIMIT || s->blocks >= (1u << 22)) {
    s->error = "IVF AVC/HEVC access unit or count exceeds the packet budget.";
    return false;
  }
  if (!s->blocks && !ivf_nal_sync(r->is_hevc, p)) {
    s->error = "IVF requires an initial Annex B AVC/HEVC access point with parameter sets.";
    return false;
  }
  s->error = feed_sample(r, p->pts_ns, s->blocks++, p->bytes, p->length, 0);
  return !s->error && take_outputs(r);
}

static enum vp9_video_result run_ivf_nal(FILE* source, enum ivf_codec codec, unsigned threads,
                                        struct avc_run* r, const char** detail) {
  struct stream_state s = {.run = r};
  if (!r->display || !open_decoder(r, threads, codec == IVF_HEVC)) {
    *detail = "Cannot start IVF AVC/HEVC playback.";
    return VP9_VIDEO_ERROR;
  }
  r->ivf_stream = true;
  const char* error = NULL;
  enum vp9_video_result result = ivf_read(source, codec, ivf_nal_stream_packet, ivf_nal_live, &s, &error);
  if (s.error) error = s.error;
  if (result == VP9_VIDEO_COMPLETE && !error && !r->error && !r->stopped) error = finish_decoder(r);
  close_decoder(r);
  free(r->packed);
  if (r->error) error = r->error;
  if (!error && (result != VP9_VIDEO_COMPLETE || r->stopped || !r->started || r->expect != s.blocks))
    error = "IVF stream ended before all AVC/HEVC pictures were presented.";
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}
#endif

// Begin playback before the background scan reaches the final PES.
static const char* program_stream_picture(void* context, const struct program_picture* pic) {
  struct stream_state* s = context;
  struct avc_run* r = s->run;
  if (!alive(r)) return "Program stream playback stopped.";
  if (s->blocks >= (1u << 22)) return "Too many program stream samples.";
  if (!s->blocks && r->info) {
    r->info->restart_offset = pic->offset;
    r->info->restart_kind = VIEWER_RESTART_FIRST_BLOCK;
    r->info->proven = true;
  }
  const char* error = feed_sample(r, pic->pts, s->blocks++, pic->bytes, pic->size, 0);
  if (error) return error;
  return take_outputs(r) ? NULL : "Program stream playback stopped.";
}

static enum vp9_video_result run_program(FILE* source, unsigned threads, struct avc_run* r,
                                         const char** detail) {
  struct stream_state s = {.run = r};
  if (!r->display || !open_decoder(r, threads, false)) {
    *detail = "Cannot start program stream playback.";
    return VP9_VIDEO_ERROR;
  }
  r->inband_avc = true;
  const char* error = program_scan(source, program_stream_picture, &s, r->keep_going, r->context);
  if (!error && !r->error && !r->stopped) error = finish_decoder(r);
  close_decoder(r);
  free(r->packed);
  if (r->error) error = r->error;
  if (!error && (r->stopped || !r->started || r->expect != s.blocks)) {
    error = "Program stream ended before all pictures were presented.";
  }
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}

// For short seeks from the true beginning of a stream, keep the last
// picture at or before the request until its successor proves the
// display interval. This also handles
// reordering, variable durations and equal timestamps without guessing a
// frame rate, GOP size or byte position. Later seeks wait for the index.
struct opening_seek {
  FILE* file;
  size_t* read_budget;  // Matroska counts actual reads, not skipped bytes.
  int64_t target;
  uint64_t next;
  vp9_play_display display;
  vp9_play_continue live;
  void (*notify)(void*, int64_t);
  void* context;
  struct vp9_play_frame candidate;
  uint8_t* copy;
  size_t capacity;
  bool started;
};

static bool opening_live(void* opaque) {
  struct opening_seek* s = opaque;
  if (s->live && !s->live(s->context)) return false;
  if (s->started) return true;
  if (s->read_budget) return *s->read_budget != 0;
  int64_t position = _ftelli64(s->file);
  return position >= 0 && position <= (16 << 20);
}

static bool opening_deliver(struct opening_seek* s, struct vp9_play_frame frame) {
  if (!s->started && s->read_budget) *s->read_budget = SIZE_MAX;
  if (!s->started && s->notify) s->notify(s->context, frame.timestamp_ns);
  s->started = true;
  frame.index = s->next++;
  return s->display(s->context, &frame);
}

static bool opening_display(void* opaque, const struct vp9_play_frame* f) {
  struct opening_seek* s = opaque;
  if (s->started) return opening_deliver(s, *f);
  if (!opening_live(s) || f->index >= OPENING_PACKETS || !f->i420 || !f->bytes) return false;
  if (f->timestamp_ns <= s->target) {
    if ((uint64_t)s->target - (uint64_t)f->timestamp_ns > UINT64_C(5000000000)) return false;
    if (s->capacity < f->bytes) {
      uint8_t* p = realloc(s->copy, f->bytes);
      if (!p) return false;
      s->copy = p;
      s->capacity = f->bytes;
    }
    memcpy(s->copy, f->i420, f->bytes);
    s->candidate = *f;
    s->candidate.i420 = s->copy;
    return true;
  }
  if (s->copy && !opening_deliver(s, s->candidate)) return false;
  free(s->copy);
  s->copy = NULL;
  return opening_deliver(s, *f);
}

static enum vp9_video_result opening_finish(struct opening_seek* s, enum vp9_video_result result,
                                           const char** detail) {
  if (result == VP9_VIDEO_COMPLETE && !s->started && s->copy && opening_live(s)) {
    if (!opening_deliver(s, s->candidate)) result = VP9_VIDEO_ERROR;
  }
  free(s->copy);
  if (!s->started) {
    *detail = "This seek needs the video index.";
    return VP9_VIDEO_ERROR;
  }
  return result;
}

#ifdef WUFFS_VIEWER_TS
enum vp9_video_result avc_play_transport_seek(FILE* source, unsigned threads,
    int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*notify_target)(void*, int64_t),
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  if (!display || !classic_transport_source(source)) {
    *detail = "Invalid transport seek request.";
    return VP9_VIDEO_ERROR;
  }
  struct opening_seek s = {.file = source, .target = time_ns, .next = number_base,
      .display = display, .live = live, .context = context, .notify = notify_target};
  struct avc_run r = {.display = opening_display, .keep_going = opening_live,
                      .context = &s, .info = info};
  enum vp9_video_result result = run_program(source, threads, &r, detail);
  return opening_finish(&s, result, detail);
}
#endif

static enum vp9_video_result run_stream(FILE* source, unsigned threads, struct avc_run* r,
                                        const char** detail) {
  MS_TRACE(NAL_STREAM, r->start_cluster, r->skip_before, r->from_pts, r->checking);
  MOONSHOT_STAGE(40, threads, r->start_cluster, r->skip_before, r->from_pts, r->checking);
  if (!source || !r->display) {
    *detail = "Invalid AVC/HEVC playback request.";
    return VP9_VIDEO_ERROR;
  }
  // A provisional seek already verified the file identity and selected
  // this track. Reuse it for all restart checks and the ensuing playback.
  uint64_t track = r->selected_track;
  if (!track) {
    enum vp9_video_result result = avc_play_matroska_track(source, &track, r->keep_going,
                                                           r->context, detail);
    if (result != VP9_VIDEO_COMPLETE) return result;
  }
  if (fseek(source, 0, SEEK_SET)) {
    *detail = "Cannot read the Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  struct stream_state s = {.run = r, .source = source, .threads = threads};
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .only_track = track,
                                          .allow_inband_avc = true,
                                          .read_payloads = true, .allow_header_stripping = true,
                                          .allow_zlib = true,
                                          .read_budget = r->window_budget,
                                          .read_live = r->keep_going,
                                          .read_context = r->context,
                                          .strict = r->window_budget != NULL,
                                          .start_cluster_offset = r->start_cluster};
  struct matroska_observer* text = NULL;
#ifdef WUFFS_VIEWER_SUBTITLES
  // Only a bound foreground decoder lends packets. Exclude the dry run,
  // preview and index construction. Neither reader waits for the other.
  if (text_source && r->seeking && !r->checking && r->start_cluster && r->number_base)
    text = text_source(source);
#endif
  bool okay = matroska_scan_with_observers(source, &options, &s, stream_track, stream_block,
                                           NULL, text);
  const char* error = s.error;
  if (!error && !r->error && !r->stopped && (!okay || !s.have_track)) {
    error = "Cannot read the Matroska AVC/HEVC blocks.";
  }
  if (!error && !r->error && !r->stopped) {
    error = finish_decoder(r);
  }
  close_decoder(r);
  free(s.config);
  matroska_frame_decoder_free(&s.content);
  free(r->packed);
  r->packed = NULL;
  r->packed_capacity = 0;
  if (r->error) error = r->error;
  if (r->checking) {
    if (r->window_budget && (!*r->window_budget ||
        (r->keep_going && !r->keep_going(r->context)))) {
      // A budget or generation failure must not poison the verdict cache.
      *detail = "AVC/HEVC restart check was interrupted.";
      return VP9_VIDEO_ERROR;
    }
    // The track ended first: every picture was examined.
    if (r->check_state == CHECK_PENDING && !r->stopped) {
      r->check_state = error ? CHECK_UNSAFE : CHECK_SAFE;
      r->check_kind = VIEWER_RESTART_STRICT;
    }
    if (r->check_state != CHECK_PENDING) return VP9_VIDEO_COMPLETE;
    *detail = "AVC/HEVC seek canceled.";
    return VP9_VIDEO_ERROR;
  }
  if (error) {
    *detail = error;
    return VP9_VIDEO_ERROR;
  }
  if (r->stopped) {
    *detail = "AVC/HEVC playback stopped.";
    return VP9_VIDEO_ERROR;
  }
  if (!r->started || r->expect + r->dropped != s.blocks) {
    *detail = "The Matroska AVC/HEVC track ended before every block was presented.";
    return VP9_VIDEO_ERROR;
  }
  return VP9_VIDEO_COMPLETE;
}

static enum vp9_video_result play_from(FILE* source, unsigned threads, bool single_picture,
    const struct avc_play_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct avc_play_index* own = NULL;
  if (!idx) {
    if (first) {
      *detail = "Invalid AVC/HEVC playback range.";
      return VP9_VIDEO_ERROR;
    }
    if (avc_system_source(source)) {
      struct avc_run r = {.display = display, .keep_going = keep_going, .context = context};
      return run_program(source, threads, &r, detail);
    }
#ifdef WUFFS_VIEWER_FLV
    if (classic_flv_source(source)) {
      struct avc_run r = {.display = display, .keep_going = keep_going, .context = context};
      return run_flv(source, threads, &r, detail);
    }
#endif
    if (matroska_source(source)) {
      struct avc_run r = {.display = display, .keep_going = keep_going, .context = context};
      return run_stream(source, threads, &r, detail);
    }
#ifdef WUFFS_VIEWER_IVF
    enum ivf_codec codec = ivf_nal_codec(source);
    if (codec != IVF_NONE) {
      struct avc_run r = {.display = display, .keep_going = keep_going, .context = context};
      return run_ivf_nal(source, codec, threads, &r, detail);
    }
#endif
    enum vp9_video_result result = avc_play_build_index(source, &own, keep_going, context, detail);
    if (result != VP9_VIDEO_COMPLETE) return result;
    idx = own;
  }
  struct avc_run r = {.idx = idx, .display = display, .keep_going = keep_going,
                      .context = context, .first = first, .reordered_preroll = first != 0,
                      .single_picture = single_picture};
  enum vp9_video_result result = run(source, threads, &r, detail);
  // A dependency conflict disables the B trial for the index. Keep the
  // ordinary disposable-picture optimization on that retry. An output
  // order disagreement can still request the final conservative pass.
  for (unsigned pass = 0; pass < 2 && r.retry_preroll && (!keep_going || keep_going(context)); ++pass) {
    MS_TRACE(NAL_REPLAY, first, threads, r.outputs, result);
    bool retry_b = r.retry_b;
    r = (struct avc_run){.idx = idx, .display = display, .keep_going = keep_going,
                         .context = context, .first = first, .reordered_preroll = retry_b};
    *detail = NULL;
    result = run(source, threads, &r, detail);
  }
  avc_play_index_release(own);
  return result;
}

enum vp9_video_result avc_play_from(FILE* source, unsigned threads,
    const struct avc_play_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return play_from(source, threads, false, idx, first, display, keep_going, context, detail);
}

enum vp9_video_result avc_play_sample(FILE* source, unsigned threads,
    const struct avc_play_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return play_from(source, threads, true, idx, first, display, keep_going, context, detail);
}

// ---------------- Seeking by time without an index

enum { PLAN_PACKET_LIMIT = 16384, CUE_LIMIT = 1 << 22 };

typedef struct {
  uint64_t offset;
  uint64_t cluster;
  int64_t pts;
  bool sync;
} plan_packet;

// Like the restart verdicts, a window belongs to a single selected track
// of the file session. video_seek_time checks the source stamp and passes
// only verified Cluster starts. No bytes or decoder state are retained.
struct plan_cache {
  SRWLOCK lock;
  uint64_t cluster;
  plan_packet* packets;
  size_t count;
  bool eof;
};

struct avc_cue_table {
  LONG references;
  struct verdict_cache verdicts;
  struct plan_cache recent;
  uint64_t track;
  bool nominal_clock;
  struct matroska_cue* cues;  // The track's Cues by time.
  size_t count;
  int64_t first_pts;
  int64_t end_pts;
  // The opening probe has already walked these headers from the real
  // Segment start. They can supply a complete first-GOP plan even while
  // the count worker is still verifying distant Cluster boundaries.
  plan_packet* opening;
  size_t opening_count;
  bool opening_eof;
};

// A pinned audio reader already traverses every video Block. For plain
// AVC and HEVC, feed its Wuffs-decoded headers to the ordinary packet builder.
// The builder has an independent handle for configuration and SPS reads.
struct avc_survey {
  struct matroska_observer observer;
  struct packet_build build;
};

static bool survey_track(void* opaque, const struct matroska_codec_track* t) {
  struct packet_build* b = opaque;
  return t->number == b->idx->track && (t->codec == MATROSKA_AVC || t->codec == MATROSKA_HEVC) &&
         !t->rescaled_time &&
         !t->codec_delay_ns && !matroska_frame_may_drop(t) && index_track(b, t);
}

struct matroska_observer* avc_play_survey(FILE* source, const struct avc_cue_table* table,
                                           vp9_play_continue live, void* context) {
  if (!table || !table->nominal_clock || !table->track) return NULL;
  struct avc_survey* s = calloc(1, sizeof(*s));
  if (!s) return NULL;
  struct avc_play_index* idx = calloc(1, sizeof(*idx));
  if (!idx || !file_stamp(source, &idx->stamp) || !idx->stamp.file) {
    free(idx);
    free(s);
    return NULL;
  }
  idx->references = 1;
  idx->track = table->track;
  idx->container = AVC_MATROSKA;
  idx->orient[0] = idx->orient[3] = 1;
  // Bound speculative storage independently of the ordinary index limit.
  s->build = (struct packet_build){.idx = idx, .source = source, .keep_going = live,
                                   .context = context, .sample_limit = 1u << 18};
  s->observer = (struct matroska_observer){.source = source, .number = table->track,
      .context = &s->build, .on_track = survey_track, .on_packet = index_packet};
  MOONSHOT_STAGE(130, table->track, idx->stamp.size, 0, 0, 0);
  return &s->observer;
}

struct avc_play_index* avc_play_survey_finish(struct matroska_observer* observer) {
  if (!observer) return NULL;
  struct avc_survey* s = (struct avc_survey*)observer;
  struct packet_build* b = &s->build;
  struct avc_play_index* idx = b->idx;
  bool okay = observer->complete && b->have_track && !b->cancelled && !b->error &&
              (!b->keep_going || b->keep_going(b->context)) && same_file(b->source, &idx->stamp) &&
              !finish_packet_index(b, b->source) && same_file(b->source, &idx->stamp) &&
              (!b->keep_going || b->keep_going(b->context));
  MOONSHOT_STAGE(131, okay, idx->sample_count, observer->complete, b->have_track, b->cancelled);
  if (b->have_track) matroska_frame_decoder_free(&b->content);
  free(b->stored);
  free(b->syncs);
  free(s);
  if (okay) return idx;
  avc_play_index_release(idx);
  return NULL;
}

struct plan_scan {
  uint64_t local_track;
  uint64_t cluster;
  uint64_t through;  // Last overlapping Cluster to include before lookahead.
  size_t* budget;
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
  if ((scan->count & 63) == 0 && scan->keep_going && !scan->keep_going(scan->context)) {
    scan->cancelled = true;
    return false;
  }
  int64_t pts;
  if (scan->local_track && (p->track != scan->local_track || !p->has_pts ||
      p->lace_count != 1 || p->block_offset <= p->cluster_offset || p->offset <= p->block_offset)) {
    scan->bad = true;
    return false;
  }
  if (!block_pts(p, &scan->previous_pts, &scan->have_pts, &pts) || !p->size ||
      p->size > SAMPLE_LIMIT || scan->count >= PLAN_PACKET_LIMIT ||
      (scan->count && p->offset - scan->packets[0].offset > (128u << 20))) {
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
  if ((scan->time == INT64_MIN && scan->count == OPENING_PACKETS) ||
      (p->random_access && pts > scan->time && p->cluster_offset > scan->through &&
       ++scan->syncs_after == scan->syncs_wanted)) {
    scan->done = true;
    return false;
  }
  return true;
}

// Block headers of the track from the Cluster at `cluster` (zero: the first)
// through the syncs_wanted-th random-access block after time, or the end.
static bool plan_window(FILE* source, uint64_t track, uint64_t cluster, int64_t time,
                        unsigned syncs_wanted, struct plan_scan* scan) {
  MS_TRACE(NAL_PLAN, track, cluster, time, scan->local_track);
  *scan = (struct plan_scan){.local_track = scan->local_track, .cluster = cluster,
                             .through = scan->through, .time = time,
                             .syncs_wanted = syncs_wanted, .budget = scan->budget,
                             .keep_going = scan->keep_going, .context = scan->context,
                             .packets = scan->packets, .capacity = scan->capacity};
  if (_fseeki64(source, 0, SEEK_SET)) return false;
  // Reserve half the opening read budget for metadata and other
  // tracks, even when every one of the first 256 packets needs a refill.
  struct matroska_scan_options options = {.chunk_size = VIEWER_SEEK_PROBE_BYTES / (2 * OPENING_PACKETS),
                                          .allow_inband_avc = true,
                                          .only_track = track, .sparse_blocks = true,
                                          .allow_header_stripping = true, .allow_zlib = true,
                                          .read_budget = scan->budget, .strict = true,
                                          .read_live = scan->keep_going,
                                          .read_context = scan->context,
                                          .start_cluster_offset = cluster};
  bool okay = matroska_scan_with_options(source, &options, scan, plan_track, plan_packet_seen);
  MS_TRACE(NAL_PLAN_READ, scan->count, okay, scan->done, scan->budget ? *scan->budget : 0);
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
  bool nominal_clock;
  bool expanded_clock;
  bool hevc;
  bool failed;
};

static bool collect_track(void* opaque, const struct matroska_codec_track* track) {
  struct cue_collect* c = opaque;
  if (track->number == c->track) {
    c->may_drop = matroska_frame_may_drop(track);
    c->nominal_clock = !track->rescaled_time && !track->codec_delay_ns;
    c->expanded_clock = track->expanded_time;
    c->hevc = track->codec == MATROSKA_HEVC;
  }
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
  free(table->opening);
  free(table->recent.packets);
  free(table->verdicts.items);
  free(table);
}

void avc_cue_table_span(const struct avc_cue_table* table, int64_t* first_pts, int64_t* end_pts) {
  *first_pts = table ? table->first_pts : 0;
  *end_pts = table ? table->end_pts : INT64_MIN;
}

bool avc_cue_table_adjacent(const struct avc_cue_table* table, int64_t pts, bool next,
                            int64_t* time_ns) {
  if (!table || !time_ns) return false;
  // CueTime is in [0, INT64_MAX]. Find the strict neighbor even when
  // several Cues share the requested time, without adding one to pts.
  size_t lo = 0, hi = table->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    int64_t t = (int64_t)table->cues[mid].time_ns;
    if (t < pts || (next && t == pts)) lo = mid + 1;
    else hi = mid;
  }
  if (next ? lo == table->count : !lo) return false;
  *time_ns = (int64_t)table->cues[next ? lo : lo - 1].time_ns;
  return true;
}

// Use the last authored video Cue and, when available, the one before
// it. Parsing forward from the predecessor checks that the two proposed
// Cluster positions actually connect. Never reinterpret an invalid hint
// as a request to scan from zero.
bool avc_cue_local_windows(const struct avc_cue_table* table, int64_t time_ns, uint64_t size,
                           struct viewer_cue* starts, size_t capacity, size_t* count) {
  if (!count) return false;
  *count = 0;
  if (!table || !starts || !capacity || !table->track || !table->nominal_clock ||
      time_ns < 0 || time_ns < table->first_pts ||
      (table->end_pts != INT64_MIN && time_ns >= table->end_pts)) return false;
  size_t lo = 0, hi = table->count;
  while (lo < hi) {
    size_t m = lo + (hi - lo) / 2;
    if (table->cues[m].time_ns <= (uint64_t)time_ns) lo = m + 1;
    else hi = m;
  }
  if (!lo) return false;
  size_t n = lo > 1 ? 2 : 1;
  if (n > capacity) return false;
  for (size_t i = lo - n; i < lo; ++i) {
    const struct matroska_cue* c = &table->cues[i];
    if (c->track != table->track || !c->cluster_offset || c->cluster_offset >= size ||
        c->cluster_offset > INT64_MAX || (i && table->cues[i - 1].time_ns >= c->time_ns) ||
        (i + 1 < table->count && c->cluster_offset >= table->cues[i + 1].cluster_offset)) return false;
    starts[i - (lo - n)] = (struct viewer_cue){(int64_t)c->time_ns, c->cluster_offset};
  }
  *count = n;
  return true;
}

enum vp9_video_result avc_play_cue_table(FILE* source, struct avc_cue_table** out, uint64_t* tick,
    bool* hevc, bool* nominal_clock, bool* expanded_clock, vp9_play_continue keep_going,
    void* context, const char** detail) {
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
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK, .metadata_only = true,
      .allow_inband_avc = true,
      .on_cue = collect_track_cue, .only_track = track, .allow_header_stripping = true,
      .read_budget = &budget, .read_live = keep_going, .read_context = context,
      .allow_zlib = true, .info_duration = &duration, .timestamp_scale = &scale};
  bool okay = !_fseeki64(source, 0, SEEK_SET) &&
              matroska_scan_with_options(source, &options, &c, collect_track, NULL);
  result = VP9_VIDEO_UNSUPPORTED;
  if (okay && !c.failed && !c.may_drop && scale) {
    *tick = scale;
    *hevc = c.hevc;
    *nominal_clock = c.nominal_clock;
    *expanded_clock = c.expanded_clock;
    t->nominal_clock = c.nominal_clock;
    if (t->count > 1) qsort(t->cues, t->count, sizeof(*t->cues), compare_cue_time);
    // The first picture is the earliest of the first GOPs (order_samples).
    struct plan_scan scan = {.keep_going = keep_going, .context = context, .budget = &budget};
    if (plan_window(source, track, 0, INT64_MIN, 3, &scan)) {
      t->first_pts = INT64_MAX;
      for (size_t i = 0; i < scan.count; ++i) {
        if (scan.packets[i].pts < t->first_pts) t->first_pts = scan.packets[i].pts;
      }
      if (duration > 0 && duration * (double)scale < 9.2e18) {
        t->end_pts = (int64_t)(duration * (double)scale);
      }
      t->opening = scan.packets;
      t->opening_count = scan.count;
      t->opening_eof = !scan.done;
      scan.packets = NULL;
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

// Match plan_packet_seen's ordinary stopping rule exactly. A prefix cut
// short at the probe's packet limit is not evidence of end of input.
static size_t complete_window(const plan_packet* packets, size_t count, bool eof,
                              int64_t time_ns, uint64_t through) {
  unsigned after = 0;
  for (size_t i = 0; i < count; ++i) {
    const plan_packet* p = &packets[i];
    if (p->sync && p->pts > time_ns && p->cluster > through && ++after == 2) return i + 1;
  }
  return eof ? count : 0;
}

static size_t opening_window(const struct avc_cue_table* table, int64_t time_ns, uint64_t through) {
  return complete_window(table->opening, table->opening_count, table->opening_eof, time_ns, through);
}

// On long GOPs, the probe can hit its packet cap before two later
// syncs. Even a sparse search for those syncs can exceed the seek span.
// For the first second, decode from the verified origin instead. Don't
// treat an incomplete probe as EOF or bypass another known restart.
static bool decode_opening(const struct avc_cue_table* table, int64_t time_ns) {
  if (!table->nominal_clock || table->opening_count != OPENING_PACKETS || table->opening_eof ||
      time_ns < table->first_pts ||
      (uint64_t)time_ns - (uint64_t)table->first_pts > UINT64_C(1000000000) ||
      opening_window(table, time_ns, 0)) return false;
  for (size_t i = 1; i < table->opening_count; ++i) {
    if (table->opening[i].sync && table->opening[i].pts <= time_ns) return false;
  }
  return true;
}

bool avc_cue_table_opening(const struct avc_cue_table* table, int64_t time_ns) {
  return table && (opening_window(table, time_ns, 0) || decode_opening(table, time_ns));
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

// A hit reproduces the precise prefix the scanner would have returned
// for this request, including its overlap boundary. A prefix can still
// lack an earlier sync, in which case the caller widens as usual.
static bool cached_plan(struct plan_cache* cache, uint64_t cluster, uint64_t through,
                        int64_t time, unsigned step, struct seek_start* start, bool* planned) {
  // INT64_MIN selects the opening probe's extra 256-packet stop.
  if (time == INT64_MIN || !TryAcquireSRWLockShared(&cache->lock)) return false;
  size_t n = cluster == cache->cluster
      ? complete_window(cache->packets, cache->count, cache->eof, time, through) : 0;
  if (n) {
    struct plan_scan w = {.packets = cache->packets, .count = n};
    *planned = plan_restart(&w, time, !cluster, step, start);
  }
  ReleaseSRWLockShared(&cache->lock);
  return n != 0;
}

// Keep at most one successful scan, at most PLAN_PACKET_LIMIT entries.
// Neither path waits for the lock or holds it over I/O or callbacks.
static void remember_plan(struct plan_cache* cache, struct plan_scan* scan) {
  if (!scan->count || scan->count > PLAN_PACKET_LIMIT || scan->bad || scan->cancelled) return;
  if (!TryAcquireSRWLockExclusive(&cache->lock)) return;
  plan_packet* old = cache->packets;
  cache->cluster = scan->cluster;
  cache->packets = scan->packets;
  cache->count = scan->count;
  cache->eof = !scan->done;
  scan->packets = old;
  ReleaseSRWLockExclusive(&cache->lock);
}

bool avc_play_index_restart_offset(const struct avc_play_index* idx, int64_t time_ns,
                                   uint64_t* offset) {
  uint64_t d;
  if (!avc_play_index_frame_at_time(idx, time_ns, &d)) return false;
  *offset = idx->samples[idx->restart[d]].offset;
  return true;
}

enum vp9_video_result avc_play_seek_time(FILE* source, unsigned threads,
    const struct avc_cue_table* table, const struct viewer_cue* starts, size_t count,
    uint64_t through, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*notify_target)(void*, int64_t),
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  if (!table || !starts || !count || !display) {
    *detail = "Invalid AVC/HEVC seek request.";
    return VP9_VIDEO_ERROR;
  }
  MOONSHOT_STAGE(39, number_base, time_ns, count, through, threads);
  if (!through && !starts[0].cluster && decode_opening(table, time_ns)) {
    size_t remaining = VIEWER_SEEK_PLAN_BYTES;
    struct opening_seek s = {.file = source, .read_budget = &remaining, .target = time_ns,
        .next = number_base, .display = display, .live = keep_going,
        .context = context, .notify = notify_target};
    struct avc_run r = {.display = opening_display, .keep_going = opening_live,
        .context = &s, .selected_track = table->track, .window_budget = &remaining};
    if (info) {
      info->restart_kind = VIEWER_RESTART_FIRST_BLOCK;
      info->restart_offset = table->opening[0].offset;
      info->proven = true;
    }
    enum vp9_video_result result = run_stream(source, threads, &r, detail);
    return opening_finish(&s, result, detail);
  }
  // Include the previous Cluster for B pictures reordered across the
  // boundary. Widen only within the caller's verified search windows.
  size_t budget = VIEWER_SEEK_PLAN_BYTES;
  struct plan_scan scan = {.keep_going = keep_going, .context = context,
                           .budget = &budget, .through = through};
  struct plan_cache* recent = (struct plan_cache*)&table->recent;  // Mutable, locked.
  struct seek_start start, first_start;
  bool planned = false, checked = false;
  size_t back = count > 1 ? 2 : 1;
  for (unsigned step = 0; step <= CHECK_STEPS; ++step) {
    // Stepping back only asks for more preceding syncs. Try the same
    // verified window again in memory, then widen if it is too short.
    planned = false;
    for (; back <= count; ++back) {
      if (!budget || (keep_going && !keep_going(context))) break;
      uint64_t cluster = starts[count - back].cluster;
      bool from_start = !cluster;
      size_t cached = from_start ? opening_window(table, time_ns, through) : 0;
      if (cached) {
        struct plan_scan opening = {.packets = table->opening, .count = cached};
        planned = plan_restart(&opening, time_ns, true, step, &start);
        break;
      }
      bool local = scan.count && scan.cluster == cluster;
      if (local || !cached_plan(recent, cluster, through, time_ns, step, &start, &planned)) {
        if (!local && !plan_window(source, table->track, cluster, time_ns, 2, &scan)) break;
        planned = plan_restart(&scan, time_ns, from_start, step, &start);
      }
      if (planned || from_start) break;
    }
    if (!planned) break;
    MS_TRACE(NAL_PLANNED, step, start.cluster, start.skip_before, start.from_pts);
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
    MS_TRACE(NAL_PLAN_VERDICT, step, start.skip_before, start.from_pts, known);
    if (known == CHECK_SAFE) {
      checked = true;
      if (info) info->restart_kind = kind;
      break;
    }
    if (known == CHECK_UNSAFE) {
      if (info) ++info->steps_back;
      continue;
    }
    if (_fseeki64(source, 0, SEEK_SET)) {
      planned = false;
      break;
    }
    struct avc_run c = {.display = display, .keep_going = keep_going, .context = context,
                        .selected_track = table->track, .window_budget = &budget,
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
  if (planned && keep_going && !keep_going(context)) {
    scan.cancelled = true;
    planned = false;
  }
  if (planned && budget && scan.count && scan.cluster == starts[count - back].cluster)
    remember_plan(recent, &scan);
  bool cancelled = scan.cancelled;
  free(scan.packets);
  if (!planned) {
    *detail = cancelled ? "AVC/HEVC seek canceled." : "Cannot plan an AVC/HEVC seek from the Cues.";
    return VP9_VIDEO_ERROR;
  }
  if (_fseeki64(source, 0, SEEK_SET)) {
    *detail = "Cannot read the Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  struct avc_run r = {.display = display, .keep_going = keep_going, .context = context,
                      .seeking = true, .start_cluster = start.cluster,
                      .selected_track = table->track,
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
  // The target PTS is available before decoding the pictures from the
  // restart. The receiver must still check it against the delivered frame.
  if (notify_target) notify_target(context, start.from_pts);
  return run_stream(source, threads, &r, detail);
}

// The strict sparse scan walked forward from the first proposed Cluster.
// Match the exact track clock and containing Cluster of each proposed
// random-access Block. Require an unambiguous target bounded by a later
// picture, with the selected Cue itself supplying the planned restart.
static bool local_restart(const struct plan_scan* scan, const struct viewer_cue* starts,
                          size_t count, int64_t time_ns, struct seek_start* start) {
  if (!plan_restart(scan, time_ns, false, 0, start) || start->skip_equal) return false;
  size_t next = 0;
  bool target = false, later = false;
  for (size_t i = 0; i < scan->count; ++i) {
    const plan_packet* p = &scan->packets[i];
    if (p->pts == start->from_pts) {
      if (target) return false;
      target = true;
    }
    if (p->pts > time_ns) later = true;
    for (size_t k = 0; k < count; ++k) {
      if (p->pts != starts[k].time_ns) continue;
      if (k != next || !p->sync || p->cluster != starts[k].cluster) return false;
      if (++next == count && p->offset != start->skip_before) return false;
    }
  }
  return next == count && target && later;
}

enum vp9_video_result avc_play_seek_local(FILE* source, unsigned threads,
    const struct avc_cue_table* table, const struct viewer_cue* starts, size_t count,
    uint64_t through, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*notify_target)(void*, int64_t),
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  // Treat hints separately from verified windows. A locally valid Cluster
  // may still lie inside an earlier Void. Neither plans nor verdicts from
  // this path can populate caches used by a verified seek.
  struct viewer_cue expected[2];
  size_t n;
  *detail = "Cannot validate the local AVC/HEVC Cue.";
  if (!source || !starts || !display || through ||
      !avc_cue_local_windows(table, time_ns, UINT64_MAX, expected, 2, &n) ||
      count != n || (keep_going && !keep_going(context))) return VP9_VIDEO_ERROR;
  for (size_t i = 0; i < n; ++i) {
    if (starts[i].time_ns != expected[i].time_ns || starts[i].cluster != expected[i].cluster)
      return VP9_VIDEO_ERROR;
  }
  size_t budget = VIEWER_SEEK_PLAN_BYTES;
  struct plan_scan scan = {.local_track = table->track, .keep_going = keep_going,
                           .context = context, .budget = &budget};
  struct seek_start start;
  bool planned = plan_window(source, table->track, starts[0].cluster, time_ns, 2, &scan) &&
                 local_restart(&scan, starts, count, time_ns, &start);
  MS_TRACE(NAL_LOCAL_PLAN, time_ns, planned, scan.count, budget);
  free(scan.packets);
  if (!planned || !budget || (keep_going && !keep_going(context))) return VP9_VIDEO_ERROR;

  // Reuse the production bitstream check. No later sync can authorize
  // this specific Cue. Let the verified path handle any wider fallback.
  struct avc_run check = {.display = display, .keep_going = keep_going, .context = context,
                          .selected_track = table->track, .window_budget = &budget,
                          .local_cue = &expected[n - 1], .seeking = true, .start_cluster = start.cluster,
                          .skip_before = start.skip_before, .from_pts = start.from_pts,
                          .checking = true, .check_pts = start.from_pts, .check_tainted = INT64_MIN};
  InterlockedIncrement((volatile LONG*)&avc_play_check_passes);
  if (run_stream(source, threads, &check, detail) != VP9_VIDEO_COMPLETE ||
      check.check_state != CHECK_SAFE || (check.check_kind != VIEWER_RESTART_IDR &&
      check.check_kind != VIEWER_RESTART_IRAP && check.check_kind != VIEWER_RESTART_RECOVERY_SEI) ||
      !budget || (keep_going && !keep_going(context))) return VP9_VIDEO_ERROR;
  struct avc_run r = {.display = display, .keep_going = keep_going, .context = context,
                      .selected_track = table->track, .window_budget = &budget,
                      .local_cue = &expected[n - 1], .seeking = true, .start_cluster = start.cluster,
                      .skip_before = start.skip_before, .from_pts = start.from_pts,
                      .number_base = number_base};
  if (info) {
    info->proven = true;
    info->restart_kind = check.check_kind;
    info->recovery_sei = check.check_sei;
    info->restart_offset = start.restart_offset;
  }
  MS_TRACE(NAL_LOCAL_CHECKED, time_ns, start.from_pts, start.skip_before, check.check_kind);
  *detail = NULL;
  if (notify_target) notify_target(context, start.from_pts);
  return run_stream(source, threads, &r, detail);
}

// ---------------- Reverse windows

static void reverse_discard(struct avc_reverse_cache* c) {
  for (unsigned i = 0; i < WINDOW_PICTURES; ++i) {
    free((void*)c->pictures[i].i420);
    c->pictures[i].i420 = NULL;
  }
  free(c->scratch);
  c->scratch = NULL;
  c->capacity = c->retained = c->stored = 0;
}

void avc_reverse_cache_clear(struct avc_reverse_cache** cache) {
  if (!cache || !*cache) return;
  reverse_discard(*cache);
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
  // Seek from the same restart as before. Charge actual retained bytes
  // as pictures arrive, so a long but compressible tail fits in one pass.
  size_t limit = idx->frame_bytes > WINDOW_BYTES / 2 ? 1 : WINDOW_PICTURES;
  c->first = through;
  while (c->first && through + 1 - c->first < limit && idx->restart[c->first - 1] == restart)
    --c->first;
  return c;
}

// A lossless reverse patch describes already-decoded, tightly packed
// pixels. It is local to this cache and is never read from a media file.
// A byte describes four consecutive 16-byte spans. Keep unchanged bytes,
// fill with one byte, copy from a restored row, or copy verbatim. Each
// span is independent of every later span. A final short tail is literal.
static size_t reverse_patch(uint8_t* dst, const struct vp9_play_frame* old,
                            const uint8_t* newer) {
  size_t n = old->bytes, pitch = (size_t)old->stride * (old->depth > 8 ? 2 : 1);
  size_t groups = n / 64, used = groups;
  for (size_t i = 0; i < groups; ++i) {
    const uint8_t* a = old->i420 + 64 * i;
    const uint8_t* b = newer + 64 * i;
    unsigned flags = 0;
    if (memcmp(a, b, 64)) {
      if (n - used < 64) return 0;
      for (unsigned j = 0; j < 64; j += 16) {
        if (!memcmp(a + j, b + j, 16)) continue;
        unsigned kind;
        if (!memcmp(a + j, a + j + 1, 15)) {
          kind = 1;
          dst[used++] = a[j];
        } else if (pitch >= 16 && i * 64 + j >= pitch &&
                   !memcmp(a + j, a + j - pitch, 16)) {
          kind = 2;
        } else {
          kind = 3;
          memcpy(dst + used, a + j, 16);
          used += 16;
        }
        flags |= kind << (j / 8);
      }
    }
    dst[i] = (uint8_t)flags;
  }
  size_t tail = n % 64;
  if (tail >= n - used) return 0;
  memcpy(dst + used, old->i420 + groups * 64, tail);
  return used + tail;
}

static bool reverse_restore(uint8_t* dst, const struct vp9_play_frame* old, size_t size) {
  size_t n = old->bytes, pitch = (size_t)old->stride * (old->depth > 8 ? 2 : 1);
  size_t groups = n / 64, used = groups;
  if (used > size) return false;
  const uint8_t* src = old->i420;
  for (size_t i = 0; i < groups; ++i) {
    unsigned flags = src[i];
    for (size_t k = i * 64; flags; k += 16, flags >>= 2) {
      switch (flags & 3) {
        case 0:
          break;
        case 1:
          if (used == size) return false;
          memset(dst + k, src[used++], 16);
          break;
        case 2:
          if (pitch < 16 || k < pitch) return false;
          memcpy(dst + k, dst + k - pitch, 16);
          break;
        default:
          if (size - used < 16) return false;
          memcpy(dst + k, src + used, 16);
          used += 16;
          break;
      }
    }
  }
  if (size - used != n % 64) return false;
  memcpy(dst + groups * 64, src + used, n % 64);
  return true;
}

static bool reverse_store(struct avc_reverse_cache* c, const struct vp9_play_frame* f) {
  if (!f->i420 || !f->bytes || f->index != c->first + c->stored ||
      c->stored == WINDOW_PICTURES) return false;
  size_t n = f->bytes;
  unsigned slot = (unsigned)(f->index % WINDOW_PICTURES);
  uint8_t* data = NULL;
  size_t raw = WINDOW_BYTES / n;
  if (!raw) raw = 1;
  if (c->stored && c->through - c->first + 1 > raw) {
    unsigned prior = (slot ? slot : WINDOW_PICTURES) - 1;
    struct vp9_play_frame* prev = &c->pictures[prior];
    if (prev->bytes == n && raw > 1) {
      if (n > c->capacity) {
        uint8_t* p = realloc(c->scratch, n);
        if (p) c->scratch = p, c->capacity = n;
      }
      size_t size = n <= c->capacity ? reverse_patch(c->scratch, prev, f->i420) : 0;
      // Dense changes can cost as much as whole pictures. When even
      // another patch of this size cannot buy one more picture, revert
      // to the bounded raw tail rather than processing a doomed prefix.
      if ((!size || size > WINDOW_BYTES / (raw + 1)) && c->through - f->index >= raw) {
        reverse_discard(c);
        c->first = c->through + 1 - raw;
        return true;
      }
      uint8_t* patch = size ? malloc(size) : NULL;
      if (patch) {
        memcpy(patch, c->scratch, size);
        data = (uint8_t*)prev->i420;
        prev->i420 = patch;
        c->patch[prior] = size;
        c->retained -= n - size;
        // The raw allocation already matches in all unchanged spans.
        for (size_t i = 0; i < n / 64; ++i) {
          if (patch[i]) memcpy(data + i * 64, f->i420 + i * 64, 64);
        }
        memcpy(data + n - n % 64, f->i420 + n - n % 64, n % 64);
      }
    }
  }
  // An incompressible frame or a resolution change simply starts a new
  // chain. Evict only the oldest pictures to preserve a contiguous tail.
  if (!data) {
    data = malloc(n);
    if (!data) return false;
    memcpy(data, f->i420, n);
  }
  c->pictures[slot] = *f;
  c->pictures[slot].i420 = data;
  c->patch[slot] = 0;
  c->retained += n;
  ++c->stored;
  while (c->retained > WINDOW_BYTES && c->stored > 1) {
    unsigned first = (unsigned)(c->first % WINDOW_PICTURES);
    c->retained -= c->patch[first] ? c->patch[first] : c->pictures[first].bytes;
    free((void*)c->pictures[first].i420);
    c->pictures[first].i420 = NULL;
    ++c->first;
    --c->stored;
  }
  if (f->index == c->through) {
    free(c->scratch);
    c->scratch = NULL;
    c->capacity = 0;
  }
  return true;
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
  if (f->index >= c->first && f->index <= c->through && !cp->failed) {
    cp->failed = !reverse_store(c, f);
    cp->ready = !cp->failed && f->index == c->through;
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
  MS_TRACE(NAL_PREFETCH, job->cache->first, job->cache->through, job->threads, 0);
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
    *detail = "Invalid AVC/HEVC reverse range.";
    return VP9_VIDEO_ERROR;
  }
  if (!same_file(source, &idx->stamp)) {
    avc_reverse_cache_clear(&c);
    *detail = "The file changed since the AVC/HEVC index was built.";
    return VP9_VIDEO_ERROR;
  }
  if (c && (idx != c->index || first < c->first || first > c->through)) avc_reverse_cache_clear(&c);
  bool starting = true;
  for (;;) {
    if (!c) {
      c = window_for((struct avc_play_index*)idx, first);
      if (!c) {
        *detail = "Cannot allocate an AVC/HEVC reverse window.";
        return VP9_VIDEO_ERROR;
      }
      struct capture cp = {c, NULL, keep_going, context, false, false};
      avc_play_from(source, threads, idx, c->first, capture_picture, capture_alive, &cp, detail);
      if (!cp.ready) {
        if (cp.failed) *detail = "Cannot retain an AVC/HEVC reverse picture.";
        avc_reverse_cache_clear(&c);
        return VP9_VIDEO_ERROR;
      }
    }
    uint64_t low = c->first;
    MS_TRACE(NAL_REVERSE_WINDOW, first, low, c->through, loop);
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
    bool shown = true, corrupt = false;
    uint8_t* pixels = NULL;
    size_t size = 0;
    for (uint64_t pos = c->through;; --pos) {
      if (keep_going && !keep_going(context)) {
        shown = false;
        break;
      }
      unsigned slot = (unsigned)(pos % WINDOW_PICTURES);
      struct vp9_play_frame f = c->pictures[slot];
      if (!c->patch[slot]) {
        pixels = (uint8_t*)f.i420;
        size = f.bytes;
      } else if (size != f.bytes || !reverse_restore(pixels, &f, c->patch[slot])) {
        corrupt = true;
        shown = false;
        break;
      }
      f.i420 = pixels;
      if (pos <= first && !display(context, &f)) {
        shown = false;
        break;
      }
      if (pos == low) break;
    }
    if (worker) {
      MS_TRACE(NAL_REVERSE_WAIT, first, next, shown, 0);
      if (!shown) InterlockedExchange(&job.cancelled, 1);
      while (WaitForSingleObject(worker, 10) == WAIT_TIMEOUT) {
        if (shown && keep_going && !keep_going(context)) {
          shown = false;
          InterlockedExchange(&job.cancelled, 1);
        }
      }
      MS_TRACE(NAL_REVERSE_JOIN, first, next, shown, 0);
      CloseHandle(worker);
    }
    avc_reverse_cache_clear(&c);
    if (!shown) {
      avc_reverse_cache_clear(&job.cache);
      *detail = corrupt ? "Invalid AVC/HEVC reverse cache." : "AVC/HEVC reverse stopped.";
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
