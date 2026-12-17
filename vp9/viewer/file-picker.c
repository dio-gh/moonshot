#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include "file-picker.h"

#include <shobjidl.h>
#include <commctrl.h>
#include <stdlib.h>
#include <wchar.h>

#pragma comment(lib, "comctl32.lib")

static bool drive_letter(wchar_t c) {
  return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

static bool drive_path(const wchar_t* p) {
  return drive_letter(p[0]) && p[1] == L':' && p[2] == L'\\';
}

static bool unc_tail(const wchar_t* p) {
  if (!*p || *p == L'\\' || *p == L'.' || *p == L'?') return false;
  const wchar_t* share = wcschr(p, L'\\');
  return share && share[1] && share[1] != L'\\';
}

// Restrict absolute results (including WM_DROPFILES) to Win32 files. A
// colon may identify a drive, never a URL, Shell command or alternate stream.
static bool file_picker_is_file_path(const wchar_t* path) {
  if (!path || !*path) return false;
  if (drive_path(path)) return !wcschr(path + 2, L':');
  if (path[0] != L'\\' || path[1] != L'\\') return false;
  if (path[2] != L'?') return unc_tail(path + 2) && !wcschr(path + 2, L':');
  if (path[3] != L'\\') return false;
  const wchar_t* rest = path + 4;
  if (drive_path(rest)) return !wcschr(rest + 2, L':');
  if (wcschr(rest, L':')) return false;
  if (!_wcsnicmp(rest, L"UNC\\", 4)) return unc_tail(rest + 4);
  // \\?\Volume{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}\...
  if (_wcsnicmp(rest, L"Volume{", 7)) return false;
  for (int i = 0; i < 36; ++i) {
    wchar_t c = rest[i + 7];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != L'-') return false;
    } else if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') ||
                 (c >= L'A' && c <= L'F'))) return false;
  }
  return rest[43] == L'}' && rest[44] == L'\\';
}

bool file_picker_drop(HDROP drop, wchar_t* path, UINT capacity) {
  UINT n = DragQueryFileW(drop, 0, NULL, 0);
  return n && n < capacity && DragQueryFileW(drop, 0, path, capacity) == n &&
         file_picker_is_file_path(path);
}

// Relative file names, quotes and environment variables are useful in the
// picker. Never hand a scheme (including file: or shell:) to the Shell.
// Validate the whole string, including a possible second quoted selection.
static bool plain_name(const wchar_t* p) {
  while (*p == L' ' || *p == L'"' || *p == L'\t') ++p;
  if (!wcsncmp(p, L"\\\\.\\", 4)) return false;
  if (!wcsncmp(p, L"\\\\?\\", 4)) {
    p += 4;
    if (!_wcsnicmp(p, L"GLOBALROOT\\", 11)) return false;
  }
  if (drive_letter(p[0]) && p[1] == L':') {
    p += 2;
    if (p[0] == L'/' && p[1] == L'/') return false;
  }
  return !wcschr(p, L':');
}

enum { NAME_LIMIT = 32768 };

static bool typed_name_ok(const wchar_t* text) {
  if (!plain_name(text)) return false;
  if (!wcschr(text, L'%')) return true;
  DWORD n = ExpandEnvironmentStringsW(text, NULL, 0);
  if (!n || n > NAME_LIMIT) return false;
  wchar_t* expanded = malloc(n * sizeof(*expanded));
  if (!expanded) return false;
  bool ok = (ExpandEnvironmentStringsW(text, expanded, n) == n) && plain_name(expanded);
  free(expanded);
  return ok;
}

// Shell navigation may return virtual folders such as This PC, with a
// parsing name starting with ::{CLSID}. They aren't file selections.
static bool folder_ok(IShellItem* folder) {
  wchar_t* name = NULL;
  if (!folder || FAILED(IShellItem_GetDisplayName(folder, SIGDN_DESKTOPABSOLUTEPARSING, &name)) ||
      !name) return false;
  bool ok = !wcsncmp(name, L"::{", 3) ? !wcsstr(name, L"://") : typed_name_ok(name);
  CoTaskMemFree(name);
  return ok;
}

