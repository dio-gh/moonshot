// The UI owns one regular file per open. Each worker detects the selected
// video track on its own handle. Indexed seeks reuse the codec carried by
// that index. There is deliberately no process-global "current decoder".
#include "video-play.h"
#include "chapter-play.h"
#include "media-prefix.h"
#ifdef WUFFS_VIEWER_MP4_AUDIO
#include "mp4-audio.h"
#include "../../mp4/mp4_index.h"
#endif
#ifdef WUFFS_VIEWER_MP4_VIDEO
#include "mp4-video.h"
#endif
#ifdef WUFFS_VIEWER_AVC
#include "../../ebml/viewer_select.h"
#include "../../ebml/matroska_avc_aac.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// AVC and HEVC share a NAL transport. The selected track chooses the decoder.
enum codec { CODEC_VP9, CODEC_AV1, CODEC_NAL };

// Decoder pictures hidden after the leading ones: an ascending list.
struct hidden_set {
  uint64_t* frames;
  size_t count;
};

static bool hidden_contains(const struct hidden_set* set, uint64_t frame) {
  size_t low = 0, high = set->count;
  while (low < high) {
    size_t middle = low + (high - low) / 2;
    if (set->frames[middle] == frame) return true;
    if (set->frames[middle] < frame) low = middle + 1;
    else high = middle;
  }
  return false;
}

// The hidden pictures numbered below frame.
static uint64_t hidden_below(const struct hidden_set* set, uint64_t frame) {
  size_t low = 0, high = set->count;
  while (low < high) {
    size_t middle = low + (high - low) / 2;
    if (set->frames[middle] < frame) low = middle + 1;
    else high = middle;
  }
  return low;
}

struct video_index {
  LONG references;
  // Only for ordered Matroska. chapters retains the unedited decoder
  // index, which raw borrows for codec-specific descriptions and restarts.
  struct chapter_video* chapters;
  struct video_index* raw;
  struct vp9_play_index* vp9;
  struct av1_play_index* av1;
#ifdef WUFFS_VIEWER_AVC
  struct avc_play_index* avc;
#endif
  // AV1 and VP9 from an edited MP4: the decoder index starts with this many
  // pictures from before the edit, decoded but never presented. Frame numbers
  // outside this file count presented pictures only, as the H.264 index does.
  uint64_t hidden;
  // AV1 and VP9 from an MP4 with samples marked discard: the numbers,
  // ascending and from hidden on, of further decoder pictures not presented.
  struct hidden_set discards;
};

// start receives the MP4 presentation start (mp4-video.h) of an AV1 or VP9
// track: pictures timed before it are hidden. Otherwise INT64_MIN. discards
// receives the pictures of its samples marked discard, also hidden.
static enum vp9_video_result detect(FILE* source, enum codec* codec, int64_t* start,
    struct hidden_set* discards, vp9_play_continue live, void* context, const char** detail) {
  *codec = CODEC_VP9;
  *start = INT64_MIN;
  *discards = (struct hidden_set){0};
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (mp4_audio_detect(source)) {
    if (live && !live(context)) return VP9_VIDEO_ERROR;
    const char* refusal = NULL;
    mp4_index* mp4 = mp4_index_open_checked(source, &refusal);
    if (!mp4) {
      *detail = refusal ? refusal : "Could not read the supported MP4 or M4A track index.";
      return VP9_VIDEO_ERROR;
    }
    // The first video track that a player decodes selects the codec.
    bool video = false, decodable = false;
    for (size_t i = 0; !decodable && i < mp4_index_track_count(mp4); ++i) {
      mp4_track_info track;
      if (!mp4_index_track(mp4, i, &track) || track.handler != MP4_TAG('v','i','d','e')) continue;
      video = true;
#ifdef WUFFS_VIEWER_AVC
      if (avc_play_supported_mp4(track.codec)) {
        *codec = CODEC_NAL;
        decodable = true;
      }
#endif
#ifdef WUFFS_VIEWER_MP4_VIDEO
      bool av1;
      if (mp4_video_supported(&track, &av1)) {
        *codec = av1 ? CODEC_AV1 : CODEC_VP9;
        *start = mp4_video_presentation_start(&track, mp4_index_timescale(mp4));
        if (!mp4_video_discarded(mp4, i, &discards->frames, &discards->count)) {
          mp4_index_free(mp4);
          *detail = "Could not read the MP4 video sample table.";
          return VP9_VIDEO_ERROR;
        }
        decodable = true;
      }
#endif
    }
    mp4_index_free(mp4);
    _fseeki64(source, 0, SEEK_SET);
    if (decodable) return VP9_VIDEO_COMPLETE;
    if (video) {
      *detail = "Unsupported video codec. Moonshot can play supported AAC audio from this MP4.";
      return VP9_VIDEO_UNSUPPORTED;
    }
    *detail = "No video track in this MP4.";
    return VP9_VIDEO_NO_TRACK;
  }
#endif
#ifdef WUFFS_VIEWER_AVC
  // Matroska AVC and HEVC compete with VP9 and AV1 under one selection rule.
  struct viewer_video_choice choice;
  enum vp9_video_result result = viewer_detect_video(source, &choice, live, context);
  if (result == VP9_VIDEO_COMPLETE) {
    if (choice.codec == VIEWER_VIDEO_AVC || choice.codec == VIEWER_VIDEO_HEVC) *codec = CODEC_NAL;
    if (choice.codec == VIEWER_VIDEO_AV1) *codec = CODEC_AV1;
    return result;
  }
  if (result == VP9_VIDEO_ERROR) {
    // Info or Tracks after the Clusters: only the AVC/HEVC reader follows the SeekHead.
    uint64_t track;
    const char* ignored;
    if (avc_play_matroska_track(source, &track, live, context, &ignored) == VP9_VIDEO_COMPLETE) {
      *codec = CODEC_NAL;
      return VP9_VIDEO_COMPLETE;
    }
  }
  if (result == VP9_VIDEO_NO_TRACK) *detail = "No enabled VP9, AV1, H.264 or HEVC track.";
  if (result == VP9_VIDEO_UNSUPPORTED) *detail = "Unsupported video codec. Moonshot plays VP9, AV1, H.264 and HEVC video.";
#else
  bool av1 = false;
  enum vp9_video_result result = viewer_detect_codec(source, &av1, live, context);
  if (av1) *codec = CODEC_AV1;
  if (result == VP9_VIDEO_NO_TRACK) *detail = "No enabled VP9 or AV1 track.";
  if (result == VP9_VIDEO_UNSUPPORTED) *detail = "Unsupported video codec. This build plays VP9 and AV1 video.";
#endif
  if (result == VP9_VIDEO_ERROR) *detail = "Cannot read a supported video track from this file.";
  return result;
}

