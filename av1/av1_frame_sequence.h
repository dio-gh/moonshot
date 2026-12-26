// Bounded same-stream frame waves. Included by av1_temporal.c after the
// shared packet, picture-bank, worker-pool and display helpers.

#include "av1_frame_decode_job.h"

typedef struct {
  av1_frame_decode_job decode;
  byte_buffer input;
  const char* error;
  uint64_t packet;
  int64_t pts;
  uint32_t offset;
  uint32_t display_flags;
  uint64_t began;
  uint64_t ended;
} av1_pending_frame;

typedef struct av1_frame_sequence {
  sequence_host* host;
  av1_frame_frontier frontier;
  av1_frame_decode_reference surfaces[AV1_FRAME_SURFACES];
  av1_pending_frame pending[AV1_FRAME_LOOKAHEAD];
  byte_buffer contexts;
  size_t context_size;
  uint64_t tickets[AV1_FRAME_LOOKAHEAD];
  av1_tile_pool* groups[AV1_FRAME_LOOKAHEAD];
  uint8_t roles[AV1_MAX_TILE_THREADS];
  uint8_t frames;
  uint64_t decode_jobs;
  uint64_t overlap_waves;
  unsigned peak_active;
  bool failed;
} av1_frame_sequence;

static av1_frame_sequence* av1_frame_sequence_create(sequence_host* host) {
  av1_frame_sequence* sequence = calloc(1, sizeof *sequence);
  if (!sequence) {
    return NULL;
  }
  sequence->host = host;
  sequence->context_size = wuffs_av1__frame_prefix__decode_entropy_context_len(host->reader);
  if (sequence->context_size > SIZE_MAX / AV1_FRAME_SURFACES ||
      !reserve_bytes(&sequence->contexts, sequence->context_size * AV1_FRAME_SURFACES)) {
    free(sequence);
    return NULL;
  }
  av1_frame_frontier_init(&sequence->frontier);
  return sequence;
}

static void av1_frame_sequence_destroy(av1_frame_sequence* sequence, bool report) {
  if (!sequence) {
    return;
  }
  if (report) {
    fprintf(stderr, "frame-parallel: decode_jobs=%" PRIu64 " peak_active=%u overlap_waves=%" PRIu64 "\n",
            sequence->decode_jobs, sequence->peak_active, sequence->overlap_waves);
  }
  for (size_t i = 0; i < AV1_FRAME_LOOKAHEAD; i++) {
    av1_tile_pool_destroy(sequence->groups[i]);
    free(sequence->pending[i].decode.snapshot);
    free(sequence->pending[i].input.data);
  }
  free(sequence->contexts.data);
  free(sequence);
}

static void av1_frame_sync_pins(av1_frame_sequence* sequence) {
  for (size_t i = 0; i < AV1_FRAME_SURFACES; i++) {
    sequence->host->pictures[i].bindings = sequence->frontier.surfaces[i].pins;
  }
}

static const char* av1_frame_sequence_reconfigure(av1_frame_sequence* sequence, uint8_t valid) {
  if (!av1_frame_frontier_invalidate(&sequence->frontier, valid)) {
    return wuffs_av1__error__bad_av1_bitstream;
  }
  av1_frame_sync_pins(sequence);
  return NULL;
}

static void av1_frame_report_failure(av1_frame_sequence* sequence, uint64_t ticket, const char* error) {
  const av1_pending_frame* job = &sequence->pending[ticket % AV1_FRAME_LOOKAHEAD];
  fprintf(stderr, "av1_temporal: packet %" PRIu64 " pts_ns %" PRId64 " OBU offset %" PRIu32 ": %s\n",
          job->packet, job->pts, job->offset, error);
  sequence->failed = true;
}

static const char* av1_decode_frame_direct(av1_frame_sequence* sequence, av1_frame_decode_job* job,
                                           byte_buffer* scratch, uint64_t size) {
  sequence_host* host = sequence->host;
  if (size > SIZE_MAX || !reserve_bytes(scratch, (size_t)size)) {
    return "could not allocate frame workspace";
  }
  return av1_frame_decode_job_run(job,
      wuffs_base__make_slice_u8(scratch->data, (size_t)size),
      wuffs_base__make_slice_u8(host->pixels.buffer.data, host->pixels.buffer.capacity),
      wuffs_base__make_slice_u8(host->motion.buffer.data, host->motion.buffer.capacity),
      sequence->surfaces);
}

