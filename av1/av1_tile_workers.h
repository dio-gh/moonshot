// Persistent workers for the temporal host's independent AV1 tile jobs.
// Included by av1_temporal.c after the generated types and buffer helper.

#ifdef _WIN32
#include <process.h>
typedef CRITICAL_SECTION av1_tile_mutex;
typedef CONDITION_VARIABLE av1_tile_condition;
typedef HANDLE av1_tile_thread;
#else
#include <pthread.h>
typedef pthread_mutex_t av1_tile_mutex;
typedef pthread_cond_t av1_tile_condition;
typedef pthread_t av1_tile_thread;
#endif

enum { AV1_MAX_TILE_THREADS = 64 };

struct av1_tile_pool;

typedef struct {
  struct av1_tile_pool* pool;
  av1_tile_thread thread;
  wuffs_av1__frame_prefix* reader;
  byte_buffer scratch;
  const char* error;
  uint32_t failed_job;
  uint32_t check_flags;
  unsigned index;
  unsigned first_job;
  unsigned completed_jobs;
} av1_tile_worker;

typedef const char* (*av1_pool_job)(av1_tile_worker*, uint32_t);

typedef struct av1_tile_pool {
  av1_tile_mutex mutex;
  av1_tile_condition jobs_ready;
  av1_tile_condition replay_ready;
  av1_tile_condition owner_ready;
  av1_tile_worker workers[AV1_MAX_TILE_THREADS];
  byte_buffer result;
  byte_buffer key_plans;
  wuffs_av1__frame_prefix* caller_clone;
  const wuffs_av1__frame_prefix* prepared;
  wuffs_base__slice_u8 input;
  wuffs_base__slice_u8 work;
  wuffs_base__slice_u8 references;
  wuffs_base__slice_u8 cell;
  wuffs_base__slice_u8 motion;
  wuffs_base__slice_u8 motion_bank;
  wuffs_av1__frame_prefix* filters;  // Read-only during each band pass.
  size_t scratch_length;
  av1_pool_job run_job;
  void* context;
  uint64_t generation;
  uint32_t next_job;
  uint32_t jobs;
  unsigned created;  // Background threads, excluding the caller in lane 0.
  unsigned borrowed;  // Total available lanes in a non-owning frame group.
  unsigned active;
  unsigned issued;
  unsigned completed;
  bool stopping;
} av1_tile_pool;

static void av1_tile_lock(av1_tile_pool* pool) {
#ifdef _WIN32
  EnterCriticalSection(&pool->mutex);
#else
  pthread_mutex_lock(&pool->mutex);
#endif
}

static void av1_tile_unlock(av1_tile_pool* pool) {
#ifdef _WIN32
  LeaveCriticalSection(&pool->mutex);
#else
  pthread_mutex_unlock(&pool->mutex);
#endif
}

static void av1_tile_wait(av1_tile_condition* condition, av1_tile_mutex* mutex) {
#ifdef _WIN32
  SleepConditionVariableCS(condition, mutex, INFINITE);
#else
  pthread_cond_wait(condition, mutex);
#endif
}

static void av1_tile_notify_all(av1_tile_condition* condition) {
#ifdef _WIN32
  WakeAllConditionVariable(condition);
#else
  pthread_cond_broadcast(condition);
#endif
}

static void av1_tile_notify_one(av1_tile_condition* condition) {
#ifdef _WIN32
  WakeConditionVariable(condition);
#else
  pthread_cond_signal(condition);
#endif
}

static const char* av1_decode_tile_job(av1_tile_worker* worker, uint32_t tile) {
  av1_tile_pool* pool = worker->pool;
  return wuffs_av1__frame_prefix__decode_frame_tile_to_cell(
             worker->reader, pool->input, pool->work, pool->references,
             wuffs_base__make_slice_u8(worker->scratch.data, pool->scratch_length),
             pool->cell, pool->motion, tile).repr;
}

static const char* av1_setup_band_job(av1_tile_worker* worker, uint32_t band) {
  av1_tile_pool* pool = worker->pool;
  return wuffs_av1__frame_prefix__setup_frame_band(
             pool->filters, pool->work, pool->motion_bank, pool->motion, band).repr;
}

static const char* av1_check_band_job(av1_tile_worker* worker, uint32_t band) {
  worker->check_flags |= wuffs_av1__frame_prefix__check_deblock_band(
      worker->pool->filters, worker->pool->work, band);
  return NULL;
}

