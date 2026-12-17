// H.265 (V11). Bounded traversal of one CTU in decoding order. Entropy,
// coefficient and prediction routines own the bitstream and sample arithmetic.
// This layer assigns host picture regions and context indices. The only back
// edges in the syntax walk are quadtree subdivisions, bounded at 4x4.
#include <string.h>
#include "hevc_tree.h"
#include "hevc_filters.h"
#include "hevc_intra.h"
#include "hevc_inter.h"

typedef struct {
  hevc_tree_worker* w;
  hevc_frame* dst;
  const hevc_params* p;
  unsigned x, y;  // CTU luma origin
  bool has_left, has_above;
  unsigned sub_x, sub_y;  // log2 of subsampling ratio
  unsigned qg_log2, cg_log2;
  int qp, cb_offset, cr_offset;
  bool pending_qp, pending_chroma;
} het_ctu;

typedef struct {
  unsigned x, y, log2_size, depth, part;
  bool intra, bypass;
  unsigned chroma_code[4], chroma_mode[4];
} het_cu;

static inline hevc_block* het_at(het_ctu* t, unsigned x, unsigned y) {
  return t->dst->block + (size_t)(y >> 2) * t->dst->block_stride + (x >> 2);
}

static inline bool het_adjacent(const hevc_ctu* a, const hevc_ctu* b) {
  return (a->tile == b->tile) && (a->slice == b->slice);
}

// Only direct neighbors of an aligned region's top left are used by the
// tree. Both precede it in Z order. Check slice/tile ownership at CTU edges.
static inline hevc_block* het_left(het_ctu* t, unsigned x, unsigned y) {
  return ((x != t->x) || t->has_left) ? het_at(t, x - 1, y) : NULL;
}

static inline hevc_block* het_above(het_ctu* t, unsigned x, unsigned y) {
  return ((y != t->y) || t->has_above) ? het_at(t, x, y - 1) : NULL;
}

static void het_pu_edges(het_ctu* t, unsigned x, unsigned y, unsigned w,
                         unsigned h) {
  hevc_block* b = het_at(t, x, y);
  for (unsigned i = 0; i < (w >> 2); ++i) b[i].pu_top = 1;
  for (unsigned j = 0; j < (h >> 2); ++j)
    b[j * t->dst->block_stride].pu_left = 1;
}

static void het_tu_edges(het_ctu* t, unsigned x, unsigned y, unsigned n,
                         unsigned cbf) {
  hevc_block* b = het_at(t, x, y);
  for (unsigned i = 0; i < (n >> 2); ++i) b[i].tu_top = 1;
  for (unsigned j = 0; j < (n >> 2); ++j) {
    hevc_block* row = b + j * t->dst->block_stride;
    row->tu_left = 1;
    if (cbf) {
      for (unsigned i = 0; i < (n >> 2); ++i) row[i].cbf_y = 1;
    }
  }
}

// 8.6.1. A quantization group never inherits a neighboring predictor across
// a CTU boundary, even for an available spatial neighbor. Preceding QpY is
// reset by the host at each independent entropy entry.
static int het_qpred(het_ctu* t, unsigned x, unsigned y) {
  int a = (x > t->x) ? het_at(t, x - 1, y)->qp : t->w->qprev;
  int b = (y > t->y) ? het_at(t, x, y - 1)->qp : t->w->qprev;
  return ((a + b + 1 + 128) / 2) - 64;
}

static int het_qprime(het_ctu* t, unsigned c) {
  const hevc_params* p = t->p;
  if (!c) return t->qp + 6 * ((int)p->luma_depth - 8);
  int bd = 6 * ((int)p->chroma_depth - 8);
  int qi = t->qp + ((c == 1) ? t->cb_offset : t->cr_offset);
  if (qi < -bd) qi = -bd;
  if (qi > 57) qi = 57;
  if (p->chroma == 1) {
    // Table 8-10. Outside the irregular span, the mapping is affine.
    static const int8_t mapped[14] = {29, 30, 31, 32, 33, 33, 34,
                                     34, 35, 35, 36, 36, 37, 37};
    if (qi > 43) qi -= 6;
    else if (qi >= 30) qi = mapped[qi - 30];
  } else if (qi > 51) {
    qi = 51;
  }
  return qi + bd;
}

