// Host storage for MPEG-4 Part 2 and RealVideo 2.0. The two anchor surfaces remain in coded
// dimensions. A third surface receives both reference pictures and B-VOPs.
#include "../classic/codec.h"
#include <stdlib.h>
#include <string.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__MPEG4
#ifndef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULE__BASE
#endif
// Clang on Windows omits AVX2 declarations at the portable target.
// Wuffs enables the relevant function only after a CPU feature check.
#if defined(__clang__) && defined(_MSC_VER) && defined(_M_X64) && \
    !defined(WUFFS_CONFIG__AVOID_CPU_ARCH) && !defined(__AVX2__)
#include <immintrin.h>
#include <avxintrin.h>
#include <avx2intrin.h>
#endif
#include "wuffs-mpeg4.c"

enum {
  M4_PICTURE = 1, M4_LAYER = 2, M4_CODED = 4,
  M4_REORDER = 8, M4_PACKED = 16, M4_TYPE_SHIFT = 8,
};

struct m4_state {
  wuffs_mpeg4__decoder* decoder;
  bool use_extra;
#ifdef WUFFS_VIEWER_RV20
  bool rv20;
#endif
  unsigned refs;
  uint32_t width, height;
  size_t surface_size, visible_size, map_size;
  uint8_t* older;
  uint8_t* newer;
  uint8_t* work;
  uint8_t* map;
  uint8_t* visible;
};

static const char* m4_scan(struct m4_state* s, const uint8_t* data, size_t length) {
  if (!data || !length || length > VP9_PLAY_PACKET_LIMIT) {
    return "Invalid MPEG-4 Visual packet size";
  }
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)data, length);
#ifdef WUFFS_VIEWER_RV20
  if (s->rv20) return wuffs_mpeg4__decoder__rv_scan(s->decoder, src).repr;
#endif
  return wuffs_mpeg4__decoder__scan(s->decoder, src).repr;
}

static void m4_close(void* state) {
  struct m4_state* s = state;
  if (!s) return;
  free(s->decoder);
  free(s->older);
  free(s->newer);
  free(s->work);
  free(s->map);
  free(s->visible);
  free(s);
}

static const char* m4_open(void** state, const struct classic_config* config) {
  *state = NULL;
  struct m4_state* s = calloc(1, sizeof(*s));
  if (!s || !(s->decoder = wuffs_mpeg4__decoder__alloc())) {
    m4_close(s);
    return "Cannot allocate MPEG-4 Visual decoder";
  }
  if (config->extra_len) {
    const char* error = m4_scan(s, config->extra, config->extra_len);
    if (error) {
      m4_close(s);
      return error;
    }
    s->use_extra = (wuffs_mpeg4__decoder__flags(s->decoder) & M4_LAYER) != 0;
  }
  *state = s;
  return NULL;
}

static const char* m4_inspect(void* state, const uint8_t* data, size_t length,
                              struct classic_packet* packet) {
  struct m4_state* s = state;
  *packet = (struct classic_packet){0};
  if ((!data && length) || length > VP9_PLAY_PACKET_LIMIT) {
    return "Invalid MPEG-4 Visual packet size";
  }
  size_t pos = 0;
  while (pos < length) {
    const char* error = m4_scan(s, data + pos, length - pos);
    if (error) return error;
    size_t n = wuffs_mpeg4__decoder__get_consumed(s->decoder);
    if (!n || n > length - pos) return "Invalid MPEG-4 Visual start code";
    uint32_t flags = wuffs_mpeg4__decoder__flags(s->decoder);
    if (flags & M4_LAYER) s->use_extra = false;
    if (flags & M4_PICTURE) {
      if (packet->count >= CLASSIC_MAX_UNITS) return "Too many MPEG-4 Visual pictures";
      struct classic_unit* u = &packet->unit[packet->count++];
      u->offset = pos;
      u->length = n;
      u->repeat = !(flags & M4_CODED);
      u->key = ((flags >> M4_TYPE_SHIFT) == 0) && !u->repeat &&
               ((flags & M4_LAYER) || s->use_extra);
      u->b_picture = (flags >> M4_TYPE_SHIFT) == 2;
      u->reorder = (flags & M4_REORDER) != 0;
      u->packed = (flags & M4_PACKED) != 0;
      if (u->packed && u->b_picture && !u->repeat) {
        packet->m4_resolution = wuffs_mpeg4__decoder__time_resolution(s->decoder);
        packet->m4_b_delta = wuffs_mpeg4__decoder__b_distance(s->decoder);
        packet->m4_anchor_delta = wuffs_mpeg4__decoder__anchor_distance(s->decoder);
      }
    }
    pos += n;
  }
  return NULL;
}

