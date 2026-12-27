// Decoder-independent presentation, indexing and random access.
#ifndef MOONSHOT_CLASSIC_PLAY_H
#define MOONSHOT_CLASSIC_PLAY_H

#include "container.h"

struct classic_index;
struct classic_reverse;

enum vp9_video_result classic_build_index(FILE* file, classic_extract_fn* extract,
    struct classic_index** out, uint32_t limit, vp9_play_continue live, void* context,
    const char** detail);
// The position is a read watermark only. Never use it as a restart point.
enum vp9_video_result classic_index_observe(FILE* file, classic_extract_fn* extract,
    struct classic_index** out, uint32_t limit, vp9_play_continue live, void* context,
    const char** detail, void (*progress)(void*, uint64_t), void* observer);
void classic_index_release(struct classic_index* index);
bool classic_index_describe(const struct classic_index* index, char* text, size_t capacity);
bool classic_index_timing(const struct classic_index* index, struct vp9_video_timing* timing);
bool classic_index_frame_interval(const struct classic_index* index, uint64_t frame,
    int64_t* pts, int64_t* end);
bool classic_index_frame_at_time(const struct classic_index* index, int64_t pts, uint64_t* frame);
bool classic_index_adjacent_keyframe(const struct classic_index* index, uint64_t frame,
    bool next, uint64_t* result);
bool classic_index_restart_offset(const struct classic_index* index, int64_t pts, uint64_t* offset);

#ifdef WUFFS_VIEWER_AV1
// Positive number selects a Matroska TrackNumber. Zero selects ISO BMFF.
bool classic_seek_probe(FILE* file, uint64_t number, int64_t* first, int64_t* end,
                        vp9_play_continue live, void* context);
enum vp9_video_result classic_seek_time(FILE* file, unsigned threads, uint64_t number,
    const struct viewer_cue* starts, size_t count, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*planned)(void*, int64_t),
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
#endif

// Pass an extractor for initial playback, or a retained index for a seek.
enum vp9_video_result classic_play(FILE* file, unsigned threads, classic_extract_fn* extract,
    const struct classic_index* index, uint64_t first, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail);
// Ordinary forward playback may use bounded decode lookahead.
enum vp9_video_result classic_play_forward(FILE* file, unsigned threads, classic_extract_fn* extract,
    const struct classic_index* index, uint64_t first, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail);
void classic_reverse_clear(struct classic_reverse** cache);
enum vp9_video_result classic_prime_reverse(FILE* file, unsigned threads,
    struct classic_index* index, uint64_t first, struct classic_reverse** cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);
enum vp9_video_result classic_play_reverse(FILE* file, unsigned threads,
    const struct classic_index* index, uint64_t first, bool loop, struct classic_reverse** cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);

#endif
