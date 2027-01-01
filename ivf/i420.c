// An uncompressed IVF record holds three tight 8-bit planes. The Wuffs
// reader supplies the dimensions and FourCC. Each picture is independent.
#include "../classic/container.h"
#include <stdlib.h>
#include <string.h>

struct planar420 {
  uint32_t width, height;
  size_t luma, chroma, bytes;
  bool yv12;
  uint8_t* output;
};

static const char* planar_open(void** state, const struct classic_config* config) {
  *state = NULL;
  if (!config || !vp9_play_valid_dimensions(config->width, config->height) || config->extra_len ||
      (config->fourcc != MP4_TAG('I','4','2','0') && config->fourcc != MP4_TAG('Y','V','1','2')))
    return "Invalid planar IVF video configuration.";
  uint32_t w = config->width, h = config->height;
  size_t y = (size_t)w * h;
  size_t uv = (size_t)((w + 1) / 2) * ((h + 1) / 2);
  if (y + 2 * uv > VP9_PLAY_PACKET_LIMIT) return "Raw IVF picture exceeds the packet budget.";
  struct planar420* p = malloc(sizeof(*p));
  if (!p) return "Cannot allocate the raw IVF reader.";
  *p = (struct planar420){w, h, y, uv, y + 2 * uv, config->fourcc == MP4_TAG('Y','V','1','2'), NULL};
  *state = p;
  return NULL;
}

static const char* planar_inspect(void* state, const uint8_t* data, size_t length,
                                 struct classic_packet* packet) {
  const struct planar420* p = state;
  if (!data || length != p->bytes) return "Raw IVF record size disagrees with picture dimensions.";
  *packet = (struct classic_packet){.count = 1, .unit = {{.length = length, .key = true}}};
  return NULL;
}

static const char* planar_decode(void* state, const uint8_t* data, size_t length,
                                struct vp9_play_frame* frame) {
  struct planar420* p = state;
  if (!data || length != p->bytes) return "Raw IVF record size disagrees with picture dimensions.";
  // The source packet expires at callback return. The classic player may
  // retain this output until the next decode, so give it its own storage.
  if (!p->output) {
    p->output = malloc(p->bytes);
    if (!p->output) return "Cannot allocate a raw IVF picture.";
  }
  if (p->yv12) {
    memcpy(p->output, data, p->luma);
    memcpy(p->output + p->luma, data + p->luma + p->chroma, p->chroma);
    memcpy(p->output + p->luma + p->chroma, data + p->luma, p->chroma);
  } else {
    memcpy(p->output, data, p->bytes);
  }
  *frame = (struct vp9_play_frame){.i420 = p->output, .width = p->width, .height = p->height,
      .stride = p->width, .storage_height = p->height, .depth = 8, .bytes = p->bytes,
      .color_space = p->height >= 720 ? 2 : 1};
  return NULL;
}

static void planar_close(void* state) {
  struct planar420* p = state;
  if (p) free(p->output);
  free(p);
}

const struct classic_codec classic_i420 = {
  planar_open, planar_inspect, planar_decode, planar_close,
};
