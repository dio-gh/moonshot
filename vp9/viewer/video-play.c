// The UI owns one regular file per open. Each worker detects the selected
// video track on its own handle. Indexed seeks reuse the codec carried by
// that index. There is deliberately no process-global "current decoder".
#include "video-play.h"
#include "player-stage.h"
#include "moon-trace.h"
#include "chapter-play.h"
#include "media-prefix.h"
#ifdef WUFFS_VIEWER_IVF
#include "../../ivf/ivf.h"
#endif
#ifdef WUFFS_VIEWER_TS
#include "../../classic/transport.h"
#endif
#ifdef WUFFS_VIEWER_FLV
#include "../../classic/flv.h"
#endif
#ifdef WUFFS_VIEWER_CLASSIC
#include "../../classic/play.h"
#include "../../avi/avi.h"
#endif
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
#ifdef WUFFS_VIEWER_AV2
#include "av2-play.h"
#endif
enum codec { CODEC_VP9, CODEC_AV1, CODEC_NAL, CODEC_CLASSIC, CODEC_AV2 };

struct selected_video {
  enum codec codec;
#ifdef WUFFS_VIEWER_AV2
  struct av2_selection av2;
#endif
};

#ifdef WUFFS_VIEWER_CLASSIC
static classic_extract_fn* classic_source(FILE* file) {
#ifdef WUFFS_VIEWER_IVF
  if (ivf_probe(file, NULL) == IVF_CLASSIC) return ivf_classic;
#endif
  if (avi_source(file)) return classic_avi_extract;
  if (mp4_video_source(file)) return classic_iso_extract;
#ifdef WUFFS_VIEWER_FLV
  if (classic_flv_source(file)) return classic_flv_extract;
#endif
#ifdef WUFFS_VIEWER_BINK
  if (classic_bink_source(file)) return classic_bink_extract;
#endif
#ifdef WUFFS_VIEWER_REAL
  if (classic_real_source(file)) return classic_real_extract;
#endif
#ifdef WUFFS_VIEWER_ASF
  if (classic_asf_source(file)) return classic_asf_extract;
#endif
#ifdef WUFFS_VIEWER_PS
  if (classic_program_source(file)) return classic_program_extract;
#ifdef WUFFS_VIEWER_TS
  if (classic_transport_mpeg_source(file)) return classic_program_extract;
#endif
#endif
  return classic_mkv_extract;
}
#endif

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
#ifdef WUFFS_VIEWER_AV2
  struct av2_carrier* av2;
#endif
#ifdef WUFFS_VIEWER_CLASSIC
  struct classic_index* classic;
#endif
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

#ifdef WUFFS_VIEWER_MP4_AUDIO
static bool iso_codec(const mp4_track_info* track, enum codec* codec) {
#ifdef WUFFS_VIEWER_AV2
  if (track->codec == MP4_TAG('a','v','0','2') || track->codec == MP4_TAG('a','u','0','2')) {
    *codec = CODEC_AV2;
    return true;
  }
#endif
#ifdef WUFFS_VIEWER_CLASSIC
  if (classic_iso_codec(track)) {
    *codec = CODEC_CLASSIC;
    return true;
  }
#endif
#ifdef WUFFS_VIEWER_AVC
  if (avc_play_supported_mp4(track->codec)) {
    *codec = CODEC_NAL;
    return true;
  }
#endif
#ifdef WUFFS_VIEWER_MP4_VIDEO
  bool av1;
  if (mp4_video_supported(track, &av1)) {
    *codec = av1 ? CODEC_AV1 : CODEC_VP9;
    return true;
  }
#endif
  (void)track;
  (void)codec;
  return false;
}

bool video_iso_supported(const mp4_track_info* track) {
  enum codec codec;
  return track && track->handler == MP4_TAG('v','i','d','e') && iso_codec(track, &codec);
}
#endif

// start receives the MP4 presentation start (mp4-video.h) of an AV1 or VP9
// track: pictures timed before it are hidden. Otherwise INT64_MIN. discards
// receives the pictures of its samples marked discard, also hidden.
static enum vp9_video_result detect(FILE* source, struct selected_video* selection, int64_t* start,
    struct hidden_set* discards, vp9_play_continue live, void* context, const char** detail) {
  *selection = (struct selected_video){0};
#if defined(VIEWER_VIDEO_TRACKS) && defined(WUFFS_VIEWER_AV2)
  selection->av2.view = viewer_video_request().view;
#endif
  enum codec* codec = &selection->codec;
  *start = INT64_MIN;
  *discards = (struct hidden_set){0};
#ifdef WUFFS_VIEWER_IVF
  switch (ivf_probe(source, detail)) {
    case IVF_INVALID: return VP9_VIDEO_ERROR;
    case IVF_UNKNOWN: return VP9_VIDEO_UNSUPPORTED;
    case IVF_AV2:
      selection->av2.kind = AV2_IVF;
      *codec = CODEC_AV2;
      return VP9_VIDEO_COMPLETE;
    case IVF_AV1: *codec = CODEC_AV1; return VP9_VIDEO_COMPLETE;
    case IVF_VP9: *codec = CODEC_VP9; return VP9_VIDEO_COMPLETE;
    case IVF_H264:
    case IVF_HEVC: *codec = CODEC_NAL; return VP9_VIDEO_COMPLETE;
    case IVF_CLASSIC: *codec = CODEC_CLASSIC; return VP9_VIDEO_COMPLETE;
    case IVF_NONE: break;
  }
#endif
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
      if (!viewer_video_accept(track.id) || !iso_codec(&track, codec)) continue;
      decodable = true;
      MS_TRACE(VIDEO_ISO_TRACK, track.id, track.codec, track.timescale, track.descriptions);
#ifdef WUFFS_VIEWER_AV2
      if (*codec == CODEC_AV2) {
        selection->av2.kind = AV2_ISO;
        selection->av2.track = track.id;
      }
#endif
#ifdef WUFFS_VIEWER_MP4_VIDEO
      if (*codec == CODEC_AV1 || *codec == CODEC_VP9) {
        *start = mp4_video_presentation_start(&track, mp4_index_timescale(mp4));
        if (!mp4_video_discarded(mp4, i, &discards->frames, &discards->count)) {
          mp4_index_free(mp4);
          *detail = "Could not read the MP4 video sample table.";
          return VP9_VIDEO_ERROR;
        }
      }
#endif
    }
    mp4_index_free(mp4);
    _fseeki64(source, 0, SEEK_SET);
    if (decodable) return VP9_VIDEO_COMPLETE;
    if (video) {
      *detail = "Unsupported video codec. Supported audio tracks in this MP4 can still play.";
      return VP9_VIDEO_UNSUPPORTED;
    }
    *detail = "No video track in this MP4.";
    return VP9_VIDEO_NO_TRACK;
  }
#endif
#ifdef WUFFS_VIEWER_CLASSIC
#ifdef WUFFS_VIEWER_FLV
  if (classic_flv_source(source)) {
#ifdef WUFFS_VIEWER_AVC
    *codec = classic_flv_avc(source) ? CODEC_NAL : CODEC_CLASSIC;
#else
    *codec = CODEC_CLASSIC;
#endif
    return VP9_VIDEO_COMPLETE;
  }
#endif
  if (avi_source(source)
#ifdef WUFFS_VIEWER_BINK
      || classic_bink_source(source)
#endif
#ifdef WUFFS_VIEWER_REAL
      || classic_real_source(source)
#endif
#ifdef WUFFS_VIEWER_ASF
      || classic_asf_source(source)
#endif
#ifdef WUFFS_VIEWER_PS
      || classic_program_source(source)
#ifdef WUFFS_VIEWER_TS
      || classic_transport_mpeg_source(source)
#endif
#endif
  ) {
    *codec = CODEC_CLASSIC;
    return VP9_VIDEO_COMPLETE;
  }
#endif
#ifdef WUFFS_VIEWER_AVC
  if (avc_play_program_source(source)
#ifdef WUFFS_VIEWER_TS
      || classic_transport_source(source)
#endif
  ) {
    *codec = CODEC_NAL;
    return VP9_VIDEO_COMPLETE;
  }
#ifdef WUFFS_VIEWER_AV2
  {
    enum av2_carrier_kind av2 = av2_carrier_probe(source);
    if (av2 != AV2_NONE) {
      *codec = CODEC_AV2;
      selection->av2.kind = av2;
      return VP9_VIDEO_COMPLETE;
    }
  }
#endif
  // Matroska video tracks compete under one selection rule.
  struct viewer_video_choice choice;
  enum vp9_video_result result = viewer_detect_video(source, &choice, live, context);
  if (result == VP9_VIDEO_COMPLETE) {
    MS_TRACE(VIDEO_MKV_TRACK, choice.track, choice.codec, 0, 0);
    if (choice.codec == VIEWER_VIDEO_AVC || choice.codec == VIEWER_VIDEO_HEVC) *codec = CODEC_NAL;
    if (choice.codec == VIEWER_VIDEO_AV1) *codec = CODEC_AV1;
#ifdef WUFFS_VIEWER_AV2
    if (choice.codec == VIEWER_VIDEO_AV2) {
      *codec = CODEC_AV2;
      selection->av2.kind = AV2_MKV;
      selection->av2.track = choice.track;
    }
#endif
#ifdef WUFFS_VIEWER_CLASSIC
    if (choice.codec == VIEWER_VIDEO_CLASSIC) *codec = CODEC_CLASSIC;
#endif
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
#ifdef WUFFS_VIEWER_CLASSIC
  if (result == VP9_VIDEO_NO_TRACK) *detail = "No enabled video track.";
  if (result == VP9_VIDEO_UNSUPPORTED) *detail = "Unsupported video codec. Supported audio tracks can still play.";
#else
  if (result == VP9_VIDEO_NO_TRACK) *detail = "No enabled VP9, AV1, H.264 or HEVC track.";
  if (result == VP9_VIDEO_UNSUPPORTED) *detail = "Unsupported video codec. Moonshot plays VP9, AV1, H.264 and HEVC video.";
#endif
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
#ifdef WUFFS_VIEWER_AV2
  if (index->av2) return CODEC_AV2;
#endif
#ifdef WUFFS_VIEWER_CLASSIC
  if (index->classic) return CODEC_CLASSIC;
#endif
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
#ifdef WUFFS_VIEWER_AV2
    av2_carrier_free(index->av2);
#endif
#ifdef WUFFS_VIEWER_CLASSIC
    classic_index_release(index->classic);
#endif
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

bool video_index_is_av2(const struct video_index* index) {
#ifdef WUFFS_VIEWER_AV2
  return index && (index->raw ? index->raw : index)->av2;
#else
  (void)index;
  return false;
#endif
}

struct video_views video_index_views(const struct video_index* index) {
  struct video_views views = {0};
#ifdef WUFFS_VIEWER_AV2
  if (index && index->av2) {
    const struct av2_carrier* carrier = index->av2;
    views.count = carrier->views;
    views.selected = carrier->view;
    if (carrier->view_type == 1) views.name = L"Center";
    if (carrier->view_type == 2) views.name = L"Left";
    if (carrier->view_type == 3) views.name = L"Right";
  }
#else
  (void)index;
#endif
  return views;
}

bool video_index_nal_preview(const struct video_index* index) {
#ifdef WUFFS_VIEWER_AVC
  return index && index->avc && !index->chapters;
#else
  (void)index;
  return false;
#endif
}

bool video_index_fast_preview(const struct video_index* index) {
  if (!index) return false;
  if (index->raw) index = index->raw;
#ifdef WUFFS_VIEWER_CLASSIC
  if (index->classic) return true;
#endif
#ifdef WUFFS_VIEWER_AVC
  if (index->avc) return avc_play_index_is_h264(index->avc);
#endif
  return index->vp9 != NULL;
}

bool video_index_describe(const struct video_index* index, char* text, size_t capacity) {
  if (!index || !text || !capacity) return false;
  if (index->raw) index = index->raw;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC: return classic_index_describe(index->classic, text, capacity);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_describe(index->avc, text, capacity);
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2: return av2_play_describe(index->av2, text, capacity);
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
  // Discard i precedes presented ordinal d iff its decoder ordinal is at
  // most d+i. This predicate is a prefix even for runs of adjacent drops.
  size_t lo = 0, hi = index->discards.count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (index->discards.frames[mid] <= d + mid) lo = mid + 1;
    else hi = mid;
  }
  return d + lo;
}

