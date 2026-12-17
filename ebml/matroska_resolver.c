#define WIN32_LEAN_AND_MEAN
#include "matroska_resolver.h"

#include <windows.h>
#include <winternl.h>
#include <fcntl.h>
#include <io.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "ntdll.lib")

// Automatic discovery has a smaller permission and resource budget than
// the file the user selected. Never interpret SegmentFilename or any string
// from a container. Enumerate once and use the exact returned names relative
// to the retained directory handle. Keep all eligible handles pinned until
// ambiguity is ruled out, then retain only members of the selected edition.
enum {
  MAX_ENTRIES = 4096,
  MAX_CANDIDATES = 64,
  MAX_IDENTITY_READ = 64 * 1024,
  MAX_DISCOVERY_READ = 8 * 1024 * 1024,
  DIRECTORY_BUFFER = 32 * 1024,
  PATH_CAPACITY = 32768,
};

struct matroska_roster {
  LONG references;
  size_t count;
  HANDLE handles[MATROSKA_ROSTER_LIMIT];
};

struct candidate {
  HANDLE file;
  uint8_t uuid[16];
};

struct resolver {
  FILE* root;
  const wchar_t* selected_path;
  bool (*live)(void*);
  void* context;
  size_t remaining, count;
  bool budget_exhausted;
  struct candidate candidates[MAX_CANDIDATES];
  struct matroska_chapter_source sources[MATROSKA_ROSTER_LIMIT];
  struct matroska_roster* roster;
};

static const char cancelled[] = "Chapter discovery cancelled.";
static const char unsafe[] = "Linked chapters require a local fixed folder and ordinary files.";
static const char limit[] = "Linked chapter discovery limit exceeded.";
static const char ambiguous[] = "Ambiguous chapter SegmentUUID.";
static const char inaccessible[] = "Cannot verify a linked chapter source.";

struct matroska_roster* matroska_roster_retain(struct matroska_roster* roster) {
  if (roster) InterlockedIncrement(&roster->references);
  return roster;
}

void matroska_roster_release(struct matroska_roster* roster) {
  if (!roster || InterlockedDecrement(&roster->references)) return;
  for (size_t i = 0; i < roster->count; ++i) CloseHandle(roster->handles[i]);
  free(roster);
}

size_t matroska_roster_count(const struct matroska_roster* roster) {
  return roster ? roster->count : 0;
}

// An empty object name relative to an open file is the native form of
// reopening the same file with an independent seek position. ReOpenFile
// rejects FILE_FLAG_OPEN_NO_RECALL on some systems (ERROR_INVALID_PARAMETER).
// Use the native option so this property is never silently dropped.
static HANDLE reopen(HANDLE file) {
  HANDLE out = NULL;
  UNICODE_STRING leaf = {0};
  OBJECT_ATTRIBUTES attributes = {0};
  attributes.Length = sizeof attributes;
  attributes.RootDirectory = file;
  attributes.ObjectName = &leaf;
  attributes.Attributes = OBJ_DONT_REPARSE;
  IO_STATUS_BLOCK result;
  NTSTATUS status = NtOpenFile(&out, GENERIC_READ | SYNCHRONIZE, &attributes, &result,
                               FILE_SHARE_READ, FILE_SYNCHRONOUS_IO_NONALERT |
                               FILE_OPEN_REPARSE_POINT | FILE_OPEN_NO_RECALL |
                               FILE_NON_DIRECTORY_FILE | FILE_RANDOM_ACCESS);
  return status ? INVALID_HANDLE_VALUE : out;
}

static FILE* open_stream(HANDLE file, bool probing) {
  HANDLE h = reopen(file);
  if (h == INVALID_HANDLE_VALUE) return NULL;
  int fd = _open_osfhandle((intptr_t)h, _O_BINARY | _O_RDONLY | _O_NOINHERIT);
  if (fd < 0) {
    CloseHandle(h);
    return NULL;
  }
  FILE* stream = _fdopen(fd, "rb");
  if (!stream) _close(fd);
  if (stream && probing && setvbuf(stream, NULL, _IONBF, 0)) {
    fclose(stream);
    return NULL;
  }
  return stream;
}