// Request the file-system path without binding to a stream. The OS may
// access a user-selected share or hydrate a cloud placeholder.
static wchar_t* local_path(IShellItem* item) {
  SFGAOF attributes = 0;
  wchar_t* path = NULL;
  if (FAILED(IShellItem_GetAttributes(item, SFGAO_FILESYSTEM, &attributes)) ||
      !(attributes & SFGAO_FILESYSTEM) ||
      FAILED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path))) return NULL;
  if (!file_picker_is_file_path(path)) {
    CoTaskMemFree(path);
    return NULL;
  }
  return path;
}

static const wchar_t refusal[] =
    L"Moonshot does not open or save web addresses. Choose a file or folder on a drive, "
    L"a network share or a cloud folder.";

// IFileDialog can start resolving a name as soon as the edit changes,
// before IDOK, OnFolderChanging or OnFileOk. Reject schemes in the edit
// notification before it reaches the shell. This also covers paste and IME
// composition without inspecting the clipboard or interpreting keystrokes.
// The dialog is modal and its controls live on this UI thread.
static IFileDialog* active;
static HWND owner;
static bool warning;

static void refuse(HWND window) {
  // The shell restores folders and initializes its controls before Show
  // makes the dialog visible. Keep rejecting invalid names and navigation,
  // but don't place a modal warning over a hidden picker during startup.
  if (warning || !window || !IsWindowVisible(window)) return;
  warning = true;
  MessageBoxW(window, refusal, L"Moonshot", MB_OK | MB_ICONWARNING);
  warning = false;
}

static bool edit_ok(HWND edit) {
  SetLastError(ERROR_SUCCESS);
  int length = GetWindowTextLengthW(edit);
  if (!length) return GetLastError() == ERROR_SUCCESS;
  if (length < 0 || length >= NAME_LIMIT) return false;
  wchar_t* text = malloc((length + 1) * sizeof(*text));
  if (!text) return false;
  bool ok = GetWindowTextW(edit, text, length + 1) == length && typed_name_ok(text);
  free(text);
  return ok;
}

static LRESULT CALLBACK guard_combo(HWND window, UINT msg, WPARAM w, LPARAM l,
                                    UINT_PTR id, DWORD_PTR data) {
  (void)data;
  if (msg == WM_NCDESTROY) {
    RemoveWindowSubclass(window, guard_combo, id);
  } else if (active && msg == WM_COMMAND && l &&
             (HIWORD(w) == EN_UPDATE || HIWORD(w) == EN_CHANGE) &&
             GetParent((HWND)l) == window && !edit_ok((HWND)l)) {
    SetWindowTextW((HWND)l, L"");
    if (IsWindowVisible((HWND)l)) refuse(owner);
    return 0;
  }
  return DefSubclassProc(window, msg, w, l);
}

// Save can resolve a programmatically supplied WM_SETTEXT before its
// parent sees EN_UPDATE. Inspect full replacements before delivery too.
static LRESULT CALLBACK guard_edit(HWND window, UINT msg, WPARAM w, LPARAM l,
                                   UINT_PTR id, DWORD_PTR data) {
  (void)data;
  if (msg == WM_NCDESTROY) {
    RemoveWindowSubclass(window, guard_edit, id);
  } else if (active && msg == WM_SETTEXT && l && !typed_name_ok((const wchar_t*)l)) {
    if (IsWindowVisible(window)) refuse(owner);
    return FALSE;
  }
  return DefSubclassProc(window, msg, w, l);
}

static BOOL CALLBACK guard_editor(HWND edit, LPARAM context) {
  wchar_t cls[32];
  HWND combo = GetParent(edit);
  if (GetClassNameW(edit, cls, 32) && !_wcsicmp(cls, L"Edit") &&
      GetClassNameW(combo, cls, 32) && !_wcsicmp(cls, L"ComboBox")) {
    if (!SetWindowSubclass(combo, guard_combo, 1, 0) ||
        !SetWindowSubclass(edit, guard_edit, 1, 0)) {
      if (context) *(bool*)context = false;
      return FALSE;
    }
    if (context) *(bool*)context = true;
  }
  return TRUE;
}

// The shell creates a new address editor when Ctrl+L activates it. Hook
// the parent before each edit gets focus, including the file name control.
// This hook is confined to this thread and the modal dialog's lifetime.
static LRESULT CALLBACK focus_edit(int code, WPARAM w, LPARAM l) {
  HWND edit = (HWND)w;
  if (code == HCBT_SETFOCUS && owner && IsChild(owner, edit) && !guard_editor(edit, 0)) {
    IFileDialog_Close(active, E_FAIL);
    return 1;
  }
  return CallNextHookEx(NULL, code, w, l);
}

