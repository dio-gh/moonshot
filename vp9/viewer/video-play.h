#ifndef MOONSHOT_VIDEO_PLAY_H
#define MOONSHOT_VIDEO_PLAY_H

#include "vp9play.h"
#include "video-track.h"
#if defined(WUFFS_VIEWER_AV1) || defined(WUFFS_AV1_EXTRACT)
#include "av1-play.h"
#define VIEWER_HAS_AV1 1
#endif
#ifdef WUFFS_VIEWER_AVC
#include "avc-play.h"
#endif

#ifdef WUFFS_VIEWER_AV1
// The index owns a typed decoder index. The reverse cache is local to
// one decoder worker and is discarded on any change of media generation.
struct video_index;
struct matroska_program;
struct matroska_roster;
struct matroska_chapter_data;
struct audio_choices;
// Probe before any consumer presents the file. A successful NULL result
// selects the existing linear path. The caller owns a returned program
// until video_apply_program consumes it on success. Release a returned
// roster after applying the program. A failure rejects the entire edit.
// Only automatic mode may then offer the original, unedited presentation.
const char* video_probe_program(FILE* file, const wchar_t* path,
                                const struct matroska_chapter_data* metadata,
                                vp9_play_continue live, void* context,
                                struct matroska_program** out, struct matroska_roster** roster);
const char* video_apply_program(struct video_index** index, struct matroska_program** program,
                                struct matroska_roster* roster, const struct audio_choices* choices,
                                vp9_play_continue live, void* context);
// Borrowed for the lifetime of the retained index. NULL for linear video.
const struct matroska_program* video_index_program(const struct video_index* index);
// Borrowed. NULL unless the approved edition spans multiple sources.
// Retain the roster or its index before handing it to another worker.
struct matroska_roster* video_index_roster(const struct video_index* index);
typedef struct {
  size_t chapter_source;
  struct vp9_reverse_cache* vp9;
  struct av1_reverse_cache* av1;
#ifdef WUFFS_VIEWER_AVC
  struct avc_reverse_cache* avc;
#endif
  // Keep the worker's layout stable for tools linking a combined build.
  struct classic_reverse* classic;
  struct av2_reverse* av2;
} video_reverse_cache;

bool video_reverse_cache_active(const video_reverse_cache* cache);
void video_reverse_cache_clear(video_reverse_cache* cache);
bool video_index_is_av1(const struct video_index* index);
bool video_index_is_av2(const struct video_index* index);
struct video_views {
  uint32_t selected, count;
  const wchar_t* name;
};
struct video_views video_index_views(const struct video_index* index);
bool video_index_fast_preview(const struct video_index* index);
bool video_index_nal_preview(const struct video_index* index);
// A short ASCII description of the indexed track, such as its codec.
bool video_index_describe(const struct video_index* index, char* text, size_t capacity);
enum vp9_video_result video_build_index(FILE* source, struct video_index** out,
    vp9_play_continue live, void* context, const char** detail);
enum vp9_video_result video_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue live, void* context, const char** detail);
enum vp9_video_result video_count_video(FILE* source, uint64_t* count,
    vp9_play_continue live, void* context, const char** detail);
void video_index_retain(struct video_index* index);
void video_index_release(struct video_index* index);
bool video_index_timing(const struct video_index* index, struct vp9_video_timing* timing);
bool video_index_frame_interval(const struct video_index* index, uint64_t frame,
    int64_t* pts, int64_t* end);
// A cost hint for a forward seek within the current GOP. Never authorizes a restart.
bool video_index_prefers_restart(const struct video_index* index, uint64_t position,
                                 uint64_t target);
// Find an actual shown keyframe strictly on the requested side of current_frame.
bool video_index_adjacent_keyframe(const struct video_index* index,
    uint64_t current_frame, bool next, uint64_t* frame);
bool video_index_frame_at_time(const struct video_index* index, int64_t pts, uint64_t* frame);
// Seeking by time before the index exists (avc_play_seek_time).
// A directory may still serve audio when video requires the index.
struct video_seek_table;
// The count worker may publish the immutable timeline as soon as begin
// succeeds. It must keep its reference and call finish exactly once, even
// on cancellation, to release any decode worker waiting on the directory.
// Configure before opening media. The table retains its policy for this open.
void video_seek_set_strict(bool strict);
// True for a selected video track with TrackTimestampScale above one.
bool video_seek_needs_index(const struct video_seek_table* table);
bool video_seek_allows_local(const struct video_seek_table* table);
struct video_seek_table* video_seek_begin(FILE* source, vp9_play_continue live, void* context);
bool video_seek_finish(FILE* source, struct video_seek_table* table, vp9_play_continue live, void* context);
// Optional, count worker only. Until finish returns, leave source exclusively
// with this parser and keep live/context callable from the foreground decoder.
// A sequential reader on its own handle may signal progress. A foreground seek can
// advance the same walk independently. Finish covers any omitted progress.
bool video_seek_interleave(FILE* source, struct video_seek_table* table,
                           vp9_play_continue live, void* context);
