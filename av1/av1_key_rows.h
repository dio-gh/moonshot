// Included by av1_tile_workers.h. One job owns entropy parsing. The other
// jobs replay immutable commands as their pixel dependencies become ready.

enum { AV1_MAX_KEY_PLAN_BYTES = 32 * 1024 * 1024 };

typedef struct {
  uint32_t parsed;
  uint32_t reconstructed;
  bool busy;
} av1_key_row;

typedef struct {
  av1_key_row progress[AV1_MAX_TILE_THREADS];
  bool inter;
#if defined(WUFFS_AV1_PLAYER) && defined(MS_TRACE)
  uint64_t replay_lanes;
#endif
  size_t scratch_length;
  uint32_t columns;
  uint32_t rows;
  uint32_t window;
  uint32_t first_row;
  unsigned lanes;
  size_t plan_length;
  size_t slot_length;
  uint32_t completed;
  const char* parse_error;
  const char* replay_error;
#ifdef WUFFS_AV1_KEY_ROW_TRACE
  unsigned active_reconstructors;
  unsigned peak_reconstructors;
#endif
} av1_key_rows;

static uint8_t* av1_key_row_slot(av1_tile_pool* pool, const av1_key_rows* state,
                                 uint32_t row, uint32_t column) {
  size_t index = ((size_t)(row % state->window) * state->columns) + column;
  return pool->key_plans.data + (index * state->slot_length);
}

static bool av1_key_rows_reserve(av1_tile_pool* pool, av1_key_rows* state,
                                 wuffs_av1__frame_prefix* reader, unsigned threads) {
  state->inter = av1_coded_inter(wuffs_av1__frame_prefix__frame_type(reader));
  if (state->inter) {
    // A single replayer keeps up with the ordered inter parser on
    // large pictures. Cap storage at two live rows and avoid extra
    // receiver copies on tiny frames or multi-tile layouts.
    if (threads < 2 || (uint64_t)wuffs_av1__frame_prefix__width(reader) *
            wuffs_av1__frame_prefix__height(reader) < 512 * 1024) return false;
    threads = 2;
    state->columns = wuffs_av1__frame_prefix__frame_inter_row_columns(reader);
    state->rows = wuffs_av1__frame_prefix__frame_inter_row_rows(reader);
    uint64_t n = wuffs_av1__frame_prefix__frame_tile_scratch_len(reader);
    if (n > SIZE_MAX) return false;
    state->scratch_length = (size_t)n;
  } else {
    state->columns = wuffs_av1__frame_prefix__frame_key_row_columns(reader);
    state->rows = wuffs_av1__frame_prefix__frame_key_row_rows(reader);
  }
  if (state->columns < 2 || state->rows < 2 || threads < 2) {
    return false;
  }
  uint64_t plan = state->inter ? wuffs_av1__frame_prefix__frame_inter_row_plan_len(reader)
                               : wuffs_av1__frame_prefix__frame_key_row_plan_len(reader);
  if (!plan || plan > AV1_MAX_KEY_PLAN_BYTES - sizeof(size_t)) {
    return false;
  }
  state->plan_length = (size_t)plan;
  state->slot_length = sizeof(size_t) + state->plan_length;
  if (state->columns > AV1_MAX_KEY_PLAN_BYTES / state->slot_length) {
    return false;
  }
  size_t row_length = state->slot_length * state->columns;
  size_t maximum_rows = AV1_MAX_KEY_PLAN_BYTES / row_length;
  // At least two columns separate simultaneously ready reconstruction rows.
  unsigned maximum_lanes = 2 + ((state->columns - 1) / 2);
  state->lanes = threads < maximum_lanes ? threads : maximum_lanes;
  if (state->lanes > state->rows + 1) {
    state->lanes = state->rows + 1;
  }
  state->window = state->lanes;
  if (state->window > state->rows) {
    state->window = state->rows;
  }
  if (state->window > maximum_rows) {
    state->window = (uint32_t)maximum_rows;
  }
  // Each resident row has at most one active reconstructor.
  if (state->lanes > state->window + 1) {
    state->lanes = state->window + 1;
  }
  if (state->window < 2 || !reserve_bytes(&pool->key_plans, row_length * state->window)) {
    return false;
  }
  if (state->inter) {
    // All optional resources must be available before changing the
    // receiver. On failure the ordinary tile path remains usable.
    if (!pool->workers[1].reader) {
      pool->workers[1].reader = malloc(sizeof *pool->workers[1].reader);
    }
    if (!pool->workers[1].reader ||
        !reserve_bytes(&pool->workers[0].scratch, state->scratch_length) ||
        !av1_tile_pool_grow(pool, 2)) return false;
  }
  return true;
}

