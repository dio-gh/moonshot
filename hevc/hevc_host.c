// H.265 single-layer host. Input is presented in decoding order, by access
// unit. Parameter validation, length fields and raw syntax belong to Wuffs.
// Lifetime, storage, output transfer and the wavefront scheduler live here.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "hevc_arch.h"
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__HEVC
#if !defined(H264_HOST_SHARED_WUFFS) && !defined(WUFFS_VIEWER_HEVC) && !defined(HEVC_HOST_SHARED_WUFFS)
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-hevc.c"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include "hevc_host.h"
#include "hevc_internal.h"
#include "hevc_dpb.h"
#include "hevc_tree.h"
#include "hevc_filters.h"
#include "hevc_intra.h"
#include "hevc_inter.h"
#ifdef MOONSHOT_TRACE
#include "../vp9/viewer/moon-trace.h"
#else
// The standalone decoder is built from just the HEVC package.
#define MS_TRACE(name, a, b, c, d) ((void)0)
#endif

#include "hevc_params.inc"
#include "entropy.inc"
#include "hevc_dpb.inc"
#include "hevc_filters.inc"
#include "hevc_intra.inc"
#include "hevc_mc.inc"
#include "hevc_inter.inc"
#include "hevc_residual.inc"
#include "hevc_tree.inc"

enum {
  HV_THREADS = 64, HV_SLOTS = 64, HV_SUBSETS = 4097,
  HV_DIMENSION = 16384, HV_CTB_COUNT = 139264,
  HV_MAX_NAL = 64 * 1024 * 1024
};

typedef struct {
  hevc_frame frame;  // First field, for recovering this storage owner.
  hevc_picture picture;
  uint8_t* storage;
  size_t capacity;
  bool leased, planned;
  unsigned crop_left, crop_top;
#ifdef _WIN32
  hevc_host* owner;
  volatile LONG pins, ready;
  CONDITION_VARIABLE advanced;
#endif
} hv_store;

// Scratch for a bounded, header-only lookahead between access units.
// The cloned decoder and trial DPB never publish changes to the stream.
typedef struct {
  wuffs_hevc__header_decoder header;
  wuffs_hevc__preroll_graph graph;
  hevc_frame frame[64];
  hevc_params params;
  hevc_dpb dpb;
  hevc_refs refs;
} hv_lookahead;

// One CABAC subset in 7.3.8.1. Ranges of tile scan addresses and escaped
// byte positions both exclude their end. Only the last subset of the segment
// may terminate before its address range ends.
typedef struct {
  unsigned start, end;
  size_t offset, limit;
  unsigned left, right, top, wave;
#ifdef _WIN32
  volatile LONG done, waiting;
  CONDITION_VARIABLE advanced;
#endif
} hv_subset;

typedef struct {
  hevc_tree_worker tree;
  hevc_host* host;
#ifdef _WIN32
  HANDLE thread;
  unsigned epoch;
#endif
} hv_worker;

#ifdef _WIN32
// Pictures with known entropy subset boundaries can form a wave across
// frames. Independent tiles in the same picture retain distinct state.
enum { HV_LANES = 16 };
typedef struct hv_segment {
  struct hv_segment* next;
  hevc_params params;
  hevc_refs refs;
  size_t size;
  uint8_t nal[];
} hv_segment;
typedef struct {
  hevc_host* host;
  hv_store* target;
  hevc_tree_worker* worker;
  hevc_tree_worker* columns;
  unsigned extra;
  hv_segment* segment;
  HANDLE thread;
  CONDITION_VARIABLE start;
  int64_t started;
} hv_lane;
#endif
struct hevc_host {
  hevc_dpb dpb;
  wuffs_hevc__header_decoder* header;
  wuffs_hevc__framer framer;
  hevc_params params, first;
  hevc_refs refs;
  hv_store store[HV_SLOTS];
  unsigned slots;
  uint64_t allocated;
  hv_store* current;
  hevc_sei_hook sei;
  void* sei_context;
  int64_t pts, started;
  uint64_t tag;
  uint64_t preroll;
  bool metadata_only;
  bool single_picture;
  hevc_frame* preview;
  hv_lookahead* ahead;
  uint64_t plan_first, discard;
  bool unit, picture, skip, hidden, eos, sealed, drained;
  char type;
  const char* error;

  // Per-picture tile-scan ordinal to raster address conversion and saved
  // contexts from column two in each WPP row (9.3.2.1, 9.3.2.4).
  uint32_t* order;
  unsigned order_capacity, ctu_count, next, slice;
  he_contexts* wave;
  unsigned wave_capacity;
  he_contexts dependent, incoming_dependent;
  int qp, incoming_qp;

  // The source is borrowed only while all participating workers are
  // inside hv_dispatch. All shared input except the CTU output is immutable.
  const uint8_t* nal;
  size_t nal_size;
  hv_subset jobs[HV_SUBSETS];
  unsigned job_count, next_job;
  bool (*task)(void*, unsigned, unsigned);
  void* task_arg;
  const char* fault;
  hv_worker* workers;
  unsigned threads;
#ifdef _WIN32
  SRWLOCK lock;
  CONDITION_VARIABLE changed, idle, work;
  hv_lane lane[HV_LANES];
  unsigned lanes, limit, busy;
  const char* frame_fault;
  hv_segment *pending, *pending_tail;
  unsigned pending_count;
  size_t pending_size;
  bool cancel, stop, handed_off, low_priority;
  unsigned running, started_workers, epoch;
#endif
};

static int64_t hv_clock(void) {
#ifdef _WIN32
  LARGE_INTEGER f, t;
  if (!QueryPerformanceFrequency(&f) || !QueryPerformanceCounter(&t) || f.QuadPart <= 0) {
    return 0;
  }
  return (t.QuadPart / f.QuadPart) * INT64_C(1000000000) +
         (t.QuadPart % f.QuadPart) * INT64_C(1000000000) / f.QuadPart;
#else
  struct timespec t;
  return clock_gettime(CLOCK_MONOTONIC, &t) ? 0 :
         (int64_t)t.tv_sec * INT64_C(1000000000) + t.tv_nsec;
#endif
}

// Pack just the visible samples. Keep one-byte components consecutive,
// so an ordinary 8-bit picture can be consumed without another repack.
// The range is expressed in fully filtered luma rows of the coded picture.
static void hv_pack8(hv_store* s, unsigned first, unsigned end) {
  const hevc_frame* f = &s->frame;
  const hevc_picture* pic = &s->picture;
  if (first < s->crop_top) first = s->crop_top;
  if (end > s->crop_top + pic->height) end = s->crop_top + pic->height;
  if (end <= first) return;
  for (unsigned c = 0; c < 3; ++c) {
    const hevc_plane* src = &f->plane[c];
    if (src->depth != 8) continue;
    unsigned sy = c && f->chroma_format < 2;
    unsigned sx = c && f->chroma_format < 3;
    unsigned width = pic->width >> sx;
    for (unsigned y = first >> sy; y < (end >> sy); ++y) {
      const uint16_t* a = src->data + (size_t)y * src->stride + (s->crop_left >> sx);
      uint8_t* b = (uint8_t*)pic->plane[c] + (size_t)(y - (s->crop_top >> sy)) * width;
      for (unsigned x = 0; x < width; ++x) {
        b[x] = (uint8_t)a[x];
      }
    }
  }
}

static bool hv_pack_task(void* arg, unsigned i, unsigned n) {
  hv_store* s = (hv_store*)arg;
  unsigned height = s->frame.height;
  hv_pack8(s, i * height / n, (i + 1) * height / n);
  return true;
}

#ifdef _WIN32
// Acquire/release synchronization for the row wave across *pictures*.
// Every edge goes to an earlier AU in decoding order. Reading collocated
// vectors and preparing interpolation halos both wait for the corresponding
// completed filtered rows. No independent picture callback can outlive
// the final pin on its storage.
static LONG hv_load(volatile LONG* value) {
#if defined(__clang__) || defined(__GNUC__)
  return __atomic_load_n(value, __ATOMIC_ACQUIRE);
#else
  return InterlockedCompareExchange(value, 0, 0);
#endif
}

static bool hv_await(const hevc_frame* ref, unsigned row) {
  hv_store* s = (hv_store*)ref->progress;
  if (row >= ref->height) {
    row = ref->height - 1;
  }
  if (hv_load(&s->ready) > (LONG)row) {
    return true;
  }
  hevc_host* h = s->owner;
  AcquireSRWLockExclusive(&h->lock);
  while (hv_load(&s->ready) <= (LONG)row && !h->frame_fault && !h->cancel) {
    MS_TRACE(HEVC_REF_WAIT, ref->tag, row, hv_load(&s->ready), ref->height);
    SleepConditionVariableSRW(&s->advanced, &h->lock, INFINITE, 0);
    MS_TRACE(HEVC_REF_WAKE, ref->tag, row, hv_load(&s->ready), h->frame_fault != NULL);
  }
  bool result = !h->frame_fault && !h->cancel;
  ReleaseSRWLockExclusive(&h->lock);
  return result;
}

static void hv_drop_segments(hv_segment* seg) {
  while (seg) {
    hv_segment* next = seg->next;
    free(seg);
    seg = next;
  }
}

