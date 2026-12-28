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
  // Non-null av1.i420 points into pixels or an immutable decoder cell.
  // Moving the descriptor transfers ownership of both resources.
  struct vp9_play_frame av1;
  // Native pictures can carry the BGRA conversion for the viewport, made on
  // the decode thread and stored at view_offset within pixels,
  // so the window thread only draws. view_width 0: no conversion stored.
  uint32_t view_offset;  // In cells from pixels.
  uint32_t view_width;
  uint32_t view_height;
  bool view_hdr10;  // True only for a converted view in R10G10B10A2 PQ.
  void* native_owner;
  void (*release_native)(void*);
};

bool vp9_bitmap_convert(struct bitmap* bitmap, const struct vp9_play_frame* frame);
// Single-worker preview of the padded 8-bit VP9 callback, in the combined viewer.
bool vp9_preview_i420(struct bitmap*, const struct vp9_play_frame*, int tw, int th);
// Row bands of vp9_bitmap_convert run on up to this many threads (default 1).
void vp9_bitmap_convert_threads(unsigned threads);
unsigned vp9_bitmap_convert_thread_count(void);
bool av1_store(struct bitmap*, const struct vp9_play_frame*);
// av1_store plus the viewport conversion for the box tw x th (none if 0).
bool av1_store_view(struct bitmap*, const struct vp9_play_frame*, int tw, int th);
bool av1_convert(struct bitmap*, const struct vp9_play_frame*, int tw, int th);
bool av1_convert_single(struct bitmap*, const struct vp9_play_frame*, int tw, int th);
// Single-worker SDR. Always fuses the scale if both axes shrink at least 2:1.
bool av1_preview_view(struct bitmap*, const struct vp9_play_frame*, int tw, int th);
bool av1_store_output(struct bitmap*, const struct vp9_play_frame*, int tw, int th, bool hdr10);
bool av1_convert_output(struct bitmap*, const struct vp9_play_frame*, int tw, int th, bool hdr10);
// The size av1_convert produces for this viewport box.
void av1_view_size(const struct vp9_play_frame*, int tw, int th, uint32_t* w, uint32_t* h);

// A conversion at native size is valid for any viewport. A conversion
// that already sampled the picture can only serve its own exact box.
// The caller invalidates scratch->width when selecting a different frame.
static inline bool vp9_view_fits(const struct bitmap* frame, uint32_t width, uint32_t height,
                                 int tw, int th) {
  return width && height &&
         ((width == frame->width && height == frame->height) ||
          (width == (unsigned)tw && height == (unsigned)th));
}

// Borrow a view of the queued picture or the caller's scratch allocation.
// Only pixels, width and height in view are used by the renderer.
static inline bool vp9_native_view(struct bitmap* view, struct bitmap* scratch,
                                   const struct bitmap* frame, int tw, int th, bool hdr10) {
  if (frame->view_hdr10 == hdr10 &&
      vp9_view_fits(frame, frame->view_width, frame->view_height, tw, th)) {
    view->pixels = frame->pixels + frame->view_offset;
    view->width = frame->view_width;
    view->height = frame->view_height;
    return true;
  }
  if ((scratch->view_hdr10 != hdr10 ||
       !vp9_view_fits(frame, scratch->width, scratch->height, tw, th)) &&
      !av1_convert_output(scratch, &frame->av1, tw, th, hdr10)) return false;
  view->pixels = scratch->pixels;
  view->width = scratch->width;
  view->height = scratch->height;
  return true;
}

unsigned av1_queue_limit(size_t frame_bytes, unsigned ahead);
FILE* vp9_open_source(const wchar_t* path);
// --test-index-delay MS: hold the index back, so that a short test clip
// shows the state before the index exists. Zero normally.
extern unsigned vp9_test_index_delay_ms;
enum vp9_chapter_mode { CHAPTERS_OFF, CHAPTERS_STRICT, CHAPTERS_AUTO };
int vp9_show_window(const wchar_t* path, unsigned threads, bool diagnose,
                    const wchar_t* trace_path, bool match_refresh, bool force_gdi, bool uncapped,
                    unsigned ahead, enum vp9_chapter_mode ordered_chapters, bool no_settings);
void vp9_startup_error(const wchar_t* message);

#endif
