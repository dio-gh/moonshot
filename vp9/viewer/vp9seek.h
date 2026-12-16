#ifndef MOONSHOT_VP9_SEEK_H
#define MOONSHOT_VP9_SEEK_H

#include <stdbool.h>
#include <stdint.h>
#include <wchar.h>
#include <windows.h>

struct vp9_seek_position {
  bool by_frame;
  uint64_t frame;
  int64_t time_ns;
};

// Times are measured from the first presentation. Frame numbers are one-based
// in the dialog and zero-based in the returned position.
bool vp9_parse_seek_position(const wchar_t* text, struct vp9_seek_position* position);
bool vp9_choose_seek_position(HWND owner, uint64_t current_frame,
                             struct vp9_seek_position* position);

#endif
