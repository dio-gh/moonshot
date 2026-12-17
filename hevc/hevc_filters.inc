// H.265 V11 clauses 7.3.8.3, 7.4.9.3 and 8.7. Wuffs decodes the syntax and
// filters sample arrays. This adapter schedules the two directions and
// resolves CTU, prediction and transform ownership in the host's grids.
#include <stdlib.h>
#include <string.h>
#include "hevc_filters.h"

const char*
he_filters_sao_read(he_entropy* e, hevc_frame* dst, const hevc_params* p,
                    unsigned x, unsigned y) {
  if (x >= dst->ctu_stride || y >= dst->ctu_rows ||
      p->beta_offset_div2 < -6 || p->beta_offset_div2 > 6 ||
      p->tc_offset_div2 < -6 || p->tc_offset_div2 > 6) {
    return "HEVC invalid CTU filter parameters";
  }
  size_t index = (size_t)y * dst->ctu_stride + x;
  hevc_ctu* t = dst->ctu + index;
  t->db_disabled = !!p->deblocking_filter_disabled;
  t->across_slices = !!p->loop_filter_across_slices_enabled;
  t->beta_div2 = (int8_t)p->beta_offset_div2;
  t->tc_div2 = (int8_t)p->tc_offset_div2;
  const unsigned enabled = (p->sao_luma ? 1u : 0u) |
                           (p->sao_chroma && p->chroma ? 2u : 0u);
  if (!enabled) {
    memset(t->sao_kind, 0, sizeof t->sao_kind);
    return NULL;
  }
  // 7.3.8.3 compares *raster* addresses against SliceAddrRs. Even if
  // cross-slice loop filtering is enabled, merging across it is forbidden.
  unsigned neighbors = 0;
  if (x && index > t->slice && t->tile == dst->ctu[index - 1].tile) {
    neighbors = 1;
  }
  if (y && index - dst->ctu_stride >= t->slice &&
      t->tile == dst->ctu[index - dst->ctu_stride].tile) {
    neighbors |= 2;
  }
  if (!he_sao_read(e, enabled, neighbors, p->luma_depth,
                   p->chroma ? p->chroma_depth : p->luma_depth)) {
    return "HEVC invalid sample adaptive offsets";
  }
  const unsigned merge = he_sao_merge(e);
  if (merge) {
    if (merge > 2 || !(merge & neighbors)) {
      return "HEVC invalid SAO merge";
    }
    const hevc_ctu* prev = &dst->ctu[index - (merge == 1 ? 1 : dst->ctu_stride)];
    if (prev->slice != t->slice) {
      return "HEVC cross-slice SAO merge";
    }
    memcpy(t->sao_kind, prev->sao_kind, sizeof t->sao_kind);
    memcpy(t->sao_pos, prev->sao_pos, sizeof t->sao_pos);
    memcpy(t->sao_offset, prev->sao_offset, sizeof t->sao_offset);
  } else {
    for (unsigned c = 0; c < 3; c++) {
      t->sao_kind[c] = (uint8_t)he_sao_kind(e, c);
      t->sao_pos[c] = (uint8_t)he_sao_position(e, c);
      unsigned shift = c ? p->log2_sao_offset_scale_chroma
                         : p->log2_sao_offset_scale_luma;
      unsigned depth = c ? p->chroma_depth : p->luma_depth;
      if (shift > 2 || (shift && depth < 10 + shift)) {
        return "HEVC invalid SAO offset scale";
      }
      for (unsigned j = 0; j < 4; j++) {
        // Abs(offset) <= 31. Multiplication is defined for negative values.
        t->sao_offset[c][j] = (int8_t)(he_sao_offset(e, c, j) * (1 << shift));
      }
    }
  }
  return NULL;
}

// 8.7.2.4. Compare actual pictures, also accepting a prediction from the
// opposite list. For two vectors on the same reference either pairing is
// sufficient, but both components must be close in the same pairing.
static inline bool
he_db_pair(const hevc_block* a, const hevc_ctu* at, unsigned i,
           const hevc_block* b, const hevc_ctu* bt, unsigned j) {
  const int ai = a->ref_idx[i];
  const int bj = b->ref_idx[j];
  if (ai < 0 || bj < 0) {
    return ai < 0 && bj < 0;
  }
  return ai < 16 && bj < 16 && at->ref_poc[i][ai] == bt->ref_poc[j][bj] &&
         abs((int)a->mv[i][0] - b->mv[j][0]) < 4 &&
         abs((int)a->mv[i][1] - b->mv[j][1]) < 4;
}