static enum codec index_codec(const struct video_index* index) {
#ifdef WUFFS_VIEWER_AVC
  if (index->avc) return CODEC_NAL;
#endif
  return index->av1 ? CODEC_AV1 : CODEC_VP9;
}

void video_index_retain(struct video_index* index) {
  if (index) InterlockedIncrement(&index->references);
}

void video_index_release(struct video_index* index) {
  if (index && !InterlockedDecrement(&index->references)) {
    vp9_play_index_release(index->vp9);
    av1_play_index_release(index->av1);
#ifdef WUFFS_VIEWER_AVC
    avc_play_index_release(index->avc);
#endif
    chapter_video_close(index->chapters);
    free(index->discards.frames);
    free(index);
  }
}

bool video_index_is_av1(const struct video_index* index) {
  return index && (index->raw ? index->raw : index)->av1;
}

bool video_index_describe(const struct video_index* index, char* text, size_t capacity) {
  if (!index || !text || !capacity) return false;
  if (index->raw) index = index->raw;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_describe(index->avc, text, capacity);
#endif
    case CODEC_AV1: return capacity > 3 && snprintf(text, capacity, "AV1") == 3;
    default: return capacity > 3 && snprintf(text, capacity, "VP9") == 3;
  }
}

static bool decoder_timing(const struct video_index* index, struct vp9_video_timing* timing);
static bool decoder_frame_interval(const struct video_index* index, uint64_t frame,
    int64_t* pts, int64_t* end);

// Hide the leading decoder pictures timed before the presentation start.
static enum vp9_video_result hide_before(struct video_index* index, int64_t start,
                                         const char** detail) {
  struct vp9_video_timing timing;
  if (!decoder_timing(index, &timing)) {
    *detail = "Cannot read the video index timing.";
    return VP9_VIDEO_ERROR;
  }
  uint64_t hidden = 0;
  int64_t pts, end;
  while (start != INT64_MIN && hidden < timing.count &&
         decoder_frame_interval(index, hidden, &pts, &end) && pts < start) {
    ++hidden;
  }
  // Keep the discarded pictures after the leading ones that exist.
  struct hidden_set* set = &index->discards;
  size_t keep = 0;
  for (size_t i = 0; i < set->count; ++i) {
    if (set->frames[i] >= hidden && set->frames[i] < timing.count) set->frames[keep++] = set->frames[i];
  }
  set->count = keep;
  if (hidden + set->count >= timing.count) {
    *detail = "No video picture lies inside the MP4 edit.";
    return VP9_VIDEO_ERROR;
  }
  index->hidden = hidden;
  return VP9_VIDEO_COMPLETE;
}

// The decoder picture of presented picture frame.
static uint64_t decoder_frame(const struct video_index* index, uint64_t frame) {
  uint64_t d = frame + index->hidden;
  for (size_t i = 0; i < index->discards.count && index->discards.frames[i] <= d; ++i) ++d;
  return d;
}

// The presented picture of decoder picture d, which is not hidden.
static uint64_t presented_frame(const struct video_index* index, uint64_t d) {
  return d - index->hidden - hidden_below(&index->discards, d);
}

