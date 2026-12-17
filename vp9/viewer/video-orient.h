#ifndef MOONSHOT_VIDEO_ORIENT_H
#define MOONSHOT_VIDEO_ORIENT_H

#include <stdlib.h>
#include <string.h>
#include "vp9play.h"

// The track header's matrix (ISO/IEC 14496-12 8.3.2) as one of the eight
// axis-aligned transforms. FFmpeg's command line applies the same eight with
// transpose, hflip and vflip. Any other matrix, a rotation by some other
// angle, a scale or a shear, is not applied.
static inline int video_axis_sign(int32_t v) {
  return (v > 0) - (v < 0);
}

static inline void video_orientation(int8_t o[4], const int32_t m[9]) {
  int a = video_axis_sign(m[0]), b = video_axis_sign(m[1]);
  int c = video_axis_sign(m[3]), d = video_axis_sign(m[4]);
  bool straight = a && d && !b && !c, turned = b && c && !a && !d;
  if (!straight && !turned) a = d = 1, b = c = 0;
  o[0] = (int8_t)a;
  o[1] = (int8_t)b;
  o[2] = (int8_t)c;
  o[3] = (int8_t)d;
}

// A zero-initialized WebM track and a positive identity matrix both leave
// the picture untouched. A quarter turn would change 4:2:2 to 4:4:0, for
// which the output API has no native layout. Match the AVC display policy.
static inline bool video_needs_orientation(const int8_t o[4], unsigned layout) {
  return o[1] ? layout != 1 : (o[0] < 0 || o[3] < 0);
}

static inline void video_swap_display_axes(struct vp9_play_frame* f) {
  uint32_t w = f->width, rw = f->render_width;
  f->width = f->stride = f->height;
  f->height = f->storage_height = w;
  f->render_width = f->render_height;
  f->render_height = rw;
}

// Copy a w x h plane of cell-byte samples, transformed by the orientation
// o (see video_orientation) into the packed plane dst, whose width is
// the transformed one. Tiles keep the transposing reads and writes cached.
// For VP9 4:4:0 only, repeat each source chroma row before orienting it.
static inline void video_orient_plane(uint8_t* dst, const uint8_t* src, size_t stride,
                                      unsigned w, unsigned h, unsigned cell, const int8_t o[4],
                                      bool repeat_rows) {
  const int a = o[0], b = o[1], c = o[2], d = o[3];
  const int64_t out_w = (int64_t)abs(a) * w + (int64_t)abs(c) * h;
  const int64_t ox = (a < 0 ? (int64_t)w - 1 : 0) + (c < 0 ? (int64_t)h - 1 : 0);
  const int64_t oy = (b < 0 ? (int64_t)w - 1 : 0) + (d < 0 ? (int64_t)h - 1 : 0);
  const int64_t step_p = a + b * out_w, step_q = c + d * out_w;
  enum { TILE = 32 };
  for (unsigned q0 = 0; q0 < h; q0 += TILE) {
    unsigned q1 = h - q0 < TILE ? h : q0 + TILE;
    for (unsigned p0 = 0; p0 < w; p0 += TILE) {
      unsigned p1 = w - p0 < TILE ? w : p0 + TILE;
      for (unsigned q = q0; q < q1; ++q) {
        const uint8_t* s = src + (size_t)(repeat_rows ? q / 2 : q) * stride;
        int64_t at = oy * out_w + ox + (int64_t)p0 * step_p + (int64_t)q * step_q;
        if (cell == 1) {
          for (unsigned x = p0; x < p1; ++x, at += step_p) dst[at] = s[x];
        } else {
          for (unsigned x = p0; x < p1; ++x, at += step_p) memcpy(dst + 2 * at, s + 2 * x, 2);
        }
      }
    }
  }
}

#endif
