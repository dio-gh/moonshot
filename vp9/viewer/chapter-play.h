#ifndef MOONSHOT_CHAPTER_PLAY_H
#define MOONSHOT_CHAPTER_PLAY_H

#include "../../ebml/matroska_resolver.h"
#include "audio-output.h"
#include "video-play.h"

// A single-source presentation over an immutable, retained decoder index.
// Keep source coordinates private. All public coordinates are presented ones.
struct chapter_video;

// Enforce a separate aggregate budget for additional decoder indexes.
enum vp9_video_result video_build_bounded_index(FILE* source, struct video_index** out,
    uint32_t limit, vp9_play_continue live, void* context, const char** detail);

// Bind an ordered program to the decoder's validated source timeline. The
// adapter takes ownership of program only on success and retains source.
const char* chapter_video_open(struct matroska_program* program,
                               struct video_index* source, struct matroska_roster* roster,
                               const struct audio_choices* choices, vp9_play_continue live,
                               void* context, struct chapter_video** out);
void chapter_video_close(struct chapter_video* video);
const struct matroska_program* chapter_program(const struct chapter_video* video);
struct matroska_roster* chapter_roster(const struct chapter_video* video);
const struct chapter_video* video_index_chapters(const struct video_index* index);
bool chapter_timing(const struct chapter_video* video, struct vp9_video_timing* timing);
bool chapter_frame_at(const struct chapter_video* video, int64_t pts, uint64_t* frame);
bool chapter_interval(const struct chapter_video* video, uint64_t frame,
                      int64_t* pts, int64_t* end);
bool chapter_adjacent_key(const struct chapter_video* video, uint64_t current,
                          bool next, uint64_t* frame);

enum chapter_direction { CHAPTER_FORWARD, CHAPTER_REVERSE, CHAPTER_PRIME_REVERSE };
enum vp9_video_result chapter_play_video(
    FILE* file, unsigned threads, const struct chapter_video* video, uint64_t first,
    enum chapter_direction direction, bool loop, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail);

typedef enum audio_decode_result (*chapter_decode_audio)(
    FILE*, uint64_t, int64_t, audio_emit_pcm, audio_continue, void*, const char**);

// Decodes only through native audio callbacks. The original source decoder
// restores its own state before the start of each occurrence. Inputs and
// outputs are on the mixer's 48 kHz timeline, before any device conversion.
enum audio_decode_result chapter_play_audio(
    FILE* file, const struct video_index* index, uint64_t track,
    int64_t start_ns, chapter_decode_audio decode, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail);

#endif
