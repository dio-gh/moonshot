// Storage and packet adapter for the Wuffs VC-1 and WMV decoders.
#include "../classic/codec.h"
#include <stdlib.h>
#include <string.h>

#define WUFFS_IMPLEMENTATION
#if !defined(WUFFS_VIEWER_VC1) && !defined(WUFFS_VIEWER_CLASSIC)
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-vc1.c"

struct vc1 {
  wuffs_vc1__decoder* decoder;
  uint32_t width, height, pitch, rows;
  size_t padded, bytes;
  unsigned past, future;
  unsigned anchors;
  uint8_t* buffers;
  bool advanced;
  uint8_t* packet;
  size_t capacity, packet_len;
};

static const char* vc1_open(void** state, const struct classic_config* cfg) {
  if (!cfg || (!cfg->extra && cfg->extra_len) ||
      !vp9_play_valid_dimensions(cfg->width, cfg->height))
    return "Invalid VC-1 sequence configuration";
  struct vc1* s = calloc(1, sizeof *s);
  if (!s || !(s->decoder = wuffs_vc1__decoder__alloc())) {
    free(s);
    return "VC-1 decoder allocation failed";
  }
  wuffs_base__slice_u8 extra =
      wuffs_base__make_slice_u8((uint8_t*)cfg->extra, cfg->extra_len);
  uint32_t profile;
  if (cfg->fourcc == 0x574D5631u || cfg->fourcc == 0x574D5632u) {
    profile = wuffs_vc1__decoder__configure_wmv(s->decoder, extra,
        cfg->width, cfg->height, cfg->fourcc == 0x574D5632u);
  } else {
    profile = wuffs_vc1__decoder__configure(s->decoder, extra, cfg->width, cfg->height);
  }
  if (!profile) {
    free(s->decoder);
    free(s);
    return "Unsupported VC-1 sequence configuration";
  }
  s->width = cfg->width;
  s->advanced = profile == 2;
  s->height = cfg->height;
  s->pitch = (cfg->width + 15) & ~15u;
  s->rows = (cfg->height + 15) & ~15u;
  s->padded = (size_t)s->pitch * s->rows * 3 / 2;
  s->bytes = (size_t)s->width * s->height +
      2 * (size_t)((s->width + 1) / 2) * ((s->height + 1) / 2);
  s->future = 1;
  *state = s;
  return NULL;
}

static void vc1_close(void* state) {
  struct vc1* s = state;
  if (!s) return;
  free(s->decoder);
  free(s->buffers);
  free(s->packet);
  free(s);
}

static const char* vc1_inspect(void* state, const uint8_t* data, size_t length,
                               struct classic_packet* packet) {
  struct vc1* s = state;
  *packet = (struct classic_packet){0};
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)data, length);
  if (s->advanced) {
    if (!length || length > VP9_PLAY_PACKET_LIMIT) return "Invalid VC-1 packet length";
    if (s->capacity < length) {
      uint8_t* next = realloc(s->packet, length);
      if (!next) return "VC-1 packet allocation failed";
      s->packet = next;
      s->capacity = length;
    }
    s->packet_len = wuffs_vc1__decoder__unescape(s->decoder, src,
        wuffs_base__make_slice_u8(s->packet, s->capacity));
    if (!s->packet_len) return "Invalid or unsupported VC-1 access unit";
    src = wuffs_base__make_slice_u8(s->packet, s->packet_len);
  }
  uint32_t flags = wuffs_vc1__decoder__inspect(s->decoder, src);
  if (!flags) return "Invalid VC-1 or WMV picture header";
  packet->count = 1;
  packet->unit[0].length = length;
  packet->unit[0].key = (flags & 1) != 0;
  packet->unit[0].b_picture = (flags & 2) != 0;
  packet->unit[0].repeat = (flags & 4) != 0;
  packet->unit[0].reorder = (flags & 8) != 0;
  return NULL;
}

static wuffs_base__slice_u8 vc1_slot(struct vc1* s, unsigned slot) {
  return wuffs_base__make_slice_u8(s->buffers + slot * s->padded, s->padded);
}

static const char* vc1_decode(void* state, const uint8_t* data, size_t length,
                              struct vp9_play_frame* frame) {
  struct vc1* s = state;
  *frame = (struct vp9_play_frame){0};
  if (length > VP9_PLAY_PACKET_LIMIT) return "VC-1 packet too large";
  struct classic_packet p;
  const char* err = vc1_inspect(s, data, length, &p);
  if (err) return err;
  struct classic_unit unit = p.unit[0];
  if (!unit.key && !s->anchors) return "Missing VC-1 reference frame";
  if (!s->buffers) {
    // Two anchors, one active picture, high bytes for overlap, then crop.
    s->buffers = calloc(1, 4 * s->padded + (s->bytes == s->padded ? 0 : s->bytes));
    if (!s->buffers) return "VC-1 picture allocation failed";
  }
  unsigned slot = 3 - s->past - s->future;
  wuffs_base__slice_u8 dst = vc1_slot(s, slot);
  wuffs_base__slice_u8 future = vc1_slot(s, s->future);
  if (unit.repeat) {
    memcpy(dst.ptr, future.ptr, s->padded);
  } else {
    wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)data, length);
    if (s->advanced) src = wuffs_base__make_slice_u8(s->packet, s->packet_len);
    wuffs_base__slice_u8 past = unit.b_picture ? vc1_slot(s, s->past) : future;
    if (!wuffs_vc1__decoder__decode(s->decoder, src, dst, vc1_slot(s, 3), past, future))
      return "Invalid or unsupported VC-1 or WMV picture";
  }
  if (!unit.b_picture) {
    s->past = s->future;
    s->future = slot;
    if (s->anchors < 2) s->anchors++;
  }

  frame->i420 = dst.ptr;
  if (s->bytes != s->padded) {
    uint8_t* out = s->buffers + 4 * s->padded;
    const uint8_t* plane = dst.ptr;
    frame->i420 = out;
    for (unsigned i = 0; i < 3; ++i) {
      size_t w = i ? (s->width + 1) / 2 : s->width;
      size_t h = i ? (s->height + 1) / 2 : s->height;
      size_t stride = i ? s->pitch / 2 : s->pitch;
      for (size_t y = 0; y < h; ++y) {
        memcpy(out, plane + stride * y, w);
        out += w;
      }
      plane += stride * (i ? s->rows / 2 : s->rows);
    }
  }
  frame->width = frame->stride = frame->render_width = s->width;
  frame->height = frame->storage_height = frame->render_height = s->height;
  frame->depth = 8;
  frame->bytes = s->bytes;
  frame->color_space = 1;
  return NULL;
}

const struct classic_codec classic_vc1 = {
  vc1_open, vc1_inspect, vc1_decode, vc1_close,
};