static void av1_key_row_parse(av1_tile_worker* worker, av1_key_rows* state) {
  av1_tile_pool* pool = worker->pool;
  for (uint32_t row = 0; row < state->rows; row++) {
    av1_tile_lock(pool);
    while (!state->replay_error && row >= state->first_row + state->window) {
      // Lane zero alone parses and later joins the pool.
      av1_tile_wait(&pool->owner_ready, &pool->mutex);
    }
    bool cancelled = state->replay_error != NULL;
    av1_tile_unlock(pool);
    if (cancelled) {
      return;
    }
    for (uint32_t column = 0; column < state->columns; column++) {
      uint8_t* slot = av1_key_row_slot(pool, state, row, column);
      wuffs_base__slice_u8 plan = wuffs_base__make_slice_u8(
          slot + sizeof(size_t), state->plan_length);
      wuffs_base__status status = state->inter
          ? wuffs_av1__frame_prefix__parse_frame_inter_superblock(
                worker->reader, pool->input, pool->work, pool->references, pool->cell, pool->motion,
                wuffs_base__make_slice_u8(worker->scratch.data, state->scratch_length), plan)
          : wuffs_av1__frame_prefix__parse_frame_key_superblock(
                worker->reader, pool->input, pool->work, plan);
      size_t used = (size_t)wuffs_av1__frame_prefix__frame_key_superblock_plan_used(worker->reader);
      av1_tile_lock(pool);
      if (status.repr) {
        state->parse_error = status.repr;
      } else if ((!used && !state->inter) || used > state->plan_length) {
        state->parse_error = wuffs_av1__error__bad_av1_bitstream;
      } else {
        memcpy(slot, &used, sizeof used);
        av1_key_row* progress = &state->progress[row % state->window];
        progress->parsed = column + 1;
        // A newly available superblock admits at most one worker. If its
        // row is already running, that worker will reconsider it on return.
        if (!progress->busy && progress->reconstructed == column) {
          av1_tile_notify_one(&pool->replay_ready);
        }
      }
      cancelled = state->parse_error || state->replay_error;
      if (cancelled) {
        av1_tile_notify_all(&pool->replay_ready);
      }
      av1_tile_unlock(pool);
      if (cancelled) {
        return;
      }
    }
  }
  wuffs_base__status status = state->inter
      ? wuffs_av1__frame_prefix__seal_frame_inter_rows(worker->reader, pool->input)
      : wuffs_av1__frame_prefix__seal_frame_key_rows(worker->reader, pool->input);
  if (status.repr) {
    av1_tile_lock(pool);
    state->parse_error = status.repr;
    av1_tile_notify_all(&pool->replay_ready);
    av1_tile_unlock(pool);
  }
}