static void hv_pin_refs(hv_lane* lane, bool add) {
  for (hv_segment* seg = lane->segment; seg; seg = seg->next) {
    for (unsigned l = 0; l < 2; ++l) {
      for (unsigned j = 0; j < seg->refs.count[l]; ++j) {
        hv_store* s = (hv_store*)seg->refs.list[l][j];
        if (add) {
          InterlockedIncrement(&s->pins);
        } else {
          InterlockedDecrement(&s->pins);
        }
      }
    }
  }
}

static bool hv_entry(hevc_tree_worker* w, const hv_segment* seg, unsigned i,
                     const he_contexts* prev) {
  const hevc_params* p = &seg->params;
  if (i > p->num_entry_points || p->slice_data_byte >= seg->size) {
    return false;
  }
  size_t available = seg->size - p->slice_data_byte;
  size_t begin = i ? p->entry_offset[i - 1] : 0;
  size_t end = i < p->num_entry_points ? p->entry_offset[i] : available;
  if (begin >= end || end > available) {
    return false;
  }
  w->qprev = p->slice_qp;
  return he_entropy_start(&w->entropy, seg->nal, seg->size, begin + p->slice_data_byte,
                          end + p->slice_data_byte, p->slice_type, p->slice_qp,
                          p->cabac_init_flag != 0, prev);
}

// Independent entropy subsets can be interleaved by CTU row instead of
// finishing a whole tile at a time. Interleave only across tiles (whose
// prediction and CABAC contexts are independent), never within a subset.
// This publishes filtered rows to the next picture without waiting for
// the last tile. Full-width WPP pictures can also use this schedule. Each
// new row then inherits the saved probabilities from CTB 1 of the previous
// row, provided that CTB exists (9.3.2.1, 9.3.2.4).
static const char* hv_run_frame(hv_lane* lane, he_filter_stream* process) {
  hevc_host* h = lane->host;
  hv_store* s = lane->target;
  hevc_frame* f = &s->frame;
  const hevc_params* p = &lane->segment->params;
  unsigned nx = p->tiles_enabled ? p->num_tile_columns : 1;
  unsigned ny = p->tiles_enabled ? p->num_tile_rows : 1;
  if (!process) {
    return "HEVC frame initialization";
  }
  if (lane->extra < nx - 1) {
    free(lane->columns);
    lane->extra = 0;
    lane->columns = calloc(nx - 1, sizeof *lane->columns);
    if (!lane->columns) {
      return "HEVC tile worker allocation";
    }
    for (unsigned j = 0; j < nx - 1; ++j) {
      if (hevc_tree_init(&lane->columns[j])) {
        return "HEVC tile worker initialization";
      }
    }
    lane->extra = nx - 1;
  }
  he_contexts wave;
  hv_segment* next = lane->segment;
  unsigned y = 0, packed = 0;
  for (unsigned ty = 0; ty < ny; ++ty) {
    unsigned bottom = p->tiles_enabled ? y + p->row_height[ty] : f->ctu_rows;
    hv_segment* column[20];
    for (unsigned j = 0; j < nx; ++j) {
      column[j] = next;
      if (p->tiles_enabled && lane->segment->next) {
        if (!next) {
          return "HEVC missing tile segment";
        }
        next = next->next;
      }
    }
    for (unsigned top = y; y < bottom; ++y) {
      unsigned x = 0;
      for (unsigned tx = 0; tx < nx; ++tx) {
        hevc_tree_worker* w = tx ? &lane->columns[tx - 1] : lane->worker;
        unsigned right = p->tiles_enabled ? x + p->column_width[tx] : f->ctu_stride;
        unsigned tile = ty * nx + tx;
        bool tiled_nal = p->tiles_enabled && !lane->segment->next;
        if (p->wpp && !hv_entry(w, column[tx], y, y && right > 1 ? &wave : NULL)) {
          return "HEVC row initialization";
        }
        if (p->tiles_enabled && y == top && !hv_entry(w, column[tx], tiled_nal ? tile : 0, NULL)) {
          return "HEVC tile initialization";
        }
        for (; x < right; ++x) {
          unsigned address = y * f->ctu_stride + x;
          if (!p->wpp && !p->tiles_enabled && next && address == next->params.slice_address) {
            if (!hv_entry(w, next, 0, NULL)) {
              return "HEVC slice initialization";
            }
            column[0] = next;
            next = next->next;
          }
          hv_segment* seg = column[tx];
          f->refs = &seg->refs;
          const char* err = hevc_tree_decode(w, f, &seg->params, x, y);
          if (err) {
            return err;
          }
          bool subset_end, slice_end;
          if (p->wpp) {
            if (x == 1 && !he_entropy_save(&w->entropy, &wave)) {
              return "HEVC row contexts";
            }
            subset_end = x + 1 == right;
            slice_end = subset_end && y + 1 == bottom;
          } else if (p->tiles_enabled) {
            subset_end = x + 1 == right && y + 1 == bottom;
            slice_end = subset_end && (!tiled_nal || tile + 1 == nx * ny);
          } else {
            subset_end = slice_end = address + 1 ==
                (next ? next->params.slice_address : f->ctu_stride * f->ctu_rows);
          }
          bool end = he_terminate(&w->entropy) != 0;
          if (he_fail(&w->entropy) || end != slice_end ||
              (subset_end && !he_entropy_finish(&w->entropy, slice_end))) {
            return "HEVC frame termination";
          }
        }
      }
      unsigned rows = 0;
      if (!he_filters_push(process, y, &rows) || rows > f->height) {
        return "HEVC row filter";
      }
      if (p->pic_output_flag && (p->luma_depth == 8 || p->chroma_depth == 8)) {
        hv_pack8(s, packed, rows);
        packed = rows;
      }
      AcquireSRWLockExclusive(&h->lock);
      bool stop = h->frame_fault || h->cancel;
      if (rows && rows < f->height) {
        InterlockedExchange(&s->ready, (LONG)rows);
        WakeAllConditionVariable(&s->advanced);
      }
      ReleaseSRWLockExclusive(&h->lock);
      if (stop) {
        return "HEVC frame cancelled";
      }
    }
  }
  if (!he_filters_finish(process)) {
    return "HEVC frame finish";
  }
  if (p->pic_output_flag && (p->luma_depth == 8 || p->chroma_depth == 8)) {
    hv_pack8(s, packed, f->height);
  }
  // Errors in a referenced AU must propagate even when this frame's last
  // motion vector only sampled the top of the reference.
  for (hv_segment* seg = lane->segment; seg; seg = seg->next) {
    for (unsigned l = 0; l < 2; ++l) {
      for (unsigned j = 0; j < seg->refs.count[l]; ++j) {
        const hevc_frame* ref = seg->refs.list[l][j];
        if (!hevc_await_rows(ref, ref->height - 1)) {
          return "HEVC invalid prediction source";
        }
      }
    }
  }
  return NULL;
}

static void hv_wake_all(hevc_host* h) {
  for (unsigned i = 0; i < h->lanes; ++i) {
    hv_lane* w = &h->lane[i];
    if (w->target) {
      WakeAllConditionVariable(&w->target->advanced);
    }
  }
  WakeAllConditionVariable(&h->idle);
}

static DWORD WINAPI hv_frame_loop(void* arg) {
  hv_lane* lane = (hv_lane*)arg;
  hevc_host* h = lane->host;
  if (h->low_priority) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
  AcquireSRWLockExclusive(&h->lock);
  for (;;) {
    while (!h->stop && !lane->target) {
      SleepConditionVariableSRW(&lane->start, &h->lock, INFINITE, 0);
    }
    if (h->stop) {
      break;
    }
    hv_store* s = lane->target;
    ReleaseSRWLockExclusive(&h->lock);
    MS_TRACE(HEVC_LANE, s->frame.tag, lane - h->lane, s->frame.poc, s->frame.ctu_rows);
    he_filter_stream* process = he_filters_begin(&s->frame, &lane->segment->params);
    const char* err = hv_run_frame(lane, process);
    he_filters_destroy(process);
    int64_t now = hv_clock();
    s->frame.refs = NULL;
    s->picture.decode_ns = now - lane->started;
    s->picture.submit_ns = now - s->picture.submit_ns;
    MS_TRACE(HEVC_LANE_END, s->frame.tag, s->picture.decode_ns, s->picture.submit_ns, err != NULL);
    AcquireSRWLockExclusive(&h->lock);
    if (!h->frame_fault && err) {
      h->frame_fault = err;
      hv_wake_all(h);
    }
    InterlockedExchange(&s->ready, err ? -1 : (LONG)s->frame.height);
    WakeAllConditionVariable(&s->advanced);
    hv_pin_refs(lane, false);
    hv_segment* old = lane->segment;
    lane->segment = NULL;
    lane->target = NULL;
    --h->busy;
    InterlockedDecrement(&s->pins);
    WakeAllConditionVariable(&h->idle);
    ReleaseSRWLockExclusive(&h->lock);
    hv_drop_segments(old);
    AcquireSRWLockExclusive(&h->lock);
  }
  ReleaseSRWLockExclusive(&h->lock);
  return 0;
}

