// VP6F host storage. Preserve the full coded extent in both references.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__VP6
#ifndef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-vp6.c"
#include "../classic/codec.h"
#include <stdlib.h>
#include <string.h>

struct vp6 {
  wuffs_vp6__decoder* decoder;
  uint8_t adjustment;
  uint8_t* storage;
  uint8_t* previous;
  uint8_t* golden;
  uint32_t coded;
  size_t padded_size, output_size;
};

static void vp6_close(void* state) {
  struct vp6* v = state;
  if (!v) return;
  free(v->decoder);
  free(v->storage);
  free(v);
}

static const char* vp6_open(void** state, const struct classic_config* config) {
  *state = NULL;
  if (!config || config->extra_len > 1 || (config->extra_len && !config->extra)) {
    return "Invalid VP6F configuration";
  }
  struct vp6* v = calloc(1, sizeof(*v));
  if (!v) return "Out of memory allocating VP6F state";
  v->decoder = wuffs_vp6__decoder__alloc();
  if (!v->decoder) {
    vp6_close(v);
    return "Out of memory allocating VP6F decoder";
  }
  if (config->extra_len) v->adjustment = *config->extra;
  *state = v;
  return NULL;
}

static uint32_t header(struct vp6* v, const uint8_t* data, size_t length) {
  if (!data || length < 2 || length > VP9_PLAY_PACKET_LIMIT) return 0;
  return wuffs_vp6__decoder__header(
      v->decoder, wuffs_base__make_slice_u8((uint8_t*)data, length));
}

static const char* vp6_inspect(void* state, const uint8_t* data, size_t length,
                              struct classic_packet* packet) {
  *packet = (struct classic_packet){0};
  uint32_t kind = header(state, data, length);
  if (!kind) return "Invalid VP6F packet header";
  packet->count = 1;
  packet->unit[0] = (struct classic_unit){.length = length, .key = kind == 1};
  return NULL;
}

static const char* resize(struct vp6* v, uint32_t coded, uint32_t width, uint32_t height) {
  uint32_t w = coded >> 16;
  uint32_t h = coded & 65535;
  if (!vp9_play_valid_dimensions(w, h) || (w & 15) || (h & 15) ||
      width > w || height > h || !width || !height) return "Invalid VP6F dimensions";
  size_t padded = (size_t)w * h * 3 / 2;
  size_t output = (size_t)width * height + 2 * ((width + 1) / 2) * ((height + 1) / 2);
  // The decoder requires distinct output and input pictures. Two inputs
  // may refer to a single slot after a golden-picture refresh.
  free(v->storage);
  v->storage = calloc(1, 3 * padded + (padded == output ? 0 : output));
  if (!v->storage) return "Out of memory allocating VP6F pictures";
  v->coded = coded;
  v->padded_size = padded;
  v->output_size = output;
  v->previous = v->storage;
  v->golden = v->storage + padded;
  return NULL;
}

static uint8_t* crop(struct vp6* v, uint32_t width, uint32_t height) {
  if (v->padded_size == v->output_size) return v->previous;
  uint8_t* out = v->storage + 3 * v->padded_size;
  const uint8_t* src = v->previous;
  uint32_t stride = v->coded >> 16;
  uint32_t rows = v->coded & 65535;
  size_t written = 0;
  for (unsigned plane = 0; plane < 3; ++plane) {
    for (uint32_t y = 0; y < height; ++y) {
      memcpy(out + written, src + y * stride, width);
      written += width;
    }
    src += rows * stride;
    if (plane == 0) {
      stride /= 2;
      rows /= 2;
      width = (width + 1) / 2;
      height = (height + 1) / 2;
    }
  }
  return out;
}

static const char* vp6_decode(void* state, const uint8_t* data, size_t length,
                             struct vp9_play_frame* frame) {
  struct vp6* v = state;
  *frame = (struct vp9_play_frame){0};
  uint32_t kind = header(v, data, length);
  if (!kind) return "Invalid VP6F packet header";
  uint32_t coded = wuffs_vp6__decoder__dimensions(v->decoder);
  uint32_t display = wuffs_vp6__display_size(coded, wuffs_base__make_slice_u8(&v->adjustment, 1));
  uint32_t width = display >> 16;
  uint32_t height = display & 65535;
  if (!v->storage || coded != v->coded) {
    if (kind != 1) return "Missing VP6F key frame";
    const char* error = resize(v, coded, width, height);
    if (error) return error;
  }
  size_t n = v->padded_size;
  uint8_t* dst = v->storage;
  while (dst == v->previous || dst == v->golden) dst += n;
  uint32_t result = wuffs_vp6__decoder__picture(
      v->decoder, wuffs_base__make_slice_u8((uint8_t*)data, length),
      wuffs_base__make_slice_u8(dst, n), wuffs_base__make_slice_u8(v->previous, n),
      wuffs_base__make_slice_u8(v->golden, n));
  if (!result || (kind == 1 && result != 2)) return "Invalid or unsupported VP6F picture";
  v->previous = dst;
  if (result == 2) v->golden = dst;
  *frame = (struct vp9_play_frame){
    .i420 = crop(v, width, height), .width = width, .height = height,
    .stride = width, .storage_height = height,
    .render_width = width, .render_height = height,
    .bytes = v->output_size, .depth = 8, .color_space = 1, .matrix = 6,
  };
  return NULL;
}

const struct classic_codec classic_vp6 = {
  vp6_open, vp6_inspect, vp6_decode, vp6_close,
};