static inline unsigned
he_db_strength(const hevc_block* a, const hevc_ctu* at,
               const hevc_block* b, const hevc_ctu* bt, bool transform) {
  if (a->intra || b->intra) {
    return 2;
  }
  if (transform && (a->cbf_y || b->cbf_y)) {
    return 1;
  }
  return !((he_db_pair(a, at, 0, b, bt, 0) && he_db_pair(a, at, 1, b, bt, 1)) ||
           (he_db_pair(a, at, 0, b, bt, 1) && he_db_pair(a, at, 1, b, bt, 0)));
}

static inline bool
he_filterable(const hevc_block* b, const hevc_params* p) {
  return !b->bypass && !(b->pcm && p->pcm_loop_filter_disabled);
}

// Table 8-12. beta is zero through 15, grows by one through 28, then by two.
static inline unsigned
he_db_beta(int i) {
  return i < 16 ? 0u : (unsigned)(i <= 28 ? i - 10 : i < 51 ? 2 * i - 38 : 64);
}

static inline unsigned
he_db_tc(int i) {
  static const uint8_t from18[36] = {
      1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4,
      4, 4, 5, 5, 6, 6, 7, 8, 9, 10, 11, 13, 14, 16, 18, 20, 22, 24};
  return i < 18 ? 0u : from18[i > 53 ? 35 : i - 18];
}

// Equations 8-382 to 8-384 and Table 8-10. No slice or CU chroma
// adjustment contributes to deblocking.
static inline int
he_db_chroma_qp(int qpi, unsigned chroma) {
  static const uint8_t mid[14] = {29, 30, 31, 32, 33, 33, 34, 34,
                                  35, 35, 36, 36, 37, 37};
  if (chroma != 1) {
    return qpi < 51 ? qpi : 51;
  }
  return qpi < 30 ? qpi : qpi > 43 ? qpi - 6 : mid[qpi - 30];
}

static inline bool
he_db_apply(wuffs_hevc__deblock* f, hevc_plane* plane, unsigned x,
            unsigned y, bool horizontal, unsigned beta, unsigned tc,
            unsigned sides, bool chroma) {
  const unsigned scale = plane->depth - 8;
  const unsigned across = horizontal ? plane->stride : 1;
  const unsigned along = horizontal ? 1 : plane->stride;
  // x or y >= 8 in this component. The coded plane dimensions are
  // multiples of four, even at the last incomplete CTU.
  uint16_t* start = plane->data + ((size_t)y * plane->stride + x - 4u * across);
  wuffs_base__slice_u8 line = wuffs_base__make_slice_u8(
      (uint8_t*)start, 2u * (7u * across + 3u * along + 1u));
  return !wuffs_hevc__deblock__stream(f, line, 2 * across, 2 * along,
                                      beta << scale, tc << scale,
                                      (1u << plane->depth) - 1, sides, chroma).repr;
}

