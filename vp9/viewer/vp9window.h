#ifndef MOONSHOT_VP9WINDOW_H
#define MOONSHOT_VP9WINDOW_H

#include "vp9play.h"

// Shared by the window's aspect box and the headless --bench conversion.
// Inputs are positive. Round down, with a minimum extent of one pixel.
static inline void vp9_fit_viewport(int width, int height, uint32_t rw, uint32_t rh,
                                    int* tw, int* th) {
  int fit_width = width;
  int fit_height = height;
  if ((uint64_t)width * rh > (uint64_t)height * rw) {
    fit_width = (int)(((uint64_t)height * rw) / rh);
  } else {
    fit_height = (int)(((uint64_t)width * rh) / rw);
  }
  if (!fit_width) fit_width = 1;
  if (!fit_height) fit_height = 1;
  *tw = fit_width;
  *th = fit_height;
}

struct bitmap {
  uint32_t* pixels;
  size_t capacity;
  uint32_t width;
  uint32_t height;
  uint32_t render_width;
  uint32_t render_height;
  int64_t timestamp_ns;
  int64_t presentation_ns;
  uint64_t index;
  uint64_t cycle;
  // Non-null av1.i420 points to our own pixels, which then store native
  // planar samples rather than BGRA. Copying a bitmap transfers ownership.
  struct vp9_play_frame av1;
  // Native pictures can carry the BGRA conversion for the viewport, made on
  // the decode thread and stored after the samples in the same allocation,
  // so the window thread only draws. view_width 0: no conversion stored.
  uint32_t view_offset;  // In cells from pixels.
  uint32_t view_width;
  uint32_t view_height;
  bool view_hdr10;  // True only for a converted view in R10G10B10A2 PQ.
};

bool vp9_bitmap_convert(struct bitmap* bitmap, const struct vp9_play_frame* frame);
// Row bands of vp9_bitmap_convert run on up to this many threads (default 1).
void vp9_bitmap_convert_threads(unsigned threads);
unsigned vp9_bitmap_convert_thread_count(void);
bool av1_store(struct bitmap*, const struct vp9_play_frame*);
// av1_store plus the viewport conversion for the box tw x th (none if 0).
bool av1_store_view(struct bitmap*, const struct vp9_play_frame*, int tw, int th);
bool av1_convert(struct bitmap*, const struct vp9_play_frame*, int tw, int th);
bool av1_store_output(struct bitmap*, const struct vp9_play_frame*, int tw, int th, bool hdr10);
bool av1_convert_output(struct bitmap*, const struct vp9_play_frame*, int tw, int th, bool hdr10);
// The size av1_convert produces for this viewport box.
void av1_view_size(const struct vp9_play_frame*, int tw, int th, uint32_t* w, uint32_t* h);
unsigned av1_queue_limit(size_t frame_bytes, unsigned ahead);
FILE* vp9_open_source(const wchar_t* path);
// --test-index-delay MS: hold the index back, so that a short test clip
// shows the state before the index exists. Zero normally.
extern unsigned vp9_test_index_delay_ms;
enum vp9_chapter_mode { CHAPTERS_OFF, CHAPTERS_STRICT, CHAPTERS_AUTO };
int vp9_show_window(const wchar_t* path, unsigned threads, bool diagnose,
                    const wchar_t* trace_path, bool match_refresh, bool force_gdi, bool uncapped,
                    unsigned ahead, enum vp9_chapter_mode ordered_chapters);
void vp9_startup_error(const wchar_t* message);

#endif
