// Subtitle renderer for the Moonshot viewer: draws the events of a
// struct sub_track (subtitle/subtitle_track.h) over the video rectangle of
// the paint canvas.
//
// Text is laid out with libass/VSFilter semantics (PlayRes scaling, numpad
// alignment, margins, \pos, \move, wrap styles 0..3, fades, layers and
// collision stacking) and rasterized with the OS text stack (GDI+ outline
// paths, antialiased). Each event is rendered once into a premultiplied
// 32bpp bitmap; paints only position it and composite it with a constant
// alpha (fades) through GdiAlphaBlend. PGS bitmaps are scaled once per box
// size into the same cache.
//
// Threading: rasterizing runs on a worker thread owned by the renderer; the
// paint thread never rasterizes. sub_renderer_draw copies each event it
// needs (active now, or starting within the lookahead) into a job, and
// composites only rasters that are ready. An active event whose raster is
// not ready yet is skipped for that paint (or drawn from a raster of an
// earlier box size, stretched, while a resize re-renders it) and appears in
// a later paint. The worker renders active events first, then the lookahead
// in start order, and drops jobs that the latest draw no longer asked for
// (seek, track switch, resize).
//
// Call draw, reset, set_notify and the font functions from one thread (the
// paint thread). The caller holds whatever lock guards the track during
// sub_renderer_draw; the worker never reads the track, so event arrays may
// be reallocated between calls. Caches are keyed by track, event index,
// the event's timing fields, a hash of its content and the box size.
#ifndef MOONSHOT_SUBTITLE_RENDER_H
#define MOONSHOT_SUBTITLE_RENDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

struct sub_track;
struct sub_event;
struct sub_renderer;

// Starts the worker thread (which starts GDI+ for the renderer's lifetime).
// Cheap: no GDI+ work on the calling thread. Returns NULL on failure.
struct sub_renderer* sub_renderer_create(void);
// Stops the worker (it finishes the raster in progress) and frees everything.
void sub_renderer_destroy(struct sub_renderer* r);
// Drop every cached raster and queued job (track switched or freed). Does
// not wait for the worker.
void sub_renderer_reset(struct sub_renderer* r);
// Before the first paint, use the fitted picture size for the same bounded
// hint. The normal draw still checks the exact track, event and layout.
void sub_renderer_prepare_opening(struct sub_renderer* r, const struct sub_track* track,
                                  int64_t t_ns, int width, int height);
// Optional paint-thread hint at seek acceptance. Hold the track lock as
// for draw. Queues a small batch using the last painted layout. selected_ns
// is the PTS of the currently selected picture, even if it has yet to paint.
// Never waits for the worker or changes which events the paint displays.
// False only if the renderer lock was busy. True does not promise a raster.
bool sub_renderer_prepare_seek(struct sub_renderer* r, const struct sub_track* track,
                               int64_t t_ns, int64_t selected_ns);
void sub_renderer_prepare_draft(struct sub_renderer* r, const struct sub_track* track,
                                const struct sub_event* event);
// Draw the events of `track` active at t_ns (start <= t < end) over canvas;
// video_box is the video rectangle in canvas pixels. Returns the number of
// events drawn. track may be NULL (draws nothing and drops the caches).
// canvas may be NULL: then only the jobs are queued (nothing is drawn).
// Never rasterizes: the cost is selection, copying new events and
// compositing ready rasters.
int sub_renderer_draw(struct sub_renderer* r, HDC canvas, RECT video_box,
                      const struct sub_track* track, int64_t t_ns);
// For anamorphic video, supply the decoded picture dimensions before
// display-aspect correction. Zeroes mean square pixels, as above. Native
// ASS/SSA uses this aspect only when the script omits LayoutRes.
// Reverse changes only which inactive events the worker prepares next.
int sub_renderer_draw_video(struct sub_renderer* r, HDC canvas, RECT video_box,
                            const struct sub_track* track, int64_t t_ns,
                            uint32_t storage_w, uint32_t storage_h, int reverse);
// Block until the worker has rendered every job the last draw queued (and
// processed queued fonts). For tests and diagnostics.
void sub_renderer_flush(struct sub_renderer* r);
// When window is not NULL, the worker invalidates it (InvalidateRect) when it
// finishes a raster of an event that the latest draw found active, or when
// fonts change: a paused picture then gets its subtitles without user input.
// Pass NULL while playing (the next frame's paint picks the raster up).
void sub_renderer_set_notify(struct sub_renderer* r, HWND window);

// Statistics of the last draw call, for tests and diagnostics.
struct sub_renderer_stats {
  uint32_t active;          // events active at t (capped)
  uint32_t active_total;    // matches before the per-paint limit
  uint32_t drawn;           // events composited
  uint32_t rendered;        // rasters the worker finished since the previous draw
  uint32_t pending;         // active events without a raster for this box (not ready)
  uint32_t fallback;        // of those, drawn stretched from another box size or font set
  uint32_t lookahead;       // upcoming events wanted ahead of time
  uint32_t queued;          // jobs waiting or in progress after the call
  uint32_t copied;          // events copied into new jobs by this call
  uint64_t cache_bytes;     // bytes of cached rasters after the call
  uint32_t cache_entries;
  uint64_t worker_total;    // rasters the worker finished since creation
  uint64_t active_serial;   // newest raster among the active events' (its worker_total), for tests
};
void sub_renderer_get_stats(const struct sub_renderer* r, struct sub_renderer_stats* stats);

// Fonts from Matroska attachments or ASS [Fonts]. The worker validates
// them with the Wuffs gate. It registers accepted fonts with GDI
// (AddFontMemResourceEx, process-private) and adds
// them to a GDI+ private collection that family lookup searches before the
// installed fonts; rasters made before are re-rendered. Returns false only
// when the font could not be queued. sub_renderer_add_font copies the bytes;
// sub_renderer_add_font_borrowed does not: bytes must stay immutable until
// sub_renderer_clear_fonts or sub_renderer_destroy returns. Clear them when
// the file is closed (clear waits for the worker to release them); destroy
// clears them too.
bool sub_renderer_add_font(struct sub_renderer* r, const void* data, size_t size);
bool sub_renderer_add_font_borrowed(struct sub_renderer* r, const void* data, size_t size);
// Drop the old source's rasters and queue a font clear before the next
// source. Never waits for rasterization. Keep all source data alive until
// sub_renderer_clear_fonts (synchronous) or destroy returns.
void sub_renderer_switch_source(struct sub_renderer* r);
void sub_renderer_clear_fonts(struct sub_renderer* r);

#ifdef __cplusplus
}
#endif

#endif
