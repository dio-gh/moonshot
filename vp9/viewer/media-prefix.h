#ifndef MOONSHOT_MEDIA_PREFIX_H
#define MOONSHOT_MEDIA_PREFIX_H

#include <stdbool.h>
#include <stdio.h>
#include "wuffs-sniff.c"

// Read at the caller's current position. The caller owns any rewind,
// including on a short read. Some scans start at a nonzero offset.
static inline bool viewer_read_ebml_prefix(FILE* file) {
  uint8_t bytes[4];
  size_t n = fread(bytes, 1, sizeof bytes, file);
  return (wuffs_sniff__prefix(wuffs_base__make_slice_u8(bytes, n)) & WUFFS_SNIFF__EBML) != 0;
}

#ifdef WUFFS_VIEWER_AVC
#include "../../mp4/mp4_index.h"
#include "wuffs-mp4.c"

// A routing hint only. The first four bytes of an ISO BMFF file are
// a size and could coincidentally look like a program stream. The
// program reader verifies the stream map and AVC access units.
static inline bool avc_play_program_source(FILE* source) {
  fpos_t saved;
  if (!source || fgetpos(source, &saved)) return false;
  uint8_t bytes[24];
  size_t n = fseek(source, 0, SEEK_SET) ? 0 : fread(bytes, 1, sizeof bytes, source);
  return !fsetpos(source, &saved) &&
      wuffs_mp4__program_prefix(wuffs_base__make_slice_u8(bytes, n)) &&
      !mp4_file_type_prefix(bytes, n);
}
#endif

#endif
