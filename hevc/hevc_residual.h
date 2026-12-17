// H.265 transform-block coefficient decoding and inverse transform.
#ifndef MOONSHOT_HEVC_RESIDUAL_H
#define MOONSHOT_HEVC_RESIDUAL_H

#include <stdint.h>
#include "hevc_params.h"
#include "entropy.h"

typedef struct hevc_residual_work {
  unsigned transform_skip;
  unsigned rdpcm;  // 0 none, 1 horizontal, 2 vertical
} hevc_residual_work;

const char* hevc_residual_init(hevc_residual_work* work);

// qp_prime includes the bit-depth offset. Pass -1 for inter prediction or
// the component's final intra direction, including 4:2:2 direction remapping.
// Output on success is 1 << (2*log2_size) signed samples in raster order,
// including RDPCM, before 4:4:4 cross-component residual prediction.
int hevc_residual(he_entropy* entropy, hevc_residual_work* work,
                  const hevc_params* p, unsigned log2_size, unsigned component,
                  unsigned bit_depth, int qp_prime, int intra_mode,
                  int transquant_bypass, int32_t* dst);
#endif