FILE* matroska_roster_open(const struct matroska_roster* roster, size_t source) {
  if (!roster || source >= roster->count) return NULL;
  return open_stream(roster->handles[source], false);
}

static bool current(const struct resolver* r) {
  return !r->live || r->live(r->context);
}

static bool ordinary(DWORD attributes, bool directory) {
  const DWORD excluded = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE |
      FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
      FILE_ATTRIBUTE_PINNED | FILE_ATTRIBUTE_UNPINNED | FILE_ATTRIBUTE_DEVICE;
  return !(attributes & excluded) && !!(attributes & FILE_ATTRIBUTE_DIRECTORY) == directory;
}

static bool component(const wchar_t* name, size_t length) {
  return length && length <= 255 && name[length - 1] != L'.' && name[length - 1] != L' ' &&
         !wmemchr(name, L'\0', length) && !wmemchr(name, L'\\', length) &&
         !wmemchr(name, L'/', length) && !wmemchr(name, L':', length);
}

// A single, exact UTF-16 component. No path concatenation and no traversal
// through reparse points, even if directory entries change during discovery.
static HANDLE child(HANDLE parent, const wchar_t* name, size_t length,
                    bool directory, bool enumerate, const LARGE_INTEGER* expected) {
  if (!component(name, length)) return NULL;
  UNICODE_STRING leaf;
  leaf.Buffer = (PWSTR)name;
  leaf.Length = leaf.MaximumLength = (USHORT)(length * sizeof(wchar_t));
  OBJECT_ATTRIBUTES attributes = {0};
  attributes.Length = sizeof attributes;
  attributes.RootDirectory = parent;
  attributes.ObjectName = &leaf;
  attributes.Attributes = OBJ_DONT_REPARSE;
  IO_STATUS_BLOCK result;
  HANDLE handle = NULL;
  // FILE_DIRECTORY_FILE is incompatible with FILE_OPEN_NO_RECALL. Leave
  // the type open for directory components and check it on the handle.
  ULONG flags = FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT |
                FILE_OPEN_NO_RECALL | (directory ? 0 : FILE_NON_DIRECTORY_FILE);
  ACCESS_MASK access = SYNCHRONIZE | FILE_READ_ATTRIBUTES;
  ULONG share = FILE_SHARE_READ | (directory ? FILE_SHARE_WRITE : 0);
  if (NtOpenFile(&handle, access, &attributes, &result, share, flags) != 0) return NULL;
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(handle, &info) || !ordinary(info.dwFileAttributes, directory) ||
      (!directory && info.nNumberOfLinks != 1) ||
      (expected && (info.nFileIndexLow != expected->LowPart ||
                    info.nFileIndexHigh != (DWORD)expected->HighPart))) {
    CloseHandle(handle);
    return NULL;
  }
  if (directory) {
    // Request traversal and listing rights only after checking attributes.
    // Reopen the same directory object, keeping the no-recall flag.
    HANDLE checked = NULL;
    leaf.Length = leaf.MaximumLength = 0;
    attributes.RootDirectory = handle;
    access |= FILE_TRAVERSE;
    if (enumerate) access |= FILE_LIST_DIRECTORY;
    NTSTATUS status = NtOpenFile(&checked, access, &attributes, &result, share, flags);
    CloseHandle(handle);
    if (status) return NULL;
    if (GetFileInformationByHandle(checked, &info) && ordinary(info.dwFileAttributes, true))
      return checked;
    CloseHandle(checked);
    return NULL;
  }
  // Attribute-only handles don't establish a share lock. Upgrade the same
  // object and repeat metadata checks under the read-only sharing policy.
  HANDLE pinned = reopen(handle);
  CloseHandle(handle);
  if (pinned == INVALID_HANDLE_VALUE) return NULL;
  BY_HANDLE_FILE_INFORMATION checked;
  if (!GetFileInformationByHandle(pinned, &checked) || !ordinary(checked.dwFileAttributes, false) ||
      checked.nNumberOfLinks != 1 || checked.dwVolumeSerialNumber != info.dwVolumeSerialNumber ||
      checked.nFileIndexLow != info.nFileIndexLow || checked.nFileIndexHigh != info.nFileIndexHigh) {
    CloseHandle(pinned);
    return NULL;
  }
  return pinned;
}