static const char* av1_run_frame_job(av1_tile_worker* worker, uint32_t index) {
  av1_frame_sequence* sequence = worker->pool->context;
  av1_pending_frame* job = &sequence->pending[sequence->tickets[index] % AV1_FRAME_LOOKAHEAD];
  uint64_t work_size;
  job->began = timer_ticks();
  job->error = av1_frame_decode_job_workbuf_len(&job->decode, &work_size);
  if (!job->error) {
    job->error = av1_decode_frame_direct(sequence, &job->decode, &worker->scratch, work_size);
  }
  job->ended = timer_ticks();
  // The coordinator reports decode failures in coded order.
  return NULL;
}

// A single frame can use the whole pool. When more than one is runnable,
// a disjoint group can instead run its own tiles and postfilter bands.
// Frame workspace must be separate from each participating tile's scratch.
static bool av1_frame_run_tiles(av1_frame_sequence* sequence, unsigned index,
                                av1_tile_pool* pool, unsigned threads, byte_buffer* work) {
  sequence_host* host = sequence->host;
  av1_pending_frame* pending = &sequence->pending[sequence->tickets[index] % AV1_FRAME_LOOKAHEAD];
  av1_frame_decode_job* job = &pending->decode;
  wuffs_av1__frame_prefix* reader = job->snapshot;
  uint64_t began = timer_ticks();
  uint32_t tiles = wuffs_av1__frame_prefix__frame_tile_count(reader);
  if (!tiles) {
    return false;
  }
  bool intra = av1_coded_intra(wuffs_av1__frame_prefix__frame_type(reader));
  const char* error = intra ? wuffs_av1__frame_prefix__prepare_key(reader, job->input).repr : NULL;
  if (!error) {
    uint64_t n = intra ? wuffs_av1__frame_prefix__key_tile_workbuf_len(reader)
                       : wuffs_av1__frame_prefix__inter_tile_workbuf_len(reader);
    if (n > SIZE_MAX || !reserve_bytes(work, (size_t)n)) {
      if (pool->borrowed) {
        // A private key or monochrome cell can need less memory than
        // the staged tile path. Nothing has written either bank yet.
        n = intra ? wuffs_av1__frame_prefix__key_cell_workbuf_len(reader)
                  : wuffs_av1__frame_prefix__inter_cell_workbuf_len(reader);
        pending->error = av1_decode_frame_direct(sequence, job, work, n);
        pending->began = began;
        pending->ended = timer_ticks();
        return true;
      }
      error = "could not allocate tiled frame workspace";
    } else if (!intra) {
      error = av1_frame_decode_job_bind(job, sequence->surfaces);
    }
    if (!error) {
      wuffs_base__slice_u8 empty = wuffs_base__make_slice_u8(NULL, 0);
      wuffs_base__slice_u8 pixels =
          wuffs_base__make_slice_u8(host->pixels.buffer.data, host->pixels.buffer.capacity);
      wuffs_base__slice_u8 motion =
          wuffs_base__make_slice_u8(host->motion.buffer.data, host->motion.buffer.capacity);
      error = av1_tile_pool_decode(pool, threads, tiles, reader, job->input,
                                   job->dst, wuffs_base__make_slice_u8(work->data, (size_t)n),
                                   intra ? empty : pixels, intra ? empty : motion,
                                   intra ? empty : job->motion);
      if (!error && intra) {
        error = wuffs_av1__frame_prefix__save_key_motion(
            reader, job->motion, wuffs_base__make_slice_u8(work->data, (size_t)n)).repr;
      }
    }
  }
  if (!error) {
    error = wuffs_av1__frame_prefix__save_decode_entropy(reader, job->entropy).repr;
  }
  pending->error = error;
  pending->began = began;
  pending->ended = timer_ticks();
  return true;
}

// Reserve one lane per runnable frame, then hand out spare lanes to frames
// with independent tiles. No nested thread creation. The outer run has one
// fixed job per lane, so a group leader never waits for a job that is still
// sitting on the queue. Outer joins delimit the lifetime of these groups.
static unsigned av1_frame_groups(av1_frame_sequence* sequence, unsigned count) {
  unsigned limit = sequence->host->threads;
  if (count < 2 || count >= limit) {
    return count;
  }
  unsigned capacity[AV1_FRAME_LOOKAHEAD];
  sequence->frames = (uint8_t)count;
  for (unsigned i = 0; i < count; ++i) {
    av1_pending_frame* pending = &sequence->pending[sequence->tickets[i] % AV1_FRAME_LOOKAHEAD];
    capacity[i] = pending->decode.dst.len >= 768 * 1024
                      ? wuffs_av1__frame_prefix__frame_tile_count(pending->decode.snapshot)
                      : 1;
    if (sequence->groups[i]) {
      sequence->groups[i]->borrowed = 0;
    }
  }
  unsigned active = count;
  for (unsigned level = 1; active < limit; ++level) {
    unsigned before = active;
    for (unsigned i = 0; i < count && active < limit; ++i) {
      if (capacity[i] <= level) {
        continue;
      }
      av1_tile_pool* group = sequence->groups[i];
      if (!group) {
        group = av1_tile_pool_create();
        if (!group) {
          capacity[i] = 1;
          continue;
        }
        sequence->groups[i] = group;
      }
      group->stopping = false;
      group->generation = 0;
      group->borrowed = level + 1;
      sequence->roles[active++] = (uint8_t)i;
    }
    if (before == active) {
      break;
    }
  }
  return active;
}

