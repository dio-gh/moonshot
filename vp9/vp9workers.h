// Optional host worker pool for VP9 tiles, superblock rows and planes.
// Included by vp9sequence.c after the generated types and buffer helpers.

#ifdef _WIN32
#include <process.h>
typedef CRITICAL_SECTION tile_mutex;
typedef CONDITION_VARIABLE tile_condition;
typedef HANDLE tile_thread;
#else
#include <pthread.h>
typedef pthread_mutex_t tile_mutex;
typedef pthread_cond_t tile_condition;
typedef pthread_t tile_thread;
#endif

enum { MAX_TILE_THREADS = 64 };
enum { MAX_ROW_COMMAND_BYTES = 32 * 1024 * 1024 };
// Superblock rows of the largest supported picture, and the condition
// variables they share for loop-filter waits (row r waits on row r - 1).
enum { MAX_FILTER_ROWS = 128, FILTER_CONDITIONS = 16 };

#ifdef VP9_FILTER_TIMING
// Diagnostic build only: picture decode time and the part after the tiles
// or row batch joined (filtering, or its residue when overlapped).
static uint64_t timing_pictures, timing_total, timing_after_join, timing_join;
#define TIMING_JOINED() (timing_join = timer_ticks())
#else
#define TIMING_JOINED() ((void)0)
#endif

struct tile_pool;

struct tile_worker {
  struct tile_pool* pool;
  tile_thread thread;
  wuffs_vp9first__lossy_decoder decoder;
  struct buffer result;
  wuffs_base__status status;
  unsigned index;
  unsigned decoded;
  uint32_t failed_job;
};

struct tile_batch {
  wuffs_base__slice_u8 input;
  wuffs_base__slice_u8 references[3];
  wuffs_base__slice_u8 pixels;
  wuffs_base__slice_u8 work;
  size_t result_length;
  uint32_t job_count;
  bool filter_rows;
  bool preroll;
};

struct row_command {
  uint32_t length;
  uint32_t words[WUFFS_VP9FIRST__ROW_COMMAND_CAPACITY];
};

struct row_progress {
  uint32_t completed;
  bool running;
};

// When at least one other worker per tile can consume commands, keep the
// parser on its tile for up to four rows. Publish at most three adjacent
// superblocks at once so replay can overlap the rest of the same tile row.
enum { ROW_PARSE_ROWS = 4, ROW_PUBLISH_COLUMNS = 3 };

struct row_tile {
  wuffs_vp9first__lossy_decoder parser;
  struct row_progress rows[MAX_TILE_THREADS];
  size_t command_offset;
  uint32_t start;
  uint32_t columns;
  uint32_t parsed;
  uint32_t published;  // Atomic prefix within an active parser claim.
  uint32_t first_row;
  bool parsing;
};

struct row_job {
  struct row_tile* tile;
  struct row_command* command;
  uint32_t tile_index;
  uint32_t row;
  uint32_t column;
  uint32_t count;
  bool parse;
  bool filter;
};

struct tile_pool {
#ifdef _WIN32
  bool low_priority;
#endif
  tile_mutex mutex;
  tile_condition jobs_ready;
  tile_condition all_done;
  tile_condition row_ready;
  tile_condition filter_ready[FILTER_CONDITIONS];
  struct tile_batch batch;
  struct tile_worker* workers;
  struct row_tile* row_tiles;
  struct row_command* row_commands;
  wuffs_vp9first__lossy_decoder* row_caller;
  const wuffs_vp9first__lossy_decoder* row_owner;
  struct buffer row_result;
  size_t row_tile_capacity;
  size_t row_command_capacity;
  size_t row_remaining;
  uint32_t row_count;
  uint32_t row_window;
  uint32_t row_failed_tile;
  uint32_t row_failed_index;
  unsigned row_inflight;
  bool row_leases;
  uint32_t row_waiting;  // Atomic hint checked by an active parser.
  unsigned row_sleepers;  // Exact count under the mutex.
  uint32_t row_cursor;  // Rotate replay claims so later tiles can release filter rows.
  const char* row_error;
  // Loop-filter wavefront: superblock rows and columns, the libvpx sync
  // range, finished columns per row, and the first error. In row mode
  // filter_overlap lets row jobs filter rows behind reconstruction.
  // filter_next_row, filter_done, filter_waiting and filter_abort are
  // accessed atomically; filter_remaining and filter_error need the mutex.
  uint32_t filter_rows;
  uint32_t filter_columns;
  uint32_t filter_sync;
  uint32_t filter_next_row;
  uint32_t filter_remaining;
  uint32_t filter_abort;
  uint32_t filter_done[MAX_FILTER_ROWS];
  uint32_t filter_waiting[MAX_FILTER_ROWS];
  const char* filter_error;
  bool filter_overlap;
  bool filter_stagger;
  uint64_t generation;
  uint32_t next_job;
  unsigned created;
  unsigned active;
  unsigned completed;
  bool row_mode;
  bool stopping;
};

static void tile_pool_lock(struct tile_pool* pool) {
#ifdef _WIN32
  EnterCriticalSection(&pool->mutex);
#else
  pthread_mutex_lock(&pool->mutex);
#endif
}

static void tile_pool_unlock(struct tile_pool* pool) {
#ifdef _WIN32
  LeaveCriticalSection(&pool->mutex);
#else
  pthread_mutex_unlock(&pool->mutex);
#endif
}

static void tile_condition_wait(tile_condition* condition, tile_mutex* mutex) {
#ifdef _WIN32
  SleepConditionVariableCS(condition, mutex, INFINITE);
#else
  pthread_cond_wait(condition, mutex);
#endif
}

static void tile_condition_broadcast(tile_condition* condition) {
#ifdef _WIN32
  WakeAllConditionVariable(condition);
#else
  pthread_cond_broadcast(condition);
#endif
}

