// One presentation per sample. std/jpeg and its motion.wuffs extension do
// the marker parsing, reconstruction, cropping and component placement.
#include "../hevc/hevc_arch.h"
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__JPEG
// The viewer shares BASE__CORE. Only std/jpeg needs the pixel swizzler.
#define WUFFS_CONFIG__MODULE__BASE__PIXCONV
#ifndef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-jpeg.c"
#include "../classic/codec.h"

#include <stdlib.h>

struct mjpeg_field {
  wuffs_jpeg__decoder decoder;
  wuffs_base__io_buffer input;
  uint32_t width, height, polarity;
};

struct mjpeg {
  struct classic_config config;
  struct mjpeg_field first;
  struct mjpeg_field* second;
  wuffs_base__slice_u8 work, picture;
};

static bool reserve(wuffs_base__slice_u8* storage, uint64_t need) {
  if (storage->len >= need) return true;
  if (need > SIZE_MAX) return false;
  uint8_t* p = realloc(storage->ptr, (size_t)need);
  if (!p) return false;
  *storage = wuffs_base__make_slice_u8(p, (size_t)need);
  return true;
}

static const char* mjpeg_open(void** state, const struct classic_config* config) {
  *state = NULL;
  if (!config || (config->extra_len && !config->extra) ||
      config->extra_len > VP9_PLAY_PACKET_LIMIT) return "Invalid motion JPEG configuration";
  struct mjpeg* m = calloc(1, sizeof(*m));
  if (!m) return "Out of memory allocating motion JPEG decoder";
  m->config = *config;
  *state = m;
  return NULL;
}

static void mjpeg_close(void* state) {
  struct mjpeg* m = state;
  if (!m) return;
  free(m->second);
  free(m->work.ptr);
  free(m->picture.ptr);
  free(m);
}

static const char* mjpeg_inspect(void* state, const uint8_t* data, size_t length,
                                 struct classic_packet* packet) {
  (void)state;
  *packet = (struct classic_packet){0};
  if (!data || length > VP9_PLAY_PACKET_LIMIT ||
      !wuffs_jpeg__motion_signature(wuffs_base__make_slice_u8((uint8_t*)data, length))) {
    return "Invalid motion JPEG sample";
  }
  packet->count = 1;
  packet->unit[0] = (struct classic_unit){.length = length, .key = true};
  return NULL;
}

static const char* read_header(struct mjpeg* m, struct mjpeg_field* f,
                               const uint8_t* data, size_t length) {
  wuffs_base__status s = wuffs_jpeg__decoder__initialize(
      &f->decoder, sizeof(f->decoder), WUFFS_VERSION, WUFFS_INITIALIZE__LEAVE_INTERNAL_BUFFERS_UNINITIALIZED);
  if (s.repr) return s.repr;
  if (m->config.extra_len) {
    wuffs_base__io_buffer extra = wuffs_base__ptr_u8__reader(
        (uint8_t*)m->config.extra, m->config.extra_len, true);
    s = wuffs_jpeg__decoder__motion_tables(&f->decoder, &extra);
    if (s.repr) return s.repr;
  }
  f->input = wuffs_base__ptr_u8__reader((uint8_t*)data, length, true);
  f->polarity = wuffs_jpeg__motion_polarity(f->input.data);
  wuffs_base__image_config image;
  s = wuffs_jpeg__decoder__decode_image_config(&f->decoder, &image, &f->input);
  if (s.repr) return s.repr;
  f->width = wuffs_base__pixel_config__width(&image.pixcfg);
  f->height = wuffs_base__pixel_config__height(&image.pixcfg);
  if (!vp9_play_valid_dimensions(f->width, f->height) ||
      (m->config.width && m->config.width != f->width)) return "Invalid motion JPEG size";
  if (wuffs_jpeg__decoder__motion_mode(&f->decoder, false) == WUFFS_JPEG__MOTION_UNSUPPORTED) {
    return "Unsupported motion JPEG color model";
  }
  return NULL;
}

static const char* reconstruct(struct mjpeg* m, struct mjpeg_field* f) {
  uint64_t need = wuffs_jpeg__decoder__workbuf_len(&f->decoder).max_incl;
  if (!reserve(&m->work, need)) return "Out of memory allocating motion JPEG planes";
  // The decoder requires a valid destination format for setup even when
  // the swizzle step is omitted. No pixels are written to this buffer.
  uint8_t pixel[4];
  wuffs_base__pixel_config config;
  wuffs_base__pixel_config__set(&config, WUFFS_BASE__PIXEL_FORMAT__BGRX, 0, 1, 1);
  wuffs_base__pixel_buffer buffer;
  wuffs_base__status s = wuffs_base__pixel_buffer__set_from_slice(
      &buffer, &config, wuffs_base__make_slice_u8(pixel, sizeof(pixel)));
  if (s.repr) return s.repr;
  s = wuffs_jpeg__decoder__motion_decode(&f->decoder, &buffer, &f->input,
                                        WUFFS_BASE__PIXEL_BLEND__SRC, m->work);
  return s.repr;
}