enum vp9_video_result video_build_index(FILE* source, struct video_index** out,
    vp9_play_continue live, void* context, const char** detail) {
  return video_build_bounded_index(source, out, UINT32_MAX, live, context, detail);
}

enum vp9_video_result video_build_bounded_index(FILE* source, struct video_index** out,
    uint32_t limit, vp9_play_continue live, void* context, const char** detail) {
  *out = NULL;
  if (!limit) {
    *detail = "Linked chapter video index limit exceeded.";
    return VP9_VIDEO_ERROR;
  }
  enum codec codec;
  int64_t start;
  struct hidden_set discards;
  enum vp9_video_result result = detect(source, &codec, &start, &discards, live, context, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  struct video_index* index = calloc(1, sizeof(*index));
  if (!index) {
    free(discards.frames);
    *detail = "Cannot allocate a video index.";
    return VP9_VIDEO_ERROR;
  }
  index->references = 1;
  index->discards = discards;
  switch (codec) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      result = avc_play_build_bounded_index(source, &index->avc, limit, live, context, detail);
      break;
#endif
    case CODEC_AV1:
      result = av1_play_build_index(source, &index->av1, live, context, detail);
      break;
    default:
      result = vp9_play_build_index(source, &index->vp9, live, context, detail);
      break;
  }
  if (result == VP9_VIDEO_COMPLETE && (start != INT64_MIN || discards.count)) {
    result = hide_before(index, start, detail);
  }
  if (result == VP9_VIDEO_COMPLETE && limit != UINT32_MAX) {
    // VP9 and AV1 independently cap temporary tables while scanning.
    // AVC also enforces this budget in its per-packet allocation path.
    struct vp9_video_timing timing;
    if (!video_index_timing(index, &timing) || timing.count > limit) {
      *detail = "Linked chapter video index limit exceeded.";
      result = VP9_VIDEO_ERROR;
    }
  }
  if (result == VP9_VIDEO_COMPLETE) *out = index;
  else video_index_release(index);
  return result;
}

enum vp9_video_result video_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue live, void* context, const char** detail) {
  enum codec codec;
  int64_t start;
  struct hidden_set discards;
  enum vp9_video_result result = detect(source, &codec, &start, &discards, live, context, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  free(discards.frames);
  if (start != INT64_MIN || discards.count) {
    // Only an index tells which decoded pictures the edit hides.
    struct video_index* index = NULL;
    result = video_build_index(source, &index, live, context, detail);
    if (result == VP9_VIDEO_COMPLETE && !video_index_timing(index, timing)) result = VP9_VIDEO_ERROR;
    video_index_release(index);
    return result;
  }
  switch (codec) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_scan_video(source, timing, live, context, detail);
#endif
    case CODEC_AV1: return av1_play_scan_video(source, timing, live, context, detail);
    default: return vp9_play_scan_video(source, timing, live, context, detail);
  }
}

enum vp9_video_result video_count_video(FILE* source, uint64_t* count,
    vp9_play_continue live, void* context, const char** detail) {
  struct vp9_video_timing timing = {0};
  enum vp9_video_result result = video_scan_video(source, &timing, live, context, detail);
  if (result == VP9_VIDEO_COMPLETE) *count = timing.count;
  return result;
}

static bool decoder_timing(const struct video_index* index, struct vp9_video_timing* timing) {
  if (!index) return false;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_timing(index->avc, timing);
#endif
    case CODEC_AV1: return av1_play_index_timing(index->av1, timing);
    default: return vp9_play_index_timing(index->vp9, timing);
  }
}

static bool decoder_frame_interval(const struct video_index* index, uint64_t frame,
    int64_t* pts, int64_t* end) {
  if (!index) return false;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_frame_interval(index->avc, frame, pts, end);
#endif
    case CODEC_AV1: return av1_play_index_frame_interval(index->av1, frame, pts, end);
    default: return vp9_play_index_frame_interval(index->vp9, frame, pts, end);
  }
}

static bool decoder_adjacent_keyframe(const struct video_index* index,
    uint64_t current_frame, bool next, uint64_t* frame) {
  if (!index) return false;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_adjacent_keyframe(index->avc, current_frame, next, frame);
#endif
    case CODEC_AV1: return av1_play_index_adjacent_keyframe(index->av1, current_frame, next, frame);
    default: return vp9_play_index_adjacent_keyframe(index->vp9, current_frame, next, frame);
  }
}

static bool decoder_frame_at_time(const struct video_index* index, int64_t pts, uint64_t* frame) {
  if (!index) return false;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_frame_at_time(index->avc, pts, frame);
#endif
    case CODEC_AV1: return av1_play_index_frame_at_time(index->av1, pts, frame);
    default: return vp9_play_index_frame_at_time(index->vp9, pts, frame);
  }
}