static const char* het_update_qp(het_ctu* t, bool chroma) {
  const hevc_params* p = t->p;
  he_entropy* e = &t->w->entropy;
  if (t->pending_qp) {
    int delta = he_qp_delta(e);
    int bd = 6 * ((int)p->luma_depth - 8);
    if ((delta < -(26 + bd / 2)) || (delta > (25 + bd / 2)))
      return "HEVC: invalid CU QP delta";
    t->qp = (t->qp + delta + 52 + 2 * bd) % (52 + bd) - bd;
    t->pending_qp = false;
  }
  if (chroma && t->pending_chroma) {
    if (he_bin(e, HE_CTX_CU_CHROMA_QP_OFFSET_FLAG)) {
      unsigned n = p->chroma_qp_offset_list_len;
      if (!n || (n > 6)) return "HEVC: invalid chroma QP list length";
      unsigned idx = (n > 1) ? he_chroma_qp_offset_idx(e, n) : 0;
      if (idx >= n) return "HEVC: invalid chroma QP list index";
      t->cb_offset += p->cb_qp_offset_list[idx];
      t->cr_offset += p->cr_qp_offset_list[idx];
    }
    t->pending_chroma = false;
  }
  return he_fail(e) ? "HEVC: malformed CU QP syntax" : NULL;
}

static inline unsigned het_mpm(const hevc_block* b) {
  return (b && b->intra && !b->pcm) ? b->intra_mode : 1;
}

// 7.3.8.5, 8.4.2 and 8.4.3. Parse prev flags as a group before reading
// the mode indices. The preceding modes in this CU are available immediately.
static const char* het_intra_modes(het_ctu* t, het_cu* cu) {
  he_entropy* e = &t->w->entropy;
  bool prev[4];
  unsigned modes[4];
  unsigned split = cu->part == 3;
  unsigned num = split ? 4 : 1;
  unsigned n = 1u << (cu->log2_size - split);
  for (unsigned i = 0; i < num; ++i)
    prev[i] = he_bin(e, HE_CTX_PREV_INTRA_LUMA_PRED_FLAG) != 0;
  for (unsigned i = 0; i < num; ++i) {
    unsigned x = cu->x + (i & 1) * n;
    unsigned y = cu->y + (i >> 1) * n;
    unsigned idx = prev[i] ? he_intra_mode_idx(e) : he_intra_mode_rem(e);
    // MPM does not cross a CTB row even if prediction samples do.
    unsigned a = het_mpm(het_left(t, x, y));
    unsigned b = (y == t->y) ? 1 : het_mpm(het_above(t, x, y));
    modes[i] = wuffs_hevc__tree_math__luma_mode(&t->w->math, a, b, prev[i], idx);
    if (modes[i] > 34) return "HEVC: invalid luma mode";
    het_pu_edges(t, x, y, n, n);
    for (unsigned j = 0; j < n; j += 4) {
      hevc_block* row = het_at(t, x, y + j);
      for (unsigned k = 0; k < (n >> 2); ++k) row[k].intra_mode = (uint8_t)modes[i];
    }
  }
  if (t->p->chroma) {
    unsigned nc = (t->p->chroma == 3) ? num : 1;
    for (unsigned i = 0; i < nc; ++i) {
      cu->chroma_code[i] = he_chroma_mode(e);
      cu->chroma_mode[i] = wuffs_hevc__tree_math__chroma_mode(
          &t->w->math, modes[i], cu->chroma_code[i], t->p->chroma == 2);
      if (cu->chroma_mode[i] > 34) return "HEVC: invalid chroma mode";
    }
  }
  return he_fail(e) ? "HEVC: malformed intra prediction syntax" : NULL;
}