// Never wait with the scheduling lock held by a worker that needs it.
static const char* hv_join(hevc_host* h, bool cancel) {
  AcquireSRWLockExclusive(&h->lock);
  MS_TRACE(HEVC_JOIN, h->tag, cancel, h->lanes, h->busy);
  if (cancel) {
    h->cancel = true;
    hv_wake_all(h);
  }
  while (h->busy) {
    SleepConditionVariableSRW(&h->idle, &h->lock, INFINITE, 0);
  }
  const char* err = h->frame_fault;
  if (cancel) {
    h->cancel = false;
    h->frame_fault = NULL;
    hv_drop_segments(h->pending);
    h->pending = NULL;
  }
  MS_TRACE(HEVC_JOIN_END, h->tag, cancel, h->lanes, err != NULL);
  ReleaseSRWLockExclusive(&h->lock);
  return err;
}

static const char* hv_submit(hevc_host* h) {
  AcquireSRWLockExclusive(&h->lock);
  while (h->busy >= h->limit && !h->frame_fault) {
    MS_TRACE(HEVC_SUBMIT_WAIT, h->tag, h->busy, h->limit, h->dpb.queue_size);
    SleepConditionVariableSRW(&h->idle, &h->lock, INFINITE, 0);
  }
  const char* err = h->frame_fault;
  if (err) {
    ReleaseSRWLockExclusive(&h->lock);
    return err;
  }
  unsigned i = 0;
  while (i < h->lanes && h->lane[i].target) {
    ++i;
  }
  hv_lane* lane = &h->lane[i];
  if (i == h->lanes) {
    lane->host = h;
    lane->worker = &h->workers[i].tree;
    InitializeConditionVariable(&lane->start);
    lane->thread = CreateThread(NULL, 0, hv_frame_loop, lane, 0, NULL);
    if (!lane->thread) {
      ReleaseSRWLockExclusive(&h->lock);
      return "HEVC frame worker allocation";
    }
    ++h->lanes;
  }
  hv_store* s = h->current;
  lane->target = s;
  lane->started = h->started;
  lane->segment = h->pending;
  hv_pin_refs(lane, true);
  InterlockedIncrement(&s->pins);
  InitializeConditionVariable(&s->advanced);
  s->owner = h;
  s->picture.submit_ns = hv_clock();
  s->frame.refs = &lane->segment->refs;
  s->frame.progress = s;
  s->frame.wait_row = hv_await;
  InterlockedExchange(&s->ready, 0);
  h->pending = NULL;
  ++h->busy;
  MS_TRACE(HEVC_SUBMIT, h->tag, i, h->busy, h->limit);
  WakeConditionVariable(&lane->start);
  ReleaseSRWLockExclusive(&h->lock);
  return NULL;
}
#endif

static bool hv_dimensions(const hevc_params* p) {
  // A.4.2, profile-independent implementation limits. Extra padding up
  // to a full CTB is allocated separately from the visible crop.
  return p->coded_width && p->coded_height && p->width && p->height &&
         p->coded_width <= HV_DIMENSION && p->coded_height <= HV_DIMENSION &&
         p->coded_width * p->coded_height <= 35651584 &&
         p->crop_left <= p->coded_width && p->width <= p->coded_width - p->crop_left &&
         p->crop_top <= p->coded_height && p->height <= p->coded_height - p->crop_top &&
         p->ctb_log2 >= 4 && p->ctb_log2 <= 6 &&
         p->min_cb_log2 >= 3 && p->min_cb_log2 <= p->ctb_log2 &&
         p->min_tb_log2 >= 2 && p->min_tb_log2 <= p->max_tb_log2 &&
         p->max_tb_log2 <= 5 && p->max_tb_log2 <= p->ctb_log2 &&
         p->chroma <= 3 && p->luma_depth >= 8 && p->luma_depth <= 14 &&
         (!p->chroma || (p->chroma_depth >= 8 && p->chroma_depth <= 14));
}

static bool hv_available(const hevc_host* h, const hv_store* s) {
#ifdef _WIN32
  if (hv_load((volatile LONG*)&s->pins)) {
    return false;
  }
#endif
  return !s->leased && !hevc_dpb_in_use(&h->dpb, &s->frame);
}

static void hv_discard(hevc_host* h, hv_store* s) {
  h->allocated -= s->capacity;
  free(s->storage);
  memset(s, 0, sizeof *s);
}

// Buffer sizes and address calculations are bounded by hv_dimensions,
// HV_CTB_COUNT and one contiguous allocation. Keep all reference samples
// in native 16-bit cells. Pack bytes only when a consumer takes an 8-bit
// output plane. A monochrome picture has no coded chroma, but callers may
// still use the two neutral 4:2:0 display planes.
static const char* hv_reserve(hevc_host* h, const hevc_params* p) {
  if (!hv_dimensions(p)) {
    return "unsupported HEVC dimensions";
  }
  unsigned cb = 1u << p->ctb_log2;
  unsigned cols = (p->coded_width + cb - 1) / cb;
  unsigned rows = (p->coded_height + cb - 1) / cb;
  unsigned pw = cols * cb, ph = rows * cb;
  unsigned sx = p->chroma < 3, sy = p->chroma < 2;
  unsigned count = cols * rows;
  if (count > HV_CTB_COUNT ||
      ((p->coded_width | p->width | p->crop_left) & sx && p->chroma) ||
      ((p->coded_height | p->height | p->crop_top) & sy && p->chroma)) {
    return "unsupported HEVC grid or chroma alignment";
  }
  uint64_t map_bytes = (uint64_t)count * sizeof(hevc_ctu) +
                       (uint64_t)(pw / 4) * (ph / 4) * sizeof(hevc_block);
  map_bytes = (map_bytes + 63) & ~UINT64_C(63);
  uint64_t needed = map_bytes + 63, planes = 0;
  for (unsigned c = 0; c < 3; ++c) {
    unsigned depth = (c && p->chroma) ? p->chroma_depth : p->luma_depth;
    unsigned cells = (pw >> (c ? sx : 0)) * (ph >> (c ? sy : 0));
    planes += (uint64_t)cells * 2u;
    needed += (uint64_t)cells * (2u + (depth == 8));
  }
  const uint64_t budget = UINT64_C(3) << 30;
  if (needed > budget || needed > SIZE_MAX) {
    return "HEVC picture too large";
  }
#ifdef _WIN32
  // Restrict speculative work before reserving storage. The active DPB
  // and any display leases have priority. Allow up to two extra stores per
  // lane for pending output and references pinned beyond the DPB lifetime.
  unsigned room = (unsigned)(budget / needed);
  if (room > h->slots) {
    room = h->slots;
  }
  unsigned reserved = p->max_dec_pic_buffering;
  for (unsigned i = 0; i < h->slots; ++i) {
    reserved += h->store[i].leased ? 1u : 0u;
  }
  unsigned parallel = room > reserved + 1 ? (room - reserved) / 2 : 1;
  h->limit = h->threads < HV_LANES ? h->threads : HV_LANES;
  if (parallel < h->limit) {
    h->limit = parallel;
  }
#endif
  hv_store* s = NULL;
  for (unsigned i = 0; i < h->slots; ++i) {
    hv_store* x = &h->store[i];
    if (hv_available(h, x)) {
      s = x;
      if (x->capacity >= needed) {
        break;
      }
    }
  }
#ifdef _WIN32
  if ((!s || (s->capacity < needed && h->allocated + needed > budget)) && h->lanes) {
    const char* err = hv_join(h, false);
    if (err) {
      return err;
    }
    for (unsigned i = 0; !s && i < h->slots; ++i) {
      if (hv_available(h, &h->store[i])) {
        s = &h->store[i];
      }
    }
  }
#endif
  if (!s) {
    return "HEVC output pool exhausted";
  }
  if (s->capacity < needed) {
    hv_discard(h, s);
    for (unsigned i = 0; h->allocated + needed > budget && i < h->slots; ++i) {
      hv_store* x = &h->store[i];
      if (hv_available(h, x)) {
        hv_discard(h, x);
      }
    }
    if (h->allocated + needed > budget) {
      return "HEVC frame storage limit";
    }
    MS_TRACE(HEVC_ALLOC, h->tag, needed, h->allocated, s - h->store);
    s->storage = malloc((size_t)needed);
    if (!s->storage) {
      return "HEVC frame allocation";
    }
    s->capacity = (size_t)needed;
    h->allocated += needed;
  }
  hevc_frame* f = &s->frame;
  s->planned = false;
  memset(f, 0, sizeof *f);
  f->pts = h->pts;
  f->tag = h->tag;
  f->poc = h->dpb.poc;
  f->width = p->coded_width;
  f->height = p->coded_height;
  f->chroma_format = p->chroma;
  f->ctb_log2 = p->ctb_log2;
  f->block_stride = pw / 4;
  f->block_rows = ph / 4;
  f->ctu_stride = cols;
  f->ctu_rows = rows;
  uintptr_t align = (0u - (uintptr_t)s->storage) & 63;
  uint8_t* mem = s->storage + align;
  // het_unit writes the complete 4x4 map of each coding unit (including
  // PCM and skip) before prediction. Neighbour access is restricted to
  // this CU or earlier ones, filters to the finished coded picture. Leave
  // that first touch to the decoding workers. Only CTUs need defaults.
  memset(mem, 0, (size_t)count * sizeof(hevc_ctu));
  f->ctu = (hevc_ctu*)mem;
  f->block = (hevc_block*)(mem + count * sizeof(hevc_ctu));
  mem += map_bytes;
  uint8_t* packed = mem + planes;
  s->crop_left = p->crop_left;
  s->crop_top = p->crop_top;
  hevc_picture* pic = &s->picture;
  memset(pic, 0, sizeof *pic);
  pic->width = p->width;
  pic->height = p->height;
  pic->poc = f->poc;
  pic->pts = f->pts;
  pic->tag = f->tag;
  pic->handle = (unsigned)(s - h->store);
  pic->bit_depth = p->luma_depth;
  pic->chroma_bit_depth = p->chroma ? p->chroma_depth : p->luma_depth;
  pic->chroma_format = p->chroma;
  pic->matrix = p->matrix;
  pic->primaries = p->primaries;
  pic->transfer = p->transfer;
  pic->sar_width = p->sar_width;
  pic->sar_height = p->sar_height;
  pic->full_range = p->full_range != 0;
  pic->range_present = p->range_present != 0;
  pic->idr = p->nal_type == 19 || p->nal_type == 20;
  pic->irap = p->nal_type >= 16 && p->nal_type <= 23;
  for (unsigned c = 0; c < 3; ++c) {
    unsigned x = c ? sx : 0, y = c ? sy : 0;
    unsigned depth = c ? pic->chroma_bit_depth : pic->bit_depth;
    unsigned stride = pw >> x;
    unsigned cells = stride * (ph >> y);
    uint16_t* data = (uint16_t*)mem;
    mem += 2u * cells;
    bool neutral = c && !p->chroma;
    if (neutral) {
      if (depth > 8) {
        for (unsigned j = 0; j < cells; ++j) {
          data[j] = (uint16_t)(1u << (depth - 1));
        }
      }
    } else {
      hevc_plane* plane = &f->plane[c];
      plane->data = data;
      plane->stride = stride;
      plane->width = f->width >> x;
      plane->height = f->height >> y;
      plane->depth = depth;
    }
    unsigned offset = (p->crop_top >> y) * stride + (p->crop_left >> x);
    if (depth == 8) {
      unsigned width = (p->width + x) >> x;
      unsigned height = (p->height + y) >> y;
      if (neutral) {
        memset(packed, 128, (size_t)width * height);
      }
      pic->stride[c] = width;
      pic->plane[c] = packed;
      packed += (size_t)width * height;
    } else {
      pic->stride[c] = 2u * stride;
      pic->plane[c] = (const uint8_t*)(data + offset);
    }
  }
  h->current = s;
  h->ctu_count = count;
  h->next = 0;
  return NULL;
}