// The public accessors count presented pictures only.
bool video_index_timing(const struct video_index* index, struct vp9_video_timing* timing) {
  if (index && index->chapters) return chapter_timing(index->chapters, timing);
  if (!decoder_timing(index, timing)) return false;
  if (index->hidden || index->discards.count) {
    int64_t end;
    if (!decoder_frame_interval(index, decoder_frame(index, 0), &timing->first_pts_ns, &end)) return false;
    timing->count -= index->hidden + index->discards.count;
  }
  return true;
}

// A presented picture lasts until the next presented one: through the
// discarded pictures after it, which share its time.
bool video_index_frame_interval(const struct video_index* index, uint64_t frame,
    int64_t* pts, int64_t* end) {
  if (index && index->chapters) return chapter_interval(index->chapters, frame, pts, end);
  if (!index || frame >= UINT64_MAX - index->hidden - index->discards.count) return false;
  uint64_t d = decoder_frame(index, frame), last = d;
  int64_t ignored;
  while (hidden_contains(&index->discards, last + 1)) ++last;
  return decoder_frame_interval(index, d, pts, end) &&
         (last == d || decoder_frame_interval(index, last, &ignored, end));
}

// A keyframe before the edit is no navigation target, as in the H.264 index.
bool video_index_adjacent_keyframe(const struct video_index* index,
    uint64_t current_frame, bool next, uint64_t* frame) {
  uint64_t found;
  if (index && index->chapters) return chapter_adjacent_key(index->chapters, current_frame, next, frame);
  if (!index || current_frame >= UINT64_MAX - index->hidden - index->discards.count || !frame ||
      !decoder_adjacent_keyframe(index, decoder_frame(index, current_frame), next, &found)) {
    return false;
  }
  // A discarded keyframe is no navigation target either.
  while (hidden_contains(&index->discards, found)) {
    if (!decoder_adjacent_keyframe(index, found, next, &found)) return false;
  }
  if (found < index->hidden) return false;
  *frame = presented_frame(index, found);
  return true;
}

bool video_index_frame_at_time(const struct video_index* index, int64_t pts, uint64_t* frame) {
  uint64_t found;
  if (index && index->chapters) return chapter_frame_at(index->chapters, pts, frame);
  if (!index || !frame || !decoder_frame_at_time(index, pts, &found)) return false;
  // A discarded picture shares the time of the presented one before it.
  while (found > index->hidden && hidden_contains(&index->discards, found)) --found;
  *frame = found < index->hidden ? 0 : presented_frame(index, found);
  return true;
}

// Pass the presented pictures on, numbered from the first presented one. An
// indexed run knows the hidden decoder pictures by number. A run from the
// file start without an index knows them by time: they precede the rest.
struct presenter {
  vp9_play_display display;
  vp9_play_continue live;
  void* context;
  bool indexed;
  uint64_t hidden;
  int64_t start;
  uint64_t dropped;
  const struct hidden_set* discards;  // Hidden by number, indexed or not.
};

static bool present(void* opaque, const struct vp9_play_frame* frame) {
  struct presenter* p = opaque;
  bool discarded = p->discards && hidden_contains(p->discards, frame->index);
  if (discarded || (p->indexed ? frame->index < p->hidden : frame->timestamp_ns < p->start)) {
    ++p->dropped;
    return true;
  }
  struct vp9_play_frame shown = *frame;
  if (p->indexed) {
    shown.index -= p->hidden + (p->discards ? hidden_below(p->discards, frame->index) : 0);
  } else {
    shown.index -= p->dropped;
  }
  return p->display(p->context, &shown);
}

static bool presenter_live(void* opaque) {
  struct presenter* p = opaque;
  return !p->live || p->live(p->context);
}

// Route display, live and context through p when pictures may be hidden.
static void present_through(struct presenter* p, vp9_play_display* display,
    vp9_play_continue* live, void** context) {
  if ((p->indexed ? !p->hidden : p->start == INT64_MIN) && !(p->discards && p->discards->count)) return;
  p->display = *display;
  p->live = *live;
  p->context = *context;
  *display = present;
  *live = presenter_live;
  *context = p;
}

void video_reverse_cache_clear(video_reverse_cache* cache) {
  if (!cache) return;
  cache->chapter_source = 0;
  vp9_reverse_cache_clear(&cache->vp9);
  av1_reverse_cache_clear(&cache->av1);
#ifdef WUFFS_VIEWER_AVC
  avc_reverse_cache_clear(&cache->avc);
#endif
}

bool video_reverse_cache_active(const video_reverse_cache* cache) {
#ifdef WUFFS_VIEWER_AVC
  if (cache && cache->avc) return true;
#endif
  return cache && (cache->vp9 || cache->av1);
}