// 7.3.8.6 and 7.3.8.9. Decode PUs in the order required for the causal
// merge and motion-vector predictors. mvd_l1_zero_flag applies only to BI.
static const char* het_pu(het_ctu* t, const het_cu* cu, unsigned idx,
                          unsigned x, unsigned y, unsigned w, unsigned h,
                          bool skip, bool* merged) {
  he_entropy* e = &t->w->entropy;
  const hevc_params* p = t->p;
  hevc_inter_pu pu = {0};
  pu.x = x;
  pu.y = y;
  pu.w = w;
  pu.h = h;
  pu.cu_x = cu->x;
  pu.cu_y = cu->y;
  pu.cu_size = 1u << cu->log2_size;
  pu.part_idx = idx;
  pu.ref_idx[0] = pu.ref_idx[1] = -1;
  pu.merge_flag = skip || he_bin(e, HE_CTX_MERGE_FLAG);
  if (pu.merge_flag) {
    if (p->max_num_merge_cand > 1) pu.merge_idx = he_merge_idx(e, p->max_num_merge_cand);
    if (pu.merge_idx >= p->max_num_merge_cand) return "HEVC: invalid merge index";
  } else {
    unsigned direction = (p->slice_type == 0) ? he_inter_pred_idc(e, cu->depth, w, h) : 0;
    if ((direction > 2) || ((direction == 2) && ((w + h) == 12)))
      return "HEVC: invalid inter direction";
    for (unsigned list = 0; list < 2; ++list) {
      if ((direction != list) && (direction != 2)) continue;
      unsigned count = p->num_ref_idx_active[list];
      if (!count || (count > 15)) return "HEVC: invalid active reference count";
      unsigned ref = (count > 1) ? he_ref_idx(e, count) : 0;
      if (ref >= count) return "HEVC: invalid reference index";
      pu.ref_idx[list] = (int)ref;
      if (!list || (direction != 2) || !p->mvd_l1_zero) {
        int32_t dx, dy;
        if (!he_mvd(e, &dx, &dy)) return "HEVC: invalid motion difference";
        pu.mvd_x[list] = dx;
        pu.mvd_y[list] = dy;
      }
      pu.mvp_idx[list] = (int)he_bin(e, HE_CTX_MVP_FLAG);
    }
  }
  if (he_fail(e)) return "HEVC: malformed inter prediction syntax";
  *merged = pu.merge_flag != 0;
  het_pu_edges(t, x, y, w, h);
  return hevc_inter_predict(t->dst, p, t->dst->refs, &pu, &t->w->mc);
}

static const char* het_inter(het_ctu* t, const het_cu* cu, bool skip, bool* merged) {
  unsigned n = 1u << cu->log2_size;
  if (cu->part == 0)
    return het_pu(t, cu, 0, cu->x, cu->y, n, n, skip, merged);
  if (cu->part == 3) {
    n >>= 1;
    for (unsigned i = 0; i < 4; ++i) {
      const char* err = het_pu(t, cu, i, cu->x + (i & 1) * n,
                               cu->y + (i >> 1) * n, n, n, false, merged);
      if (err) return err;
    }
    return NULL;
  }
  // 2NxN / Nx2N and their quarter/three-quarter AMP variants.
  bool vertical = (cu->part == 2) || (cu->part >= 6);
  unsigned a = (cu->part <= 2) ? (n / 2) : ((cu->part & 1) ? (3 * n / 4) : (n / 4));
  unsigned b = n - a;
  const char* err = het_pu(t, cu, 0, cu->x, cu->y, vertical ? a : n,
                           vertical ? n : a, false, merged);
  if (err) return err;
  return het_pu(t, cu, 1, cu->x + (vertical ? a : 0), cu->y + (vertical ? 0 : a),
                vertical ? b : n, vertical ? n : b, false, merged);
}

// The descriptor travels in luma coordinates until the last transform in
// each chroma group. Each decoded transform owns exactly one plane square.
static const char* het_reconstruct(het_ctu* t, const het_cu* cu, unsigned c,
                                   unsigned x, unsigned y, unsigned log2_size,
                                   int mode, bool coded, int scale) {
  unsigned n = 1u << log2_size;
  hevc_plane* plane = &t->dst->plane[c];
  if ((x > plane->width) || (y > plane->height) ||
      (n > (plane->width - x)) || (n > (plane->height - y)))
    return "HEVC: transform outside coded plane";
  if (cu->intra) {
    const char* err = hevc_intra_predict(t->dst, t->p, c, x, y, log2_size,
                                         (unsigned)mode, cu->bypass);
    if (err) return err;
  }
  if (!coded && !scale) return NULL;
  hevc_tree_worker* w = t->w;
  int32_t* r = c ? w->chroma : w->luma;
  size_t bytes = n * n * sizeof(*r);
  if (coded) {
    if (!hevc_residual(&w->entropy, &w->residual, t->p, log2_size, c,
                       plane->depth, het_qprime(t, c), mode, cu->bypass, r))
      return "HEVC: invalid residual syntax";
  } else {
    // Cross-component prediction can supply a chroma residual without cbf.
    memset(r, 0, bytes);
  }
  uint16_t* dst = plane->data + (size_t)y * plane->stride + x;
  size_t span = (size_t)(n - 1) * plane->stride + n;
  return wuffs_hevc__tree_math__reconstruct(
      &w->math, wuffs_base__make_slice_u8((uint8_t*)dst, 2 * span),
      (uint64_t)plane->stride * 2, n, plane->depth,
      wuffs_base__make_slice_u8((uint8_t*)r, bytes),
      wuffs_base__make_slice_u8((uint8_t*)w->luma, scale ? bytes : 0),
      t->p->luma_depth, (uint32_t)scale).repr;
}

