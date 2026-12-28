#ifndef MOONSHOT_AVC_PLAY_H
#define MOONSHOT_AVC_PLAY_H

#include "vp9play.h"

#ifdef WUFFS_VIEWER_SUBTITLES
// Optional callback for the calling decoder thread only. Bind for one
// foreground decode and clear before returning to the worker loop.
struct matroska_observer;
typedef struct matroska_observer* (*avc_text_source)(FILE* input);
void avc_bind_text_source(avc_text_source source);
#endif

// AVC or HEVC from an MP4 or Matroska track through its Wuffs decoder. It
// shares the viewer's borrowed-frame, index and reverse-cache contracts with
// VP9 and AV1. Display indices count the pictures inside the movie edit in
// composition order. Decoding restarts at sync samples. A Matroska source
// (EBML magic at byte zero) plays the track that viewer_detect_video selects,
// with block timestamps as presentation times and keyframe flags as syncs.
// NAL-based codecs that share this indexer and presenter.
bool avc_play_supported_mp4(uint32_t codec);
// A continuation polled inside the shared marking scan must not wait.
bool avc_play_marking_locked(void);
// Strict by default. Only the interactive player opts into timeline
// markers for independently verified missing MP4 video samples.
extern bool avc_play_recover_zeros;
struct avc_play_index;
enum vp9_video_result avc_play_build_index(FILE* source, struct avc_play_index** index,
    vp9_play_continue keep_going, void* context, const char** detail);
// Limit Matroska sample growth while indexing an additional linked source.
enum vp9_video_result avc_play_build_bounded_index(FILE* source, struct avc_play_index** index,
    uint32_t matroska_limit, vp9_play_continue keep_going, void* context, const char** detail,
    void (*progress)(void*, uint64_t), void* observer);
void avc_play_index_retain(struct avc_play_index* index);
void avc_play_index_release(struct avc_play_index* index);
bool avc_play_index_timing(const struct avc_play_index* index, struct vp9_video_timing* timing);
bool avc_play_index_prefers_restart(const struct avc_play_index* index, uint64_t position,
                                    uint64_t target);
bool avc_play_index_adjacent_keyframe(const struct avc_play_index* index,
    uint64_t current_frame, bool next, uint64_t* frame);
bool avc_play_index_frame_at_time(const struct avc_play_index* index,
    int64_t timestamp_ns, uint64_t* frame);
bool avc_play_index_frame_interval(const struct avc_play_index* index,
    uint64_t frame, int64_t* timestamp_ns, int64_t* end_ns);
enum vp9_video_result avc_play_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue keep_going, void* context, const char** detail);
// A short ASCII description such as "H.264 High, 1920x1080, Matroska track 1".
bool avc_play_index_is_h264(const struct avc_play_index* index);
bool avc_play_index_describe(const struct avc_play_index* index, char* text, size_t capacity);

// The AVC or HEVC TrackNumber that plays from a Matroska file: viewer_detect_video's
// choice or, when Info or Tracks follow the Clusters, the first enabled
// default AVC or HEVC track the SeekHead leads to, else the first one. Restores the
// file position. VP9_VIDEO_NO_TRACK when another codec's track is selected.
enum vp9_video_result avc_play_matroska_track(FILE* source, uint64_t* track,
    vp9_play_continue keep_going, void* context, const char** detail);

// Forward from first_index to the end. Without an index, an MP4 call builds
// a private one, which needs only the sample tables. A Matroska call without
// an index streams the blocks in file order from the start and numbers the
// pictures as they leave the decoder, which must be the index's order.
enum vp9_video_result avc_play_from(FILE* source, unsigned threads,
    const struct avc_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);
// Indexed one-picture preview. The display callback must stop after this picture.
enum vp9_video_result avc_play_sample(FILE* source, unsigned threads,
    const struct avc_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);

// Decode-level skipping during forward playback. When a run's display
// callback is avc_play_skip_display, avc_play_skip_nonref is asked before
// each non-reference access unit (every slice with nal_ref_idc 0) whose
// picture has display index `index`. Returning true skips its decode. The
// display callback then receives that index in display order as a frame with
// `skipped` set and no samples. No later picture reads a non-reference one,
// so the others decode exactly as before.
typedef bool (*avc_play_skip_query)(void* context, uint64_t index);
extern avc_play_skip_query avc_play_skip_nonref;

