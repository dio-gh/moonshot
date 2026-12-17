#ifndef MOONSHOT_FILE_PICKER_H
#define MOONSHOT_FILE_PICKER_H

#include <stdbool.h>
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>

// Open starts empty. Save receives a generated basename. The native picker
// accepts drive paths, UNC shares and cloud files. The OS may use the
// network to satisfy a filesystem operation. Do not send URLs to the Shell.
// Returns 1 with a filesystem path in lpstrFile, 0 on cancellation, -1 on
// failure. The UI thread shows only one picker at a time.
int file_picker_show(OPENFILENAMEW* dialog, bool save);

// Accept a complete, absolute filesystem path for the first dropped item.
// The caller owns the drop and calls DragFinish regardless of the result.
bool file_picker_drop(HDROP drop, wchar_t* path, UINT capacity);

#endif
