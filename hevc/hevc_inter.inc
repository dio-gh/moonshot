// H.265 V11, 6.4 and 8.5.3.2. The host resolves frame pointers and
// collects a bounded set of prior 4x4 blocks. Wuffs selects the motion,
// derives scaled vectors, adds the decoded differences, and predicts
// the samples. No reference pointers survive the current picture.
#include "hevc_inter.h"
#include "hevc_mc.h"
#include <string.h>

static inline uint32_t hevc_inter_xy(int x, int y) {
  return ((uint32_t)x & 65535u) | ((uint32_t)y << 16);
}

static inline int hevc_inter_s16(uint32_t code) {
  return (int)((code & 65535u) ^ 32768u) - 32768;
}

// Clause 8.3.1 restricts the picture order count to signed 32 bits and
// any difference used for prediction to signed 16 bits.
static inline uint64_t hevc_inter_word(int64_t poc, int64_t other, int index,
                                       bool lt, uint32_t xy) {
  if (poc < INT32_MIN || poc > INT32_MAX || other < INT32_MIN || other > INT32_MAX)
    return 0;
  int64_t delta = poc - other;
  if (delta < -32768 || delta > 32767 || (!delta && !lt)) return 0;
  return ((uint64_t)(index + 1) << 49) | ((uint64_t)lt << 48) |
         ((uint64_t)(delta + 32768) << 32) | xy;
}

static inline const hevc_ctu* hevc_inter_ctu_at(const hevc_frame* f,
                                                unsigned x, unsigned y) {
  return f->ctu + (size_t)(y >> f->ctb_log2) * f->ctu_stride + (x >> f->ctb_log2);
}

static inline const hevc_block* hevc_inter_block_at(const hevc_frame* f,
                                                    unsigned x, unsigned y) {
  return f->block + (size_t)(y >> 2) * f->block_stride + (x >> 2);
}

// 6.4.1. Within one CTU the higher differing coordinate bit wins,
// with ties resolved in favour of y. A CTU has at most 64 columns,
// so three spreading operations suffice to cover all lower bits.
static inline bool hevc_inter_z_available(const hevc_frame* frame,
                                          const hevc_params* ps,
                                          unsigned x, unsigned y,
                                          unsigned nx, unsigned ny) {
  unsigned log2 = frame->ctb_log2;
  if (((x ^ nx) | (y ^ ny)) >> log2) {
    if ((ny >> log2) > (y >> log2) ||
        ((ny >> log2) == (y >> log2) && (nx >> log2) > (x >> log2)))
      return false;
    const hevc_ctu* a = hevc_inter_ctu_at(frame, x, y);
    const hevc_ctu* b = hevc_inter_ctu_at(frame, nx, ny);
    return a->tile == b->tile && a->slice == b->slice;
  }
  unsigned dx = (x ^ nx) >> ps->min_tb_log2;
  unsigned dy = (y ^ ny) >> ps->min_tb_log2;
  dy |= dy >> 1;
  dy |= dy >> 2;
  dy |= dy >> 4;
  return dx > dy ? nx < x : (!dy || ny < y);
}

// 6.4.2, 8.5.3.2.3 and 8.5.3.2.7. Unsigned subtraction sends a
// missing top or left coordinate above the corresponding frame bound.
static inline const hevc_block* hevc_inter_neighbor(
    const hevc_frame* dst, const hevc_params* ps, const hevc_inter_pu* pu,
    unsigned position, unsigned nx, unsigned ny) {
  if (nx >= dst->width || ny >= dst->height) return NULL;
  if (pu->merge_flag) {
    if ((((pu->x ^ nx) | (pu->y ^ ny)) >> ps->log2_parallel_merge_level) == 0)
      return NULL;
    if (pu->part_idx == 1 && ((position == 1 && pu->h == pu->cu_size) ||
                              (position == 3 && pu->w == pu->cu_size)))
      return NULL;
  }
  if (nx - pu->cu_x < pu->cu_size && ny - pu->cu_y < pu->cu_size) {
    if (pu->part_idx == 1 && pu->w * 2 == pu->cu_size &&
        pu->h * 2 == pu->cu_size && ny >= pu->cu_y + pu->h &&
        nx < pu->cu_x + pu->w)
      return NULL;
  } else if (!hevc_inter_z_available(dst, ps, pu->x, pu->y, nx, ny)) {
    return NULL;
  }
  const hevc_block* block = hevc_inter_block_at(dst, nx, ny);
  return block->intra ? NULL : block;
}

