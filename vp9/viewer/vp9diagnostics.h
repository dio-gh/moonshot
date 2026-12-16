#ifndef MOONSHOT_VP9DIAGNOSTICS_H
#define MOONSHOT_VP9DIAGNOSTICS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <windows.h>

struct vp9_trace_frame {
  long media_generation;
  long decoder_generation;
  uint64_t cycle;
  uint64_t index;
  int64_t source_pts_ns;
  int64_t presentation_pts_ns;
  int64_t paint_qpc;
  int64_t estimated_media_ns;
  int64_t paint_ns;
  int64_t begin_ns;
  int64_t draw_ns;
  int64_t overlay_ns;
  int64_t blit_ns;
  int64_t end_ns;
  uint32_t present_id;
  uint32_t present_refresh;
  uint32_t sync_refresh;
  uint32_t swap_chain_generation;
  int64_t sync_qpc;
  bool clock_available;
  bool wasapi_clock;
  uint64_t wasapi_qpc_100ns;
  int64_t wasapi_media_ns;
  bool paused;
  uint64_t dropped_frames;  // Cumulative late pictures replaced before display.
  uint64_t decoder_jumps;   // Cumulative keyframe catch-up restarts.
};

struct vp9_trace {
  FILE* file;
  struct vp9_trace_frame* frames;
  size_t count;
  uint64_t omitted;
  wchar_t* events_path;  // TRACE.catchup.tsv, written as catch-up decisions happen.
  FILE* events;
};

bool vp9_trace_open(struct vp9_trace* trace, const wchar_t* path);
void vp9_trace_paint(struct vp9_trace* trace, const struct vp9_trace_frame* frame);
struct vp9_present_statistics;
bool vp9_trace_feedback(struct vp9_trace* trace, const struct vp9_present_statistics* stats);
bool vp9_trace_finish(struct vp9_trace* trace, int64_t qpc_frequency);
// Append one tab-separated catch-up decision under the given header.
void vp9_trace_event(struct vp9_trace* trace, const char* header, const char* line);

enum { VP9_REFRESH_DIAGNOSTICS = WM_APP + 2 };
// The dialog is owned by owner. Its close handler clears *dialog.
bool vp9_diagnostics_show(HWND owner, HWND* dialog, const wchar_t* report);
void vp9_diagnostics_update(HWND dialog, const wchar_t* report);

#endif
