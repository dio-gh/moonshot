#ifndef MOONSHOT_VIDEO_FILE_H
#define MOONSHOT_VIDEO_FILE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

// Both video indexes remember the file identity, length and modification
// time. A re-opened path alone cannot establish that the same file is present.
// Callers still must leave an indexed input unchanged while it is in use.
struct video_file_stamp {
  uint64_t volume;
  uint64_t file;
  uint64_t size;
  uint64_t modified;
  uint32_t modified_ns;
};

static bool file_stamp(FILE* source, struct video_file_stamp* stamp) {
  if (!source) return false;
#ifdef _WIN32
  HANDLE file = (HANDLE)_get_osfhandle(_fileno(source));
  BY_HANDLE_FILE_INFORMATION info;
  if (!file || file == INVALID_HANDLE_VALUE || GetFileType(file) != FILE_TYPE_DISK ||
      !GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
  *stamp = (struct video_file_stamp){info.dwVolumeSerialNumber,
      ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow,
      ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow,
      ((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime, 0};
#else
  struct stat info;
  if (fstat(fileno(source), &info) || !S_ISREG(info.st_mode) || info.st_size < 0) return false;
  *stamp = (struct video_file_stamp){info.st_dev, info.st_ino, (uint64_t)info.st_size,
      (uint64_t)info.st_mtim.tv_sec, (uint32_t)info.st_mtim.tv_nsec};
#endif
  return true;
}

static bool same_file(FILE* source, const struct video_file_stamp* expected) {
  struct video_file_stamp actual;
  return file_stamp(source, &actual) && actual.volume == expected->volume &&
      actual.file == expected->file && actual.size == expected->size &&
      actual.modified == expected->modified && actual.modified_ns == expected->modified_ns;
}

#endif
