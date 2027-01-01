// Optional AV2 scheduling for a single-owner packet decoder. Include
// after wuffs-av2.c. The Wuffs state machine partitions independence
// domains, checks all bitstream-controlled coordinates and commits only
// after an all-success barrier. There is no process-global scheduler.
#ifndef MOONSHOT_AV2_PARALLEL_H
#define MOONSHOT_AV2_PARALLEL_H
#include <windows.h>
#include <process.h>
#include <stdlib.h>

enum { AV2_LANE_LIMIT = 16, AV2_BATCH_LIMIT = 2048 };
typedef wuffs_base__status (*av2_job_function)(void*, unsigned, unsigned);
struct av2_parallel;
struct av2_helper {
  struct av2_parallel* pool;
  HANDLE thread;
  unsigned lane;
};
struct av2_parallel {
  SRWLOCK lock;
  CONDITION_VARIABLE ready, done;
  struct av2_helper helpers[AV2_LANE_LIMIT - 1];
  unsigned requested, created;
  struct av2_inter_lane* inter_lanes;
  bool inter_disabled;
  bool stopping;
  // Only touched under lock. A claimed job holds a lease on context
  // until its callback returns and it retires under the same lock.
  av2_job_function run;
  void* context;
  unsigned next, count, running, first_error, lanes;
  wuffs_base__status error;
  // Owner-only summary. A bit represents a lane that actually ran.
  unsigned last_lanes;
  uint64_t waves, jobs;
};

static const char av2_parallel_cancelled[] = "#av2: request superseded";

// Enter and leave with lock held. Invoke callbacks without it.
static void av2_parallel_claim(struct av2_parallel* p, unsigned lane) {
  unsigned job = p->next++;
  av2_job_function run = p->run;
  void* context = p->context;
  ++p->running;
  p->lanes |= 1u << lane;
  ReleaseSRWLockExclusive(&p->lock);
  wuffs_base__status status = run(context, lane, job);
  AcquireSRWLockExclusive(&p->lock);
  if (status.repr && job < p->first_error) {
    // All lower indices are already claimed. Complete those jobs to
    // preserve deterministic failure order even under out-of-order exit.
    p->first_error = job;
    p->error = status;
    p->next = p->count;
  }
  --p->running;
  if (!p->running && p->next == p->count) {
    WakeConditionVariable(&p->done);
  }
}

static unsigned __stdcall av2_parallel_helper_main(void* cookie) {
  struct av2_helper* h = (struct av2_helper*)cookie;
  struct av2_parallel* p = h->pool;
  AcquireSRWLockExclusive(&p->lock);
  for (;;) {
    while (!p->stopping && p->next == p->count) {
      SleepConditionVariableSRW(&p->ready, &p->lock, INFINITE, 0);
    }
    if (p->stopping) {
      ReleaseSRWLockExclusive(&p->lock);
      return 0;
    }
    av2_parallel_claim(p, h->lane);
  }
}

static struct av2_parallel* av2_parallel_create(unsigned threads) {
  if (!threads) {
    DWORD_PTR available = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &available, &system)) {
      while (available) {
        ++threads;
        available &= available - 1;
      }
    }
  }
  if (threads <= 1) return NULL;
  struct av2_parallel* p = (struct av2_parallel*)calloc(1, sizeof(*p));
  if (p) {
    InitializeSRWLock(&p->lock);
    InitializeConditionVariable(&p->ready);
    InitializeConditionVariable(&p->done);
    p->requested = threads < AV2_LANE_LIMIT ? threads : AV2_LANE_LIMIT;
  }
  return p;
}

// Allocate helpers on first demand. Resource pressure merely reduces
// parallelism. The caller can process any unclaimed jobs on lane zero.
static bool av2_parallel_submit(struct av2_parallel* p, unsigned count,
                               av2_job_function run, void* context) {
  if (!p || !run || !count || count > AV2_BATCH_LIMIT) return false;
  AcquireSRWLockExclusive(&p->lock);
  if (p->run || p->stopping) {
    ReleaseSRWLockExclusive(&p->lock);
    return false;
  }
  while (p->created + 1 < p->requested && p->created + 1 < count) {
    struct av2_helper* h = &p->helpers[p->created];
    h->pool = p;
    h->lane = p->created + 1;
    h->thread = (HANDLE)_beginthreadex(NULL, 0, av2_parallel_helper_main, h, 0, NULL);
    if (!h->thread) {
      p->requested = p->created + 1;
      break;
    }
    ++p->created;
  }
  p->context = context;
  p->run = run;
  p->error = wuffs_base__make_status(NULL);
  p->first_error = count;
  p->lanes = 0;
  p->next = 0;
  p->count = count;
  WakeAllConditionVariable(&p->ready);
  ReleaseSRWLockExclusive(&p->lock);
  return true;
}