static void tile_condition_signal(tile_condition* condition) {
#ifdef _WIN32
  WakeConditionVariable(condition);
#else
  pthread_cond_signal(condition);
#endif
}

static struct row_command* row_command_at(struct tile_pool* pool,
    const struct row_tile* tile, uint32_t row, uint32_t column) {
  return &pool->row_commands[tile->command_offset +
      ((size_t)(row % pool->row_window) * tile->columns) + column];
}

static bool row_precedes_error(const struct tile_pool* pool, uint32_t tile, uint32_t index) {
  return !pool->row_error || tile < pool->row_failed_tile ||
      (tile == pool->row_failed_tile && index < pool->row_failed_index);
}

// libvpx vp9_thread_common.c get_sync_range: superblock columns per sync step.
static uint32_t filter_sync_range(uint32_t width) {
  return width < 640 ? 1 : width <= 1280 ? 2 : width <= 4096 ? 4 : 8;
}

// Atomic progress counters. Clang and GCC builtins, or Interlocked on MSVC.
static uint32_t atomic_load_u32(uint32_t* p) {
#if defined(_MSC_VER) && !defined(__clang__)
  return (uint32_t)InterlockedOr((volatile LONG*)p, 0);
#else
  return __atomic_load_n(p, __ATOMIC_SEQ_CST);
#endif
}

static void atomic_store_u32(uint32_t* p, uint32_t value) {
#if defined(_MSC_VER) && !defined(__clang__)
  InterlockedExchange((volatile LONG*)p, (LONG)value);
#else
  __atomic_store_n(p, value, __ATOMIC_SEQ_CST);
#endif
}

static uint32_t atomic_fetch_add_u32(uint32_t* p, uint32_t value) {
#if defined(_MSC_VER) && !defined(__clang__)
  return (uint32_t)InterlockedExchangeAdd((volatile LONG*)p, (LONG)value);
#else
  return __atomic_fetch_add(p, value, __ATOMIC_SEQ_CST);
#endif
}

static void cpu_relax(void) {
#if defined(_MSC_VER) || defined(_WIN32)
  YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#endif
}

// Loop-filter rows follow libvpx's lf_sync order. Step [c, e) of superblock
// row r starts after row r - 1 has finished column e, or the whole row when e
// is the last column: row r's top edges rewrite the bottom of row r - 1,
// including pixels that the vertical edges of row r - 1's next superblock
// change. Rows are claimed in order and only wait on earlier claimed rows,
// which are running, so the wavefront cannot deadlock.
enum { FILTER_SPINS = 1 << 14 };

static bool filter_step_ready(struct tile_pool* pool, uint32_t row, uint32_t end) {
  uint32_t needed = (end < pool->filter_columns) ? end + 1 : end;
  return !row || (atomic_load_u32(&pool->filter_done[row - 1]) >= needed);
}

// One step takes about 10 microseconds at 4K, well below a sleeping
// thread's wake-up latency, so spin briefly before sleeping on the
// predecessor's condition variable. Returns false after an abort.
static bool filter_wait_step(struct tile_pool* pool, uint32_t row, uint32_t end) {
  for (unsigned spin = 0; spin < FILTER_SPINS; ++spin) {
    if (atomic_load_u32(&pool->filter_abort)) {
      return false;
    }
    if (filter_step_ready(pool, row, end)) {
      return true;
    }
    cpu_relax();
  }
  tile_pool_lock(pool);
  // Publish the waiter before checking again; filter_publish_step stores
  // progress before checking for waiters, so one of them sees the other.
  atomic_store_u32(&pool->filter_waiting[row - 1], 1);
  while (!atomic_load_u32(&pool->filter_abort) && !filter_step_ready(pool, row, end)) {
    tile_condition_wait(&pool->filter_ready[(row - 1) % FILTER_CONDITIONS], &pool->mutex);
    atomic_store_u32(&pool->filter_waiting[row - 1], 1);
  }
  tile_pool_unlock(pool);
  return !atomic_load_u32(&pool->filter_abort);
}

static void filter_publish_step(struct tile_pool* pool, uint32_t row, uint32_t end) {
  atomic_store_u32(&pool->filter_done[row], end);
  if (atomic_load_u32(&pool->filter_waiting[row])) {
    tile_pool_lock(pool);
    atomic_store_u32(&pool->filter_waiting[row], 0);
    tile_condition_broadcast(&pool->filter_ready[row % FILTER_CONDITIONS]);
    tile_pool_unlock(pool);
  }
}

// Callers hold the mutex. Wake every waiter so the wavefront drains.
static void filter_fail(struct tile_pool* pool, const char* error) {
  if (!pool->filter_error) {
    pool->filter_error = error;
  }
  atomic_store_u32(&pool->filter_abort, 1);
  for (unsigned i = 0; i < FILTER_CONDITIONS; ++i) {
    tile_condition_broadcast(&pool->filter_ready[i]);
  }
}

// Filter one claimed superblock row of all three planes in sync steps.
static void filter_run_row(struct tile_pool* pool, wuffs_vp9first__lossy_decoder* decoder,
    uint32_t row) {
  const struct tile_batch* batch = &pool->batch;
  for (uint32_t column = 0; column < pool->filter_columns;) {
    uint32_t end = column + pool->filter_sync;
    // Stagger the first endpoint one column behind the preceding row.
    // The usual above-right test still governs every step, including when
    // this offset wraps back to zero.
    if (pool->filter_stagger && !column) {
      end -= row % pool->filter_sync;
    }
    if (end > pool->filter_columns) {
      end = pool->filter_columns;
    }
    if (!filter_wait_step(pool, row, end)) {
      return;
    }
    wuffs_base__status status = wuffs_vp9first__lossy_decoder__filter_frame_superblocks(
        decoder, batch->pixels, batch->work, row, column, end, 7);
    if (status.repr) {
      tile_pool_lock(pool);
      filter_fail(pool, wuffs_base__status__message(&status));
      tile_pool_unlock(pool);
      return;
    }
    filter_publish_step(pool, row, end);
    column = end;
  }
}