// 8.7.2.1 to 8.7.2.5.2. Each eligible edge is eight samples from the next
// one, reads four samples on each side and writes at most three. This lets
// us process disjoint segments of one direction in raster order.
static bool
he_db_direction(wuffs_hevc__deblock* f, hevc_frame* d, const hevc_params* p,
                bool horizontal, unsigned first, unsigned end) {
  const unsigned xs = d->chroma_format == 1 || d->chroma_format == 2;
  const unsigned ys = d->chroma_format == 1;
  const unsigned shift = d->ctb_log2;
  for (unsigned y = horizontal && !first ? 8 : first; y < end; y += horizontal ? 8 : 4) {
    const hevc_block* row = d->block + (size_t)(y >> 2) * d->block_stride;
    for (unsigned x = horizontal ? 0 : 8; x < d->width; x += horizontal ? 4 : 8) {
      const hevc_block* b = row + (x >> 2);
      const bool transform = horizontal ? b->tu_top : b->tu_left;
      if (!transform && !(horizontal ? b->pu_top : b->pu_left)) {
        continue;
      }
      const hevc_ctu* bt = &d->ctu[(size_t)(y >> shift) * d->ctu_stride + (x >> shift)];
      if (bt->db_disabled) {
        continue;
      }
      const hevc_block* a = b - (horizontal ? d->block_stride : 1);
      const hevc_ctu* at = bt;
      if (((horizontal ? y : x) & ((1u << shift) - 1)) == 0) {
        at -= horizontal ? d->ctu_stride : 1;
        if ((at->tile != bt->tile && !p->loop_filter_across_tiles_enabled) ||
            (at->slice != bt->slice && !bt->across_slices)) {
          continue;
        }
      }
      unsigned strength = he_db_strength(a, at, b, bt, transform);
      if (!strength) {
        continue;
      }
      unsigned sides = he_filterable(a, p) | (he_filterable(b, p) << 1);
      if (!sides) {
        continue;
      }
      int qp = (a->qp + b->qp + 257) / 2 - 128;
      unsigned tc = he_db_tc(qp + 2 * ((int)strength - 1 + bt->tc_div2));
      unsigned beta = he_db_beta(qp + 2 * bt->beta_div2);
      if (tc && beta &&
          !he_db_apply(f, &d->plane[0], x, y, horizontal, beta, tc, sides, false)) {
        return false;
      }
      if (strength != 2 || !d->chroma_format) {
        continue;
      }
      unsigned cx = x >> xs, cy = y >> ys;
      if (((horizontal ? cy : cx) & 7) || ((horizontal ? cx : cy) & 3)) {
        continue;
      }
      for (unsigned c = 1; c < 3; c++) {
        int offset = c == 1 ? p->pps_cb_qp_offset : p->pps_cr_qp_offset;
        int qpc = he_db_chroma_qp(qp + offset, d->chroma_format);
        tc = he_db_tc(qpc + 2 + 2 * bt->tc_div2);
        if (tc && !he_db_apply(f, &d->plane[c], cx, cy, horizontal, 0, tc, sides, true)) {
          return false;
        }
      }
    }
  }
  return true;
}

// In 8.7.3.2 the later MinTbAddrZs controls a cross-slice neighbor, even
// for a diagonal at a tile corner. Across CTUs this is tile order followed
// by raster order within the tile. The frame's CTU map is in raster order.
static bool
he_eo_neighbor(const hevc_frame* d, const hevc_params* p, const hevc_ctu* a,
               unsigned x, unsigned y) {
  if (x >= d->ctu_stride || y >= d->ctu_rows) {
    return false;
  }
  const hevc_ctu* b = &d->ctu[(size_t)y * d->ctu_stride + x];
  bool later = a > b;
  if (a->tile != b->tile) {
    if (!p->loop_filter_across_tiles_enabled) {
      return false;
    }
    later = a->tile > b->tile;
  }
  return a->slice == b->slice || (later ? a : b)->across_slices;
}

// Clip an edge-offset direction against CTU availability. At a corner
// only its actual two neighbors matter. A diagonal may reach a different
// slice even when neither of the axial neighbors crosses that boundary.
static void
he_eo_mask(uint8_t* allow, const hevc_frame* d, const hevc_params* p,
           const hevc_ctu* t, unsigned cx, unsigned cy,
           unsigned w, unsigned h, unsigned direction) {
  const bool horizontal = direction != 1;
  const bool vertical = direction != 0;
  bool left = horizontal && !he_eo_neighbor(d, p, t, cx - 1, cy);
  bool right = horizontal && !he_eo_neighbor(d, p, t, cx + 1, cy);
  bool up = vertical && !he_eo_neighbor(d, p, t, cx, cy - 1);
  bool down = vertical && !he_eo_neighbor(d, p, t, cx, cy + 1);
  if (left || right) {
    for (unsigned j = 0; j < h; j++) {
      if (left) {
        allow[j * w] = 0;
      }
      if (right) {
        allow[(j + 1) * w - 1] = 0;
      }
    }
  }
  if (up) {
    memset(allow, 0, w);
  }
  if (down) {
    memset(allow + (h - 1) * w, 0, w);
  }
  if (direction == 2) {
    allow[0] = he_eo_neighbor(d, p, t, cx - 1, cy - 1);
    allow[w * h - 1] = he_eo_neighbor(d, p, t, cx + 1, cy + 1);
  } else if (direction == 3) {
    allow[w - 1] = he_eo_neighbor(d, p, t, cx + 1, cy - 1);
    allow[(h - 1) * w] = he_eo_neighbor(d, p, t, cx - 1, cy + 1);
  }
}