// Resolve a DOS drive to a local fixed volume. Reject UNC, mapped drives,
// SUBST, device paths and volume aliases. Walk from the volume root by
// handles to exclude directory junctions, mounts and cloud directories.
static HANDLE directory_for(struct resolver* r, wchar_t* absolute) {
  const wchar_t* path = r->selected_path;
  if (!path || !*path) return NULL;
  if (!wcsncmp(path, L"\\\\?\\", 4)) {
    path += 4;
    if (!path[0] || path[1] != L':' || path[2] != L'\\') return NULL;
  }
  if (path[0] == L'\\' && path[1] == L'\\') return NULL;
  DWORD n = GetFullPathNameW(path, PATH_CAPACITY, absolute, NULL);
  if (n < 4 || n >= PATH_CAPACITY || absolute[1] != L':' || absolute[2] != L'\\') return NULL;
  wchar_t drive[4] = {absolute[0], L':', 0, 0};
  wchar_t device[256];
  const wchar_t prefix[] = L"\\Device\\HarddiskVolume";
  if (!QueryDosDeviceW(drive, device, ARRAYSIZE(device)) ||
      _wcsnicmp(device, prefix, ARRAYSIZE(prefix) - 1)) return NULL;
  const wchar_t* suffix = device + ARRAYSIZE(prefix) - 1;
  if (!*suffix || suffix[wcsspn(suffix, L"0123456789")]) return NULL;
  drive[2] = L'\\';
  wchar_t volume[64];
  if (GetDriveTypeW(drive) != DRIVE_FIXED ||
      !GetVolumeNameForVolumeMountPointW(drive, volume, ARRAYSIZE(volume))) return NULL;
  const wchar_t* name = absolute + 3;
  HANDLE dir = CreateFileW(volume, FILE_READ_ATTRIBUTES | FILE_TRAVERSE |
      (wcschr(name, L'\\') ? 0 : FILE_LIST_DIRECTORY), FILE_SHARE_READ | FILE_SHARE_WRITE,
      NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT |
      FILE_FLAG_OPEN_NO_RECALL, NULL);
  if (dir == INVALID_HANDLE_VALUE) return NULL;
  const wchar_t* end;
  while ((end = wcschr(name, L'\\')) != NULL) {
    HANDLE next = current(r) ? child(dir, name, (size_t)(end - name), true,
                                   !wcschr(end + 1, L'\\'), NULL) : NULL;
    CloseHandle(dir);
    if (!next) return NULL;
    dir = next;
    name = end + 1;
  }
  // Before any enumeration, prove this exact directory contains the
  // selected file, on the same volume, with no second hard link.
  HANDLE verified = child(dir, name, wcslen(name), false, false, NULL);
  HANDLE selected = (HANDLE)_get_osfhandle(_fileno(r->root));
  FILE_ID_INFO a, b;
  bool ok = verified && selected != INVALID_HANDLE_VALUE &&
      GetFileInformationByHandleEx(verified, FileIdInfo, &a, sizeof a) &&
      GetFileInformationByHandleEx(selected, FileIdInfo, &b, sizeof b) &&
      a.VolumeSerialNumber == b.VolumeSerialNumber && !memcmp(&a.FileId, &b.FileId, sizeof a.FileId);
  if (!ok) {
    if (verified) CloseHandle(verified);
    CloseHandle(dir);
    return NULL;
  }
  r->roster->handles[0] = verified;
  r->roster->count = 1;
  return dir;
}