// Prepare the wavefront for a picture of superblock rows and columns.
static bool filter_reset(struct tile_pool* pool, uint32_t rows, uint32_t columns, uint32_t width) {
  if (!rows || !columns || (rows > MAX_FILTER_ROWS)) {
    return false;
  }
  pool->filter_rows = rows;
  pool->filter_columns = columns;
  pool->filter_sync = filter_sync_range(width);
  pool->filter_next_row = 0;
  pool->filter_remaining = rows;
  pool->filter_abort = 0;
  memset(pool->filter_done, 0, sizeof pool->filter_done);
  memset(pool->filter_waiting, 0, sizeof pool->filter_waiting);
  pool->filter_error = NULL;
  return true;
}

static bool filter_complete(struct tile_pool* pool) {
  for (uint32_t row = 0; row < pool->filter_rows; ++row) {
    if (atomic_load_u32(&pool->filter_done[row]) != pool->filter_columns) {
      return false;
    }
  }
  return true;
}

// In row mode a job filters the next whole superblock row r once row r + 1
// is reconstructed: row r + 1 predicts from row r's unfiltered bottom
// pixels, including those above and to the right, and lower rows only
// reconstruct their own superblocks. Callers hold the mutex.
static bool row_filter_job(struct tile_pool* pool, struct row_job* job) {
  if (!pool->filter_overlap || pool->row_error || atomic_load_u32(&pool->filter_abort)) {
    return false;
  }
  uint32_t row = pool->filter_next_row;
  if (row >= pool->filter_rows) {
    return false;
  }
  uint32_t reconstructed = pool->row_count;
  for (uint32_t i = 0; i < pool->batch.job_count; ++i) {
    if (pool->row_tiles[i].first_row < reconstructed) {
      reconstructed = pool->row_tiles[i].first_row;
    }
  }
  if ((row + 2 > reconstructed) && (reconstructed < pool->row_count)) {
    return false;
  }
  atomic_store_u32(&pool->filter_next_row, row + 1);
  *job = (struct row_job){.row = row, .filter = true};
  return true;
}

// Each parser owns a tile's entropy state and emits commands in raster order.
// A row's next reconstruction may run after its left and above neighbors.
// Only the active parser can write its tile's published command prefix.
// The shared mutex protects all scheduling decisions and ring retirement.
static bool tile_pool_next_row_job(struct tile_pool* pool, struct row_job* job) {
  const uint32_t run = pool->row_leases ? ROW_PUBLISH_COLUMNS :
      (pool->batch.job_count >= 4 ? 4 : 1);
  for (uint32_t i = 0; i < pool->batch.job_count; ++i) {
    struct row_tile* tile = &pool->row_tiles[i];
    if (tile->parsing) continue;
    uint32_t row = tile->parsed / tile->columns;
    if (row < pool->row_count && row < tile->first_row + pool->row_window &&
        row_precedes_error(pool, i, tile->parsed)) {
      uint32_t column = tile->parsed % tile->columns;
      uint32_t count = tile->columns - column;
      if (pool->row_leases) {
        // Claim only rows whose slots are already free. The first claim
        // starts at column zero and each successful claim ends a row.
        uint32_t limit = tile->first_row + pool->row_window;
        if (limit > pool->row_count) limit = pool->row_count;
        if (limit > row + ROW_PARSE_ROWS) limit = row + ROW_PARSE_ROWS;
        count = (limit - row) * tile->columns;
      } else if (count > run) {
        count = run;
      }
      tile->parsing = true;
      *job = (struct row_job){.tile = tile, .command = row_command_at(pool, tile, row, column),
          .tile_index = i, .row = row, .column = column, .count = count, .parse = true};
      return true;
    }
  }
  // Start a ready filter as soon as the predecessor has advanced enough
  // for a first step. Keep stalled filters below runnable reconstruction.
  if (pool->row_leases && pool->filter_overlap &&
      pool->filter_next_row < pool->filter_rows &&
      filter_step_ready(pool, pool->filter_next_row, pool->filter_sync) &&
      row_filter_job(pool, job)) {
    return true;
  }
  for (uint32_t k = 0; k < pool->batch.job_count; ++k) {
    uint32_t i = k + pool->row_cursor;
    if (i >= pool->batch.job_count) i -= pool->batch.job_count;
    struct row_tile* tile = &pool->row_tiles[i];
    uint32_t parsed = pool->row_leases && tile->parsing ?
        atomic_load_u32(&tile->published) : tile->parsed;
    for (uint32_t row = tile->first_row;
         row < pool->row_count && row < tile->first_row + pool->row_window; ++row) {
      struct row_progress* progress = &tile->rows[row % pool->row_window];
      uint32_t column = progress->completed;
      uint32_t index = row * tile->columns + column;
      // No later row can have commands or pixels beyond this frontier.
      if (index >= parsed || !row_precedes_error(pool, i, index)) break;
      if (progress->running) {
        if (!column) break;
        continue;
      }
      uint32_t above = row == tile->first_row ? tile->columns :
          tile->rows[(row - 1) % pool->row_window].completed;
      if (above <= column) {
        if (!above) break;
        continue;
      }
      uint32_t count = above - column;
      if (count > parsed - index) count = parsed - index;
      if (count > run) count = run;
      progress->running = true;
      if (pool->row_leases) pool->row_cursor = i + 1;
      *job = (struct row_job){.tile = tile, .command = row_command_at(pool, tile, row, column),
          .tile_index = i, .row = row, .column = column, .count = count};
      return true;
    }
  }
  return row_filter_job(pool, job);
}