// Reuse the outer pool's helper buffers. Its fixed frame jobs never use
// these lanes for direct frame decode. Swap only before dispatch and after
// the outer join. The two calls return every allocation to its owning lane,
// even on failure. Each group leader keeps its own small tile scratch.
static void av1_frame_exchange_helpers(av1_frame_sequence* sequence, unsigned active) {
  unsigned used[AV1_FRAME_LOOKAHEAD] = {0};
  for (unsigned i = sequence->frames; i < active; i++) {
    unsigned g = sequence->roles[i];
    av1_tile_worker* outer = &sequence->host->tile_pool->workers[i];
    av1_tile_worker* inner = &sequence->groups[g]->workers[++used[g]];
    byte_buffer scratch = outer->scratch;
    wuffs_av1__frame_prefix* reader = outer->reader;
    outer->scratch = inner->scratch;
    outer->reader = inner->reader;
    inner->scratch = scratch;
    inner->reader = reader;
  }
}

// Reserve optional group resources before changing a snapshot. Failure
// leaves the ordinary one-worker frame job available. At least two tiles
// are required for a group, so key-row plan storage is never needed here.
static bool av1_frame_group_ready(av1_tile_pool* group, wuffs_av1__frame_prefix* reader) {
  uint64_t scratch = wuffs_av1__frame_prefix__frame_tile_scratch_len(reader);
  uint64_t result = wuffs_av1__frame_prefix__frame_tile_result_len(reader);
  if (scratch > SIZE_MAX || result > SIZE_MAX || !result ||
      !reserve_bytes(&group->result, (size_t)result)) {
    return false;
  }
  for (unsigned i = 0; i < group->borrowed; ++i) {
    av1_tile_worker* lane = &group->workers[i];
    if (i && !lane->reader) {
      lane->reader = malloc(sizeof *lane->reader);
      if (!lane->reader) {
        return false;
      }
    }
    if (!reserve_bytes(&lane->scratch, (size_t)scratch)) {
      return false;
    }
  }
  return true;
}

static const char* av1_frame_group_job(av1_tile_worker* worker, uint32_t index) {
  av1_frame_sequence* sequence = worker->pool->context;
  if (index >= sequence->frames) {
    av1_tile_participate(sequence->groups[sequence->roles[index]]);
    return NULL;
  }
  av1_tile_pool* group = sequence->groups[index];
  if (group && group->borrowed) {
    av1_pending_frame* pending = &sequence->pending[sequence->tickets[index] % AV1_FRAME_LOOKAHEAD];
    bool tiled = av1_frame_group_ready(group, pending->decode.snapshot) &&
                 av1_frame_run_tiles(sequence, index, group, group->borrowed, &worker->scratch);
    // Release every helper on both success and failure, even a failed prepare.
    av1_tile_pool_stop(group);
    if (tiled) {
      return NULL;
    }
  }
  return av1_run_frame_job(worker, index);
}