enum vp9_video_result video_webm_remember(FILE* source, unsigned threads,
    const struct video_index* index, uint64_t first, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  if (index && index->chapters) {
    return chapter_play_video(source, threads, index->chapters, first, CHAPTER_FORWARD, false,
                              cache, display, live, context, detail);
  }
  enum codec codec = index ? index_codec(index) : CODEC_VP9;
  struct presenter p = {.indexed = index != NULL, .hidden = index ? index->hidden : 0,
                        .start = INT64_MIN, .discards = index ? &index->discards : NULL};
  struct hidden_set discards = {0};
  if (!index) {
    enum vp9_video_result result = detect(source, &codec, &p.start, &discards, live, context, detail);
    if (result != VP9_VIDEO_COMPLETE) return result;
    p.discards = &discards;
  } else if (first >= UINT64_MAX - index->hidden - index->discards.count) {
    *detail = "Video seek is outside the presentation index.";
    return VP9_VIDEO_ERROR;
  } else {
    first = decoder_frame(index, first);
  }
  present_through(&p, &display, &live, &context);
  enum vp9_video_result result;
  switch (codec) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      result = avc_play_remember(source, threads, index ? index->avc : NULL, first,
          cache ? &cache->avc : NULL, display, live, context, detail);
      break;
#endif
    case CODEC_AV1:
      result = av1_play_webm_remember(source, threads, index ? index->av1 : NULL, first,
          cache ? &cache->av1 : NULL, display, live, context, detail);
      break;
    default:
      result = vp9_play_webm_remember(source, threads, index ? index->vp9 : NULL, first,
          cache ? &cache->vp9 : NULL, display, live, context, detail);
      break;
  }
  free(discards.frames);
  return result;
}

enum vp9_video_result video_webm_seek_for_reverse(FILE* source, unsigned threads,
    struct video_index* index, uint64_t first, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  if (index && index->chapters) {
    return chapter_play_video(source, threads, index->chapters, first, CHAPTER_PRIME_REVERSE, false,
                              cache, display, live, context, detail);
  }
  if (!index || !cache || first >= UINT64_MAX - index->hidden - index->discards.count) {
    *detail = "A prepared seek requires a video index and cache.";
    return VP9_VIDEO_ERROR;
  }
  struct presenter p = {.indexed = true, .hidden = index->hidden, .discards = &index->discards};
  first = decoder_frame(index, first);
  present_through(&p, &display, &live, &context);
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      return avc_play_seek_for_reverse(source, threads, index->avc, first, &cache->avc,
          display, live, context, detail);
#endif
    case CODEC_AV1:
      return av1_play_webm_seek_for_reverse(source, threads, index->av1, first, &cache->av1,
          display, live, context, detail);
    default:
      return vp9_play_webm_seek_for_reverse(source, threads, index->vp9, first, &cache->vp9,
          display, live, context, detail);
  }
}

enum vp9_video_result video_webm_reverse_cached(FILE* source, unsigned threads,
    const struct video_index* index, uint64_t first, bool loop, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  if (index && index->chapters) {
    return chapter_play_video(source, threads, index->chapters, first, CHAPTER_REVERSE, loop,
                              cache, display, live, context, detail);
  }
  if (!index || !cache || first >= UINT64_MAX - index->hidden - index->discards.count) {
    *detail = "Reverse playback requires a video index and cache.";
    return VP9_VIDEO_ERROR;
  }
  struct presenter p = {.indexed = true, .hidden = index->hidden, .discards = &index->discards};
  first = decoder_frame(index, first);
  present_through(&p, &display, &live, &context);
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      return avc_play_reverse_cached(source, threads, index->avc, first, loop, &cache->avc,
          display, live, context, detail);
#endif
    case CODEC_AV1:
      return av1_play_webm_reverse_cached(source, threads, index->av1, first, loop, &cache->av1,
          display, live, context, detail);
    default:
      return vp9_play_webm_reverse_cached(source, threads, index->vp9, first, loop, &cache->vp9,
          display, live, context, detail);
  }
}

// ---------------- Seeking by time before the index exists

#include "video-file.h"
#include "../../ebml/matroska_cluster_seek.h"

struct video_seek_table {
  LONG references;
  struct video_file_stamp stamp;
  uint64_t scale;
  SRWLOCK lock;
  struct matroska_cluster_map* clusters;
  bool unavailable;
#ifdef WUFFS_VIEWER_AVC
  struct avc_cue_table* avc;
#endif
  // VP9 and AV1: the track's Cues by time.
  bool av1;
  struct viewer_cue* cues;
  size_t cue_count, cue_capacity;
  uint64_t track;
  int64_t first_pts;
  int64_t end_pts;
};

static bool matroska_file(FILE* source) {
  if (_fseeki64(source, 0, SEEK_SET)) return false;
  bool found = viewer_read_ebml_prefix(source);
  return !_fseeki64(source, 0, SEEK_SET) && found;
}