// Call with the mutex held. In lease mode, sleepers arm the flag before
// checking the queue a second time. Publication and the flag are seq_cst.
// Either that check sees the new prefix or the producer sees the flag
// and takes the mutex before waking the sleepers.
static void row_wake(struct tile_pool* pool) {
  if (pool->row_leases) {
    if (!atomic_load_u32(&pool->row_waiting)) return;
    // A normal publication enables another job. Wake all on errors or
    // when the last running job exits, including a stalled schedule.
    if (pool->row_sleepers && pool->row_inflight &&
        !pool->row_error && (pool->row_remaining || pool->filter_remaining)) {
      tile_condition_signal(&pool->row_ready);
      return;
    }
    atomic_store_u32(&pool->row_waiting, 0);
  }
  tile_condition_broadcast(&pool->row_ready);
}

static void tile_pool_run_rows(struct tile_pool* pool,
    wuffs_vp9first__lossy_decoder* decoder) {
  const struct tile_batch* batch = &pool->batch;
  // Unlike tile mode the prepared owner does no jobs. It stays immutable
  // until the join, so worker and parser copies can proceed concurrently.
  *decoder = *pool->row_owner;
  tile_pool_lock(pool);
  while (pool->row_remaining || pool->filter_remaining) {
    struct row_job job;
    if (!tile_pool_next_row_job(pool, &job)) {
      if (!pool->row_inflight) {
        if (!pool->row_error) {
          pool->row_error = "stalled VP9 row schedule";
          pool->row_failed_tile = 0;
          pool->row_failed_index = 0;
        }
        break;
      }
      if (pool->row_leases && !atomic_load_u32(&pool->row_waiting)) {
        atomic_store_u32(&pool->row_waiting, 1);
        continue;
      }
      if (pool->row_leases) ++pool->row_sleepers;
      tile_condition_wait(&pool->row_ready, &pool->mutex);
      if (pool->row_leases && (--pool->row_sleepers == 0)) {
        atomic_store_u32(&pool->row_waiting, 0);
      }
      continue;
    }
    ++pool->row_inflight;
    tile_pool_unlock(pool);
    wuffs_base__status status;
    const char* error = NULL;
    if (job.filter) {
      // Filter errors are reported after reconstruction and merge errors,
      // as in the serial order.
      filter_run_row(pool, decoder, job.row);
      tile_pool_lock(pool);
      --pool->row_inflight;
      --pool->filter_remaining;
      if (atomic_load_u32(&pool->filter_abort)) {
        pool->filter_remaining = 0;
      }
      row_wake(pool);
      continue;
    }
    if (job.parse && !job.row && !job.column) job.tile->parser = *pool->row_owner;
    uint32_t done = 0;
    uint32_t row = job.row;
    uint32_t local = job.column;
    struct row_command* command = job.command;
    for (; done < job.count; ++done) {
      uint32_t column = job.tile->start + local;
      if (job.parse) {
        status = wuffs_vp9first__lossy_decoder__parse_frame_superblock(
            &job.tile->parser, batch->input, batch->work, command->words,
            job.tile_index, row, column);
        if (!status.repr) {
          uint32_t words = wuffs_vp9first__lossy_decoder__row_command_words(&job.tile->parser);
          if (!words || words > WUFFS_VP9FIRST__ROW_COMMAND_CAPACITY) {
            error = "invalid VP9 superblock command length";
            break;
          }
          command->length = words;
        }
      } else {
        status = wuffs_vp9first__lossy_decoder__reconstruct_frame_superblock(
            decoder, batch->references[0], batch->references[1], batch->references[2],
            batch->pixels, command->words, command->length,
            job.tile_index, job.row, column);
      }
      if (status.repr) {
        error = wuffs_base__status__message(&status);
        break;
      }
      ++local;
      ++command;
      if (pool->row_leases && job.parse && (done + 1 < job.count)) {
        // A claim begins at column zero and never overwrites a slot it
        // published. Replay sees the validated length and command words
        // before any further claim can retire and reuse this ring slot.
        if (local == job.tile->columns || (local % ROW_PUBLISH_COLUMNS) == 0) {
          atomic_store_u32(&job.tile->published, job.row * job.tile->columns + done + 1);
          if (atomic_load_u32(&pool->row_waiting)) {
            tile_pool_lock(pool);
            row_wake(pool);
            tile_pool_unlock(pool);
          }
        }
        if (local == job.tile->columns) {
          local = 0;
          command = row_command_at(pool, job.tile, ++row, 0);
        }
      }
    }
    tile_pool_lock(pool);
    --pool->row_inflight;
    // Even on an error, publish the valid prefix for earlier raster jobs.
    if (job.parse) {
      job.tile->parsed += done;
      if (pool->row_leases) atomic_store_u32(&job.tile->published, job.tile->parsed);
    }
    if (error) {
      // Lower tile and raster indices can still reveal an earlier error.
      // Their commands and predecessor pixels only depend on earlier jobs.
      uint32_t index = job.row * job.tile->columns + job.column + done;
      if (row_precedes_error(pool, job.tile_index, index)) {
        pool->row_error = error;
        pool->row_failed_tile = job.tile_index;
        pool->row_failed_index = index;
      }
    } else if (job.parse) {
      job.tile->parsing = false;
    } else {
      struct row_progress* progress = &job.tile->rows[job.row % pool->row_window];
      progress->running = false;
      progress->completed += done;
      if (progress->completed == job.tile->columns) {
        // Finishing the last column also requires the entire row above.
        // Retire this row before the parser can reuse its command slots.
        progress->completed = 0;
        ++job.tile->first_row;
      }
      pool->row_remaining -= done;
    }
    row_wake(pool);
  }
  tile_pool_unlock(pool);
}