static bool av1_frame_run_wave(av1_frame_sequence* sequence, size_t count) {
  sequence_host* host = sequence->host;
  if (!host->tile_pool) {
    host->tile_pool = av1_tile_pool_create();
    if (!host->tile_pool) {
      av1_frame_report_failure(sequence, sequence->tickets[0], "could not initialize frame pool");
      return false;
    }
  }
  // Growth and rebasing are finished before any worker obtains a slice.
  for (int surface = 0; surface < AV1_FRAME_SURFACES; surface++) {
    sequence->surfaces[surface].pixel_offset = picture_offset(&host->pixels, surface);
    sequence->surfaces[surface].motion_offset = picture_offset(&host->motion, surface);
  }
  for (size_t i = 0; i < count; i++) {
    av1_pending_frame* pending = &sequence->pending[sequence->tickets[i] % AV1_FRAME_LOOKAHEAD];
    int surface = pending->decode.event->surface;
    pending->decode.dst = picture_bytes(&host->pixels, surface);
    pending->decode.motion = picture_bytes(&host->motion, surface);
  }
  if (count != 1 || host->threads < 2 ||
      !av1_frame_run_tiles(sequence, 0, host->tile_pool, host->threads, &host->work)) {
    host->tile_pool->context = sequence;
    unsigned active = av1_frame_groups(sequence, (unsigned)count);
    if (active > count && !av1_tile_pool_grow(host->tile_pool, active)) {
      active = (unsigned)count;
    }
    if (active > count) {
      av1_frame_exchange_helpers(sequence, active);
    }
    const char* error = av1_tile_pool_run(host->tile_pool, active, active, NULL, 0,
                                          active == count ? av1_run_frame_job : av1_frame_group_job);
    if (active > count) {
      av1_frame_exchange_helpers(sequence, active);
    }
    if (error) {
      av1_frame_report_failure(sequence, sequence->tickets[0], error);
      return false;
    }
  }
  unsigned peak = 0;
  for (size_t i = 0; i < count; i++) {
    uint64_t ticket = sequence->tickets[i];
    av1_pending_frame* job = &sequence->pending[ticket % AV1_FRAME_LOOKAHEAD];
    if (!av1_frame_frontier_finish(&sequence->frontier, ticket, job->error == NULL)) {
      av1_frame_report_failure(sequence, ticket, "invalid completed frame job");
      return false;
    }
    if (!job->error) {
      sequence->decode_jobs++;
      if (host->timing) {
        host->timing->coded_pictures++;
        host->timing->coded_keys += (job->display_flags & 1) != 0;
      }
      unsigned active = 1;
      if (job->began && job->began < job->ended) {
        for (size_t j = 0; j < count; j++) {
          const av1_pending_frame* other =
              &sequence->pending[sequence->tickets[j] % AV1_FRAME_LOOKAHEAD];
          if (j != i && !other->error && other->began &&
              other->began <= job->began && job->began < other->ended) {
            active++;
          }
        }
      }
      if (active > peak) {
        peak = active;
      }
    }
  }
  if (peak > sequence->peak_active) {
    sequence->peak_active = peak;
  }
  sequence->overlap_waves += peak > 1;
  return true;
}

static bool av1_frame_drain_wave(av1_frame_sequence* sequence) {
  sequence_host* host = sequence->host;
  av1_frame_frontier* frontier = &sequence->frontier;
  if (sequence->failed) {
    return false;
  }
  size_t jobs = av1_frame_frontier_start(frontier, host->threads, sequence->tickets);
  if (jobs && !av1_frame_run_wave(sequence, jobs)) {
    return false;
  }
  bool progress = jobs != 0;
  const av1_frame_event* event;
  while ((event = av1_frame_frontier_next(frontier)) != NULL) {
    av1_pending_frame* job = &sequence->pending[event->ticket % AV1_FRAME_LOOKAHEAD];
    if (event->state == AV1_FRAME_FAILED) {
      av1_frame_report_failure(sequence, event->ticket, job->error);
      return false;
    }
    if (event->shown) {
      const char* error = present_picture(host, event->surface, job->packet, job->offset,
                                          job->pts, job->display_flags);
      if (error) {
        av1_frame_report_failure(sequence, event->ticket, error);
        return false;
      }
    }
    if (!av1_frame_frontier_pop(frontier)) {
      av1_frame_report_failure(sequence, event->ticket, "invalid frame retirement");
      return false;
    }
    av1_frame_sync_pins(sequence);
    progress = true;
  }
  if (!progress) {
    av1_frame_report_failure(sequence, frontier->front, "no runnable frame");
  }
  return progress;
}

static bool av1_frame_drain_all(av1_frame_sequence* sequence) {
  while (sequence->frontier.front != sequence->frontier.next) {
    if (!av1_frame_drain_wave(sequence)) {
      return false;
    }
  }
  return true;
}

