// Host for the Wuffs MPEG-1/2 video decoder. The two anchor slots remain
// available across B pictures. Presentation order belongs to the player.
#define WUFFS_IMPLEMENTATION
#ifdef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__MPEG2
#else
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__MPEG2
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
// Clang on Windows omits AVX2 declarations at the portable target.
// Wuffs enables the relevant function only after a CPU feature check.
#if defined(__clang__) && defined(_MSC_VER) && defined(_M_X64) && \
    !defined(WUFFS_CONFIG__AVOID_CPU_ARCH) && !defined(__AVX2__)
#include <immintrin.h>
#include <avxintrin.h>
#include <avx2intrin.h>
#endif
#include "wuffs-mpeg2.c"

#include "../classic/codec.h"
#include "mpeg2.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

typedef struct {
  wuffs_mpeg2__framer parser;
  wuffs_mpeg2__decoder dec;
  bool config;
  unsigned anchors;
  uint8_t* arena;
  uint32_t width, height, format, bytes;
  unsigned first, last;  // 3 denotes an absent reference
#ifdef _WIN32
  PTP_WORK work;
  unsigned threads;
  wuffs_base__slice_u8 source, pixels;
  uint32_t count;
  volatile LONG next, failed;
#endif
} mpeg_video;

#ifdef _WIN32
// The caller participates in the batch. Claims are individual macroblock
// rows and each callback copies only the immutable picture setup. There
// are no retained input pointers in the Wuffs decoder itself.
static void consume_rows(mpeg_video* v) {
  wuffs_mpeg2__decoder d;
  uint32_t row = (uint32_t)InterlockedIncrement(&v->next) - 1;
  if (row >= v->count) return;
  memcpy(&d, &v->dec, sizeof(d));
  do {
    if (!wuffs_mpeg2__decoder__decode_row(&d, v->source, v->pixels, row)) {
      InterlockedExchange(&v->failed, 1);
      return;
    }
    row = (uint32_t)InterlockedIncrement(&v->next) - 1;
  } while (row < v->count);
}

static void CALLBACK row_worker(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  consume_rows((mpeg_video*)context);
}
#endif

static uint32_t decode_slices(mpeg_video* v, wuffs_base__slice_u8 src,
                               wuffs_base__slice_u8 arena, unsigned slot,
                               unsigned past, unsigned future) {
#ifdef _WIN32
  if (v->threads > 1 && v->bytes >= 256 * 1024) {
    uint32_t count = wuffs_mpeg2__decoder__prepare_rows(&v->dec, src, slot, past, future);
    if (count > 1) {
      if (!v->work) {
        v->work = CreateThreadpoolWork(row_worker, v, NULL);
        if (!v->work) v->threads = 1;
      }
      if (v->work) {
        unsigned workers = v->threads < count ? v->threads : count;
        v->source = src;
        v->pixels = arena;
        v->count = count;
        v->next = 0;
        v->failed = 0;
        for (unsigned i = 1; i < workers; ++i) SubmitThreadpoolWork(v->work);
        consume_rows(v);
        // All remaining callbacks are either unneeded or the serial
        // decoder will retry the whole picture after active writers join.
        WaitForThreadpoolWorkCallbacks(v->work, TRUE);
        v->source = (wuffs_base__slice_u8){0};
        v->pixels = (wuffs_base__slice_u8){0};
        if (!v->failed) return 0;
      }
    }
  }
#endif
  // MPEG-1 slices can span rows. Retry any failed speculative row batch
  // against the same immutable references, overwriting its entire slot.
  return wuffs_mpeg2__decoder__decode(&v->dec, src, arena, slot, past, future);
}

static wuffs_base__slice_u8 input(const uint8_t* src, size_t size) {
  return wuffs_base__make_slice_u8((uint8_t*)src, size);
}

size_t mpeg2_config_size(const uint8_t* src, size_t len) {
  wuffs_mpeg2__framer p = {0};
  if (!src || wuffs_mpeg2__framer__initialize(&p, sizeof(p), WUFFS_VERSION, 0).repr) return 0;
  uint64_t n = wuffs_mpeg2__framer__config_size(&p, input(src, len));
  return n <= len ? (size_t)n : 0;
}