static LRESULT CALLBACK guard_dialog(HWND window, UINT msg, WPARAM w, LPARAM l,
                                     UINT_PTR id, DWORD_PTR data) {
  (void)data;
  if (msg == WM_NCDESTROY) {
    RemoveWindowSubclass(window, guard_dialog, id);
    if (window == owner) owner = NULL;
  } else if (active && msg == WM_COMMAND && LOWORD(w) == IDOK) {
    wchar_t* text = NULL;
    bool ok = SUCCEEDED(IFileDialog_GetFileName(active, &text)) && text && typed_name_ok(text);
    CoTaskMemFree(text);
    if (!ok) {
      refuse(window);
      return 0;
    }
  }
  return DefSubclassProc(window, msg, w, l);
}

struct events {
  IFileDialogEvents face;
  LONG references;
};

static HRESULT STDMETHODCALLTYPE query(IFileDialogEvents* self, REFIID iid, void** out) {
  if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IFileDialogEvents)) {
    *out = self;
    IFileDialogEvents_AddRef(self);
    return S_OK;
  }
  *out = NULL;
  return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE add_ref(IFileDialogEvents* self) {
  return (ULONG)InterlockedIncrement(&((struct events*)self)->references);
}
static ULONG STDMETHODCALLTYPE release(IFileDialogEvents* self) {
  // The instance lives on the caller's stack and outlives the dialog.
  return (ULONG)InterlockedDecrement(&((struct events*)self)->references);
}

static HWND dialog_window(IFileDialog* dialog) {
  HWND window = NULL;
  IOleWindow* ole = NULL;
  if (SUCCEEDED(IFileDialog_QueryInterface(dialog, &IID_IOleWindow, (void**)&ole))) {
    IOleWindow_GetWindow(ole, &window);
    IOleWindow_Release(ole);
  }
  return window;
}

// Keeps the dialog open, with a message, when the item is not a file-system
// item, such as a URL that reached the dialog by another route.
static HRESULT STDMETHODCALLTYPE file_ok(IFileDialogEvents* self, IFileDialog* dialog) {
  (void)self;
  IShellItem* item = NULL;
  wchar_t* path = NULL;
  if (SUCCEEDED(IFileDialog_GetResult(dialog, &item))) {
    path = local_path(item);
    IShellItem_Release(item);
  }
  if (path) {
    CoTaskMemFree(path);
    return S_OK;
  }
  refuse(dialog_window(dialog));
  return S_FALSE;
}
static HRESULT STDMETHODCALLTYPE folder_changing(IFileDialogEvents* self, IFileDialog* dialog,
                                                 IShellItem* folder) {
  (void)self;
  if (folder_ok(folder)) return S_OK;
  refuse(dialog_window(dialog));
  return E_ACCESSDENIED;
}