typedef struct {
  wuffs_hevc__sao_filter filter;
  uint16_t src[66 * 66];
  uint8_t allow[64 * 64];
  uint16_t left[64];
} he_sao_stage;

// Preserve the unmodified bottom row for the next CTU row, and the last
// column for the next CTU. The remaining border comes from the picture
// itself. The saved rows include the diagonal neighbors of an edge CTU.
static bool
he_sao_plane(he_sao_stage* stage, hevc_frame* d, const hevc_params* p,
             unsigned c, uint16_t* rows, unsigned first, unsigned end,
             const uint16_t* next_band) {
  hevc_plane* plane = &d->plane[c];
  const unsigned xs = c && (d->chroma_format == 1 || d->chroma_format == 2);
  const unsigned ys = c && d->chroma_format == 1;
  const unsigned dx = 1u << (d->ctb_log2 - xs);
  const unsigned dy = 1u << (d->ctb_log2 - ys);
  const unsigned stride = plane->stride;
  for (unsigned cy = first; cy < end; cy++) {
    uint16_t* above = rows + (cy & 1) * plane->width;
    uint16_t* bottom = rows + (!(cy & 1)) * plane->width;
    unsigned y = cy * dy;
    unsigned h = plane->height - y < dy ? plane->height - y : dy;
    uint16_t* base = plane->data + (size_t)y * stride;
    if (y + h < plane->height) {
      memcpy(bottom, base + (size_t)(h - 1) * stride, 2 * plane->width);
    }
    bool saved = false;
    for (unsigned cx = 0; cx < d->ctu_stride; cx++) {
      const hevc_ctu* t = &d->ctu[(size_t)cy * d->ctu_stride + cx];
      unsigned x = cx * dx;
      unsigned w = plane->width - x < dx ? plane->width - x : dx;
      if (!t->sao_kind[c]) {
        saved = false;
        continue;
      }
      const unsigned pitch = w + 2;
      unsigned pad_left = x != 0;
      unsigned pad_right = x + w < plane->width;
      size_t bytes = 2 * (pad_left + w + pad_right);
      if (t->sao_kind[c] == 1) {
        // Band offsets only read the current pixel. Preserve this
        // column for a possible edge offset in the next CTU.
        for (unsigned j = 0; j < h; j++) {
          stage->left[j] = base[(size_t)j * stride + x + w - 1];
        }
      } else {
        if (y) {
          memcpy(stage->src + 1 - pad_left, above + x - pad_left, bytes);
        }
        // When the source extends beyond the picture, the corresponding
        // border slots are never read by an enabled edge comparison.
        for (unsigned j = 0; j < h; j++) {
          const uint16_t* line = base + (size_t)j * stride + x;
          uint16_t* block = stage->src + (j + 1) * pitch + 1;
          memcpy(block - pad_left, line - pad_left, bytes);
          if (saved) {
            block[-1] = stage->left[j];
          }
          stage->left[j] = line[w - 1];
        }
        if (y + h < plane->height) {
          // For the last CTU of a parallel band, the next worker can
          // already be writing to this neighbor. Read its snapshot only.
          const uint16_t* below = next_band && cy + 1 == end
                                      ? next_band : base + (size_t)h * stride;
          memcpy(stage->src + (h + 1) * pitch + 1 - pad_left,
                 below + x - pad_left, bytes);
        }
      }
      saved = true;

      memset(stage->allow, 1, w * h);
      if (t->sao_kind[c] == 2) {
        he_eo_mask(stage->allow, d, p, t, cx, cy, w, h, t->sao_pos[c]);
      }
      if (p->pcm_loop_filter_disabled || p->transquant_bypass_enabled) {
        // Both exclusions apply to whole CUs, whose minimum size is 8x8.
        const unsigned bw = 8 >> xs, bh = 8 >> ys;
        for (unsigned j = 0; j < h; j += bh) {
          for (unsigned i = 0; i < w; i += bw) {
            const hevc_block* b = &d->block[
                (size_t)((y + j) >> (2 - ys)) * d->block_stride +
                ((x + i) >> (2 - xs))];
            if (!he_filterable(b, p)) {
              for (unsigned k = 0; k < bh; k++) {
                memset(stage->allow + (j + k) * w + i, 0, bw);
              }
            }
          }
        }
      }
      wuffs_base__status status = wuffs_hevc__sao_filter__stream(
          &stage->filter,
          wuffs_base__make_slice_u8((uint8_t*)stage->src, 2 * pitch * (h + 2)),
          wuffs_base__make_slice_u8((uint8_t*)(base + x),
                                    2 * ((h - 1) * stride + w)),
          wuffs_base__make_slice_u8(stage->allow, w * h),
          wuffs_base__make_slice_u8((uint8_t*)t->sao_offset[c], 4),
          w, h, plane->depth, t->sao_kind[c], t->sao_pos[c], stride);
      if (status.repr) {
        return false;
      }
    }
  }
  return true;
}