static wuffs_base__status tile_pool_run_jobs(
    struct tile_pool* pool, wuffs_vp9first__lossy_decoder* decoder, unsigned* decoded,
    uint32_t* failed_job) {
  *failed_job = UINT32_MAX;
  for (;;) {
    tile_pool_lock(pool);
    uint32_t job = pool->next_job;
    if (job < pool->batch.job_count) {
      ++pool->next_job;
    }
    tile_pool_unlock(pool);
    if (job == pool->batch.job_count) {
      return wuffs_base__make_status(NULL);
    }
    const struct tile_batch* batch = &pool->batch;
    wuffs_base__status status = batch->preroll ?
        wuffs_vp9first__lossy_decoder__preroll_tile(decoder, batch->input, batch->work, job) :
        wuffs_vp9first__lossy_decoder__decode_frame_tile(
        decoder, batch->input, batch->references[0], batch->references[1],
        batch->references[2], batch->pixels, batch->work, job);
    if (status.repr) {
      *failed_job = job;
      return status;
    }
    ++*decoded;
  }
}

// After reconstruction, every thread claims the next superblock row and
// filters it (see filter_run_row). No mutex is needed except to sleep.
static void tile_pool_filter_rows(struct tile_pool* pool,
    wuffs_vp9first__lossy_decoder* decoder) {
  while (!atomic_load_u32(&pool->filter_abort)) {
    uint32_t row = atomic_fetch_add_u32(&pool->filter_next_row, 1);
    if (row >= pool->filter_rows) {
      break;
    }
    filter_run_row(pool, decoder, row);
  }
}