static HRESULT STDMETHODCALLTYPE folder_change(IFileDialogEvents* self, IFileDialog* dialog) {
  (void)self;
  if (!owner) {
    owner = dialog_window(dialog);
    // The file name can already have focus at this point.
    bool guarded = false;
    if (owner && SetWindowSubclass(owner, guard_dialog, 1, 0))
      EnumChildWindows(owner, guard_editor, (LPARAM)&guarded);
    if (!guarded) {
      IFileDialog_Close(dialog, E_FAIL);
      return E_FAIL;
    }
  }
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE not_handled(IFileDialogEvents* self, IFileDialog* dialog) {
  (void)self, (void)dialog;
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE share_violation(IFileDialogEvents* self, IFileDialog* dialog,
    IShellItem* item, FDE_SHAREVIOLATION_RESPONSE* response) {
  (void)self, (void)dialog, (void)item;
  *response = FDESVR_DEFAULT;
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE overwrite(IFileDialogEvents* self, IFileDialog* dialog,
    IShellItem* item, FDE_OVERWRITE_RESPONSE* response) {
  (void)self, (void)dialog, (void)item;
  *response = FDEOR_DEFAULT;
  return S_OK;
}

static IFileDialogEventsVtbl events_vtable = {
  query, add_ref, release, file_ok, folder_changing, folder_change, not_handled,
  share_violation, not_handled, overwrite,
};

enum { MAX_TYPES = 8 };

static bool valid_initial_name(const OPENFILENAMEW* d, bool save) {
  // Setting a URL before Show can trigger an OPTIONS request even when
  // the user never confirms it. Callers supply only an empty name or the
  // generated PNG basename.
  return d && d->lpstrFile && d->nMaxFile && wmemchr(d->lpstrFile, L'\0', d->nMaxFile) &&
         (save || !d->lpstrFile[0]) && !wcspbrk(d->lpstrFile, L"/\\:%");
}

static int run(IFileDialog* dialog, const OPENFILENAMEW* d, bool save) {
  if (active || !valid_initial_name(d, save)) return -1;
  COMDLG_FILTERSPEC types[MAX_TYPES];
  UINT count = 0;
  for (const wchar_t* f = d->lpstrFilter; f && *f && count < MAX_TYPES;) {
    const wchar_t* spec = f + wcslen(f) + 1;
    if (!*spec) break;
    types[count].pszName = f;
    types[count++].pszSpec = spec;
    f = spec + wcslen(spec) + 1;
  }
  FILEOPENDIALOGOPTIONS options = 0;
  if (FAILED(IFileDialog_GetOptions(dialog, &options))) return -1;
  // Never FOS_FORCEFILESYSTEM: with it the dialog downloads a typed URL into
  // the INetCache. FOS_SUPPORTSTREAMABLEITEMS says no download is needed.
  options &= ~(FILEOPENDIALOGOPTIONS)(FOS_FORCEFILESYSTEM | FOS_ALLNONSTORAGEITEMS);
  options |= FOS_NODEREFERENCELINKS | FOS_DONTADDTORECENT;
  if (!save) options |= FOS_SUPPORTSTREAMABLEITEMS;
  if (d->Flags & OFN_FILEMUSTEXIST) options |= FOS_FILEMUSTEXIST;
  if (d->Flags & OFN_PATHMUSTEXIST) options |= FOS_PATHMUSTEXIST;
  if (d->Flags & OFN_NOCHANGEDIR) options |= FOS_NOCHANGEDIR;
  if (d->Flags & OFN_OVERWRITEPROMPT) options |= FOS_OVERWRITEPROMPT;
  if (FAILED(IFileDialog_SetOptions(dialog, options)) ||
      (count && FAILED(IFileDialog_SetFileTypes(dialog, count, types))) ||
      (d->lpstrDefExt && FAILED(IFileDialog_SetDefaultExtension(dialog, d->lpstrDefExt))) ||
      (d->lpstrFile[0] && FAILED(IFileDialog_SetFileName(dialog, d->lpstrFile)))) return -1;
  struct events events = {{&events_vtable}, 1};
  DWORD cookie = 0;
  if (FAILED(IFileDialog_Advise(dialog, &events.face, &cookie))) return -1;
  active = dialog;
  HHOOK focus = SetWindowsHookExW(WH_CBT, focus_edit, NULL, GetCurrentThreadId());
  HRESULT shown = focus ? IFileDialog_Show(dialog, d->hwndOwner) : E_FAIL;
  if (focus) UnhookWindowsHookEx(focus);
  if (owner) RemoveWindowSubclass(owner, guard_dialog, 1);
  owner = NULL;
  active = NULL;
  IShellItem* item = NULL;
  int result = -1;
  if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
    result = 0;
  } else if (SUCCEEDED(shown) && SUCCEEDED(IFileDialog_GetResult(dialog, &item))) {
    wchar_t* path = local_path(item);
    if (path && wcslen(path) < d->nMaxFile) {
      wcscpy_s(d->lpstrFile, d->nMaxFile, path);
      result = 1;
    }
    CoTaskMemFree(path);
    IShellItem_Release(item);
  }
  IFileDialog_Unadvise(dialog, cookie);
  return result;
}

int file_picker_show(OPENFILENAMEW* d, bool save) {
  HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  if (FAILED(com)) return -1;
  IFileDialog* dialog = NULL;
  int result = -1;
  if (SUCCEEDED(CoCreateInstance(save ? &CLSID_FileSaveDialog : &CLSID_FileOpenDialog, NULL,
                                 CLSCTX_INPROC_SERVER, &IID_IFileDialog, (void**)&dialog))) {
    result = run(dialog, d, save);
    IFileDialog_Release(dialog);
  }
  CoUninitialize();
  return result;
}
