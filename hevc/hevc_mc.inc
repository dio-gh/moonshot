// H.265 (V11), 8.5.3.3. Reference windows use coded dimensions.
#include "hevc_mc.h"
#include <string.h>

static bool
hevc_mc_valid(const hevc_plane* p) {
  return p->data && p->width && p->height && p->width <= 65536 &&
         p->height <= 65536 && p->stride >= p->width &&
         p->stride <= 131072 && p->depth >= 8 && p->depth <= 16 &&
         ((size_t)p->height <= (SIZE_MAX / sizeof(uint16_t)) / p->stride);
}

// Equations 8-222, 8-223, 8-239 and 8-240. Only copy a crossing footprint.
static const uint16_t*
hevc_mc_window(const hevc_plane* p, int x, int y, unsigned w, unsigned h,
               uint16_t* scratch, unsigned* stride) {
  if (x >= 0 && y >= 0 && (unsigned)x + w <= p->width &&
      (unsigned)y + h <= p->height) {
    *stride = p->stride;
    return p->data + (size_t)y * p->stride + x;
  }
  *stride = w;
  for (unsigned r = 0; r < h; r++) {
    int py = y + (int)r;
    unsigned iy = py < 0 ? 0 : (unsigned)py >= p->height ? p->height - 1 : (unsigned)py;
    const uint16_t* line = p->data + (size_t)iy * p->stride;
    uint16_t* out = scratch + r * w;
    for (unsigned c = 0; c < w; c++) {
      int px = x + (int)c;
      out[c] = line[px < 0 ? 0 : (unsigned)px >= p->width ? p->width - 1 : (unsigned)px];
    }
  }
  return scratch;
}