// Whether restarts at non-IDR sync samples are checked (strict reference
// accounting, checked_restart in avc-play.c). On by default; --seek-test
// --no-restart-check turns it off to show what the checks change.
extern bool avc_play_restart_checks;
// Restart check passes run so far; a cached verdict runs none.
extern volatile long avc_play_check_passes;
extern vp9_play_display avc_play_skip_display;
enum { AVC_SKIPPED_PENDING = 64 };

// Seeking by time before an index exists, with or without Matroska Cues.
// The table holds track identity, timing and optional key navigation times.
// A window of block headers from a verified earlier Cluster through the
// second random-access block after the time gives the latest sync block that
// precedes, in decoding order, every block shown at or after the picture at
// that time and is itself shown no later (order_samples). Blocks before the
// window are taken to be shown before it. Shown pictures are those an indexed
// run shows from the picture at time_ns, numbered from number_base.
struct avc_cue_table;
struct matroska_observer;
// Optional, synchronous collection during a pinned AAC extent scan.
struct matroska_observer* avc_play_survey(FILE* source, const struct avc_cue_table* table,
                                           vp9_play_continue live, void* context);
struct avc_play_index* avc_play_survey_finish(struct matroska_observer* observer);
// VP9_VIDEO_UNSUPPORTED: not Matroska AVC or HEVC, invalid timestamp scale, or a
// track whose blocks may fail to decode.
enum vp9_video_result avc_play_cue_table(FILE* source, struct avc_cue_table** out, uint64_t* scale,
    bool* hevc, bool* nominal_clock, bool* expanded_clock, vp9_play_continue keep_going,
    void* context, const char** detail);
void avc_cue_table_retain(struct avc_cue_table* table);
void avc_cue_table_release(struct avc_cue_table* table);
// The first picture's time and, from Info's Duration, the end (INT64_MIN
// when the file has no Duration).
void avc_cue_table_span(const struct avc_cue_table* table, int64_t* first_pts, int64_t* end_pts);
// True if the existing opening scan supplies the complete plan from byte zero.
bool avc_cue_table_opening(const struct avc_cue_table* table, int64_t time_ns);
// The nearest Cue time strictly after (next) or before pts.
bool avc_cue_table_adjacent(const struct avc_cue_table* table, int64_t pts, bool next,
                            int64_t* time_ns);
// Bounded local hints in ascending order, ending at the last video Cue at
// or before time_ns. The caller checks file identity and directory conflicts.
// A local check alone cannot establish ancestry from the Segment start.
bool avc_cue_local_windows(const struct avc_cue_table* table, int64_t time_ns, uint64_t size,
                           struct viewer_cue* starts, size_t capacity, size_t* count);
// The file offset of the block where the index restarts for the picture at
// time_ns.
bool avc_play_index_restart_offset(const struct avc_play_index* index, int64_t time_ns,
                                   uint64_t* offset);
// Whether a long-term frame may be held at that restart (video-play.h
// video_index_restart_held).
bool avc_play_index_long_term_held(const struct avc_play_index* index, FILE* source,
                                   int64_t time_ns, bool* held, vp9_play_continue live, void* context);
// Samples the long-term scan has read so far (--seek-test).
extern volatile long avc_play_marking_reads;
#ifdef WUFFS_VIEWER_TS
// Bounded opening seek from the first TS packet, before the index is ready.
enum vp9_video_result avc_play_transport_seek(FILE* source, unsigned threads,
    int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*notify_target)(void*, int64_t),
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
#endif
enum vp9_video_result avc_play_seek_time(FILE* source, unsigned threads,
    const struct avc_cue_table* table, const struct viewer_cue* starts, size_t count,
    uint64_t through, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*notify_target)(void*, int64_t),
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);
// Use only with avc_cue_local_windows, through = 0. If rejected before
// display, the caller can retry from verified Cluster windows.
enum vp9_video_result avc_play_seek_local(FILE* source, unsigned threads,
    const struct avc_cue_table* table, const struct viewer_cue* starts, size_t count,
    uint64_t through, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*notify_target)(void*, int64_t),
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);

struct avc_reverse_cache;
void avc_reverse_cache_clear(struct avc_reverse_cache** cache);
enum vp9_video_result avc_play_remember(FILE* source, unsigned threads,
    const struct avc_play_index* index, uint64_t first_index, struct avc_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result avc_play_seek_for_reverse(FILE* source, unsigned threads,
    struct avc_play_index* index, uint64_t first_index, struct avc_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);
// Consumes the caller's cache even on cancellation or failure.
enum vp9_video_result avc_play_reverse_cached(FILE* source, unsigned threads,
    const struct avc_play_index* index, uint64_t first_index, bool loop,
    struct avc_reverse_cache** cache, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);

#endif