// Construct CtbAddrTsToRs, TileId and the rectangular entry-point domains
// of sections 6.5.1 and 7.4.7.1. Layout is fixed for the picture. Verify the
// sums before indexing the maps, including dimensions inferred for the last
// tile in each direction.
static const char* hv_grid(hevc_host* h, const hevc_params* p) {
  hevc_frame* f = &h->current->frame;
  unsigned nx = p->tiles_enabled ? p->num_tile_columns : 1;
  unsigned ny = p->tiles_enabled ? p->num_tile_rows : 1;
  if (!nx || !ny || nx > 20 || ny > 22 || nx > f->ctu_stride || ny > f->ctu_rows) {
    return "invalid HEVC tile grid";
  }
  if (h->order_capacity < h->ctu_count) {
    uint32_t* order = realloc(h->order, h->ctu_count * sizeof *order);
    if (!order) {
      return "HEVC tile order allocation";
    }
    h->order = order;
    h->order_capacity = h->ctu_count;
  }
  if (p->wpp && h->wave_capacity < nx * f->ctu_rows) {
    he_contexts* wave = realloc(h->wave, nx * f->ctu_rows * sizeof *wave);
    if (!wave) {
      return "HEVC wavefront allocation";
    }
    h->wave = wave;
    h->wave_capacity = nx * f->ctu_rows;
  }
  unsigned k = 0, top = 0;
  for (unsigned j = 0; j < ny; ++j) {
    unsigned height = p->tiles_enabled ? p->row_height[j] : f->ctu_rows;
    if (!height || height > f->ctu_rows - top) {
      return "invalid HEVC tile height";
    }
    unsigned left = 0;
    for (unsigned i = 0; i < nx; ++i) {
      unsigned width = p->tiles_enabled ? p->column_width[i] : f->ctu_stride;
      if (!width || width > f->ctu_stride - left) {
        return "invalid HEVC tile width";
      }
      for (unsigned y = top; y < top + height; ++y) {
        for (unsigned x = left; x < left + width; ++x) {
          unsigned rs = y * f->ctu_stride + x;
          f->ctu[rs].tile = j * nx + i;
          f->ctu[rs].slice = UINT32_MAX;
          h->order[k++] = rs;
        }
      }
      left += width;
    }
    if (left != f->ctu_stride) {
      return "short HEVC tile row";
    }
    top += height;
  }
  return k == h->ctu_count ? NULL : "short HEVC tile map";
}

static const char* hv_plan(hevc_host* h, const hevc_params* p) {
  hevc_frame* f = &h->current->frame;
  if (h->next >= h->ctu_count || p->slice_address != h->order[h->next] ||
      p->num_entry_points >= HV_SUBSETS || p->slice_data_byte >= h->nal_size) {
    return "invalid HEVC slice segment";
  }
  if (!p->dependent_slice) {
    h->slice = p->slice_address;
  }
  unsigned nx = p->tiles_enabled ? p->num_tile_columns : 1;
  h->job_count = p->num_entry_points + 1;
  // The final subset may be an independent tile and finish before
  // the first subset consumes the previous segment's saved state.
  if (p->dependent_slice) {
    h->incoming_dependent = h->dependent;
    h->incoming_qp = h->qp;
  }
  unsigned begin = h->next;
  size_t offset = p->slice_data_byte;
  for (unsigned i = 0; i < h->job_count; ++i) {
    hv_subset* job = &h->jobs[i];
    if (begin >= h->ctu_count) {
      return "excess HEVC entry point";
    }
    unsigned rs = h->order[begin], x = rs % f->ctu_stride, y = rs / f->ctu_stride;
    unsigned tile = f->ctu[rs].tile, tx = tile % nx, ty = tile / nx;
    unsigned left = 0, top = 0;
    for (unsigned col = 0; col < tx; ++col) {
      left += p->column_width[col];
    }
    for (unsigned row = 0; row < ty; ++row) {
      top += p->row_height[row];
    }
    unsigned width = p->tiles_enabled ? p->column_width[tx] : f->ctu_stride;
    unsigned height = p->tiles_enabled ? p->row_height[ty] : f->ctu_rows;
    job->left = left;
    job->right = left + width;
    job->top = top;
    job->wave = tx * f->ctu_rows + y;
    job->start = begin;
    job->end = begin + job->right - x;
    if (!p->wpp) {
      job->end += width * (top + height - y - 1);
    }
    job->offset = offset;
    job->limit = h->nal_size;
#ifdef _WIN32
    job->done = (LONG)begin;
    job->waiting = 0;
    InitializeConditionVariable(&job->advanced);
#endif
    if (i < p->num_entry_points) {
      if (p->entry_offset[i] >= h->nal_size - p->slice_data_byte) {
        return "HEVC entry point outside slice";
      }
      job->limit = p->slice_data_byte + p->entry_offset[i];
    }
    if (job->limit <= offset || job->end > h->ctu_count) {
      return "invalid HEVC entry range";
    }
    // A prior segment may have ended in this row. Stamp the current
    // slice ID before workers inspect neighbor availability.
    for (; begin < job->end; ++begin) {
      f->ctu[h->order[begin]].slice = h->slice;
    }
    offset = job->limit;
  }
  return NULL;
}

#ifdef _WIN32
// Synchronization publishes the reconstructed samples and syntax maps,
// including the saved probability state, before permitting a lower row
// to use them. A failed worker wakes every dependency waiter.
static bool hv_ready_above(hevc_host* h, hv_subset* upper, unsigned rs) {
  unsigned done = (unsigned)hv_load(&upper->done);
  return done >= upper->end || h->order[done] > rs;
}

static bool hv_wait_above(hevc_host* h, hv_subset* upper, unsigned rs) {
  if (hv_ready_above(h, upper, rs)) {
    return true;
  }
  // Exactly one row can depend on this row. Only notify that consumer.
  // The registration followed by a second readiness check under the
  // lock closes the race with a publisher that saw no registered waiter.
  AcquireSRWLockExclusive(&h->lock);
  InterlockedExchange(&upper->waiting, 1);
  while (!h->fault && !hv_ready_above(h, upper, rs)) {
    SleepConditionVariableSRW(&upper->advanced, &h->lock, INFINITE, 0);
  }
  InterlockedExchange(&upper->waiting, 0);
  bool ok = !h->fault;
  ReleaseSRWLockExclusive(&h->lock);
  return ok;
}
#endif

