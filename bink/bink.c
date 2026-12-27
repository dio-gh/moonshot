// Host storage for BIKi. The container owns keyframe flags and time.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__BINK
#ifndef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-bink.c"
#include "bink.h"
#include <stdlib.h>
#include <string.h>

struct plane {
  uint32_t width, height, pitch, rows;
  size_t offset, packed, bytes;
};

struct bink {
  wuffs_bink__video* decoder;
  uint8_t flags[4];
  struct plane planes[3];
  uint8_t* prior;
  uint8_t* current;
  uint8_t* packed;
  size_t padded_size, packed_size;
  bool have_prior;
};

static void bink_close(void* state) {
  struct bink* b = state;
  if (!b) return;
  free(b->decoder);
  free(b->prior);
  free(b->current);
  free(b->packed);
  free(b);
}

static const char* bink_open(void** state, const struct classic_config* config) {
  *state = NULL;
  if (!config || !vp9_play_valid_dimensions(config->width, config->height) ||
      config->fourcc != 0x42494B69 || !config->extra || config->extra_len != 4) {
    return "Invalid BIKi configuration";
  }
  struct bink* b = calloc(1, sizeof(*b));
  if (!b) return "Out of memory allocating Bink state";
  memcpy(b->flags, config->extra, 4);
  for (unsigned i = 0; i < 3; ++i) {
    struct plane* p = &b->planes[i];
    p->width = i ? (config->width + 1) / 2 : config->width;
    p->height = i ? (config->height + 1) / 2 : config->height;
    p->pitch = (p->width + 7) & ~7u;
    p->rows = (p->height + 7) & ~7u;
    p->bytes = (size_t)p->pitch * p->rows;
    p->offset = b->padded_size;
    b->padded_size += p->bytes;
    p->packed = b->packed_size;
    b->packed_size += (size_t)p->width * p->height;
  }
  *state = b;
  return NULL;
}

static bool allocate_frames(struct bink* b) {
  if (!b->decoder) b->decoder = wuffs_bink__video__alloc();
  if (!b->prior) b->prior = calloc(1, b->padded_size);
  if (!b->current) b->current = calloc(1, b->padded_size);
  if (!b->packed) b->packed = malloc(b->packed_size);
  return b->decoder && b->prior && b->current && b->packed;
}

size_t classic_bink_checkpoint_size(void* state) {
  return state ? ((struct bink*)state)->padded_size : 0;
}

bool classic_bink_save(void* state, uint8_t* dst, size_t size) {
  struct bink* b = state;
  if (!b || !dst || size != b->padded_size || !b->have_prior) return false;
  memcpy(dst, b->prior, size);
  return true;
}

bool classic_bink_restore(void* state, const uint8_t* src, size_t size) {
  struct bink* b = state;
  if (!b || !src || size != b->padded_size || !allocate_frames(b)) return false;
  memcpy(b->prior, src, size);
  b->have_prior = true;
  return true;
}

static const char* bink_inspect(void* state, const uint8_t* data, size_t length,
                                struct classic_packet* packet) {
  (void)state;
  *packet = (struct classic_packet){0};
  if (!data || length < 4 || length > VP9_PLAY_PACKET_LIMIT) return "Invalid Bink packet";
  packet->count = 1;
  packet->unit[0].length = length;
  return NULL;
}

static const char* bink_decode(void* state, const uint8_t* data, size_t length,
                               struct vp9_play_frame* frame) {
  struct bink* b = state;
  *frame = (struct vp9_play_frame){0};
  if (!data || length < 4 || length > VP9_PLAY_PACKET_LIMIT) return "Invalid Bink packet";
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)data, length);
  uint32_t start = wuffs_bink__luma_offset(src, wuffs_base__make_slice_u8(b->flags, 4));
  if (start < 4 || start >= length) return "Invalid Bink plane header";
  uint32_t y_size = wuffs_bink__luma_size(wuffs_base__slice_u8__subslice_i(src, start - 4));
  if (!y_size || y_size > length - start) return "Invalid Bink luma size";
  if (!allocate_frames(b)) return "Out of memory allocating Bink picture";
  src = wuffs_base__slice_u8__subslice_i(src, start);
  // BIKi transmits red difference before blue difference. The display
  // surface and the retained reference both use Y, Cb, Cr order.
  for (unsigned i = 0; i < 3; ++i) {
    const struct plane* p = &b->planes[i ? 3 - i : 0];
    uint8_t* current = b->current + p->offset;
    wuffs_base__slice_u8 input = i ? src : wuffs_base__make_slice_u8(src.ptr, y_size);
    wuffs_base__status s = wuffs_bink__video__plane(
        b->decoder, input, wuffs_base__make_slice_u8(b->prior + p->offset, p->bytes),
        wuffs_base__make_slice_u8(current, p->bytes), p->pitch, p->rows);
    if (s.repr) return s.repr;
    uint64_t consumed = wuffs_bink__video__consumed(b->decoder);
    if (!consumed || consumed > src.len) return "Truncated Bink plane";
    if (i == 0 && consumed != y_size) return "Inconsistent Bink luma length";
    src = wuffs_base__slice_u8__subslice_i(src, consumed);
    uint8_t* out = b->packed + p->packed;
    if (p->width == p->pitch) {
      memcpy(out, current, (size_t)p->width * p->height);
    } else {
      for (uint32_t row = 0; row < p->height; ++row) {
        memcpy(out + row * p->width, current + row * p->pitch, p->width);
      }
    }
  }
  if (src.len) return "Unexpected data after Bink planes";
  uint8_t* swap = b->prior;
  b->prior = b->current;
  b->current = swap;
  b->have_prior = true;
  const struct plane* y = &b->planes[0];
  *frame = (struct vp9_play_frame){
    .i420 = b->packed, .width = y->width, .height = y->height,
    .stride = y->width, .storage_height = y->height,
    .render_width = y->width, .render_height = y->height,
    .depth = 8, .bytes = b->packed_size, .color_space = 1, .matrix = 6,
  };
  return NULL;
}

const struct classic_codec classic_bink = {
  bink_open, bink_inspect, bink_decode, bink_close,
};
