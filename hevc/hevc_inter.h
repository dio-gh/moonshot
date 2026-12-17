#ifndef MOONSHOT_HEVC_INTER_H
#define MOONSHOT_HEVC_INTER_H

#include "hevc_mc.h"
#include "hevc_dpb.h"
#include "hevc_params.h"

// Decoded syntax for one luma prediction unit. Coordinates are absolute.
// ref_idx[k] == -1 designates an unused list in explicit prediction.
typedef struct {
  unsigned x, y, w, h, cu_x, cu_y, cu_size, part_idx;
  unsigned merge_flag, merge_idx;
  int ref_idx[2], mvd_x[2], mvd_y[2], mvp_idx[2];
} hevc_inter_pu;

const char* hevc_inter_predict(hevc_frame* dst,
                               const hevc_params* ps,
                               const hevc_refs* refs,
                               const hevc_inter_pu* pu, hevc_mc_state* mc);

#endif
