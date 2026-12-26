#ifndef MOONSHOT_AV1_PLAY_H
#define MOONSHOT_AV1_PLAY_H

#include "vp9play.h"

struct viewer_cue;
struct viewer_seek_info;

// Shared by the viewer's physical ring and the ordered decoder's pin bank.
enum { AV1_PLAY_QUEUE_SLOTS = 48 };

#ifdef _WIN64
// Opt in on a forward decoder thread. Only the exact clean samples of
// its current display callback can be pinned. On success, the samples
// remain immutable until release(owner), called once from any thread.
// On failure the ordinary borrowed-frame contract applies.
void av1_play_enable_loans(void);
bool av1_play_pin(const uint8_t* samples, void** owner, void (**release)(void*));
#endif

// AV1 shares the viewer's borrowed-frame and timing contracts. The index
// and reverse cache hold codec-specific state and remain distinct C types.
bool av1_play_webm(FILE* source, unsigned threads, vp9_play_display display,
                   vp9_play_continue keep_going, void* context,
                   const char** detail);
enum vp9_video_result av1_play_webm_video(
    FILE* source, unsigned threads, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result av1_play_count_video(FILE* source, uint64_t* count,
    vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result av1_play_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue keep_going, void* context, const char** detail);
struct av1_play_index;
enum vp9_video_result av1_play_build_index(FILE* source, struct av1_play_index** index,
    vp9_play_continue keep_going, void* context, const char** detail);
void av1_play_index_retain(struct av1_play_index* index);
void av1_play_index_release(struct av1_play_index* index);
bool av1_play_index_timing(const struct av1_play_index* index, struct vp9_video_timing* timing);
bool av1_play_index_adjacent_keyframe(const struct av1_play_index* index,
    uint64_t current_frame, bool next, uint64_t* frame);
bool av1_play_index_frame_at_time(const struct av1_play_index* index,
    int64_t timestamp_ns, uint64_t* frame);
bool av1_play_index_frame_interval(const struct av1_play_index* index,
    uint64_t frame, int64_t* timestamp_ns, int64_t* end_ns);
enum vp9_video_result av1_play_webm_from(FILE* source, unsigned threads,
    const struct av1_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result av1_play_webm_reverse(FILE* source, unsigned threads,
    const struct av1_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result av1_play_webm_reverse_loop(FILE* source, unsigned threads,
    const struct av1_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);
struct av1_reverse_cache;
void av1_reverse_cache_clear(struct av1_reverse_cache** cache);
enum vp9_video_result av1_play_webm_remember(FILE* source, unsigned threads,
    const struct av1_play_index* index, uint64_t first_index, struct av1_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result av1_play_webm_seek_for_reverse(FILE* source, unsigned threads,
    struct av1_play_index* index, uint64_t first_index, struct av1_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result av1_play_webm_reverse_cached(FILE* source, unsigned threads,
    const struct av1_play_index* index, uint64_t first_index, bool loop,
    struct av1_reverse_cache** cache, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);

// Seeking by time before the index exists (video-play.h video_seek_time):
// the AV1 track and its first picture's time, the index's restart for a
// time, and a seek through the track's Cues.
bool av1_play_seek_probe(FILE* source, uint64_t* track, int64_t* first_pts,
                         vp9_play_continue keep_going, void* context);
// Local evidence only. Require a shown KEY_FRAME with an in-band
// sequence header, leaving ambiguous and delayed anchors to the index.
bool av1_play_validate_cue(FILE* source, uint64_t track, const struct viewer_cue* cue,
                           vp9_play_continue keep_going, void* context);
bool av1_play_index_restart_offset(const struct av1_play_index* index, int64_t time_ns,
                                   uint64_t* offset);
enum vp9_video_result av1_play_seek_time(FILE* source, unsigned threads,
    const struct viewer_cue* cues, size_t cue_count, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue keep_going,
    void* context, const char** detail);

#endif
