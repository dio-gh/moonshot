// Win32 scheduling for rows.wuffs. Every call is synchronous. Helpers live
// until close and touch frame memory only while marked running.
// The caller runs worker zero using the primary decoder.
#include <windows.h>
#include <process.h>

enum {
  VP8_MAX_WORKERS = 4,
  VP8_GROUP = 8,
  VP8_WAITING = 0x40000000,
  VP8_ROWS_BUDGET = 16 * 1024 * 1024,
};

struct vp8_worker {
  struct vp8_rows* rows;
  wuffs_mv8__decoder* decoder;
  HANDLE thread, ready;
  SRWLOCK lock;
  CONDITION_VARIABLE changed;
  unsigned id;
  bool running, quit;
};

struct vp8_plan {
  uint32_t words[19];
};

struct vp8_rows {
  struct vp8_worker workers[VP8_MAX_WORKERS];
  struct vp8_plan* plan;
  size_t capacity;
  unsigned count, width, height;
  wuffs_base__slice_u8 dst, last, gold, alt;
  volatile LONG failed;
  struct {
    volatile LONG through;
    char padding[60];
  } progress[1024];
};

static LONG vp8_load(volatile LONG* value) {
  return InterlockedCompareExchange(value, 0, 0);
}

static void vp8_abort_rows(struct vp8_rows* r) {
  InterlockedExchange(&r->failed, 1);
  for (unsigned i = 0; i < r->count; ++i) SetEvent(r->workers[i].ready);
}

// One producer and one consumer per progress counter. Interlocked publishes
// pixels and contexts. The auto-reset event is only a wakeup hint. Tag the
// observed counter before sleeping and check for failure after tagging so
// that neither publication nor cancellation can be missed.
static bool vp8_await(struct vp8_worker* w, unsigned y, unsigned end) {
  struct vp8_rows* r = w->rows;
  volatile LONG* slot = &r->progress[y].through;
  for (;;) {
    for (unsigned i = 0; i < 128; ++i) {
      if ((unsigned)(vp8_load(slot) & ~VP8_WAITING) >= end) return true;
      YieldProcessor();
    }
    LONG seen = vp8_load(slot);
    if ((unsigned)(seen & ~VP8_WAITING) >= end) return true;
    if (InterlockedCompareExchange(slot, seen | VP8_WAITING, seen) != seen) continue;
    if (vp8_load(&r->failed)) return false;
    DWORD status = WaitForSingleObject(w->ready, 100);
    if (status != WAIT_OBJECT_0 && status != WAIT_TIMEOUT) {
      vp8_abort_rows(r);
      return false;
    }
  }
}

static void vp8_render_rows(struct vp8_worker* w) {
  struct vp8_rows* r = w->rows;
  wuffs_mv8__decoder* d = w->decoder;
  HANDLE next = r->workers[(w->id + 1) % r->count].ready;
  const unsigned width = r->width;
  uint32_t empty[19] = {0};

  // The number of workers divides the partition count, so successive
  // rows consuming one residual partition always have the same owner.
  for (unsigned y = w->id; y < r->height; y += r->count) {
    struct vp8_plan* row = r->plan + (size_t)y * width;
    unsigned filtered = 0;
    for (unsigned beg = 0; beg < width; beg += VP8_GROUP) {
      unsigned end = beg + VP8_GROUP < width ? beg + VP8_GROUP : width;
      // Intra prediction can read four samples beyond the group. Waiting
      // for one more column also orders the filters in successive rows.
      if (y && !vp8_await(w, y - 1, end < width ? end + 1 : end)) return;
      for (unsigned x = beg; x < end; ++x) {
        wuffs_mv8__decoder__render_block(d, r->dst, x, y, r->last, r->gold, r->alt,
                                         row[x].words, y ? (row - width)[x].words : empty);
      }
      if (!wuffs_mv8__decoder__rows_ok(d)) {
        vp8_abort_rows(r);
        return;
      }
      // Leave the upper-left predictor for the next group unfiltered.
      // Flush the whole remaining span at the right edge.
      unsigned upto = end == width ? width : beg;
      if (y && filtered < upto) {
        wuffs_mv8__decoder__deblock(d, r->dst, y - 1, filtered, upto);
        filtered = upto;
      }
      LONG old = InterlockedExchange(&r->progress[y].through, (LONG)end);
      if (old & VP8_WAITING) SetEvent(next);
    }
    if (y + 1 == r->height) wuffs_mv8__decoder__deblock(d, r->dst, y, 0, width);
  }
}

static unsigned __stdcall vp8_worker_main(void* opaque) {
  struct vp8_worker* w = opaque;
  AcquireSRWLockExclusive(&w->lock);
  for (;;) {
    while (!w->running && !w->quit) {
      SleepConditionVariableSRW(&w->changed, &w->lock, INFINITE, 0);
    }
    if (w->quit) break;
    ReleaseSRWLockExclusive(&w->lock);
    vp8_render_rows(w);
    AcquireSRWLockExclusive(&w->lock);
    w->running = false;
    WakeConditionVariable(&w->changed);
  }
  ReleaseSRWLockExclusive(&w->lock);
  return 0;
}

