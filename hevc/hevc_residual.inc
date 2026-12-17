// H.265 sections 7.3.8.11 and 8.6. Parsed coefficients and DSP stay
// within the Wuffs CABAC reader. This adapter binds the SPS/PPS, caller
// output and existing CABAC state to one transform-block operation.
#include "hevc_residual.h"

const char* hevc_residual_init(hevc_residual_work* work) {
  if (!work) return "hevc: missing residual workspace";
  work->transform_skip = 0;
  work->rdpcm = 0;
  return NULL;
}

int hevc_residual(he_entropy* entropy, hevc_residual_work* work,
                  const hevc_params* p, unsigned log2_size, unsigned component,
                  unsigned bit_depth, int qp_prime, int intra_mode,
                  int transquant_bypass, int32_t* dst) {
  if (!entropy || !work || !p || !dst || log2_size < 2 || log2_size > 5 ||
      component > 2 || intra_mode < -1 || intra_mode > 34 || qp_prime < 0) {
    return 0;
  }
  const unsigned flags =
      (transquant_bypass ? 1u : 0u) |
      (p->transform_skip_enabled && log2_size <= p->max_transform_skip_log2 ? 2u : 0u) |
      (p->sign_data_hiding_enabled ? 4u : 0u) |
      (p->explicit_rdpcm_enabled ? 8u : 0u) |
      (p->implicit_rdpcm_enabled ? 16u : 0u) |
      (p->persistent_rice_adaptation_enabled ? 32u : 0u) |
      (p->cabac_bypass_alignment_enabled ? 64u : 0u) |
      (p->extended_precision_processing ? 128u : 0u) |
      (p->transform_skip_rotation_enabled ? 256u : 0u) |
      (p->transform_skip_context_enabled ? 512u : 0u) |
      (p->scaling_list_enabled ? 1024u : 0u) |
      (p->chroma == 3 ? 2048u : 0u);
  const unsigned matrix = component + ((intra_mode == -1) ? 3u : 0u);
  const unsigned sid = log2_size - 2;
  const unsigned result = wuffs_hevc__cabac_reader__read_residual(
      &entropy->reader, entropy->src,
      wuffs_base__make_slice_u8((uint8_t*)dst, 4u << (log2_size * 2)),
      log2_size, component, bit_depth, (unsigned)qp_prime,
      (unsigned)(intra_mode < 0 ? 35 : intra_mode), flags,
      wuffs_base__make_slice_u8((uint8_t*)p->scaling_list[sid][matrix], 64),
      p->scaling_dc[sid][matrix]);
  work->transform_skip = (result >> 1) & 1;
  work->rdpcm = result >> 2;
  return result & 1;
}