static wuffs_base__status av2_parallel_join(struct av2_parallel* p,
                                           bool (*keep_going)(void*), void* context) {
  bool cancelled = false;
  AcquireSRWLockExclusive(&p->lock);
  for (;;) {
    if (keep_going && !cancelled) {
      ReleaseSRWLockExclusive(&p->lock);
      cancelled = !keep_going(context);
      AcquireSRWLockExclusive(&p->lock);
      if (cancelled) p->next = p->count;
    }
    if (p->next < p->count) {
      av2_parallel_claim(p, 0);
    } else if (p->running) {
      SleepConditionVariableSRW(&p->done, &p->lock, INFINITE, 0);
    } else {
      break;
    }
  }
  wuffs_base__status result = p->error;
  p->last_lanes = p->lanes;
  p->run = NULL;
  p->context = NULL;
  ReleaseSRWLockExclusive(&p->lock);
  return cancelled ? wuffs_base__make_status(av2_parallel_cancelled) : result;
}

// Prediction and reconstruction jobs share the existing pool with
// postfilters. Only the owner advances entropy and frame state. Each
// lane owns a decoder for scratch and a single bounded packet. See
// p01_prefilter.wuffs for the descriptor size and independence checks.
struct av2_inter_lane {
  wuffs_av2__decoder receiver;
  uint8_t bytes[197120];
};
struct av2_inter_batch {
  struct av2_inter_lane* lanes;
  wuffs_av2__decoder* owner;
  wuffs_base__slice_u8 dst, work;
};

static wuffs_base__status av2_inter_task(void* p, unsigned lane, unsigned job) {
  struct av2_inter_batch* b = (struct av2_inter_batch*)p;
  struct av2_inter_lane* w = &b->lanes[lane];
  size_t n = wuffs_av2__decoder__prefilter_len(b->owner, job);
  if (!n || n > sizeof w->bytes)
    return wuffs_base__make_status(wuffs_av2__error__bad_av2_call_sequence);
  wuffs_base__slice_u8 bytes = wuffs_base__make_slice_u8(w->bytes, n);
  wuffs_base__status st = wuffs_av2__decoder__prefilter_copy(b->owner, bytes, job, b->dst);
  if (st.repr) return st;
  return wuffs_av2__decoder__prefilter_execute(&w->receiver, bytes, b->dst, b->work);
}

// Provision before opting in, so allocation failure can leave ordinary
// serial block processing and parallel postfiltering available.
static bool av2_inter_init(struct av2_parallel* p) {
  if (p->inter_lanes) return true;
  if (p->requested > AV2_LANE_LIMIT) return false;
  struct av2_inter_lane* lanes = (struct av2_inter_lane*)calloc(p->requested, sizeof(*lanes));
  if (!lanes) return false;
  for (unsigned i = 0; i < p->requested; ++i) {
    wuffs_av2__inter_filter* mc = &lanes[i].receiver.private_data.f_mc;
    if (wuffs_av2__inter_filter__initialize(mc, sizeof *mc, WUFFS_VERSION, 0).repr) {
      free(lanes);
      return false;
    }
  }
  p->inter_lanes = lanes;
  return true;
}