static const char* av1_deblock_band_job(av1_tile_worker* worker, uint32_t band) {
  return wuffs_av1__frame_prefix__deblock_frame_band_to_cell(
             worker->pool->filters, worker->pool->work, worker->pool->cell, band).repr;
}

static const char* av1_cdef_band_job(av1_tile_worker* worker, uint32_t band) {
  return wuffs_av1__frame_prefix__filter_frame_cdef_band_to_cell(
             worker->pool->filters, worker->pool->work, worker->pool->cell, band).repr;
}

static const char* av1_restore_band_job(av1_tile_worker* worker, uint32_t band) {
  return wuffs_av1__frame_prefix__restore_frame_band_to_cell(
             worker->pool->filters, worker->pool->work, worker->pool->cell, band).repr;
}

static void av1_run_pool_jobs(av1_tile_worker* worker) {
  av1_tile_pool* pool = worker->pool;
  if (pool->prepared) {
    // The owner remains frozen until the join, including its selected CDF.
    // Each lane copies its own state and starts work without a clone barrier.
    memcpy(worker->reader, pool->prepared, sizeof *worker->reader);
  }
  // Give each participating worker a job before distributing the rest.
  uint32_t job = worker->first_job;
  for (;;) {
    const char* error = pool->run_job(worker, job);
    if (error) {
      worker->error = error;
      worker->failed_job = job;
      return;
    }
    worker->completed_jobs++;

    if (pool->active == pool->jobs) {
      return;
    }
    av1_tile_lock(pool);
    job = pool->next_job;
    if (job < pool->jobs) {
      pool->next_job++;
    }
    av1_tile_unlock(pool);
    if (job == pool->jobs) {
      return;
    }
  }
}

static void av1_tile_participate(av1_tile_pool* pool) {
  uint64_t generation = 0;
  av1_tile_lock(pool);
  for (;;) {
    while (!pool->stopping && generation == pool->generation) {
      av1_tile_wait(&pool->jobs_ready, &pool->mutex);
    }
    if (pool->stopping) {
      av1_tile_unlock(pool);
      return;
    }
    generation = pool->generation;
    if (pool->issued >= pool->active) {
      continue;
    }
    // Give each waking thread one distinct job lane. Idle threads need
    // not run just to discover that their fixed lane was not requested.
    av1_tile_worker* lane = &pool->workers[pool->issued++];
    av1_tile_unlock(pool);
    av1_run_pool_jobs(lane);
    av1_tile_lock(pool);
    if (++pool->completed == pool->active - 1) {
      av1_tile_notify_one(&pool->owner_ready);
    }
  }
}