static const char* hv_subset_decode(hevc_host* h, hevc_tree_worker* w, unsigned i) {
  const hevc_params* p = &h->params;
  hv_subset* job = &h->jobs[i];
  hevc_frame* f = &h->current->frame;
  unsigned stride = f->ctu_stride;
  bool last = i + 1 == h->job_count;
  he_entropy* e = &w->entropy;
  for (unsigned k = job->start; k < job->end; ++k) {
    unsigned rs = h->order[k], x = rs % stride, y = rs / stride;
#ifdef _WIN32
    if (h->threads > 1 && p->wpp && y > job->top && i > 0) {
      unsigned t = rs - stride + (x + 1 < job->right ? 1 : 0);
      if (!hv_wait_above(h, job - 1, t)) {
        return "HEVC upper row aborted";
      }
    }
#endif
    // 9.3.2.1: tile starts precede row synchronization, which in turn
    // precedes dependent-slice inheritance. T is the upper-right CTB.
    if (k == job->start) {
      const he_contexts* prev = NULL;
      w->qprev = p->slice_qp;
      if (x == job->left && y == job->top) {
        // Fresh tile.
      } else if (p->wpp && x == job->left) {
        if (x + 1 < job->right && f->ctu[rs - stride + 1].slice == h->slice) {
          prev = &h->wave[job->wave - 1];
        }
      } else if (p->dependent_slice && i == 0) {
        prev = &h->incoming_dependent;
        w->qprev = h->incoming_qp;
      }
      if (!he_entropy_start(e, h->nal, h->nal_size, job->offset, job->limit, p->slice_type,
                            p->slice_qp, p->cabac_init_flag != 0, prev)) {
        return "HEVC entropy start";
      }
    }
    const char* err = hevc_tree_decode(w, f, p, x, y);
    if (err) {
      return err;
    }
    if (p->wpp && x == job->left + 1 && !he_entropy_save(e, &h->wave[job->wave])) {
      return "HEVC probability save";
    }
    bool end = he_terminate(e) != 0;
    if (he_fail(e)) {
      return "HEVC entropy termination";
    }
    if (end) {
      if (!last || !he_entropy_save(e, &h->dependent) || !he_entropy_finish(e, true)) {
        return "HEVC slice alignment";
      }
      h->qp = w->qprev;
      h->next = k + 1;
      return NULL;
    }
    if (k + 1 == job->end && (last || !he_entropy_finish(e, false))) {
      return last ? "missing HEVC slice termination" : "HEVC subset alignment";
    }
#ifdef _WIN32
    if (h->threads > 1 && p->wpp && !last) {
      InterlockedExchange(&job->done, (LONG)(k + 1));
      if (hv_load(&job->waiting)) {
        AcquireSRWLockExclusive(&h->lock);
        WakeConditionVariable(&job->advanced);
        ReleaseSRWLockExclusive(&h->lock);
      }
    }
#endif
  }
  return NULL;
}

static const char* hv_run_job(hevc_host* h, hevc_tree_worker* w, unsigned i) {
  if (h->task) {
    return h->task(h->task_arg, i, h->job_count) ? NULL : "HEVC parallel filter";
  }
  return hv_subset_decode(h, w, i);
}

#ifdef _WIN32
static void hv_work(hevc_host* h, hevc_tree_worker* w) {
  for (;;) {
    AcquireSRWLockExclusive(&h->lock);
    if (h->fault || h->next_job == h->job_count) {
      ReleaseSRWLockExclusive(&h->lock);
      return;
    }
    unsigned i = h->next_job++;
    ReleaseSRWLockExclusive(&h->lock);
    const char* error = hv_run_job(h, w, i);
    if (error) {
      AcquireSRWLockExclusive(&h->lock);
      if (!h->fault) {
        h->fault = error;
      }
      if (!h->task) {
        for (unsigned j = 0; j < h->job_count; ++j) {
          WakeAllConditionVariable(&h->jobs[j].advanced);
        }
      }
      ReleaseSRWLockExclusive(&h->lock);
      return;
    }
  }
}

static DWORD WINAPI hv_worker_loop(void* arg) {
  hv_worker* w = (hv_worker*)arg;
  hevc_host* h = w->host;
  if (h->low_priority) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
  AcquireSRWLockExclusive(&h->lock);
  for (;;) {
    while (!h->stop && w->epoch == h->epoch) {
      SleepConditionVariableSRW(&h->work, &h->lock, INFINITE, 0);
    }
    if (h->stop) {
      break;
    }
    w->epoch = h->epoch;
    ReleaseSRWLockExclusive(&h->lock);
    hv_work(h, &w->tree);
    AcquireSRWLockExclusive(&h->lock);
    if (!--h->running) {
      WakeConditionVariable(&h->idle);
    }
  }
  ReleaseSRWLockExclusive(&h->lock);
  return 0;
}
#endif

static const char* hv_dispatch(hevc_host* h) {
#ifdef _WIN32
  if (h->threads > 1 && h->job_count > 1) {
    AcquireSRWLockExclusive(&h->lock);
    // Create helpers lazily. Pictures with no independent subsets never
    // allocate OS threads or enter this rendezvous.
    while (h->started_workers + 1 < h->threads && h->started_workers + 1 < h->job_count) {
      hv_worker* w = &h->workers[h->started_workers + 1];
      w->host = h;
      w->epoch = h->epoch;
      w->thread = CreateThread(NULL, 0, hv_worker_loop, w, 0, NULL);
      if (!w->thread) {
        break;
      }
      ++h->started_workers;
    }
    h->next_job = 0;
    h->fault = NULL;
    h->running = h->started_workers;
    ++h->epoch;
    MS_TRACE(HEVC_BATCH, h->tag, h->job_count, h->running, h->task != NULL);
    WakeAllConditionVariable(&h->work);
    ReleaseSRWLockExclusive(&h->lock);
    hv_work(h, &h->workers[0].tree);
    AcquireSRWLockExclusive(&h->lock);
    while (h->running) {
      SleepConditionVariableSRW(&h->idle, &h->lock, INFINITE, 0);
    }
    MS_TRACE(HEVC_BATCH_END, h->tag, h->next_job, h->job_count, h->fault != NULL);
    ReleaseSRWLockExclusive(&h->lock);
    return h->fault;
  }
#endif
  for (unsigned i = 0; i < h->job_count; ++i) {
    const char* err = hv_run_job(h, &h->workers[0].tree, i);
    if (err) {
      return err;
    }
  }
  return NULL;
}

bool he_workers_run(void* pool, unsigned jobs,
                    bool (*work)(void*, unsigned, unsigned), void* arg) {
  hevc_host* h = (hevc_host*)pool;
  if (!h || !work || h->task || jobs > HV_SUBSETS) {
    return false;
  }
  h->task = work;
  h->task_arg = arg;
  h->job_count = jobs;
  const char* err = hv_dispatch(h);
  h->task = NULL;
  h->task_arg = NULL;
  return !err;
}

#ifdef _WIN32
// Defer at most one AU of input on the calling thread. Long, dependent,
// mixed or irregular segment arrangements retain the tile-scan path.
static bool hv_keep(hevc_host* h, const uint8_t* nal, size_t size) {
  const hevc_params* p = &h->params;
  // At a fresh restart the first reference is on every worker's critical
  // path. For large WPP pictures use the row workers on that reference
  // and any leading preroll. Once the first frame worker starts, keep
  // pipelining across pictures, including subsequent IRAPs. Switching
  // back mid-stream would serialize the entire pipeline at each key.
  if (!h->lanes && p->wpp && p->coded_height >= 720 && h->threads >= 4 &&
      (p->nal_type >= 16 || h->preroll)) return false;
  if (h->single_picture || h->limit <= 1 || p->dependent_slice ||
      (p->wpp && (p->tiles_enabled || !p->first_slice ||
                  p->num_entry_points + 1 != h->current->frame.ctu_rows)) ||
      p->slice_data_byte >= size || p->slice_address >= h->ctu_count ||
      (!h->pending && !p->first_slice) || (p->first_slice && p->slice_address) ||
      (h->pending && h->pending_count >= 64) ||
      (h->pending && size > HV_MAX_NAL - h->pending_size)) {
    return false;
  }
  hv_segment* seg = malloc(sizeof *seg + size);
  if (!seg) {
    return false;
  }
  seg->next = NULL;
  seg->size = size;
  seg->params = *p;
  seg->refs = h->refs;
  memcpy(seg->nal, nal, size);
  if (h->pending) {
    h->pending_tail->next = seg;
  } else {
    h->pending = seg;
    h->pending_size = 0;
    h->pending_count = 0;
  }
  h->pending_tail = seg;
  h->pending_size += size;
  ++h->pending_count;
  return true;
}

static bool hv_can_interleave(hevc_host* h) {
  hevc_frame* f = &h->current->frame;
  const hevc_params* p = &h->first;
  if (p->wpp) {
    if (p->tiles_enabled || h->pending_count != 1 || p->num_entry_points + 1 != f->ctu_rows) {
      return false;
    }
    for (unsigned j = 0; j < h->ctu_count; ++j) {
      f->ctu[j].slice = 0;
    }
    return true;
  }
  if (!p->tiles_enabled) {
    for (hv_segment* seg = h->pending; seg; seg = seg->next) {
      unsigned start = seg->params.slice_address;
      unsigned end = seg->next ? seg->next->params.slice_address : h->ctu_count;
      if (start >= end || seg->params.num_entry_points) {
        return false;
      }
      for (unsigned j = start; j < end; ++j) {
        f->ctu[j].slice = start;
      }
    }
    return true;
  }
  unsigned count = p->num_tile_columns * p->num_tile_rows;
  if (h->pending_count == 1) {
    if (p->num_entry_points != count - 1) {
      return false;
    }
    for (unsigned i = 0; i < h->ctu_count; ++i) {
      f->ctu[i].slice = 0;
    }
    return true;
  }
  if (h->pending_count != count) {
    return false;
  }
  unsigned ordinal = 0;
  for (hv_segment* seg = h->pending; seg; seg = seg->next) {
    unsigned start = seg->params.slice_address;
    if (seg->params.num_entry_points || ordinal >= h->ctu_count ||
        h->order[ordinal] != start) {
      return false;
    }
    while (ordinal < h->ctu_count && f->ctu[h->order[ordinal]].tile == f->ctu[start].tile) {
      f->ctu[h->order[ordinal++]].slice = start;
    }
  }
  return ordinal == h->ctu_count;
}

