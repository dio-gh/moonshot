#ifndef MOONSHOT_HEVC_MC_H
#define MOONSHOT_HEVC_MC_H
#include "hevc_dpb.h"

// Worker-owned scratch, including the worst-case 8-tap halo for each list.
typedef struct {
  wuffs_hevc__motion_compensator work;
  uint16_t edge[2][71 * 71];
} hevc_mc_state;

static inline const char* hevc_mc_init(hevc_mc_state* m) {
  return wuffs_hevc__motion_compensator__initialize(
      &m->work, sizeof(m->work), WUFFS_VERSION,
      WUFFS_INITIALIZE__LEAVE_INTERNAL_BUFFERS_UNINITIALIZED).repr;
}

// Coordinates are coded luma samples. A list index of -1 means absent.
// Motion vectors are in quarter luma units, horizontal first.
const char* hevc_mc_predict(hevc_frame* dst,
                            const hevc_params* ps,
                            const hevc_refs* refs,
                            unsigned x, unsigned y, unsigned w, unsigned h,
                            const int ref_idx[2], const int mv[2][2],
                            hevc_mc_state* state);
#endif
