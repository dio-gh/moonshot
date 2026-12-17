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

#endif