size_t mpeg2_packet_size(const uint8_t* src, size_t len, bool eof,
                         uint32_t* rate_num, uint32_t* rate_den,
                         uint32_t* width, uint32_t* height, uint32_t* aspect,
                         uint32_t* temporal, uint32_t* type) {
  wuffs_mpeg2__framer p = {0};
  if (wuffs_mpeg2__framer__initialize(&p, sizeof(p), WUFFS_VERSION, 0).repr) return SIZE_MAX;
  uint64_t n = wuffs_mpeg2__framer__split(&p, input(src, len), eof);
  if (!n) return eof && len ? SIZE_MAX : 0;
  if (n > len) return SIZE_MAX;
  *type = wuffs_mpeg2__framer__get_kind(&p);
  *temporal = wuffs_mpeg2__framer__get_temporal(&p);
  if (wuffs_mpeg2__framer__get_width(&p)) {
    *width = wuffs_mpeg2__framer__get_width(&p);
    *height = wuffs_mpeg2__framer__get_height(&p);
    *aspect = wuffs_mpeg2__framer__get_aspect(&p);
    *rate_num = wuffs_mpeg2__framer__get_num(&p);
    *rate_den = wuffs_mpeg2__framer__get_den(&p);
    if (!*rate_num || !*rate_den || !vp9_play_valid_dimensions(*width, *height))
      return SIZE_MAX;
  }
  return (size_t)n;
}

static const char* video_open(void** state, const struct classic_config* cfg) {
  *state = NULL;
  mpeg_video* v = (mpeg_video*)calloc(1, sizeof(*v));
  if (!v) return "MPEG video decoder allocation failed";
  if (wuffs_mpeg2__decoder__initialize(&v->dec, sizeof(v->dec), WUFFS_VERSION, 0).repr ||
      wuffs_mpeg2__framer__initialize(&v->parser, sizeof(v->parser), WUFFS_VERSION, 0).repr) {
    free(v);
    return "MPEG video decoder initialization failed";
  }
  v->first = v->last = 3;
  if (cfg->extra_len) {
    wuffs_base__slice_u8 extra = input(cfg->extra, cfg->extra_len);
    if (!cfg->extra || cfg->extra_len > VP9_PLAY_PACKET_LIMIT ||
        wuffs_mpeg2__framer__split(&v->parser, extra, true) != cfg->extra_len ||
        wuffs_mpeg2__decoder__headers(&v->dec, extra) != cfg->extra_len) {
      free(v);
      return "invalid MPEG video configuration";
    }
    v->config = wuffs_mpeg2__decoder__get_width(&v->dec) != 0;
  }
#ifdef _WIN32
  v->threads = cfg->threads < 12 ? cfg->threads : 12;
#endif
  *state = v;
  return NULL;
}

static const char* video_inspect(void* state, const uint8_t* src, size_t len,
                                 struct classic_packet* packet) {
  mpeg_video* v = (mpeg_video*)state;
  wuffs_mpeg2__framer* p = &v->parser;
  memset(packet, 0, sizeof(*packet));
  if (len > VP9_PLAY_PACKET_LIMIT) return "oversized MPEG video packet";
  for (size_t off = 0; off < len;) {
    uint64_t n = wuffs_mpeg2__framer__split(p, input(src + off, len - off), true);
    if (!n || n > len - off) return "invalid MPEG video packet";
    unsigned type = wuffs_mpeg2__framer__get_kind(p);
    if (type) {
      if (packet->count >= CLASSIC_MAX_UNITS) return "too many MPEG video pictures";
      struct classic_unit* u = &packet->unit[packet->count++];
      u->offset = off;
      u->length = (size_t)n;
      u->key = type == 1 && (v->config || wuffs_mpeg2__framer__get_width(p));
      u->b_picture = type == 3;
      // At an open-GOP cut the first B pictures would require an absent
      // earlier reference. Closed GOPs can start with backward-only Bs.
      if (u->b_picture) {
        u->hidden = v->anchors < 2 && !wuffs_mpeg2__framer__get_closed(p);
      } else if (v->anchors < 2) {
        v->anchors++;
      }
      u->reorder = !wuffs_mpeg2__framer__get_low_delay(p);
    }
    off += (size_t)n;
  }
  return NULL;
}

