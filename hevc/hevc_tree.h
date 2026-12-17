#ifndef MOONSHOT_HEVC_TREE_H
#define MOONSHOT_HEVC_TREE_H
#include "hevc_internal.h"
#include "entropy.h"
#include "hevc_residual.h"
#include "hevc_mc.h"

// One worker per entropy substream. No references into a compressed packet
// persist beyond the segment except those in entropy, owned by the caller.
typedef struct hevc_tree_worker {
  he_entropy entropy;
  hevc_mc_state mc;
  int qprev;
  wuffs_hevc__tree_math math;
  hevc_residual_work residual;
  int32_t luma[32 * 32];
  int32_t chroma[32 * 32];
} hevc_tree_worker;

const char* hevc_tree_init(hevc_tree_worker* w);

// Start entropy before the first CTU. Reset qprev to SliceQpY on the first
// CTU of a slice, a tile or a WPP row. Populate all relevant slice/tile IDs
// before decoding. x and y count CTUs in raster coordinates. The host reads
// end_of_slice_segment_flag and handles entry points after reconstruction.
const char* hevc_tree_decode(hevc_tree_worker* w, hevc_frame* dst,
                             const hevc_params* p, unsigned ctu_x, unsigned ctu_y);
#endif