static const char* hv_flush_pending(hevc_host* h) {
  const char* err = hv_join(h, false);
  hevc_params active = h->params;
  for (hv_segment* seg = h->pending; !err && seg; seg = seg->next) {
    h->params = seg->params;
    h->nal = seg->nal;
    h->nal_size = seg->size;
    h->current->frame.refs = &seg->refs;
    if (!(err = hv_plan(h, &h->params))) {
      err = hv_dispatch(h);
    }
    h->current->frame.refs = NULL;
    h->nal = NULL;
  }
  h->params = active;
  hv_drop_segments(h->pending);
  h->pending = NULL;
  return err;
}
#endif

// A frame outside this window was already submitted. Only the identity
// of a frame introduced inside the window contributes a dependency bit.
static uint64_t hv_plan_bit(const hv_lookahead* a, const hevc_frame* f, unsigned n) {
  for (unsigned i = 0; i < n; ++i) {
    if (f == &a->frame[i]) return UINT64_C(1) << i;
  }
  return 0;
}

bool hevc_host_plan_preroll(hevc_host* h, uint64_t tag,
                           const uint8_t* const* samples, const uint32_t* sizes,
                           unsigned count, unsigned prefix, bool matroska) {
  h->discard = 0;
  if (!samples || !sizes || !prefix || !count || count > 64 || h->unit ||
      h->error || h->sealed || h->preview || !h->dpb.active) return false;
  if (!h->ahead) h->ahead = calloc(1, sizeof *h->ahead);
  hv_lookahead* a = h->ahead;
  wuffs_hevc__framer parser;
  if (!a || wuffs_hevc__framer__initialize(&parser, sizeof parser, WUFFS_VERSION, 0).repr ||
      wuffs_hevc__preroll_graph__initialize(&a->graph, sizeof a->graph, WUFFS_VERSION, 0).repr)
    return false;
  memcpy(&a->header, h->header, sizeof a->header);
  a->dpb = h->dpb;
  uint64_t roots = 0, candidates = 0;
  hevc_params* p = &a->params;
  for (unsigned i = 0; i < count; ++i) {
    // Exactly one first-slice NAL. Parameter changes, additional slices,
    // IRAPs, leading pictures and unrecognised layouts use normal decode.
    if (!samples[i] || !sizes[i] || sizes[i] > HV_MAX_NAL) return false;
    wuffs_base__slice_u8 input = wuffs_base__make_slice_u8((uint8_t*)samples[i], sizes[i]);
    if (!wuffs_hevc__framer__start(&parser, input, prefix, matroska) ||
        wuffs_hevc__framer__next(&parser, input) != 2) return false;
    uint64_t at = wuffs_hevc__framer__offset(&parser);
    uint64_t n = wuffs_hevc__framer__size(&parser);
    if (at > sizes[i] || n > sizes[i] - at ||
        wuffs_hevc__framer__next(&parser, input) != 1 ||
        !hevc_params_parse(&a->header, p, samples[i] + at, (size_t)n) ||
        p->nal_type > 5 || !p->first_slice || p->dependent_slice ||
        !p->pic_output_flag || !hv_dimensions(p)) return false;
    // Bumping and marking are independent of output consumption. Discard
    // only the trial queue. The real decoder still checks every ordinal.
    a->dpb.queue_size = 0;
    bool skip = false;
    if (hevc_dpb_begin(&a->dpb, p, &skip) || skip ||
        hevc_dpb_refs(&a->dpb, p, &a->refs)) return false;
    uint64_t refs = 0;
    for (unsigned l = 0; l < 2; ++l) {
      for (unsigned j = 0; j < a->refs.count[l]; ++j)
        refs |= hv_plan_bit(a, a->refs.list[l][j], i);
    }
    if (!wuffs_hevc__preroll_graph__record(&a->graph, i, refs)) return false;
    a->frame[i].poc = a->dpb.poc;
    if (hevc_dpb_end(&a->dpb, &a->frame[i])) return false;
    if (p->nal_type == 1 && p->slice_type == 0) candidates |= UINT64_C(1) << i;
    else if ((p->nal_type & 1) || p->temporal_id + 1 != p->sub_layers)
      roots |= UINT64_C(1) << i;
  }
  // Every still-marked reference is a root, even if its next use is in
  // another GOP or after the seek target. Include long-term references.
  for (unsigned j = 0; j < a->dpb.size; ++j) {
    if (a->dpb.slot[j].reference)
      roots |= hv_plan_bit(a, a->dpb.slot[j].frame, count);
  }
  h->plan_first = tag;
  h->discard = wuffs_hevc__preroll_graph__discard(&a->graph, count, roots, candidates);
  MS_TRACE(HEVC_PREROLL_PLAN, tag, count, candidates, h->discard);
  return h->discard != 0;
}

// H.265 8.3 and C.5 still run, including all slice headers, RPS changes,
// decoding order and bumping. No prediction may read these placeholders.
static bool hv_order_only(hevc_host* h, uint64_t limit) {
  for (unsigned i = 0; i < h->slots; ++i) {
    hv_store* s = &h->store[i];
    if (!hv_available(h, s)) continue;
    s->planned = false;
    memset(&s->frame, 0, sizeof s->frame);
    s->frame.poc = h->dpb.poc;
    // Both the sample timestamp and its decoded output ordinal must
    // precede the target. An immediate bump proves the latter. With
    // timestamp-only seeking there is no ordinal constraint.
    if (limit != UINT64_MAX) {
      hevc_dpb trial = h->dpb;
      if (hevc_dpb_end(&trial, &s->frame) || trial.queue_size > limit ||
          !trial.queue_size || trial.queue[(trial.queue_head + trial.queue_size - 1) % 64] !=
                                  &s->frame) return false;
    }
    memset(&s->picture, 0, sizeof s->picture);
    s->picture.pts = h->pts;
    s->picture.poc = s->frame.poc;
    s->picture.tag = h->tag;
    s->picture.handle = i;
    h->current = s;
    return true;
  }
  return false;
}

// An SLNR may still be referenced from a higher temporal sub-layer.
// Only elide reconstruction at the highest one.
static bool hv_preroll(hevc_host* h, const hevc_params* p) {
  uint64_t index = h->tag - h->plan_first;
  if (h->preroll == UINT64_MAX && index < 64 && ((h->discard >> index) & 1) &&
      p->nal_type == 1 && p->slice_type == 0 && p->pic_output_flag && hv_dimensions(p) &&
      hv_order_only(h, UINT64_MAX)) {
    h->current->planned = true;
    return true;
  }
  return h->preroll && p->pic_output_flag && p->nal_type < 10 && !(p->nal_type & 1) &&
         p->temporal_id + 1 == p->sub_layers && hv_dimensions(p) &&
         hv_order_only(h, h->preroll);
}