// The presented picture of decoder picture d, which is not hidden.
static uint64_t presented_frame(const struct video_index* index, uint64_t d) {
  return d - index->hidden - hidden_below(&index->discards, d);
}

enum vp9_video_result video_build_index(FILE* source, struct video_index** out,
    vp9_play_continue live, void* context, const char** detail) {
  return video_build_bounded_index(source, out, UINT32_MAX, live, context, detail);
}

static enum vp9_video_result build_index(FILE* source, struct video_index** out,
    uint32_t limit, vp9_play_continue live, void* context, const char** detail,
    struct video_seek_table* progress) {
  (void)progress;
  MS_TRACE(VIDEO_INDEX, limit, progress != NULL, 0, 0);
  MOONSHOT_STAGE(80, limit, 0, 0, 0, 0);
  *out = NULL;
  if (!limit) {
    *detail = "Linked chapter video index limit exceeded.";
    return VP9_VIDEO_ERROR;
  }
  struct selected_video selection;
  int64_t start;
  struct hidden_set discards;
  enum vp9_video_result result = detect(source, &selection, &start, &discards, live, context, detail);
  enum codec codec = selection.codec;
  MS_TRACE(VIDEO_DETECT, result, codec, start, discards.count);
  MOONSHOT_STAGE(81, result, codec, limit, 0, 0);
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
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC:
      result = classic_index_observe(source, classic_source(source), &index->classic,
                                     limit, live, context, detail,
                                     progress ? video_seek_progress : NULL, progress);
      break;
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      result = avc_play_build_bounded_index(source, &index->avc, limit, live, context, detail,
                                            progress ? video_seek_progress : NULL, progress);
      break;
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2:
      result = av2_play_index(source, selection.av2, &index->av2, live, context, detail);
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
  MS_TRACE(VIDEO_INDEX_END, result, codec, limit, 0);
  MOONSHOT_STAGE(82, result, codec, limit, 0, 0);
  return result;
}

enum vp9_video_result video_build_bounded_index(FILE* source, struct video_index** out,
    uint32_t limit, vp9_play_continue live, void* context, const char** detail) {
  return build_index(source, out, limit, live, context, detail, NULL);
}

enum vp9_video_result video_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue live, void* context, const char** detail) {
  struct selected_video selection;
  int64_t start;
  struct hidden_set discards;
  enum vp9_video_result result = detect(source, &selection, &start, &discards, live, context, detail);
  enum codec codec = selection.codec;
  if (result != VP9_VIDEO_COMPLETE) return result;
  free(discards.frames);
  if (start != INT64_MIN || discards.count || codec == CODEC_CLASSIC || codec == CODEC_AV2) {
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
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC: return classic_index_timing(index->classic, timing);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_timing(index->avc, timing);
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2: return av2_play_timing(index->av2, timing);
#endif
    case CODEC_AV1: return av1_play_index_timing(index->av1, timing);
    default: return vp9_play_index_timing(index->vp9, timing);
  }
}

static bool decoder_frame_interval(const struct video_index* index, uint64_t frame,
    int64_t* pts, int64_t* end) {
  if (!index) return false;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC: return classic_index_frame_interval(index->classic, frame, pts, end);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_frame_interval(index->avc, frame, pts, end);
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2: return av2_play_interval(index->av2, frame, pts, end);
#endif
    case CODEC_AV1: return av1_play_index_frame_interval(index->av1, frame, pts, end);
    default: return vp9_play_index_frame_interval(index->vp9, frame, pts, end);
  }
}

static bool decoder_adjacent_keyframe(const struct video_index* index,
    uint64_t current_frame, bool next, uint64_t* frame) {
  if (!index) return false;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC: return classic_index_adjacent_keyframe(index->classic, current_frame, next, frame);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_adjacent_keyframe(index->avc, current_frame, next, frame);
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2: return av2_play_key(index->av2, current_frame, next, frame);
#endif
    case CODEC_AV1: return av1_play_index_adjacent_keyframe(index->av1, current_frame, next, frame);
    default: return vp9_play_index_adjacent_keyframe(index->vp9, current_frame, next, frame);
  }
}