// 7.3.8.10. CBF layout in cc is Cb0,Cb1,Cr0,Cr1. In subsampled video
// the four 4x4 luma leaves share their parent's chroma indicators. A QP
// change can consequently be signalled before the last leaf carries chroma.
static const char* het_tu(het_ctu* t, const het_cu* cu, unsigned x, unsigned y,
                           unsigned log2_size, unsigned quadrant, bool cy,
                           unsigned cc) {
  const hevc_params* p = t->p;
  unsigned n = 1u << log2_size;
  if (cy || cc) {
    const char* err = het_update_qp(t, cc && !cu->bypass);
    if (err) return err;
  }
  het_tu_edges(t, x, y, n, cy);
  int mode = cu->intra ? (int)het_at(t, x, y)->intra_mode : -1;
  const char* err = het_reconstruct(t, cu, 0, x, y, log2_size, mode, cy, 0);
  if (err || !p->chroma) return err;
  if (t->sub_x && (log2_size == 2)) {
    if (quadrant != 3) return NULL;
    x -= 4;
    y -= 4;
    ++log2_size;
  }

  unsigned index = 0;
  if ((p->chroma == 3) && cu->intra && (cu->part == 3)) {
    unsigned half = 1u << (cu->log2_size - 1);
    index = ((y - cu->y >= half) ? 2 : 0) | ((x - cu->x >= half) ? 1 : 0);
  }
  bool cross = cy && p->cross_component_prediction_enabled &&
               (!cu->intra || (cu->chroma_code[index] == 4));
  int cmode = cu->intra ? (int)cu->chroma_mode[index] : -1;
  unsigned chroma_size = log2_size - t->sub_x;
  for (unsigned c = 1; c <= 2; ++c) {
    int scale = cross ? he_cross_scale(&t->w->entropy, c) : 0;
    for (unsigned k = 0; k <= (unsigned)(p->chroma == 2); ++k) {
      bool coded = (cc >> ((c - 1) * 2 + k)) & 1;
      if (!cu->intra && !coded && !scale) continue;
      err = het_reconstruct(t, cu, c, x >> t->sub_x,
                            (y >> t->sub_y) + (k << chroma_size),
                            chroma_size, cmode, coded, scale);
      if (err) return err;
    }
  }
  return he_fail(&t->w->entropy) ? "HEVC: invalid transform syntax" : NULL;
}

// 7.3.8.8 and 7.4.9.8. Carries the parent's chroma indicators through
// recursion. Forced splits neither consume a bin nor update contexts.
static const char* het_transform(het_ctu* t, const het_cu* cu,
                                  unsigned x, unsigned y, unsigned log2_size,
                                  unsigned depth, unsigned max_depth,
                                  unsigned quadrant, unsigned cc) {
  const hevc_params* p = t->p;
  he_entropy* e = &t->w->entropy;
  bool split = (log2_size > p->max_tb_log2) ||
               (!depth && cu->intra && (cu->part == 3)) ||
               (!depth && !cu->intra && cu->part && !max_depth);
  if (!split && (log2_size > p->min_tb_log2) && (depth < max_depth))
    split = he_bin(e, HE_CTX_SPLIT_TRANSFORM_FLAG + 5 - log2_size) != 0;
  if (((log2_size > 2) && p->chroma) || (p->chroma == 3)) {
    unsigned prev = cc;
    cc = 0;
    for (unsigned shift = 0; shift <= 2; shift += 2) {
      if (depth && !(prev & (1u << shift))) continue;
      cc |= he_bin(e, HE_CTX_CBF_CB + depth) << shift;
      if ((p->chroma == 2) && (!split || (log2_size == 3)))
        cc |= he_bin(e, HE_CTX_CBF_CB + depth) << (shift + 1);
    }
  }
  if (he_fail(e)) return "HEVC: malformed chroma block flags";
  if (split) {
    if (log2_size <= 2) return "HEVC: too many transform splits";
    unsigned n = 1u << (log2_size - 1);
    for (unsigned i = 0; i < 4; ++i) {
      const char* err = het_transform(t, cu, x + (i & 1) * n, y + (i >> 1) * n,
                                     log2_size - 1, depth + 1, max_depth, i, cc);
      if (err) return err;
    }
    return NULL;
  }
  bool cy = true;
  if (cu->intra || depth || cc) cy = he_bin(e, HE_CTX_CBF_LUMA + (depth == 0)) != 0;
  return het_tu(t, cu, x, y, log2_size, quadrant, cy, cc);
}

