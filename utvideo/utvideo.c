// Classic Ut Video host. The decoder owns one frame, including an optional
// fourth alpha plane. The viewer presents opaque planar GBR or YUV.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__UTVIDEO
#ifndef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-utvideo.c"
#include "../classic/codec.h"
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

struct utvideo {
  wuffs_utvideo__decoder decoder;
  wuffs_base__slice_u8 input;
  wuffs_base__slice_u8 output;
  uint32_t width, height, bands;
#ifdef _WIN32
  PTP_WORK work;
  unsigned threads;
  volatile LONG next, failed;
#endif
};
_Static_assert(sizeof(struct utvideo) <= CLASSIC_UTVIDEO_STATE_BYTES, "Ut Video worker budget");

#ifdef _WIN32
static void reconstruct(struct utvideo* u) {
  for (;;) {
    uint32_t band = (uint32_t)InterlockedIncrement(&u->next) - 1;
    if (band >= u->bands) return;
    if (!wuffs_utvideo__decoder__decode_band(&u->decoder, band, u->input, u->output)) {
      InterlockedExchange(&u->failed, 1);
    }
  }
}

static void CALLBACK worker(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  reconstruct(context);
}
#endif

static void utvideo_close(void* state) {
  struct utvideo* u = state;
  if (!u) return;
#ifdef _WIN32
  if (u->work) CloseThreadpoolWork(u->work);
#endif
  free(u->output.ptr);
  free(u);
}

static const char* utvideo_open(void** state, const struct classic_config* config) {
  *state = NULL;
  if (!config || !config->extra || !vp9_play_valid_dimensions(config->width, config->height)) {
    return "Invalid Ut Video configuration";
  }
  struct utvideo* u = calloc(1, sizeof(*u));
  if (!u) return "Out of memory allocating Ut Video decoder";
  wuffs_base__status status = wuffs_utvideo__decoder__initialize(
      &u->decoder, sizeof(u->decoder), WUFFS_VERSION, WUFFS_INITIALIZE__ALREADY_ZEROED);
  u->width = config->width;
  u->height = config->height;
  if (!status.repr) {
    status = wuffs_utvideo__decoder__configure(&u->decoder, u->width, u->height,
        config->fourcc, wuffs_base__make_slice_u8((uint8_t*)config->extra, config->extra_len));
  }
  if (status.repr) {
    utvideo_close(u);
    return status.repr;
  }
  u->bands = wuffs_utvideo__decoder__get_bands(&u->decoder);
#ifdef _WIN32
  u->threads = config->threads < u->bands ? config->threads : u->bands;
  if (u->threads > 12) u->threads = 12;
#endif
  *state = u;
  return NULL;
}

static const char* utvideo_inspect(void* state, const uint8_t* data, size_t length,
                                   struct classic_packet* packet) {
  (void)state;
  *packet = (struct classic_packet){0};
  // The format has one independent picture per packet and no reorder
  // flags. Its directories are validated before decoding any slices.
  if (!data || !length || length > VP9_PLAY_PACKET_LIMIT) return "Invalid Ut Video packet";
  packet->count = 1;
  packet->unit[0] = (struct classic_unit){.length = length, .key = true};
  return NULL;
}

static bool reconstruct_frame(struct utvideo* u) {
#ifdef _WIN32
  if (u->work) {
    u->next = 0;
    u->failed = 0;
    for (unsigned i = 1; i < u->threads; ++i) SubmitThreadpoolWork(u->work);
    reconstruct(u);
    // The calling thread claims all remaining bands. A callback which
    // has not yet started cannot have useful work left.
    WaitForThreadpoolWorkCallbacks(u->work, TRUE);
    return !u->failed;
  }
#endif
  for (uint32_t i = 0; i < u->bands; ++i) {
    if (!wuffs_utvideo__decoder__decode_band(&u->decoder, i, u->input, u->output)) return false;
  }
  return true;
}

static const char* utvideo_decode(void* state, const uint8_t* data, size_t length,
                                  struct vp9_play_frame* frame) {
  struct utvideo* u = state;
  *frame = (struct vp9_play_frame){0};
  if (!data || !length || length > VP9_PLAY_PACKET_LIMIT) return "Invalid Ut Video packet";
  u->input = wuffs_base__make_slice_u8((uint8_t*)data, length);
  wuffs_base__status status = wuffs_utvideo__decoder__prepare(&u->decoder, u->input);
  if (status.repr) return status.repr;
  if (!u->output.ptr) {
    size_t bytes = wuffs_utvideo__decoder__get_total(&u->decoder);
    uint8_t* pixels = malloc(bytes);
    if (!pixels) return "Out of memory allocating Ut Video picture";
    u->output = wuffs_base__make_slice_u8(pixels, bytes);
#ifdef _WIN32
    if (u->threads > 1 && bytes >= 256 * 1024) u->work = CreateThreadpoolWork(worker, u, NULL);
#endif
  }
  if (!reconstruct_frame(u)) return "Invalid Ut Video slice";
  uint32_t color = wuffs_utvideo__decoder__get_color(&u->decoder);
  *frame = (struct vp9_play_frame){
    .i420 = u->output.ptr, .width = u->width, .height = u->height, .stride = u->width,
    .storage_height = u->height, .render_width = u->width, .render_height = u->height,
    .depth = 8, .layout = wuffs_utvideo__decoder__get_layout(&u->decoder),
    .bytes = wuffs_utvideo__decoder__get_visible(&u->decoder),
    .color_space = color, .color_range = color == 7, .matrix = color == 7 ? 0 : color == 2 ? 1 : 6,
  };
  return NULL;
}

const struct classic_codec classic_utvideo = {
  utvideo_open, utvideo_inspect, utvideo_decode, utvideo_close,
};