static bool extension(const wchar_t* name, size_t n) {
  return (n > 4 && !_wcsnicmp(name + n - 4, L".mkv", 4)) ||
         (n > 5 && !_wcsnicmp(name + n - 5, L".webm", 5));
}

static bool probe(struct resolver* r, HANDLE h, bool identity_only,
                  struct matroska_chapter_data* result) {
  if (!current(r) || !r->remaining) return false;
  FILE* f = open_stream(h, true);
  if (!f) return false;
  size_t available = r->remaining;
  if (identity_only && available > MAX_IDENTITY_READ) available = MAX_IDENTITY_READ;
  size_t left = available;
  bool ok = matroska_probe_limited(f, result, r->live, r->context, &left, identity_only);
  r->remaining -= available - left;
  if (!ok && !left) r->budget_exhausted = true;
  fclose(f);
  return ok;
}

static const char* collect(struct resolver* r, HANDLE dir, void* buffer) {
  BY_HANDLE_FILE_INFORMATION root;
  if (!GetFileInformationByHandle(r->roster->handles[0], &root)) return inaccessible;
  size_t entries = 0, candidates = 0;
  for (;;) {
    if (!current(r)) return cancelled;
    if (!GetFileInformationByHandleEx(dir, FileIdBothDirectoryInfo, buffer, DIRECTORY_BUFFER))
      return GetLastError() == ERROR_NO_MORE_FILES ? NULL : inaccessible;
    size_t off = 0;
    for (;;) {
      if (!current(r)) return cancelled;
      if (++entries > MAX_ENTRIES) return limit;
      size_t left = DIRECTORY_BUFFER - off;
      if (left < offsetof(FILE_ID_BOTH_DIR_INFO, FileName)) return inaccessible;
      const FILE_ID_BOTH_DIR_INFO* entry = (const void*)((const uint8_t*)buffer + off);
      if (entry->FileNameLength > left - offsetof(FILE_ID_BOTH_DIR_INFO, FileName) ||
          entry->FileNameLength % sizeof(wchar_t)) return inaccessible;
      const wchar_t* name = entry->FileName;
      size_t n = entry->FileNameLength / sizeof(wchar_t);
      bool root_entry = entry->FileId.LowPart == root.nFileIndexLow &&
                        (DWORD)entry->FileId.HighPart == root.nFileIndexHigh;
      if (!root_entry && ordinary(entry->FileAttributes, false) && extension(name, n) &&
          component(name, n)) {
        if (++candidates > MAX_CANDIDATES) return limit;
        HANDLE h = child(dir, name, n, false, false, &entry->FileId);
        if (h) {
          struct matroska_chapter_data identity = {0};
          static const uint8_t empty[16] = {0};
          if (!probe(r, h, true, &identity) || !memcmp(identity.uuid, empty, sizeof empty)) {
            CloseHandle(h);
          } else {
            struct candidate* c = &r->candidates[r->count++];
            c->file = h;
            memcpy(c->uuid, identity.uuid, sizeof c->uuid);
            if (!memcmp(c->uuid, r->sources[0].data.uuid, sizeof c->uuid)) return ambiguous;
          }
          if (!r->remaining || r->budget_exhausted) return limit;
        }
      }
      if (!entry->NextEntryOffset) break;
      if (entry->NextEntryOffset >= left || entry->NextEntryOffset % 8) return inaccessible;
      off += entry->NextEntryOffset;
    }
  }
}