// 7.3.8.7 and 8.3. PCM values are in plane raster order. The arithmetic
// engine restarts without replacing the adapted context probabilities.
static const char* het_pcm(het_ctu* t, const het_cu* cu) {
  he_entropy* e = &t->w->entropy;
  if (!he_pcm_align(e)) return "HEVC: invalid PCM alignment";
  unsigned n = 1u << cu->log2_size;
  for (unsigned c = 0; c < (t->p->chroma ? 3u : 1u); ++c) {
    hevc_plane* plane = &t->dst->plane[c];
    unsigned sx = c ? t->sub_x : 0;
    unsigned sy = c ? t->sub_y : 0;
    unsigned bits = c ? t->p->pcm_chroma_depth : t->p->pcm_luma_depth;
    if (!bits || (bits > plane->depth)) return "HEVC: invalid PCM depth";
    for (unsigned j = 0; j < (n >> sy); ++j) {
      size_t row = (size_t)((cu->y >> sy) + j) * plane->stride + (cu->x >> sx);
      for (unsigned i = 0; i < (n >> sx); ++i)
        plane->data[row + i] = (uint16_t)(he_pcm_sample(e, bits) << (plane->depth - bits));
    }
  }
  return he_pcm_restart(e) ? NULL : "HEVC: invalid PCM substream";
}