const char* video_probe_program(FILE* file, const wchar_t* path,
                                const struct matroska_chapter_data* metadata,
                                vp9_play_continue live, void* context,
                                struct matroska_program** out, struct matroska_roster** roster) {
  if (!file || !out || !roster) return "Missing chapter input.";
  *out = NULL;
  *roster = NULL;
  if (_fseeki64(file, 0, SEEK_SET)) return "Cannot rewind the chapter input.";
  bool matroska = viewer_read_ebml_prefix(file);
  if (ferror(file) || _fseeki64(file, 0, SEEK_SET)) return "Cannot read the chapter input.";
  if (!matroska) return NULL;
  if (!metadata) return matroska_resolve_program(file, path, live, context, out, roster);
  const char* error = matroska_resolve_metadata(file, path, metadata, live, context, out, roster);
  // A roster already required this complete check on the pinned root
  // before discovering siblings. A single-source edit needs it here.
  if (error || !*out || *roster) return error;
  // Guard against late conflicting copies before allowing any output.
  struct matroska_chapter_data check = {0};
  bool same = matroska_probe_chapters(file, &check, live, context) && check.bytes &&
      check.size == metadata->size && !memcmp(check.bytes, metadata->bytes, check.size) &&
      !memcmp(check.uuid, metadata->uuid, sizeof check.uuid);
  free(check.bytes);
  if (_fseeki64(file, 0, SEEK_SET) || !same) {
    free(*out);
    *out = NULL;
    return "Inconsistent ordered chapter metadata.";
  }
  return NULL;
}

const char* video_apply_program(struct video_index** index, struct matroska_program** program,
                                struct matroska_roster* roster, const struct audio_choices* choices,
                                vp9_play_continue live, void* context) {
  if (!index || !*index || (*index)->chapters || !program || !*program) {
    return "Ordered playback requires a source video index.";
  }
  struct video_index* wrapper = calloc(1, sizeof *wrapper);
  if (!wrapper) return "Allocating a chapter presentation failed.";
  const char* error = chapter_video_open(*program, *index, roster, choices, live, context, &wrapper->chapters);
  if (error) {
    free(wrapper);
    return error;
  }
  wrapper->references = 1;
  wrapper->raw = *index;  // Borrow the retained reference in chapters.
  video_index_release(*index);
  *index = wrapper;
  *program = NULL;
  return NULL;
}

const struct chapter_video* video_index_chapters(const struct video_index* index) {
  return index ? index->chapters : NULL;
}

struct matroska_roster* video_index_roster(const struct video_index* index) {
  return index ? chapter_roster(index->chapters) : NULL;
}

const struct matroska_program* video_index_program(const struct video_index* index) {
  return index ? chapter_program(index->chapters) : NULL;
}

static bool add_cue(void* opaque, const struct matroska_cue* cue) {
  struct video_seek_table* t = opaque;
  if (cue->track != t->track || cue->time_ns > (uint64_t)INT64_MAX || !cue->cluster_offset) {
    return true;
  }
  if (t->cue_count == t->cue_capacity) {
    size_t n = t->cue_capacity ? t->cue_capacity * 2 : 1024;
    struct viewer_cue* grown = n <= (1u << 22) ? realloc(t->cues, n * sizeof(*grown)) : NULL;
    if (!grown) return false;
    t->cues = grown;
    t->cue_capacity = n;
  }
  t->cues[t->cue_count++] = (struct viewer_cue){(int64_t)cue->time_ns, cue->cluster_offset};
  return true;
}

static bool any_track(void* opaque, const struct matroska_codec_track* track) {
  (void)opaque, (void)track;
  return true;
}

static int compare_cue(const void* a, const void* b) {
  const struct viewer_cue* x = a;
  const struct viewer_cue* y = b;
  if (x->time_ns != y->time_ns) return x->time_ns < y->time_ns ? -1 : 1;
  return (x->cluster > y->cluster) - (x->cluster < y->cluster);
}

// The VP9 or AV1 track's Cues, read by the Matroska scanner (its SeekHead
// and Cues support), and the Duration.
static struct video_seek_table* vp9_seek_table(FILE* source, bool av1, vp9_play_continue live,
                                               void* context) {
  struct video_seek_table* t = calloc(1, sizeof(*t));
  if (!t) return NULL;
  t->references = 1;
  t->end_pts = INT64_MIN;
  double duration = -1;
  uint64_t scale = 1000000;
  t->av1 = av1;
  bool okay = av1 ? av1_play_seek_probe(source, &t->track, &t->first_pts, live, context)
                  : vp9_play_seek_probe(source, &t->track, &t->first_pts, live, context);
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  struct matroska_scan_options options = {.chunk_size = 64 * 1024, .metadata_only = true,
      .on_cue = add_cue, .any_track_cues = true, .map_all = true, .map_disabled = true,
      .read_budget = &budget, .read_live = live, .read_context = context,
      .map_vorbis = true,  // Also accepts the webm DocType.
      .info_duration = &duration, .timestamp_scale = &scale};
  okay = okay && !_fseeki64(source, 0, SEEK_SET) &&
         matroska_scan_with_options(source, &options, t, any_track, NULL) && scale &&
         file_stamp(source, &t->stamp);
  _fseeki64(source, 0, SEEK_SET);
  if (!okay) {
    free(t->cues);
    free(t);
    return NULL;
  }
  InitializeSRWLock(&t->lock);
  t->scale = scale;
  if (t->cue_count > 1) qsort(t->cues, t->cue_count, sizeof(*t->cues), compare_cue);
  if (duration > 0 && duration * (double)scale < 9.2e18) t->end_pts = (int64_t)(duration * (double)scale);
  return t;
}