// Convert a spatial or temporal neighbour into the pair of descriptors
// used by inter.wuffs. A spatial reference is from the current slice.
// A temporal one uses only the POC and marking retained in the old CTU.
static bool hevc_inter_collect(wuffs_hevc__motion_candidates* c,
                               unsigned slot, const hevc_frame* f,
                               const hevc_refs* refs, const hevc_ctu* old,
                               const hevc_block* block) {
  uint64_t word[2] = {0, 0};
  for (int k = 0; k < 2; k++) {
    int index = block->ref_idx[k];
    if (index == -1) continue;
    if ((unsigned)index >= 15) return false;
    int64_t poc;
    bool lt;
    if (old) {
      poc = old->ref_poc[k][index];
      lt = (old->ref_long[k] & (1u << index)) != 0;
    } else {
      if (index >= refs->count[k] || !refs->list[k][index]) return false;
      poc = refs->list[k][index]->poc;
      lt = refs->long_term[k][index];
    }
    word[k] = hevc_inter_word(f->poc, poc, index, lt,
                              hevc_inter_xy(block->mv[k][0], block->mv[k][1]));
    if (!word[k]) return false;
  }
  wuffs_hevc__motion_candidates__put(c, slot, word[0], word[1]);
  return (word[0] | word[1]) != 0;
}

static bool hevc_inter_grid_valid(const hevc_frame* f) {
  if (!f || !f->ctu || !f->block || f->ctb_log2 < 4 || f->ctb_log2 > 6 ||
      !f->width || !f->height)
    return false;
  return ((f->width - 1) >> 2) < f->block_stride &&
         ((f->height - 1) >> 2) < f->block_rows &&
         ((f->width - 1) >> f->ctb_log2) < f->ctu_stride &&
         ((f->height - 1) >> f->ctb_log2) < f->ctu_rows;
}

static bool hevc_inter_temporal(wuffs_hevc__motion_candidates* c,
                                const hevc_frame* dst, const hevc_refs* refs,
                                const hevc_inter_pu* pu) {
  const hevc_frame* col = refs->collocated;
  if (!hevc_inter_grid_valid(col) || col->width != dst->width ||
      col->height != dst->height)
    return false;
  // 8.5.3.2.8 selects the bottom-right candidate only in the same
  // CTU row. Synchronize before loading either motion entry. Awaiting
  // the lower of the two locations also covers the centre fallback.
  unsigned first = pu->x + pu->w >= dst->width || pu->y + pu->h >= dst->height ||
                   ((pu->y ^ (pu->y + pu->h)) >> dst->ctb_log2);
  unsigned row = (pu->y + (pu->h >> first)) & ~15u;
  if (!hevc_await_rows(col, row)) return false;
  for (unsigned i = first; i < 2; i++) {
    unsigned x = (pu->x + (pu->w >> i)) & ~15u;
    unsigned y = (pu->y + (pu->h >> i)) & ~15u;
    const hevc_block* block = hevc_inter_block_at(col, x, y);
    if (!block->intra && !hevc_inter_collect(c, 5 + i, col, refs,
                            hevc_inter_ctu_at(col, x, y), block))
      return false;
  }
  return true;
}