static const char* video_decode(void* state, const uint8_t* src, size_t len,
                                struct vp9_play_frame* f) {
  mpeg_video* v = (mpeg_video*)state;
  wuffs_mpeg2__decoder* d = &v->dec;
  if (!src || !len || len > VP9_PLAY_PACKET_LIMIT) return "invalid MPEG picture size";
  uint64_t offset = wuffs_mpeg2__decoder__headers(d, input(src, len));
  if (offset >= len) return "invalid MPEG picture header";
  uint32_t w = wuffs_mpeg2__decoder__get_width(d);
  uint32_t h = wuffs_mpeg2__decoder__get_height(d);
  uint32_t fmt = wuffs_mpeg2__decoder__get_format(d);
  uint32_t bytes = wuffs_mpeg2__decoder__get_bytes(d);
  uint32_t type = wuffs_mpeg2__decoder__get_kind(d);
  uint32_t stride = (w + 15) & ~15u;
  uint32_t rows = wuffs_mpeg2__decoder__padded_height(d);
  if (!vp9_play_valid_dimensions(w, h) || !bytes || bytes > 3 * VP9_PLAY_PIXEL_LIMIT ||
      !fmt || fmt > 3 || rows < h || rows > 8192 || (rows & 15) ||
      bytes != (stride / 2) * rows * (fmt == 1 ? 3 : fmt == 2 ? 4 : 6))
    return "invalid MPEG picture geometry";
  bool tight = stride == w && rows == h;
  if (bytes != v->bytes || w != v->width || h != v->height || fmt != v->format) {
    if (type != 1) return "MPEG geometry changed on dependent picture";
    free(v->arena);
    v->arena = (uint8_t*)calloc(tight ? 3 : 4, bytes);
    if (!v->arena) return "MPEG picture buffer allocation failed";
    v->width = w;
    v->height = h;
    v->bytes = bytes;
    v->format = fmt;
    v->first = v->last = 3;
  }
  unsigned slot = type == 3 ? 2 : (v->last == 0 ? 1 : 0);
  uint32_t result = decode_slices(
      v, input(src + offset, len - offset), input(v->arena, 3 * bytes),
      slot, type == 3 ? v->first : v->last, v->last);
  if (result) return "invalid or unsupported MPEG video slice";
  if (type != 3) {
    v->first = v->last;
    v->last = slot;
  }
  memset(f, 0, sizeof(*f));
  f->width = w;
  f->height = h;
  f->depth = 8;
  f->layout = fmt - 1;
  f->stride = w;
  f->storage_height = h;
  f->primaries = wuffs_mpeg2__decoder__get_primaries(d);
  f->transfer = wuffs_mpeg2__decoder__get_transfer(d);
  f->matrix = wuffs_mpeg2__decoder__get_matrix(d);
  switch (f->matrix) {
    case 1: f->color_space = 2; break;
    case 4: f->color_space = 8; break;
    case 5: case 6: f->color_space = 1; break;
    case 7: f->color_space = 4; break;
    case 9: f->color_space = 5; break;
    default: f->color_space = h >= 720 ? 2 : 1; break;
  }
  f->render_width = wuffs_mpeg2__decoder__render_width(d);
  f->render_height = h;
  const uint8_t* plane = v->arena + slot * bytes;
  if (tight) {
    f->bytes = bytes;
    f->i420 = plane;
    return NULL;
  }
  uint8_t* target = v->arena + 3 * bytes;
  for (unsigned i = 0; i < 3; i++) {
    unsigned x = i && fmt != 3;
    unsigned y = i && fmt == 1;
    unsigned width = (w + x) >> x, height = (h + y) >> y;
    for (unsigned j = 0; j < height; j++) {
      memcpy(target + f->bytes, plane + j * (stride >> x), width);
      f->bytes += width;
    }
    plane += (stride >> x) * (rows >> y);
  }
  f->i420 = v->arena + 3 * bytes;
  return NULL;
}

static void video_close(void* state) {
  mpeg_video* v = (mpeg_video*)state;
  if (!v) return;
#ifdef _WIN32
  if (v->work) CloseThreadpoolWork(v->work);
#endif
  free(v->arena);
  free(v);
}

const struct classic_codec classic_mpeg2 = {
  video_open, video_inspect, video_decode, video_close,
};