const char*
hevc_mc_predict(hevc_frame* dst, const hevc_params* ps, const hevc_refs* refs,
                unsigned x, unsigned y, unsigned w, unsigned h,
                const int ref_idx[2], const int mv[2][2], hevc_mc_state* state) {
  if (!state || !dst || !ps || !refs || !ref_idx || !mv || ps->chroma > 3 ||
      !w || !h || w > 64 || h > 64 || x > 65536 || y > 65536 ||
      ps->slice_type > 1 || ref_idx[0] < -1 || ref_idx[1] < -1) {
    return "HEVC: invalid prediction block";
  }
  unsigned lists[2] = {0, 0};
  unsigned n = 0;
  for (unsigned k = 0; k < 2; k++) {
    int i = ref_idx[k];
    if (i < 0) continue;
    if (i >= 15 || i >= refs->count[k] || !refs->list[k][i] ||
        refs->list[k][i] == dst || mv[k][0] < -32768 || mv[k][0] > 32767 ||
        mv[k][1] < -32768 || mv[k][1] > 32767) {
      return "HEVC: invalid motion reference";
    }
    lists[n++] = k;
  }
  if (!n) return "HEVC: missing prediction list";

  wuffs_hevc__motion_compensator* mc = &state->work;
  wuffs_base__status st;
  const bool weighted = ps->slice_type ? ps->weighted_pred != 0 : ps->weighted_bipred != 0;
  unsigned components = ps->chroma ? 3 : 1;
  for (unsigned c = 0; c < components; c++) {
    unsigned sx = (c && ps->chroma != 3) ? 2 : 1;
    unsigned sy = (c && ps->chroma == 1) ? 2 : 1;
    if ((x % sx) || (y % sy) || (w % sx) || (h % sy)) return "HEVC: chroma grid";
    const unsigned bx = x / sx, by = y / sy, bw = w / sx, bh = h / sy;
    const unsigned denom = weighted ? (c ? ps->chroma_log2_weight_denom
                                          : ps->luma_log2_weight_denom) : 0;
    const hevc_plane* d = dst->plane + c;
    if (!hevc_mc_valid(d) || bx + bw > d->width || by + bh > d->height || denom > 7)
      return "HEVC: invalid prediction destination";
    uint16_t* dest = d->data + (size_t)by * d->stride + bx;
    int32_t weight[2] = {1, 1}, offset[2] = {0, 0};
    bool copied = false;
    const bool integer_pair = n == 2 &&
        !(((unsigned)mv[0][0] | (unsigned)mv[1][0]) & (4 * sx - 1)) &&
        !(((unsigned)mv[0][1] | (unsigned)mv[1][1]) & (4 * sy - 1)) &&
        (!weighted || (!ps->offset[0][ref_idx[0]][c] && !ps->offset[1][ref_idx[1]][c] &&
          ps->weight[0][ref_idx[0]][c] == (1 << denom) &&
          ps->weight[1][ref_idx[1]][c] == (1 << denom)));
    const uint16_t* previous = NULL;
    unsigned previous_stride = 0;
    for (unsigned j = 0; j < n; j++) {
      const unsigned k = lists[j];
      const int i = ref_idx[k];
      const hevc_plane* p = refs->list[k][i]->plane + c;
      if (!hevc_mc_valid(p) || p->depth != d->depth || p->width != d->width ||
          p->height != d->height || p->data == d->data)
        return "HEVC: incompatible reference";
      if (weighted) {
        weight[j] = ps->weight[k][i][c];
        offset[j] = ps->offset[k][i][c];
      }
      // Equations 8-210..221. Taking the low bits before division
      // implements floor also for a negative, fractional vector.
      const unsigned unit = c ? 8 : 4;
      int mx = mv[k][0] * (c ? 2 / (int)sx : 1);
      int my = mv[k][1] * (c ? 2 / (int)sy : 1);
      unsigned fx = (unsigned)mx & (unit - 1);
      unsigned fy = (unsigned)my & (unit - 1);
      int ix = (int)bx + (mx - (int)fx) / (int)unit;
      int iy = (int)by + (my - (int)fy) / (int)unit;
      unsigned halo = c ? 1 : 3;
      unsigned rw = bw + (fx ? 2 * halo + 1 : 0);
      unsigned rh = bh + (fy ? 2 * halo + 1 : 0);
      // Wait through the last row touched, including any fractional
      // vertical taps. Chroma rows publish with their last luma row.
      const hevc_frame* ref = refs->list[k][i];
      if (ref->wait_row) {
        int bottom = iy + (int)bh - 1 + (fy ? (int)halo + 1 : 0);
        unsigned last = bottom < 0 ? 0 :
            (unsigned)bottom >= p->height ? p->height - 1 : (unsigned)bottom;
        if (!hevc_await_rows(ref, (last + 1) * sy - 1))
          return "HEVC: incomplete motion reference";
      }
      unsigned stride;
      const uint16_t* window = hevc_mc_window(
          p, ix - (fx ? (int)halo : 0), iy - (fy ? (int)halo : 0), rw, rh, state->edge[j], &stride);
      if (n == 1 && !fx && !fy && !offset[j] && weight[j] == (1 << denom)) {
        for (unsigned r = 0; r < bh; r++)
          memcpy(dest + r * d->stride, window + r * stride, bw * sizeof(*dest));
        copied = true;
        break;
      }
      if (integer_pair) {
        if (!j) {
          previous = window;
          previous_stride = stride;
          continue;
        }
        st = wuffs_hevc__motion_compensator__average(
            mc, wuffs_base__make_slice_u8((uint8_t*)dest, 2 * ((bh - 1) * d->stride + bw)),
            2 * d->stride,
            wuffs_base__make_slice_u8((uint8_t*)previous, 2 * ((bh - 1) * previous_stride + bw)),
            2 * previous_stride,
            wuffs_base__make_slice_u8((uint8_t*)window, 2 * ((bh - 1) * stride + bw)),
            2 * stride, bw, bh);
        if (st.repr) return st.repr;
        copied = true;
        break;
      }
      st = wuffs_hevc__motion_compensator__prepare(
          mc, wuffs_base__make_slice_u8((uint8_t*)window,
                  2 * ((rh - 1) * stride + rw)), 2 * stride,
          bw, bh, d->depth, c != 0, fx, fy, j);
      if (st.repr) return st.repr;
    }
    if (!copied) {
      st = wuffs_hevc__motion_compensator__emit(
          mc, wuffs_base__make_slice_u8((uint8_t*)dest,
                  2 * ((bh - 1) * d->stride + bw)), 2 * d->stride,
          bw, bh, d->depth, n - 1, denom, (uint32_t)weight[0], (uint32_t)weight[1],
          (uint32_t)offset[0], (uint32_t)offset[1]);
      if (st.repr) return st.repr;
    }
  }
  return NULL;
}