#ifdef _WIN32
static unsigned __stdcall tile_worker_main(void* opaque) {
#else
static void* tile_worker_main(void* opaque) {
#endif
  struct tile_worker* worker = opaque;
  struct tile_pool* pool = worker->pool;
#ifdef _WIN32
  if (pool->low_priority) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
  uint64_t generation = 0;
  tile_pool_lock(pool);
  for (;;) {
    while (!pool->stopping && (generation == pool->generation)) {
      tile_condition_wait(&pool->jobs_ready, &pool->mutex);
    }
    if (pool->stopping) {
      tile_pool_unlock(pool);
      return 0;
    }
    generation = pool->generation;
    if (worker->index >= pool->active) {
      continue;
    }
    tile_pool_unlock(pool);

    if (pool->row_mode) {
      tile_pool_run_rows(pool, &worker->decoder);
    } else if (pool->batch.filter_rows) {
      tile_pool_filter_rows(pool, &worker->decoder);
    } else {
      worker->status = tile_pool_run_jobs(pool, &worker->decoder, &worker->decoded,
                                        &worker->failed_job);
      if (!worker->status.repr && worker->decoded) {
        worker->status = wuffs_vp9first__lossy_decoder__export_frame_tiles(
            &worker->decoder, wuffs_base__make_slice_u8(
                worker->result.data, pool->batch.result_length));
      }
    }

    tile_pool_lock(pool);
    if (++pool->completed == pool->active) {
      tile_condition_signal(&pool->all_done);
    }
  }
}

static struct tile_pool* tile_pool_create(unsigned capacity) {
  struct tile_pool* pool = calloc(1, sizeof *pool);
  if (!pool) {
    return NULL;
  }
  pool->workers = calloc(capacity, sizeof *pool->workers);
  if (!pool->workers) {
    free(pool);
    return NULL;
  }
#ifdef _WIN32
  // Keep the preview's helpers below playback too.
  pool->low_priority = GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_LOWEST;
  if (!InitializeCriticalSectionEx(&pool->mutex, 0, 0)) {
    free(pool->workers);
    free(pool);
    return NULL;
  }
  InitializeConditionVariable(&pool->jobs_ready);
  InitializeConditionVariable(&pool->all_done);
  InitializeConditionVariable(&pool->row_ready);
  for (unsigned i = 0; i < FILTER_CONDITIONS; ++i) {
    InitializeConditionVariable(&pool->filter_ready[i]);
  }
#else
  if (pthread_mutex_init(&pool->mutex, NULL)) {
    free(pool->workers);
    free(pool);
    return NULL;
  }
  if (pthread_cond_init(&pool->jobs_ready, NULL)) {
    pthread_mutex_destroy(&pool->mutex);
    free(pool->workers);
    free(pool);
    return NULL;
  }
  if (pthread_cond_init(&pool->all_done, NULL)) {
    pthread_cond_destroy(&pool->jobs_ready);
    pthread_mutex_destroy(&pool->mutex);
    free(pool->workers);
    free(pool);
    return NULL;
  }
  if (pthread_cond_init(&pool->row_ready, NULL)) {
    pthread_cond_destroy(&pool->all_done);
    pthread_cond_destroy(&pool->jobs_ready);
    pthread_mutex_destroy(&pool->mutex);
    free(pool->workers);
    free(pool);
    return NULL;
  }
  for (unsigned i = 0; i < FILTER_CONDITIONS; ++i) {
    if (pthread_cond_init(&pool->filter_ready[i], NULL)) {
      while (i--) {
        pthread_cond_destroy(&pool->filter_ready[i]);
      }
      pthread_cond_destroy(&pool->row_ready);
      pthread_cond_destroy(&pool->all_done);
      pthread_cond_destroy(&pool->jobs_ready);
      pthread_mutex_destroy(&pool->mutex);
      free(pool->workers);
      free(pool);
      return NULL;
    }
  }
#endif
  return pool;
}

static void tile_pool_destroy(struct tile_pool* pool) {
  if (!pool) {
    return;
  }
#ifdef VP9_FILTER_TIMING
  if (timing_pictures) {
    double ms = 1000.0 / (double)timer_frequency();
    fprintf(stderr, "vp9 timing\tpictures %llu\tdecode %.3f ms\tafter-join %.3f ms\tdecoder %zu bytes\n",
            (unsigned long long)timing_pictures, ms * (double)timing_total / (double)timing_pictures,
            ms * (double)timing_after_join / (double)timing_pictures, sizeof(wuffs_vp9first__lossy_decoder));
  }
#endif
  tile_pool_lock(pool);
  pool->stopping = true;
  tile_condition_broadcast(&pool->jobs_ready);
  tile_pool_unlock(pool);
  for (unsigned i = 0; i < pool->created; ++i) {
#ifdef _WIN32
    WaitForSingleObject(pool->workers[i].thread, INFINITE);
    CloseHandle(pool->workers[i].thread);
#else
    pthread_join(pool->workers[i].thread, NULL);
#endif
    free(pool->workers[i].result.data);
  }
#ifdef _WIN32
  DeleteCriticalSection(&pool->mutex);
#else
  pthread_cond_destroy(&pool->all_done);
  pthread_cond_destroy(&pool->jobs_ready);
  pthread_cond_destroy(&pool->row_ready);
  for (unsigned i = 0; i < FILTER_CONDITIONS; ++i) {
    pthread_cond_destroy(&pool->filter_ready[i]);
  }
  pthread_mutex_destroy(&pool->mutex);
#endif
  free(pool->workers);
  free(pool->row_tiles);
  free(pool->row_commands);
  free(pool->row_caller);
  free(pool->row_result.data);
  free(pool);
}

static bool tile_pool_grow(struct tile_pool* pool, unsigned active) {
  while (pool->created < active) {
    struct tile_worker* worker = &pool->workers[pool->created];
    worker->pool = pool;
    worker->index = pool->created;
#ifdef _WIN32
    uintptr_t handle = _beginthreadex(NULL, 0, tile_worker_main, worker, 0, NULL);
    if (!handle) {
      return false;
    }
    worker->thread = (HANDLE)handle;
#else
    if (pthread_create(&worker->thread, NULL, tile_worker_main, worker)) {
      return false;
    }
#endif
    ++pool->created;
  }
  return true;
}

static void tile_pool_start_batch(struct tile_pool* pool, unsigned active,
    const wuffs_vp9first__lossy_decoder* decoder, const struct tile_batch* batch,
    bool row_mode) {
  for (unsigned i = 0; !row_mode && i < active; ++i) {
    struct tile_worker* worker = &pool->workers[i];
    // Take all snapshots before any receiver begins writing this batch.
    worker->decoder = *decoder;
    worker->decoded = 0;
  }
  tile_pool_lock(pool);
  pool->batch = *batch;
  pool->row_mode = row_mode;
  pool->next_job = 0;
  pool->active = active;
  pool->completed = 0;
  ++pool->generation;
  tile_condition_broadcast(&pool->jobs_ready);
  tile_pool_unlock(pool);
}

static void tile_pool_join_batch(struct tile_pool* pool, unsigned active) {
  tile_pool_lock(pool);
  while (pool->completed != active) {
    tile_condition_wait(&pool->all_done, &pool->mutex);
  }
  tile_pool_unlock(pool);
}

static const char* tile_pool_run_batch(struct tile_pool* pool, unsigned active,
    wuffs_vp9first__lossy_decoder* decoder, const struct tile_batch* batch) {
  tile_pool_start_batch(pool, active, decoder, batch, false);
  unsigned decoded = 0;
  uint32_t failed_job;
  wuffs_base__status status = tile_pool_run_jobs(pool, decoder, &decoded, &failed_job);
  tile_pool_join_batch(pool, active);
  // Order filter and tile failures by job index, independently of which
  // worker took the job. Worker export errors are checked afterward.
  wuffs_base__status first_error = status;
  for (unsigned i = 0; i < active; ++i) {
    const struct tile_worker* worker = &pool->workers[i];
    if (worker->failed_job < failed_job) {
      failed_job = worker->failed_job;
      first_error = worker->status;
    }
  }
  if (first_error.repr) {
    return wuffs_base__status__message(&first_error);
  }
  for (unsigned i = 0; i < active; ++i) {
    if (pool->workers[i].status.repr) {
      return wuffs_base__status__message(&pool->workers[i].status);
    }
  }
  return NULL;
}

// Size the command ring before preparing a frame so the ordinary tile path
// remains available if the rolling window cannot be allocated.
static unsigned tile_pool_reserve_rows(struct tile_pool* pool, unsigned active,
    const wuffs_vp9first__lossy_decoder* decoder, uint32_t tile_count) {
  uint32_t boundaries[MAX_TILE_THREADS + 1] = {0};
  if (!tile_count || tile_count > MAX_TILE_THREADS) {
    return 0;
  }
  for (uint32_t i = 0; i < tile_count; ++i) {
    uint32_t start = wuffs_vp9first__lossy_decoder__row_tile_sb_start(decoder, i);
    uint32_t end = wuffs_vp9first__lossy_decoder__row_tile_sb_end(decoder, i);
    if (start != boundaries[i] || start >= end) {
      return 0;
    }
    boundaries[i + 1] = end;
  }
  uint32_t columns = boundaries[tile_count];
  uint32_t rows = wuffs_vp9first__lossy_decoder__row_frame_sb_rows(decoder);
  size_t max_window = (MAX_ROW_COMMAND_BYTES / sizeof *pool->row_commands) / columns;
  uint32_t window = (active < MAX_TILE_THREADS) ? active + 1 : MAX_TILE_THREADS;
  if (window > rows) {
    window = rows;
  }
  if (window > max_window) {
    window = (uint32_t)max_window;
  }
  if (window < 2 || rows > UINT32_MAX / columns) {
    return 0;
  }
  size_t commands = (size_t)columns * window;
  if (pool->row_command_capacity < commands) {
    struct row_command* bigger = realloc(pool->row_commands, commands * sizeof *bigger);
    if (!bigger) {
      return 0;
    }
    pool->row_commands = bigger;
    pool->row_command_capacity = commands;
  }
  if (pool->row_tile_capacity < tile_count) {
    struct row_tile* bigger = realloc(pool->row_tiles, tile_count * sizeof *bigger);
    if (!bigger) {
      return 0;
    }
    pool->row_tiles = bigger;
    pool->row_tile_capacity = tile_count;
  }
  if (!pool->row_caller) {
    pool->row_caller = malloc(sizeof *pool->row_caller);
    if (!pool->row_caller) {
      return 0;
    }
  }
  unsigned jobs = tile_count;
  for (uint32_t i = 0; i < tile_count; ++i) {
    struct row_tile* tile = &pool->row_tiles[i];
    memset(tile->rows, 0, sizeof tile->rows);
    tile->command_offset = (size_t)boundaries[i] * window;
    tile->start = boundaries[i];
    tile->columns = boundaries[i + 1] - boundaries[i];
    tile->parsed = 0;
    tile->published = 0;
    tile->first_row = 0;
    tile->parsing = false;
    jobs += (tile->columns < window) ? tile->columns : window;
  }
  // Include the caller. Smaller worker pools keep short parser jobs so
  // reconstruction and filtering cannot be starved by long parser runs.
  pool->row_leases = tile_count >= 4 && active + 1 >= 2 * tile_count;
  pool->row_waiting = 0;
  pool->row_sleepers = 0;
  pool->row_cursor = 0;
  pool->row_count = rows;
  pool->row_window = window;
  pool->row_remaining = (size_t)rows * columns;
  pool->row_inflight = 0;
  pool->row_error = NULL;
  return active < jobs ? active : jobs - 1;
}

static const char* tile_pool_decode_rows(struct tile_pool* pool, unsigned active,
    wuffs_vp9first__lossy_decoder* decoder, const struct tile_batch* batch) {
  if (!ensure_capacity(&pool->row_result, batch->result_length)) {
    return "allocating tile parser result failed";
  }
  pool->row_owner = decoder;
  tile_pool_start_batch(pool, active, decoder, batch, true);
  tile_pool_run_rows(pool, pool->row_caller);
  tile_pool_join_batch(pool, active);
  pool->row_owner = NULL;
  if (pool->row_error) {
    return pool->row_error;
  }
  // Reconstruction has finished for every tile. Only the parsers produced
  // entropy counts. Merge each parser's result into the prepared owner once.
  wuffs_base__slice_u8 result =
      wuffs_base__make_slice_u8(pool->row_result.data, batch->result_length);
  for (uint32_t i = 0; i < batch->job_count; ++i) {
    wuffs_base__status status = wuffs_vp9first__lossy_decoder__export_frame_tiles(
        &pool->row_tiles[i].parser, result);
    if (!status.repr) {
      status = wuffs_vp9first__lossy_decoder__merge_frame_tiles(decoder, result);
    }
    if (status.repr) {
      return wuffs_base__status__message(&status);
    }
  }
  return NULL;
}

#if defined(VP9_STAGE_TIMING) && defined(_WIN32)
// Test builds only: seconds in [0] tiles and rows with merging, [1] the loop
// filter after the join, [2] frames taking the single-threaded path, and frame
// counts. In row mode with the wavefront, [0] includes the overlapped filter.
double vp9_stage_seconds[3];
unsigned long long vp9_stage_frames[3];
static double vp9_stage_now(void) {
  LARGE_INTEGER counter, frequency;
  QueryPerformanceCounter(&counter);
  QueryPerformanceFrequency(&frequency);
  return (double)counter.QuadPart / (double)frequency.QuadPart;
}
#define VP9_STAGE_MARK(name) double name = vp9_stage_now()
#define VP9_STAGE_ADD(stage, since) \
  (vp9_stage_seconds[stage] += vp9_stage_now() - (since), ++vp9_stage_frames[stage])
#else
#define VP9_STAGE_MARK(name) (void)0
#define VP9_STAGE_ADD(stage, since) (void)0
#endif

static const char* tile_pool_decode_picture(
    struct tile_pool* pool, unsigned active, wuffs_vp9first__lossy_decoder* decoder,
    uint32_t tile_count, bool try_rows, bool preroll, wuffs_base__slice_u8 input,
    const wuffs_base__slice_u8 references[3], wuffs_base__slice_u8 pixels,
    wuffs_base__slice_u8 work) {
  unsigned requested = active;
  unsigned row_active = try_rows ? tile_pool_reserve_rows(pool, active, decoder, tile_count) : 0;
  if (row_active) {
    active = row_active;
  } else if (!tile_count) {
    active = 0;
  } else if (active >= tile_count) {
    active = tile_count - 1;
  }
  VP9_STAGE_MARK(stage_start);
  if (!active) {
    wuffs_base__status status = wuffs_vp9first__lossy_decoder__decode_prepared_frame(
        decoder, input, references[0], references[1], references[2], pixels, work);
    VP9_STAGE_ADD(2, stage_start);
    return status.repr ? wuffs_base__status__message(&status) : NULL;
  }
  if (!tile_pool_grow(pool, active)) {
    return "creating tile workers failed";
  }
  wuffs_base__status status = wuffs_vp9first__lossy_decoder__prepare_frame_tiles(
      decoder, input, references[0], references[1], references[2], pixels, work);
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  uint64_t result_length = wuffs_vp9first__lossy_decoder__tile_result_len(decoder);
  if (!result_length || result_length > SIZE_MAX) {
    return "invalid tile result size";
  }
  struct tile_batch batch = {
      input, {references[0], references[1], references[2]}, pixels, work,
      (size_t)result_length, tile_count, false, preroll,
  };
  // Superblock rows of a filtered picture form a wavefront. In row mode the
  // row workers filter rows behind reconstruction; otherwise all threads
  // filter after the tiles join. Without a wavefront, filter serially.
  bool filtered = !preroll && wuffs_vp9first__lossy_decoder__filter_level(decoder) != 0;
  bool wavefront = filtered && filter_reset(pool,
      wuffs_vp9first__lossy_decoder__row_frame_sb_rows(decoder),
      (wuffs_vp9first__lossy_decoder__width(decoder) + 63) / 64,
      wuffs_vp9first__lossy_decoder__width(decoder));
  pool->filter_overlap = wavefront && row_active;
  pool->filter_stagger = pool->filter_overlap && pool->row_leases;
  // On wide pictures shorten the wavefront even when tile parsers need
  // short claims or when all tiles join before filtering starts.
  if (wavefront && tile_count >= 4 && requested >= 7 && pool->filter_sync == 4) {
    pool->filter_sync = 2;
    pool->filter_stagger = true;
  }
  if (!pool->filter_overlap) {
    pool->filter_remaining = 0;
  }
  const char* error;
  if (row_active) {
    error = tile_pool_decode_rows(pool, active, decoder, &batch);
    if (error) {
      return error;
    }
  } else {
    for (unsigned i = 0; i < active; ++i) {
      if (!ensure_capacity(&pool->workers[i].result, (size_t)result_length)) {
        return "allocating tile result failed";
      }
    }
    error = tile_pool_run_batch(pool, active, decoder, &batch);
    if (error) {
      return error;
    }
    for (unsigned i = 0; i < active; ++i) {
      const struct tile_worker* worker = &pool->workers[i];
      if (!worker->decoded) {
        continue;
      }
      status = wuffs_vp9first__lossy_decoder__merge_frame_tiles(
          decoder, wuffs_base__make_slice_u8(worker->result.data, (size_t)result_length));
      if (status.repr) {
        return wuffs_base__status__message(&status);
      }
    }
  }

  TIMING_JOINED();
  VP9_STAGE_ADD(0, stage_start);
  if (preroll) {
    status = wuffs_vp9first__lossy_decoder__finish_preroll_tiles(decoder);
    return status.repr ? wuffs_base__status__message(&status) : NULL;
  }
  VP9_STAGE_MARK(filter_start);
  if (!wavefront) {
    // Unfiltered pictures, and the fallback: filter all planes in order.
    status = wuffs_vp9first__lossy_decoder__finish_frame_tiles(decoder, pixels, work);
    if (filtered) VP9_STAGE_ADD(1, filter_start);
    return status.repr ? wuffs_base__status__message(&status) : NULL;
  }
  if (pool->filter_overlap) {
    // Merge errors precede filter errors, as in the serial order.
    if (pool->filter_error) {
      return pool->filter_error;
    }
  } else {
    status = wuffs_vp9first__lossy_decoder__prepare_frame_filter(decoder, pixels, work);
    if (status.repr) {
      return wuffs_base__status__message(&status);
    }
    unsigned filter_workers = requested;
    if (filter_workers >= pool->filter_rows) {
      filter_workers = pool->filter_rows - 1;
    }
    if (!tile_pool_grow(pool, filter_workers)) {
      return "creating tile workers failed";
    }
    batch.filter_rows = true;
    tile_pool_start_batch(pool, filter_workers, decoder, &batch, false);
    tile_pool_filter_rows(pool, decoder);
    tile_pool_join_batch(pool, filter_workers);
    if (pool->filter_error) {
      return pool->filter_error;
    }
    if (!filter_complete(pool)) {
      return "incomplete VP9 loop-filter wavefront";
    }
    // Every superblock of all three planes is filtered: commit the frame.
    status = wuffs_vp9first__lossy_decoder__finish_frame_filter(decoder, 7);
    VP9_STAGE_ADD(1, filter_start);
    return status.repr ? wuffs_base__status__message(&status) : NULL;
  }
  if (pool->filter_remaining || !filter_complete(pool)) {
    return "incomplete VP9 loop-filter wavefront";
  }
  status = wuffs_vp9first__lossy_decoder__prepare_frame_filter(decoder, pixels, work);
  if (!status.repr) {
    status = wuffs_vp9first__lossy_decoder__finish_frame_filter(decoder, 7);
  }
  VP9_STAGE_ADD(1, filter_start);
  return status.repr ? wuffs_base__status__message(&status) : NULL;
}

static const char* tile_pool_decode(
    struct tile_pool* pool, unsigned active, wuffs_vp9first__lossy_decoder* decoder,
    uint32_t tile_count, bool try_rows, bool preroll, wuffs_base__slice_u8 input,
    const wuffs_base__slice_u8 references[3], wuffs_base__slice_u8 pixels,
    wuffs_base__slice_u8 work) {
#ifdef VP9_FILTER_TIMING
  uint64_t begin = timer_ticks();
  timing_join = 0;
#endif
  const char* error = tile_pool_decode_picture(pool, active, decoder, tile_count, try_rows, preroll,
      input, references, pixels, work);
#ifdef VP9_FILTER_TIMING
  uint64_t end = timer_ticks();
  ++timing_pictures;
  timing_total += end - begin;
  if (timing_join) {
    timing_after_join += end - timing_join;
  }
#endif
  return error;
}
