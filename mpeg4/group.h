// Optional parallel B output for inspected MPEG-4 picture spans.
// Packed AVI can supply two disjoint spans from the same packet.
// The caller owns the serial decoder and always decodes anchors on it.
#ifndef MOONSHOT_MPEG4_GROUP_H
#define MOONSHOT_MPEG4_GROUP_H

#include "../classic/codec.h"

enum { M4_B_SLOTS = 2, M4_INPUT_LIMIT = 4 * 1024 * 1024 };
struct m4_group;
struct m4_result {
  struct vp9_play_frame frame;
  const char* error;
};

// Streaming follows every anchor including the first. Indexed playback
// snapshots the serial decoder after its opening callback and follows
// only subsequent anchors. Any resource failure permits falling back to
// serial decode after running the retained B pictures, if any.
// Only streaming supplies a configuration, along with the full input allowance.
struct m4_group* m4_group_open(void* decoder, const struct classic_config* stream, size_t input_limit);
void m4_group_close(struct m4_group* g);
bool m4_group_follow(struct m4_group* g, const uint8_t* src, size_t size);
bool m4_group_retain(struct m4_group* g, unsigned slot, const uint8_t* src, size_t size);

// Decode 1..M4_B_SLOTS retained B pictures in parallel with an optional
// next anchor. Returns only after joining all workers. The caller must
// honor output and error order. Each B is borrowed until the next run
// or close. The anchor follows the normal serial decoder borrowing rule.
void m4_group_run(struct m4_group* g, unsigned count, struct m4_result* b,
                  const uint8_t* src, size_t size, struct m4_result* anchor);

// Whole coded VOPs in indexed or sequential ISO playback. The caller
// owns all I/O, display order, completion checks and cancellation.
struct m4_wave;
struct m4_wave* m4_wave_open(void* decoder, const struct vp9_play_frame* delayed, size_t input_limit);
const char* m4_wave_decode(struct m4_wave* q, const uint8_t* src, size_t size, bool b,
                           struct vp9_play_frame* f);
bool m4_wave_order(struct m4_wave* q, const struct vp9_play_frame* f, uint64_t ordinal, int64_t pts);
bool m4_wave_take(struct m4_wave* q, bool drain, struct m4_result* out);
const char* m4_wave_close(struct m4_wave* q, bool cancel);

#endif