static const char* discover(struct resolver* r) {
  r->roster = calloc(1, sizeof *r->roster);
  if (!r->roster) return inaccessible;
  r->roster->references = 1;
  wchar_t* buffer = malloc(PATH_CAPACITY * sizeof *buffer);
  if (!buffer) return inaccessible;
  HANDLE dir = directory_for(r, buffer);
  const char* error = unsafe;
  if (dir) {
    // Metadata can have been collected before the caller obtained an
    // immutable handle. Check it again before reading a single sibling.
    struct matroska_chapter_data check = {0};
    const struct matroska_chapter_data* given = &r->sources[0].data;
    if (!probe(r, r->roster->handles[0], false, &check) || !check.bytes ||
        memcmp(check.uuid, given->uuid, sizeof check.uuid) || check.size != given->size ||
        memcmp(check.bytes, given->bytes, given->size)) {
      error = r->remaining ? inaccessible : limit;
    } else {
      error = collect(r, dir, buffer);
    }
    free(check.bytes);
    CloseHandle(dir);
  }
  free(buffer);
  return current(r) ? error : cancelled;
}

static const char* supply(void* context, size_t index, const uint8_t uuid[16]) {
  struct resolver* r = context;
  if (!r->roster) {
    const char* error = discover(r);
    if (error) return error;
  }
  if (index >= MATROSKA_ROSTER_LIMIT || index != r->roster->count) return limit;
  struct candidate* match = NULL;
  for (size_t i = 0; i < r->count; ++i) {
    if (memcmp(r->candidates[i].uuid, uuid, 16)) continue;
    if (match) return ambiguous;
    match = &r->candidates[i];
  }
  if (!match || !match->file) return "Missing chapter SegmentUUID in eligible local siblings.";
  struct matroska_chapter_source* source = &r->sources[index];
  if (!probe(r, match->file, false, &source->data) || memcmp(source->data.uuid, uuid, 16)) {
    if (!current(r)) return cancelled;
    return r->remaining ? inaccessible : limit;
  }
  source->duration_ns = INT64_MAX;  // Playback validates against the decoder's index.
  r->roster->handles[r->roster->count++] = match->file;
  match->file = NULL;
  return NULL;
}

static bool resolver_live(void* context) {
  return current(context);
}

const char* matroska_resolve_metadata(FILE* root, const wchar_t* selected_path,
                                      const struct matroska_chapter_data* data,
                                      bool (*live)(void*), void* context,
                                      struct matroska_program** out,
                                      struct matroska_roster** roster) {
  if (!out || !roster) return inaccessible;
  *out = NULL;
  *roster = NULL;
  if (!root || !data || (!data->bytes && data->size)) return inaccessible;
  if (!data->bytes) return NULL;
  struct resolver r = {.root = root, .selected_path = selected_path, .live = live,
                       .context = context, .remaining = MAX_DISCOVERY_READ};
  r.sources[0].data = *data;
  r.sources[0].duration_ns = INT64_MAX;
  struct matroska_provider provider = {MATROSKA_ROSTER_LIMIT, supply, resolver_live, &r};
  const char* error = matroska_compile_linked(r.sources, &provider, out);
  if (!error && !current(&r)) error = cancelled;
  if (!error && (*out)->ordered) {
    *roster = r.roster;
  } else {
    free(*out);
    *out = NULL;
    matroska_roster_release(r.roster);
  }
  for (size_t i = 0; i < r.count; ++i)
    if (r.candidates[i].file) CloseHandle(r.candidates[i].file);
  for (size_t i = 1; i < MATROSKA_ROSTER_LIMIT; ++i) free(r.sources[i].data.bytes);
  return error;
}

const char* matroska_resolve_program(FILE* root, const wchar_t* selected_path,
                                     bool (*live)(void*), void* context,
                                     struct matroska_program** out,
                                     struct matroska_roster** roster) {
  if (!out || !roster) return inaccessible;
  *out = NULL;
  *roster = NULL;
  struct matroska_chapter_data data = {0};
  if (!root || _fseeki64(root, 0, SEEK_SET)) return inaccessible;
  bool ok = matroska_probe_chapters(root, &data, live, context);
  if (_fseeki64(root, 0, SEEK_SET)) ok = false;
  const char* error = ok ? matroska_resolve_metadata(root, selected_path, &data, live, context,
                                                     out, roster) : inaccessible;
  free(data.bytes);
  return error;
}
