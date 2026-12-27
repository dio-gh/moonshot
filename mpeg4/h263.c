// Packet and surface ownership for H.263. The common Wuffs module
// implementation is instantiated once, in mpeg4.c.
#include "../classic/codec.h"
#include "wuffs-mpeg4.c"
#include <stdlib.h>
#include <string.h>

struct h263_state {
  wuffs_mpeg4__h263_decoder* decoder;
  uint32_t width, height;
  uint8_t* reference;
  uint8_t* current;
  uint8_t* cropped;
};

static void h263_close(void* state) {
  struct h263_state* s = state;
  if (!s) return;
  free(s->cropped);
  free(s->current);
  free(s->reference);
  free(s->decoder);
  free(s);
}

static const char* h263_open(void** state, const struct classic_config* config) {
  *state = NULL;
  struct h263_state* s = calloc(1, sizeof(*s));
  if (!s || !(s->decoder = wuffs_mpeg4__h263_decoder__alloc())) {
    h263_close(s);
    return "Cannot allocate H.263 decoder";
  }
  s->width = config->width;
  s->height = config->height;
  *state = s;
  return NULL;
}

static const char* h263_header(struct h263_state* s, const uint8_t* data, size_t length) {
  if (!data || !length || length > VP9_PLAY_PACKET_LIMIT) return "Invalid H.263 packet size";
  const char* error = wuffs_mpeg4__h263_decoder__inspect(s->decoder,
      wuffs_base__make_slice_u8((uint8_t*)data, length)).repr;
  if (error) return error;
  uint32_t w = wuffs_mpeg4__h263_decoder__width(s->decoder);
  uint32_t h = wuffs_mpeg4__h263_decoder__height(s->decoder);
  if (!vp9_play_valid_dimensions(w, h) || (s->width && s->width != w) ||
      (s->height && s->height != h)) {
    return "Inconsistent H.263 dimensions";
  }
  s->width = w;
  s->height = h;
  return NULL;
}

static const char* h263_inspect(void* state, const uint8_t* data, size_t length,
                               struct classic_packet* packet) {
  struct h263_state* s = state;
  *packet = (struct classic_packet){0};
  const char* error = h263_header(s, data, length);
  if (error) return error;
  packet->count = 1;
  packet->unit[0].length = length;
  packet->unit[0].key = wuffs_mpeg4__h263_decoder__key(s->decoder) != 0;
  return NULL;
}

static const char* h263_decode(void* state, const uint8_t* data, size_t length,
                              struct vp9_play_frame* frame) {
  struct h263_state* s = state;
  const char* error = h263_header(s, data, length);
  if (error) return error;
  const uint32_t stride = (s->width + 15) & ~15u;
  const uint32_t rows = (s->height + 15) & ~15u;
  const size_t bytes = ((size_t)stride * rows * 3) / 2;
  const size_t visible = ((size_t)s->width * s->height * 3) / 2;
  if (!s->reference) {
    if (!wuffs_mpeg4__h263_decoder__key(s->decoder)) return "Missing H.263 reference picture";
    s->reference = malloc(bytes);
    s->current = malloc(bytes);
    if (visible != bytes) s->cropped = malloc(visible);
    if (!s->reference || !s->current || (visible != bytes && !s->cropped)) {
      return "Cannot allocate H.263 pictures";
    }
  }
  error = wuffs_mpeg4__h263_decoder__decode(s->decoder,
      wuffs_base__make_slice_u8((uint8_t*)data, length),
      wuffs_base__make_slice_u8(s->current, bytes),
      wuffs_base__make_slice_u8(s->reference, bytes)).repr;
  if (error) return error;
  uint8_t* swap = s->reference;
  s->reference = s->current;
  s->current = swap;
  // H.263 section 4.1 crops custom sizes for display only. Preserve the
  // entire macroblock grid for motion compensation in the next picture.
  if (s->cropped) {
    const uint8_t* src = s->reference;
    uint8_t* dst = s->cropped;
    for (unsigned plane = 0; plane < 3; plane++) {
      const unsigned shift = plane != 0;
      const uint32_t width = s->width >> shift;
      const uint32_t pitch = stride >> shift;
      for (uint32_t y = 0; y < (s->height >> shift); y++) {
        memcpy(dst, src + y * pitch, width);
        dst += width;
      }
      src += pitch * (rows >> shift);
    }
  }
  uint32_t render = wuffs_mpeg4__h263_decoder__render_width(s->decoder);
  if (!render || render > 4 * VP9_PLAY_DIMENSION_LIMIT) render = s->width;
  *frame = (struct vp9_play_frame){
      .i420 = s->cropped ? s->cropped : s->reference, .width = s->width, .height = s->height,
      .stride = s->width, .storage_height = s->height,
      .render_width = render, .render_height = s->height,
      .color_space = 1, .depth = 8, .bytes = visible,
  };
  return NULL;
}

const struct classic_codec classic_h263 = {h263_open, h263_inspect, h263_decode, h263_close};
