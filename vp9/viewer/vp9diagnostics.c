#define WIN32_LEAN_AND_MEAN
#include "vp9desktop.h"
#include "vp9diagnostics.h"
#include "vp9render.h"

#include <fcntl.h>
#include <inttypes.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

enum { TRACE_CAPACITY = 32768, REPORT = 101, COPY = 102, REFRESH = 103 };

// All diagnostic outputs are new files, including optional side streams.
static FILE* trace_create(const wchar_t* path) {
  HANDLE handle = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, NULL);
  if (handle == INVALID_HANDLE_VALUE) return NULL;
  int descriptor = _open_osfhandle((intptr_t)handle, _O_BINARY | _O_WRONLY);
  if (descriptor < 0) {
    CloseHandle(handle);
    return NULL;
  }
  FILE* file = _fdopen(descriptor, "wb");
  if (!file) _close(descriptor);
  return file;
}

bool vp9_trace_open(struct vp9_trace* trace, const wchar_t* path) {
  trace->frames = calloc(TRACE_CAPACITY, sizeof *trace->frames);
  if (!trace->frames) return false;
  trace->file = trace_create(path);
  if (!trace->file) {
    free(trace->frames);
    trace->frames = NULL;
    return false;
  }
  size_t length = wcslen(path);
  trace->events_path = malloc((length + 16) * sizeof *trace->events_path);
  if (trace->events_path) {
    wmemcpy(trace->events_path, path, length);
    wmemcpy(trace->events_path + length, L".catchup.tsv", 13);
  }
  return true;
}

void vp9_trace_paint(struct vp9_trace* trace, const struct vp9_trace_frame* frame) {
  if (trace->count) {
    const struct vp9_trace_frame* previous = &trace->frames[trace->count - 1];
    // Distinct seeks before the index is ready reuse a provisional frame
    // number. A repaint of the old picture can already have the new decoder
    // generation. Keep the replacement even when it reuses that number.
    if (previous->source_pts_ns == frame->source_pts_ns &&
        previous->presentation_pts_ns == frame->presentation_pts_ns &&
        previous->media_generation == frame->media_generation &&
        previous->decoder_generation == frame->decoder_generation &&
        previous->swap_chain_generation == frame->swap_chain_generation &&
        previous->cycle == frame->cycle && previous->index == frame->index) return;
  }
  if (trace->count == TRACE_CAPACITY) {
    ++trace->omitted;
    return;
  }
  trace->frames[trace->count++] = *frame;
}

void vp9_trace_event(struct vp9_trace* trace, const char* header, const char* line) {
  if (!trace->file || !trace->events_path) return;
  if (!trace->events) {
    trace->events = trace_create(trace->events_path);
    if (!trace->events) {
      free(trace->events_path);
      trace->events_path = NULL;
      return;
    }
    fprintf(trace->events, "%s\n", header);
  }
  fprintf(trace->events, "%s\n", line);
  fflush(trace->events);
}

bool vp9_trace_feedback(struct vp9_trace* trace, const struct vp9_present_statistics* stats) {
  for (size_t i = trace->count; i > 0; --i) {
    struct vp9_trace_frame* row = &trace->frames[i - 1];
    if (!row->present_id) continue;
    if (row->swap_chain_generation < stats->swap_chain_generation) break;
    if (row->swap_chain_generation != stats->swap_chain_generation) continue;
    if (row->present_id == stats->present_id) {
      row->present_refresh = stats->present_refresh;
      row->sync_refresh = stats->sync_refresh;
      row->sync_qpc = stats->sync_qpc;
      return true;
    }
    if (row->present_id < stats->present_id) break;
  }
  return false;
}

bool vp9_trace_finish(struct vp9_trace* trace, int64_t qpc_frequency) {
  if (!trace->file) return true;
  FILE* file = trace->file;
  fprintf(file, "# qpc_frequency=%" PRId64 "\n# omitted=%" PRIu64 "\n",
          qpc_frequency, trace->omitted);
  fputs("media_generation\tdecoder_generation\tcycle\tframe\tsource_pts_ns\t"
        "presentation_pts_ns\tpaint_qpc\testimated_media_ns\tpaint_ns\tpaused\t"
        "begin_ns\tdraw_ns\toverlay_ns\tblit_ns\tend_ns\t"
        "present_id\tpresent_refresh\tsync_refresh\tsync_qpc\tswap_chain_generation\twasapi_clock\t"
        "wasapi_qpc_100ns\twasapi_media_ns\tdropped_frames\tdecoder_jumps\n", file);
  for (size_t i = 0; i < trace->count; ++i) {
    const struct vp9_trace_frame* row = &trace->frames[i];
    fprintf(file, "%ld\t%ld\t%" PRIu64 "\t%" PRIu64 "\t%" PRId64 "\t%" PRId64 "\t%" PRId64 "\t",
            row->media_generation, row->decoder_generation, row->cycle, row->index,
            row->source_pts_ns, row->presentation_pts_ns, row->paint_qpc);
    if (row->clock_available) fprintf(file, "%" PRId64, row->estimated_media_ns);
    fprintf(file, "\t%" PRId64 "\t%u\t%" PRId64 "\t%" PRId64 "\t%" PRId64
        "\t%" PRId64 "\t%" PRId64, row->paint_ns, row->paused ? 1u : 0u,
        row->begin_ns, row->draw_ns, row->overlay_ns, row->blit_ns, row->end_ns);
    fputc('\t', file);
    if (row->present_id) fprintf(file, "%" PRIu32, row->present_id);
    if (row->sync_qpc) fprintf(file, "\t%" PRIu32 "\t%" PRIu32 "\t%" PRId64,
                             row->present_refresh, row->sync_refresh, row->sync_qpc);
    else fputs("\t\t\t", file);
    fputc('\t', file);
    if (row->swap_chain_generation) fprintf(file, "%" PRIu32, row->swap_chain_generation);
    fprintf(file, "\t%u\t", row->wasapi_clock ? 1u : 0u);
    if (row->wasapi_qpc_100ns) {
      fprintf(file, "%" PRIu64 "\t%" PRId64, row->wasapi_qpc_100ns, row->wasapi_media_ns);
    } else {
      fputc('\t', file);
    }
    fprintf(file, "\t%" PRIu64 "\t%" PRIu64 "\n", row->dropped_frames, row->decoder_jumps);
  }
  bool okay = !ferror(file);
  if (fclose(file)) okay = false;
  if (trace->events && fclose(trace->events)) okay = false;
  free(trace->events_path);
  free(trace->frames);
  *trace = (struct vp9_trace){0};
  return okay;
}

