#ifndef MOONSHOT_MP4_INPUT_H
#define MOONSHOT_MP4_INPUT_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mp4_index.h"

// Recognize ftyp or a legacy QuickTime movie prefix. mp4_file_type_prefix
// uses the Wuffs box header reader for both.
// A successful match only selects a parser. mp4_index_open validates it.
// The FILE's position is preserved. The caller excludes concurrent access.
static inline bool
mp4_has_file_type(FILE* file) {
  fpos_t position;
  if (!file || fgetpos(file, &position) || fseek(file, 0, SEEK_SET)) return false;
  uint8_t bytes[24];
  size_t count = fread(bytes, 1, sizeof(bytes), file);
  if (fsetpos(file, &position)) return false;
  return mp4_file_type_prefix(bytes, count);
}

#endif