static bool
he_filters_valid(const hevc_frame* d, const hevc_params* p) {
  if (!d || !p || !d->ctu || !d->block || d->ctb_log2 < 4 || d->ctb_log2 > 6 ||
      !d->width || !d->height || ((d->width | d->height) & 7) ||
      d->width > 65535 || d->height > 65535 || d->chroma_format > 3 ||
      d->ctu_stride != 1u + ((d->width - 1u) >> d->ctb_log2) ||
      d->ctu_rows != 1u + ((d->height - 1u) >> d->ctb_log2) ||
      d->block_stride < d->width / 4 || d->block_rows < d->height / 4 ||
      p->pps_cb_qp_offset < -12 || p->pps_cb_qp_offset > 12 ||
      p->pps_cr_qp_offset < -12 || p->pps_cr_qp_offset > 12) {
    return false;
  }
  unsigned count = d->chroma_format ? 3 : 1;
  for (unsigned c = 0; c < count; c++) {
    const hevc_plane* plane = &d->plane[c];
    unsigned xs = c && (d->chroma_format == 1 || d->chroma_format == 2);
    unsigned ys = c && d->chroma_format == 1;
    if (!plane->data || plane->width != (d->width >> xs) ||
        plane->height != (d->height >> ys) || plane->stride < plane->width ||
        plane->stride > 0x80000 || plane->depth < 8 || plane->depth > 12) {
      return false;
    }
  }
  return true;
}

bool
he_filters_apply(hevc_frame* d, const hevc_params* p) {
  if (!he_filters_valid(d, p)) {
    return false;
  }
  unsigned count = d->chroma_format ? 3 : 1;
  unsigned db = 0, enabled[3] = {0, 0, 0};
  for (unsigned i = 0; i < d->ctu_stride * d->ctu_rows; i++) {
    const hevc_ctu* t = d->ctu + i;
    db |= !t->db_disabled;
    for (unsigned c = 0; c < count; c++) {
      enabled[c] |= t->sao_kind[c];
    }
  }
  if (db) {
    wuffs_hevc__deblock filter;
    if (wuffs_hevc__deblock__initialize(&filter, sizeof filter,
                                        WUFFS_VERSION, 0).repr ||
        !he_db_direction(&filter, d, p, false, 0, d->height) ||
        !he_db_direction(&filter, d, p, true, 0, d->height)) {
      return false;
    }
  }
  if (enabled[0] || enabled[1] || enabled[2]) {
    he_sao_stage stage = {0};
    if (wuffs_hevc__sao_filter__initialize(&stage.filter, sizeof stage.filter,
                                            WUFFS_VERSION, 0).repr) {
      return false;
    }
    uint16_t* rows = (uint16_t*)malloc(2 * d->width * sizeof(uint16_t));
    if (!rows) {
      return false;
    }
    bool ok = true;
    for (unsigned c = 0; c < count && ok; c++) {
      if (enabled[c]) {
        ok = he_sao_plane(&stage, d, p, c, rows, 0, d->ctu_rows, NULL);
      }
    }
    free(rows);
    if (!ok) {
      return false;
    }
  }
  return true;
}