struct video_seek_table* video_seek_prepare(FILE* source, vp9_play_continue live, void* context) {
#ifdef WUFFS_VIEWER_AVC
  enum codec codec;
  int64_t start;
  struct hidden_set discards;
  const char* detail = NULL;
  if (detect(source, &codec, &start, &discards, live, context, &detail) != VP9_VIDEO_COMPLETE) {
    return NULL;
  }
  free(discards.frames);
  _fseeki64(source, 0, SEEK_SET);
  if (start != INT64_MIN || discards.count) return NULL;
  // Matroska only: an MP4 index comes from its sample tables at once.
  if (codec == CODEC_VP9 || codec == CODEC_AV1) {
    return matroska_file(source) ? vp9_seek_table(source, codec == CODEC_AV1, live, context) : NULL;
  }
  // Edit lists, which hide pictures, are MP4 alone.
  struct avc_cue_table* avc = NULL;
  uint64_t scale = 0;
  bool hevc = false;
  if (codec != CODEC_NAL || start != INT64_MIN || discards.count ||
      avc_play_cue_table(source, &avc, &scale, &hevc, live, context, &detail) != VP9_VIDEO_COMPLETE) {
    _fseeki64(source, 0, SEEK_SET);
    return NULL;
  }
  struct video_seek_table* table = calloc(1, sizeof(*table));
  if (!table || !file_stamp(source, &table->stamp)) {
    avc_cue_table_release(avc);
    free(table);
    return NULL;
  }
  InitializeSRWLock(&table->lock);
  table->scale = scale;
  table->references = 1;
  table->avc = avc;
  if (hevc) {
    // The count worker is already about to walk the entire file. Find
    // structural Cluster boundaries first, off the decode worker. Large
    // HDD-backed files can take more than an interactive seek's deadline.
    // The map still has hard read, header and allocation limits. Never
    // publish a partial walk or substitute positions claimed by Cues.
    table->clusters = matroska_hevc_cluster_map_read(source, scale, live, context);
    table->unavailable = !table->clusters;
    if ((live && !live(context)) || !same_file(source, &table->stamp) ||
        _fseeki64(source, 0, SEEK_SET)) {
      video_seek_release(table);
      return NULL;
    }
  }
  return table;
#else
  (void)source, (void)live, (void)context;
  return NULL;
#endif
}

void video_seek_retain(struct video_seek_table* table) {
  if (table) InterlockedIncrement(&table->references);
}

void video_seek_release(struct video_seek_table* table) {
  if (!table || InterlockedDecrement(&table->references)) return;
#ifdef WUFFS_VIEWER_AVC
  avc_cue_table_release(table->avc);
#endif
  free(table->cues);
  free(table->clusters);
  free(table);
}

bool video_seek_adjacent_cue(const struct video_seek_table* table, int64_t pts, bool next,
                             int64_t* time_ns) {
  if (!table || !time_ns) return false;
#ifdef WUFFS_VIEWER_AVC
  if (table->avc) return avc_cue_table_adjacent(table->avc, pts, next, time_ns);
#endif
  bool found = false;
  for (size_t i = 0; i < table->cue_count; ++i) {
    int64_t t = table->cues[i].time_ns;
    if (next ? t > pts && (!found || t < *time_ns) : t < pts && (!found || t > *time_ns)) {
      *time_ns = t;
      found = true;
    }
  }
  return found;
}

void video_seek_span(const struct video_seek_table* table, int64_t* first_pts, int64_t* end_pts) {
  *first_pts = 0;
  *end_pts = INT64_MIN;
#ifdef WUFFS_VIEWER_AVC
  if (table && table->avc) avc_cue_table_span(table->avc, first_pts, end_pts);
#endif
  if (table && table->track) *first_pts = table->first_pts, *end_pts = table->end_pts;
}

bool video_index_restart_held(const struct video_index* index, FILE* source, int64_t time_ns,
                              bool* held) {
#ifdef WUFFS_VIEWER_AVC
  if (index && index->chapters) {
    // A linked occurrence has no meaningful byte offset in the root file.
    if (video_index_roster(index) ||
        !matroska_lookup_time(video_index_program(index), time_ns, &time_ns)) return false;
    index = index->raw;
  }
  if (index && index_codec(index) == CODEC_NAL) {
    return avc_play_index_long_term_held(index->avc, source, time_ns, held);
  }
#endif
  (void)index, (void)source, (void)time_ns, (void)held;
  return false;
}

bool video_index_restart_offset(const struct video_index* index, int64_t time_ns,
                                uint64_t* offset) {
  if (!index) return false;
  if (index->chapters) {
    // A linked occurrence has no meaningful byte offset in the root file.
    if (video_index_roster(index) ||
        !matroska_lookup_time(video_index_program(index), time_ns, &time_ns)) return false;
    index = index->raw;
  }
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_restart_offset(index->avc, time_ns, offset);
#endif
    case CODEC_VP9: return vp9_play_index_restart_offset(index->vp9, time_ns, offset);
    case CODEC_AV1: return av1_play_index_restart_offset(index->av1, time_ns, offset);
    default: return false;
  }
}

