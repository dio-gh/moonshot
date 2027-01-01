#ifndef MOONSHOT_VIEWER_AV2_PLAY_H
#define MOONSHOT_VIEWER_AV2_PLAY_H

#include "vp9play.h"
#include "carrier.h"

// Track selection and packet order are local to the opened source. Do
// not retain a source FILE, callback or output pointer beyond the call.
struct av2_selection {
  enum av2_carrier_kind kind;
  uint64_t track;
  uint32_t view;  // 0 selects the first texture. Otherwise one-based.
};
struct av2_reverse;
enum av2_direction { AV2_FORWARD, AV2_PRIME, AV2_REVERSE };

enum vp9_video_result av2_play_index(FILE* file, struct av2_selection selected,
    struct av2_carrier** out, vp9_play_continue live, void* context, const char** detail);
// Optional extraction for an application with a specific operating point.
// View numbers always refer to the unfiltered textures. Omitted layers
// never silently select another view. NULL retains the complete XLayer.
enum vp9_video_result av2_play_index_point(FILE* file, struct av2_selection selected,
    const struct av2_point* point, struct av2_carrier** out, vp9_play_continue live,
    void* context, const char** detail);
bool av2_play_describe(const struct av2_carrier* index, char* text, size_t capacity);
bool av2_play_at(const struct av2_carrier* index, int64_t pts, uint64_t* frame);
bool av2_play_interval(const struct av2_carrier* index, uint64_t frame, int64_t* pts, int64_t* end);
bool av2_play_timing(const struct av2_carrier* index, struct vp9_video_timing* timing);
bool av2_play_key(const struct av2_carrier* index, uint64_t frame, bool next, uint64_t* key);
bool av2_play_restart(const struct av2_carrier* index, int64_t pts, uint64_t* byte_offset);

void av2_play_clear(struct av2_reverse** cache);
enum vp9_video_result av2_play_run(FILE* file, unsigned threads, struct av2_selection selected,
    const struct av2_carrier* index, uint64_t first, enum av2_direction direction, bool loop,
    struct av2_reverse** cache, vp9_play_display display, vp9_play_continue live, void* context,
    const char** detail);

// Private to the forward dispatch. A speculative group must start at a
// verified reset or seek from one, produce [first,end), and verify drain.
// All other outcomes require cancellation or ordinary sequential replay.
enum vp9_video_result av2_play_group(FILE* file, unsigned threads, const struct av2_carrier* index,
    uint32_t first, uint32_t end, uint32_t budget, vp9_play_display display, vp9_play_continue live,
    void* context, const char** detail);
#endif