// 7.3.8.5. Store each region only after determining its prediction class.
// Neighboring CUs see final QP, including any late delta within this CU.
static const char* het_unit(het_ctu* t, unsigned x, unsigned y, unsigned log2_size,
                             unsigned depth, const hevc_block* left,
                             const hevc_block* up) {
  he_entropy* e = &t->w->entropy;
  const hevc_params* p = t->p;
  unsigned n = 1u << log2_size;
  unsigned mask = (1u << t->qg_log2) - 1;
  if (!((x | y) & mask)) {
    t->pending_qp = p->cu_qp_delta_enabled != 0;
    t->qp = het_qpred(t, x, y);
  }
  mask = (1u << t->cg_log2) - 1;
  if (!((x | y) & mask)) {
    t->pending_chroma = p->cu_chroma_qp_offset_enabled != 0;
    t->cb_offset = p->pps_cb_qp_offset + p->slice_cb_qp_offset;
    t->cr_offset = p->pps_cr_qp_offset + p->slice_cr_qp_offset;
  }
  het_cu cu = {0};
  cu.x = x;
  cu.y = y;
  cu.log2_size = log2_size;
  cu.depth = depth;
  cu.bypass = p->transquant_bypass_enabled && he_bin(e, HE_CTX_CU_TRANSQUANT_BYPASS_FLAG);
  bool skip = false;
  if (p->slice_type != 2) {
    unsigned inc = (left && left->skip) + (up && up->skip);
    skip = he_bin(e, HE_CTX_CU_SKIP_FLAG + inc) != 0;
  }
  cu.intra = !skip && ((p->slice_type == 2) || he_bin(e, HE_CTX_PRED_MODE_FLAG));
  if (!skip && (!cu.intra || (log2_size == p->min_cb_log2)))
    cu.part = he_part_mode(e, cu.intra, log2_size, p->min_cb_log2, p->amp_enabled != 0);
  if ((cu.part > 7) || (cu.intra && cu.part && (cu.part != 3)) ||
      ((cu.part >= 4) && (log2_size < 4)))
    return "HEVC: invalid partition mode";
  bool pcm = cu.intra && !cu.part && p->pcm_enabled &&
             (log2_size >= p->pcm_min_log2) && (log2_size <= p->pcm_max_log2) &&
             he_terminate(e);
  if (he_fail(e)) return "HEVC: malformed coding unit";
  hevc_block* start = het_at(t, x, y);
  hevc_block b = {0};
  b.skip = skip;
  b.intra = cu.intra;
  b.bypass = cu.bypass;
  b.pcm = pcm;
  b.depth = (uint8_t)depth;
  b.ref_idx[0] = b.ref_idx[1] = -1;
  for (unsigned j = 0; j < (n >> 2); ++j) {
    hevc_block* row = start + j * t->dst->block_stride;
    for (unsigned i = 0; i < (n >> 2); ++i) row[i] = b;
  }

  const char* err;
  bool merged = false;
  if (pcm) {
    het_pu_edges(t, x, y, n, n);
    err = het_pcm(t, &cu);
  } else if (cu.intra) {
    err = het_intra_modes(t, &cu);
  } else {
    err = het_inter(t, &cu, skip, &merged);
  }
  if (err) return err;
  bool root = !skip && !pcm;
  if (root && !cu.intra && (cu.part || !merged))
    root = he_bin(e, HE_CTX_RQT_ROOT_CBF) != 0;
  if (root) {
    unsigned max_depth = cu.intra ? p->max_transform_hierarchy_depth_intra + (cu.part == 3)
                                  : p->max_transform_hierarchy_depth_inter;
    err = het_transform(t, &cu, x, y, log2_size, 0, max_depth, 0, 0);
    if (err) return err;
  } else {
    het_tu_edges(t, x, y, n, 0);
  }
  t->w->qprev = t->qp;
  for (unsigned j = 0; j < (n >> 2); ++j) {
    hevc_block* row = start + j * t->dst->block_stride;
    for (unsigned i = 0; i < (n >> 2); ++i) row[i].qp = (int8_t)t->qp;
  }
  return he_fail(e) ? "HEVC: truncated coding unit" : NULL;
}

// 7.3.8.4. Partial edge nodes split implicitly. A minimum-sized node must
// fit in its entirety, as the coded dimensions are MinCbSizeY multiples.
static const char* het_quad(het_ctu* t, unsigned x, unsigned y, unsigned log2_size) {
  const hevc_params* p = t->p;
  unsigned depth = p->ctb_log2 - log2_size;
  unsigned n = 1u << log2_size;
  bool split = (n > p->coded_width - x) || (n > p->coded_height - y);
  const hevc_block* left = het_left(t, x, y);
  const hevc_block* up = het_above(t, x, y);
  if (!split && (log2_size > p->min_cb_log2)) {
    unsigned inc = (left && (left->depth > depth)) + (up && (up->depth > depth));
    split = he_bin(&t->w->entropy, HE_CTX_SPLIT_CU_FLAG + inc) != 0;
  }
  if (!split) return het_unit(t, x, y, log2_size, depth, left, up);
  if (log2_size <= p->min_cb_log2) return "HEVC: incomplete minimum coding block";
  n >>= 1;
  for (unsigned i = 0; i < 4; ++i) {
    unsigned u = x + (i & 1) * n;
    unsigned v = y + (i >> 1) * n;
    if ((u < p->coded_width) && (v < p->coded_height)) {
      const char* err = het_quad(t, u, v, log2_size - 1);
      if (err) return err;
    }
  }
  return NULL;
}

const char* hevc_tree_init(hevc_tree_worker* w) {
  if (!w) return "HEVC: missing tree worker";
  wuffs_base__status z = wuffs_hevc__tree_math__initialize(
      &w->math, sizeof(w->math), WUFFS_VERSION, 0);
  if (z.repr) return z.repr;
  wuffs_hevc__tree_math__prepare(&w->math);
  const char* err = hevc_mc_init(&w->mc);
  return err ? err : hevc_residual_init(&w->residual);
}