static const char* m4_alloc(struct m4_state* s) {
  uint32_t w = wuffs_mpeg4__decoder__get_width(s->decoder);
  uint32_t h = wuffs_mpeg4__decoder__get_height(s->decoder);
  if (!vp9_play_valid_dimensions(w, h)) return "Invalid MPEG-4 Visual dimensions";
  if (s->width) {
    if (s->width != w || s->height != h) return "MPEG-4 Visual resize unsupported";
    return NULL;
  }
  s->width = w;
  s->height = h;
  size_t blocks = (size_t)((w + 15) / 16) * ((h + 15) / 16);
  s->surface_size = blocks * 384;
  s->map_size = blocks * 40;
#ifdef WUFFS_VIEWER_RV20
  // RV20 keeps a second motion map for bidirectional prediction.
  if (s->rv20) s->map_size = blocks * 72;
#endif
  s->visible_size = (size_t)w * h + 2 * ((w + 1) / 2) * ((h + 1) / 2);
  s->work = malloc(s->surface_size);
  s->older = malloc(s->surface_size);
  s->newer = malloc(s->surface_size);
  s->map = malloc(s->map_size);
  if (s->surface_size != s->visible_size) s->visible = malloc(s->visible_size);
  if (!s->work || !s->older || !s->newer || !s->map ||
      ((s->surface_size != s->visible_size) && !s->visible)) {
    return "Cannot allocate MPEG-4 Visual pictures";
  }
  return NULL;
}

static void m4_output(struct m4_state* s, uint8_t* pic, struct vp9_play_frame* f) {
  *f = (struct vp9_play_frame){0};
  f->width = f->stride = s->width;
  f->render_width = wuffs_mpeg4__decoder__render_width(s->decoder);
  uint32_t signal = wuffs_mpeg4__decoder__color_signal(s->decoder);
  f->color_range = signal >> 24;
  f->primaries = (signal >> 16) & 255;
  f->transfer = (signal >> 8) & 255;
  f->matrix = signal & 255;
  switch (f->matrix) {
    case 1: f->color_space = 2; break;
    case 4: f->color_space = 8; break;
    case 5: case 6: f->color_space = 1; break;
    case 7: f->color_space = 4; break;
    case 9: f->color_space = 5; break;
    default: f->color_space = s->height >= 720 ? 2 : 1; break;
  }
  f->height = f->render_height = f->storage_height = s->height;
  f->bytes = s->visible_size;
  f->depth = 8;
  f->i420 = pic;
  if (!s->visible) return;
  uint8_t* out = s->visible;
  for (int c = 0; c < 3; c++) {
    size_t w = (s->width + !!c) >> !!c;
    size_t h = (s->height + !!c) >> !!c;
    size_t stride = ((s->width + 15) & ~15u) >> !!c;
    size_t rows = ((s->height + 15) & ~15u) >> !!c;
    for (size_t y = 0; y < h; y++) {
      memcpy(out, pic + y * stride, w);
      out += w;
    }
    pic += rows * stride;
  }
  f->i420 = s->visible;
}