static bool decoder_frame_at_time(const struct video_index* index, int64_t pts, uint64_t* frame) {
  if (!index) return false;
  switch (index_codec(index)) {
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC: return classic_index_frame_at_time(index->classic, pts, frame);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_frame_at_time(index->avc, pts, frame);
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2: return av2_play_at(index->av2, pts, frame);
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
  if (index->discards.count) last = decoder_frame(index, frame + 1) - 1;
  return decoder_frame_interval(index, d, pts, end) &&
         (last == d || decoder_frame_interval(index, last, &ignored, end));
}

bool video_index_prefers_restart(const struct video_index* index, uint64_t position,
                                 uint64_t target) {
#ifdef WUFFS_VIEWER_AVC
  return index && !index->chapters && !index->hidden && !index->discards.count &&
         avc_play_index_prefers_restart(index->avc, position, target);
#else
  (void)index;
  (void)position;
  (void)target;
  return false;
#endif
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
  if (found <= index->hidden) {
    *frame = 0;
  } else {
    // Include the picture itself when counting discards. Before the
    // first visible picture there is no predecessor, so clamp to zero.
    uint64_t dropped = hidden_below(&index->discards, found + 1);
    uint64_t n = found - index->hidden;
    *frame = n > dropped ? n - dropped : 0;
  }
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
    MS_TRACE(VIDEO_HIDE, frame->index, frame->timestamp_ns, discarded, p->indexed);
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
#ifdef WUFFS_VIEWER_AV2
  av2_play_clear(&cache->av2);
#endif
#ifdef WUFFS_VIEWER_CLASSIC
  classic_reverse_clear(&cache->classic);
#endif
#ifdef WUFFS_VIEWER_AVC
  avc_reverse_cache_clear(&cache->avc);
#endif
}

bool video_reverse_cache_active(const video_reverse_cache* cache) {
#ifdef WUFFS_VIEWER_CLASSIC
  if (cache && cache->classic) return true;
#endif
#ifdef WUFFS_VIEWER_AVC
  if (cache && cache->avc) return true;
#endif
  return cache && (cache->vp9 || cache->av1 || cache->av2);
}

#ifdef WUFFS_VIEWER_AV2
#include "av2-groups.inc"
#endif

enum forward_mode { FORWARD_PLAY, FORWARD_PREVIEW, FORWARD_SAMPLE };

static enum vp9_video_result indexed_forward(FILE* source, unsigned threads, enum forward_mode mode,
    const struct video_index* index, uint64_t first, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  MS_TRACE(VIDEO_FORWARD, mode, first, threads, index != NULL);
  MOONSHOT_STAGE(83, first, threads, index != NULL, cache != NULL, index && index->chapters);
  if (index && index->chapters) {
    return chapter_play_video(source, threads, index->chapters, first, CHAPTER_FORWARD, false,
                              cache, display, live, context, detail);
  }
  struct selected_video selection = {0};
  enum codec codec = index ? index_codec(index) : CODEC_VP9;
  struct presenter p = {.indexed = index != NULL, .hidden = index ? index->hidden : 0,
                        .start = INT64_MIN, .discards = index ? &index->discards : NULL};
  struct hidden_set discards = {0};
  if (!index) {
    enum vp9_video_result result = detect(source, &selection, &p.start, &discards, live, context, detail);
    codec = selection.codec;
    if (result != VP9_VIDEO_COMPLETE) return result;
    p.discards = &discards;
  } else if (first >= UINT64_MAX - index->hidden - index->discards.count) {
    *detail = "Video seek is outside the presentation index.";
    return VP9_VIDEO_ERROR;
  } else {
    // Keep the original display callback. Decoder optimizations depend
    // on its identity. The time lookup reports the nominal restart,
    // before decoder-specific validation and any reference fallback.
    if (MOONSHOT_STAGE_ENABLED()) {
      int64_t pts, end;
      uint64_t offset;
      if (video_index_frame_interval(index, first, &pts, &end)) {
        // A nonmonotone VP9 timeline can require a full scan.
        bool known = codec != CODEC_VP9 && video_index_restart_offset(index, pts, &offset);
        MOONSHOT_STAGE(94, first, pts, end, known, known ? offset : 0);
      }
    }
    first = decoder_frame(index, first);
  }
  present_through(&p, &display, &live, &context);
  enum vp9_video_result result;
  MS_TRACE(VIDEO_DECODE, codec, first, mode, cache != NULL);
  MOONSHOT_STAGE(84, first, threads, index != NULL, cache != NULL, codec);
  switch (codec) {
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC:
      if (cache) classic_reverse_clear(&cache->classic);
      result = (mode == FORWARD_PLAY ? classic_play_forward : classic_play)(
          source, threads, index ? NULL : classic_source(source),
          index ? index->classic : NULL, first, display, live, context, detail);
      break;
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      if (mode == FORWARD_SAMPLE && index)
        result = avc_play_sample(source, threads, index->avc, first, display, live, context, detail);
      else
        result = avc_play_remember(source, threads, index ? index->avc : NULL, first,
            cache ? &cache->avc : NULL, display, live, context, detail);
      break;
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2:
      if (mode == FORWARD_PLAY && threads >= 4) {
        result = av2_groups_forward(source, threads, selection.av2, index ? index->av2 : NULL,
                                    first, display, live, context, detail);
      } else {
        result = av2_play_run(source, threads, selection.av2, index ? index->av2 : NULL, first,
                              AV2_FORWARD, false, NULL, display, live, context, detail);
      }
      break;
#endif
    case CODEC_AV1:
      result = av1_play_webm_remember(source, threads, index ? index->av1 : NULL, first,
          cache ? &cache->av1 : NULL, display, live, context, detail);
      break;
    default:
      if (mode != FORWARD_PLAY && index)
        result = vp9_play_webm_preview(source, threads, index->vp9, first, display, live, context, detail);
      else
        result = vp9_play_webm_remember(source, threads, index ? index->vp9 : NULL, first,
            cache ? &cache->vp9 : NULL, display, live, context, detail);
      break;
  }
  free(discards.frames);
  MS_TRACE(VIDEO_DECODE_END, codec, first, mode, result);
  MOONSHOT_STAGE(85, result, first, threads, cache != NULL, codec);
  return result;
}

enum vp9_video_result video_webm_remember(FILE* source, unsigned threads,
    const struct video_index* index, uint64_t first, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  return indexed_forward(source, threads, FORWARD_PLAY, index, first, cache, display, live, context, detail);
}

enum vp9_video_result video_webm_preview(FILE* source, unsigned threads, const struct video_index* index,
    uint64_t first, vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  return indexed_forward(source, threads, FORWARD_PREVIEW, index, first, NULL, display, live, context, detail);
}

enum vp9_video_result video_webm_sample(FILE* source, unsigned threads, const struct video_index* index,
    uint64_t first, vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  return indexed_forward(source, threads, FORWARD_SAMPLE, index, first, NULL, display, live, context, detail);
}

enum vp9_video_result video_webm_seek_for_reverse(FILE* source, unsigned threads,
    struct video_index* index, uint64_t first, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  MS_TRACE(VIDEO_REVERSE_PRIME, first, threads, index != NULL, cache != NULL);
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
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC:
      return classic_prime_reverse(source, threads, index->classic, first, &cache->classic,
          display, live, context, detail);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      return avc_play_seek_for_reverse(source, threads, index->avc, first, &cache->avc,
          display, live, context, detail);
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2:
      return av2_play_run(source, threads, (struct av2_selection){0}, index->av2, first,
                          AV2_PRIME, false, &cache->av2, display, live, context, detail);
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
  MS_TRACE(VIDEO_REVERSE, first, threads, loop, index != NULL);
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
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC:
      return classic_play_reverse(source, threads, index->classic, first, loop, &cache->classic,
          display, live, context, detail);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL:
      return avc_play_reverse_cached(source, threads, index->avc, first, loop, &cache->avc,
          display, live, context, detail);
#endif
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2:
      return av2_play_run(source, threads, (struct av2_selection){0}, index->av2, first,
                          AV2_REVERSE, loop, &cache->av2, display, live, context, detail);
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

enum { DEMAND_PREFIX_LIMIT = 4 };

static bool seek_strict;

void video_seek_set_strict(bool strict) {
  seek_strict = strict;
}

struct video_seek_table {
  LONG references;
  struct video_file_stamp stamp;
  uint64_t scale;
  SRWLOCK lock;
  CONDITION_VARIABLE ready;
  // During interleaved counting the caller lends the count handle exclusively
  // to this walk. Its owner may take lock to publish, never the reverse.
  SRWLOCK writer;
  FILE* walk_source;
  struct matroska_cluster_walk* walk;
  LONG64 count_watermark;
  LONG64 priority_serial;
  ULONGLONG priority_until;
  bool priority_cancelled;
  bool ac3_survey;
  uint64_t deferred_through;  // Count worker only.
  struct matroska_cluster_map* clusters;
  // Immutable snapshots for simultaneous audio, seek and preview readers.
  struct matroska_cluster_map* prefixes[24 + DEMAND_PREFIX_LIMIT];
  size_t snapshots;
  unsigned demand_attempts;
  bool requested;
  int64_t requested_ns;
  uint64_t requested_witness;
  const struct matroska_cluster_map* latest;  // Published prefix or completed map.
  bool warming;
  bool strict, reversed_time;
  // Physical Cluster boundaries survive clock inversions. Never lend
  // this storage to a reader or use its entries for a timestamp lookup.
  uint64_t* physical;
  size_t physical_count;
  struct { int64_t high, low; } drops[16];
  size_t drop_count;
  int64_t overflow_peak;
  bool physical_complete;
  // Only an actual foreground decoder publishes locally checked Cues.
  // These must never enter a directory or decoder checkpoint table.
  uint64_t local_serial;
  int64_t local_pts, local_request_ns;
  size_t local_count;
  struct viewer_cue local_starts[2];
  bool hevc;
  bool nominal_clock;
  bool expanded_clock;
#ifdef WUFFS_VIEWER_AVC
  struct avc_cue_table* avc;
#endif
  // Packet video tracks' Cues by time.
  bool av1;
  bool classic;
  bool transport;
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
  struct video_seek_table* t = opaque;
  if (track->number == t->track) {
    t->nominal_clock = !track->rescaled_time && !track->codec_delay_ns;
    t->expanded_clock = track->expanded_time;
  }
  return true;
}

static int compare_cue(const void* a, const void* b) {
  const struct viewer_cue* x = a;
  const struct viewer_cue* y = b;
  if (x->time_ns != y->time_ns) return x->time_ns < y->time_ns ? -1 : 1;
  return (x->cluster > y->cluster) - (x->cluster < y->cluster);
}

// The selected track's Cues, read by the Matroska scanner (its SeekHead
// and Cues support), and the Duration.
static struct video_seek_table* packet_seek_table(FILE* source, enum codec codec,
                                                  vp9_play_continue live, void* context) {
  struct video_seek_table* t = calloc(1, sizeof(*t));
  if (!t) return NULL;
  t->references = 1;
  t->end_pts = INT64_MIN;
  double duration = -1;
  uint64_t scale = 1000000;
  t->av1 = codec == CODEC_AV1;
  bool okay;
#ifdef WUFFS_VIEWER_CLASSIC
  if (codec == CODEC_CLASSIC) {
    struct viewer_video_choice choice;
    t->classic = true;
    okay = viewer_detect_video(source, &choice, live, context) == VP9_VIDEO_COMPLETE &&
           choice.codec == VIEWER_VIDEO_CLASSIC && choice.track &&
           classic_seek_probe(source, choice.track, &t->first_pts, NULL, live, context);
    if (okay) t->track = choice.track;
  } else
#endif
  okay = t->av1 ? av1_play_seek_probe(source, &t->track, &t->first_pts, live, context)
                : vp9_play_seek_probe(source, &t->track, &t->first_pts, live, context);
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  struct matroska_scan_options options = {.chunk_size = 64 * 1024, .metadata_only = true,
      .on_cue = add_cue, .any_track_cues = true, .map_all = true, .map_disabled = true,
      .allow_header_stripping = t->classic, .allow_zlib = t->classic,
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
  InitializeSRWLock(&t->writer);
  InitializeConditionVariable(&t->ready);
  t->warming = true;
  t->strict = seek_strict;
  t->scale = scale;
  if (t->cue_count > 1) qsort(t->cues, t->cue_count, sizeof(*t->cues), compare_cue);
  if (duration > 0 && duration * (double)scale < 9.2e18) t->end_pts = (int64_t)(duration * (double)scale);
  MS_TRACE(VIDEO_PACKET_TABLE, t->track, t->cue_count, t->scale, t->strict);
  return t;
}

struct video_seek_table* video_seek_begin(FILE* source, vp9_play_continue live, void* context) {
#ifdef WUFFS_VIEWER_AVC
  MS_TRACE(VIDEO_TABLE_PROBE, seek_strict, 0, 0, 0);
  if (!source || (live && !live(context))) return NULL;
#if defined(WUFFS_VIEWER_TS) || defined(WUFFS_VIEWER_CLASSIC)
  bool transport = false, movie = false;
#ifdef WUFFS_VIEWER_TS
  transport = classic_transport_source(source);
#ifdef WUFFS_VIEWER_PS
  if (transport && classic_transport_mpeg_source(source)) return NULL;
#endif
#endif
#ifdef WUFFS_VIEWER_CLASSIC
  movie = !transport && mp4_video_source(source);
#endif
  if (transport || movie) {
    struct video_seek_table* t = calloc(1, sizeof(*t));
    if (!t || !file_stamp(source, &t->stamp)) {
      free(t);
      return NULL;
    }
    InitializeSRWLock(&t->lock);
    InitializeSRWLock(&t->writer);
    InitializeConditionVariable(&t->ready);
    t->references = 1;
    t->strict = true;
    t->classic = movie;
    t->transport = transport;
    t->end_pts = INT64_MIN;
#ifdef WUFFS_VIEWER_CLASSIC
    if (movie) {
      bool okay = classic_seek_probe(source, 0, &t->first_pts, &t->end_pts, live, context);
      if (_fseeki64(source, 0, SEEK_SET) || !okay) {
        free(t);
        return NULL;
      }
    }
#endif
    MS_TRACE(VIDEO_TABLE_OTHER, transport, movie, t->first_pts, t->end_pts);
    return t;
  }
#endif
  if (!matroska_file(source)) return NULL;
  MOONSHOT_STAGE(86, 0, 0, 0, 0, 0);
  struct selected_video selection;
  int64_t start;
  struct hidden_set discards;
  const char* detail = NULL;
  if (detect(source, &selection, &start, &discards, live, context, &detail) != VP9_VIDEO_COMPLETE) {
    return NULL;
  }
  enum codec codec = selection.codec;
  if (codec == CODEC_AV2) return NULL;
  free(discards.frames);
  _fseeki64(source, 0, SEEK_SET);
  if (start != INT64_MIN || discards.count) return NULL;
  if (codec == CODEC_VP9 || codec == CODEC_AV1 || codec == CODEC_CLASSIC) {
    return packet_seek_table(source, codec, live, context);
  }
  // Edit lists, which hide pictures, are MP4 alone.
  struct avc_cue_table* avc = NULL;
  uint64_t scale = 0;
  bool hevc = false, nominal_clock = false, expanded_clock = false;
  if (codec != CODEC_NAL ||
      avc_play_cue_table(source, &avc, &scale, &hevc, &nominal_clock, &expanded_clock,
                         live, context, &detail) != VP9_VIDEO_COMPLETE) {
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
  InitializeSRWLock(&table->writer);
  InitializeConditionVariable(&table->ready);
  table->scale = scale;
  table->references = 1;
  table->avc = avc;
  table->warming = true;
  table->strict = seek_strict;
  table->hevc = hevc;
  table->nominal_clock = nominal_clock;
  table->expanded_clock = expanded_clock;
  MS_TRACE(VIDEO_NAL_TABLE, scale, hevc, nominal_clock, expanded_clock);
  MOONSHOT_STAGE(87, scale, hevc, nominal_clock, 0, 0);
  return table;
#else
  (void)source, (void)live, (void)context;
  return NULL;
#endif
}

// A signed 16-bit BlockTimestamp may precede its Cluster by 32768
// ticks. Require the complete interval before admitting a provisional
// window on the observed ordered prefix. The ordinary planner still
// reads and checks the actual GOPs. The final index remains authoritative.
static bool map_covers(const struct matroska_cluster_map* map, uint64_t scale, int64_t time_ns) {
  return map && scale <= INT64_MAX / 32768 &&
      map->entries[map->count - 1].time_ns - (int64_t)(32768 * scale) > time_ns;
}

static bool physical_cues(const struct video_seek_table* t) {
#ifdef WUFFS_VIEWER_AVC
  if (t->nominal_clock && !t->strict && !t->classic) {
    if (!t->avc) return t->cue_count != 0;
    int64_t first, second;
    return avc_cue_table_adjacent(t->avc, INT64_MIN, true, &first) &&
           avc_cue_table_adjacent(t->avc, first, true, &second);
  }
#else
  (void)t;
#endif
  return false;
}

static enum matroska_walk_mode directory_mode(const struct video_seek_table* t) {
  if (t->hevc) return MATROSKA_WALK_HEVC;
  return physical_cues(t) ? MATROSKA_WALK_PHYSICAL : MATROSKA_WALK_ORDERED;
}

static void verified_prefix(void* opaque, const struct matroska_cluster_map* map) {
  struct video_seek_table* t = opaque;
  if (map->unordered) {
    // Revoke ordered lookup once, keeping outstanding loans alive. The
    // observer is the only writer during a walk. Its borrowed map can
    // move or disappear, so copy offsets once and append under the lock.
    AcquireSRWLockExclusive(&t->lock);
    if (!t->reversed_time) {
      MS_TRACE(VIDEO_PREFIX_REVOKED, map->count, t->snapshots, 0, 0);
      t->reversed_time = true;
      t->latest = NULL;
      if (physical_cues(t))
        t->physical = malloc(MATROSKA_WALK_MAX_CLUSTERS * sizeof(*t->physical));
    }
    if (t->physical && map->count <= MATROSKA_WALK_MAX_CLUSTERS) {
      while (t->physical_count < map->count) {
        size_t i = t->physical_count++;
        t->physical[i] = map->entries[i].offset;
        if (t->requested_witness && t->physical[i] >= t->requested_witness) {
          t->requested_witness = 0;
          WakeAllConditionVariable(&t->ready);
        }
        if (i && map->entries[i].time_ns < map->entries[i - 1].time_ns) {
          int64_t high = map->entries[i - 1].time_ns;
          if (t->drop_count < sizeof(t->drops) / sizeof(*t->drops)) {
            size_t j = t->drop_count++;
            t->drops[j].high = high;
            t->drops[j].low = map->entries[i].time_ns;
          } else if (t->overflow_peak < high) t->overflow_peak = high;
        }
      }
    }
    ReleaseSRWLockExclusive(&t->lock);
    return;
  }
  // The regular snapshots at 8, 12, 16, 24, ... 12288, 16384
  // copy fewer than 57344 entries. For a waiting foreground seek
  // allow four extra copies of at most 16384 entries each. Keep
  // all loans alive and reserve every regular slot even on failure.
  size_t n = map->count;
  if (n < 8 || n > 16384 || t->snapshots == sizeof(t->prefixes) / sizeof(*t->prefixes)) return;
  size_t factor = n & (0 - n);
  bool extra = n != factor && n != 3 * factor;
  if (extra) {
    if (t->demand_attempts >= DEMAND_PREFIX_LIMIT) return;
    AcquireSRWLockShared(&t->lock);
    bool needed = t->requested && !map_covers(t->latest, t->scale, t->requested_ns) &&
                  map_covers(map, t->scale, t->requested_ns);
    ReleaseSRWLockShared(&t->lock);
    if (!needed) return;
    ++t->demand_attempts;
  }
  size_t bytes = sizeof(*map) + n * sizeof(map->entries[0]);
  struct matroska_cluster_map* snapshot = malloc(bytes);
  if (!snapshot) return;
  memcpy(snapshot, map, bytes);
  AcquireSRWLockExclusive(&t->lock);
  t->prefixes[t->snapshots++] = snapshot;
  t->latest = snapshot;
  WakeAllConditionVariable(&t->ready);
  ReleaseSRWLockExclusive(&t->lock);
  MS_TRACE(VIDEO_PREFIX_READY, n, snapshot->entries[n - 1].time_ns, t->walk != NULL, extra);
  MOONSHOT_STAGE(96, n, snapshot->entries[n - 1].time_ns, t->walk != NULL, extra, 0);
}

#if defined(WUFFS_VIEWER_AVC) || defined(WUFFS_VIEWER_CLASSIC)
static bool start_directory(FILE* source, struct video_seek_table* t,
                            vp9_play_continue live, void* context) {
  if (t->nominal_clock && same_file(source, &t->stamp)) {
    AcquireSRWLockExclusive(&t->writer);
    bool started = false;
    if (!t->walk && t->warming) {
      t->walk = matroska_cluster_walk_begin(source, t->scale, live, context, directory_mode(t),
                                            verified_prefix, t);
      if (t->walk) {
        started = true;
        t->walk_source = source;
      }
    }
    ReleaseSRWLockExclusive(&t->writer);
    if (started) {
      MS_TRACE(VIDEO_WALK_START, t->scale, t->stamp.size, 0, 0);
      MOONSHOT_STAGE(95, t->scale, 0, 0, 0, 0);
      WakeAllConditionVariable(&t->ready);
      return true;
    }
  }
  return false;
}
#endif

bool video_seek_interleave(FILE* source, struct video_seek_table* t,
                           vp9_play_continue live, void* context) {
#ifdef WUFFS_VIEWER_AVC
  if (t && t->avc) return start_directory(source, t, live, context);
#endif
  (void)source, (void)t, (void)live, (void)context;
  return false;
}

// Only a foreground HEVC Cue seek may defer its competing sequential
// index read. It never waits for the index, directory, audio or UI here.
// The table lock serializes release with the reader's conditional wait.
static LONG64 index_priority(struct video_seek_table* t) {
  return InterlockedCompareExchange64(&t->priority_serial, 0, 0);
}

bool video_seek_priority_pending(struct video_seek_table* t) {
  if (!t || !t->hevc || !index_priority(t)) return false;
  if (!TryAcquireSRWLockShared(&t->lock)) return true;
  bool pending = index_priority(t) && GetTickCount64() < t->priority_until;
  ReleaseSRWLockShared(&t->lock);
  return pending;
}

static void release_priority_locked(struct video_seek_table* t) {
  if (index_priority(t)) {
    InterlockedExchange64(&t->priority_serial, 0);
    WakeAllConditionVariable(&t->ready);
  }
}

void video_seek_resume_index(struct video_seek_table* t) {
  if (!t || !t->hevc) return;
  AcquireSRWLockExclusive(&t->lock);
  t->priority_cancelled = true;
  release_priority_locked(t);
  ReleaseSRWLockExclusive(&t->lock);
}

void video_seek_motion(struct video_seek_table* t) {
  if (!t || !t->hevc) return;
  LONG64 serial = index_priority(t);
  if (!serial) return;
  AcquireSRWLockExclusive(&t->lock);
  if (serial == index_priority(t)) release_priority_locked(t);
  ReleaseSRWLockExclusive(&t->lock);
}

void video_seek_ac3_survey(struct video_seek_table* t, bool active) {
  if (!t || !t->hevc) return;
  AcquireSRWLockExclusive(&t->lock);
  t->ac3_survey = active;
  if (!active) release_priority_locked(t);
  ReleaseSRWLockExclusive(&t->lock);
}

// Exact AC-3 replay borrows published checkpoints but never waits for the
// survey. Yield *only* its competing scan, outside the directory writer,
// subtitle queue, player mutex and audio history locks. A clock stall cannot
// strand the survey: admit another Cluster at least every second, and end
// the whole lease after 30 seconds. A new generation wakes the old one.
static void defer_audio_survey(struct video_seek_table* t, uint64_t through) {
  LONG64 serial = index_priority(t);
  if (!serial || through <= t->deferred_through) return;
  AcquireSRWLockShared(&t->lock);
  ULONGLONG now = GetTickCount64();
  ULONGLONG end = min(t->priority_until, now + 1000);
  if (index_priority(t) != serial || now >= end) {
    ReleaseSRWLockShared(&t->lock);
    return;
  }
  t->deferred_through = through;
  DWORD budget = (DWORD)(end - now), error = 0;
  ReleaseSRWLockShared(&t->lock);
  MS_TRACE(VIDEO_INDEX_DEFER, serial, through, 1, 0);
  MOONSHOT_STAGE(112, serial, through, 1, 0, 0);
  AcquireSRWLockShared(&t->lock);
  now = GetTickCount64();
  while (serial == index_priority(t) && now < end) {
    if (!SleepConditionVariableSRW(&t->ready, &t->lock, (DWORD)(end - now),
                                   CONDITION_VARIABLE_LOCKMODE_SHARED)) {
      error = GetLastError();
      break;
    }
    now = GetTickCount64();
  }
  ReleaseSRWLockShared(&t->lock);
  MS_TRACE(VIDEO_INDEX_RESUME, serial, through, budget, error);
  MOONSHOT_STAGE(113, serial, through, budget, error, 0);
}

#ifdef WUFFS_VIEWER_CLASSIC
static int64_t count_watermark(struct video_seek_table* t);

struct index_reader {
  struct video_seek_table* table;
  vp9_play_continue live;
  void* context;
  LONG64 waited, through;
};

// This callback belongs exclusively to the alternate index handle.
// Never pass it to the directory walker, which the foreground may own.
static bool index_reader_live(void* opaque) {
  struct index_reader* r = opaque;
  if (r->live && !r->live(r->context)) return false;
  struct video_seek_table* t = r->table;
  LONG64 serial = index_priority(t);
  if (!serial || serial == r->waited) return true;
  // Even under continuous seeking require at least one new scan chunk
  // before a later request can defer this reader a second time.
  LONG64 through = count_watermark(t);
  if (r->waited && through <= r->through) return true;
  r->waited = serial;
  r->through = through;
  MS_TRACE(VIDEO_INDEX_DEFER, serial, through, 0, 0);
  MOONSHOT_STAGE(112, serial, through, 0, 0, 0);
  AcquireSRWLockShared(&t->lock);
  ULONGLONG now = GetTickCount64();
  DWORD budget = 0, error = 0;
  // One timed wait per request, including in the presence of spurious
  // wakes. Always let the reader make progress between requests.
  if (serial == index_priority(t) && now < t->priority_until) {
    budget = (DWORD)(t->priority_until - now);
    if (!SleepConditionVariableSRW(&t->ready, &t->lock, budget, CONDITION_VARIABLE_LOCKMODE_SHARED))
      error = GetLastError();
  }
  ReleaseSRWLockShared(&t->lock);
  MS_TRACE(VIDEO_INDEX_RESUME, serial, through, budget, error);
  MOONSHOT_STAGE(113, serial, through, budget, error, 0);
  return !r->live || r->live(r->context);
}

bool video_seek_index_interleave(FILE* source, struct video_seek_table* t,
                                  vp9_play_continue live, void* context) {
  return t && ((t->classic && t->track) || t->hevc) && t->stamp.file &&
         (t->walk_source == source || start_directory(source, t, live, context));
}

struct video_index* video_seek_interleaved_index(FILE* alternate, struct video_seek_table* t,
                                                 vp9_play_continue live, void* context) {
  // The count worker owns walk_source from start_directory to finish.
  // Never reposition the directory's handle while a seek can borrow it.
  if (!alternate || !t || !((t->classic && t->track) || t->hevc) || !t->nominal_clock ||
      !t->walk_source || alternate == t->walk_source || !t->stamp.file ||
      !same_file(alternate, &t->stamp))
    return NULL;
  const char* detail = NULL;
  struct video_index* index = NULL;
  MS_TRACE(VIDEO_INDEX_FOLLOW, t->hevc, t->track, t->stamp.size, 0);
  struct index_reader reader = {t, live, context, 0, 0};
  enum vp9_video_result result = build_index(alternate, &index, UINT32_MAX,
      t->hevc ? index_reader_live : live, t->hevc ? &reader : context, &detail, t);
  bool valid = result == VP9_VIDEO_COMPLETE && (!live || live(context)) &&
               same_file(alternate, &t->stamp);
  MS_TRACE(VIDEO_INDEX_FOLLOW_END, t->hevc, result, valid, 0);
  if (!valid) {
    video_index_release(index);
    return NULL;
  }
  return index;
}
#endif

#ifdef WUFFS_VIEWER_AVC
static void offer_directory_bytes(void* context, FILE* source, uint64_t offset,
                                 const uint8_t* bytes, size_t size) {
  struct video_seek_table* t = context;
  if (TryAcquireSRWLockExclusive(&t->writer)) {
    matroska_cluster_walk_offer(t->walk, source, offset, bytes, size);
    ReleaseSRWLockExclusive(&t->writer);
  }
}
#endif

struct matroska_observer* video_seek_survey(FILE* source, struct video_seek_table* t,
                                            vp9_play_continue live, void* context) {
#ifdef WUFFS_VIEWER_AVC
  if (t && t->avc && t->nominal_clock && t->stamp.file &&
      same_file(source, &t->stamp) && (!live || live(context))) {
    struct matroska_observer* v = avc_play_survey(source, t->avc, live, context);
    if (v && t->hevc) {
      v->directory = t;
      v->on_cluster_bytes = offer_directory_bytes;
    }
    return v;
  }
#endif
  (void)source, (void)t, (void)live, (void)context;
  return NULL;
}

struct video_index* video_seek_survey_finish(struct matroska_observer* observer) {
#ifdef WUFFS_VIEWER_AVC
  struct avc_play_index* avc = avc_play_survey_finish(observer);
  if (!avc) return NULL;
  struct video_index* idx = calloc(1, sizeof(*idx));
  if (!idx) {
    avc_play_index_release(avc);
    return NULL;
  }
  idx->references = 1;
  idx->avc = avc;
  return idx;
#else
  (void)observer;
  return NULL;
#endif
}

void video_seek_progress(void* table, uint64_t through) {
  struct video_seek_table* t = table;
  if (!t) return;
  if (t->hevc) defer_audio_survey(t, through);
  // The directory hint is optional. The next watermark or finish covers
  // any missed work when the foreground already owns the writer.
  MS_TRACE(VIDEO_COUNT_HINT, through, t->stamp.size, 0, 0);
  if (through <= t->stamp.size) InterlockedExchange64(&t->count_watermark, (LONG64)through);
  if (TryAcquireSRWLockExclusive(&t->writer)) {
    matroska_cluster_walk_step(t->walk, through);
    ReleaseSRWLockExclusive(&t->writer);
  }
}

static void publish_directory(struct video_seek_table* t, struct matroska_cluster_map* map,
                              bool valid) {
  AcquireSRWLockExclusive(&t->lock);
  // A foreground request may already have reached EOF and lent the
  // completed map. Even if finish revokes it, all existing loans survive.
  t->clusters = map;
  // Only HEVC's structural planner consumes the final overlap bound.
  t->latest = valid && map && (!map->unordered || t->hevc) ? map : NULL;
  t->physical_complete = valid && map && map->unordered && map->count == t->physical_count;
  t->warming = false;
  MS_TRACE(VIDEO_PUBLISH, valid, map ? map->count : 0, map && map->unordered, 0);
  WakeAllConditionVariable(&t->ready);
  ReleaseSRWLockExclusive(&t->lock);
}

bool video_seek_finish(FILE* source, struct video_seek_table* t, vp9_play_continue live, void* context) {
  if (!t) return false;
  MOONSHOT_STAGE(88, t->scale, t->hevc, t->nominal_clock, 0, 0);
  // Drain a foreground owner before the count worker takes its FILE and
  // callback context back. After detaching, no further handoff is possible.
  MS_TRACE(VIDEO_WRITER_WAIT, t->scale, t->hevc, t->nominal_clock, 0);
  AcquireSRWLockExclusive(&t->writer);
  struct matroska_cluster_walk* walk = t->walk;
  MS_TRACE(VIDEO_WRITER_ACQUIRED, walk != NULL, 0, 0, 0);
  t->walk = NULL;
  t->walk_source = NULL;
  ReleaseSRWLockExclusive(&t->writer);
  struct matroska_cluster_map* map = t->clusters;
  if (t->warming) {
    map = walk ? matroska_cluster_walk_finish(walk)
               : matroska_cluster_map_observe(source, t->scale, live, context, directory_mode(t),
                                              t->nominal_clock ? verified_prefix : NULL, t);
  }
  bool valid = (!live || live(context)) && same_file(source, &t->stamp) &&
               !_fseeki64(source, 0, SEEK_SET);
  publish_directory(t, map, valid);
  MOONSHOT_STAGE(89, valid, valid && map ? map->count : 0, valid && map && map->unordered, t->snapshots, 0);
  return valid;
}

struct video_seek_table* video_seek_prepare(FILE* source, vp9_play_continue live, void* context) {
  struct video_seek_table* t = video_seek_begin(source, live, context);
  if (t && !video_seek_finish(source, t, live, context)) {
    video_seek_release(t);
    return NULL;
  }
  return t;
}

const struct matroska_cluster_map* video_seek_clusters(FILE* source, struct video_seek_table* table) {
  if (!table || !table->stamp.file || !same_file(source, &table->stamp)) return NULL;
  AcquireSRWLockShared(&table->lock);
  const struct matroska_cluster_map* map = table->warming ? NULL : table->latest;
  ReleaseSRWLockShared(&table->lock);
  return map;
}

bool video_seek_late_chapters(FILE* file, struct video_seek_table* table,
    struct matroska_chapter_data* data, vp9_play_continue live, void* context) {
  const struct matroska_cluster_map* map = video_seek_clusters(file, table);
  if (!map || !map->chapters_size || !data || data->bytes || (live && !live(context))) return false;
  int64_t here = _ftelli64(file);
  if (here < 0) return false;
  uint8_t* bytes = malloc(map->chapters_size);
  if (!bytes) return false;
  bool ok = !_fseeki64(file, (int64_t)map->chapters_offset, SEEK_SET);
  for (size_t pos = 0; ok && pos < map->chapters_size;) {
    size_t n = min(map->chapters_size - pos, 65536u);
    ok = (!live || live(context)) && fread(bytes + pos, 1, n, file) == n;
    pos += n;
  }
  if (_fseeki64(file, here, SEEK_SET) || !ok || !same_file(file, &table->stamp)) {
    free(bytes);
    return false;
  }
  data->bytes = bytes;
  data->size = map->chapters_size;
  return true;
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
  free(table->physical);
  for (size_t i = 0; i < table->snapshots; ++i) free(table->prefixes[i]);
  free(table->clusters);
  free(table);
}

bool video_seek_adjacent_cue(const struct video_seek_table* table, int64_t pts, bool next,
                             int64_t* time_ns) {
  if (!table || !time_ns) return false;
#ifdef WUFFS_VIEWER_AVC
  if (table->avc) return avc_cue_table_adjacent(table->avc, pts, next, time_ns);
#endif
  size_t lo = 0, hi = table->cue_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    int64_t t = table->cues[mid].time_ns;
    if (t < pts || (next && t == pts)) lo = mid + 1;
    else hi = mid;
  }
  if (next ? lo == table->cue_count : !lo) return false;
  *time_ns = table->cues[next ? lo : lo - 1].time_ns;
  return true;
}

// The Cluster timestamp stays on the Segment clock. Enlarging Block
// deltas can make distant GOPs overlap even in an ordered directory.
// Only the full display index knows which picture wins there.
bool video_seek_needs_index(const struct video_seek_table* table) {
  return table && table->expanded_clock;
}

bool video_seek_allows_local(const struct video_seek_table* table) {
  return table && !table->strict;
}

void video_seek_span(const struct video_seek_table* table, int64_t* first_pts, int64_t* end_pts) {
  *first_pts = 0;
  *end_pts = INT64_MIN;
#ifdef WUFFS_VIEWER_AVC
  if (table && table->avc) avc_cue_table_span(table->avc, first_pts, end_pts);
#endif
  if (table && (table->track || table->classic))
    *first_pts = table->first_pts, *end_pts = table->end_pts;
}

bool video_index_restart_held(const struct video_index* index, FILE* source, int64_t time_ns,
                              bool* held, vp9_play_continue live, void* context) {
#ifdef WUFFS_VIEWER_AVC
  if (index && index->chapters) {
    // A linked occurrence has no meaningful byte offset in the root file.
    if (video_index_roster(index) ||
        !matroska_lookup_time(video_index_program(index), time_ns, &time_ns)) return false;
    index = index->raw;
  }
  if (index && index_codec(index) == CODEC_NAL) {
    return avc_play_index_long_term_held(index->avc, source, time_ns, held, live, context);
  }
#endif
  (void)index, (void)source, (void)time_ns, (void)held, (void)live, (void)context;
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
#ifdef WUFFS_VIEWER_CLASSIC
    case CODEC_CLASSIC: return classic_index_restart_offset(index->classic, time_ns, offset);
#endif
#ifdef WUFFS_VIEWER_AVC
    case CODEC_NAL: return avc_play_index_restart_offset(index->avc, time_ns, offset);
#endif
    case CODEC_VP9: return vp9_play_index_restart_offset(index->vp9, time_ns, offset);
#ifdef WUFFS_VIEWER_AV2
    case CODEC_AV2: return av2_play_restart(index->av2, time_ns, offset);
#endif
    case CODEC_AV1: return av1_play_index_restart_offset(index->av1, time_ns, offset);
    default: return false;
  }
}

// In sparse video, hundreds of small audio-only Clusters can separate a
// picture from its successor. Keep the nine ordinary attempts intact
// (0, 1, 2, ..., 128) even for tightly packed video. One distinct final
// start may extend coverage by verified physical position. No authored
// offset enters this search. The 128 MiB refill budget is shared and the
// codec still caps each planning pass at 16384 video packets.
enum {
  SEEK_WINDOWS = VIEWER_SEEK_WINDOWS,
  GEOMETRIC_WINDOWS = 9,
  SPARSE_SEEK_CLUSTERS = 2048,
  SPARSE_SEEK_BYTES = 1u << 20,
};
_Static_assert(SEEK_WINDOWS == GEOMETRIC_WINDOWS + 1, "one sparse fallback");
_Static_assert(SPARSE_SEEK_BYTES <= VIEWER_SEEK_PLAN_BYTES / SEEK_WINDOWS,
               "sparse search must fit the shared planning budget");

// Search at most 2048 earlier entries for the 1 MiB boundary. Return
// previous if the physical span permits no earlier verified start.
static size_t sparse_seek_start(const struct matroska_cluster_map* map, size_t previous,
                                 size_t endpoint) {
  uint64_t last = map->entries[endpoint].offset;
  size_t lo = endpoint > SPARSE_SEEK_CLUSTERS ? endpoint - SPARSE_SEEK_CLUSTERS : 0;
  size_t hi = previous;
  if (lo >= hi) return previous;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (last - map->entries[mid].offset > SPARSE_SEEK_BYTES) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

// Bisect the verified timestamps, then widen backwards geometrically.
// The codec still checks block PTS, keyframes, reorder and dependencies.
// A zero offset is the only permission to plan from the start of the file.
static size_t seek_windows(const struct matroska_cluster_map* map, int64_t time_ns,
                           struct viewer_cue* windows, uint64_t* through) {
  *through = 0;
  size_t lo = 0, hi = map->count, endpoint = 0;
  if (map->unordered) {
    // Cluster timestamps can run backwards across track boundaries.
    // Keep file order. Start before the first crossing and require the
    // planner to include every later overlapping Cluster before counting
    // the two following sync points. Never trust a Cue's byte position.
    while (lo < hi && map->entries[lo].time_ns <= time_ns) ++lo;
    for (size_t i = hi; i > lo; --i) {
      if (map->entries[i - 1].time_ns <= time_ns) {
        endpoint = i - 1;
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
  size_t at = lo ? lo - 1 : 0, count = 0, previous = at;
  if (!*through) endpoint = at;
  uint64_t last = map->entries[endpoint].offset;
  for (size_t back = 0; count < SEEK_WINDOWS; back = back ? back * 2 : 1) {
    size_t pos = back < at ? at - back : 0;
    if (count == GEOMETRIC_WINDOWS) {
      pos = sparse_seek_start(map, previous, endpoint);
      if (pos == previous) break;
    }
    const struct matroska_cluster_entry* entry = &map->entries[pos];
    if (last - entry->offset > VIEWER_SEEK_PLAN_BYTES) break;
    windows[SEEK_WINDOWS - ++count] =
        (struct viewer_cue){pos ? entry->time_ns : INT64_MIN, pos ? entry->offset : 0};
    if (!pos) break;
    previous = pos;
  }
  return count;
}

static bool prefix_covers(const struct video_seek_table* table, int64_t time_ns) {
  return map_covers(table->latest, table->scale, time_ns);
}

struct foreground_walk {
  struct video_seek_table* table;
  uint64_t witness;
  int64_t time_ns;
  vp9_play_continue live;
  void* context;
  unsigned headers;
  LARGE_INTEGER sampled;
  int64_t slow_ticks, watermark;
  ULONGLONG paused, last_progress;
  bool slow, yielded, resumed;
};

enum { SAMPLE_HEADERS = 24, SLOW_SAMPLE_MS = 16, STALL_MS = 250, MAX_HANDOFF_MS = 15000 };

static int64_t count_watermark(struct video_seek_table* t) {
  return InterlockedCompareExchange64(&t->count_watermark, 0, 0);
}

bool video_seek_scan_position(struct video_seek_table* t, uint64_t* through, uint64_t* size) {
  if (!t || !t->stamp.size) return false;
  int64_t at = count_watermark(t);
  if (at <= 0 || (uint64_t)at > t->stamp.size) return false;
  *through = (uint64_t)at;
  *size = t->stamp.size;
  return true;
}

// A Cue can pause the ordinary forward walk, never move its file cursor.
// Call under the table lock or from the exclusive directory writer.
static bool reached_witness(const struct video_seek_table* t, uint64_t offset) {
  return offset && t->physical_count && t->physical[t->physical_count - 1] >= offset;
}

static bool seek_needs_headers(void* opaque) {
  struct foreground_walk* r = opaque;
  // Only this owner can change the published prefix until handoff.
  if (prefix_covers(r->table, r->time_ns) || reached_witness(r->table, r->witness) ||
      (r->live && !r->live(r->context))) return false;
  // Two streams seeking across a spindle can be slower than letting the
  // extent reader warm each Cluster. Require two slow windows and observed
  // progress from that reader. Timing can only change who does the work.
  // HEVC used a dedicated directory reader. Keep its foreground
  // progress independent of a possibly slow background index scan.
  if (!r->table->hevc && !r->yielded && r->headers && !(r->headers % SAMPLE_HEADERS)) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    bool slow = now.QuadPart - r->sampled.QuadPart >= r->slow_ticks;
    r->sampled = now;
    if (slow && r->slow) {
      int64_t through = count_watermark(r->table);
      if (through > r->watermark) {
        MS_TRACE(VIDEO_YIELD, r->time_ns, r->headers, r->watermark, through);
        MOONSHOT_STAGE(99, r->time_ns, r->headers, r->watermark, through, 0);
        r->yielded = true;
        r->watermark = through;
        r->paused = r->last_progress = GetTickCount64();
        return false;
      }
    }
    r->slow = slow;
  }
  ++r->headers;
  return true;
}

static void advance_for_seek(struct foreground_walk* r) {
  struct video_seek_table* t = r->table;
  int64_t time_ns = r->time_ns;
  // A paused or departed producer must never strand a request. Recover
  // once and keep going, even if hints keep trickling in or arrive stale.
  if (r->yielded && !r->resumed) {
    ULONGLONG now = GetTickCount64();
    int64_t through = count_watermark(t);
    if (through > r->watermark) {
      r->last_progress = now;
      r->watermark = through;
    }
    if (now - r->last_progress < STALL_MS && now - r->paused < MAX_HANDOFF_MS) return;
    MS_TRACE(VIDEO_RESUME, time_ns, now - r->paused, now - r->last_progress, r->watermark);
    MOONSHOT_STAGE(107, time_ns, now - r->paused, now - r->last_progress, r->watermark, 0);
    r->resumed = true;
  }
  // Never compete with an active parser or let the seek's cancellation
  // discard the count worker's state. No Cue supplies a byte position.
  if (!t->stamp.file || !TryAcquireSRWLockExclusive(&t->writer)) return;
  if (t->walk && !prefix_covers(t, time_ns) && same_file(t->walk_source, &t->stamp)) {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    r->slow_ticks = (frequency.QuadPart * SLOW_SAMPLE_MS) / 1000;
    r->watermark = count_watermark(t);
    QueryPerformanceCounter(&r->sampled);
    MS_TRACE(VIDEO_WALK_AHEAD, time_ns, r->headers, r->watermark, t->snapshots);
    MOONSHOT_STAGE(97, time_ns, t->latest ? t->latest->count : 0, t->snapshots, 0, 0);
    bool done = matroska_cluster_walk_ahead(t->walk, seek_needs_headers, r);
    // Targets within the final signed timestamp margin need the complete
    // map. Publish it here even if the audio reader is still near the start.
    if (done && (!r->live || r->live(r->context)) && same_file(t->walk_source, &t->stamp)) {
      struct matroska_cluster_map* map = matroska_cluster_walk_finish(t->walk);
      t->walk = NULL;
      publish_directory(t, map, true);
    }
    MS_TRACE(VIDEO_WALK_END, time_ns, r->headers, done, t->snapshots);
    MOONSHOT_STAGE(98, time_ns, t->latest ? t->latest->count : 0, t->snapshots, done,
                   !t->warming);
  }
  ReleaseSRWLockExclusive(&t->writer);
}

static const struct matroska_cluster_map* wait_for_clusters(FILE* source,
    struct video_seek_table* table, int64_t time_ns, vp9_play_continue live, void* context,
    bool foreground, bool* opening, uint64_t witness) {
  MS_TRACE(VIDEO_MAP_QUERY, time_ns, foreground, table != NULL, 0);
  if (!table || (live && !live(context)) || !same_file(source, &table->stamp)) return NULL;
  struct foreground_walk request = {.table = table, .time_ns = time_ns, .witness = witness,
                                     .live = live, .context = context};
  // Only decoder workers wait. A seek through the verified opening
  // needs neither the rest of the map nor any offsets claimed by Cues.
  AcquireSRWLockShared(&table->lock);
  bool early = table->warming && table->track && time_ns <= table->first_pts;
  if (table->warming && table->classic && table->first_pts <= INT64_MAX - 2000000000 &&
      time_ns <= table->first_pts + 2000000000) early = true;
#ifdef WUFFS_VIEWER_AVC
  if (table->warming && table->avc) early = avc_cue_table_opening(table->avc, time_ns);
#endif
  bool waited = false;
  while (table->warming && !early && !prefix_covers(table, time_ns) &&
         !reached_witness(table, witness)) {
    ReleaseSRWLockShared(&table->lock);
    if (live && !live(context)) return NULL;
    waited = true;
    if (foreground) {
      advance_for_seek(&request);
      if (live && !live(context)) return NULL;
    }
    AcquireSRWLockShared(&table->lock);
    if (!table->warming || prefix_covers(table, time_ns) || reached_witness(table, witness)) break;
    MS_TRACE(VIDEO_MAP_WAIT, time_ns, table->latest ? table->latest->count : 0,
             request.yielded, request.resumed);
    if (!SleepConditionVariableSRW(&table->ready, &table->lock, 16, CONDITION_VARIABLE_LOCKMODE_SHARED) &&
        GetLastError() != ERROR_TIMEOUT) break;
    MS_TRACE(VIDEO_MAP_WAKE, time_ns, table->warming, table->snapshots, 0);
  }
  const struct matroska_cluster_map* map =
      !table->warming || prefix_covers(table, time_ns) ? table->latest : NULL;
  ReleaseSRWLockShared(&table->lock);
  MS_TRACE(VIDEO_MAP_RESULT, time_ns, early, waited, map ? map->count : 0);
  if ((live && !live(context)) || (waited && !same_file(source, &table->stamp))) return NULL;
  *opening = early;
  return map;
}

const struct matroska_cluster_map* video_seek_audio_clusters(FILE* source, void* opaque,
    int64_t time_ns, vp9_play_continue live, void* context) {
  struct video_seek_table* table = opaque;
  bool opening = false;
  return table && table->stamp.file
      ? wait_for_clusters(source, table, time_ns, live, context, false, &opening, 0) : NULL;
}

#ifdef WUFFS_VIEWER_AVC
// Cues are navigation hints, never entries in the verified directory. A
// locally consistent restart does not prove that the bytes weren't hidden
// inside an earlier Void. Keep the two policies and their evidence separate.
struct local_seek {
  FILE* file;
  struct video_seek_table* table;
  struct viewer_cue starts[SEEK_WINDOWS];
  size_t count;
  int64_t target;
  uint64_t serial;
  void (*planned)(void*, int64_t);
  vp9_play_display display;
  vp9_play_continue live;
  void* context;
  bool sent, refused, audio, priority, until_motion, tried_witness;
};

// Ignore a drop above the selected Cue only when even the earliest
// possible Block at its lower end is later than the request. An adjacent
// drop necessarily witnesses a crossing back through either boundary.
// After 16 drops conservatively require the Cue past all remaining peaks.
static bool clear_of_drops(const struct local_seek* s) {
  const struct video_seek_table* t = s->table;
  int64_t cue = s->starts[s->count - 1].time_ns;
  int64_t target = s->audio ? t->local_request_ns : s->target;
  if (cue < t->overflow_peak || t->scale > INT64_MAX / 32768) return false;
  int64_t margin = (int64_t)(32768 * t->scale);
  for (size_t i = 0; i < t->drop_count; ++i) {
    if (t->drops[i].high > cue && t->drops[i].low - margin <= target) return false;
  }
  return true;
}

// A backward Cluster clock invalidates binary search on timestamps, not
// physical order. Require every restart boundary in the actual walk.
// The usual codec checks still establish the local picture.
static bool supported_local_locked(const struct local_seek* s) {
  struct video_seek_table* t = s->table;
  const struct matroska_cluster_map* known = t->latest;
  if (s->serial && s->serial != t->local_serial) return false;
  if (s->audio && (!t->local_count || t->local_pts != s->target)) return false;
  bool physical = t->reversed_time;
  if (physical) {
    if (t->strict || t->classic || !t->physical_count || (!t->warming && !t->physical_complete) ||
        s->count != (t->avc ? 2u : 1u) || !clear_of_drops(s))
      return false;
  } else if ((!t->warming && !known) || (known && known->unordered)) return false;
  size_t count = physical ? t->physical_count : known ? known->count : 0;
  for (size_t i = 0; i < s->count; ++i) {
    uint64_t pos = s->starts[i].cluster;
    size_t lo = 0, hi = count;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      uint64_t offset = physical ? t->physical[mid] : known->entries[mid].offset;
      if (offset < pos) lo = mid + 1;
      else hi = mid;
    }
    // Reject a contradicted hint even if it passed the local codec probe.
    if (lo == count) {
      if (physical || !t->warming) return false;
    } else if ((physical ? t->physical[lo] : known->entries[lo].offset) != pos) return false;
  }
  return true;
}

static bool supported_local_window(const struct local_seek* s) {
  struct video_seek_table* t = s->table;
  AcquireSRWLockShared(&t->lock);
  bool ok = supported_local_locked(s);
  ReleaseSRWLockShared(&t->lock);
  return ok;
}

static void release_local_priority(struct local_seek* s) {
  if (!s->priority) return;
  struct video_seek_table* t = s->table;
  AcquireSRWLockExclusive(&t->lock);
  if ((uint64_t)index_priority(t) == s->serial) release_priority_locked(t);
  ReleaseSRWLockExclusive(&t->lock);
  s->priority = false;
}

static bool local_continue(void* opaque) {
  struct local_seek* s = opaque;
  return !s->refused && (!s->live || s->live(s->context));
}

static void reserve_local_io_locked(struct local_seek* s) {
  struct video_seek_table* t = s->table;
  if (!t->hevc || !s->serial || s->priority || t->local_serial != s->serial ||
      t->priority_cancelled || !t->warming) return;
  // Other audio paths can depend on the directory. Only an independent
  // AC-3 replay may retain priority beyond local plan verification.
  s->until_motion = t->ac3_survey;
  t->priority_until = GetTickCount64() + (s->until_motion ? 30000 : 250);
  InterlockedExchange64(&t->priority_serial, (LONG64)s->serial);
  s->priority = true;
}

// A backward Cluster clock can first be observed during the codec probe,
// after its initial window check. In all three phases (probe, plan, first
// delivery) let the foreground advance the same independent directory to
// the Cue instead of falling back to EOF. At most one walk per request.
// Neither the Cue nor reaching it is proof: recheck the complete window,
// including any new clock drops or contradicted offsets.
static bool ensure_local_window(struct local_seek* s) {
  if (supported_local_window(s)) return true;
  struct video_seek_table* t = s->table;
  if (!s->serial || s->tried_witness || s->count != (t->avc ? 2u : 1u)) return false;
  uint64_t witness = s->starts[s->count - 1].cluster;
  AcquireSRWLockExclusive(&t->lock);
  bool resume = t->warming && t->physical_count && t->local_serial == s->serial &&
                !t->requested && !reached_witness(t, witness) && clear_of_drops(s);
  if (resume) {
    s->tried_witness = true;
    // The HEVC foreground owns the forward directory walk while seeking
    // its witness. Do not make it fight another reader at every Cluster.
    if (t->ac3_survey) reserve_local_io_locked(s);
    t->requested = true;
    t->requested_ns = s->target;
    t->requested_witness = witness;
  }
  ReleaseSRWLockExclusive(&t->lock);
  if (resume) {
    bool opening = false;
    wait_for_clusters(s->file, t, s->target, s->live, s->context, true, &opening, witness);
    AcquireSRWLockExclusive(&t->lock);
    t->requested = false;
    t->requested_witness = 0;
    ReleaseSRWLockExclusive(&t->lock);
  }
  return supported_local_window(s) && local_continue(s) && same_file(s->file, &t->stamp);
}

static void local_planned(void* opaque, int64_t pts) {
  struct local_seek* s = opaque;
  if (!s->until_motion) release_local_priority(s);
  if (!s->planned || !local_continue(s) || !ensure_local_window(s)) return;
  struct video_seek_table* t = s->table;
  if (s->serial && s->count <= sizeof(t->local_starts) / sizeof(*t->local_starts)) {
    AcquireSRWLockExclusive(&t->lock);
    if ((t->warming || t->physical_complete) && supported_local_locked(s)) {
      t->local_pts = pts;
      t->local_request_ns = s->target;
      t->local_count = s->count;
      memcpy(t->local_starts, s->starts, s->count * sizeof(*s->starts));
    }
    ReleaseSRWLockExclusive(&t->lock);
  }
  MS_TRACE(VIDEO_LOCAL_PLAN, s->target, pts, s->serial, s->count);
  s->planned(s->context, pts);
}

static bool local_display(void* opaque, const struct vp9_play_frame* f) {
  struct local_seek* s = opaque;
  if (!s->sent) {
    if (!s->until_motion) release_local_priority(s);
    if (!local_continue(s) || f->timestamp_ns < s->starts[s->count - 1].time_ns ||
        f->timestamp_ns > s->target || !same_file(s->file, &s->table->stamp) ||
        !ensure_local_window(s)) {
      MS_TRACE(VIDEO_LOCAL_REFUSED, s->target, f->timestamp_ns, s->serial, f->index);
      s->refused = true;
      return false;
    }
    s->sent = true;
    MS_TRACE(VIDEO_LOCAL_FRAME, s->target, f->timestamp_ns, s->serial, f->index);
    MOONSHOT_STAGE(109, s->target, f->timestamp_ns, s->count,
                   s->starts[s->count - 1].cluster, f->index);
  }
  return s->display(s->context, f);
}

static bool local_video_cue(struct local_seek* s) {
  struct video_seek_table* t = s->table;
  size_t lo = 0, hi = t->cue_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (t->cues[mid].time_ns <= s->target) lo = mid + 1;
    else hi = mid;
  }
  if (!lo) return false;
  const struct viewer_cue* cue = &t->cues[lo - 1];
  if (!cue->cluster || cue->cluster >= t->stamp.size ||
      (lo > 1 && (cue[-1].time_ns == cue->time_ns || cue[-1].cluster > cue->cluster)) ||
      (lo < t->cue_count && t->cues[lo].cluster < cue->cluster)) return false;
  s->starts[0] = *cue;
  s->count = 1;
  return true;
}

// Only the first delivery commits the attempt. Cancellation, lack of
// supporting data or a failed restart before then leaves the verified
// fallback intact. Never replay a second result after a callback.
static bool try_local_seek(struct local_seek* s, unsigned threads, uint64_t base,
    struct viewer_seek_info* info, const char** detail, enum vp9_video_result* result) {
  struct video_seek_table* t = s->table;
  if (!t || t->strict || !t->nominal_clock || !t->stamp.file || !s->display ||
      s->target <= 0 || !local_continue(s)) return false;
  AcquireSRWLockShared(&t->lock);
  bool attempt = (t->warming && !prefix_covers(t, s->target)) ||
                 (!t->hevc && t->physical_complete);
  // A classic preview scout may try just its own Cue, and only after
  // the directory proves that this is a top-level Cluster boundary.
  if (t->classic) attempt = !s->serial && !t->warming && t->latest && !t->latest->unordered;
  ReleaseSRWLockShared(&t->lock);
  if (!attempt || !same_file(s->file, &t->stamp)) return false;
  if (t->avc) {
    if (avc_cue_table_opening(t->avc, s->target) ||
        !avc_cue_local_windows(t->avc, s->target, t->stamp.size, s->starts,
                               SEEK_WINDOWS, &s->count)) return false;
  } else if (!t->track || s->target <= t->first_pts || !local_video_cue(s)) return false;
  if (t->classic && s->starts[0].time_ns != s->target) return false;
  if (!s->count) return false;
  if (!ensure_local_window(s)) {
    release_local_priority(s);
    return false;
  }
  if (t->hevc && s->serial && !s->priority) {
    AcquireSRWLockExclusive(&t->lock);
    reserve_local_io_locked(s);
    ReleaseSRWLockExclusive(&t->lock);
  }
  MS_TRACE(VIDEO_LOCAL_TRY, s->target, s->serial, s->count, s->starts[s->count - 1].cluster);
  MOONSHOT_STAGE(108, s->target, threads, base, s->count, s->starts[s->count - 1].cluster);
  const char* error = NULL;
  if (t->avc) {
    *result = avc_play_seek_local(s->file, threads, t->avc, s->starts, s->count, 0,
        s->target, base, info, local_planned, local_display, local_continue, s, &error);
    if (!s->until_motion || !s->sent) release_local_priority(s);
#ifdef WUFFS_VIEWER_CLASSIC
  } else if (t->classic) {
    *result = classic_seek_time(s->file, threads, t->track, s->starts, 1, s->target, base,
                                info, NULL, local_display, local_continue, s, &error);
#endif
  } else if (t->av1) {
    if (av1_play_validate_cue(s->file, t->track, s->starts, local_continue, s))
      *result = av1_play_seek_time(s->file, threads, s->starts, 1, s->target, base,
                                    info, local_display, local_continue, s, &error);
  } else if (vp9_play_validate_cue(s->file, t->track, s->starts, local_continue, s)) {
    *result = vp9_play_seek_time(s->file, threads, s->starts, 1, s->target, base,
                                  info, local_display, local_continue, s, &error);
  }
  if (s->sent) {
    *detail = error;
    return true;
  }
  if (s->serial) {
    AcquireSRWLockExclusive(&t->lock);
    if (t->local_serial == s->serial) t->local_count = 0;
    ReleaseSRWLockExclusive(&t->lock);
  }
  MS_TRACE(VIDEO_LOCAL_FAILED, s->target, s->serial, s->count, s->refused);
  MOONSHOT_STAGE(110, s->target, threads, base, s->count, s->refused);
  if (info) *info = (struct viewer_seek_info){0};
  return false;
}

static bool read_local_plan(struct local_seek* s) {
  struct video_seek_table* t = s->table;
  if (!t || !t->avc || t->strict || !t->stamp.file) return false;
  AcquireSRWLockShared(&t->lock);
  if (t->local_pts == s->target && t->local_count) {
    s->count = t->local_count;
    s->serial = t->local_serial;
    memcpy(s->starts, t->local_starts, s->count * sizeof(*s->starts));
  }
  ReleaseSRWLockShared(&t->lock);
  return s->count && supported_local_window(s);
}
#endif

// The window can recheck an already prepared session without touching
// the file. The decoder additionally checks the actual pinned handle.
uint64_t video_seek_local_serial(void* table, int64_t planned_ns) {
#ifdef WUFFS_VIEWER_AVC
  struct local_seek s = {.table = table, .target = planned_ns, .audio = true};
  return read_local_plan(&s) ? s.serial : 0;
#else
  (void)table, (void)planned_ns;
  return 0;
#endif
}

bool video_seek_local_cue(FILE* source, void* table, int64_t planned_ns, int64_t latest_ns,
                          uint64_t* offset, uint64_t* serial) {
#ifdef WUFFS_VIEWER_AVC
  struct video_seek_table* t = table;
  if (!t || !t->avc || t->strict || !t->stamp.file || !source || !offset || !serial ||
      latest_ns < 0 || latest_ns > planned_ns || !same_file(source, &t->stamp)) return false;
  struct local_seek s = {.table = t, .target = planned_ns, .audio = true};
  if (!read_local_plan(&s)) return false;
  for (size_t i = s.count; i-- > 0;) {
    if (s.starts[i].time_ns <= latest_ns) {
      *offset = s.starts[i].cluster;
      *serial = s.serial;
      return true;
    }
  }
#else
  (void)source, (void)table, (void)planned_ns, (void)latest_ns, (void)offset, (void)serial;
#endif
  return false;
}

enum vp9_video_result video_seek_time(FILE* source, unsigned threads,
    struct video_seek_table* table, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue live,
    void* context, const char** detail) {
  return video_seek_time_notify(source, threads, table, time_ns, number_base,
                                info, NULL, display, live, context, detail);
}

enum vp9_video_result video_seek_time_notify(FILE* source, unsigned threads,
    struct video_seek_table* table, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*planned)(void*, int64_t),
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  (void)planned;
  bool opening = false;
  MS_TRACE(VIDEO_TIME_SEEK, time_ns, number_base, threads, table != NULL);
  MOONSHOT_STAGE(90, time_ns, threads, number_base, 0, 0);
#ifdef WUFFS_VIEWER_AVC
#ifdef WUFFS_VIEWER_CLASSIC
  if (table && table->classic && !table->track) {
    if (!same_file(source, &table->stamp)) return VP9_VIDEO_ERROR;
    return classic_seek_time(source, threads, 0, NULL, 0, time_ns, number_base,
                             info, planned, display, live, context, detail);
  }
#endif
#ifdef WUFFS_VIEWER_TS
  if (table && table->transport) {
    if (!same_file(source, &table->stamp)) return VP9_VIDEO_ERROR;
    return avc_play_transport_seek(source, threads, time_ns, number_base, info, planned,
                                   display, live, context, detail);
  }
#endif
  if (table && number_base == (UINT64_C(1) << 48)) {
    struct local_seek s = {.file = source, .table = table, .target = time_ns,
        .planned = planned, .display = display, .live = live, .context = context};
    AcquireSRWLockExclusive(&table->lock);
    table->local_count = 0;
    release_priority_locked(table);
    table->priority_cancelled = false;
    s.serial = ++table->local_serial;
    ReleaseSRWLockExclusive(&table->lock);
    enum vp9_video_result result = VP9_VIDEO_ERROR;
    if (try_local_seek(&s, threads, number_base, info, detail, &result)) return result;
  }
#endif
  if (video_seek_needs_index(table)) {
    MS_TRACE(VIDEO_INDEX_NEEDED, time_ns, number_base, 0, 0);
    *detail = "This seek needs the video index.";
    return VP9_VIDEO_ERROR;
  }
  // Only the window decoder uses PROVISIONAL_BASE (vp9window.c).
  // A hover or an audio lookup cannot spend the foreground reserve.
  bool registered = false;
  if (table && table->nominal_clock && number_base == (UINT64_C(1) << 48)) {
    AcquireSRWLockExclusive(&table->lock);
    if (table->warming && !table->requested && !prefix_covers(table, time_ns)) {
      table->requested = registered = true;
      table->requested_ns = time_ns;
    }
    ReleaseSRWLockExclusive(&table->lock);
  }
  const struct matroska_cluster_map* map =
      wait_for_clusters(source, table, time_ns, live, context, registered, &opening, 0);
  if (registered) {
    AcquireSRWLockExclusive(&table->lock);
    table->requested = false;
    ReleaseSRWLockExclusive(&table->lock);
  }
  MS_TRACE(VIDEO_TIME_MAP, time_ns, opening, map ? map->count : 0, map && map->unordered);
  MOONSHOT_STAGE(91, time_ns, threads, opening, map ? map->count : 0, map && map->unordered);
  if (!map && !opening) {
    *detail = "This seek needs the video index.";
    return VP9_VIDEO_ERROR;
  }
  struct viewer_cue windows[SEEK_WINDOWS];
  uint64_t through = 0;
  size_t count = 1;
  if (map) count = seek_windows(map, time_ns, windows, &through);
  else windows[SEEK_WINDOWS - 1] = (struct viewer_cue){INT64_MIN, 0};
  const struct viewer_cue* starts = windows + SEEK_WINDOWS - count;
  MS_TRACE(VIDEO_WINDOWS, time_ns, count, through, count ? starts[0].cluster : 0);
  MOONSHOT_STAGE(92, time_ns, count, through, count ? starts[0].cluster : 0,
                 count ? starts[count - 1].cluster : 0);
#ifdef WUFFS_VIEWER_CLASSIC
  if (table->classic) {
    // Overlapping Cluster clocks cannot establish a local restart.
    // The full index remains authoritative outside the bounded origin.
    struct viewer_cue origin = {INT64_MIN, 0};
    if (map && map->unordered) {
      starts = &origin;
      count = 1;
    }
    return classic_seek_time(source, threads, table->track, starts, count, time_ns,
                             number_base, info, planned, display, live, context, detail);
  }
#endif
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
    enum vp9_video_result result = avc_play_seek_time(source, threads, table->avc, starts, count,
        through, time_ns, number_base, info, planned, display, live, context, detail);
    MOONSHOT_STAGE(93, result, time_ns, threads, count, through);
    return result;
  }
#endif
  (void)source, (void)threads, (void)time_ns, (void)number_base, (void)display, (void)live;
  (void)context;
  *detail = "This file has no seek table.";
  return VP9_VIDEO_ERROR;
}

enum vp9_video_result video_seek_preview_time(FILE* source, struct video_seek_table* table,
    int64_t time_ns, bool cue_only, struct viewer_seek_info* info, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail) {
  MS_TRACE(VIDEO_SEEK_PREVIEW, time_ns, cue_only, 0, 0);
#ifdef WUFFS_VIEWER_AVC
  struct local_seek s = {.file = source, .table = table, .target = time_ns,
      .display = display, .live = live, .context = context};
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  if (try_local_seek(&s, 1, 0, info, detail, &result)) return result;
#endif
  if (cue_only) return VP9_VIDEO_ERROR;
  return video_seek_time(source, 1, table, time_ns, 0, info, display, live, context, detail);
}
