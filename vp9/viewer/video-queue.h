#ifndef MOONSHOT_VIDEO_QUEUE_H
#define MOONSHOT_VIDEO_QUEUE_H

#include "vp9window.h"
#include "moon-trace.h"
#include "av1-play.h"
#include <stdlib.h>

enum {
  VIDEO_MAX_QUEUE_SLOTS = 12,  // Also the explicit --ahead limit.
  VIDEO_AV1_SEEK_SLOTS = 28,
  VIDEO_AV1_SEEK_BYTES = 1536u * 1024 * 1024,
  VIDEO_DEFAULT_QUEUE_BYTES = 192u * 1024 * 1024,
  VIDEO_BURST_QUEUE_BYTES = 768u * 1024 * 1024,
};

// Above INT_MAX. Keep this a byte count outside the enum.
#define VIDEO_AV1_RESERVE_BYTES (2560u * 1024u * 1024u)

// Only published or producer-owned slots may own a native picture.
// A spare retains its renderer allocation, never a decoder reference.
static inline void video_unpin(struct bitmap* b) {
  if (!b->release_native) return;
  b->release_native(b->native_owner);
  b->native_owner = NULL;
  b->release_native = NULL;
  b->av1.i420 = NULL;
}

static inline void video_dispose(struct bitmap b) {
  video_unpin(&b);
  free(b.pixels);
}

static inline size_t video_bitmap_bytes(const struct bitmap* b) {
  return b->capacity * sizeof(*b->pixels) + (b->release_native ? b->av1.bytes : 0);
}

static inline void video_unpin_range(struct bitmap* queue, unsigned slots,
                                     unsigned first, unsigned count) {
  for (unsigned i = 0; i < count; ++i) video_unpin(&queue[(first + i) % slots]);
}

// An AV1 temporal unit can reconstruct a run of hidden references before
// the next displayed picture. At 8K only three native+view slots fit the
// ordinary budget. Leave reverse, explicit depth and other codecs alone.
static inline bool video_av1_bursts(const struct vp9_play_frame* f, unsigned ahead, bool reverse) {
  return !ahead && !reverse && f->depth && f->codec == VP9_PLAY_CODEC_IMPLIED &&
         (uint64_t)f->width * f->height > 4096u * 2160;
}

// Even at HD, an AV2 pyramid can require six decodes for one output.
// Share only the ordinary burst budget. AV1 native loans, larger grants
// and extended seek priming depend on different decoder behavior.
static inline bool video_av2_bursts(const struct vp9_play_frame* f, unsigned ahead, bool reverse) {
  return !ahead && !reverse && f->depth && f->codec == VP9_PLAY_CODEC_AV2;
}

// Fast AV1 can deliver several pictures at once after a long hidden run.
// Wait for at most a sixth of a second of successors and bound the extra
// wall-clock wait by the same amount. Always allow a full queue to drain.
static inline bool video_av1_priming(int64_t pts, int64_t next, unsigned ready,
                                     unsigned slots, double seconds) {
  if (next <= pts || ready >= slots || seconds >= 1.0 / 6) return false;
  uint64_t interval = (uint64_t)next - (uint64_t)pts;
  return interval <= 25000000 && interval * ready < 160000000;
}

// Take the smaller of free RAM and remaining commit, adding back only
// reusable or releasable slots. Cap before adding to avoid overflow. A
// restart cannot progressively shrink the ring merely by retaining it.
static inline size_t video_av1_budget(uint64_t physical, uint64_t commit,
                                      const struct bitmap* queue) {
  uint64_t free_bytes = physical < commit ? physical : commit;
  uint64_t ceiling = UINT64_C(8) * VIDEO_BURST_QUEUE_BYTES;
  if (!free_bytes) return VIDEO_DEFAULT_QUEUE_BYTES;
  if (free_bytes >= ceiling) return VIDEO_BURST_QUEUE_BYTES;
  for (unsigned i = 0; i < VIDEO_MAX_QUEUE_SLOTS; ++i) {
    size_t cells = queue[i].capacity;
    if (cells > (ceiling - free_bytes) / sizeof(uint32_t)) return VIDEO_BURST_QUEUE_BYTES;
    free_bytes += cells * sizeof(uint32_t);
  }
  size_t budget = (size_t)(free_bytes / 8);
  return budget > VIDEO_DEFAULT_QUEUE_BYTES ? budget : VIDEO_DEFAULT_QUEUE_BYTES;
}

