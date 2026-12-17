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
};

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
void vp9_renderer_display_changed(struct vp9_renderer* renderer);
bool vp9_renderer_retry_due(const struct vp9_renderer* renderer);
uint32_t vp9_renderer_swap_chain_generation(const struct vp9_renderer* renderer);
bool vp9_renderer_is_d3d12(const struct vp9_renderer* renderer);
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
void vp9_renderer_draw(struct vp9_renderer* renderer, HDC destination,
                       const BYTE* bgra, int width, int height, RECT box);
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