static wuffs_base__status av2_inter_release(struct av2_parallel* p,
    wuffs_av2__decoder* d, wuffs_base__slice_u8 src, wuffs_base__slice_u8 dst,
    wuffs_base__slice_u8 work, bool (*keep_going)(void*), void* context) {
  unsigned n = wuffs_av2__decoder__prefilter_count(d);
  wuffs_base__status st = wuffs_base__make_status(NULL);
  struct av2_inter_batch batch = { p->inter_lanes, d, dst, work };
  if (!n || n > 32 || !batch.lanes) {
    st = wuffs_base__make_status(wuffs_av2__error__bad_av2_call_sequence);
  } else if (keep_going && !keep_going(context)) {
    st = wuffs_base__make_status(av2_parallel_cancelled);
  } else if (n == 1) {
    st = av2_inter_task(&batch, 0, 0);
  } else if (av2_parallel_submit(p, n, av2_inter_task, &batch)) {
    st = av2_parallel_join(p, keep_going, context);
  } else {
    st = wuffs_base__make_status(wuffs_av2__error__bad_av2_call_sequence);
  }
  return wuffs_av2__decoder__prefilter_join(d, src, dst, work, st);
}

static void av2_parallel_destroy(struct av2_parallel* p) {
  if (!p) return;
  AcquireSRWLockExclusive(&p->lock);
  p->stopping = true;
  p->next = p->count;
  WakeAllConditionVariable(&p->ready);
  ReleaseSRWLockExclusive(&p->lock);
  for (unsigned i = 0; i < p->created; ++i) {
    HANDLE thread = p->helpers[i].thread;
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
  }
  free(p->inter_lanes);
  free(p);
}

struct av2_parallel_post {
  wuffs_av2__decoder* decoder;
  wuffs_base__slice_u8 store, work;
};

static wuffs_base__status av2_parallel_post_job(void* ctx, unsigned lane, unsigned job) {
  struct av2_parallel_post* b = (struct av2_parallel_post*)ctx;
  return wuffs_av2__decoder__post_job(b->decoder, b->store, b->work, lane, job);
}

// For a fresh packet decoder, create the scheduler once before the
// first packet and keep it through EOF. The caller initializes lr[0]
// in either mode. No source, work buffer or callback survives the call.
static wuffs_base__status av2_parallel_step(
    struct av2_parallel* p, wuffs_av2__decoder* d, wuffs_base__slice_u8 src,
    wuffs_base__slice_u8 store, wuffs_base__slice_u8 work, bool last,
    bool (*keep_going)(void*), void* context) {
  if (p && !d->private_data.f_drv.private_impl.f_stream &&
      !d->private_data.f_pf.private_impl.f_parallel) {
    for (unsigned i = 1; i < p->requested; ++i) {
      wuffs_av2__lr_filter* lr = &d->private_data.f_lr[i];
      wuffs_base__status st = wuffs_av2__lr_filter__initialize(lr, sizeof(*lr), WUFFS_VERSION, 0);
      if (st.repr) return st;
    }
    wuffs_base__status st = wuffs_av2__decoder__post_enable(d);
    if (st.repr) return st;
  }
  if (p && !p->inter_disabled && wuffs_av2__decoder__prefilter_ready(d)) {
    if (av2_inter_init(p)) {
      wuffs_base__status st = wuffs_av2__decoder__prefilter_enable(d);
      if (st.repr) return st;
    } else {
      p->inter_disabled = true;
    }
  }
  wuffs_base__status result = wuffs_av2__decoder__feed_step(d, src, store, work, last);
  while (result.repr == wuffs_av2__note__av2_prefilter_pending) {
    result = av2_inter_release(p, d, src, store, work, keep_going, context);
  }
  while (result.repr == wuffs_av2__note__av2_postfilter_pending) {
    struct av2_parallel_post batch = { d, store, work };
    unsigned count = d->private_data.f_pf.private_impl.f_jobs;
    if (keep_going && !keep_going(context)) {
      result = wuffs_base__make_status(av2_parallel_cancelled);
    } else if (av2_parallel_submit(p, count, av2_parallel_post_job, &batch)) {
      result = av2_parallel_join(p, keep_going, context);
      ++p->waves;
      p->jobs += count;
#ifdef MOONSHOT_AV2_POST_TRACE
      MOONSHOT_AV2_POST_TRACE(d->private_data.f_pf.private_impl.f_stage,
                             count, p->created + 1, p->last_lanes);
#endif
    } else {
      result = wuffs_base__make_status(wuffs_av2__error__bad_av2_call_sequence);
    }
    result = wuffs_av2__decoder__post_join(d, store, work, result);
  }
  return result;
}
#endif