void video_seek_progress(void* table, uint64_t through);
// Count worker only. AC-3 replay can run from a published checkpoint
// independently of the count worker, even with an incomplete directory.
void video_seek_ac3_survey(struct video_seek_table* table, bool active);
#ifdef WUFFS_VIEWER_CLASSIC
// Use the classic or HEVC MKV index pass as the sequential reader. Finish the
// directory on the original handle even when the alternate open fails.
bool video_seek_index_interleave(FILE* source, struct video_seek_table* table,
                                  vp9_play_continue live, void* context);
struct video_index* video_seek_interleaved_index(FILE* alternate, struct video_seek_table* table,
                                                 vp9_play_continue live, void* context);
#endif
// Snapshot of the last sequential scan position and total source size.
// This says nothing about how many previews have been decoded.
bool video_seek_scan_position(struct video_seek_table* table, uint64_t* through, uint64_t* size);
struct matroska_observer;
// Count worker only. Use an independent handle on the same input. Finish
// consumes the observer even on cancellation. NULL means build normally.
struct matroska_observer* video_seek_survey(FILE* source, struct video_seek_table* table,
                                            vp9_play_continue live, void* context);
struct video_index* video_seek_survey_finish(struct matroska_observer* observer);
struct matroska_cluster_map;
// Borrowed until the retained seek table is released. Never wait here.
const struct matroska_cluster_map* video_seek_clusters(FILE* source, struct video_seek_table* table);
// On a worker: join the count worker's walk if this time needs it. A
// request in the verified opening can simply run linearly from the start.
const struct matroska_cluster_map* video_seek_audio_clusters(FILE* source, void* table,
    int64_t time_ns, vp9_play_continue live, void* context);
// For experimental AAC-LC restarts only, never for the verified history.
uint64_t video_seek_local_serial(void* table, int64_t planned_ns);
bool video_seek_local_cue(FILE* source, void* table, int64_t planned_ns, int64_t latest_ns,
                          uint64_t* offset, uint64_t* serial);
// Optional simple labels only. Pass a zeroed result and release its bytes.
bool video_seek_late_chapters(FILE* file, struct video_seek_table* table,
    struct matroska_chapter_data* data, vp9_play_continue live, void* context);
struct video_seek_table* video_seek_prepare(FILE* source, vp9_play_continue live, void* context);
void video_seek_retain(struct video_seek_table* table);
void video_seek_release(struct video_seek_table* table);
// Called when the foreground decoder is cancelled, superseded or closed.
void video_seek_resume_index(struct video_seek_table* table);
// Target has advanced under its playback clock, or paused at the requested frame.
void video_seek_motion(struct video_seek_table* table);
// Optional work may yield to a foreground Cue seek. Never waits for a lock.
bool video_seek_priority_pending(struct video_seek_table* table);
// The first picture's time, and the end time (INT64_MIN when unknown).
void video_seek_span(const struct video_seek_table* table, int64_t* first_pts, int64_t* end_pts);
// Before the index, the Cues are the keyframe table: the time of the nearest
// Cue point strictly after (next) or before pts, for a seek by time there.
bool video_seek_adjacent_cue(const struct video_seek_table* table, int64_t pts, bool next,
                             int64_t* time_ns);
// Shows the pictures an indexed run shows from the picture at time_ns, numbered
// from number_base.
enum vp9_video_result video_seek_time(FILE* source, unsigned threads,
    struct video_seek_table* table, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue live,
    void* context, const char** detail);
enum vp9_video_result video_seek_preview_time(FILE* source, struct video_seek_table* table,
    int64_t time_ns, bool cue_only, struct viewer_seek_info* info, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail);
// Optional notification on the decoder worker. The target PTS is a hint
// for preparing paused audio, never permission to start either clock.
enum vp9_video_result video_seek_time_notify(FILE* source, unsigned threads,
    struct video_seek_table* table, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*planned)(void*, int64_t),
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
// Where the index restarts for the picture at time_ns (viewer_seek_info).
bool video_index_restart_offset(const struct video_index* index, int64_t time_ns,
                                uint64_t* offset);
// H.264: whether a long-term frame may be held at the index's restart for
// the picture at time_ns, so that a strict check from there does not count
// and the index restarts further back. Scans slice headers (the file
// session keeps what it scanned). False when not answered or cancelled.
bool video_index_restart_held(const struct video_index* index, FILE* source, int64_t time_ns,
                              bool* held, vp9_play_continue live, void* context);
