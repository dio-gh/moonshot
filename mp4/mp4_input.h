#ifndef MOONSHOT_MP4_INPUT_H
#define MOONSHOT_MP4_INPUT_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mp4_index.h"

// Recognize the common ISO BMFF entry point by its leading ftyp box, read by
// the Wuffs box header reader (mp4_file_type_prefix in mp4_index.c).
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