static const char* av1_frame_enqueue(av1_frame_sequence* sequence, wuffs_base__slice_u8 packet,
                                      uint64_t packet_index, int64_t pts, size_t start, size_t end,
                                      uint32_t type, uint32_t width, uint32_t height, uint32_t depth,
                                      uint32_t layout, size_t pixels, size_t motion) {
  sequence_host* host = sequence->host;
  wuffs_av1__frame_prefix* reader = host->reader;
  uint32_t primary = wuffs_av1__frame_prefix__primary_slot(reader);
  uint32_t existing = wuffs_av1__frame_prefix__existing_slot(reader);
  av1_frame_intent intent = {
      .valid_slots = (uint8_t)wuffs_av1__frame_prefix__valid_mask(reader),
      .refresh_slots = (uint8_t)wuffs_av1__frame_prefix__effective_refresh_flags(reader),
      .primary_slot = primary < SEQUENCE_SLOTS ? (int8_t)primary : -1,
      .existing_slot = type == FRAME_SHOW_EXISTING ? (int8_t)existing : -1,
      .shown = wuffs_av1__frame_prefix__shown(reader) != 0,
  };
  if (av1_coded_inter(type)) {
    for (uint32_t i = 0; i < 7; i++) {
      uint32_t slot = wuffs_av1__frame_prefix__reference_slot(reader, i);
      if (slot >= SEQUENCE_SLOTS) {
        return wuffs_av1__error__bad_av1_bitstream;
      }
      intent.reference_mask |= (uint8_t)(1U << slot);
    }
  }
  av1_frame_frontier staged;
  uint64_t ticket;
  for (;;) {
    staged = sequence->frontier;
    av1_frame_push_result push = av1_frame_frontier_push(&staged, intent, &ticket);
    if (push == AV1_FRAME_PUSH_OK) {
      break;
    }
    if (push != AV1_FRAME_PUSH_FULL) {
      return wuffs_av1__error__bad_av1_bitstream;
    }
    if (!av1_frame_drain_wave(sequence)) {
      return "earlier frame decode failed";
    }
  }
  const av1_frame_event* event = av1_frame_frontier_event(&staged, ticket);
  int surface = event->surface;
  // The slot map may advance past a sequence boundary long before this
  // picture is retired. Keep each display's layout on its own surface.
  if (av1_coded_inter(type)) {
    for (unsigned i = 0; i < AV1_FRAME_SLOTS; ++i) {
      int source = event->references[i];
      if (source >= 0 && (host->pictures[source].layout != layout ||
                          host->pictures[source].depth != depth)) {
        return wuffs_av1__error__bad_av1_bitstream;
      }
    }
  }
  av1_pending_frame* job = &sequence->pending[ticket % AV1_FRAME_LOOKAHEAD];
  if (type == FRAME_SHOW_EXISTING) {
    const sequence_picture* prior = &host->pictures[surface];
    if (prior->width != width || prior->height != height || prior->depth != depth ||
        prior->layout != layout) {
      return wuffs_av1__error__bad_av1_bitstream;
    }
  } else {
    size_t input_size = packet.len;
    if (av1_coded_intra(type)) {
      if (!host->sequence_size || end < start || host->sequence_size > SIZE_MAX - (end - start)) {
        return wuffs_av1__error__bad_av1_bitstream;
      }
      input_size = host->sequence_size + end - start;
    }
    if (!job->decode.snapshot) {
      job->decode.snapshot = malloc(sizeof *job->decode.snapshot);
    }
    if (!job->decode.snapshot || !reserve_bytes(&job->input, input_size) ||
        !reserve_picture(host, &host->pixels, surface, pixels) ||
        !reserve_picture(host, &host->motion, surface, motion)) {
      return "could not allocate pending frame";
    }
    if (av1_coded_intra(type)) {
      memcpy(job->input.data, host->sequence.data, host->sequence_size);
      memcpy(job->input.data + host->sequence_size, packet.ptr + start, end - start);
    } else {
      // The decoder consumes the same absolute OBU offsets as the header scanner.
      memcpy(job->input.data, packet.ptr, packet.len);
    }
    memcpy(job->decode.snapshot, reader, sizeof *reader);
    host->pictures[surface] = (sequence_picture){width, height, depth, 0, layout};
    wuffs_av1__frame_prefix__export_grain(
        reader, wuffs_base__make_slice_u8(host->grain[surface], sizeof host->grain[surface]));
    av1_frame_decode_reference* reference = &sequence->surfaces[surface];
    reference->saved_altref_hint = av1_coded_inter(type)
                                      ? wuffs_av1__frame_prefix__reference_order_hint(reader, 6)
                                      : 0;
    reference->entropy = wuffs_base__make_slice_u8(
        sequence->contexts.data + surface * sequence->context_size,
        intent.refresh_slots ? sequence->context_size : 0);
    job->decode.input = wuffs_base__make_slice_u8(job->input.data, input_size);
    job->decode.entropy = reference->entropy;
  }
  sequence->frontier = staged;
  av1_frame_sync_pins(sequence);
  job->decode.event = av1_frame_frontier_event(&sequence->frontier, ticket);
  job->error = NULL;
  job->packet = packet_index;
  job->offset = (uint32_t)start;
  job->pts = pts;
  job->display_flags = (wuffs_av1__frame_prefix__resolved_frame_type(reader) == FRAME_KEY) |
                       ((type == FRAME_SHOW_EXISTING) ? 2 : 0);
  return NULL;
}
