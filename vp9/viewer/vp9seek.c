#define WIN32_LEAN_AND_MEAN
#include "vp9desktop.h"
#include "vp9seek.h"

#include <wctype.h>

enum { SEEK_INPUT = 101, SEEK_HINT = 102 };

static bool seek_integer(const wchar_t** cursor, uint64_t* value) {
  const wchar_t* text = *cursor;
  if (*text < L'0' || *text > L'9') return false;
  uint64_t result = 0;
  do {
    unsigned digit = (unsigned)(*text++ - L'0');
    if (result > (UINT64_MAX - digit) / 10) return false;
    result = result * 10 + digit;
  } while (*text >= L'0' && *text <= L'9');
  *cursor = text;
  *value = result;
  return true;
}

bool vp9_parse_seek_position(const wchar_t* text, struct vp9_seek_position* position) {
  struct vp9_seek_position result = {0};
  while (iswspace(*text)) ++text;
  result.by_frame = *text == L'#';
  if (result.by_frame) ++text;
  uint64_t whole;
  if (!seek_integer(&text, &whole)) return false;
  if (result.by_frame) {
    if (!whole) return false;
    result.frame = whole - 1;
  } else {
    const uint64_t max_seconds = INT64_MAX / UINT64_C(1000000000);
    for (unsigned part = 0; *text == L':'; ++part) {
      if (part == 2 || whole > max_seconds / 60) return false;
      uint64_t field;
      ++text;
      if (!seek_integer(&text, &field) || field >= 60) return false;
      whole = whole * 60 + field;
    }
    uint64_t fraction = 0;
    if (*text == L'.') {
      unsigned digits = 0;
      ++text;
      while (*text >= L'0' && *text <= L'9' && digits < 9) {
        fraction = fraction * 10 + (unsigned)(*text++ - L'0');
        ++digits;
      }
      if (!digits) return false;
      for (; digits < 9; ++digits) fraction *= 10;
    }
    if (whole > (INT64_MAX - fraction) / UINT64_C(1000000000)) return false;
    result.time_ns = (int64_t)(whole * UINT64_C(1000000000) + fraction);
  }
  while (iswspace(*text)) ++text;
  if (*text) return false;
  *position = result;
  return true;
}

static WORD* append_text(WORD* dest, const wchar_t* text) {
  do {
    *dest++ = *text;
  } while (*text++);
  return dest;
}

static WORD* append_control(WORD* dest, short x, short y, short w, short h,
                            WORD id, WORD type, DWORD style, const wchar_t* label) {
  DLGITEMTEMPLATE* item = (DLGITEMTEMPLATE*)(((uintptr_t)dest + 3u) & ~(uintptr_t)3u);
  *item = (DLGITEMTEMPLATE){WS_CHILD | WS_VISIBLE | style, 0, x, y, w, h, id};
  dest = (WORD*)(item + 1);
  *dest++ = 0xFFFF;
  *dest++ = type;
  dest = append_text(dest, label);
  *dest++ = 0;
  return dest;
}

struct seek_dialog {
  uint64_t current_frame;
  int64_t audio_elapsed_ns;
  struct vp9_seek_position result;
};

static INT_PTR CALLBACK seek_dialog_proc(HWND dialog, UINT message, WPARAM w, LPARAM l) {
  if (message == WM_INITDIALOG) {
    vp9_apply_caption_theme(dialog);
    struct seek_dialog* seek = (struct seek_dialog*)l;
    SetWindowLongPtrW(dialog, DWLP_USER, (LONG_PTR)seek);
    // UINT64_MAX: the frame number is unknown (no index yet).
    wchar_t current[40] = L"";
    if (seek->audio_elapsed_ns >= 0) {
      uint64_t ms = (uint64_t)seek->audio_elapsed_ns / 1000000;
      swprintf(current, sizeof current / sizeof *current, L"%llu:%02u.%03u",
          (unsigned long long)(ms / 60000), (unsigned)(ms / 1000 % 60), (unsigned)(ms % 1000));
    } else if (seek->current_frame != UINT64_MAX) {
      swprintf(current, sizeof current / sizeof *current, L"#%llu",
          (unsigned long long)(seek->current_frame + 1));
    }
    SetDlgItemTextW(dialog, SEEK_INPUT, current);
    HWND input = GetDlgItem(dialog, SEEK_INPUT);
    SendMessageW(input, EM_SETLIMITTEXT, 63, 0);
    SetFocus(input);
    SendMessageW(input, EM_SETSEL, 0, -1);
    return FALSE;
  }
  if (message == WM_SETTINGCHANGE || message == WM_THEMECHANGED || message == WM_SYSCOLORCHANGE) {
    vp9_apply_caption_theme(dialog);
    return FALSE;
  }
  if (message == WM_COMMAND && LOWORD(w) == IDOK) {
    struct seek_dialog* seek = (struct seek_dialog*)GetWindowLongPtrW(dialog, DWLP_USER);
    wchar_t input[64];
    if (!GetDlgItemTextW(dialog, SEEK_INPUT, input, 64) ||
        !vp9_parse_seek_position(input, &seek->result) ||
        (seek->audio_elapsed_ns >= 0 && seek->result.by_frame)) {
      SetDlgItemTextW(dialog, SEEK_HINT, seek->audio_elapsed_ns >= 0 ? L"Enter a time such as 1:02.500." :
                      L"Enter a time such as 1:02.500 or a frame such as #120.");
      SetFocus(GetDlgItem(dialog, SEEK_INPUT));
      return TRUE;
    }
    EndDialog(dialog, IDOK);
    return TRUE;
  }
  if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
    EndDialog(dialog, IDCANCEL);
    return TRUE;
  }
  return FALSE;
}

bool vp9_choose_seek_position(HWND owner, uint64_t current_frame, int64_t audio_elapsed_ns,
                             struct vp9_seek_position* position) {
  union {
    DWORD aligned;
    WORD data[256];
  } storage = {0};
  DLGTEMPLATE* dialog = (DLGTEMPLATE*)storage.data;
  *dialog = (DLGTEMPLATE){WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER | DS_SETFONT,
                          0, 4, 0, 0, 215, 72};
  WORD* next = (WORD*)(dialog + 1);
  *next++ = 0;
  *next++ = 0;
  next = append_text(next, L"Go to position");
  *next++ = 9;
  next = append_text(next, L"Segoe UI");
  next = append_control(next, 8, 8, 199, 13, SEEK_HINT, 0x82, SS_LEFT,
                        audio_elapsed_ns >= 0 ? L"Enter a time such as 1:02.500." :
                        L"Enter a time such as 1:02.500 or a frame such as #120.");
  next = append_control(next, 8, 24, 199, 14, SEEK_INPUT, 0x81,
                        WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, L"");
  next = append_control(next, 106, 49, 48, 14, IDOK, 0x80,
                        WS_TABSTOP | BS_DEFPUSHBUTTON, L"Go");
  append_control(next, 159, 49, 48, 14, IDCANCEL, 0x80,
                 WS_TABSTOP | BS_PUSHBUTTON, L"Cancel");
  struct seek_dialog state = {current_frame, audio_elapsed_ns, {0}};
  if (DialogBoxIndirectParamW(GetModuleHandleW(NULL), dialog, owner, seek_dialog_proc,
                              (LPARAM)&state) != IDOK) return false;
  *position = state.result;
  return true;
}