enum vp9_video_result video_webm_preview(FILE* source, unsigned threads, const struct video_index* index,
    uint64_t first, vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
// Like video_webm_preview, but the callback must stop after the requested picture.
enum vp9_video_result video_webm_sample(FILE* source, unsigned threads, const struct video_index* index,
    uint64_t first, vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
enum vp9_video_result video_webm_remember(FILE* source, unsigned threads,
    const struct video_index* index, uint64_t first, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
enum vp9_video_result video_webm_seek_for_reverse(FILE* source, unsigned threads,
    struct video_index* index, uint64_t first, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
enum vp9_video_result video_webm_reverse_cached(FILE* source, unsigned threads,
    const struct video_index* index, uint64_t first, bool loop, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
#else
// The standalone decoder checks also exercise this exact UI and renderer.
#ifdef WUFFS_AV1_EXTRACT
#define VIDEO_BACKEND(name) av1_##name
#else
#define VIDEO_BACKEND(name) vp9_##name
#endif
#define video_index VIDEO_BACKEND(play_index)
typedef struct VIDEO_BACKEND(reverse_cache)* video_reverse_cache;
#define video_reverse_cache_clear VIDEO_BACKEND(reverse_cache_clear)
#define video_build_index VIDEO_BACKEND(play_build_index)
#define video_scan_video VIDEO_BACKEND(play_scan_video)
#define video_count_video VIDEO_BACKEND(play_count_video)
#define video_index_retain VIDEO_BACKEND(play_index_retain)
#define video_index_release VIDEO_BACKEND(play_index_release)
#define video_index_timing VIDEO_BACKEND(play_index_timing)
#define video_index_frame_interval VIDEO_BACKEND(play_index_frame_interval)
#define video_index_adjacent_keyframe VIDEO_BACKEND(play_index_adjacent_keyframe)
#define video_index_frame_at_time VIDEO_BACKEND(play_index_frame_at_time)
#define video_webm_remember VIDEO_BACKEND(play_webm_remember)
#define video_webm_preview(f, n, i, start, ...) video_webm_remember(f, n, i, start, NULL, __VA_ARGS__)
#define video_webm_sample video_webm_preview
#define video_webm_seek_for_reverse VIDEO_BACKEND(play_webm_seek_for_reverse)
#define video_webm_reverse_cached VIDEO_BACKEND(play_webm_reverse_cached)
static inline bool video_reverse_cache_active(const video_reverse_cache* cache) {
  return *cache != NULL;
}
struct video_seek_table;
static inline struct video_seek_table* video_seek_prepare(FILE* source, vp9_play_continue live,
                                                          void* context) {
  (void)source, (void)live, (void)context;
  return NULL;
}
#define video_seek_begin video_seek_prepare
static inline bool video_seek_needs_index(const struct video_seek_table* table) {
  (void)table;
  return false;
}
static inline bool video_seek_finish(FILE* source, struct video_seek_table* table,
                                    vp9_play_continue live, void* context) {
  (void)source, (void)table, (void)live, (void)context;
  return false;
}
static inline void video_seek_retain(struct video_seek_table* table) { (void)table; }
static inline void video_seek_release(struct video_seek_table* table) { (void)table; }
static inline void video_seek_resume_index(struct video_seek_table* table) { (void)table; }
static inline void video_seek_motion(struct video_seek_table* table) { (void)table; }
static inline bool video_seek_priority_pending(struct video_seek_table* table) {
  (void)table; return false;
}
static inline void video_seek_ac3_survey(struct video_seek_table* table, bool active) {
  (void)table; (void)active;
}
static inline bool video_seek_adjacent_cue(const struct video_seek_table* table, int64_t pts,
                                           bool next, int64_t* time_ns) {
  (void)table, (void)pts, (void)next, (void)time_ns;
  return false;
}
static inline void video_seek_span(const struct video_seek_table* table, int64_t* first_pts,
                                   int64_t* end_pts) {
  (void)table;
  *first_pts = 0;
  *end_pts = INT64_MIN;
}
struct viewer_seek_info;
static inline enum vp9_video_result video_seek_time(FILE* source, unsigned threads,
    struct video_seek_table* table, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue live,
    void* context, const char** detail) {
  (void)info;
  (void)source, (void)threads, (void)table, (void)time_ns, (void)number_base, (void)display;
  (void)live, (void)context;
  *detail = "This build has no seek table.";
  return VP9_VIDEO_ERROR;
}
static inline bool video_index_nal_preview(const struct video_index* index) {
  (void)index;
  return false;
}
static inline bool video_index_fast_preview(const struct video_index* index) {
  (void)index;
#ifdef WUFFS_AV1_EXTRACT
  return false;
#else
  return true;
#endif
}
static inline bool video_index_is_av1(const struct video_index* index) {
  (void)index;
#ifdef WUFFS_AV1_EXTRACT
  return true;
#else
  return false;
#endif
}
#endif

#endif