const char* hevc_tree_decode(hevc_tree_worker* w, hevc_frame* dst,
                             const hevc_params* p, unsigned ctu_x, unsigned ctu_y) {
  if (!w || !dst || !p || !dst->block || !dst->ctu ||
      (p->ctb_log2 < 4) || (p->ctb_log2 > 6) ||
      (p->min_cb_log2 < 3) || (p->min_cb_log2 > p->ctb_log2) ||
      (p->min_tb_log2 < 2) || (p->min_tb_log2 >= p->min_cb_log2) ||
      (p->max_tb_log2 < p->min_tb_log2) || (p->max_tb_log2 > 5) ||
      (p->max_tb_log2 > p->ctb_log2) || (p->slice_type > 2) ||
      (p->diff_cu_qp_delta_depth > p->ctb_log2 - p->min_cb_log2) ||
      (p->diff_cu_chroma_qp_offset_depth > p->ctb_log2 - p->min_cb_log2) ||
      (p->max_transform_hierarchy_depth_intra > p->ctb_log2 - p->min_tb_log2) ||
      (p->max_transform_hierarchy_depth_inter > p->ctb_log2 - p->min_tb_log2) ||
      (p->chroma > 3) || (p->cross_component_prediction_enabled && (p->chroma != 3)) ||
      (p->luma_depth < 8) || (p->luma_depth > 16) ||
      (p->chroma && ((p->chroma_depth < 8) || (p->chroma_depth > 16))) ||
      (p->coded_width != dst->width) || (p->coded_height != dst->height) ||
      !dst->width || !dst->height || (dst->width > 65536) || (dst->height > 65536) ||
      ((p->coded_width | p->coded_height) & ((1u << p->min_cb_log2) - 1)) ||
      (ctu_x >= dst->ctu_stride) || (ctu_y >= dst->ctu_rows) ||
      (ctu_x > ((dst->width - 1) >> p->ctb_log2)) ||
      (ctu_y > ((dst->height - 1) >> p->ctb_log2)) ||
      (dst->block_stride < (dst->width >> 2)) ||
      (dst->block_rows < (dst->height >> 2)))
    return "HEVC: invalid coding tree geometry";

  het_ctu t = {0};
  t.w = w;
  t.dst = dst;
  t.p = p;
  t.x = ctu_x << p->ctb_log2;
  t.y = ctu_y << p->ctb_log2;
  t.sub_x = (p->chroma == 1) || (p->chroma == 2);
  t.sub_y = p->chroma == 1;
  t.qg_log2 = p->ctb_log2 - p->diff_cu_qp_delta_depth;
  t.cg_log2 = p->ctb_log2 - p->diff_cu_chroma_qp_offset_depth;
  for (unsigned c = 0; c < (p->chroma ? 3u : 1u); ++c) {
    const hevc_plane* plane = &dst->plane[c];
    if (!plane->data || (plane->depth != (c ? p->chroma_depth : p->luma_depth)) ||
        (plane->width != (dst->width >> (c ? t.sub_x : 0))) ||
        (plane->height != (dst->height >> (c ? t.sub_y : 0))) ||
        (plane->stride < plane->width))
      return "HEVC: invalid reconstruction plane";
  }

  hevc_ctu* here = dst->ctu + (size_t)ctu_y * dst->ctu_stride + ctu_x;
  t.has_left = ctu_x && het_adjacent(here, here - 1);
  t.has_above = ctu_y && het_adjacent(here, here - dst->ctu_stride);
  if (p->slice_type != 2) {
    if (!dst->refs) return "HEVC: missing slice reference lists";
    for (unsigned k = 0; k < (p->slice_type ? 1u : 2u); ++k) {
      unsigned count = dst->refs->count[k];
      if (!count || (count > 15) || (count != p->num_ref_idx_active[k]))
        return "HEVC: inconsistent slice reference count";
      here->ref_long[k] = 0;
      for (unsigned i = 0; i < count; ++i) {
        const hevc_frame* ref = dst->refs->list[k][i];
        if (!ref) return "HEVC: absent active reference";
        here->ref_poc[k][i] = ref->poc;
        if (dst->refs->long_term[k][i]) here->ref_long[k] |= (uint16_t)(1u << i);
      }
    }
  }
  const char* err = he_filters_sao_read(&w->entropy, dst, p, ctu_x, ctu_y);
  return err ? err : het_quad(&t, t.x, t.y, p->ctb_log2);
}