static void av1_key_row_reconstruct(av1_tile_worker* worker, av1_key_rows* state) {
  av1_tile_pool* pool = worker->pool;
  av1_tile_lock(pool);
  while (!state->parse_error && !state->replay_error && state->first_row < state->rows) {
    uint32_t row = state->first_row;
    uint32_t column = 0;
    uint32_t limit = row + state->window;
    if (limit > state->rows) {
      limit = state->rows;
    }
    for (; row < limit; row++) {
      av1_key_row* progress = &state->progress[row % state->window];
      column = progress->reconstructed;
      if (progress->busy || column >= progress->parsed) {
        continue;
      }
      uint32_t predecessor = column + 2;
      if (predecessor > state->columns) {
        predecessor = state->columns;
      }
      if (row != state->first_row &&
          state->progress[(row - 1) % state->window].reconstructed < predecessor) {
        continue;
      }
      break;
    }
    if (row == limit) {
      av1_tile_wait(&pool->replay_ready, &pool->mutex);
      continue;
    }
    av1_key_row* progress = &state->progress[row % state->window];
    progress->busy = true;
    uint8_t* slot = av1_key_row_slot(pool, state, row, column);
    size_t used;
    memcpy(&used, slot, sizeof used);
#ifdef WUFFS_AV1_KEY_ROW_TRACE
    if (++state->active_reconstructors > state->peak_reconstructors) {
      state->peak_reconstructors = state->active_reconstructors;
    }
#endif
    av1_tile_unlock(pool);
    wuffs_base__slice_u8 plan = wuffs_base__make_slice_u8(slot + sizeof(size_t), used);
    wuffs_base__status status = state->inter
        ? wuffs_av1__frame_prefix__reconstruct_frame_inter_superblock(
              worker->reader, pool->work, pool->cell, pool->references, plan, column, row)
        : wuffs_av1__frame_prefix__reconstruct_frame_key_superblock(
              worker->reader, pool->work, plan, column, row);
    av1_tile_lock(pool);
#ifdef WUFFS_AV1_KEY_ROW_TRACE
    state->active_reconstructors--;
#endif
    if (status.repr) {
      state->replay_error = status.repr;
      av1_tile_notify_one(&pool->owner_ready);
      av1_tile_notify_all(&pool->replay_ready);
    } else {
#if defined(WUFFS_AV1_PLAYER) && defined(MS_TRACE)
      state->replay_lanes |= UINT64_C(1) << worker->index;
#endif
      state->completed++;
      if (++progress->reconstructed == state->columns) {
        // The last column also requires the entire preceding row. Only the
        // oldest row can finish, and its command storage is now reusable.
        *progress = (av1_key_row){0};
        state->first_row++;
        av1_tile_notify_one(&pool->owner_ready);
        if (state->first_row == state->rows) {
          av1_tile_notify_all(&pool->replay_ready);
        }
      } else if (row + 1 < state->rows && row + 1 < state->first_row + state->window) {
        // Completing a superblock may also release one successor in the
        // next row. This worker can take one job, leaving one extra ready.
        av1_key_row* next = &state->progress[(row + 1) % state->window];
        if (!next->busy && next->reconstructed < next->parsed &&
            next->reconstructed + 2 == progress->reconstructed) {
          av1_tile_notify_one(&pool->replay_ready);
        }
      }
    }
    progress->busy = false;
  }
  av1_tile_unlock(pool);
}

static const char* av1_key_row_job(av1_tile_worker* worker, uint32_t job) {
  av1_key_rows* state = worker->pool->context;
  if (job == 0) {
    av1_key_row_parse(worker, state);
  } else {
    av1_key_row_reconstruct(worker, state);
  }
  return NULL;
}

static const char* av1_key_rows_decode(av1_tile_pool* pool, av1_key_rows* state,
                                      wuffs_av1__frame_prefix* reader) {
  wuffs_base__status status = state->inter
      ? wuffs_av1__frame_prefix__prepare_frame_inter_rows(reader, pool->input)
      : wuffs_av1__frame_prefix__prepare_frame_key_rows(reader, pool->input);
  if (status.repr) {
    return status.repr;
  }
  pool->context = state;
  const char* error = av1_tile_pool_run(pool, state->lanes, state->lanes, reader, 0, av1_key_row_job);
  pool->context = NULL;
  if (error || state->parse_error || state->replay_error) {
    return error ? error : state->parse_error ? state->parse_error : state->replay_error;
  }
#ifdef WUFFS_AV1_KEY_ROW_TRACE
  fprintf(stderr, "key rows cols=%u rows=%u superblocks=%u lanes=%u peak_reconstruction=%u\n",
          state->columns, state->rows, state->completed, state->lanes, state->peak_reconstructors);
#endif
  return wuffs_av1__frame_prefix__commit_frame_key_rows(reader, state->completed).repr;
}