// In raster order, reconstruction of CTU row r+1 consumes the last
// unfiltered prediction neighbors from row r. The horizontal pass of r
// writes at most three lines of r-1. After that pass row r-1 and both
// its SAO halos are final. No pending deblocking pass can reach them.
struct he_filter_stream {
  hevc_frame* dst;
  const hevc_params* params;
  unsigned pushed;
  bool failed, finished;
  wuffs_hevc__deblock db;
  he_sao_stage sao;
  uint16_t* rows;
};

he_filter_stream*
he_filters_begin(hevc_frame* d, const hevc_params* p) {
  if (!he_filters_valid(d, p)) {
    return NULL;
  }
  // Two rows per plane, including 4:4:4. he_filters_valid caps the width.
  he_filter_stream* s = (he_filter_stream*)calloc(
      1, sizeof(*s) + d->width * (d->chroma_format ? 6u : 2u) * sizeof(uint16_t));
  if (!s) {
    return NULL;
  }
  s->dst = d;
  s->params = p;
  s->rows = (uint16_t*)(s + 1);
  if (wuffs_hevc__deblock__initialize(&s->db, sizeof s->db, WUFFS_VERSION, 0).repr ||
      wuffs_hevc__sao_filter__initialize(&s->sao.filter, sizeof s->sao.filter,
                                         WUFFS_VERSION, 0).repr) {
    free(s);
    return NULL;
  }
  return s;
}

static bool
he_filter_publish(he_filter_stream* s, unsigned row) {
  hevc_frame* d = s->dst;
  if (row < d->ctu_rows) {
    const unsigned start = row << d->ctb_log2;
    unsigned end = (row + 1) << d->ctb_log2;
    if (end > d->height) {
      end = d->height;
    }
    if (!he_db_direction(&s->db, d, s->params, false, start, end) ||
        !he_db_direction(&s->db, d, s->params, true, start, end)) {
      s->failed = true;
      return false;
    }
  }
  if (row) {
    for (unsigned c = 0; c < (d->chroma_format ? 3u : 1u); c++) {
      if (!he_sao_plane(&s->sao, d, s->params, c,
                        s->rows + c * 2 * d->width, row - 1, row, NULL)) {
        s->failed = true;
        return false;
      }
    }
  }
  return true;
}

bool
he_filters_push(he_filter_stream* s, unsigned ctu_y, unsigned* ready) {
  if (!s || s->failed || s->finished || !ready || s->pushed != ctu_y ||
      ctu_y >= s->dst->ctu_rows) {
    return false;
  }
  if (ctu_y && !he_filter_publish(s, ctu_y - 1)) {
    return false;
  }
  s->pushed++;
  *ready = ctu_y ? (ctu_y - 1) << s->dst->ctb_log2 : 0;
  return true;
}

bool
he_filters_finish(he_filter_stream* s) {
  if (!s || s->failed || s->finished || s->pushed != s->dst->ctu_rows) {
    return false;
  }
  s->finished = true;
  return he_filter_publish(s, s->pushed - 1) &&
         he_filter_publish(s, s->pushed);
}

void
he_filters_destroy(he_filter_stream* s) {
  free(s);
}

// For a fully decoded frame the workers operate on disjoint CTU-row bands.
// The first two barriers order all vertical edges before all horizontal
// edges, then all deblocking before SAO. Both input halos are frozen before
// any band starts SAO. No published row is read from a sibling's output.
typedef struct {
  hevc_frame* dst;
  const hevc_params* p;
  uint16_t* rows;
  size_t pitch;
  unsigned jobs;
  unsigned planes;
  unsigned enabled[3];
  unsigned phase;
} he_filter_bands;

