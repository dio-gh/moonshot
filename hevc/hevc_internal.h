#ifndef MOONSHOT_HEVC_INTERNAL_H
#define MOONSHOT_HEVC_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hevc_params.h"
#include "hevc_map.h"

typedef struct hevc_plane {
  // Always uint16_t, with stride in samples. No replicated edges.
  uint16_t* data;
  unsigned stride, width, height, depth;
} hevc_plane;

typedef struct hevc_refs hevc_refs;
typedef struct hevc_frame {
  hevc_plane plane[3];
  unsigned width, height, chroma_format;  // Coded picture size.
  int64_t poc, pts;
  uint64_t tag;
  bool tainted;
  // Maps are padded out to the CTB grid. Strides count array elements.
  unsigned ctb_log2, block_stride, block_rows, ctu_stride, ctu_rows;
  hevc_block* block;
  hevc_ctu* ctu;
  // References for the slice being reconstructed. Invalid after slice end.
  hevc_refs* refs;
  // With frame parallelism, wait for the reference's published rows
  // before accessing pixels or retained motion metadata. An unpublished
  // row is never usable, even if its raw reconstruction has completed.
  bool (*wait_row)(const struct hevc_frame* ref, unsigned row);
  void* progress;
} hevc_frame;

static inline bool hevc_await_rows(const hevc_frame* ref, unsigned row) {
  return !ref->wait_row || ref->wait_row(ref, row);
}

#endif