static wuffs_base__slice_u8 remaining(struct mjpeg_field* f) {
  wuffs_base__slice_u8 tail = wuffs_base__io_buffer__reader_slice(&f->input);
  return wuffs_base__slice_u8__subslice_i(tail, wuffs_jpeg__motion_padding(tail, f->input.data.len));
}

static const char* copy_field(struct mjpeg* m, struct mjpeg_field* f,
                              uint32_t mode, uint32_t height, uint32_t parity,
                              uint32_t step) {
  size_t offset = 0;
  for (uint32_t p = 0; p < 3; p++) {
    uint32_t w = (p && mode <= WUFFS_JPEG__MOTION_422) ? (f->width + 1) / 2 : f->width;
    uint32_t h = (p && mode == WUFFS_JPEG__MOTION_420) ? (height + 1) / 2 : height;
    size_t bytes = (size_t)w * h;
    wuffs_base__slice_u8 target = wuffs_base__make_slice_u8(
        m->picture.ptr + offset + parity * w, bytes - parity * w);
    wuffs_base__status s = wuffs_jpeg__decoder__motion_plane(
        &f->decoder, target, step * w, (h + step - 1 - parity) / step, p, mode, m->work);
    if (s.repr) return s.repr;
    offset += bytes;
  }
  return NULL;
}

static const char* mjpeg_decode(void* state, const uint8_t* data, size_t length,
                                struct vp9_play_frame* frame) {
  struct mjpeg* m = state;
  struct mjpeg_field* a = &m->first;
  struct mjpeg_field* b = NULL;
  *frame = (struct vp9_play_frame){0};
  if (!data || !length || length > VP9_PLAY_PACKET_LIMIT) return "Invalid motion JPEG sample size";
  const char* error = read_header(m, a, data, length);
  if (error) return error;
  error = reconstruct(m, a);
  if (error) return error;

  uint32_t width = a->width, height = a->height;
  uint32_t parity = 0, step = 1;
  wuffs_base__slice_u8 tail = remaining(a);
  if (tail.len) {
    if (!wuffs_jpeg__motion_signature(tail)) return "Unexpected data after motion JPEG picture";
    if (!m->second) m->second = calloc(1, sizeof(*m->second));
    if (!m->second) return "Out of memory allocating motion JPEG field";
    b = m->second;
    error = read_header(m, b, tail.ptr, tail.len);
    if (error) return error;
    height += b->height;
    step = 2;
    parity = a->polarity == 2 || b->polarity == 1;
    if (a->width != b->width || (a->polarity && a->polarity != 1 + parity) ||
        (b->polarity && b->polarity != 2 - parity) ||
        a->height != (height + 1 - parity) / 2) return "Inconsistent motion JPEG fields";
  } else if (a->polarity == 1 && m->config.height > height &&
             height == (m->config.height + 1) / 2) {
    // AVI permits an odd field alone when the even lines are duplicates.
    height = m->config.height;
    step = 2;
  }
  if (!vp9_play_valid_dimensions(width, height) ||
      (m->config.height && height != m->config.height)) return "Invalid motion JPEG height";

  uint32_t mode = wuffs_jpeg__decoder__motion_mode(&a->decoder, step == 2);
  if (b && wuffs_jpeg__decoder__motion_mode(&b->decoder, true) != mode) {
    return "Mismatched motion JPEG field sampling";
  }
  size_t cw = mode <= WUFFS_JPEG__MOTION_422 ? (width + 1) / 2 : width;
  size_t ch = mode == WUFFS_JPEG__MOTION_420 ? (height + 1) / 2 : height;
  size_t bytes = (size_t)width * height + 2 * cw * ch;
  if (!reserve(&m->picture, bytes)) return "Out of memory allocating motion JPEG picture";
  error = copy_field(m, a, mode, height, parity, step);
  if (error) return error;
  if (step == 2) {
    if (b) {
      error = reconstruct(m, b);
      if (error) return error;
      if (remaining(b).len) return "Unexpected data after second motion JPEG field";
    }
    error = copy_field(m, b ? b : a, mode, height, parity ^ 1, step);
    if (error) return error;
  }

  bool gbr = mode == WUFFS_JPEG__MOTION_GBR;
  *frame = (struct vp9_play_frame){
    .i420 = m->picture.ptr, .width = width, .height = height, .stride = width,
    .storage_height = height, .render_width = width, .render_height = height,
    .color_space = gbr ? 7 : 1, .color_range = 1, .matrix = gbr ? 0 : 5,
    .depth = 8, .layout = gbr ? WUFFS_JPEG__MOTION_444 : mode, .bytes = bytes,
  };
  return NULL;
}

const struct classic_codec classic_mjpeg = {
  mjpeg_open, mjpeg_inspect, mjpeg_decode, mjpeg_close,
};