static bool
he_filter_band(void* context, unsigned i, unsigned jobs) {
  he_filter_bands* bands = (he_filter_bands*)context;
  hevc_frame* d = bands->dst;
  if (jobs != bands->jobs || i >= jobs) {
    return false;
  }
  unsigned first = (i * d->ctu_rows) / jobs;
  unsigned end = ((i + 1) * d->ctu_rows) / jobs;
  if (bands->phase < 2) {
    wuffs_hevc__deblock db;
    return !wuffs_hevc__deblock__initialize(&db, sizeof db, WUFFS_VERSION, 0).repr &&
           he_db_direction(&db, d, bands->p, bands->phase != 0,
                           first << d->ctb_log2,
                           end == d->ctu_rows ? d->height : end << d->ctb_log2);
  }

  he_sao_stage stage = {0};
  if (wuffs_hevc__sao_filter__initialize(&stage.filter, sizeof stage.filter,
                                         WUFFS_VERSION, 0).repr) {
    return false;
  }
  for (unsigned c = 0; c < bands->planes; c++) {
    if (!bands->enabled[c]) {
      continue;
    }
    uint16_t* rows = bands->rows + bands->pitch * (i * bands->planes + c);
    if (!he_sao_plane(&stage, d, bands->p, c, rows, first, end,
                      rows + 2 * d->plane[c].width)) {
      return false;
    }
  }
  return true;
}

bool
he_filters_parallel(hevc_frame* d, const hevc_params* p,
                    void* pool, unsigned threads) {
  if (!he_filters_valid(d, p)) {
    return false;
  }
  if (threads < 2 || d->ctu_rows < 2 || d->width * d->height < 262144) {
    return he_filters_apply(d, p);
  }
  he_filter_bands bands = {0};
  bands.dst = d;
  bands.p = p;
  bands.jobs = threads < 64 ? threads : 64;
  if (bands.jobs > d->ctu_rows) {
    bands.jobs = d->ctu_rows;
  }
  bands.planes = d->chroma_format ? 3 : 1;
  bool deblock = false;
  for (unsigned i = 0; i < d->ctu_stride * d->ctu_rows; i++) {
    const hevc_ctu* t = d->ctu + i;
    deblock |= !t->db_disabled;
    for (unsigned c = 0; c < bands.planes; c++) {
      bands.enabled[c] |= t->sao_kind[c];
    }
  }
  if (deblock) {
    for (bands.phase = 0; bands.phase < 2; bands.phase++) {
      if (!he_workers_run(pool, bands.jobs, he_filter_band, &bands)) {
        return false;
      }
    }
  }
  if (!(bands.enabled[0] || bands.enabled[1] || bands.enabled[2])) {
    return true;
  }
  // Two rolling rows and the lower halo per plane and band. On allocation
  // failure only SAO needs to run sequentially. Never deblock twice.
  bands.pitch = 3u * d->width;
  bands.rows = (uint16_t*)malloc(sizeof(uint16_t) * bands.pitch *
                                  bands.planes * bands.jobs);
  if (!bands.rows) {
    bands.jobs = 1;
    bands.rows = (uint16_t*)malloc(sizeof(uint16_t) * bands.pitch * bands.planes);
    if (!bands.rows) {
      return false;
    }
  }
  for (unsigned i = 1; i < bands.jobs; i++) {
    unsigned first = (i * d->ctu_rows) / bands.jobs;
    for (unsigned c = 0; c < bands.planes; c++) {
      if (!bands.enabled[c]) {
        continue;
      }
      hevc_plane* v = &d->plane[c];
      unsigned sy = c && d->chroma_format == 1;
      unsigned y = first << (d->ctb_log2 - sy);
      uint16_t* input = v->data + (size_t)y * v->stride;
      uint16_t* band = bands.rows + bands.pitch * (i * bands.planes + c);
      uint16_t* above = band - bands.planes * bands.pitch;
      memcpy(band + (first & 1) * v->width, input - v->stride, v->width * 2);
      memcpy(above + 2 * v->width, input, v->width * 2);
    }
  }
  bands.phase = 2;
  bool ok = bands.jobs == 1 ? he_filter_band(&bands, 0, 1)
                           : he_workers_run(pool, bands.jobs, he_filter_band, &bands);
  free(bands.rows);
  return ok;
}