static const char* hv_slice(hevc_host* h, const uint8_t* nal, size_t size) {
  const hevc_params* p = &h->params;
  if (!h->unit || (!!p->first_slice == h->picture) ||
      p->slice_type > 2 || (p->first_slice && p->dependent_slice)) {
    return "HEVC access unit boundary";
  }
  const char* err;
  if (p->first_slice) {
    MS_TRACE(HEVC_PICTURE, h->tag, p->coded_width, p->coded_height, p->luma_depth);
    MS_TRACE(HEVC_LAYOUT, p->chroma, p->tiles_enabled, p->wpp, p->num_entry_points);
    MS_TRACE(HEVC_PREROLL, h->tag, h->preroll, h->single_picture, p->slice_type);
    h->picture = true;
    h->first = *p;
    h->type = p->nal_type >= 16 ? 'K' : "BPI"[p->slice_type];
    h->started = hv_clock();
    if ((err = hevc_dpb_begin(&h->dpb, p, &h->skip))) {
      return err;
    }
    h->hidden = h->skip || !p->pic_output_flag;
    MS_TRACE(HEVC_ORDER, h->tag, h->dpb.poc, h->dpb.reorder, h->hidden);
    if (h->preview && !h->skip) {
      // Only trailing pictures after the restart. An earlier RADL or
      // a new IRAP could change which picture should be shown first.
      if (p->nal_type > 5 || !p->pic_output_flag || !hv_dimensions(p) ||
          !hv_order_only(h, UINT64_MAX)) return "HEVC preview needs ordinary ordering";
      h->metadata_only = true;
    } else if (!h->skip) {
      // Even if a stream changes the SPS temporal limit in-place, never
      // let a placeholder reach motion prediction.
      for (unsigned i = 0; i < h->dpb.total; ++i) {
        const hv_store* s = (const hv_store*)h->dpb.current[i];
        if (!s->picture.plane[0] && !s->planned)
          return "HEVC invalid temporal reference";
      }
      h->metadata_only = hv_preroll(h, p);
      if (h->metadata_only)
        MS_TRACE(HEVC_PREROLL_ELIDE, h->tag, p->nal_type, h->current->planned, h->dpb.poc);
      if (!h->metadata_only && ((err = hv_reserve(h, p)) || (err = hv_grid(h, p)))) {
        return err;
      }
    }
  } else {
    const hevc_params* a = &h->first;
    if (p->nal_type != a->nal_type || p->temporal_id != a->temporal_id ||
        p->pps_id != a->pps_id || p->poc_lsb != a->poc_lsb ||
        p->pic_output_flag != a->pic_output_flag ||
        p->coded_width != a->coded_width || p->coded_height != a->coded_height ||
        p->ctb_log2 != a->ctb_log2 || p->chroma != a->chroma ||
        p->num_tile_columns != a->num_tile_columns || p->num_tile_rows != a->num_tile_rows) {
      return "HEVC slice disagrees with picture";
    }
  }
  if (h->skip) {
    return NULL;
  }
  if ((err = hevc_dpb_refs(&h->dpb, p, &h->refs))) {
    return err;
  }
  if (h->metadata_only) return NULL;
  // The RPS can include an order-only B picture that neither active
  // list selects. Check every active list again before using any pixels.
  for (unsigned l = 0; l < 2; ++l) {
    for (unsigned j = 0; j < h->refs.count[l]; ++j)
      if (!((const hv_store*)h->refs.list[l][j])->picture.plane[0])
        return "HEVC unavailable preroll reference";
  }
#ifdef _WIN32
  if (hv_keep(h, nal, size)) {
    return NULL;
  }
  if (h->pending && (err = hv_flush_pending(h))) {
    return err;
  }
  if (h->lanes && (err = hv_join(h, false))) {
    return err;
  }
#endif
  h->nal = nal;
  h->nal_size = size;
  h->current->frame.refs = &h->refs;
  if (!(err = hv_plan(h, p))) {
    err = hv_dispatch(h);
  }
  h->current->frame.refs = NULL;
  h->nal = NULL;
  return err;
}

hevc_host* hevc_host_create(unsigned threads, unsigned extra_outputs) {
  MS_TRACE(HEVC_CREATE, threads, extra_outputs, sizeof(hevc_host), sizeof(hv_worker));
  if (!threads) {
    threads = 1;
  }
  if (threads > HV_THREADS || extra_outputs > HV_SLOTS - 17) {
    return NULL;
  }
#ifndef _WIN32
  threads = 1;
#endif
  hevc_host* h = calloc(1, sizeof *h);
  if (!h) {
    return NULL;
  }
#ifdef _WIN32
  InitializeSRWLock(&h->lock);
  InitializeConditionVariable(&h->work);
  InitializeConditionVariable(&h->idle);
  InitializeConditionVariable(&h->changed);
  h->low_priority = GetThreadPriority(GetCurrentThread()) <= THREAD_PRIORITY_LOWEST;
#endif
  h->threads = threads;
  h->slots = 17 + extra_outputs;
#ifdef _WIN32
  h->limit = threads < HV_LANES ? threads : HV_LANES;
  if (h->limit > 1) {
    h->slots += 2 * h->limit;
    if (h->slots > HV_SLOTS) {
      h->slots = HV_SLOTS;
    }
  }
#endif
  h->header = wuffs_hevc__header_decoder__alloc();
  h->workers = calloc(threads, sizeof *h->workers);
  if (!h->header || !h->workers ||
      wuffs_hevc__framer__initialize(&h->framer, sizeof h->framer, WUFFS_VERSION, 0).repr) {
    hevc_host_free(h);
    return NULL;
  }
  for (unsigned j = 0; j < threads; ++j) {
    if (hevc_tree_init(&h->workers[j].tree)) {
      hevc_host_free(h);
      return NULL;
    }
  }
  MS_TRACE(HEVC_CREATED, h->threads, h->slots, sizeof(*h->header), 0);
  return h;
}

void hevc_host_free(hevc_host* h) {
  if (!h) {
    return;
  }
  MS_TRACE(HEVC_CLOSE, h->tag, h->allocated, h->dpb.queue_size, h->threads);
#ifdef _WIN32
  hv_join(h, true);
  AcquireSRWLockExclusive(&h->lock);
  h->stop = true;
  for (unsigned i = 0; i < h->lanes; ++i) {
    WakeConditionVariable(&h->lane[i].start);
  }
  WakeAllConditionVariable(&h->work);
  ReleaseSRWLockExclusive(&h->lock);
  for (unsigned i = 0; i < h->lanes; ++i) {
    WaitForSingleObject(h->lane[i].thread, INFINITE);
    CloseHandle(h->lane[i].thread);
    free(h->lane[i].columns);
  }
  for (unsigned i = 1; i <= h->started_workers; ++i) {
    WaitForSingleObject(h->workers[i].thread, INFINITE);
    CloseHandle(h->workers[i].thread);
  }
#endif
  for (unsigned i = 0; i < h->slots; ++i) {
    free(h->store[i].storage);
  }
  free(h->header);
  free(h->ahead);
  free(h->order);
  free(h->wave);
  free(h->workers);
  free(h);
  MS_TRACE(HEVC_CLOSED, 0, 0, 0, 0);
}

void hevc_host_reset(hevc_host* h) {
  MS_TRACE(HEVC_RESET, h->tag, h->allocated, h->dpb.queue_size, h->threads);
#ifdef _WIN32
  hv_join(h, true);
#endif
  memset(&h->dpb, 0, sizeof h->dpb);
  for (unsigned i = 0; i < h->slots; ++i) {
    h->store[i].leased = false;
  }
  h->unit = h->picture = h->skip = h->hidden = h->eos = h->sealed = h->drained = false;
  h->preview = NULL;
  h->discard = 0;
  h->error = NULL;
  h->current = NULL;
  h->type = 0;
}

void hevc_host_set_sei_hook(hevc_host* h, hevc_sei_hook hook, void* context) {
  h->sei = hook;
  h->sei_context = context;
}

const char* hevc_probe_sps(const uint8_t* nal, size_t size, hevc_sps_info* info) {
  if (!nal || size > HV_MAX_NAL || !info) {
    return "bad HEVC SPS probe";
  }
  wuffs_hevc__header_decoder* dec = wuffs_hevc__header_decoder__alloc();
  if (!dec) {
    return "HEVC probe allocation";
  }
  hevc_params p;
  bool okay = hevc_params_parse(dec, &p, nal, size);
  free(dec);
  if (!okay || p.nal_type != 33 || !hv_dimensions(&p)) {
    return "bad HEVC SPS";
  }
  *info = (hevc_sps_info){p.width, p.height, p.profile, p.level, p.full_range != 0,
                          p.range_present != 0, p.matrix, p.primaries, p.transfer,
                          p.sar_width, p.sar_height, p.luma_depth,
                          p.chroma ? p.chroma_depth : p.luma_depth, p.chroma};
  return NULL;
}

const char* hevc_host_begin_unit(hevc_host* h, int64_t pts, uint64_t tag) {
  MS_TRACE(HEVC_UNIT, tag, pts, h->dpb.size, h->dpb.queue_size);
  if (h->error) {
    return h->error;
  }
  if (h->unit || h->sealed) {
    return "HEVC invalid begin";
  }
  h->unit = true;
  h->preroll = 0;
  h->single_picture = false;
  h->metadata_only = false;
  h->pts = pts;
  h->tag = tag;
  h->current = NULL;
  h->picture = h->skip = h->hidden = h->eos = false;
  h->type = 0;
  return NULL;
}

void hevc_host_preroll(hevc_host* h, uint64_t n) { h->preroll = n; }
void hevc_host_single_picture(hevc_host* h) { h->single_picture = true; }

bool hevc_host_preview_tail(hevc_host* h) {
  const hevc_dpb* d = &h->dpb;
  if (!h->single_picture || !h->picture || h->unit || h->error || h->hidden ||
      h->eos || h->sealed || (h->first.nal_type != 19 && h->first.nal_type != 21) ||
      !d->active || !d->no_rasl || d->size != 1 || !d->slot[0].output || d->queue_size)
    return false;
  h->preview = d->slot[0].frame;
  MS_TRACE(HEVC_PREVIEW_TAIL, h->tag, h->first.nal_type, d->reorder, d->capacity);
  return true;
}

bool hevc_host_preroll_pending(const hevc_host* h) {
  const hevc_dpb* d = &h->dpb;
  for (unsigned i = 0; i < d->size; ++i) {
    const hv_store* s = (const hv_store*)d->slot[i].frame;
    if ((d->slot[i].output && !s->picture.plane[0]) || (d->slot[i].reference && s->planned))
      return true;
  }
  for (unsigned i = 0; i < d->queue_size; ++i) {
    if (!((const hv_store*)d->queue[(d->queue_head + i) % 64])->picture.plane[0]) return true;
  }
  return false;
}