#ifdef _WIN32
static unsigned __stdcall av1_tile_worker_main(void* opaque) {
#else
static void* av1_tile_worker_main(void* opaque) {
#endif
  av1_tile_worker* worker = opaque;
  av1_tile_participate(worker->pool);
  return 0;
}

static av1_tile_pool* av1_tile_pool_create(void) {
  av1_tile_pool* pool = calloc(1, sizeof *pool);
  if (!pool) {
    return NULL;
  }
#ifdef _WIN32
  if (!InitializeCriticalSectionEx(&pool->mutex, 0, 0)) {
    free(pool);
    return NULL;
  }
  InitializeConditionVariable(&pool->jobs_ready);
  InitializeConditionVariable(&pool->owner_ready);
  InitializeConditionVariable(&pool->replay_ready);
#else
  if (pthread_mutex_init(&pool->mutex, NULL)) {
    free(pool);
    return NULL;
  }
  if (pthread_cond_init(&pool->jobs_ready, NULL)) {
    pthread_mutex_destroy(&pool->mutex);
    free(pool);
    return NULL;
  }
  if (pthread_cond_init(&pool->owner_ready, NULL)) {
    pthread_cond_destroy(&pool->jobs_ready);
    pthread_mutex_destroy(&pool->mutex);
    free(pool);
    return NULL;
  }
  if (pthread_cond_init(&pool->replay_ready, NULL)) {
    pthread_cond_destroy(&pool->owner_ready);
    pthread_cond_destroy(&pool->jobs_ready);
    pthread_mutex_destroy(&pool->mutex);
    free(pool);
    return NULL;
  }
#endif
  for (unsigned i = 0; i < AV1_MAX_TILE_THREADS; i++) {
    pool->workers[i].pool = pool;
    pool->workers[i].index = i;
  }
  return pool;
}

static void av1_tile_pool_stop(av1_tile_pool* pool) {
  av1_tile_lock(pool);
  pool->stopping = true;
  av1_tile_notify_all(&pool->jobs_ready);
  av1_tile_unlock(pool);
}

static void av1_tile_pool_destroy(av1_tile_pool* pool) {
  if (!pool) {
    return;
  }
  av1_tile_pool_stop(pool);
  for (unsigned i = 1; i <= pool->created; i++) {
#ifdef _WIN32
    WaitForSingleObject(pool->workers[i].thread, INFINITE);
    CloseHandle(pool->workers[i].thread);
#else
    pthread_join(pool->workers[i].thread, NULL);
#endif
  }
  for (unsigned i = 0; i < AV1_MAX_TILE_THREADS; i++) {
    free(pool->workers[i].scratch.data);
    if (i != 0) {
      free(pool->workers[i].reader);
    }
  }
  free(pool->result.data);
  free(pool->key_plans.data);
  free(pool->caller_clone);
#ifdef _WIN32
  DeleteCriticalSection(&pool->mutex);
#else
  pthread_cond_destroy(&pool->replay_ready);
  pthread_cond_destroy(&pool->owner_ready);
  pthread_cond_destroy(&pool->jobs_ready);
  pthread_mutex_destroy(&pool->mutex);
#endif
  free(pool);
}

static bool av1_tile_pool_grow(av1_tile_pool* pool, unsigned active) {
  if (pool->borrowed) {
    return active <= pool->borrowed;
  }
  while (pool->created + 1 < active) {
    av1_tile_worker* worker = &pool->workers[pool->created + 1];
#ifdef _WIN32
    uintptr_t handle = _beginthreadex(NULL, 0, av1_tile_worker_main, worker, 0, NULL);
    if (!handle) {
      return false;
    }
    worker->thread = (HANDLE)handle;
#else
    if (pthread_create(&worker->thread, NULL, av1_tile_worker_main, worker)) {
      return false;
    }
#endif
    pool->created++;
  }
  return true;
}

static const char* av1_tile_pool_run(
    av1_tile_pool* pool, unsigned threads, uint32_t jobs, wuffs_av1__frame_prefix* reader,
    size_t scratch_length, av1_pool_job run_job) {
  if (!jobs) {
    return "invalid worker job count";
  }
  unsigned active = threads < jobs ? threads : jobs;
  // Avoid serially populating a large set of independent tile clones.
  // Two lanes only need one copy, and a key parser owns the real receiver.
  pool->prepared = NULL;
  if (reader && run_job == av1_decode_tile_job && active >= 4) {
    if (!pool->caller_clone) {
      pool->caller_clone = malloc(sizeof *pool->caller_clone);
    }
    if (pool->caller_clone) {
      pool->prepared = reader;
    }
  }
  pool->workers[0].reader = pool->prepared ? pool->caller_clone : reader;
  // Tile jobs clone a prepared frame. Frame jobs supply their own snapshots
  // and band jobs read the immutable joined receiver with local scratch.
  for (unsigned i = 0; i < active; i++) {
    av1_tile_worker* worker = &pool->workers[i];
    if (i != 0 && reader) {
      if (!worker->reader) {
        worker->reader = malloc(sizeof *worker->reader);
      }
      if (!worker->reader) {
        return "could not allocate tile decoder";
      }
      if (!pool->prepared) {
        memcpy(worker->reader, reader, sizeof *reader);
      }
    }
    if (!reserve_bytes(&worker->scratch, scratch_length)) {
      return "could not allocate tile scratch";
    }
    worker->first_job = i;
    worker->completed_jobs = 0;
    worker->check_flags = 0;
    worker->error = NULL;
    worker->failed_job = UINT32_MAX;
  }
  // Give the caller and the first waking lanes the largest compressed
  // tiles. Let the OS choose cores. Only reorder a single wave, so every
  // job still runs even on error and the join still reports the lowest
  // failing raster index. Stable ties preserve the original order.
  if (reader && run_job == av1_decode_tile_job && active == jobs && active > 1) {
    uint32_t sizes[AV1_MAX_TILE_THREADS];
    for (unsigned i = 0; i < active; ++i) {
      uint32_t size = wuffs_av1__frame_prefix__frame_tile_size(reader, i);
      unsigned j = i;
      while (j && sizes[j - 1] < size) {
        sizes[j] = sizes[j - 1];
        pool->workers[j].first_job = pool->workers[j - 1].first_job;
        --j;
      }
      sizes[j] = size;
      pool->workers[j].first_job = i;
    }
  }
  if (!av1_tile_pool_grow(pool, active)) {
    return "could not start tile worker";
  }
  av1_tile_lock(pool);
  pool->scratch_length = scratch_length;
  pool->run_job = run_job;
  pool->next_job = active;
  pool->jobs = jobs;
  pool->active = active;
  pool->issued = 1;
  pool->completed = 0;
  // A serial tile or a single band needs no background wake-up.
  if (active > 1) {
    pool->generation++;
    if (2 * (active - 1) < pool->created) {
      for (unsigned i = 1; i < active; i++) {
        av1_tile_notify_one(&pool->jobs_ready);
      }
    } else {
      av1_tile_notify_all(&pool->jobs_ready);
    }
  }
  av1_tile_unlock(pool);

  av1_run_pool_jobs(&pool->workers[0]);
  av1_tile_lock(pool);
  while (pool->completed != active - 1) {
    av1_tile_wait(&pool->owner_ready, &pool->mutex);
  }
  av1_tile_unlock(pool);

  // Report the same first failing job as the serial raster walk.
  uint32_t failed_job = UINT32_MAX;
  const char* error = NULL;
  for (unsigned i = 0; i < active; i++) {
    const av1_tile_worker* worker = &pool->workers[i];
    if (worker->failed_job < failed_job) {
      failed_job = worker->failed_job;
      error = worker->error;
    }
  }
  return error;
}

static const char* av1_tile_pool_filter(av1_tile_pool* pool, unsigned threads,
                                       wuffs_av1__frame_prefix* reader) {
  uint32_t bands = wuffs_av1__frame_prefix__frame_deblock_band_count(reader);
  wuffs_base__status status;
  pool->filters = reader;
  // Two pool launches are expensive relative to a small picture.
  uint64_t area = (uint64_t)wuffs_av1__frame_prefix__width(reader) *
                  wuffs_av1__frame_prefix__height(reader);
  bool parallel = bands >= 2 && threads >= 2 && area >= 512 * 1024;
  if (parallel) {
    if (area >= 4 * 1024 * 1024 && wuffs_av1__frame_prefix__bit_depth(reader) == 8 &&
        av1_coded_inter(wuffs_av1__frame_prefix__frame_type(reader))) {
      const char* error = av1_tile_pool_run(pool, threads, bands, NULL, 0, av1_check_band_job);
      if (error) return error;
      uint32_t flags = 0;
      for (unsigned i = 0; i < pool->active; ++i) flags |= pool->workers[i].check_flags;
      status = wuffs_av1__frame_prefix__commit_deblock_checks(reader, bands, flags, pool->cell.len);
    } else {
      status = wuffs_av1__frame_prefix__prepare_frame_deblock_to_cell(reader, pool->work, pool->cell);
    }
    // The full-plane high-depth check can reject padding which the serial
    // edge walk never inspects. No writes have occurred on rejection.
    if (status.repr == wuffs_base__error__bad_argument &&
        wuffs_av1__frame_prefix__bit_depth(reader) > 8) {
      parallel = false;
    } else if (status.repr) {
      return status.repr;
    }
  }
  if (parallel) {
    // A vertical edge can update several columns but stays within its
    // own four rows. Join all vertical jobs before reversing the axes.
    for (unsigned pass = 0; pass < 2; pass++) {
      const char* error = av1_tile_pool_run(pool, threads, bands, NULL, 0, av1_deblock_band_job);
      if (error) {
        return error;
      }
      status = wuffs_av1__frame_prefix__commit_frame_deblock(reader, bands);
      if (status.repr) {
        return status.repr;
      }
    }
  } else {
    status = wuffs_av1__frame_prefix__prepare_frame_cdef_to_cell(reader, pool->work, pool->cell);
    if (status.repr) {
      return status.repr;
    }
  }

  bands = wuffs_av1__frame_prefix__frame_cdef_band_count(reader);
  if (bands) {
    const char* error = av1_tile_pool_run(pool, threads, bands, NULL, 0, av1_cdef_band_job);
    if (error) {
      return error;
    }
  }
  status = wuffs_av1__frame_prefix__commit_frame_cdef(reader, bands);
  if (status.repr) {
    return status.repr;
  }

  bands = wuffs_av1__frame_prefix__frame_restoration_band_count(reader);
  if (bands) {
    const char* error = av1_tile_pool_run(pool, threads, bands, NULL, 0, av1_restore_band_job);
    if (error) {
      return error;
    }
  }
  return wuffs_av1__frame_prefix__commit_frame_restoration(reader, bands).repr;
}

#include "av1_key_rows.h"

static const char* av1_tile_pool_reconstruct(av1_tile_pool* pool, unsigned threads, uint32_t tiles,
                                             wuffs_av1__frame_prefix* reader) {
  uint64_t scratch_length = wuffs_av1__frame_prefix__frame_tile_scratch_len(reader);
  uint64_t result_length = wuffs_av1__frame_prefix__frame_tile_result_len(reader);
  if (scratch_length > SIZE_MAX || !result_length || result_length > SIZE_MAX ||
      !reserve_bytes(&pool->result, (size_t)result_length)) {
    return "could not allocate tile results";
  }
  const char* error = av1_tile_pool_run(
      pool, threads, tiles, reader, (size_t)scratch_length, av1_decode_tile_job);
  if (error) {
    return error;
  }
  wuffs_base__slice_u8 result = wuffs_base__make_slice_u8(pool->result.data, (size_t)result_length);
  for (unsigned i = pool->prepared ? 0 : 1; i < pool->active; i++) {
    if (!pool->workers[i].completed_jobs) {
      continue;
    }
    wuffs_base__status status = wuffs_av1__frame_prefix__export_frame_tiles(pool->workers[i].reader, result);
    if (status.repr) {
      return status.repr;
    }
    status = wuffs_av1__frame_prefix__merge_frame_tiles(reader, result);
    if (status.repr) {
      return status.repr;
    }
  }
  return NULL;
}

static const char* av1_tile_pool_decode(
    av1_tile_pool* pool, unsigned threads, uint32_t tiles, wuffs_av1__frame_prefix* reader,
    wuffs_base__slice_u8 input, wuffs_base__slice_u8 dst, wuffs_base__slice_u8 work,
    wuffs_base__slice_u8 references, wuffs_base__slice_u8 reference_motion,
    wuffs_base__slice_u8 motion) {
  // The host publishes the two free cells only after all jobs join.
  bool parallel_setup = threads >= 2 && dst.len >= 4 * 1024 * 1024;
  bool intra = av1_coded_intra(wuffs_av1__frame_prefix__frame_type(reader));
  wuffs_base__status status = intra
      ? wuffs_av1__frame_prefix__prepare_key_tiles_to_cell(reader, input, work, dst.len)
      : parallel_setup
      ? wuffs_av1__frame_prefix__begin_frame_tiles_to_cell(
            reader, input, work, references, reference_motion, dst.len, motion)
      : wuffs_av1__frame_prefix__prepare_frame_tiles_to_cell(
            reader, input, work, references, reference_motion, dst.len, motion);
  if (status.repr) {
    return status.repr;
  }
  pool->input = input;
  pool->work = work;
  pool->references = references;
  pool->cell = dst;
  pool->motion = motion;
  av1_key_rows rows = {0};
  const char* error;
  uint32_t bands = wuffs_av1__frame_prefix__frame_setup_band_count(reader);
  if (bands) {
    pool->motion_bank = reference_motion;
    pool->filters = reader;
    error = av1_tile_pool_run(pool, threads, bands, NULL, 0, av1_setup_band_job);
    if (error) return error;
    status = wuffs_av1__frame_prefix__commit_frame_setup(reader, bands);
    if (status.repr) return status.repr;
  }
  if (tiles == 1 && av1_key_rows_reserve(pool, &rows, reader, threads)) {
    error = av1_key_rows_decode(pool, &rows, reader);
  } else {
    error = av1_tile_pool_reconstruct(pool, threads, tiles, reader);
  }
  if (error) {
    return error;
  }
#if defined(WUFFS_AV1_PLAYER) && defined(MS_TRACE)
  // Actual distinct reconstruction lanes, including the caller. Setup,
  // deblocking, CDEF and restoration can independently use more workers.
  unsigned lanes = rows.completed ? 1 : pool->active;
  for (uint64_t bits = rows.replay_lanes; bits; bits &= bits - 1) lanes++;
  MS_TRACE(AV1_RECONSTRUCT, threads, lanes, tiles, rows.completed);
#endif
  error = av1_tile_pool_filter(pool, threads, reader);
  if (error) {
    return error;
  }
  return wuffs_av1__frame_prefix__finish_frame_tiles(reader, dst, work, motion).repr;
}
