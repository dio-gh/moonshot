#ifndef MOONSHOT_VP9RENDER_H
#define MOONSHOT_VP9RENDER_H

#include <stdbool.h>
#include <stdint.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

struct vp9_renderer;
struct vp9_play_frame;

enum vp9_render_result {
  VP9_RENDER_GDI,
  VP9_RENDER_D3D12,
  VP9_RENDER_BUSY,
};

struct vp9_present_statistics {
  uint32_t present_id;
  uint32_t present_refresh;
  uint32_t sync_refresh;
  int64_t sync_qpc;
  uint32_t swap_chain_generation;
  bool disjoint;  // A failed statistics call breaks delivery comparisons.
};

// A late report can arrive just after another Present. Only continue a
// confirmed one-deep sequence when the two submissions strictly bracket
// this refresh. Counts alone can't tell a late report from an extra flip.
static inline bool vp9_preroll_late_report(uint32_t lag, uint32_t presents, uint32_t refreshes,
                                           int64_t previous, int64_t earlier_return,
                                           int64_t sync, int64_t later_call, int64_t observed) {
  return lag == 2 && presents == 1 && refreshes == 1 && previous > 0 &&
         previous < earlier_return && earlier_return < sync &&
         sync < later_call && later_call < observed &&
         observed - sync < (sync - previous) / 2;
}

// A composed swap chain can consistently report the previous present.
// Count it as settled only while both counters advance together at
// constant depth. Any depth change must establish a new sequence.
static inline unsigned vp9_preroll_streak(unsigned streak, uint32_t lag, uint32_t previous_lag,
                                           uint32_t presents, uint32_t refreshes) {
  if (lag > 1) return 0;
  if (lag != previous_lag || presents != 1 || refreshes != 1) return 1;
  return streak + 1;
}

struct vp9_renderer* vp9_renderer_create(void);
void vp9_renderer_destroy(struct vp9_renderer* renderer);
void vp9_renderer_set_gdi(struct vp9_renderer* renderer, bool force);
void vp9_renderer_set_uncapped(struct vp9_renderer* renderer, bool uncapped);
// Creates the D3D12 device on a worker thread, so that the window thread
// keeps answering messages meanwhile. Until it is done, the renderer is not
// ready, and the first flip-model present then uses it. Without this call,
// the first present creates the device on the calling thread.
void vp9_renderer_prepare(struct vp9_renderer* renderer);
void vp9_renderer_set_moving(struct vp9_renderer* renderer, bool moving);
// Pass the window during WM_SIZING and NULL on leaving the sizing loop.
void vp9_renderer_set_resizing(struct vp9_renderer* renderer, HWND window);
void vp9_renderer_display_changed(struct vp9_renderer* renderer);
bool vp9_renderer_retry_due(const struct vp9_renderer* renderer);
uint32_t vp9_renderer_swap_chain_generation(const struct vp9_renderer* renderer);
bool vp9_renderer_is_d3d12(const struct vp9_renderer* renderer);
// Opt in to a separate picture surface. Call with the new aspect fit on
// WM_SIZE and before begin. In windowed mode the strip is the dedicated
// bottom band. Fullscreen overlays are part of the ordinary picture.
bool vp9_renderer_layout(struct vp9_renderer* renderer, RECT picture);
bool vp9_renderer_layout_controls(struct vp9_renderer* renderer, RECT picture, RECT strip);
// Optional fresh strip on return from fullscreen. With a target, draw
// the complete new strip into the begin() canvas immediately before this
// call. The layout and strip share a commit without consuming a video flip.
bool vp9_renderer_restore_controls(struct vp9_renderer* renderer, HWND target,
                                   RECT picture, RECT strip);
bool vp9_renderer_controls_composed(const struct vp9_renderer* renderer);
// With a video canvas, prepare controls for the same successful Present.
// With NULL, draw the controls independently and finish with update_controls.
// Uses client coordinates in both cases. NULL requests the ordinary fallback.
HDC vp9_renderer_control_canvas(struct vp9_renderer* renderer, HDC video,
                                RECT client, RECT panel, bool fullscreen);
// Premultiplied BGRA, independent of the reserved controls panel.
bool vp9_renderer_wave(struct vp9_renderer* r, HDC panel, RECT box,
                       const uint32_t* bgra, unsigned stride_pixels);
HDC vp9_renderer_hint_canvas(struct vp9_renderer* renderer, HDC panel, RECT hint);
bool vp9_renderer_update_controls(struct vp9_renderer* renderer, HWND target);
bool vp9_renderer_is_composed(const struct vp9_renderer* renderer);
bool vp9_renderer_ready(struct vp9_renderer* renderer);
// Diagnostics: why the last vp9_renderer_ready() call failed (1: the copy
// fence, 2: the swap chain's frame latency slot).
int vp9_renderer_wait_reason(const struct vp9_renderer* renderer);
bool vp9_renderer_prerolled(const struct vp9_renderer* renderer);
bool vp9_renderer_statistics(struct vp9_renderer* renderer,
                              struct vp9_present_statistics* stats);
HDC vp9_renderer_begin(struct vp9_renderer* renderer, HDC window,
                       int width, int height);
// Between begin and draw, only for BT.2020 PQ/HLG. A false result
// requests the ordinary tone-mapped canvas. The DIB is the transparent
// overlay layer when an HDR10 picture is accepted.
bool vp9_renderer_hdr10(struct vp9_renderer* renderer, HWND target,
                        const struct vp9_play_frame* picture, RECT box);
void vp9_renderer_no_overlays(struct vp9_renderer* renderer);
// CPU-only, no renderer state. Both BGRA buffers are tightly packed,
// top-down and disjoint. A worker can use this for thumbnail previews.
bool vp9_scale_bgra(uint32_t* target, int tw, int th,
                    const uint32_t* source, int sw, int sh);
void vp9_renderer_draw(struct vp9_renderer* renderer, HDC destination,
                       const BYTE* bgra, int width, int height, RECT box);
// Read immediately after VP9_RENDER_D3D12, before submitting the next picture.
int64_t vp9_renderer_present_qpc(const struct vp9_renderer* renderer);
enum vp9_render_result vp9_renderer_present(struct vp9_renderer* renderer,
    HWND target, HDC window, RECT dirty, bool has_picture, uint32_t* present_id);
int vp9_renderer_save_png(const BYTE* bgra, int width, int height,
                          const wchar_t* path);

#ifdef VP9_RENDER_TEST
bool vp9_renderer_test_device_loss(struct vp9_renderer* renderer);
unsigned vp9_renderer_test_queue_depth(const struct vp9_renderer* renderer);
unsigned vp9_renderer_test_upload_allocations(const struct vp9_renderer* renderer);
#endif

#ifdef __cplusplus
}
#endif

#endif