static void diagnostics_layout(HWND window, int width, int height) {
  const int margin = 12;
  const int button_width = 92;
  const int button_height = 30;
  int row = max(margin, height - margin - button_height);
  SetWindowPos(GetDlgItem(window, REPORT), NULL, margin, margin,
      max(1, width - 2 * margin), max(1, row - 2 * margin), SWP_NOZORDER | SWP_NOACTIVATE);
  SetWindowPos(GetDlgItem(window, COPY), NULL, margin, row, button_width, button_height,
      SWP_NOZORDER | SWP_NOACTIVATE);
  SetWindowPos(GetDlgItem(window, REFRESH), NULL, 2 * margin + button_width, row,
      button_width, button_height, SWP_NOZORDER | SWP_NOACTIVATE);
}

static LRESULT CALLBACK diagnostics_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
  switch (message) {
    case WM_NCCREATE:
      SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
      break;
    case WM_CREATE: {
      vp9_apply_caption_theme(window);
      HINSTANCE instance = GetModuleHandleW(NULL);
      HWND report = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", NULL,
          WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE |
          ES_READONLY | ES_AUTOVSCROLL, 0, 0, 0, 0, window, (HMENU)(INT_PTR)REPORT,
          instance, NULL);
      HWND copy = CreateWindowExW(0, L"BUTTON", L"&Copy report", WS_CHILD | WS_VISIBLE |
          WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)(INT_PTR)COPY, instance, NULL);
      HWND refresh = CreateWindowExW(0, L"BUTTON", L"&Refresh", WS_CHILD | WS_VISIBLE |
          WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0, window, (HMENU)(INT_PTR)REFRESH, instance, NULL);
      if (!report || !copy || !refresh) return -1;
      HFONT font = GetStockObject(DEFAULT_GUI_FONT);
      SendMessageW(report, WM_SETFONT, (WPARAM)font, FALSE);
      SendMessageW(copy, WM_SETFONT, (WPARAM)font, FALSE);
      SendMessageW(refresh, WM_SETFONT, (WPARAM)font, FALSE);
      return 0;
    }
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
      vp9_apply_caption_theme(window);
      break;
    case WM_SIZE:
      diagnostics_layout(window, LOWORD(l), HIWORD(l));
      return 0;
    case WM_GETMINMAXINFO: {
      MINMAXINFO* size = (MINMAXINFO*)l;
      size->ptMinTrackSize = (POINT){250, 170};
      return 0;
    }
    case WM_COMMAND:
      if (LOWORD(w) == COPY) {
        HWND report = GetDlgItem(window, REPORT);
        SendMessageW(report, EM_SETSEL, 0, -1);
        SendMessageW(report, WM_COPY, 0, 0);
        SendMessageW(report, EM_SETSEL, 0, 0);
        return 0;
      }
      if (LOWORD(w) == REFRESH) {
        SendMessageW(GetWindow(window, GW_OWNER), VP9_REFRESH_DIAGNOSTICS, 0, 0);
        return 0;
      }
      if (LOWORD(w) == IDCANCEL) {
        DestroyWindow(window);
        return 0;
      }
      break;
    case WM_NCDESTROY: {
      HWND* owner_slot = (HWND*)GetWindowLongPtrW(window, GWLP_USERDATA);
      if (owner_slot && *owner_slot == window) *owner_slot = NULL;
      break;
    }
  }
  return DefWindowProcW(window, message, w, l);
}

bool vp9_diagnostics_show(HWND owner, HWND* dialog, const wchar_t* report) {
  if (!*dialog) {
    const wchar_t name[] = L"Wuffs VP9 Diagnostics";
    WNDCLASSEXW type = {0};
    type.cbSize = sizeof type;
    type.lpfnWndProc = diagnostics_proc;
    type.hInstance = GetModuleHandleW(NULL);
    type.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    type.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    type.lpszClassName = name;
    if (!RegisterClassExW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    RECT anchor = {0};
    GetWindowRect(owner, &anchor);
    *dialog = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT, name,
        L"Playback diagnostics", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,
        anchor.left, anchor.top, 560, 390, owner, NULL, type.hInstance, dialog);
    if (!*dialog) return false;
  }
  vp9_diagnostics_update(*dialog, report);
  ShowWindow(*dialog, SW_SHOW);
  return true;
}

void vp9_diagnostics_update(HWND dialog, const wchar_t* report) {
  if (dialog) SetDlgItemTextW(dialog, REPORT, report);
}