struct directory_job {
  vp9_play_continue live;
  void* context;
  ULONGLONG start;
  bool cancelled;
};

static bool directory_live(void* opaque) {
  struct directory_job* job = opaque;
  job->cancelled = job->live && !job->live(job->context);
  return !job->cancelled && GetTickCount64() - job->start < 500;
}

// Build lazily if the count worker did not prepare a map. SeekHead and
// Cue positions are untrusted: even a plausible Cluster at a claimed byte
// position can be embedded inside a packet. Keep authored Cue *times* for
// key navigation, but only jump to structural Segment-child boundaries.
static const struct matroska_cluster_map* directory(FILE* source, struct video_seek_table* t,
                                                    vp9_play_continue live, void* context) {
  if (!t || (live && !live(context)) || !same_file(source, &t->stamp) ||
      !TryAcquireSRWLockExclusive(&t->lock)) return NULL;
  if (!t->clusters && !t->unavailable) {
    struct directory_job job = {live, context, GetTickCount64(), false};
    t->clusters = matroska_cluster_map_read(source, t->scale, directory_live, &job);
    // Let a superseding generation retry a cancelled walk. Never repeat a
    // walk that exceeded a resource limit or found unsuitable structure.
    t->unavailable = !t->clusters && !job.cancelled;
    if (t->clusters && !same_file(source, &t->stamp)) {
      free(t->clusters);
      t->clusters = NULL;
      t->unavailable = true;
    }
  }
  const struct matroska_cluster_map* map = t->clusters;
  ReleaseSRWLockExclusive(&t->lock);
  return map;
}

enum { SEEK_WINDOWS = 9 };

// Bisect the verified timestamps, then widen backwards geometrically.
// The codec still checks block PTS, keyframes, reorder and dependencies.
// A zero offset is the only permission to plan from the start of the file.
static size_t seek_windows(const struct matroska_cluster_map* map, int64_t time_ns,
                           struct viewer_cue* windows, uint64_t* through) {
  *through = 0;
  size_t lo = 0, hi = map->count;
  if (map->unordered) {
    // Cluster timestamps can run backwards across track boundaries.
    // Keep file order. Start before the first crossing and require the
    // planner to include every later overlapping Cluster before counting
    // the two following sync points. Never trust a Cue's byte position.
    while (lo < hi && map->entries[lo].time_ns <= time_ns) ++lo;
    for (size_t i = hi; i > lo; --i) {
      if (map->entries[i - 1].time_ns <= time_ns) {
        *through = map->entries[i - 1].offset;
        break;
      }
    }
  } else {
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (map->entries[mid].time_ns <= time_ns) lo = mid + 1;
      else hi = mid;
    }
  }
  size_t at = lo ? lo - 1 : 0, count = 0;
  for (size_t back = 0; count < SEEK_WINDOWS; back = back ? back * 2 : 1) {
    size_t pos = back < at ? at - back : 0;
    const struct matroska_cluster_entry* entry = &map->entries[pos];
    uint64_t last = *through ? *through : map->entries[at].offset;
    if (last - entry->offset > VIEWER_SEEK_PLAN_BYTES) break;
    windows[SEEK_WINDOWS - ++count] =
        (struct viewer_cue){pos ? entry->time_ns : INT64_MIN, pos ? entry->offset : 0};
    if (!pos) break;
  }
  return count;
}

enum vp9_video_result video_seek_time(FILE* source, unsigned threads,
    struct video_seek_table* table, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue live,
    void* context, const char** detail) {
  const struct matroska_cluster_map* map = directory(source, table, live, context);
  if (!map || (live && !live(context))) {
    *detail = "This seek needs the video index.";
    return VP9_VIDEO_ERROR;
  }
  struct viewer_cue windows[SEEK_WINDOWS];
  uint64_t through = 0;
  size_t count = seek_windows(map, time_ns, windows, &through);
  const struct viewer_cue* starts = windows + SEEK_WINDOWS - count;
  if (table->av1) {
    return av1_play_seek_time(source, threads, starts, count, time_ns,
                              number_base, info, display, live, context, detail);
  }
  if (table->track) {
    return vp9_play_seek_time(source, threads, starts, count, time_ns,
                              number_base, info, display, live, context, detail);
  }
#ifdef WUFFS_VIEWER_AVC
  if (table && table->avc) {
    return avc_play_seek_time(source, threads, table->avc, starts, count, through, time_ns,
                              number_base, info, display, live, context, detail);
  }
#endif
  (void)source, (void)threads, (void)time_ns, (void)number_base, (void)display, (void)live;
  (void)context;
  *detail = "This file has no seek table.";
  return VP9_VIDEO_ERROR;
}