static inline unsigned video_av1_burst_limit(size_t frame_bytes, size_t budget, unsigned normal) {
  if (budget <= VIDEO_DEFAULT_QUEUE_BYTES || !frame_bytes) return normal;
  size_t n = budget / frame_bytes;
  unsigned cap = budget > VIDEO_BURST_QUEUE_BYTES ? VIDEO_AV1_SEEK_SLOTS : VIDEO_MAX_QUEUE_SLOTS;
  if (budget > VIDEO_AV1_SEEK_BYTES) cap = AV1_PLAY_QUEUE_SLOTS;
  return n > cap ? cap : n > normal ? (unsigned)n : normal;
}


// A first, non-seeking pass can also run out of queued pictures during
// long runs of hidden references. Wait for actual native pinning and two
// short consecutive intervals. Hold the queue lock through the grant.
// The old ready prefix and current destination must all be linear. Then
// increasing the divisor cannot change any occupied physical slot.
static inline size_t video_av1_startup_budget(uint64_t physical, uint64_t commit) {
  uint64_t available = physical < commit ? physical : commit;
  if (available < (UINT64_C(8) << 30)) return 0;
  available /= 8;
  return available < VIDEO_AV1_SEEK_BYTES ? (size_t)available : VIDEO_AV1_SEEK_BYTES;
}

// A fast opening pass can demonstrate a second need for space by draining
// over half a previously full FIFO. Recheck both memory limits at that
// point. Unlike the opening grant the old ring can already be 28 deep.
static inline size_t video_av1_reserve_budget(uint64_t physical, uint64_t commit) {
  uint64_t available = (physical < commit ? physical : commit) / 8;
  if (available <= VIDEO_AV1_SEEK_BYTES) return 0;
  return available < VIDEO_AV1_RESERVE_BYTES ? (size_t)available : VIDEO_AV1_RESERVE_BYTES;
}

// The total cannot exceed one eighth of opening availability. At the
// second decision require over 12 GiB free and charge at most one eighth
// of that free space in additional bytes. Credit existing allocations
// once, even when several show-existing commands share a native surface.
static inline size_t video_av1_reserve_grant(uint64_t physical, uint64_t commit,
    size_t opening, const struct bitmap* queue, unsigned slots) {
  size_t grant = video_av1_reserve_budget(physical, commit);
  if (!grant || !opening || opening > VIDEO_AV1_RESERVE_BYTES || !queue ||
      slots > VIDEO_AV1_SEEK_SLOTS) return 0;
  if (grant >= opening) return opening;
  for (unsigned i = 0; i < slots; ++i) {
    const struct bitmap* b = queue + i;
    if (b->capacity >= (opening - grant + 3) / 4) return opening;
    grant += b->capacity * 4;
    if (!b->release_native) continue;
    unsigned j = 0;
    while (j < i && queue[j].native_owner != b->native_owner) ++j;
    if (j != i) continue;
    if (b->av1.bytes >= opening - grant) return opening;
    grant += b->av1.bytes;
  }
  return grant;
}

static inline unsigned video_av1_startup_limit(const struct bitmap* queue, unsigned slots,
    unsigned first, unsigned ready, uint64_t index, int64_t pts, size_t frame_bytes, size_t budget) {
  unsigned cap = budget > VIDEO_AV1_SEEK_BYTES ? VIDEO_AV1_SEEK_SLOTS : VIDEO_MAX_QUEUE_SLOTS;
  if (!queue || !frame_bytes || ready < 2 || first >= slots || slots > cap ||
      ready >= slots - first || index < 2 || budget <= VIDEO_BURST_QUEUE_BYTES ||
      budget > VIDEO_AV1_RESERVE_BYTES || !queue[first + ready].release_native) return slots;
  for (unsigned k = 1; k <= 2; ++k) {
    const struct bitmap* previous = &queue[first + ready - k];
    if (previous->cycle || previous->index != index - k || pts <= previous->timestamp_ns ||
        (uint64_t)pts - (uint64_t)previous->timestamp_ns > 25000000) return slots;
    pts = previous->timestamp_ns;
  }
  // Existing charged capacities need not match the current viewport.
  // Limit by the largest retained charge, including the current writer.
  for (unsigned i = 0; i < slots; ++i) {
    size_t size = video_bitmap_bytes(&queue[i]);
    if (size > frame_bytes) frame_bytes = size;
  }
  return video_av1_burst_limit(frame_bytes, budget, slots);
}