static void vp8_free_rows(struct vp8_rows* r) {
  if (!r) return;
  for (unsigned i = 0; i < VP8_MAX_WORKERS; ++i) {
    struct vp8_worker* w = &r->workers[i];
    if (w->thread) {
      AcquireSRWLockExclusive(&w->lock);
      w->quit = true;
      WakeConditionVariable(&w->changed);
      ReleaseSRWLockExclusive(&w->lock);
      WaitForSingleObject(w->thread, INFINITE);
      CloseHandle(w->thread);
    }
    if (w->ready) CloseHandle(w->ready);
    if (i) free(w->decoder);
  }
  free(r->plan);
  free(r);
}

// Bound the peak auxiliary heap, including idle helpers after a change of
// partition count. The decoded picture and packet slots are independent.
static bool vp8_allocate_rows(struct vp8_rows* r, size_t blocks) {
  size_t fixed = sizeof *r + (VP8_MAX_WORKERS - 1) * sizeof__wuffs_mv8__decoder();
  if (fixed > VP8_ROWS_BUDGET ||
      blocks > (VP8_ROWS_BUDGET - fixed) / sizeof *r->plan) return false;
  if (blocks > r->capacity) {
    free(r->plan);
    r->plan = malloc(blocks * sizeof *r->plan);
    if (!r->plan) return false;
    r->capacity = blocks;
  }
  for (unsigned i = 0; i < r->count; ++i) {
    struct vp8_worker* w = &r->workers[i];
    if (w->ready) continue;
    w->rows = r;
    w->id = i;
    w->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->ready) return false;
    if (!i) continue;
    w->decoder = wuffs_mv8__decoder__alloc();
    if (!w->decoder) return false;
    InitializeSRWLock(&w->lock);
    InitializeConditionVariable(&w->changed);
    w->thread = (HANDLE)_beginthreadex(NULL, 0, vp8_worker_main, w, 0, NULL);
    if (!w->thread) return false;
  }
  return true;
}

static bool vp8_run_rows(struct vp8_rows* r, wuffs_mv8__decoder* d) {
  uint32_t config[64] = {0};
  uint8_t probs[1056];
  wuffs_mv8__decoder__export_rows(d, config, probs);
  r->workers[0].decoder = d;
  for (unsigned i = 1; i < r->count; ++i) {
    wuffs_mv8__decoder__import_rows(r->workers[i].decoder, config, probs);
  }
  r->failed = 0;
  for (unsigned y = 0; y < r->height; ++y) {
    r->progress[y].through = 0;
    struct vp8_plan* row = r->plan + (size_t)y * r->width;
    for (unsigned x = 0; x < r->width; ++x) {
      wuffs_mv8__decoder__plan_block(d, r->dst, x, y, row[x].words);
    }
    if (!wuffs_mv8__decoder__rows_ok(d)) return false;
  }
  for (unsigned i = 1; i < r->count; ++i) {
    struct vp8_worker* w = &r->workers[i];
    AcquireSRWLockExclusive(&w->lock);
    w->running = true;
    WakeConditionVariable(&w->changed);
    ReleaseSRWLockExclusive(&w->lock);
  }
  vp8_render_rows(&r->workers[0]);
  for (unsigned i = 1; i < r->count; ++i) {
    struct vp8_worker* w = &r->workers[i];
    AcquireSRWLockExclusive(&w->lock);
    while (w->running) SleepConditionVariableSRW(&w->changed, &w->lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&w->lock);
  }
  if (r->failed) return false;
  wuffs_mv8__decoder__finish_rows(d);
  return true;
}

static unsigned vp8_row_workers(unsigned requested, unsigned parts,
                                unsigned width, unsigned height) {
  // Small pictures and rows too short for overlap stay serial.
  if (width * height < 2048 || height < 16 || requested < 2 ||
      parts < 2 || width < 4 * VP8_GROUP) return 1;
  return requested >= 4 && parts >= 4 && width >= 8 * VP8_GROUP ? 4 : 2;
}

static wuffs_base__status vp8_reconstruct(struct vp8_rows** owner, unsigned threads,
                                          wuffs_mv8__decoder* d, wuffs_base__slice_u8 src,
                                          wuffs_base__slice_u8 dst, wuffs_base__slice_u8 last,
                                          wuffs_base__slice_u8 gold, wuffs_base__slice_u8 alt) {
  wuffs_base__status st = wuffs_mv8__decoder__prepare(d, src, dst, last, gold, alt);
  if (st.repr) return st;
  unsigned width = (wuffs_mv8__decoder__coded_width(d) + 15) / 16;
  unsigned height = (wuffs_mv8__decoder__coded_height(d) + 15) / 16;
  unsigned count = vp8_row_workers(threads, wuffs_mv8__decoder__partitions(d), width, height);
  // Thumbnail decoders run at low priority. Keep them on their own thread.
  if (count > 1 && GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_NORMAL) {
    if (!*owner) *owner = calloc(1, sizeof **owner);
    struct vp8_rows* r = *owner;
    if (r) {
      r->count = count;
      if (vp8_allocate_rows(r, (size_t)width * height)) {
        r->width = width;
        r->height = height;
        r->dst = dst;
        r->last = last;
        r->gold = gold;
        r->alt = alt;
        if (!vp8_run_rows(r, d)) return wuffs_base__make_status(wuffs_mv8__error__truncated_input);
        return st;
      }
      vp8_free_rows(r);
      *owner = NULL;
    }
  }
  // Resource failure precedes mode decoding. The normal serial path can
  // therefore reuse the parsed header without rewinding decoder state.
  return wuffs_mv8__decoder__reconstruct_frame(d, dst, last, gold, alt);
}