static const char* hv_input(hevc_host* h, const uint8_t* nal, size_t size) {
  if (!nal || size > HV_MAX_NAL || h->sealed) {
    return "invalid HEVC input";
  }
  wuffs_base__slice_u8 input = wuffs_base__make_slice_u8((uint8_t*)nal, size);
  unsigned g = wuffs_hevc__framer__probe(&h->framer, input);
  MS_TRACE(HEVC_NAL, h->tag, size, g & 63, g >> 6);
  if (g > 127) {
    return g == UINT32_MAX ? "invalid HEVC NAL" : "unsupported HEVC layer";
  }
  unsigned t = g & 63;
  if (t <= 34) {
    if (t >= 32 && h->picture && h->unit) {
      return "mid-picture HEVC parameter change";
    }
    if (!hevc_params_parse(h->header, &h->params, nal, size)) {
      return "invalid or unsupported HEVC header";
    }
    return t < 32 ? hv_slice(h, nal, size) : NULL;
  }
  if (t == 36 || t == 37) {
    if (h->unit) {
      h->eos = true;
    } else {
      hevc_dpb_eos(&h->dpb);
    }
  } else if (t == 39) {
    // D.2.1: only prefix SEI can carry the display metadata consumed by this hook.
    if (h->sei) {
      uint8_t* rbsp = malloc(size);
      if (!rbsp) {
        return "HEVC SEI allocation";
      }
      uint64_t n = wuffs_hevc__framer__rbsp(&h->framer, input,
                                            wuffs_base__make_slice_u8(rbsp, size));
      if (n && n <= size) {
        h->sei(h->sei_context, rbsp, (size_t)n);
      }
      free(rbsp);
      if (!n || n > size) {
        return "invalid HEVC SEI";
      }
    }
  }
  return NULL;
}

const char* hevc_host_nal(hevc_host* h, const uint8_t* nal, size_t size) {
  if (!h->error) {
    h->error = hv_input(h, nal, size);
  }
  MS_TRACE(HEVC_NAL_END, h->tag, size, h->metadata_only, h->error != NULL);
  return h->error;
}

const char* hevc_host_end_unit(hevc_host* h) {
  if (h->error) {
    return h->error;
  }
  if (!h->unit) {
    return "HEVC invalid end";
  }
  h->unit = false;
  if (h->preview && !h->picture) return h->error = "HEVC missing preview picture";
  if (h->metadata_only) {
    h->error = hevc_dpb_end(&h->dpb, &h->current->frame);
    h->current = NULL;
  }
#ifdef _WIN32
  h->handed_off = false;
  if (h->pending && !hv_can_interleave(h)) {
    if ((h->error = hv_flush_pending(h))) {
      return h->error;
    }
  }
  if (h->pending) {
    h->error = hv_submit(h);
    if (!h->error) {
      h->error = hevc_dpb_end(&h->dpb, &h->current->frame);
    }
    h->current = NULL;
  }
#endif
  if (h->current) {
    int64_t end = hv_clock();
    if (h->next != h->ctu_count) {
      h->error = "incomplete HEVC picture";
    } else if (!(h->threads > 1 ?
                 he_filters_parallel(&h->current->frame, &h->first, h, h->threads) :
                 he_filters_apply(&h->current->frame, &h->first))) {
      h->error = "HEVC filter failure";
    } else if (h->first.pic_output_flag &&
               (h->first.luma_depth == 8 || h->first.chroma_depth == 8) &&
               !he_workers_run(h, h->first.coded_height >= 720 ? h->threads : 1,
                               hv_pack_task, h->current)) {
      h->error = "HEVC output pack failure";
    } else {
      int64_t ready = hv_clock();
      h->current->picture.decode_ns = ready - h->started;
      h->current->picture.submit_ns = ready - end;
      h->error = hevc_dpb_end(&h->dpb, &h->current->frame);
    }
    h->current = NULL;
  }
  if (h->eos && !h->error) {
    hevc_dpb_eos(&h->dpb);
  }
  MS_TRACE(HEVC_UNIT_END, h->tag, h->type, h->dpb.queue_size, h->error != NULL);
  return h->error;
}

// Once no further AUs can arrive, display order is final even when the
// last few pictures are still running. Offer each one as soon as its own
// reconstruction completes instead of imposing a barrier on the entire
// presentation queue. Worker pins keep every outstanding reference alive.
const char* hevc_host_finish_input(hevc_host* h) {
  if (!h->error && !h->sealed) {
    if (h->unit) {
      return "HEVC drain with open unit";
    }
    h->error = hevc_dpb_drain(&h->dpb);
    if (!h->error && h->preview) {
      // Never expose order-only stores, even when several pictures
      // bumped together. The original, fully decoded IRAP must be first.
      if (!h->dpb.queue_size || h->dpb.queue[h->dpb.queue_head] != h->preview)
        return h->error = "HEVC unexpected preview order";
      h->dpb.queue_size = 1;
      h->dpb.size = 0;
      h->single_picture = true;
    }
    h->sealed = true;
    MS_TRACE(HEVC_SEAL, h->tag, h->dpb.queue_size, h->dpb.size, h->error != NULL);
  }
  return h->error;
}

const char* hevc_host_drain(hevc_host* h) {
  const char* err = hevc_host_finish_input(h);
  if (!err && !h->drained) {
#ifdef _WIN32
    if (h->lanes) {
      h->error = hv_join(h, false);
    }
#endif
    h->drained = true;
  }
  return err ? err : h->error;
}

bool hevc_host_unit_hidden(const hevc_host* h) { return h->hidden; }
bool hevc_host_unit_closed_irap(const hevc_host* h) {
  return !h->unit && h->picture && !h->hidden && (h->first.nal_type == 18 || h->first.nal_type == 20);
}
bool hevc_host_unit_suppressed_rasl(const hevc_host* h) {
  return h->skip && h->first.pic_output_flag && h->dpb.irap_type == 21;
}
char hevc_host_unit_type(const hevc_host* h) { return h->type; }
bool hevc_host_output_pending(hevc_host* h) { return h->dpb.queue_size != 0; }

bool hevc_host_output(hevc_host* h, hevc_picture* pic) {
  if (!pic || h->error || h->unit || (h->preview && !h->sealed)) {
    return false;
  }
#ifdef _WIN32
  if (h->lanes && h->dpb.queue_size) {
    // When a presentation queue fills, its callback can take a full frame
    // period. Handing off the whole ready queue would starve the decoder.
    // Replace a delivered picture with new input first unless under output
    // pressure. Drain always delivers all remaining pictures.
    if (!h->sealed && h->handed_off && h->dpb.queue_size < h->limit) {
      MS_TRACE(HEVC_DEFER, h->tag, h->dpb.queue_size, h->limit, 1);
      return false;
    }
    hevc_frame* first = h->dpb.queue[h->dpb.queue_head];
    hv_store* target = (hv_store*)first;
    AcquireSRWLockExclusive(&h->lock);
    while (!h->frame_fault && first->wait_row && hv_load(&target->ready) < (LONG)first->height) {
      if (!h->sealed && h->dpb.queue_size < h->limit) {
        MS_TRACE(HEVC_DEFER, h->tag, h->dpb.queue_size, h->limit, 2);
        ReleaseSRWLockExclusive(&h->lock);
        return false;
      }
      MS_TRACE(HEVC_OUTPUT_WAIT, first->tag, first->height, hv_load(&target->ready), h->busy);
      SleepConditionVariableSRW(&target->advanced, &h->lock, INFINITE, 0);
      MS_TRACE(HEVC_OUTPUT_WAKE, first->tag, first->height, hv_load(&target->ready), h->busy);
    }
    h->error = h->frame_fault;
    ReleaseSRWLockExclusive(&h->lock);
    if (h->error) {
      return false;
    }
  }
#endif
  hevc_frame* f = hevc_dpb_pop(&h->dpb);
  if (!f) {
    return false;
  }
  hv_store* s = (hv_store*)f;
#ifdef _WIN32
  h->handed_off = s->picture.plane[0] != NULL;
#endif
  s->leased = true;
  *pic = s->picture;
  pic->tainted = f->tainted;
  MS_TRACE(HEVC_OUTPUT, pic->tag, pic->pts, pic->poc, pic->plane[0] != NULL);
  // One synchronous preview, input already sealed. No frame worker or
  // later reference can still read this store. For high-depth 4:2:0
  // padded only at the bottom, close the two gaps in place so the viewer
  // can borrow all three planes instead of allocating and copying Y too.
  // The destinations precede their sources within the same allocation.
  if (h->single_picture && h->sealed &&
#ifdef _WIN32
      !h->lanes &&
#endif
      pic->plane[0] && pic->chroma_format == 1 && pic->bit_depth > 8 &&
      pic->bit_depth == pic->chroma_bit_depth && !(pic->height & 1) &&
      pic->stride[0] == 2u * pic->width && pic->stride[1] == pic->width &&
      pic->stride[2] == pic->width) {
    size_t area = (size_t)pic->width * pic->height;
    uint8_t* cb = (uint8_t*)pic->plane[0] + 2 * area;
    uint8_t* cr = cb + area / 2;
    memmove(cb, pic->plane[1], area / 2);
    memmove(cr, pic->plane[2], area / 2);
    pic->plane[1] = cb;
    pic->plane[2] = cr;
  }
  return true;
}

void hevc_host_release(hevc_host* h, const hevc_picture* pic) {
  if (pic && pic->handle < h->slots) {
    hv_store* s = &h->store[pic->handle];
    if (s->leased && s->picture.tag == pic->tag && s->picture.plane[0] == pic->plane[0]) {
      s->leased = false;
    }
  }
}