const char* hevc_inter_predict(hevc_frame* dst, const hevc_params* ps,
                               const hevc_refs* refs, const hevc_inter_pu* pu, hevc_mc_state* mc) {
  if (!ps || !refs || !pu || !hevc_inter_grid_valid(dst) ||
      ps->min_tb_log2 < 2 || ps->min_tb_log2 > 5 ||
      ps->log2_parallel_merge_level < 2 || ps->log2_parallel_merge_level > 6 ||
      ps->slice_type > 1 || !refs->count[0] || refs->count[0] > 15 ||
      refs->count[1] > 15 || (ps->slice_type == 0) != (refs->count[1] != 0) ||
      !pu->w || !pu->h || ((pu->x | pu->y | pu->w | pu->h) & 3) ||
      pu->cu_size < 8 || pu->cu_size > (1u << dst->ctb_log2) ||
      (pu->cu_size & (pu->cu_size - 1)) ||
      ((pu->cu_x | pu->cu_y) & (pu->cu_size - 1)) ||
      pu->cu_size > dst->width || pu->cu_size > dst->height ||
      pu->cu_x > dst->width - pu->cu_size || pu->cu_y > dst->height - pu->cu_size ||
      pu->w > pu->cu_size || pu->h > pu->cu_size ||
      pu->x - pu->cu_x > pu->cu_size - pu->w ||
      pu->y - pu->cu_y > pu->cu_size - pu->h || pu->part_idx > 3)
    return "HEVC invalid inter geometry or lists";
  if (pu->merge_flag && (pu->merge_idx >= ps->max_num_merge_cand || pu->merge_idx >= 5))
    return "HEVC invalid merge index";

  wuffs_hevc__motion_candidates c;
  wuffs_base__status init = wuffs_hevc__motion_candidates__initialize(
      &c, sizeof(c), WUFFS_VERSION, 0);
  if (init.repr) return init.repr;

  int indices[2] = {-1, -1};
  int mv[2][2] = {{0, 0}, {0, 0}};
  uint64_t target[2] = {0, 0};
  for (unsigned k = 0; k < 2; k++) {
    int index = pu->merge_flag ? (refs->count[k] ? 0 : -1) : pu->ref_idx[k];
    if (index == -1) continue;
    if ((unsigned)index >= refs->count[k] || !refs->list[k][index])
      return "HEVC prediction reference out of range";
    target[k] = hevc_inter_word(dst->poc, refs->list[k][index]->poc,
                                index, refs->long_term[k][index], 0);
    if (!target[k]) return "HEVC invalid prediction distance";
  }
  if (!(target[0] | target[1])) return "HEVC missing prediction direction";
  wuffs_hevc__motion_candidates__put(&c, 7, target[0], target[1]);

  // Equations 8-110..113 share one 8x8 merge list. The original size
  // still decides whether bidirectional prediction is allowed (8-126).
  hevc_inter_pu whole;
  const hevc_inter_pu* shape = pu;
  if (pu->merge_flag && ps->log2_parallel_merge_level > 2 && pu->cu_size == 8) {
    whole = *pu;
    whole.x = pu->cu_x;
    whole.y = pu->cu_y;
    whole.w = whole.h = 8;
    whole.part_idx = 0;
    shape = &whole;
  }
  unsigned x = shape->x, y = shape->y, w = shape->w, h = shape->h;
  const unsigned nx[5] = {x - 1, x - 1, x + w, x + w - 1, x - 1};
  const unsigned ny[5] = {y + h, y + h - 1, y - 1, y - 1, y - 1};
  const unsigned priority[5] = {1, 3, 2, 0, 4};
  bool need_temporal = ps->temporal_mvp_enabled != 0;
  for (unsigned i = 0; i < 5; i++) {
    unsigned j = priority[i];
    const hevc_block* b = hevc_inter_neighbor(dst, ps, shape, j, nx[j], ny[j]);
    if (b) {
      if (!hevc_inter_collect(&c, j, dst, refs, NULL, b))
        return "HEVC invalid spatial motion reference";
      if (pu->merge_flag && pu->merge_idx == 0) {
        // The first available spatial candidate is never pruned.
        need_temporal = false;
        break;
      }
    }
  }
  if (need_temporal && !hevc_inter_temporal(&c, dst, refs, shape))
    return "HEVC invalid collocated motion reference";

  unsigned choice = refs->no_backward ? 2 : ps->collocated_from_l0;
  if (pu->merge_flag) {
    wuffs_hevc__motion_candidates__merge(&c, pu->merge_idx, refs->count[0],
                                         refs->count[1], choice, pu->w + pu->h == 12);
    for (unsigned k = 0; k < 2; k++) {
      uint64_t word = wuffs_hevc__motion_candidates__merged(&c, k);
      indices[k] = (int)((word >> 49) & 15) - 1;
      mv[k][0] = hevc_inter_s16((uint32_t)word);
      mv[k][1] = hevc_inter_s16((uint32_t)(word >> 16));
    }
  } else {
    for (unsigned k = 0; k < 2; k++) {
      indices[k] = pu->ref_idx[k];
      if (indices[k] < 0) continue;
      if ((unsigned)pu->mvp_idx[k] > 1 || pu->mvd_x[k] < -32768 ||
          pu->mvd_x[k] > 32767 || pu->mvd_y[k] < -32768 || pu->mvd_y[k] > 32767)
        return "HEVC invalid motion difference";
      uint32_t raw = wuffs_hevc__motion_candidates__explicit_mv(
          &c, k, pu->mvp_idx[k] != 0, choice, hevc_inter_xy(pu->mvd_x[k], pu->mvd_y[k]));
      mv[k][0] = hevc_inter_s16(raw);
      mv[k][1] = hevc_inter_s16(raw >> 16);
    }
  }

  const char* error = hevc_mc_predict(dst, ps, refs, pu->x, pu->y, pu->w, pu->h,
                                      indices, mv, mc);
  if (error) return error;
  // Pack once per PU. The motion fields of each covered grid entry
  // are identical. Leave the unrelated syntax and filter fields alone.
  const int8_t index_pair[2] = {(int8_t)indices[0], (int8_t)indices[1]};
  const int16_t displacement[2][2] = {
      {(int16_t)mv[0][0], (int16_t)mv[0][1]},
      {(int16_t)mv[1][0], (int16_t)mv[1][1]},
  };
  unsigned cols = pu->w >> 2, rows = pu->h >> 2;
  size_t stride = dst->block_stride;
  hevc_block* start = dst->block + (pu->y >> 2) * stride + (pu->x >> 2);
  for (unsigned j = 0; j < rows; j++) {
    hevc_block* row = start + j * stride;
    for (unsigned i = 0; i < cols; i++) {
      memcpy(row[i].ref_idx, index_pair, sizeof(index_pair));
      memcpy(row[i].mv, displacement, sizeof(displacement));
    }
  }
  return NULL;
}
