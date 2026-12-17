// H.265 (V11), clauses 6.4.1 and 8.4.4.2.1, equations 6-1/2, 8-33/35.
// Only coordinate and map access lives here. Wuffs reads the allowed
// samples, handles substitution and filtering and generates each block.
#include "hevc_intra.h"

// Once Z order has bounded each edge, every sample in the same CTU has
// the same tile and slice availability. Constrained intra prediction
// additionally tests prediction mode in the 4x4 luma map.
static bool
hevc_intra_available(const hevc_frame* f, const hevc_params* p,
                     const hevc_ctu* current, unsigned x, unsigned y) {
  size_t n = (x >> p->ctb_log2) + (size_t)(y >> p->ctb_log2) * f->ctu_stride;
  const hevc_ctu* other = &f->ctu[n];
  return (current->slice == other->slice) && (current->tile == other->tile) &&
         (!p->constrained_intra_pred || f->block[(size_t)(y >> 2) * f->block_stride + (x >> 2)].intra);
}

// For a top sample (x+i, y-1) in this CTU, y decreases at the highest
// bit differing between y and y-1. Morton order tests y before x at the
// same bit. Therefore x+i can vary through that bit, inclusive. For a
// left sample (x-1, y+i), the varying y bits must be strictly lower.
// The lowest MinTbLog2SizeY bits never affect order. Above the first row
// of a CTU, earlier CTU rows are eligible all the way to the picture's
// right edge. Left samples cannot cross into the next row of CTUs.
static uint64_t
hevc_intra_mask(const hevc_frame* f, const hevc_params* p,
                const hevc_ctu* current, bool left, unsigned start,
                unsigned across, unsigned shift, unsigned count) {
  if (!across) return 0;
  unsigned ctb = (1u << p->ctb_log2) - 1;
  unsigned tb = (1u << p->min_tb_log2) - 1;
  unsigned end = start + (count << shift);
  unsigned bound = left ? f->height : f->width;
  if (end > bound) end = bound;
  if (left || (across & ctb)) {
    unsigned varied = (across ^ (across - 1)) >> (left ? 1 : 0);
    unsigned limit = (start | ((varied | tb) & ctb)) + 1;
    if (end > limit) end = limit;
  }
  unsigned group = p->constrained_intra_pred ? 3 : ctb;
  uint64_t mask = 0;
  for (unsigned j = start; j < end;) {
    unsigned next = (j | group) + 1;
    if (next > end) next = end;
    // Rounding the fixed coordinate down to the containing 4x4 cell
    // treats the previous chroma sample the same as the previous luma.
    if (hevc_intra_available(f, p, current, left ? across - 1 : j, left ? j : across - 1)) {
      unsigned length = (next - j) >> shift;
      mask |= (UINT64_MAX >> (64 - length)) << ((j - start) >> shift);
    }
    j = next;
  }
  return mask;
}

const char*
hevc_intra_predict(hevc_frame* dst, const hevc_params* p, unsigned component,
                   unsigned x, unsigned y, unsigned log2_size,
                   unsigned mode, unsigned bypass) {
  if (!dst || !p || (component > 2) || (log2_size < 2) || (log2_size > 5) ||
      (mode > 34) || (bypass > 1) || (p->chroma > 3) ||
      (component && !p->chroma) || !dst->ctu ||
      (p->constrained_intra_pred && !dst->block) ||
      (p->ctb_log2 < 4) || (p->ctb_log2 > 6) ||
      (p->min_tb_log2 < 2) || (p->min_tb_log2 > 5) ||
      (p->min_tb_log2 > p->ctb_log2)) return "invalid HEVC intra request";
  hevc_plane* plane = &dst->plane[component];
  unsigned sx = component && (p->chroma < 3);
  unsigned sy = component && (p->chroma == 1);
  unsigned n = 1u << log2_size;
  if (!plane->data || (plane->width < n) || (plane->height < n) ||
      (plane->width != (dst->width >> sx)) ||
      (plane->height != (dst->height >> sy)) || (plane->stride < plane->width) ||
      (plane->stride > (1u << 20)) || (dst->height > (1u << 20)) ||
      (dst->width > (1u << 20)) || ((dst->width | dst->height) & 3) ||
      (x > plane->width - n) || (y > plane->height - n) ||
      ((x | y) & 3)) return "invalid HEVC intra destination";
  unsigned lx = x << sx;
  unsigned ly = y << sy;
  unsigned ctb = p->ctb_log2;
  if ((dst->ctu_stride <= ((dst->width - 1) >> ctb)) ||
      (dst->ctu_rows <= ((dst->height - 1) >> ctb)) ||
      (p->constrained_intra_pred && ((dst->block_stride < (dst->width >> 2)) ||
                                     (dst->block_rows < (dst->height >> 2)))))
    return "invalid HEVC intra maps";
  size_t idx = (lx >> ctb) + (size_t)(ly >> ctb) * dst->ctu_stride;
  const hevc_ctu* current = &dst->ctu[idx];
  uint64_t top = hevc_intra_mask(dst, p, current, false, lx, ly, sx, 2 * n);
  uint64_t left = hevc_intra_mask(dst, p, current, true, ly, lx, sy, 2 * n);
  unsigned flags = lx && ly && hevc_intra_available(dst, p, current, lx - 1, ly - 1);
  if (!p->intra_smoothing_disabled && (!component || (p->chroma == 3))) flags |= 2;
  if (!component && p->strong_intra_smoothing_enabled) flags |= 4;
  // The supported profiles infer intra_boundary_filtering_disabled_flag
  // equal to zero. Bypass with implicit RDPCM affects angular edges only.
  if (!component && (n < 32) && ((mode == 1) || !(p->implicit_rdpcm_enabled && bypass)))
    flags |= 8;
  wuffs_hevc__intra_predictor pred;
  wuffs_base__status st = wuffs_hevc__intra_predictor__initialize(
      &pred, sizeof pred, WUFFS_VERSION, WUFFS_INITIALIZE__LEAVE_INTERNAL_BUFFERS_UNINITIALIZED);
  if (st.repr) return st.repr;
  size_t stride = 2 * (size_t)plane->stride;
  size_t len = stride * (plane->height - 1) + 2 * plane->width;
  return wuffs_hevc__intra_predictor__predict(
      &pred, wuffs_base__make_slice_u8((uint8_t*)plane->data, len),
      y * stride + 2 * x, (uint32_t)stride, log2_size, plane->depth,
      mode, flags, top, left).repr;
}
