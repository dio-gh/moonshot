// Packet and picture storage for the Wuffs VP8 decoder.
#include "../classic/codec.h"
#include <stdlib.h>
#include <string.h>

#define WUFFS_IMPLEMENTATION
#ifndef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-mv8.c"

#if defined(_WIN32) && !defined(WUFFS_VP8_SERIAL) && (!defined(_WIN32_WINNT) || _WIN32_WINNT >= 0x0600)
#define VP8_ROW_THREADS
#include "rows.h"
#endif

struct vp8 {
#ifdef VP8_ROW_THREADS
  struct vp8_rows* rows;
  unsigned threads;
#endif
  wuffs_mv8__decoder* decoder;
  // Slot references can alias. At most three slots are live between packets.
  unsigned last, gold, alt;
  wuffs_base__slice_u8 slots[4];
  wuffs_base__slice_u8 cropped;
};

static const char* vp8_open(void** state, const struct classic_config* config) {
  (void)config;
  struct vp8* s = calloc(1, sizeof *s);
  if (!s || !(s->decoder = wuffs_mv8__decoder__alloc())) {
    free(s);
    return "VP8 decoder allocation failed";
  }
#ifdef VP8_ROW_THREADS
  s->threads = config ? config->threads : 1;
#endif
  *state = s;
  return NULL;
}

static void vp8_close(void* state) {
  struct vp8* s = state;
  if (!s) return;
#ifdef VP8_ROW_THREADS
  vp8_free_rows(s->rows);
#endif
  for (unsigned i = 0; i < 4; ++i) free(s->slots[i].ptr);
  free(s->cropped.ptr);
  free(s->decoder);
  free(s);
}

static const char* vp8_inspect(void* state, const uint8_t* data, size_t length,
                               struct classic_packet* packet) {
  struct vp8* s = state;
  wuffs_mv8__decoder* d = s->decoder;
  *packet = (struct classic_packet){0};
  // Wuffs roslice parameters share the generated slice_u8 C type.
  wuffs_base__status st = wuffs_mv8__decoder__inspect(
      d, wuffs_base__make_slice_u8((uint8_t*)data, length));
  if (st.repr) return st.repr;
  packet->count = 1;
  packet->unit[0].length = length;
  packet->unit[0].key = wuffs_mv8__decoder__is_key(d) != 0;
  packet->unit[0].hidden = !wuffs_mv8__decoder__visible(d);
  return NULL;
}

// No contents need to survive resizing an unused slot.
static bool vp8_reserve(wuffs_base__slice_u8* slot, size_t size) {
  if (slot->len >= size) return true;
  free(slot->ptr);
  slot->ptr = malloc(size);
  slot->len = slot->ptr ? size : 0;
  return slot->ptr != NULL;
}

static const char* vp8_decode(void* state, const uint8_t* data, size_t length,
                             struct vp9_play_frame* frame) {
  struct vp8* s = state;
  wuffs_mv8__decoder* d = s->decoder;
  *frame = (struct vp9_play_frame){0};
  if (length > VP9_PLAY_PACKET_LIMIT) return "VP8 packet too large";
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)data, length);
  wuffs_base__status st = wuffs_mv8__decoder__inspect(d, src);
  if (st.repr) return st.repr;
  uint32_t w = wuffs_mv8__decoder__coded_width(d);
  uint32_t h = wuffs_mv8__decoder__coded_height(d);
  if (!vp8_play_valid_dimensions(w, h)) return "VP8 missing or invalid dimensions";

  unsigned slot = 0;
  while (slot == s->last || slot == s->gold || slot == s->alt) ++slot;
  size_t padded = (size_t)wuffs_mv8__decoder__picture_bytes(d);
  if (!vp8_reserve(&s->slots[slot], padded + length))
    return "VP8 picture allocation failed";
#ifdef VP8_ROW_THREADS
  st = vp8_reconstruct(&s->rows, s->threads, d, src, s->slots[slot], s->slots[s->last],
                       s->slots[s->gold], s->slots[s->alt]);
#else
  st = wuffs_mv8__decoder__decode(d, src, s->slots[slot], s->slots[s->last],
                                 s->slots[s->gold], s->slots[s->alt]);
#endif
  if (st.repr) return st.repr;

  const unsigned slots[4] = {slot, s->last, s->gold, s->alt};
  unsigned plan = wuffs_mv8__decoder__references(d);
  s->last = slots[plan & 3];
  s->gold = slots[(plan >> 2) & 3];
  s->alt = slots[(plan >> 4) & 3];

  // Prediction uses complete macroblocks. Only crop the borrowed output.
  uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
  size_t bytes = (size_t)w * h + 2 * (size_t)cw * ch;
  const uint8_t* pixels = s->slots[slot].ptr;
  if (bytes != padded) {
    if (!vp8_reserve(&s->cropped, bytes)) return "VP8 output allocation failed";
    uint8_t* dst = s->cropped.ptr;
    const uint8_t* plane = pixels;
    uint32_t pitch = (w + 15) & ~15u, rows = (h + 15) & ~15u;
    for (unsigned p = 0; p < 3; ++p) {
      size_t width = p ? cw : w;
      size_t stride = p ? pitch / 2 : pitch;
      for (uint32_t y = 0; y < (p ? ch : h); ++y) {
        memcpy(dst, plane + y * stride, width);
        dst += width;
      }
      plane += (p ? rows / 2 : rows) * stride;
    }
    pixels = s->cropped.ptr;
  }
  frame->i420 = pixels;
  frame->width = frame->stride = w;
  frame->height = frame->storage_height = h;
  frame->render_width = wuffs_mv8__decoder__render_width(d);
  frame->render_height = wuffs_mv8__decoder__render_height(d);
  frame->color_space = 1;  // BT.601
  frame->depth = 8;
  frame->bytes = bytes;
  return NULL;
}

const struct classic_codec classic_vp8 = {
  vp8_open, vp8_inspect, vp8_decode, vp8_close,
};
