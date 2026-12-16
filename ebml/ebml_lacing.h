// Shared bounded Block frame layout for the Matroska readers.
#ifndef MOONSHOT_EBML_LACING_H
#define MOONSHOT_EBML_LACING_H

// Include after the generated wuffs-ebml.c with WUFFS_IMPLEMENTATION defined.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { EBML_MAX_LACES = 256 };

// The frame sizes of a Block held in memory from just after its track
// number, timestamp and flags to its end (RFC 9559 section 10.3). The Wuffs
// Block decoder's read_frames reads them as FFmpeg's matroska_parse_laces
// does: a lace may hold one frame, and frames may be empty. lacing is the
// flags' bits 1 and 2. *offset gets the size of the lace header, which the
// frames follow back to back.
static inline bool ebml_lace_sizes(const uint8_t* data, size_t size, uint32_t lacing,
                                   size_t sizes[EBML_MAX_LACES], size_t* count,
                                   size_t* offset) {
  wuffs_ebml__block_decoder decoder;
  if (wuffs_ebml__block_decoder__initialize(&decoder, sizeof decoder, WUFFS_VERSION, 0).repr) {
    return false;
  }
  wuffs_base__io_buffer src = wuffs_base__ptr_u8__reader((uint8_t*)data, size, true);
  if (wuffs_ebml__block_decoder__read_frames(&decoder, &src, size, lacing).repr) {
    return false;
  }
  *count = wuffs_ebml__block_decoder__frame_count(&decoder);
  *offset = src.meta.ri;
  for (size_t i = 0; i < *count; ++i) {
    sizes[i] = (size_t)wuffs_ebml__block_decoder__frame_size(&decoder, (uint32_t)i);
  }
  return true;
}

#endif