// A slow indexed restart on a fast stream can precede a series of
// hidden references. Only enlarge the ring if a real native loan is
// available. Charge its full size plus the viewport to the queue. Do
// not credit old allocations when granting extra memory.
static inline size_t video_av1_seek_budget(uint64_t physical, uint64_t commit,
                                           double restart, int64_t pts, int64_t end) {
  uint64_t available = physical < commit ? physical : commit;
  if (restart < 0.5 || end <= pts || (uint64_t)end - (uint64_t)pts > 25000000 ||
      available < (UINT64_C(8) << 30)) return 0;
  available /= 8;
  return available < VIDEO_AV1_SEEK_BYTES ? (size_t)available : VIDEO_AV1_SEEK_BYTES;
}

// Keep the usual wall cap for limited rings. Once a seek itself has
// taken a second, spend at most half of the excess, capped at 270 ms
// total. The target is already visible. Stop at a full queue or 320 ms
// of successors even if there is more time.
static inline bool video_av1_seek_priming(int64_t pts, int64_t next, unsigned ready,
                                         unsigned slots, double seconds, double restart) {
  if (next <= pts || ready >= slots) return false;
  double limit = 1.0 / 6;
  if (slots >= 24 && restart > 1) {
    limit += (restart - 1) * 0.5;
    if (limit > 0.270) limit = 0.270;
  }
  uint64_t interval = (uint64_t)next - (uint64_t)pts;
  return seconds < limit && interval <= 25000000 && interval * ready < 320000000;
}

// Called with the queue lock held and no unpublished writer. A new picture
// size may lower the physical ring length after playback has already begun.
// Preserve the wrapped ready range in display order. Drop spare allocations,
// otherwise rotating the original ring eventually allocates the larger
// picture in every slot even when only two pictures can be ready at once.
static inline void video_shrink_queue(struct bitmap* queue, unsigned slots,
                                      unsigned first, unsigned ready) {
  MS_TRACE(VIDEO_QUEUE_SHRINK, slots, first, ready, 0);
  struct bitmap saved[AV1_PLAY_QUEUE_SLOTS];
  for (unsigned i = 0; i < ready; ++i) {
    unsigned src = (first + i) % slots;
    saved[i] = queue[src];
    queue[src] = (struct bitmap){0};
  }
  for (unsigned i = 0; i < slots; ++i) {
    video_dispose(queue[i]);
    queue[i] = (struct bitmap){0};
  }
  for (unsigned i = 0; i < ready; ++i) queue[i] = saved[i];
}

// A superseded picture can return to the producer slot via display history.
// Keep useful capacity, but release an unnecessarily large allocation when
// retaining one such buffer per slot would exceed the normal AV1 budget.
static inline void video_trim_slot_budget(struct bitmap* slot, size_t needed_cells, unsigned slots,
                                          size_t budget) {
  size_t budget_cells = budget / sizeof(*slot->pixels);
  if (slot->capacity > needed_cells && slot->capacity > budget_cells / slots) {
    MS_TRACE(VIDEO_QUEUE_TRIM, slot->capacity, needed_cells, slots, budget);
    video_dispose(*slot);
    *slot = (struct bitmap){0};
  }
}

static inline void video_trim_slot(struct bitmap* slot, size_t needed_cells, unsigned slots) {
  video_trim_slot_budget(slot, needed_cells, slots, VIDEO_DEFAULT_QUEUE_BYTES);
}

#endif