static const char* m4_picture(struct m4_state* s, const uint8_t* data, size_t length,
                              struct vp9_play_frame* frame) {
  const char* error;
  uint32_t flags = wuffs_mpeg4__decoder__flags(s->decoder);
  if (!(flags & M4_PICTURE)) return "MPEG-4 Visual picture missing";
  if (!(flags & M4_CODED)) {
    if (!s->refs) return "Uncoded MPEG-4 Visual picture lacks reference";
    m4_output(s, s->newer, frame);
    return NULL;
  }
  uint32_t kind = flags >> M4_TYPE_SHIFT;
  if (s->refs < kind) return "MPEG-4 Visual reference missing";
  if ((error = m4_alloc(s))) return error;
  uint8_t* previous = kind == 2 ? s->older : s->newer;
#ifdef WUFFS_VIEWER_RV20
  error = (s->rv20 ? wuffs_mpeg4__decoder__rv_picture : wuffs_mpeg4__decoder__picture)(
#else
  error = wuffs_mpeg4__decoder__picture(
#endif
      s->decoder,
      wuffs_base__make_slice_u8((uint8_t*)data, length),
      wuffs_base__make_slice_u8(s->work, s->surface_size),
      wuffs_base__make_slice_u8(previous, kind ? s->surface_size : 0),
      wuffs_base__make_slice_u8(s->newer, kind == 2 ? s->surface_size : 0),
      wuffs_base__make_slice_u8(s->map, s->map_size)).repr;
  if (error) return error;
  m4_output(s, s->work, frame);
  if (kind != 2) {
    uint8_t* swap = s->older;
    s->older = s->newer;
    s->newer = s->work;
    s->work = swap;
    if (s->refs < 2) s->refs++;
  }
  return NULL;
}

static const char* m4_decode(void* state, const uint8_t* data, size_t length,
                             struct vp9_play_frame* frame) {
  const char* error = m4_scan(state, data, length);
  return error ? error : m4_picture(state, data, length, frame);
}

const struct classic_codec classic_mpeg4 = {m4_open, m4_inspect, m4_decode, m4_close};

#ifdef WUFFS_VIEWER_RV20
static const char* rv20_open(void** state, const struct classic_config* config) {
  *state = NULL;
  if (!config->extra || !config->extra_len) return "Missing RealVideo configuration";
  struct classic_config empty = {0};
  const char* error = m4_open(state, &empty);
  if (error) return error;
  struct m4_state* s = *state;
  s->rv20 = true;
  error = wuffs_mpeg4__decoder__rv_config(s->decoder,
      wuffs_base__make_slice_u8((uint8_t*)config->extra, config->extra_len),
      config->width, config->height).repr;
  if (error) {
    m4_close(s);
    *state = NULL;
  }
  return error;
}

static const char* rv20_inspect(void* state, const uint8_t* data, size_t length,
                                 struct classic_packet* packet) {
  struct m4_state* s = state;
  *packet = (struct classic_packet){0};
  const char* error = m4_scan(s, data, length);
  if (error) return error;
  uint32_t flags = wuffs_mpeg4__decoder__flags(s->decoder);
  struct classic_unit* u = &packet->unit[0];
  u->length = length;
  u->key = (flags >> M4_TYPE_SHIFT) == 0;
  u->b_picture = (flags >> M4_TYPE_SHIFT) == 2;
  u->reorder = (flags & M4_REORDER) != 0;
  packet->count = 1;
  return NULL;
}

const struct classic_codec classic_rv20 = {rv20_open, rv20_inspect, m4_decode, m4_close};
#endif

#ifdef WUFFS_VIEWER_CLASSIC
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "group.h"

enum { M4_GROUP_LIMIT = 36 * 1024 * 1024 };

struct m4_job {
  struct m4_state* state;
  uint8_t* input;
  size_t size;
  PTP_WORK token;
  // Borrowed only for the duration of a run.
  uint8_t* past;
  uint8_t* future;
  uint8_t* map;
  struct m4_result* out;
};

struct m4_group {
  struct m4_state* primary;
  struct m4_job jobs[M4_B_SLOTS];
  uint8_t* spare;
  size_t input_limit;
  uint32_t expected;
  bool indexed, disable;
};

// Each worker owns a Wuffs decoder, including predictor storage. These
// decoders see the same headers as the primary, irrespective of which
// bodies they reconstruct. scan_unit follows an inspector-split packet.
static const char* m4_header(struct m4_group* g, struct m4_state* s, const uint8_t* data, size_t size,
                             bool b, bool verify) {
  const char* err = verify ? m4_scan(s, data, size) : wuffs_mpeg4__decoder__scan_unit(s->decoder,
      wuffs_base__make_slice_u8((uint8_t*)data, size)).repr;
  if (err) return err;
  uint32_t f = wuffs_mpeg4__decoder__flags(s->decoder);
  if ((f & (M4_PICTURE | M4_CODED | M4_PACKED)) != g->expected ||
      b != ((f >> M4_TYPE_SHIFT) == 2) ||
      wuffs_mpeg4__decoder__get_consumed(s->decoder) != size)
    return "Invalid MPEG-4 Visual picture";
  if (wuffs_mpeg4__decoder__get_width(s->decoder) != s->width ||
      wuffs_mpeg4__decoder__get_height(s->decoder) != s->height)
    return "MPEG-4 Visual resize unsupported";
  return NULL;
}

static VOID CALLBACK m4_b_decode(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  struct m4_job* j = context;
  struct m4_state* s = j->state;
  j->out->error = wuffs_mpeg4__decoder__picture(s->decoder,
      wuffs_base__make_slice_u8(j->input, j->size),
      wuffs_base__make_slice_u8(s->work, s->surface_size),
      wuffs_base__make_slice_u8(j->past, s->surface_size),
      wuffs_base__make_slice_u8(j->future, s->surface_size),
      wuffs_base__make_slice_u8(j->map, s->map_size)).repr;
  if (!j->out->error) m4_output(s, s->work, &j->out->frame);
}

void m4_group_close(struct m4_group* g) {
  if (!g) return;
  for (unsigned i = 0; i < M4_B_SLOTS; ++i) {
    struct m4_job* j = &g->jobs[i];
    if (j->token) CloseThreadpoolWork(j->token);
    free(j->input);
    m4_close(j->state);
  }
  free(g->spare);
  free(g);
}

struct m4_group* m4_group_open(void* decoder, const struct classic_config* stream, size_t input_limit) {
  struct m4_state* s = decoder;
  if (!input_limit || input_limit > M4_INPUT_LIMIT) return NULL;
  if (!s->width || (uint64_t)s->width * s->height > 3840 * 2160) return NULL;
  uint64_t lane = (uint64_t)sizeof__wuffs_mpeg4__decoder() + sizeof(*s) + s->surface_size +
      (s->visible ? s->visible_size : 0) + M4_INPUT_LIMIT;
  if (sizeof(struct m4_group) + s->map_size + M4_B_SLOTS * lane > M4_GROUP_LIMIT) return NULL;
  struct m4_group* g = calloc(1, sizeof(*g));
  if (!g) return NULL;
  g->primary = s;
  g->expected = M4_PICTURE | M4_CODED | (wuffs_mpeg4__decoder__flags(s->decoder) & M4_PACKED);
  g->indexed = stream == NULL;
  g->input_limit = input_limit;
  const struct classic_config empty = {0};
  for (unsigned i = 0; i < M4_B_SLOTS; ++i) {
    void* state = NULL;
    if (m4_open(&state, stream ? stream : &empty)) {
      m4_group_close(g);
      return NULL;
    }
    struct m4_state* w = state;
    g->jobs[i].state = w;
    // Indexed playback can enter after a mid-GOP seek. The live header
    // includes the current layer and both anchor times for direct B motion.
    // A fresh worker plus a replay of the most recent anchor cannot recover
    // that state. The snapshot borrows no packet, map or picture.
    if (g->indexed) memcpy(w->decoder, s->decoder, sizeof__wuffs_mpeg4__decoder());
    w->width = s->width;
    w->height = s->height;
    w->visible_size = s->visible_size;
    w->surface_size = s->surface_size;
    w->map_size = s->map_size;
  }
  return g;
}

bool m4_group_follow(struct m4_group* g, const uint8_t* src, size_t size) {
  if (g->disable || wuffs_mpeg4__decoder__get_consumed(g->primary->decoder) != size)
    return false;
  for (unsigned i = 0; i < M4_B_SLOTS; ++i)
    if (m4_header(g, g->jobs[i].state, src, size, false, false)) return false;
  return true;
}

bool m4_group_retain(struct m4_group* g, unsigned slot, const uint8_t* src, size_t size) {
  struct m4_state* s = g->primary;
  if (g->disable || s->refs < 2 || size > g->input_limit || slot >= M4_B_SLOTS) return false;
  // Delay all picture and thread pool allocations until the first B.
  if (!g->spare) {
    g->spare = malloc(s->map_size);
    if (!g->spare) return false;
    for (unsigned i = 0; i < M4_B_SLOTS; ++i) {
      struct m4_job* j = &g->jobs[i];
      j->state->work = malloc(s->surface_size);
      if (s->visible) j->state->visible = malloc(s->visible_size);
      j->input = malloc(g->input_limit);
      j->token = CreateThreadpoolWork(m4_b_decode, j, NULL);
      if (!j->state->work || (s->visible && !j->state->visible) || !j->input || !j->token)
        return false;
    }
  }
  memcpy(g->jobs[slot].input, src, size);
  g->jobs[slot].size = size;
  return true;
}

void m4_group_run(struct m4_group* g, unsigned count, struct m4_result* b,
                  const uint8_t* src, size_t size, struct m4_result* anchor) {
  struct m4_state* s = g->primary;
  unsigned active = 0;
  for (unsigned i = 0; i < count; ++i) {
    struct m4_job* j = &g->jobs[i];
    b[i].error = m4_header(g, s, j->input, j->size, true, g->indexed);
    for (unsigned k = i; !b[i].error && k < M4_B_SLOTS; ++k)
      b[i].error = m4_header(g, g->jobs[k].state, j->input, j->size, true, false);
    if (b[i].error) break;
    j->past = s->older;
    j->future = s->newer;
    j->map = s->map;
    j->out = &b[i];
    SubmitThreadpoolWork(j->token);
    ++active;
  }
  if (active == count && anchor) {
    // All B pictures only read the two references and the future
    // motion map. The next anchor writes a different surface and map.
    // Rotating the primary's pointers cannot affect captured pointers.
    // An indexed file may have changed since inspection. Verify
    // picture kind and span before giving it the fresh motion map.
    anchor->error = m4_header(g, s, src, size, false, g->indexed);
    if (!anchor->error) {
      uint8_t* prior = s->map;
      s->map = g->spare;
      g->spare = prior;
      anchor->error = m4_picture(s, src, size, &anchor->frame);
    }
  }
  for (unsigned i = 0; i < active; ++i)
    WaitForThreadpoolWorkCallbacks(g->jobs[i].token, FALSE);
  // Earlier lanes still need the headers for later B pictures.
  for (unsigned i = 0; i < active; ++i) {
    if (b[i].error) return;
    for (unsigned k = 0; k < i; ++k)
      if (m4_header(g, g->jobs[k].state, g->jobs[i].input, g->jobs[i].size, true, false))
        g->disable = true;
  }
}

// Immutable headers and references permit independent I anchors and any
// intervening B pictures to overlap. Never make one worker wait on another.
// The producer alone owns the queue, dependency edges and surface leases.
enum { M4_WAVE = 8, M4_WAVE_BYTES = 144 * 1024 * 1024 };

struct m4_lane {
  wuffs_mpeg4__decoder* state;
  uint8_t *input, *image, *map;
  size_t size;
  PTP_WORK token;
  HANDLE wake;
  volatile LONG done;
  bool pending, issued, awaiting;
  unsigned holds;  // queued output, last two anchors and outstanding reads
  struct m4_lane *past, *future;
  struct m4_result out;
};

struct m4_wave {
  struct m4_state* s;
  struct m4_lane lanes[M4_WAVE];
  struct m4_lane *order[M4_WAVE], *older, *newer;
  unsigned head, count;
  size_t input_limit;
  HANDLE wake;
  bool indexed;
};

static VOID CALLBACK m4_lane_decode(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  struct m4_lane* j = context;
  size_t size = j->out.frame.bytes;
  j->out.error = wuffs_mpeg4__decoder__picture(j->state,
      wuffs_base__make_slice_u8(j->input, j->size),
      wuffs_base__make_slice_u8(j->image, size),
      wuffs_base__make_slice_u8(j->past ? j->past->image : NULL, j->past ? size : 0),
      wuffs_base__make_slice_u8(j->future ? j->future->image : NULL, j->future ? size : 0),
      wuffs_base__make_slice_u8(j->future ? j->future->map : j->map, (size / 384) * 40)).repr;
  InterlockedExchange(&j->done, 1);
  SetEvent(j->wake);
}

static void m4_lane_finish(struct m4_lane* j) {
  if (j->past) --j->past->holds;
  if (j->future) --j->future->holds;
  j->pending = j->issued = false;
}

static struct m4_lane* m4_idle(struct m4_wave* q) {
  for (unsigned i = 0; i < M4_WAVE; i++)
    if (!q->lanes[i].holds) return &q->lanes[i];
  return NULL;
}

// A manual retry is only needed when errors propagate across several
// dependency edges without any worker completing.
static void m4_dispatch(struct m4_wave* q) {
  for (unsigned i = 0; i < M4_WAVE; i++) {
    struct m4_lane* j = &q->lanes[i];
    if (j->issued && InterlockedCompareExchange(&j->done, 0, 0)) {
      WaitForThreadpoolWorkCallbacks(j->token, FALSE);
      m4_lane_finish(j);
    }
  }
  bool retry;
  do {
    retry = false;
    for (unsigned i = 0; i < M4_WAVE; i++) {
      struct m4_lane* j = &q->lanes[i];
      if (!j->pending || j->issued || (j->past && j->past->pending) ||
          (j->future && j->future->pending)) continue;
      if (j->past) j->out.error = j->past->out.error;
      if (!j->out.error && j->future) j->out.error = j->future->out.error;
      if (j->out.error) {
        m4_lane_finish(j);
        retry = true;
      } else {
        j->issued = true;
        InterlockedExchange(&j->done, 0);
        SubmitThreadpoolWork(j->token);
      }
    }
  } while (retry);
}

static void m4_lane_wait(struct m4_wave* q, struct m4_lane* j) {
  m4_dispatch(q);
  while (j->pending) {
    WaitForSingleObject(q->wake, INFINITE);
    m4_dispatch(q);
  }
}

static uint8_t* m4_lane_move(uint8_t** p) {
  uint8_t* data = *p;
  *p = NULL;
  return data;
}

const char* m4_wave_close(struct m4_wave* q, bool cancel) {
  if (!q) return NULL;
  const char* error = NULL;
  if (q->s && !cancel) {
    if (q->older) m4_lane_wait(q, q->older);
    m4_lane_wait(q, q->newer);
  }
  // No pointer handoff or destruction while any job may still borrow it.
  for (unsigned i = 0; i < M4_WAVE; ++i)
    if (q->lanes[i].issued) WaitForThreadpoolWorkCallbacks(q->lanes[i].token, TRUE);
  if (q->s && !cancel) {
    // A later unsupported packet can return to the ordinary serial path.
    // The pending delayed anchor remains valid across the transfer.
    struct m4_state* s = q->s;
    if (q->older) error = q->older->out.error;
    if (!error) error = q->newer->out.error;
    s->newer = m4_lane_move(&q->newer->image);
    s->map = m4_lane_move(&q->newer->map);
    if (q->older) s->older = m4_lane_move(&q->older->image);
    for (unsigned i = 0; i < M4_WAVE && !s->work; ++i) {
      if (!q->lanes[i].image) continue;
      if (!s->older) s->older = m4_lane_move(&q->lanes[i].image);
      else s->work = m4_lane_move(&q->lanes[i].image);
    }
  }
  for (unsigned i = 0; i < M4_WAVE; ++i) {
    struct m4_lane* j = &q->lanes[i];
    if (j->token) CloseThreadpoolWork(j->token);
    free(j->state);
    free(j->input);
    free(j->image);
    free(j->map);
  }
  if (q->wake) CloseHandle(q->wake);
  free(q);
  return error;
}

struct m4_wave* m4_wave_open(void* decoder, const struct vp9_play_frame* delayed, size_t input_limit) {
  struct m4_state* s = decoder;
  if (!input_limit || input_limit > M4_INPUT_LIMIT) return NULL;
  if (s->visible || s->surface_size < 3 * 1024 * 1024) return NULL;
  if (!s->refs || s->refs > 2 || (delayed && (s->refs != 2 || delayed->i420 != s->newer))) return NULL;
  uint64_t lane = (uint64_t)sizeof__wuffs_mpeg4__decoder() + M4_INPUT_LIMIT +
      s->surface_size + s->map_size;
  if (lane * M4_WAVE + sizeof(struct m4_wave) > M4_WAVE_BYTES) return NULL;
  struct m4_wave* q = calloc(1, sizeof(*q));
  if (!q) return NULL;
  q->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
  q->indexed = !delayed;
  q->input_limit = input_limit;
  for (unsigned i = 0; i < M4_WAVE; i++) {
    struct m4_lane* j = &q->lanes[i];
    j->wake = q->wake;
    j->state = wuffs_mpeg4__decoder__alloc();
    j->input = malloc(q->input_limit);
    if (i >= 3) j->image = malloc(s->surface_size);
    if (i) j->map = malloc(s->map_size);
    j->token = CreateThreadpoolWork(m4_lane_decode, j, NULL);
    if (!j->wake || !j->state || !j->input || (i >= 3 && !j->image) ||
        (i && !j->map) || !j->token) {
      m4_wave_close(q, true);
      return NULL;
    }
  }
  q->s = s;
  q->newer = &q->lanes[0];
  q->newer->holds = 1;
  q->newer->image = m4_lane_move(&s->newer);
  q->newer->map = m4_lane_move(&s->map);
  q->lanes[1].image = m4_lane_move(&s->older);
  q->lanes[2].image = m4_lane_move(&s->work);
  if (s->refs == 2) {
    // Both streaming and a mid-GOP seek may have two live references.
    q->older = &q->lanes[1];
    q->older->holds = 1;
  }
  if (delayed) {
    // Only streaming passes an anchor still owed in display order.
    q->newer->out.frame = *delayed;
    q->newer->awaiting = true;
    ++q->newer->holds;
  }
  return q;
}

const char* m4_wave_decode(struct m4_wave* q, const uint8_t* src, size_t size, bool b,
                           struct vp9_play_frame* f) {
  struct m4_state* s = q->s;
  struct m4_lane* j = m4_idle(q);
  if (!j || !size || size > q->input_limit) return "Invalid MPEG-4 decode window";
  const char* err = q->indexed ? m4_scan(s, src, size)
      : wuffs_mpeg4__decoder__scan_unit(s->decoder,
          wuffs_base__make_slice_u8((uint8_t*)src, size)).repr;
  if (err) return err;
  uint32_t flags = wuffs_mpeg4__decoder__flags(s->decoder);
  uint32_t kind = flags >> M4_TYPE_SHIFT;
  if ((flags & (M4_PICTURE | M4_CODED | M4_PACKED)) != (M4_PICTURE | M4_CODED) ||
      kind > 2 || b != (kind == 2) || (b && !q->older) ||
      wuffs_mpeg4__decoder__get_consumed(s->decoder) != size ||
      wuffs_mpeg4__decoder__get_width(s->decoder) != s->width ||
      wuffs_mpeg4__decoder__get_height(s->decoder) != s->height)
    return "Invalid MPEG-4 Visual picture";
  // Exactly one serial scan follows the coded headers, including time
  // deltas, user data and any replacement layers. The complete Wuffs
  // snapshot contains no borrowed packet or surface.
  memcpy(j->state, s->decoder, sizeof__wuffs_mpeg4__decoder());
  memcpy(j->input, src, size);
  j->size = size;
  j->pending = j->awaiting = true;
  j->holds = 1;
  j->past = b ? q->older : kind ? q->newer : NULL;
  j->future = b ? q->newer : NULL;
  if (j->past) ++j->past->holds;
  if (j->future) ++j->future->holds;
  if (!b) {
    if (q->older) --q->older->holds;
    q->older = q->newer;
    q->newer = j;
    ++j->holds;
    s->refs = 2;
  }
  m4_output(s, j->image, f);
  j->out = (struct m4_result){.frame = *f};
  m4_dispatch(q);
  return NULL;
}

bool m4_wave_order(struct m4_wave* q, const struct vp9_play_frame* f, uint64_t ordinal, int64_t pts) {
  if (q->count == M4_WAVE) return false;
  for (unsigned i = 0; i < M4_WAVE; ++i) {
    struct m4_lane* j = &q->lanes[i];
    if (j->image == f->i420 && j->awaiting) {
      j->awaiting = false;
      j->out.frame.index = ordinal;
      j->out.frame.timestamp_ns = pts;
      q->order[(q->head + q->count++) % M4_WAVE] = j;
      return true;
    }
  }
  return false;
}

bool m4_wave_take(struct m4_wave* q, bool drain, struct m4_result* out) {
  if (!q->count) return false;
  struct m4_lane* j = q->order[q->head];
  m4_dispatch(q);
  if (j->pending && !drain && m4_idle(q)) return false;
  if (j->pending) m4_lane_wait(q, j);
  *out = j->out;
  --j->holds;
  q->head = (q->head + 1) % M4_WAVE;
  --q->count;
  return true;
}

#endif
