// One speculative transport, independent of the playback decoder and audio.
// The UI can also take a small copy of an already decoded picture.
#include "moon-trace.h"

enum {
  THUMBNAIL_READY = WM_APP + 47,
  THUMBNAIL_WARM_MS = 40,
  THUMBNAIL_HOLD_MS = 32, // One bounded pause of an active HEVC group.
  THUMBNAIL_SETTLE_MS = 140,
  THUMBNAIL_STALL_MS = 192, // Retarget an obsolete pre-index read that stopped progressing.
  THUMBNAIL_PROBE_MS = 64,  // Bound progress probes, independent of packet count.
  THUMBNAIL_IDLE_THREADS = 8,
  THUMBNAIL_BUDGET_MS = 5000,
  THUMBNAIL_REFINE_MS = 60000,
  THUMBNAIL_CACHE = 32,  // 2.54 MiB at 192x108, 10.13 MiB at the DPI cap.
  THUMBNAIL_EARLY = 8,   // Up to 648 KiB of displayed samples during indexing.
  THUMBNAIL_NEIGHBORS = 3,
  THUMBNAIL_BATCH = 16,  // Under 1 MiB of staged BGR24 at the timeline size.
  THUMBNAIL_DEFERRED = 32,  // Ordinals only, no borrowed playback slots.
  THUMBNAIL_RUN = 256,   // One dense walk, drained concurrently by the UI.
  THUMBNAIL_DENSITY = 4, // Mean pictures per cell on dense walks.
  THUMBNAIL_AV1_DENSITY = 8,  // Up to 4K. Reuse long chains across narrower rails.
  THUMBNAIL_GRID = 8192,  // Safety bound for scheduling bits, no pixel reservation.
  THUMBNAIL_ORDER = THUMBNAIL_GRID,
  THUMBNAIL_BYTES = 256 << 20,  // Independent ceiling on packed timeline storage.
  THUMBNAIL_WIDTH = 192,
  THUMBNAIL_HEIGHT = 108,
};

struct thumbnail_key {
  LONG media;
  int64_t pts;
  int max_width, max_height;
  bool provisional;
  bool indexed;
  uint64_t frame;
  uint64_t restart; // Proof for a provisional image only, never an indexed ordinal.
  unsigned restart_kind;
};

struct thumbnail_image {
  struct thumbnail_key key;
  int width, height;
  bool draft;  // True only for a labeled keyframe while the target is pending.
  int64_t first, end;
  bool keyframe;  // Can stand in for the group [first,end) while labeled.
  bool sampled;   // Nearby time or provisional filtering. Refine on hover.
  // Followed by width * height opaque BGRA pixels in top-down order.
};

// A snapshot for a background batch. No grid pointers cross threads.
struct thumbnail_map {
  unsigned count, cursor, room;
  unsigned likely_begin, likely_end;
  int64_t start;
  uint64_t span;
  uint64_t occupied[THUMBNAIL_GRID / 64];
  bool coarse, final_pass, stream, sparse, tail, survey, points, av1_walk, guided;
};

struct thumbnail_cell {
  struct thumbnail_image meta;
  // Followed by width * height packed BGR triples. Alpha is always 255.
};

struct thumbnail_batch {
  unsigned count;
  struct thumbnail_cell* cells[THUMBNAIL_BATCH];
};

// The video producer may be many pictures ahead of the first paint or
// the index. Keep only tiny owned copies. Before publication, validate
// their decoder ordinals and PTS against the finished presentation index.
// The feed and grid share the same packed-image allowance.
struct thumbnail_feed {
  LONG media;
  // A positive grant is specific to one decoder pass and cannot be
  // applied to a visible or historical bitmap with a reused ordinal.
  LONG generation;
  int64_t anchor;
  uint64_t base, remaining;
  unsigned first, count, limit;
  uint32_t deferred;
  uint64_t frame[THUMBNAIL_DEFERRED];
  int64_t pts[THUMBNAIL_DEFERRED];
  ULONGLONG pressure;
  uint32_t* pixels;
  size_t capacity;
  struct thumbnail_map map;
  struct thumbnail_cell* cells[THUMBNAIL_GRID];
};

// Sorted by timestamp, then frame number. This directory is independent
// of the current seek geometry. A resize need only remap occupied bits,
// even when several old samples now fall inside a single pixel.
struct thumbnail_entry {
  int64_t first, end;
  uint64_t frame;
  struct thumbnail_cell* cell;
};

struct thumbnail_grid {
  struct thumbnail_map map;
  struct thumbnail_entry* entries;
  struct thumbnail_image* first;
  struct thumbnail_image* early[THUMBNAIL_EARLY];
  unsigned recent;
  struct thumbnail_image* displayed;
  bool waiting, indexed, table, posted;
  bool identified;
  // UI-owned. Only a missing ordinal merits a queue arrival wake.
  bool watch_queue;
  LONG queue_generation;
  unsigned queue_first, queue_ready, queue_slots;
  uint64_t queue_tail;
  uint64_t wanted;
  uint64_t seen;
  int64_t shown;
  const struct thumbnail_cell* decoded;
  struct thumbnail_image* expanded;
  struct thumbnail_image* resized;
  const struct thumbnail_image* original;
  unsigned filled, allocated, covered, limit, rail, revisit;
  unsigned surveys;
  // While the index is in flight, sample at most half of the small
  // recent cache. Keep hover history and never give unverified cells
  // credit for covering the committed timeline.
  unsigned scouts;
  unsigned scan;  // 1 + last byte percent, zero when unavailable.
  int64_t attempted[THUMBNAIL_CACHE / 2];
  int reported;  // Last progress update on the window thread.
  uint64_t frames;
  ULONGLONG pressure, measure;
  uint64_t seeded;
  LONG media;
  bool hover, paused_pass, dense, have_seed, starved;
  bool hinted;  // A moving drag borrowed the most recent dense dispatch.
  int kind;
  int64_t target, source;
};

struct thumbnail_worker {
  struct playback* play;
  HANDLE thread, changed;
  CONDITION_VARIABLE lead;
  ULONGLONG hold_until;  // Protected by play->mutex. Zero when not yielding.
  ULONGLONG park_until;  // Seek in progress. Resume this walk when playback has lead.
  PTP_WORK cancel_read;
  bool reading, cancelling;  // Protected by play->mutex.
  volatile LONG64 serial;
  LONG64 started;
  volatile LONG64 progress; // Only the active time-seek decoder updates this.
  LONG64 failed_serial, warmed_serial, starved_serial;
  // Mailboxes protected by play->mutex. No I/O or decoding under the lock.
  struct thumbnail_key key;
  uint64_t source_pixels;
  bool active, closing, have_draft, playing, warming, background;
  unsigned hover_threads;
  ULONGLONG last_target;
  bool parallel, paused_helpers;
  int64_t from, until;  // Unconsumed part of the current group, or empty.
  struct thumbnail_image* ready;
  struct thumbnail_image* scouted;
  struct thumbnail_image* nearby[THUMBNAIL_NEIGHBORS];
  bool automatic, completed, idle;
  // An inexact moving target can borrow the next sparse restart.
  // The UI owns settle. Both threads access focus under the lock.
  ULONGLONG settle, last_move;
  int64_t focus;
  bool focused;
  int direction;
  struct thumbnail_map plan;
  ULONGLONG expires;
  struct thumbnail_batch generated;
  // Only the window thread owns cache entries, including during GDI calls.
  struct thumbnail_image* cache[THUMBNAIL_CACHE];
  struct thumbnail_grid grid;
  // Window thread only. Bound retries per target, independent of the
  // automatic job currently occupying the worker.
  struct thumbnail_key failed_key;
  ULONGLONG failed_at;
  unsigned failures;
  bool retry, pressure, expired, timeout, readmit;
};

struct thumbnail_job {
  struct thumbnail_worker* worker;
  LONG64 serial;
  struct thumbnail_key key;
  ULONGLONG deadline, finish_by, hard_stop, park_limit;
  uint64_t frame;
  int64_t timestamp;
  struct thumbnail_image* image;
  struct bitmap scratch;
  struct viewer_seek_info info;
  FILE* probe;
  struct video_seek_table* table;
  ULONGLONG poll;
  int64_t position;
  uint64_t scan;
  struct video_index* index;
  uint64_t anchor, next, last;
  int64_t first, end;
  bool progressive, guide, have_draft, following, single;
  unsigned neighbors;
  bool automatic, idle, skipped, sent_exact, published, starved;
  unsigned hover_threads;
  int turn;
  int64_t focus;
  unsigned captured, turns;
  struct thumbnail_map plan;
};

static bool thumbnail_next(struct thumbnail_map* map, int64_t* pts);
static unsigned thumbnail_budget(uint64_t free_bytes);

static uint64_t thumbnail_free_bytes(void) {
  MEMORYSTATUSEX memory = {.dwLength = sizeof(memory)};
  return GlobalMemoryStatusEx(&memory)
      ? min(memory.ullAvailPhys, memory.ullAvailPageFile) : 0;
}

static unsigned thumbnail_available(void) {
  unsigned count = thumbnail_budget(thumbnail_free_bytes());
  return min(THUMBNAIL_GRID, count);
}

static uint64_t thumbnail_reserve(uint64_t pixels) {
  return 256 * 1024 * 1024 + pixels * 64;
}

static void thumbnail_poll(struct thumbnail_grid* grid, uint64_t pixels, ULONGLONG now) {
  if (now < grid->pressure) return;
  uint64_t available = thumbnail_free_bytes();
  grid->limit = min(THUMBNAIL_GRID, thumbnail_budget(available));
  grid->pressure = now + 2000;
  if (grid->starved) grid->starved = available < thumbnail_reserve(pixels);
}

// Media change, under the queue lock, before waking the new decoder.
static void thumbnail_begin(struct playback* play) {
  struct thumbnail_feed* feed = calloc(1, sizeof(*feed));
  if (feed) {
    feed->media = play->media_generation;
    feed->limit = thumbnail_available();
    feed->pressure = GetTickCount64() + 2000;
  }
  play->thumbnail_feed = feed;
}

// On an empty or depleted FIFO the producer should just publish the
// playback slot. Remember its identity while that slot may still be on
// screen or in the short UI history. Never pin a frame for this purpose.
static void thumbnail_defer_locked(struct playback* play, uint64_t frame, int64_t pts) {
  struct thumbnail_feed* feed = play->thumbnail_feed;
  if (!feed || frame >= PROVISIONAL_BASE || feed->media != play->media_generation) return;
  unsigned slot = (unsigned)(frame % THUMBNAIL_DEFERRED);
  feed->deferred |= UINT32_C(1) << slot;
  feed->frame[slot] = frame;
  feed->pts[slot] = pts;
}

static void thumbnail_end(struct playback* play) {
  EnterCriticalSection(&play->mutex);
  struct thumbnail_feed* feed = play->thumbnail_feed;
  play->thumbnail_feed = NULL;
  LeaveCriticalSection(&play->mutex);
  if (!feed) return;
  for (unsigned i = 0; i < feed->count; ++i)
    free(feed->cells[(feed->first + i) % THUMBNAIL_GRID]);
  free(feed->pixels);
  free(feed);
}

static void thumbnail_discard(struct thumbnail_batch* batch) {
  while (batch->count) free(batch->cells[--batch->count]);
}

static void thumbnail_pack_pixels(struct thumbnail_cell* cell, const struct thumbnail_image* image) {
  size_t pixels = (size_t)image->width * image->height;
  const uint8_t* src = (const uint8_t*)(image + 1);
  uint8_t* dst = (uint8_t*)(cell + 1);
  for (size_t i = 0; i < pixels; ++i) memcpy(dst + 3 * i, src + 4 * i, 3);
}

static struct thumbnail_cell* thumbnail_pack(const struct thumbnail_image* image) {
  size_t pixels = (size_t)image->width * image->height;
  struct thumbnail_cell* cell = malloc(sizeof(*cell) + 3 * pixels);
  if (!cell) return NULL;
  cell->meta = *image;
  thumbnail_pack_pixels(cell, image);
  return cell;
}

// Under the queue lock. The user can also pause with an empty ring.
static bool thumbnail_headroom(const struct playback* play) {
  return play->finished ||
         (play->slots && play->ready >= play->prime_count && play->ready + 1 >= play->slots);
}

// At most four single-picture probes in one media generation, with
// admission and withdrawal proportional to the current queue size.
static bool thumbnail_survey_lead(const struct playback* play, bool retained) {
  return play->slots && play->ready >= play->prime_count && play->ready >= 16 &&
         (retained ? 3u * play->ready >= 2u * play->slots :
                     4u * play->ready >= 3u * play->slots);
}

// Large pictures can leave too little CPU and memory bandwidth for the
// playback decoder. Start a new hover near a full ring. Let an existing
// run absorb a small dip, but never keep it ahead of an empty queue.
static bool thumbnail_pressure(const struct playback* play, bool playing,
                               uint64_t pixels, bool retained) {
  if (!playing || pixels <= 3840 * 2160 || thumbnail_headroom(play)) return false;
  return !retained || !play->ready || play->ready + 1 < play->prime_count ||
         play->ready + max(2u, play->slots / 8) < play->slots;
}

static unsigned thumbnail_slot(const struct thumbnail_map* map, int64_t pts) {
  // The range check also handles PTS values below the first presentation.
  uint64_t offset = (uint64_t)pts - (uint64_t)map->start;
  if (!map->count || offset >= map->span) return THUMBNAIL_GRID;
  if (map->span <= UINT64_MAX / map->count) return (unsigned)(offset * map->count / map->span);
  // Very long timelines. Compare exact rounded-up boundaries without
  // multiplying a full timestamp by the number of cells.
  unsigned lo = 0, hi = map->count;
  while (lo + 1 < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    uint64_t boundary = map->span / map->count * mid +
        ((map->span % map->count) * mid + map->count - 1) / map->count;
    if (offset >= boundary) lo = mid;
    else hi = mid;
  }
  return lo;
}

static bool thumbnail_occupied(const struct thumbnail_map* map, unsigned slot) {
  return slot >= map->count || (map->occupied[slot / 64] & (UINT64_C(1) << (slot % 64)));
}

static bool thumbnail_likely(const struct thumbnail_map* map, unsigned slot) {
  return slot >= map->likely_begin && slot < map->likely_end;
}

// Place a picture by the middle of its display interval. A millisecond
// timebase can round a frame start just below the intended cell boundary.
static unsigned thumbnail_frame_slot(const struct thumbnail_map* map, int64_t first, int64_t end) {
  if (end > first) first += (int64_t)(((uint64_t)end - (uint64_t)first) / 2);
  return thumbnail_slot(map, first);
}

static int64_t thumbnail_center(const struct thumbnail_map* map, unsigned slot) {
  // On dense walks we already traverse the pictures at the actual mouse
  // positions. Use the same endpoint-inclusive division as control_rail_time.
  if (map->points) {
    unsigned last = map->count - 1;
    if (slot == last) return map->start + (int64_t)map->span - 1;
    uint64_t delta = map->span / last * slot + (map->span % last) * slot / last;
    return map->start + (int64_t)delta;
  }
  uint64_t twice = 2 * map->count, center = 2 * slot + 1;
  uint64_t offset = map->span / twice * center + (map->span % twice) * center / twice;
  // With less than two ticks per cell the rounded midpoint can fall
  // before the first integer in its cell. At least one tick fits by
  // construction, so moving it one tick right always suffices.
  if (map->span < twice && offset * map->count < map->span * slot) ++offset;
  return map->start + (int64_t)offset;
}

struct thumbnail_range { unsigned begin, end; };

// Lower bound among the physical pointer positions. For a clipped offset
// x < span, ceil(x * (count - 1) / span) equals floor(x * count / span)
// or its successor. One timestamp comparison resolves both cases and
// includes the special last point at end - 1 without a wide product.
static unsigned thumbnail_column(const struct thumbnail_map* map, int64_t pts) {
  unsigned slot = thumbnail_slot(map, pts);
  if (slot >= map->count) return map->count;
  return slot + (thumbnail_center(map, slot) < pts);
}

// A long-held picture can supply several seek positions. Credit exactly
// the centers in its clipped [first,end) interval. A shorter picture still
// supplies one sample to the cell containing its display midpoint.
static struct thumbnail_range thumbnail_cells(const struct thumbnail_map* map,
                                               int64_t first, int64_t end) {
  first = max(first, map->start);
  end = min(end, map->start + (int64_t)map->span);
  if (!map->count || end <= first) return (struct thumbnail_range){0};
  if (map->points)
    return (struct thumbnail_range){thumbnail_column(map, first), thumbnail_column(map, end)};
  unsigned lo = thumbnail_slot(map, first);
  unsigned hi = thumbnail_slot(map, end - 1);
  if (lo != hi) {
    if (thumbnail_center(map, lo) < first) ++lo;
    if (thumbnail_center(map, hi) >= end) --hi;
    if (lo > hi) lo = hi = thumbnail_frame_slot(map, first, end);
  }
  return (struct thumbnail_range){lo, hi + 1};
}

static unsigned thumbnail_hole(const struct thumbnail_map* map, struct thumbnail_range cells) {
  for (unsigned i = cells.begin; i < cells.end; ++i)
    if (!thumbnail_occupied(map, i)) return i;
  return THUMBNAIL_GRID;
}

static unsigned thumbnail_cover(struct thumbnail_map* map, struct thumbnail_range cells) {
  unsigned added = 0;
  for (unsigned i = cells.begin; i < cells.end; ++i) {
    if (thumbnail_occupied(map, i)) continue;
    map->occupied[i / 64] |= UINT64_C(1) << (i % 64);
    ++added;
  }
  return added;
}

static bool thumbnail_same_frame(struct thumbnail_key a, struct thumbnail_key b) {
  return a.indexed && b.indexed ? a.frame == b.frame : a.pts == b.pts;
}

static bool thumbnail_live(void* opaque) {
  struct thumbnail_job* job = opaque;
  struct playback* play = job->worker->play;
  return InterlockedCompareExchange64(&job->worker->serial, 0, 0) == job->serial &&
         InterlockedCompareExchange(&play->media_generation, 0, 0) == job->key.media &&
         running(play) && GetTickCount64() < job->deadline;
}

// Only pre-index time seeks use this callback. Waiting for the shared
// Cluster survey polls live() without decoding or even moving the file.
// Check for progress at most every 64 ms, on the reader's own thread.
// A stalled device makes no calls at all. Never query it from the UI.
static bool thumbnail_time_live(void* opaque) {
  struct thumbnail_job* job = opaque;
  if (!thumbnail_live(job)) return false;
  ULONGLONG now = GetTickCount64();
  if (now >= job->poll) {
    job->poll = now + THUMBNAIL_PROBE_MS;
    int64_t pos = _ftelli64(job->probe);
    uint64_t scan = 0;
#ifdef WUFFS_VIEWER_AV1
    uint64_t size;
    if (!video_seek_scan_position(job->table, &scan, &size)) scan = 0;
#endif
    bool advanced = pos >= 0 && job->position >= 0 && pos != job->position;
    if (pos >= 0) job->position = pos;
    if (advanced || (job->scan && scan > job->scan))
      InterlockedExchange64(&job->worker->progress, (LONG64)now);
    if (scan > job->scan) job->scan = scan;
    return thumbnail_live(job);
  }
  return true;
}

// Both indexed transports expose presentation ordinals and independently
// verified restart offsets. Provisional AV1 seeks remain AV1-specific.
static bool thumbnail_obu(const struct video_index* index) {
#ifdef WUFFS_VIEWER_AV2
  if (video_index_is_av2(index)) return true;
#endif
  return video_index_is_av1(index);
}

// Transfer the only mailbox slot. An exact image may overtake an unread
// draft. A superseded or cancelled job cannot publish either one.
static void thumbnail_publish(struct thumbnail_job* job) {
  struct thumbnail_worker* worker = job->worker;
  struct playback* play = worker->play;
  struct thumbnail_image* discard = job->image;
  EnterCriticalSection(&play->mutex);
  bool current = thumbnail_live(job);
  MS_TRACE(THUMB_PUBLISH, job->serial, job->image->first, job->image->draft, current);
  if (current) {
    if (!job->image->draft) job->sent_exact = true;
    discard = worker->ready;
    worker->ready = job->image;
  }
  LeaveCriticalSection(&play->mutex);
  job->image = NULL;
  free(discard);
  if (current) PostMessageW(play->window, THUMBNAIL_READY, 0, 0);
}

// Neighbors are optional. Never delay publication of the requested picture
// for a speculative read, and never raise extra UI notifications for them.
static void thumbnail_stage(struct thumbnail_job* job) {
  struct thumbnail_worker* worker = job->worker;
  EnterCriticalSection(&worker->play->mutex);
  if (thumbnail_live(job)) {
    struct thumbnail_image* old = worker->nearby[job->neighbors];
    worker->nearby[job->neighbors++] = job->image;
    job->image = old;
  }
  LeaveCriticalSection(&worker->play->mutex);
  free(job->image);
  job->image = NULL;
}

// One bilinear sample can miss nearly the whole source footprint of a
// small preview. At 4:1 or beyond, take two samples per reduced axis,
// centered in the two halves, then bilinearly combine those. This bounds
// work by preview size even for 8K. Use the same grid on all input paths.
static int thumbnail_axis(unsigned source, int target) {
  return source >= 4u * (unsigned)target ? 2 * target : target;
}

// With an odd number of donor pixels per intermediate sample, the
// sample falls on an exact donor center. No fractional tap contributes.
static bool thumbnail_centers(unsigned donor, int target) {
  return donor && !(donor % (unsigned)target) && (donor / (unsigned)target) % 2;
}

// Exact half-size bilinear second pass. At a 1/2 weight on both axes,
// each byte is rounded once after summing all four pixels. The two
// independent 16-bit lanes of each sum never exceed 4 * 255 + 2. The
// odd strides can subsample an already converted view directly.
static void thumbnail_half(uint32_t* dst, int w, int h, const uint32_t* src, int sw, int sh) {
  int dx = sw / (2 * w), dy = sh / (2 * h);
  const uint32_t mask = 0x00ff00ffu;
  for (int y = 0; y < h; ++y) {
    const uint32_t* top = src + (size_t)(2 * y * dy + dy / 2) * sw;
    const uint32_t* bot = top + dy * sw;
    for (int x = dx / 2; x < sw; x += 2 * dx) {
      uint32_t a = top[x], b = top[x + dx], c = bot[x], d = bot[x + dx];
      uint32_t br = (a & mask) + (b & mask) + (c & mask) + (d & mask) + 0x00020002u;
      uint32_t ga = ((a >> 8) & mask) + ((b >> 8) & mask) +
                    ((c >> 8) & mask) + ((d >> 8) & mask) + 0x00020002u;
      *dst++ = ((br >> 2) & mask) | (((ga >> 2) & mask) << 8);
    }
  }
}

// Already-converted display pixels or the bounded intermediate of a
// sparse decoder conversion. Never interpolate in PQ or in a packed
// 10-bit surface.
static bool thumbnail_scale_work(uint32_t* dst, int w, int h, const uint32_t* src,
                                 int sw, int sh, struct bitmap* scratch) {
  if (!src || !dst || sw < 1 || sh < 1 || w < 1 || h < 1 || w > 384 || h > 216) return false;
  // An anisotropic first pass may already round one axis. Combining
  // both axes at once would then be off by a step on some pixels.
  if ((sw == 2 * w) == (sh == 2 * h) &&
      thumbnail_centers(sw, 2 * w) && thumbnail_centers(sh, 2 * h)) {
    thumbnail_half(dst, w, h, src, sw, sh);
    return true;
  }
  int mw = thumbnail_axis(sw, w), mh = thumbnail_axis(sh, h);
  if (mw == w && mh == h) return vp9_scale_bgra(dst, w, h, src, sw, sh);
  size_t count = (size_t)mw * mh;
  uint32_t* mid = scratch ? scratch->pixels : NULL;
  if (!scratch || scratch->capacity < count) {
    mid = realloc(mid, count * sizeof(*mid));
    if (scratch && mid) scratch->pixels = mid, scratch->capacity = count;
  }
  if (!mid) return false;
  bool ok = vp9_scale_bgra(mid, mw, mh, src, sw, sh);
  if (ok) {
    if (mw == 2 * w && mh == 2 * h) thumbnail_half(dst, w, h, mid, mw, mh);
    else ok = vp9_scale_bgra(dst, w, h, mid, mw, mh);
  }
  if (!scratch) free(mid);
  return ok;
}

static bool thumbnail_scale(uint32_t* dst, int w, int h, const uint32_t* src, int sw, int sh) {
  return thumbnail_scale_work(dst, w, h, src, sw, sh, NULL);
}

#ifdef VIEWER_HAS_AV1
// The display and preview use identical centered Q8 interpolation after
// SDR conversion. At donor size m*k with odd k, donor coordinate
// i*k+k/2 (integer division) maps to exactly the same unrounded source
// position as preview coordinate i at size m. Both axes must agree,
// otherwise the donor would add an extra filtering and rounding step.
static bool thumbnail_valid_view(const struct bitmap* b) {
  return b->pixels && !b->view_hdr10 && b->view_offset <= b->capacity &&
      b->view_width && b->view_height && b->view_width <= b->width && b->view_height <= b->height &&
      (size_t)b->view_width * b->view_height <= b->capacity - b->view_offset;
}

static bool thumbnail_view_fits(const struct bitmap* b, int mw, int mh) {
  return thumbnail_valid_view(b) &&
      ((b->view_width == b->width && b->view_height == b->height) ||
       (thumbnail_centers(b->view_width, mw) && thumbnail_centers(b->view_height, mh)));
}

static bool thumbnail_expensive(const struct vp9_play_frame* f, int w, int h) {
  return f->depth && (f->depth > 8 || hdr_frame_converts(f)) &&
      (uint64_t)f->width * f->height >= 1920 * 1080 &&
      f->width >= 4u * (unsigned)w && f->height >= 4u * (unsigned)h;
}

static bool thumbnail_can_sample(const struct bitmap* b, int w, int h) {
  if (!thumbnail_valid_view(b) || !thumbnail_expensive(&b->av1, w, h) ||
      b->view_width < 2u * (unsigned)w || b->view_height < 2u * (unsigned)h) return false;
  uint32_t vw, vh;
  av1_view_size(&b->av1, b->view_width, b->view_height, &vw, &vh);
  return b->view_width == vw && b->view_height == vh;
}
#endif

// Use the ordinary SDR color path, including HDR tone mapping and sparse
// conversion. Only the small fitted view survives the callback.
static struct thumbnail_image* thumbnail_convert(struct thumbnail_job* job, struct bitmap* b,
    const struct vp9_play_frame* f, struct thumbnail_key key, int64_t first, int64_t end, bool draft) {
  if (!f || f->missing || f->skipped || !f->i420 ||
      !vp9_play_valid_dimensions(f->width, f->height) || key.max_width < 1 ||
      key.max_height < 1 || key.max_width > 384 || key.max_height > 216) return NULL;
  int w, h;
  vp9_fit_viewport(key.max_width, key.max_height,
      f->render_width ? f->render_width : f->width,
      f->render_height ? f->render_height : f->height, &w, &h);
#ifdef VIEWER_HAS_AV1
  int mw = thumbnail_axis(f->width, w), mh = thumbnail_axis(f->height, h);
  bool ok = f->depth ? av1_preview_view(b, f, mw, mh) : vp9_preview_i420(b, f, mw, mh);
#else
  bool ok = vp9_bitmap_convert(b, f);
#endif
  if (!ok || (job && !thumbnail_live(job))) return NULL;
  size_t bytes = (size_t)w * h * sizeof(uint32_t);
  struct thumbnail_image* image = malloc(sizeof(*image) + bytes);
  if (!image) return NULL;
  uint32_t* pixels = (uint32_t*)(image + 1);
  if (!thumbnail_scale(pixels, w, h, b->pixels, (int)b->width, (int)b->height)) {
    free(image);
    return NULL;
  }
  *image = (struct thumbnail_image){key, w, h, draft, first, end, draft, false};
  return image;
}

static struct thumbnail_image* thumbnail_render(struct thumbnail_job* job,
    const struct vp9_play_frame* f, struct thumbnail_key key, int64_t first, int64_t end, bool draft) {
  return thumbnail_convert(job, &job->scratch, f, key, first, end, draft);
}

#ifdef VIEWER_HAS_AV1
// Borrow the native frame only during the callback.
static struct thumbnail_image* thumbnail_from_frame(const struct vp9_play_frame* f,
    struct thumbnail_key key, int64_t first, int64_t end) {
  struct bitmap scratch = {0};
  struct thumbnail_image* image = thumbnail_convert(NULL, &scratch, f, key, first, end, false);
  free(scratch.pixels);
  return image;
}
#endif

// Only for nondecreasing display clocks. A positive duration excludes
// a duplicate successor. Also reject the last picture in a tied group.
static bool thumbnail_unique(const struct video_index* index, uint64_t frame,
                             int64_t first, int64_t end) {
  int64_t previous, ignored;
  return first < end && (!frame ||
      (video_index_frame_interval(index, frame - 1, &previous, &ignored) && previous < first));
}

#ifdef WUFFS_VIEWER_AV1
// Called only for a matching full-index restart on the current ordinary
// timeline. Do not infer success from the absence of a pending re-seek.
static void thumbnail_confirm_locked(struct playback* play, LONG generation, int64_t anchor,
    int64_t first_pts, const struct viewer_seek_info* info, uint64_t count) {
  struct thumbnail_feed* feed = play->thumbnail_feed;
  uint64_t base;
  int64_t first, end;
  if (!feed || feed->media != play->media_generation || !play->index || !play->scan_done ||
      play->decode_from != PROVISIONAL_BASE || generation != play->decoder_generation ||
      generation == play->canceled_decoder_generation || play->reseek_index ||
      play->anchor_ns != anchor || first_pts == INT64_MIN || !info->proven ||
      !info->restart_offset || info->steps_back || !count || count >= PROVISIONAL_BASE) return;
  // An IDR is independent. A strict H.264 restart may still need a later
  // long-term reference check. AV1 rejects decreasing time at index build.
  if (video_index_is_av1(play->index) ? info->restart_kind != VIEWER_RESTART_UNCHECKED
                                     : info->restart_kind != VIEWER_RESTART_IDR) return;
  if (!video_index_frame_at_time(play->index, anchor, &base) || base >= count ||
      !video_index_frame_interval(play->index, base, &first, &end) || first != first_pts ||
      anchor < first || anchor >= end || !thumbnail_unique(play->index, base, first, end)) return;
  feed->generation = generation;
  feed->anchor = anchor;
  feed->base = base;
  feed->remaining = count - base;
}
#endif

static bool thumbnail_current_locked(const struct playback* play,
                                     const struct thumbnail_feed* feed, LONG generation) {
  return feed->remaining && feed->generation == generation && play->anchor_ns == feed->anchor &&
         play->decode_from == PROVISIONAL_BASE && generation != play->canceled_decoder_generation &&
         play->index && !play->reseek_index && !play->decode_reverse;
}

enum thumbnail_seed_kind {
  THUMB_NATIVE,        // Full preview filter from the original planes.
  THUMB_VIEW,          // Same taps, from a native or center-aligned SDR view.
  THUMB_VIEW_SAMPLE,   // Additional interpolation of a smaller display view.
  THUMB_LEAD_SAMPLE,   // One bilinear pass to avoid a second large HDR job.
};

// Called only by the decoder. Prefer the already converted display view.
// For expensive pictures, keep a time-correct sample if a full quality
// result would need another HDR pass. A hover still requests the exact
// target from the independent worker.
// Never borrow an already published view. The window can switch files
// during conversion, so reacquire the feed and check both generations.
static bool thumbnail_decoded_source(struct playback* play, LONG generation,
    const struct vp9_play_frame* f, const struct bitmap* view, bool late) {
  if (f->missing || f->skipped || !f->i420 ||
      !vp9_play_valid_dimensions(f->width, f->height)) return false;
  int w, h;
  vp9_fit_viewport(THUMBNAIL_WIDTH, THUMBNAIL_HEIGHT,
      f->render_width ? f->render_width : f->width,
      f->render_height ? f->render_height : f->height, &w, &h);
  const uint32_t* pixels = NULL;
  unsigned sw = f->width, sh = f->height;
  enum thumbnail_seed_kind kind = THUMB_NATIVE;
  if (view) {
    if (!view->pixels || view->width != sw || view->height != sh ||
        view->timestamp_ns != f->timestamp_ns) return false;
    kind = THUMB_VIEW;
    if (!f->depth) {
      if (view->av1.i420 || (size_t)sw * sh > view->capacity) return false;
      pixels = view->pixels;
    }
  }
#ifdef VIEWER_HAS_AV1
  if (late && (view || f->depth != 8 || f->layout || f->index >= PROVISIONAL_BASE ||
               f->width < 4u * (unsigned)w || f->height < 4u * (unsigned)h ||
               hdr_frame_converts(f))) return false;
  bool expensive = late || thumbnail_expensive(f, w, h);
  if (view && f->depth) {
    if (view->av1.index != f->index || view->av1.timestamp_ns != f->timestamp_ns ||
        view->av1.width != sw || view->av1.height != sh) return false;
    if (!thumbnail_view_fits(view, thumbnail_axis(sw, w), thumbnail_axis(sh, h))) {
      if (!thumbnail_can_sample(view, w, h)) return false;
      kind = THUMB_VIEW_SAMPLE;
    }
    pixels = view->pixels + view->view_offset;
    sw = view->view_width;
    sh = view->view_height;
  }
#else
  // The standalone VP9 viewer already made full BGRA for this slot.
  // Never run another full-frame conversion to produce a preview.
  if (!pixels) return false;
#endif
  if (late) {
    if (!TryEnterCriticalSection(&play->mutex)) return false;
  } else EnterCriticalSection(&play->mutex);
  struct thumbnail_feed* feed = play->thumbnail_feed;
  bool wanted = feed && feed->media == play->media_generation &&
                generation == play->decoder_generation && feed->count < feed->limit;
  if (late && wanted)
    wanted = feed->map.count && thumbnail_obu(play->index) &&
             generation != play->canceled_decoder_generation && !play->reseek_index;
  int64_t first = f->timestamp_ns, end = first;
  uint64_t frame = f->index;
  bool relative = frame >= PROVISIONAL_BASE;
  if (wanted && relative) {
    uint64_t offset = frame - PROVISIONAL_BASE;
    wanted = thumbnail_current_locked(play, feed, generation) && offset < feed->remaining;
    if (wanted) frame = feed->base + offset;
  }
  if (wanted && play->index && (relative || feed->map.count)) {
    wanted = video_index_frame_interval(play->index, frame, &first, &end) &&
             first == f->timestamp_ns && end >= first &&
             (!relative || thumbnail_unique(play->index, frame, first, end)) &&
             (!feed->map.count ||
              thumbnail_hole(&feed->map, thumbnail_cells(&feed->map, first, end)) < THUMBNAIL_GRID);
  }
  LONG media = play->media_generation;
  // Transfer ownership across the unlocked conversion. A concurrent
  // media switch can dispose of the empty feed without waiting for us.
  struct bitmap scratch = {0};
  if (wanted && !late) {
    scratch.pixels = feed->pixels;
    scratch.capacity = feed->capacity;
    feed->pixels = NULL;
    feed->capacity = 0;
  }
  LeaveCriticalSection(&play->mutex);
  if (!wanted) return false;
  LARGE_INTEGER begin;
  QueryPerformanceCounter(&begin);
  struct thumbnail_key key = {.media = media, .frame = frame, .pts = first,
      .max_width = THUMBNAIL_WIDTH, .max_height = THUMBNAIL_HEIGHT};
  struct thumbnail_image* image = NULL;
#ifdef VIEWER_HAS_AV1
  if (!view && !expensive) {
    image = thumbnail_convert(NULL, &scratch, f, key, first, end, false);
  } else
#endif
  {
    image = malloc(sizeof(*image) + (size_t)w * h * 4);
    if (image) {
      bool ok;
#ifdef VIEWER_HAS_AV1
      if (!view) {
        // Both axes shrink by at least 4:1. The fused converter therefore
        // fits its result directly in the allocated image.
        kind = THUMB_LEAD_SAMPLE;
        struct bitmap small = {.pixels = (uint32_t*)(image + 1), .capacity = (size_t)w * h};
        ok = av1_preview_view(&small, f, w, h);
      } else
#endif
        ok = thumbnail_scale_work((uint32_t*)(image + 1), w, h, pixels, sw, sh, &scratch);
      *image = (struct thumbnail_image){.key = key, .width = w, .height = h,
          .first = first, .end = end, .sampled = kind >= THUMB_VIEW_SAMPLE};
      if (!ok) {
        free(image);
        image = NULL;
      }
    }
  }
  if (relative && image) image->sampled = true;
  struct thumbnail_cell* cell = image ? thumbnail_pack(image) : NULL;
  free(image);
  bool consumed = false;
  if (late) {
    if (!TryEnterCriticalSection(&play->mutex)) {
      free(cell);
      return false;
    }
  } else EnterCriticalSection(&play->mutex);
  feed = play->thumbnail_feed;
  if (feed && feed->media == media && generation == play->decoder_generation) {
    if (!feed->pixels && scratch.capacity <= 4u * THUMBNAIL_WIDTH * THUMBNAIL_HEIGHT) {
      feed->pixels = scratch.pixels;
      feed->capacity = scratch.capacity;
      scratch.pixels = NULL;
    }
    if (cell && feed->count < feed->limit &&
        (!relative || thumbnail_current_locked(play, feed, generation)) &&
        (!late || (generation != play->canceled_decoder_generation && !play->reseek_index))) {
      if (late) thumbnail_cover(&feed->map, thumbnail_cells(&feed->map, first, end));
      feed->cells[(feed->first + feed->count++) % THUMBNAIL_GRID] = cell;
      cell = NULL;
      consumed = true;
    }
  }
  LeaveCriticalSection(&play->mutex);
  free(scratch.pixels);
  free(cell);
  // z: media, decoder generation, frame, seed kind, retained, start QPC.
  MS_TRACE(THUMB_SEED, generation, f->index, kind, consumed);
  present_note('z', media, generation, f->index, kind, consumed, begin.QuadPart);
  return consumed;
}

static bool thumbnail_decoded_view(struct playback* play, LONG generation,
                                   const struct vp9_play_frame* f, const struct bitmap* view) {
  return thumbnail_decoded_source(play, generation, f, view, false);
}

#ifdef VIEWER_HAS_AV1
static void thumbnail_decoded(struct playback* play, LONG generation,
                              const struct vp9_play_frame* f) {
  (void)thumbnail_decoded_view(play, generation, f, NULL);
}
#endif

// Unlike the fast AVC path, HEVC can split one picture into wavefront
// jobs. Ordered edits have no global NAL index and stay on the serial path.
static bool thumbnail_hevc(const struct video_index* index) {
  return video_index_nal_preview(index) && !video_index_fast_preview(index);
}

// Commit a verified display interval while its request is still live.
// Once committed it belongs to the current media, even if a later request
// interrupts the walk. The UI remaps intervals at the current rail width.
// Consumes the cell on all paths. Zero means the handoff failed.
static unsigned thumbnail_commit_cell(struct thumbnail_job* job, struct thumbnail_cell* cell) {
  struct thumbnail_worker* worker = job->worker;
  unsigned used = 0;
  EnterCriticalSection(&worker->play->mutex);
  if (thumbnail_live(job) && worker->generated.count < THUMBNAIL_BATCH) {
    worker->generated.cells[worker->generated.count++] = cell;
    used = worker->generated.count;
    job->published = true;
  }
  LeaveCriticalSection(&worker->play->mutex);
  if (!used) free(cell);
  return used;
}

// An indexed hover may already require hundreds of earlier pictures.
// Share the verified output with the rail, without waiting for a free
// mailbox slot or slowing an underfilled playback ring.
static void thumbnail_donate(struct thumbnail_job* job, const struct vp9_play_frame* f,
                             int64_t first, int64_t end) {
  struct thumbnail_range cells = thumbnail_cells(&job->plan, first, end);
  unsigned slot = thumbnail_hole(&job->plan, cells);
  if (slot == THUMBNAIL_GRID || f->skipped || f->missing || !f->i420 ||
      !vp9_play_valid_dimensions(f->width, f->height)) return;
  struct thumbnail_key key = {.media = job->key.media, .indexed = true, .frame = f->index,
      .pts = first, .max_width = THUMBNAIL_WIDTH, .max_height = THUMBNAIL_HEIGHT};
  struct thumbnail_image* image = thumbnail_render(job, f, key, first, end, false);
  if (!image) return;
  struct thumbnail_cell* cell = thumbnail_pack(image);
  free(image);
  if (cell && thumbnail_commit_cell(job, cell)) {
    thumbnail_cover(&job->plan, cells);
    --job->plan.room;
    MS_TRACE(THUMB_DONATE, job->serial, f->index, slot, job->plan.room);
  }
}

static bool thumbnail_capture(void* opaque, const struct vp9_play_frame* f) {
  struct thumbnail_job* job = opaque;
  if (job->image || !thumbnail_live(job)) return false;
  struct thumbnail_worker* worker = job->worker;
  struct playback* play = worker->play;
  bool draft = false, nearby = job->following;
  int64_t first = 0, end = 0;
  if (job->progressive || job->following) {
    if (f->index != job->next++ ||
        !video_index_frame_interval(job->index, f->index, &first, &end) ||
        f->timestamp_ns != first || end < first) return false;
  }
  if (job->following) {
    if ((uint64_t)f->width * f->height > 1920 * 1080) return false;
  } else if (job->progressive) {
    // The UI can retarget within this group without tearing down the
    // decoder. Close the consumed interval before deciding what to paint.
    EnterCriticalSection(&play->mutex);
    if (!thumbnail_live(job)) {
      LeaveCriticalSection(&play->mutex);
      return false;
    }
    job->key = worker->key;
    worker->from = job->key.pts >= end ? end : worker->until;
    bool playing = worker->playing;
    bool yield = playing && !play->finished && play->ready < play->prime_count;
    bool donate = job->plan.room && worker->generated.count < THUMBNAIL_BATCH &&
                  (!playing || thumbnail_headroom(play));
    LeaveCriticalSection(&play->mutex);
    if (job->key.pts < first) return false;
    if (job->key.pts >= end) {
      if (f->index == job->anchor && !job->have_draft) {
        draft = true;
        end = job->end;
      } else if (!playing && job->key.indexed && f->index < job->key.frame &&
                 job->key.frame - f->index <= THUMBNAIL_NEIGHBORS &&
                 job->neighbors < THUMBNAIL_NEIGHBORS && end > first) {
        // These display pictures must be decoded on the way to the target.
        // Keep a few for reversing the pointer without a second seek.
        nearby = true;
      } else {
        if (donate) thumbnail_donate(job, f, first, end);
        // Yield bandwidth between full-size pictures when playing short
        // of the normal priming level. Never wait for a full FIFO.
        if (yield) SwitchToThread();
        return thumbnail_live(job);
      }
    } else if (!video_index_frame_at_time(job->index, job->key.pts, &job->frame) ||
               job->frame != f->index) return false;
  } else if (job->key.provisional) {
    // The transport renumbers its proven, time-selected picture to zero.
    // Never use an unverified restart, even as a temporary preview.
    if (!job->info.proven || f->index) return false;
    if (!job->info.steps_back) {
      job->key.restart = job->info.restart_offset;
      job->key.restart_kind = job->info.restart_kind;
    }
  } else if (f->index != job->frame || f->timestamp_ns != job->timestamp) return false;
  if (!job->following && !job->progressive) first = f->timestamp_ns;
  if (f->skipped || f->missing || !f->i420 || !vp9_play_valid_dimensions(f->width, f->height))
    return nearby && !job->following;
  struct thumbnail_key key = job->key;
  if (nearby || draft) {
    uint64_t frame;
    if (!video_index_frame_at_time(job->index, first, &frame) || frame != f->index)
      return !job->following;
    key.frame = f->index;
    key.indexed = true;
    key.pts = first;
  }
  job->image = thumbnail_render(job, f, key, first, end, draft);
  if (nearby) {
    if (job->image) thumbnail_stage(job);
    else if (job->following) return false;
    return thumbnail_live(job) && (!job->following || job->neighbors < THUMBNAIL_NEIGHBORS);
  }
  if (draft) {
    if (job->image) thumbnail_publish(job);
    return thumbnail_live(job);
  }
  // Only paused, low-cost indexed previews may continue a few pictures.
  // Use this same decoder, never another seek. Keep the deadline cooperative.
  if (job->image && job->key.indexed && !job->progressive && !job->single &&
#ifdef WUFFS_VIEWER_AV1
      !video_index_program(job->index) &&
#endif
      (uint64_t)f->width * f->height <= 1920 * 1080) {
    EnterCriticalSection(&play->mutex);
    if (thumbnail_live(job) && !worker->playing && worker->key.indexed)
      worker->warming = job->following = true;
    LeaveCriticalSection(&play->mutex);
    if (job->following) {
      thumbnail_publish(job);
      ULONGLONG until = GetTickCount64() + THUMBNAIL_WARM_MS;
      if (job->deadline > until) job->deadline = until;
      job->next = f->index + 1;
      return thumbnail_live(job);
    }
  }
  return false;
}

// Linear AV1 and indexed NAL streams have nondecreasing display timestamps.
// Avoid navigating across ordered cuts, or paying to decode an earlier
// group when the requested picture has its own restart.
static void thumbnail_plan(struct thumbnail_job* job, uint64_t source_pixels) {
  struct video_index* index = job->index;
  if (!job->frame || !(thumbnail_obu(index) ||
      (job->plan.count && video_index_nal_preview(index)))) return;
#ifdef WUFFS_VIEWER_AV1
  if (video_index_program(index)) return;
#endif
  uint64_t key;
  int64_t ignored;
  if (!video_index_adjacent_keyframe(index, job->frame, false, &key) ||
      job->frame - key < (source_pixels < 3840 * 2160 ? 24u : 4u) ||
      !video_index_frame_interval(index, key, &job->first, &ignored)) return;
  uint64_t next;
  if (video_index_adjacent_keyframe(index, key, true, &next)) {
    if (next <= job->frame || !video_index_frame_interval(index, next, &job->end, &ignored)) return;
  } else {
    struct vp9_video_timing timing;
    if (!video_index_timing(index, &timing)) return;
    job->end = timing.end_pts_ns;
  }
  if (job->key.pts < job->first || job->key.pts >= job->end) return;
#ifdef WUFFS_VIEWER_AV1
  uint64_t a, b;
  if (!video_index_restart_offset(index, job->first, &a) ||
      !video_index_restart_offset(index, job->key.pts, &b) || a != b) return;
#endif
  job->deadline = GetTickCount64() + THUMBNAIL_REFINE_MS;
  job->anchor = job->next = key;
  if (video_index_nal_preview(index)) {
    // On a sparse AVC rail, adjacent pictures usually occupy the same
    // cell. Keep the decoder's reference-only preroll through the exact
    // target. A long wait can still use the verified restart as a draft.
    if (!job->plan.points && video_index_fast_preview(index)) {
      job->guide = job->frame - key >= 64;
      return;
    }
    if (!job->plan.room) return;
    // On a long walk, asking for every output disables the decoder's fast
    // reference-only preroll. Give an immediate verified draft, then
    // collect just the nearest predecessors at the end of the walk.
    if (job->frame - key >= 64) {
      uint64_t from = job->frame - THUMBNAIL_BATCH;
      if (!video_index_frame_interval(index, from, &job->first, &ignored) ||
          job->first > job->key.pts) return;
#ifdef WUFFS_VIEWER_AV1
      if (!video_index_restart_offset(index, job->first, &b) || a != b) return;
#endif
      job->next = from;
      job->guide = true;
    }
  }
  job->progressive = true;
  job->single = false;
  struct thumbnail_worker* worker = job->worker;
  EnterCriticalSection(&worker->play->mutex);
  if (thumbnail_live(job)) {
    worker->from = job->first;
    worker->until = job->end;
  }
  LeaveCriticalSection(&worker->play->mutex);
}

static bool thumbnail_guide(void* opaque, const struct vp9_play_frame* f) {
  struct thumbnail_job* job = opaque;
  int64_t first, end;
  uint64_t frame;
  if (!thumbnail_live(job) || f->index != job->anchor || f->skipped || f->missing ||
      !f->i420 || !vp9_play_valid_dimensions(f->width, f->height) ||
      !video_index_frame_interval(job->index, f->index, &first, &end) ||
      first != f->timestamp_ns || end <= first ||
      !video_index_frame_at_time(job->index, first, &frame) || frame != f->index) return false;
  struct thumbnail_key key = job->key;
  key.frame = f->index;
  key.pts = first;
  job->image = thumbnail_render(job, f, key, first, job->end, true);
  if (job->image) thumbnail_publish(job);
  return false;
}

// A rail cell in a long movie can contain several whole GOPs. Prefer a
// restart inside that same cell to decoding towards its arbitrary center.
// Always use the actual display interval, including on variable-rate input.
static bool thumbnail_in_cell(struct thumbnail_job* job, uint64_t frame, unsigned slot) {
  int64_t first, end;
  if (!video_index_frame_interval(job->index, frame, &first, &end)) return false;
  struct thumbnail_range r = thumbnail_cells(&job->plan, first, end);
  return slot >= r.begin && slot < r.end;
}

static bool thumbnail_sparse_target(struct thumbnail_job* job, uint64_t* anchor) {
  const struct thumbnail_map* map = &job->plan;
  unsigned slot = thumbnail_slot(map, job->key.pts);
  if (slot >= map->count) return false;
  uint64_t next;
  if (thumbnail_in_cell(job, *anchor, slot)) {
    // When several independent pictures fit, use the one closer to
    // the requested time. Never spend an additional decode to do so.
    int64_t before, after, end;
    if (video_index_adjacent_keyframe(job->index, job->frame, true, &next) &&
        thumbnail_in_cell(job, next, slot) &&
        video_index_frame_interval(job->index, *anchor, &before, &end) &&
        video_index_frame_interval(job->index, next, &after, &end) &&
        before <= job->key.pts && job->key.pts < after &&
        (uint64_t)after - (uint64_t)job->key.pts < (uint64_t)job->key.pts - (uint64_t)before)
      *anchor = next;
    job->frame = *anchor;
  } else if (video_index_adjacent_keyframe(job->index, job->frame, true, &next) &&
             thumbnail_in_cell(job, next, slot)) {
    job->frame = *anchor = next;
  } else if (!map->final_pass) {
    job->skipped = true;
    return false;
  } else {
    // No suitable restart. Minimize preroll by trying the picture at
    // the left edge, or its successor if it belongs to the previous cell.
    uint64_t edge = map->span / map->count * slot +
        ((map->span % map->count) * slot + map->count - 1) / map->count;
    uint64_t frame;
    if (video_index_frame_at_time(job->index, map->start + (int64_t)edge, &frame) &&
        frame >= *anchor && frame < job->frame) {
      if (thumbnail_in_cell(job, frame, slot)) job->frame = frame;
      else if (frame + 1 < job->frame && thumbnail_in_cell(job, frame + 1, slot))
        job->frame = frame + 1;
    }
  }
  return true;
}

// Ordered edits may have a different decoder behind each span.
static bool thumbnail_vp9(const struct video_index* index) {
  if (!index) return false;
#ifdef WUFFS_VIEWER_AV1
  if (video_index_program(index)) return false;
#endif
  return video_index_fast_preview(index) && !video_index_nal_preview(index);
}

// Require the normal full lead to start. Do not repeatedly discard a
// long dependency walk for a transient two-picture dip. A user-specified
// priming depth remains a hard lower bound, even for an in-flight job.
// The queue lock must be held.
static bool thumbnail_keep_walk(const struct playback* play, const struct video_index* index) {
  return play->slots >= 6 && play->ready >= play->prime_count &&
         play->ready + 2 >= play->slots && thumbnail_hevc(index);
}

// A transient dip below the priming level can otherwise cause every
// attempt to decode the same GOP prefix. Hold only an existing walk,
// with three or more pictures still queued. Stop at the next output
// and release the lock while waiting. The UI also enforces this bound
// during preroll, when there might be no output for a long time.
static bool thumbnail_hold(struct thumbnail_worker* worker, const struct video_index* index,
                            ULONGLONG now) {
  const struct playback* play = worker->play;
  if (!worker->automatic || worker->source_pixels > 3840 * 2160 ||
      !(worker->plan.stream || (worker->plan.sparse && worker->plan.final_pass)) ||
      play->slots < 6 || play->ready < 3 || play->ready + 3 < play->slots ||
      play->ready + 1 < play->prime_count || !thumbnail_hevc(index)) return false;
  if (!worker->hold_until) worker->hold_until = now + THUMBNAIL_HOLD_MS;
  return now < worker->hold_until;
}

static void thumbnail_release_hold(struct thumbnail_worker* worker) {
  if (!worker->hold_until && !worker->park_until) return;
  worker->hold_until = worker->park_until = 0;
  WakeConditionVariable(&worker->lead);
}

// The indexed AVC, HEVC and AV1 packet loops poll their continuation even
// before the first output. Preserve those decoder references across a
// foreground seek. An unindexed probe, an idle pool, or a request for a
// particular hover must still be cancellable immediately. Lock held.
static bool thumbnail_parkable(const struct thumbnail_worker* worker) {
  const struct thumbnail_map* plan = &worker->plan;
  return !worker->idle && !plan->coarse && worker->source_pixels <= 3840 * 2160 &&
      (video_index_nal_preview(worker->play->index) ||
       (plan->av1_walk && plan->room > THUMBNAIL_BATCH &&
        (plan->stream || (plan->sparse && plan->final_pass))));
}

static bool thumbnail_park_locked(struct thumbnail_worker* worker, ULONGLONG now) {
  if (!worker->automatic || worker->idle || !worker->reading || worker->completed ||
      !worker->plan.count || !thumbnail_parkable(worker) || now >= worker->expires) return false;
  if (!worker->park_until) worker->park_until = now + THUMBNAIL_BUDGET_MS;
  return now < worker->park_until;
}

// Only called on the speculative decoder thread outside the queue lock.
// Charge a walk for its work, not for time actually spent suspended. Bound
// each wait and the total lifetime, even across a stream of repeated seeks.
static bool thumbnail_continue(void* opaque) {
  struct thumbnail_job* job = opaque;
  if (!job->park_limit) return thumbnail_live(job);
  struct thumbnail_worker* worker = job->worker;
  struct playback* play = worker->play;
#ifdef WUFFS_VIEWER_AVC
  // The foreground may need this same marking scan. Never sleep or
  // block acquiring the queue while holding its exclusive index lock.
  if (avc_play_marking_locked()) {
    if (!TryEnterCriticalSection(&play->mutex)) return thumbnail_live(job);
    bool cancel = worker->serial == job->serial && worker->park_until;
    if (cancel) worker->plan.count = 0;
    LeaveCriticalSection(&play->mutex);
    return !cancel && thumbnail_live(job);
  }
#endif
  EnterCriticalSection(&play->mutex);
  if (worker->park_until && thumbnail_live(job)) {
    ULONGLONG start = GetTickCount64(), now = start;
    ULONGLONG until = min(worker->park_until, job->park_limit);
    worker->expires = max(worker->expires, until);
    MS_TRACE(THUMB_PARK, job->serial, play->ready, play->slots, until > now ? until - now : 0);
    while (now < until && worker->park_until && worker->serial == job->serial &&
           running(play) && worker->key.media == play->media_generation) {
      BOOL woke = SleepConditionVariableCS(&worker->lead, &play->mutex, (DWORD)(until - now));
      now = GetTickCount64();
      if (!woke) break;
    }
    if (worker->serial == job->serial) {
      if (worker->park_until || now >= until) {
        // A bounded wait expired. Do not spend the cursor on this cell.
        worker->plan.count = 0;
        worker->expires = job->deadline = 0;
      } else {
        job->finish_by = min(job->finish_by + (now - start), job->park_limit);
        worker->expires = job->deadline = min(job->deadline + (now - start), job->park_limit);
      }
    }
    MS_TRACE(THUMB_RESUME, job->serial, play->ready, play->slots, now - start);
  }
  LeaveCriticalSection(&play->mutex);
  return thumbnail_live(job);
}

// Adjacent-key queries exclude their starting frame. For the last
// presentation there is no valid successor from which to look back.
static bool thumbnail_restart(const struct video_index* index, uint64_t frame, uint64_t* anchor) {
  if (!frame) return false;
  if (video_index_adjacent_keyframe(index, frame + 1, false, anchor)) return true;
  if (video_index_adjacent_keyframe(index, frame - 1, true, anchor) && *anchor == frame) return true;
  return video_index_adjacent_keyframe(index, frame, false, anchor);
}

static unsigned thumbnail_density(const struct thumbnail_map* map) {
  return map->av1_walk ? THUMBNAIL_AV1_DENSITY : THUMBNAIL_DENSITY;
}

// Fill cheap, widely spaced cells first. A final sweep can spend the
// remaining per-read budget on longer dependencies if playback permits.
static bool thumbnail_plan_sample(struct thumbnail_job* job, uint64_t pixels) {
  uint64_t anchor;
  if (!thumbnail_restart(job->index, job->frame, &anchor)) anchor = 0;
  if (anchor > job->frame) return false;
  // Cover widely separated restart points first. Keep the chain limits
  // for both dependency harvesting and any optional forward pictures.
  uint64_t allowance = pixels > 3840 * 2160 ? (job->idle ? 3 : 0) :
                       pixels > 1920 * 1080 ? (job->idle ? 8 : 0) :
                       pixels > 1280 * 720 ? (job->idle ? 80 : 24) : (job->idle ? 192 : 64);
  if (job->plan.stream || job->plan.final_pass) allowance = UINT64_MAX;
  if (job->plan.coarse && job->plan.points && job->plan.av1_walk)
    allowance = max(allowance, THUMBNAIL_AV1_DENSITY);
  if (job->plan.sparse) {
    if (!thumbnail_sparse_target(job, &anchor)) return false;
  } else if (job->plan.coarse || job->frame - anchor > allowance) {
    job->frame = anchor;
    // On a dense rail a restart may fall between two targets. Walk only
    // a few pictures forward to the first selectable time in this group.
    if (job->plan.points) {
      int64_t first, end;
      if (!video_index_frame_interval(job->index, anchor, &first, &end)) return false;
      unsigned col = thumbnail_column(&job->plan, first);
      if (col < job->plan.count) {
        int64_t point = thumbnail_center(&job->plan, col);
        uint64_t frame;
        if (point >= end && video_index_frame_at_time(job->index, point, &frame) &&
            frame > anchor && frame - anchor <= min(allowance, thumbnail_density(&job->plan)))
          job->frame = frame;
      }
    }
  }
  job->anchor = anchor;
  if (!video_index_frame_interval(job->index, job->frame, &job->timestamp, &job->end)) return false;
  unsigned target = thumbnail_hole(&job->plan,
      thumbnail_cells(&job->plan, job->timestamp, job->end));
  if (target == THUMBNAIL_GRID || thumbnail_likely(&job->plan, target)) {
    job->skipped = true;
    return false;
  }
  job->key.pts = job->timestamp;
  job->next = job->last = job->frame;
  if (job->plan.coarse || job->plan.room <= 1 || !allowance ||
      (job->plan.sparse && job->frame == anchor)) return true;
#ifdef WUFFS_VIEWER_AV1
  if (video_index_program(job->index)) return true;
#endif
  // An indexed seek already decodes from a restart. Expose useful
  // dependencies, even inside the projected playback range. On the far
  // side, stop before entering that range just to fill more holes.
  unsigned room = job->plan.room - 1, previous = target;
  unsigned back = job->plan.stream ? THUMBNAIL_RUN - 1 : 128;
  // VP9, AV1 and HEVC restarts may already require hundreds of pictures
  // of preroll. Look back far enough for a full run of cells at the
  // densest admitted mean spacing. Retain at most the same number
  // of images and never extend a long dependency walk past target.
  if ((job->plan.stream && thumbnail_vp9(job->index)) ||
      ((job->plan.stream || job->plan.sparse) && job->plan.av1_walk) ||
      ((job->plan.stream || job->plan.sparse) && thumbnail_hevc(job->index)))
    back = thumbnail_density(&job->plan) * THUMBNAIL_RUN - 1;
  for (uint64_t i = job->frame; i > anchor && job->frame - i < back && room; ) {
    int64_t first, end;
    if (!video_index_frame_interval(job->index, --i, &first, &end)) break;
    unsigned slot = job->plan.points ?
        thumbnail_hole(&job->plan, thumbnail_cells(&job->plan, first, end)) :
        thumbnail_frame_slot(&job->plan, first, end);
    if (slot != previous && slot != target && !thumbnail_occupied(&job->plan, slot)) {
      previous = slot;
      job->next = i;
      --room;
    }
  }
  // Sparse final passes run backwards. Never cross into a later group
  // to look for more work. It has already had its turn.
  if (job->plan.sparse) return true;
  previous = target;
  unsigned walked = (unsigned)(job->frame - job->next);
  unsigned ahead = job->plan.stream ? THUMBNAIL_RUN - 1 - min(walked, THUMBNAIL_RUN - 1u) : 32;
  for (uint64_t i = job->frame + 1; i > job->frame && i - job->frame <= ahead &&
       i - anchor <= allowance && room; ++i) {
    int64_t first, end;
    if (!video_index_frame_interval(job->index, i, &first, &end)) break;
    unsigned slot = job->plan.points ?
        thumbnail_hole(&job->plan, thumbnail_cells(&job->plan, first, end)) :
        thumbnail_frame_slot(&job->plan, first, end);
    if (thumbnail_likely(&job->plan, slot)) break;
    if (slot != previous && slot != target && !thumbnail_occupied(&job->plan, slot)) {
      previous = slot;
      job->last = i;
      --room;
    }
  }
  return true;
}

// The final pass walks backwards by cell. Reaching a dependency does
// not retire the selected target. A full mailbox or a drained playback
// ring can stop the decoder before the UI withdraws this job.
static bool thumbnail_yield(struct thumbnail_job* job, uint64_t frame) {
  if (job->plan.final_pass && frame < job->frame && job->plan.cursor)
    --job->plan.cursor;
  MS_TRACE(THUMB_YIELD, job->serial, frame, job->frame, job->plan.cursor);
  return false;
}

// On a slow CPU, a valid dependency walk may outlast the normal job
// budget. Renew the watchdog only on verified output and at most up to
// the normal refinement cap. Cancellation always wins over a renewal.
static void thumbnail_progress(struct thumbnail_job* job) {
  if (!job->hard_stop || job->deadline >= job->hard_stop) return;
  ULONGLONG now = GetTickCount64();
  if (now + THUMBNAIL_BUDGET_MS / 2 < job->deadline) return;
  struct thumbnail_worker* worker = job->worker;
  EnterCriticalSection(&worker->play->mutex);
  if (thumbnail_live(job)) {
    job->deadline = worker->expires = min(now + THUMBNAIL_BUDGET_MS, job->hard_stop);
    MS_TRACE(THUMB_PROGRESS, job->serial, job->next, job->frame, job->deadline - now);
  }
  LeaveCriticalSection(&worker->play->mutex);
}

// A fast drag can cross several restart groups during one forward walk.
// Only redirect a borrowed walk, after making real progress. The ordinary
// sweep never changes direction, and a stationary pointer cannot churn.
static bool thumbnail_passed(struct thumbnail_job* job, unsigned slot) {
  if (!job->plan.guided || job->turns >= 2 || ++job->captured % 8) return false;
  struct thumbnail_worker* worker = job->worker;
  EnterCriticalSection(&worker->play->mutex);
  if (worker->focused && worker->direction && thumbnail_live(job) &&
      GetTickCount64() - worker->last_move < THUMBNAIL_SETTLE_MS) {
    unsigned at = thumbnail_column(&job->plan, worker->focus);
    if (at < job->plan.count && (worker->direction > 0 ? at >= slot + 8 : at < slot)) {
      job->focus = worker->focus;
      job->turn = worker->direction;
    }
  }
  LeaveCriticalSection(&worker->play->mutex);
  return job->turn != 0;
}

// One decoder, consecutive display ordinals. Check each picture against
// the immutable index even when its cell is occupied. No plane escapes
// this call. Pack the tiny images here, off the window thread.
static bool thumbnail_sample(void* opaque, const struct vp9_play_frame* f) {
  struct thumbnail_job* job = opaque;
  int64_t first, end;
  if (!thumbnail_continue(job) || !job->plan.room ||
      f->index != job->next++ || f->index > job->last ||
      !video_index_frame_interval(job->index, f->index, &first, &end) ||
      first != f->timestamp_ns || end < first) return false;
  if (!f->skipped && !f->missing && f->i420) thumbnail_progress(job);
  struct thumbnail_range cells = thumbnail_cells(&job->plan, first, end);
  unsigned slot = thumbnail_hole(&job->plan, cells);
  struct thumbnail_range target = thumbnail_cells(&job->plan, job->timestamp, job->end);
  if (slot < THUMBNAIL_GRID &&
      (f->index >= job->frame || slot < target.begin || slot >= target.end)) {
    if (f->skipped || f->missing || !f->i420 || !vp9_play_valid_dimensions(f->width, f->height))
      return false;
    struct thumbnail_key key = job->key;
    key.frame = f->index;
    key.pts = first;
    struct thumbnail_image* image = thumbnail_render(job, f, key, first, end, false);
    if (!image) return false;
    struct thumbnail_cell* cell = thumbnail_pack(image);
    free(image);
    if (!cell) return false;
    unsigned used = thumbnail_commit_cell(job, cell);
    if (!used) return thumbnail_yield(job, f->index);
    MS_TRACE(THUMB_CAPTURE, job->serial, f->index, slot, job->plan.room);
    thumbnail_cover(&job->plan, cells);
    if (!--job->plan.room || used == THUMBNAIL_BATCH) return thumbnail_yield(job, f->index);
    if (thumbnail_passed(job, slot)) return false;
  }
  if (f->index >= job->last || !thumbnail_live(job) ||
      (job->published && !job->plan.stream && !job->plan.sparse &&
       GetTickCount64() >= job->finish_by)) return false;
  if (job->idle) return true;
  struct playback* play = job->worker->play;
  EnterCriticalSection(&play->mutex);
  // A seek that raced this output parks at the next packet boundary.
  bool full = job->worker->park_until || thumbnail_headroom(play) ||
              thumbnail_keep_walk(play, job->index);
  if (!full && thumbnail_live(job)) {
    struct thumbnail_worker* worker = job->worker;
    ULONGLONG now = GetTickCount64();
    if (thumbnail_hold(worker, job->index, now)) {
      DWORD ms = (DWORD)(worker->hold_until - now);
      MS_TRACE(THUMB_HOLD, job->serial, play->ready, play->slots, ms);
      SleepConditionVariableCS(&worker->lead, &play->mutex, ms);
      full = thumbnail_live(job) && (worker->park_until || thumbnail_headroom(play) ||
                                     thumbnail_keep_walk(play, job->index));
      MS_TRACE(THUMB_WAKE, job->serial, play->ready, play->slots, full);
    }
  }
  LeaveCriticalSection(&play->mutex);
  if (!full) return thumbnail_yield(job, f->index);
  return true;
}

// Check the FIFO again after the index walk. The 1080p AVC/HEVC
// decoders benefit even with shorter prerolls. A succession of rapid
// pointer movements should never create a pool.
static unsigned thumbnail_hover_threads(struct thumbnail_job* job) {
  if (job->automatic || job->hover_threads <= 1) return 1;
  bool nal = video_index_nal_preview(job->index);
  unsigned minimum = nal ? 8 : job->hover_threads == THUMBNAIL_IDLE_THREADS ? 24 : 64;
  if (job->frame < minimum || (!nal && !video_index_fast_preview(job->index))) return 1;
  uint64_t anchor;
  if (!thumbnail_restart(job->index, job->frame, &anchor) ||
      anchor > job->frame - minimum) return 1;
  struct thumbnail_worker* worker = job->worker;
  struct playback* play = worker->play;
  EnterCriticalSection(&play->mutex);
  bool allow = thumbnail_live(job) && worker->active &&
               (!worker->playing || thumbnail_headroom(play));
  if (allow) worker->parallel = true;
  LeaveCriticalSection(&play->mutex);
  if (!allow) return 1;
  return nal && job->frame - anchor < 64 ? min(4u, job->hover_threads) : job->hover_threads;
}

static bool thumbnail_target(struct thumbnail_job* job, uint64_t source_pixels) {
  struct video_index* index = job->index;
  if (index) {
    // A long GOP can map dozens of candidates to the same covered
    // restart. Skip them on this worker without a UI round trip each.
    for (unsigned tries = 1; ; ++tries) {
      job->skipped = false;
      if (!thumbnail_live(job) ||
          !video_index_frame_at_time(index, job->key.pts, &job->frame)) return false;
      if (!job->automatic) {
        int64_t end;
        if (!video_index_frame_interval(index, job->frame, &job->timestamp, &end)) return false;
        break;
      }
      if (thumbnail_plan_sample(job, source_pixels)) break;
      if (!job->skipped || job->plan.survey || tries >= 64 ||
          !thumbnail_next(&job->plan, &job->key.pts)) return false;
    }
    job->key.indexed = true;
    job->key.frame = job->frame;
    if (!job->automatic) thumbnail_plan(job, source_pixels);
  }
  return thumbnail_live(job);
}

// Use the larger idle allocation only for VP9 group walks.
static bool thumbnail_idle_vp9(const struct video_index* index, uint64_t pixels) {
  return pixels > 1280 * 720 && pixels <= 3840 * 2160 && thumbnail_vp9(index);
}

// Decoder helpers inherit the background worker's low priority. A
// paused run can borrow more, but resume withdraws that run. HEVC can
// parallelize even a single WPP picture. Other formats get extra
// helpers only for dependency walks. Recheck the ring for each read.
static unsigned thumbnail_automatic_threads(const struct thumbnail_job* job, uint64_t pixels) {
  struct playback* play = job->worker->play;
  if (play->threads >= 12 && pixels > 1280 * 720 && pixels <= 3840 * 2160 &&
      thumbnail_hevc(job->index)) {
    bool walk = job->last > job->anchor;
    if (job->idle) return walk ? THUMBNAIL_IDLE_THREADS : 4;
    if (play->threads < 16) return 2;
    EnterCriticalSection(&play->mutex);
    bool full = play->slots && play->ready == play->slots;
    LeaveCriticalSection(&play->mutex);
    return full ? 4 : 2;
  }
  if (job->idle && play->threads >= 12 && job->last >= job->anchor &&
      job->last - job->anchor >= 24 && thumbnail_idle_vp9(job->index, pixels))
    return THUMBNAIL_IDLE_THREADS;
  // Dense AVC walks can traverse the entire restart interval. Use the
  // same bounded helper budget as sparse seeks once it can be amortized.
  bool walk = job->plan.points && job->last >= job->anchor &&
              job->last - job->anchor >= 24 && video_index_nal_preview(job->index);
  if ((!job->plan.sparse && !walk) || pixels <= 1280 * 720 || pixels > 1920 * 1080 ||
      play->threads < 12) return 1;
  if (job->idle) return 4;
  if (play->threads < 16 || (!walk && (!job->plan.final_pass || job->frame < job->anchor + 4))) return 2;
  EnterCriticalSection(&play->mutex);
  bool full = play->slots && play->ready == play->slots;
  // A single dequeue immediately before a long AVC walk used to lock
  // the decoder to two workers for the whole group, even after refill.
  // Use the hover budget with a full six-picture lead. Keep one tier in
  // reserve with one slot open. Normal per-picture withdrawal still
  // applies, and the worker still parks on the next foreground seek.
  bool lead = walk && job->last - job->anchor >= 64 && play->slots >= 6 &&
              play->ready >= play->prime_count && play->ready + 1 >= play->slots;
  LeaveCriticalSection(&play->mutex);
  if (lead) return full ? 6 : 4;
  return full ? 4 : 2;
}

// Pick the first empty pointer column in the group that the drag is
// entering. Do this after closing the old decoder, outside the queue lock.
static bool thumbnail_redirect(struct thumbnail_job* job) {
  uint64_t frame, anchor;
  if (!video_index_frame_at_time(job->index, job->focus, &frame)) return false;
  if (!thumbnail_restart(job->index, frame, &anchor)) anchor = 0;
  if (job->turn > 0) {
    if (anchor <= job->anchor &&
        !video_index_adjacent_keyframe(job->index, job->anchor, true, &anchor)) return false;
    if (anchor < job->next) return false;
  } else if (anchor >= job->anchor &&
             !video_index_adjacent_keyframe(job->index, job->anchor, false, &anchor)) return false;
  int64_t first, end;
  if (!video_index_frame_interval(job->index, anchor, &first, &end)) return false;
  unsigned slot = thumbnail_column(&job->plan, first);
  while (slot < job->plan.count && thumbnail_occupied(&job->plan, slot)) ++slot;
  if (slot >= job->plan.count || thumbnail_likely(&job->plan, slot)) return false;
  job->key.pts = thumbnail_center(&job->plan, slot);
  if (!video_index_frame_at_time(job->index, job->key.pts, &frame) ||
      frame < anchor || frame - anchor > THUMBNAIL_RUN) return false;
  uint64_t found;
  if ((!thumbnail_restart(job->index, frame, &found) ? 0 : found) != anchor) return false;
  job->turn = 0;
  ++job->turns;
  return true;
}

// Keep the source open across a bounded run of sparse samples. Each
// indexed call seeks to its own restart. Publish each picture immediately
// and yield to playback before doing any more work on this handle.
static void thumbnail_automatic(struct thumbnail_job* job, FILE* file, uint64_t source_pixels) {
  struct thumbnail_worker* worker = job->worker;
  struct playback* play = worker->play;
  bool borrowed = false;
  for (;;) {
    const char* detail = NULL;
    unsigned room = job->plan.room;
    unsigned threads = thumbnail_automatic_threads(job, source_pixels);
    if (!thumbnail_live(job)) return;
    MS_TRACE(THUMB_WALK, job->serial, job->anchor, job->next, job->last);
    MS_TRACE(THUMB_DECODE, job->serial, job->frame, threads, job->plan.room);
    if (job->next == job->last)
      video_webm_sample(file, threads, job->index, job->next, thumbnail_sample, thumbnail_continue, job, &detail);
    else
      video_webm_preview(file, threads, job->index, job->next, thumbnail_sample, thumbnail_continue, job, &detail);
    MS_TRACE(THUMB_DECODE_END, job->serial, job->next, room - job->plan.room, detail != NULL);
    if ((!job->plan.sparse && !job->turn) || !job->plan.room || job->plan.room == room ||
        !thumbnail_live(job) || GetTickCount64() >= job->finish_by || ferror(file)) return;
    // At least every other successful read serves the regular sweep.
    // A hint cannot advance its cursor, borrow a second consecutive
    // read, or request long preroll from the final pass.
    EnterCriticalSection(&play->mutex);
    bool full = (job->idle || thumbnail_headroom(play)) && worker->generated.count < THUMBNAIL_BATCH;
    int64_t focus = worker->focus;
    bool want = worker->focused && !borrowed && !job->plan.final_pass;
    LeaveCriticalSection(&play->mutex);
    if (!full) return;
    if (job->turn) {
      if (!want || !thumbnail_redirect(job) || !thumbnail_target(job, source_pixels)) return;
      continue;
    }
    borrowed = want && !thumbnail_occupied(&job->plan, thumbnail_slot(&job->plan, focus));
    if (borrowed) job->key.pts = focus;
    else if (!thumbnail_next(&job->plan, &job->key.pts)) return;
    if (!thumbnail_target(job, source_pixels)) return;
  }
}

static void thumbnail_decode(struct thumbnail_job* job, struct video_seek_table* table,
                             const wchar_t* path, uint64_t source_pixels) {
  // Leave headroom for the main decoder. A second 8K decoder can have a
  // substantial reference set even though the retained image is tiny.
  if (thumbnail_free_bytes() < thumbnail_reserve(source_pixels)) {
    MS_TRACE(THUMB_MEMORY, job->serial, source_pixels, thumbnail_reserve(source_pixels), 0);
    job->starved = true;
    return;
  }
  if (!thumbnail_target(job, source_pixels)) {
    MS_TRACE(THUMB_NO_TARGET, job->serial, job->frame, job->skipped, job->plan.cursor);
    return;
  }
  struct video_index* index = job->index;
  FILE* file;
#ifdef WUFFS_VIEWER_AV1
  struct matroska_roster* roster = video_index_roster(index);
  if (roster) file = matroska_roster_open(roster, 0);
  else
#endif
    file = vp9_open_source(path);
  MS_TRACE(THUMB_OPEN, job->serial, job->frame, index != NULL, file != NULL);
  if (file) {
    const char* detail = NULL;
    if (thumbnail_live(job)) {
      if (job->automatic && index)
        thumbnail_automatic(job, file, source_pixels);
      else if (index) {
        unsigned threads = thumbnail_hover_threads(job);
        MS_TRACE(THUMB_REFINE, job->serial, job->frame, threads, job->single);
        if (job->guide && !job->have_draft && (job->progressive || threads > 1)) {
          MS_TRACE(THUMB_GUIDE, job->serial, job->anchor, job->next, job->frame);
          video_webm_sample(file, min(threads, 4u), index, job->anchor,
                            thumbnail_guide, thumbnail_live, job, &detail);
          if (!thumbnail_live(job)) {
            fclose(file);
            return;
          }
          detail = NULL;
        }
        if (job->single)
          video_webm_sample(file, threads, index, job->frame,
                            thumbnail_capture, thumbnail_live, job, &detail);
        else
          video_webm_preview(file, threads, index,
                             job->progressive ? job->next : job->frame,
                             thumbnail_capture, thumbnail_live, job, &detail);
      } else {
        job->probe = file;
        job->position = -1;
        job->table = table;
        // A fast seek does not need a single position probe.
        job->poll = GetTickCount64() + THUMBNAIL_PROBE_MS;
#ifdef WUFFS_VIEWER_AV1
        video_seek_preview_time(file, table, job->key.pts, job->automatic, &job->info,
                                thumbnail_capture, job->automatic ? thumbnail_live : thumbnail_time_live,
                                job, &detail);
#else
        video_seek_time(file, 1, table, job->key.pts, 0, &job->info,
                        thumbnail_capture, thumbnail_time_live, job, &detail);
#endif
      }
      MS_TRACE(THUMB_READ_END, job->serial, detail != NULL, job->published, job->sent_exact);
    }
    fclose(file);
  }
}

static unsigned __stdcall thumbnail_thread(void* opaque) {
  struct thumbnail_worker* worker = opaque;
  struct playback* play = worker->play;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
  wchar_t path[MAX_MEDIA_PATH];
  for (;;) {
    DWORD status = WaitForSingleObject(worker->changed, INFINITE);
    EnterCriticalSection(&play->mutex);
    if (status == WAIT_FAILED || worker->closing || !running(play)) {
      LeaveCriticalSection(&play->mutex);
      return 0;
    }
    // A previous read may finish before Windows accepts cancellation.
    // The last canceller re-arms this single mailbox. Never expose the
    // successor's file operations to a late cancellation.
    if (worker->cancelling) {
      LeaveCriticalSection(&play->mutex);
      continue;
    }
    // Sample the latest request on wake. The single mailbox coalesces
    // changes during decode without imposing a delay on a fresh hover.
    ULONGLONG now = GetTickCount64();
    ResetEvent(worker->changed);  // Consume any changes already in the mailbox.
    // The survey can become obsolete before the worker gets a turn.
    if (worker->automatic && worker->key.provisional && play->index)
      worker->completed = true;
    if ((!worker->active && !worker->automatic) || (!play->index && !play->seek_table) ||
        (worker->automatic && (worker->completed || (!play->index && !worker->key.provisional))) ||
        worker->key.media != play->media_generation) {
      LeaveCriticalSection(&play->mutex);
      continue;
    }
    worker->reading = true;
    worker->key.provisional = !play->index;
    struct thumbnail_job job = {.worker = worker, .serial = worker->serial, .key = worker->key,
                                .deadline = now + THUMBNAIL_BUDGET_MS, .index = play->index,
                                .hover_threads = worker->hover_threads,
                                .have_draft = worker->have_draft, .automatic = worker->automatic};
    worker->hover_threads = 1;
    worker->started = job.serial;
    if (!job.index) InterlockedExchange64(&worker->progress, (LONG64)now);
    bool background = job.automatic || worker->background;
    job.single = !job.automatic && worker->playing && video_index_nal_preview(job.index);
    if (job.automatic) {
      job.plan = worker->plan;
      job.deadline = worker->expires;
      if (thumbnail_parkable(worker))
        job.park_limit = now + THUMBNAIL_REFINE_MS;
      if ((job.plan.stream || (job.plan.sparse && job.plan.final_pass)) &&
          worker->source_pixels <= 3840 * 2160 && (job.plan.av1_walk || thumbnail_hevc(job.index)))
        job.hard_stop = job.deadline + (THUMBNAIL_REFINE_MS - THUMBNAIL_BUDGET_MS);
      // Stop extending short runs early enough to close the decoder.
      job.finish_by = now < job.deadline ? job.deadline - (job.deadline - now) / 4 : now;
      job.idle = worker->idle;
    } else if (job.key.indexed && (video_index_nal_preview(job.index) || thumbnail_obu(job.index))) {
      job.plan = worker->plan;
    }
    uint64_t source_pixels = worker->source_pixels;
    struct video_seek_table* table = job.index ? NULL : play->seek_table;
#ifdef VIEWER_SWITCH_VIDEO
    viewer_video_bind(play->video_request);
#endif
    video_index_retain(job.index);
    video_seek_retain(table);
    wmemcpy(path, play->path, wcslen(play->path) + 1);
    LeaveCriticalSection(&play->mutex);

    // Windows background mode lowers I/O priority as well as CPU priority.
    // Foreground hover requests keep the normal preview priority.
    int64_t initial = job.key.pts;
    MS_TRACE(THUMB_BEGIN, job.serial, initial, job.automatic, job.key.media);
    present_note('t', job.key.media, job.serial, initial, job.automatic, source_pixels, 0);
    bool lowered = background && SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    thumbnail_decode(&job, table, path, source_pixels);
    video_index_release(job.index);
    video_seek_release(table);
    free(job.scratch.pixels);
    if (lowered) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    present_note('x', job.key.media, job.serial, initial, job.automatic, source_pixels,
                 job.image != NULL || job.published);
    EnterCriticalSection(&play->mutex);
    worker->reading = false;
    MS_TRACE(THUMB_END, job.serial, job.plan.cursor, job.starved, worker->serial);
    if (job.starved) {
      if (worker->serial == job.serial) worker->starved_serial = job.serial;
      LeaveCriticalSection(&play->mutex);
      continue;
    }
    if (job.automatic) {
      if (worker->serial == job.serial) {
        worker->completed = true;
        worker->plan.cursor = job.plan.cursor;
        if (!job.index) {
          if (job.image && !worker->scouted && thumbnail_live(&job)) {
            worker->scouted = job.image;
            job.image = NULL;
          }
        }
      }
      LeaveCriticalSection(&play->mutex);
      free(job.image);
      continue;
    }
    if (worker->serial == job.serial) {
      worker->parallel = false;
      if (job.following && job.sent_exact) worker->warmed_serial = job.serial;
      worker->warming = false;
      worker->from = worker->until = 0;
      // A time change accepted just before a failed read or timeout must
      // get a new attempt if its callback never ran.
      if (!thumbnail_same_frame(worker->key, job.key)) SetEvent(worker->changed);
    }
    LeaveCriticalSection(&play->mutex);
    if (job.image) thumbnail_publish(&job);
    if (!job.sent_exact) {
      EnterCriticalSection(&play->mutex);
      if (worker->serial == job.serial && thumbnail_same_frame(worker->key, job.key)) {
        worker->failed_serial = job.serial;
        worker->expired = GetTickCount64() >= job.deadline;
      }
      LeaveCriticalSection(&play->mutex);
    }
  }
}

// CancelSynchronousIo can itself wait on a busy device. Never call it
// from the window thread or while holding the playback lock. A single
// work item covers any number of retargets until this read is retired.
static VOID CALLBACK thumbnail_abort_io(PTP_CALLBACK_INSTANCE instance, void* context,
                                         PTP_WORK work) {
  (void)instance;
  (void)work;
  struct thumbnail_worker* worker = context;
  MS_TRACE(THUMB_CANCEL_IO, 0, 0, 0, 0);
  CancelSynchronousIo(worker->thread);
  MS_TRACE(THUMB_CANCEL_IO_DONE, 0, 0, 0, 0);
  EnterCriticalSection(&worker->play->mutex);
  worker->cancelling = false;
  SetEvent(worker->changed);
  LeaveCriticalSection(&worker->play->mutex);
}

// Serial withdrawal always works. If no helper could be allocated,
// wait for cooperative cancellation only on the preview worker.
static void thumbnail_abort_locked(struct thumbnail_worker* worker) {
  thumbnail_release_hold(worker);
  if (worker->reading && !worker->cancelling && worker->cancel_read) {
    worker->cancelling = true;
    SubmitThreadpoolWork(worker->cancel_read);
  }
}

static struct thumbnail_worker* thumbnail_create(struct playback* play) {
  struct thumbnail_worker* worker = calloc(1, sizeof(*worker));
  if (!worker) return NULL;
  worker->play = play;
  InitializeConditionVariable(&worker->lead);
  worker->changed = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (worker->changed) {
    worker->thread = (HANDLE)_beginthreadex(NULL, 0, thumbnail_thread, worker, 0, NULL);
    if (worker->thread) {
      worker->cancel_read = CreateThreadpoolWork(thumbnail_abort_io, worker, NULL);
      return worker;
    }
    CloseHandle(worker->changed);
  }
  free(worker);
  return NULL;
}

// Window thread, with the queue lock held throughout withdrawal.
static void thumbnail_withdraw_locked(struct thumbnail_worker* worker) {
  bool active = worker->active;
  MS_TRACE(THUMB_WITHDRAW, worker->serial, active, worker->reading, worker->parallel);
  worker->active = worker->parallel = worker->paused_helpers = false;
  InterlockedIncrement64(&worker->serial);
  if (active) thumbnail_abort_locked(worker);
}

static void thumbnail_cancel(struct playback* play) {
  struct thumbnail_worker* worker = play->thumbnail;
  if (worker && worker->grid.hover) {
    present_note('C', play->media_generation, 0, 0, 0, 0, 0);
    worker->grid.hover = false;
    worker->grid.hinted = false;
    worker->grid.posted = false;
    worker->grid.watch_queue = false;
    worker->pressure = false;
    worker->failures = 0;
    worker->retry = worker->readmit = false;
    worker->settle = 0;
    if (worker->focused) {
      EnterCriticalSection(&play->mutex);
      worker->focused = false;
      LeaveCriticalSection(&play->mutex);
    }
  }
  // Only the window thread writes active. Avoid the lock on normal paints.
  if (!worker || !worker->active) return;
  EnterCriticalSection(&play->mutex);
  thumbnail_withdraw_locked(worker);
  LeaveCriticalSection(&play->mutex);
}

// A seek or real request has precedence over background I/O. Ordinary
// paints which merely lack a hovered control must leave generation alone.
static void thumbnail_stop_sample(struct thumbnail_worker* worker) {
  if (!worker->automatic) return;
  EnterCriticalSection(&worker->play->mutex);
  worker->automatic = false;
  // A timed-out candidate must not pin the pass forever. An interrupted
  // candidate, in contrast, stays at the head of the queue.
  bool expired = GetTickCount64() >= worker->expires;
  MS_TRACE(THUMB_STOP, worker->serial, worker->plan.cursor, worker->generated.count, expired);
  if (expired && !worker->park_until && worker->grid.map.count == worker->plan.count &&
      worker->grid.map.points == worker->plan.points)
    worker->grid.map.cursor = worker->plan.cursor;
  InterlockedIncrement64(&worker->serial);
  // Keep the bounded mailbox through cancellation. Collection checks
  // the intervals again. A media reset explicitly discards them.
  thumbnail_abort_locked(worker);
  LeaveCriticalSection(&worker->play->mutex);
}

static void thumbnail_interrupt(struct playback* play) {
  thumbnail_cancel(play);
  if (!play->thumbnail) return;
  struct thumbnail_worker* worker = play->thumbnail;
  if (worker->automatic) {
    EnterCriticalSection(&play->mutex);
    bool parked = thumbnail_park_locked(worker, GetTickCount64());
    LeaveCriticalSection(&play->mutex);
    if (!parked) thumbnail_stop_sample(worker);
  }
  worker->grid.measure = 0;
}

static void thumbnail_reset(struct playback* play) {
  thumbnail_end(play);
  struct thumbnail_worker* worker = play->thumbnail;
  if (!worker) return;
  thumbnail_cancel(play);
  thumbnail_stop_sample(worker);
  thumbnail_discard(&worker->generated);
  // An obsolete job cannot publish after cancellation. Clear images even
  // when the next file is audio-only and never requests another preview.
  free(worker->scouted);
  worker->scouted = NULL;
  free(worker->ready);
  worker->ready = NULL;
  for (int i = 0; i < THUMBNAIL_NEIGHBORS; ++i) {
    free(worker->nearby[i]);
    worker->nearby[i] = NULL;
  }
  for (int i = 0; i < THUMBNAIL_CACHE; ++i) {
    free(worker->cache[i]);
    worker->cache[i] = NULL;
  }
  for (unsigned i = 0; i < worker->grid.filled; ++i) free(worker->grid.entries[i].cell);
  free(worker->grid.entries);
  free(worker->grid.first);
  free(worker->grid.displayed);
  for (int i = 0; i < THUMBNAIL_EARLY; ++i) free(worker->grid.early[i]);
  free(worker->grid.expanded);
  free(worker->grid.resized);
  worker->grid = (struct thumbnail_grid){0};
}

static bool thumbnail_compatible(struct thumbnail_key a, struct thumbnail_key b) {
  return a.media == b.media && a.provisional == b.provisional &&
         a.max_width == b.max_width && a.max_height == b.max_height;
}

// Window thread, under play->mutex. Unsuccessful completion must release
// the worker even if the pointer never moves. Never retire a newer job.
static void thumbnail_retire_failure(struct thumbnail_worker* worker) {
  // A refused allocation budget is neither a failed hover nor a
  // completed rail candidate. Resume only on a later memory poll.
  if (worker && worker->starved_serial && worker->starved_serial == worker->serial) {
    worker->starved_serial = 0;
    worker->grid.starved = true;
    if (worker->active) worker->pressure = worker->grid.hover;
    worker->active = worker->automatic = false;
  }
  if (!worker || !worker->failed_serial) return;
  if (worker->active && worker->serial == worker->failed_serial) {
    worker->active = false;
    worker->failed_key = worker->key;
    worker->failed_at = GetTickCount64();
    worker->timeout = worker->expired;
    worker->readmit = false;
    if (worker->failures < 6) ++worker->failures;
    worker->retry = worker->failures < 3;
    MS_TRACE(THUMB_RETRY, worker->serial, worker->key.pts, worker->failures, worker->retry);
  }
  worker->failed_serial = 0;
}

// UI thread only. Keep hot pictures at the front. Revisiting a neighbor
// already in the cache should not evict another distinct frame.
static void thumbnail_promote(struct thumbnail_worker* worker, unsigned slot) {
  struct thumbnail_image* hit = worker->cache[slot];
  memmove(worker->cache + 1, worker->cache, slot * sizeof(*worker->cache));
  worker->cache[0] = hit;
}

static unsigned thumbnail_lower(const struct thumbnail_grid* grid, int64_t first, uint64_t frame);

// Keep a completed hover refinement even after its recent-cache entry
// expires. Only the UI owns the grid and its decoded and resized views.
// Preserve the index key, interval, occupancy and packed allocation.
static void thumbnail_refine(struct thumbnail_grid* grid, const struct thumbnail_image* image) {
  if (!grid->filled || image->draft || image->sampled || !image->key.indexed ||
      image->key.provisional || image->key.media != grid->media) return;
  unsigned i = thumbnail_lower(grid, image->first, image->key.frame);
  if (i == grid->filled) return;
  struct thumbnail_cell* cell = grid->entries[i].cell;
  struct thumbnail_image* old = &cell->meta;
  // Direct (non-progressive) exact jobs carry the start only. Keep the
  // original interval from the index. Check an end when one was supplied.
  if (!old->sampled || old->first != image->first || (image->end && old->end != image->end) ||
      !thumbnail_compatible(old->key, image->key) || old->key.frame != image->key.frame ||
      old->width != image->width || old->height != image->height) return;
  thumbnail_pack_pixels(cell, image);
  old->sampled = false;
  if (grid->decoded == cell) {
    grid->decoded = NULL;
    if (grid->original == grid->expanded) grid->original = NULL;
  }
}

static void thumbnail_insert(struct thumbnail_worker* worker, struct thumbnail_image* image) {
  if (!image) return;
  thumbnail_refine(&worker->grid, image);
  unsigned i = 0;
  for (; i < THUMBNAIL_CACHE - 1; ++i) {
    const struct thumbnail_image* old = worker->cache[i];
    if (!old || (thumbnail_compatible(old->key, image->key) &&
                 thumbnail_same_frame(old->key, image->key))) break;
  }
  if (worker->grid.original == worker->cache[i]) worker->grid.original = NULL;
  free(worker->cache[i]);
  worker->cache[i] = image;
  thumbnail_promote(worker, i);
}

static struct thumbnail_image* thumbnail_find(struct thumbnail_worker* worker,
                                              struct thumbnail_key key) {
  int group = -1;
  for (int i = 0; i < THUMBNAIL_CACHE; ++i) {
    struct thumbnail_image* image = worker->cache[i];
    if (!image) break;
    if (!thumbnail_compatible(image->key, key)) continue;
    if (thumbnail_same_frame(image->key, key)) {
      // The exact anchor picture serves both as itself and as a labeled
      // fallback elsewhere in the group. No need to decode it again.
      image->draft = false;
      thumbnail_promote(worker, i);
      return image;
    }
    if (image->keyframe && key.pts >= image->first && key.pts < image->end) group = i;
  }
  if (group < 0) return NULL;
  thumbnail_promote(worker, group);
  worker->cache[0]->draft = true;
  return worker->cache[0];
}

// Avoid an unbounded UI scan for nonmonotone VP9 timestamps. Even on
// unusual timelines an identical hover still hits by exact requested PTS.
static void thumbnail_identify(struct thumbnail_key* key, const struct video_index* index,
                               const struct bitmap* visible) {
  if (!index) return;
#ifdef WUFFS_VIEWER_AV1
  if (video_index_program(index)) return;
#endif
  struct vp9_video_timing timing;
  if (visible->av1.i420 || thumbnail_obu(index) || video_index_nal_preview(index) ||
      (video_index_timing(index, &timing) && timing.count <= 8192))
    key->indexed = video_index_frame_at_time(index, key->pts, &key->frame);
}

// Visible and history are owned by the UI. For a ready slot, complete
// this bounded conversion under the queue lock: no borrowed plane or
// descriptor survives its owning slot. Only small SDR pixels escape.
static struct thumbnail_image* thumbnail_read_view(struct thumbnail_key key, const struct bitmap* b,
                                                    const struct video_index* index, bool allow_sample) {
  int64_t first = b->timestamp_ns, end = first;
  if (!vp9_play_valid_dimensions(b->width, b->height) ||
      (index && !video_index_frame_interval(index, b->index, &first, &end)) ||
      first != b->timestamp_ns)
    return NULL;
  int w, h;
  vp9_fit_viewport(key.max_width, key.max_height, b->render_width ? b->render_width : b->width,
                   b->render_height ? b->render_height : b->height, &w, &h);
  size_t count = (size_t)w * h;
  const uint32_t* bgra = b->pixels;
  uint32_t sw = b->width, sh = b->height;
  bool sampled = false;
  if (b->av1.i420) {
#ifdef VIEWER_HAS_AV1
    const struct vp9_play_frame* f = &b->av1;
    if (!f->depth || f->missing || f->skipped || f->index != b->index ||
        f->timestamp_ns != first || f->width != sw || f->height != sh) return NULL;
    int mw = thumbnail_axis(sw, w), mh = thumbnail_axis(sh, h);
    bool exact = thumbnail_view_fits(b, mw, mh);
    if (exact || (allow_sample && thumbnail_can_sample(b, w, h))) {
      sampled = !exact;
      bgra += b->view_offset;
      sw = b->view_width;
      sh = b->view_height;
    } else {
      // Avoid full-frame conversion and new tone mapping on the UI.
      uint32_t vw, vh;
      av1_view_size(f, mw, mh, &vw, &vh);
      if (hdr_frame_converts(f) || ((vw != (unsigned)mw || vh != (unsigned)mh) &&
          ((unsigned)mw > sw / 2 || (unsigned)mh > sh / 2))) return NULL;
      return thumbnail_from_frame(f, key, first, end);
    }
#else
    (void)allow_sample;
    return NULL;
#endif
  } else if (!bgra || (size_t)sw * sh > b->capacity) return NULL;
  struct thumbnail_image* image = malloc(sizeof(*image) + count * sizeof(uint32_t));
  if (!image) return NULL;
  uint32_t* pixels = (uint32_t*)(image + 1);
  if (!thumbnail_scale(pixels, w, h, bgra, sw, sh)) {
    free(image);
    return NULL;
  }
  *image = (struct thumbnail_image){key, w, h, false, first, end, false, sampled};
  return image;
}

static struct thumbnail_image* thumbnail_copy(struct thumbnail_key key, const struct bitmap* b,
                                               const struct video_index* index) {
  return thumbnail_read_view(key, b, index, false);
}

static struct thumbnail_image* thumbnail_snapshot_sample(struct thumbnail_key key,
    const struct bitmap* b, const struct video_index* index) {
  return thumbnail_read_view(key, b, index, true);
}

static uint64_t thumbnail_distance(int64_t a, int64_t b) {
  return a > b ? (uint64_t)a - (uint64_t)b : (uint64_t)b - (uint64_t)a;
}

// Exact frame identity beats proximity, including near the end of a
// long interval. A sample with the right picture can still need a new
// size or a higher-quality conversion. Reserve UINT64_MAX for no image.
static uint64_t thumbnail_rank(struct thumbnail_key key, const struct thumbnail_image* image) {
  if (!image || image->key.media != key.media) return UINT64_MAX;
  if (key.indexed && image->key.indexed && key.frame == image->key.frame) return 0;
  uint64_t d = thumbnail_distance(key.pts, image->first);
  return 1 + min(d, UINT64_MAX - 2);
}

// UI thread. Coalesce arrivals until the next card draw. The decoder
// publishes direct hits separately through its locked mailbox.
static void thumbnail_refresh(struct playback* play, struct thumbnail_grid* grid) {
  if (grid->hover && !grid->posted)
    grid->posted = PostMessageW(play->window, THUMBNAIL_READY, 0, 0) != FALSE;
}

// Before the presentation index exists, a time seek can start a new
// run with relative frame numbers. Keep UI-owned samples by displayed
// PTS only. They never enter the ordinal feed or count as covered cells.
static void thumbnail_early(struct playback* play, struct thumbnail_grid* grid) {
  const struct bitmap* b = &play->visible;
  if (!grid->first || grid->first->key.media != play->media_generation || grid->starved ||
      b->av1.missing || b->av1.skipped || b->timestamp_ns == INT64_MIN) return;
  const struct thumbnail_image* old = grid->early[grid->recent];
  if (!old) old = grid->first;
  if (thumbnail_distance(old->first, b->timestamp_ns) < 500000000) return;
  struct thumbnail_key key = {.media = play->media_generation, .provisional = true,
      .pts = b->timestamp_ns, .max_width = THUMBNAIL_WIDTH, .max_height = THUMBNAIL_HEIGHT};
  struct thumbnail_image* image = thumbnail_snapshot_sample(key, b, NULL);
  if (!image) return;
  image->sampled = true;
  grid->recent = (grid->recent + 1) % THUMBNAIL_EARLY;
  struct thumbnail_image** slot = &grid->early[grid->recent];
  if (*slot == grid->original) grid->original = NULL;
  free(*slot);
  *slot = image;
}

// Retain the very first painted picture without waiting for duration or
// indexing. Prefer the normal direct conversion. An already fitted SDR
// display view also suffices for this explicitly labeled stand-in.
static void thumbnail_first(struct playback* play, const struct bitmap* view, bool hdr10) {
  struct thumbnail_worker* worker = play->thumbnail;
  if (worker && worker->grid.first) return;
  const struct bitmap* b = &play->visible;
  if ((!b->pixels && !b->av1.i420) || b->av1.missing || b->av1.skipped ||
      !vp9_play_valid_dimensions(b->width, b->height)) return;
  struct thumbnail_key key = {.media = play->media_generation, .frame = b->index,
      .provisional = true, .pts = b->timestamp_ns, .max_width = THUMBNAIL_WIDTH,
      .max_height = THUMBNAIL_HEIGHT};
  struct thumbnail_image* image = thumbnail_snapshot_sample(key, b, NULL);
  if (!image) {
    // A native PQ display view is not BGRA. Use the small SDR converter.
    struct bitmap sdr = {0};
    int w, h;
    vp9_fit_viewport(key.max_width, key.max_height, b->render_width ? b->render_width : b->width,
                     b->render_height ? b->render_height : b->height, &w, &h);
#ifdef VIEWER_HAS_AV1
    if (hdr10 || !view) {
      if (!b->av1.i420) return;
      uint32_t vw, vh;
      int mw = thumbnail_axis(b->width, w), mh = thumbnail_axis(b->height, h);
      av1_view_size(&b->av1, mw, mh, &vw, &vh);
      if (((uint64_t)vw * vh > 8u * THUMBNAIL_WIDTH * THUMBNAIL_HEIGHT &&
           ((unsigned)mw > b->width / 2 || (unsigned)mh > b->height / 2)) ||
          !av1_preview_view(&sdr, &b->av1, mw, mh)) {
        free(sdr.pixels);
        return;
      }
      view = &sdr;
    }
#else
    if (hdr10 || !view) return;
#endif
    image = malloc(sizeof(*image) + (size_t)w * h * 4);
    if (!image || !thumbnail_scale((uint32_t*)(image + 1), w, h,
                                  view->pixels, view->width, view->height)) {
      free(image);
      free(sdr.pixels);
      return;
    }
    free(sdr.pixels);
    *image = (struct thumbnail_image){.key = key, .width = w, .height = h, .first = key.pts};
  }
  if (!worker) play->thumbnail = worker = thumbnail_create(play);
  if (!worker) {
    free(image);
    return;
  }
  image->sampled = true;
  worker->grid.first = image;
  present_note('u', key.media, b->index, image->first, image->width, image->height, 0);
}

// The UI holds the queue lock. Watch only a known missing frame and
// rescan the bounded ready range only after a ring change. Check the
// tail ordinal too, in case the ring has made a full turn. A hit is
// borrowed only until unlock. Conversion failure is not a new arrival.
static const struct bitmap* thumbnail_ready_locked(struct playback* play, uint64_t frame) {
  struct thumbnail_grid* grid = &play->thumbnail->grid;
  uint64_t tail = play->ready ?
      play->queue[(play->first + play->ready - 1) % play->slots].index : 0;
  if (grid->watch_queue && grid->queue_generation == play->decoder_generation &&
      grid->queue_first == play->first && grid->queue_slots == play->slots &&
      grid->queue_ready == play->ready && grid->queue_tail == tail) return NULL;
  for (unsigned i = 0; i < play->ready; ++i) {
    const struct bitmap* ready = &play->queue[(play->first + i) % play->slots];
    if (ready->index == frame) return ready;
  }
  grid->queue_generation = play->decoder_generation;
  grid->queue_first = play->first;
  grid->queue_ready = play->ready;
  grid->queue_slots = play->slots;
  grid->queue_tail = tail;
  grid->watch_queue = true;
  return NULL;
}

static struct thumbnail_image* thumbnail_snapshot(struct playback* play, struct thumbnail_key key,
                                                   const struct video_index* index) {
  if (play->visible.index == key.frame) return thumbnail_copy(key, &play->visible, index);
  for (unsigned i = 0; i < play->cached; ++i) {
    if (play->history[i].index == key.frame) return thumbnail_copy(key, &play->history[i], index);
  }
  EnterCriticalSection(&play->mutex);
  const struct bitmap* ready = thumbnail_ready_locked(play, key.frame);
  struct thumbnail_image* image = ready ? thumbnail_copy(key, ready, index) : NULL;
  LeaveCriticalSection(&play->mutex);
  return image;
}

static unsigned thumbnail_lower(const struct thumbnail_grid* grid, int64_t first, uint64_t frame) {
  unsigned lo = 0, hi = grid->filled;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    const struct thumbnail_entry* entry = &grid->entries[mid];
    if (entry->first < first || (entry->first == first && entry->frame < frame)) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

// Coverage at the current rail width. Retained samples can coincide
// after a resize. The first fallback stands in for holes but fills none.
static int thumbnail_percent(const struct thumbnail_grid* grid) {
  if (!grid || !grid->map.count) return grid && grid->first ? 0 : -1;
  return (int)(100u * grid->covered / grid->map.count);
}

static unsigned thumbnail_budget(uint64_t free_bytes) {
  uint64_t bytes = free_bytes > (512u << 20) ? (free_bytes - (512u << 20)) / 32 : 0;
  bytes = min(bytes, THUMBNAIL_BYTES);
  return (unsigned)(bytes / (sizeof(struct thumbnail_cell) +
                             THUMBNAIL_WIDTH * THUMBNAIL_HEIGHT * 3u));
}

static void thumbnail_resize(struct thumbnail_grid* grid, unsigned rail) {
  if (!rail || rail == grid->rail) return;
  grid->rail = rail;
  unsigned count = (unsigned)min(grid->frames, min(rail, THUMBNAIL_GRID));
  // Duplicate timestamps must not create cells with no seekable instant.
  if (count > grid->map.span) count = (unsigned)grid->map.span;
  // Use pointer positions only when the rail itself limits resolution
  // and a bounded walk can gather all the selected pictures.
  bool points = count > 64 && count == rail && count < grid->frames &&
                grid->frames <= thumbnail_density(&grid->map) * count;
  if (grid->map.count != count || grid->map.points != points) {
    grid->map.count = count;
    grid->map.points = points;
    grid->covered = grid->map.cursor = grid->revisit = 0;
    grid->have_seed = false;
    grid->map.final_pass = false;
    grid->dense = count <= 64 || grid->filled >= 64;
    memset(grid->map.occupied, 0, sizeof grid->map.occupied);
    for (unsigned i = 0; i < grid->filled; ++i) {
      const struct thumbnail_entry* e = &grid->entries[i];
      grid->covered += thumbnail_cover(&grid->map, thumbnail_cells(&grid->map, e->first, e->end));
    }
  }
  present_note('g', grid->media, rail, count, grid->filled, grid->covered, grid->limit);
  MS_TRACE(THUMB_RAIL, grid->media, rail, count, grid->limit);
}

// A batch taken out of the decoder feed already owns its storage credits.
// For any other UI insertion debit the producer first, including batches
// picked up by a hover between two maintenance ticks. The producer checks
// its limit again when it returns from the unlocked conversion.
static bool thumbnail_claim(struct playback* play, const struct thumbnail_grid* grid) {
  if (!play || !play->thumbnail_feed) return true;
  if (!TryEnterCriticalSection(&play->mutex)) return false;
  struct thumbnail_feed* feed = play->thumbnail_feed;
  feed->limit = min(feed->limit, grid->limit - grid->filled);
  bool available = feed->count < feed->limit;
  if (available) --feed->limit;
  LeaveCriticalSection(&play->mutex);
  return available;
}

static void thumbnail_store(struct playback* play, struct thumbnail_grid* grid,
                            struct thumbnail_cell* cell, bool seed) {
  const struct thumbnail_image* image = &cell->meta;
  struct thumbnail_range cells = thumbnail_cells(&grid->map, image->first, image->end);
  unsigned slot = thumbnail_hole(&grid->map, cells);
  if (image->key.media != grid->media || !image->key.indexed ||
      grid->filled >= grid->limit || grid->covered >= grid->map.count ||
      image->width > THUMBNAIL_WIDTH ||
      image->height > THUMBNAIL_HEIGHT ||
      slot == THUMBNAIL_GRID) {
    free(cell);
    return;
  }
  if (grid->filled == grid->allocated) {
    unsigned capacity = grid->allocated ? 2 * grid->allocated : 32;
    struct thumbnail_entry* next = realloc(grid->entries, capacity * sizeof(*next));
    if (!next) {
      free(cell);
      return;
    }
    grid->entries = next;
    grid->allocated = capacity;
  }
  if (!thumbnail_claim(play, grid)) {
    // The collector can already have committed the final cursor. A
    // busy queue lock or the last credit temporarily in the feed must
    // not lose this hole forever. Keep the earliest retry (one-based)
    // across streamed batches until the worker has finished its walk.
    if (grid->map.final_pass) {
      unsigned revisit = grid->map.count > 64 ? grid->map.count - cells.end + 1 : slot + 1;
      if (!grid->revisit || revisit < grid->revisit) grid->revisit = revisit;
    }
    free(cell);
    return;
  }
  unsigned i = thumbnail_lower(grid, image->first, image->key.frame);
  memmove(grid->entries + i + 1, grid->entries + i, (grid->filled - i) * sizeof(*grid->entries));
  grid->entries[i] = (struct thumbnail_entry){image->first, image->end, image->key.frame, cell};
  grid->covered += thumbnail_cover(&grid->map, cells);
  ++grid->filled;
  int count = (int)grid->map.count;
  MS_TRACE(THUMB_STORE, slot, image->key.frame, grid->covered, seed);
  present_note('U', grid->media, slot, seed ? -count : count, image->key.frame,
               image->first, grid->covered);
}

static void thumbnail_add(struct playback* play, struct thumbnail_grid* grid,
                          struct thumbnail_image* image, bool seed) {
  if (!image) return;
  if (image->width > 0 && image->width <= THUMBNAIL_WIDTH &&
      image->height > 0 && image->height <= THUMBNAIL_HEIGHT) {
    struct thumbnail_cell* cell = thumbnail_pack(image);
    if (cell) thumbnail_store(play, grid, cell, seed);
  }
  free(image);
}

static void thumbnail_merge(struct playback* play, struct thumbnail_grid* grid,
                            struct thumbnail_batch batch) {
  for (unsigned i = 0; i < batch.count; ++i) thumbnail_store(play, grid, batch.cells[i], false);
}

// Transfer a bounded number of pointers per tick. No copying, freeing,
// directory insertion or index lookup while the producer needs the lock.
static bool thumbnail_drain(struct playback* play, struct thumbnail_grid* grid,
                            const struct video_index* index) {
  struct thumbnail_feed* feed = play->thumbnail_feed;
  if (!feed || feed->media != grid->media || !grid->map.count) return false;
  struct thumbnail_batch batch = {0};
  if (!TryEnterCriticalSection(&play->mutex)) return true;
  feed->map = grid->map;
  unsigned room = grid->filled < grid->limit && grid->covered < grid->map.count
      ? min(THUMBNAIL_GRID, grid->limit - grid->filled) : 0;
  while (feed->count && batch.count < THUMBNAIL_BATCH) {
    batch.cells[batch.count++] = feed->cells[feed->first];
    feed->first = (feed->first + 1) % THUMBNAIL_GRID;
    --feed->count;
  }
  feed->limit = room > batch.count ? room - batch.count : 0;
  bool pending = feed->count != 0;
  LeaveCriticalSection(&play->mutex);
  for (unsigned i = 0; i < batch.count; ++i) {
    struct thumbnail_cell* cell = batch.cells[i];
    struct thumbnail_image* image = &cell->meta;
    if (!video_index_frame_interval(index, image->key.frame, &image->first, &image->end) ||
        image->first != image->key.pts || image->end < image->first) {
      free(cell);
      continue;
    }
    image->key.indexed = true;
    thumbnail_store(NULL, grid, cell, true);
  }
  return pending;
}

// Visit midpoints in bit-reversed order. Each pass halves the spacing
// throughout the movie before the next, finer pass starts. Try each
// location once per pass. Duplicate starts or sparse keyframes can leave gaps.
static bool thumbnail_next(struct thumbnail_map* map, int64_t* pts) {
  unsigned extent = 1;
  while (extent < map->count) extent *= 2;
  while (map->cursor < extent && (!map->coarse || map->cursor < 64)) {
    unsigned n = map->cursor++, code = 0;
    for (unsigned bit = 1; bit < extent; bit <<= 1)
      code = 2 * code + ((n & bit) != 0);
    // At full density, walk remaining holes in order. This puts the
    // next holes ahead of the decoder, even in a very long GOP.
    unsigned slot = map->final_pass ? n : code;
    // The opening already has playback seeds. Include the last cell
    // immediately, even when count is far below the next power of two.
    if (map->tail && slot < map->count) slot = map->count - 1 - slot;
    if (thumbnail_occupied(map, slot) || thumbnail_likely(map, slot)) continue;
    *pts = thumbnail_center(map, slot);
    return true;
  }
  return false;
}

// On an active timeline, spend the next read away from the pictures
// playback is likely to supply itself. Defer at most two seconds (and
// at most a quarter of the rail) in the private job plan only. Recompute
// every dispatch, so a pause, seek or direction change releases the old
// range. Never hide the only remaining holes or bias the final sweep.
static void thumbnail_prefer_gaps(struct thumbnail_map* plan, int64_t pts, bool playing,
                                  bool reverse) {
  if (plan->count <= 64) return;
  plan->tail = true;
  if (!playing || plan->final_pass) return;
  plan->tail = !reverse;
  unsigned here = thumbnail_slot(plan, pts);
  if (here >= plan->count) return;
  unsigned ahead = (unsigned)min(plan->count / 4, UINT64_C(2000000000) * plan->count / plan->span);
  if (!ahead) return;
  unsigned lo = reverse ? here - min(here, ahead) : here + 1;
  unsigned hi = reverse ? here : min(plan->count, here + ahead + 1);
  if (thumbnail_hole(plan, (struct thumbnail_range){0, lo}) < THUMBNAIL_GRID ||
      thumbnail_hole(plan, (struct thumbnail_range){hi, plan->count}) < THUMBNAIL_GRID) {
    plan->likely_begin = lo;
    plan->likely_end = hi;
  }
}

// Window thread under the lock. A hover can arrive between completion
// and the next maintenance tick. Transfer that result before consulting
// the grid, so it can already prevent another read.
static struct thumbnail_batch thumbnail_collect(struct thumbnail_worker* worker,
                                                 struct thumbnail_image** scout) {
  *scout = worker ? worker->scouted : NULL;
  if (worker) worker->scouted = NULL;
  if (!worker) return (struct thumbnail_batch){0};
  struct thumbnail_batch batch = worker->generated;
  worker->generated = (struct thumbnail_batch){0};
  if (!worker->automatic || !worker->completed) return batch;
  worker->automatic = false;
  // Commit the cursor only on completion. A cancelled read gets another
  // chance. On resize retain its pictures but never its old schedule.
  struct thumbnail_grid* grid = &worker->grid;
  if (worker->plan.count == grid->map.count && worker->plan.points == grid->map.points)
    grid->map.cursor = worker->plan.cursor;
  return batch;
}

// Defined alongside the control geometry, including the hidden fullscreen strip.
static unsigned thumbnail_rail_width(struct playback* play);

// While priming or catching up the decoder leaves a timestamp instead
// of converting a thumbnail. Once there is slack, recover at most one
// such picture per tick from UI-owned memory, oldest first. An index may
// still be on the way, so send it through the same PTS checks as a seed.
static const struct bitmap* thumbnail_deferred_locked(struct playback* play, bool playing) {
  struct thumbnail_feed* feed = play->thumbnail_feed;
  if (!feed || !feed->deferred || feed->count >= feed->limit ||
      (playing && !play->finished && (!play->ready || !play->slots ||
          play->ready < min(play->prime_count, play->slots - 1)))) return NULL;
  for (unsigned i = 0; i <= play->cached; ++i) {
    const struct bitmap* b = i < play->cached ? &play->history[i] : &play->visible;
    unsigned slot = (unsigned)(b->index % THUMBNAIL_DEFERRED);
    if ((feed->deferred & (UINT32_C(1) << slot)) &&
        feed->frame[slot] == b->index && feed->pts[slot] == b->timestamp_ns) return b;
  }
  return NULL;
}

static void thumbnail_recover(struct playback* play, const struct bitmap* b,
                               const struct video_index* index) {
  struct thumbnail_feed* feed = play->thumbnail_feed;
  struct thumbnail_key key = {.media = feed->media, .frame = b->index, .pts = b->timestamp_ns,
      .max_width = THUMBNAIL_WIDTH, .max_height = THUMBNAIL_HEIGHT};
  struct thumbnail_image* image = thumbnail_snapshot_sample(key, b, index);
  struct thumbnail_cell* cell = image ? thumbnail_pack(image) : NULL;
  free(image);
  if (TryEnterCriticalSection(&play->mutex)) {
    unsigned slot = (unsigned)(b->index % THUMBNAIL_DEFERRED);
    if (feed->frame[slot] == b->index && feed->pts[slot] == b->timestamp_ns) {
      feed->deferred &= ~(UINT32_C(1) << slot);
      if (cell && feed->count < feed->limit) {
        feed->cells[(feed->first + feed->count++) % THUMBNAIL_GRID] = cell;
        cell = NULL;
      }
    }
    LeaveCriticalSection(&play->mutex);
  }
  free(cell);
}

// Inspect only the active card on an existing maintenance tick. Do
// this before the seek / drag veto on background work. Paused playback
// may otherwise never repaint when a dependency becomes available.
static bool thumbnail_changed_locked(struct playback* play, struct thumbnail_worker* worker,
                                     bool reserved) {
  const struct thumbnail_grid* grid = &worker->grid;
  if (!grid->hover || grid->posted) return false;
  if (!grid->indexed && play->index) return true;
  if (grid->target == INT64_MIN) return !grid->table && play->seek_table;
  if (grid->kind == 1) return false;
  if (grid->watch_queue && !play->pending_step && thumbnail_ready_locked(play, grid->wanted))
    return true;
  const struct bitmap* b = &play->visible;
  if (b->pixels || b->av1.i420) {
    if (grid->waiting && !reserved && !play->first_picture_pending && !play->seek_picture_pending &&
        !play->pending_step && !play->resume_wait && (play->index || play->seek_table))
      return true;
    if ((grid->seen != b->index || grid->shown != b->timestamp_ns) &&
        (!grid->kind || (grid->identified && grid->wanted == b->index) ||
         thumbnail_distance(grid->target, b->timestamp_ns) <
             thumbnail_distance(grid->target, grid->source))) return true;
  }
  for (int i = 0; i < THUMBNAIL_NEIGHBORS; ++i) {
    const struct thumbnail_image* image = worker->nearby[i];
    if (image && image->key.media == play->media_generation &&
        (!grid->kind || (grid->identified && image->key.indexed && grid->wanted == image->key.frame) ||
         thumbnail_distance(grid->target, image->first) <
             thumbnail_distance(grid->target, grid->source))) return true;
  }
  return false;
}

// Window thread, after presentation. No file I/O, decoder calls, waits
// for queue space or frame-sized copies. Skip this tick if the lock is busy.
// Only the UI attaches the published index. The old picture may still
// be visible during an interrupted seek, so import only timestamp- and
// ordinal-checked feed entries here and seed the screen separately.
static bool thumbnail_attach(struct playback* play, struct thumbnail_grid* grid,
                             const struct video_index* index, uint64_t pixels, ULONGLONG now) {
  if (!grid->frames) {
    struct vp9_video_timing timing;
    if (!video_index_timing(index, &timing) || !timing.count ||
        timing.end_pts_ns <= timing.first_pts_ns) {
      if (play->thumbnail_feed) thumbnail_end(play);
      return false;
    }
    uint64_t span = (uint64_t)timing.end_pts_ns - (uint64_t)timing.first_pts_ns;
    if (span > INT64_MAX) {
      if (play->thumbnail_feed) thumbnail_end(play);
      return false;
    }
    grid->frames = timing.count;
    grid->map = (struct thumbnail_map){.start = timing.first_pts_ns, .span = span};
#ifdef WUFFS_VIEWER_AV1
    // On a linear AV1 timeline we visit decoded pictures in display
    // order. Keep that decoder through a resize past four pictures per
    // column. Sparse rails first collect independent restarts instead.
    grid->map.av1_walk = pixels <= 3840 * 2160 && thumbnail_obu(index) &&
                         !video_index_program(index);
#endif
    grid->media = play->media_generation;
  }
  if (grid->media != play->media_generation) {
    return false;
  }
  // Never reserve pixel storage up front. Recheck both physical RAM and
  // commit headroom. Cap growth at 1/32 of free memory, keeping 512 MiB
  // clear and retaining existing cells when playback itself uses more.
  thumbnail_poll(grid, pixels, now);
  if (now >= grid->measure) {
    bool first = !grid->rail;
    thumbnail_resize(grid, thumbnail_rail_width(play));
    grid->measure = now + 100;
    if (first && grid->rail) {
      present_note('I', grid->media, grid->map.count, grid->map.start,
                   grid->map.start + (int64_t)grid->map.span, grid->frames, grid->rail);
      thumbnail_refresh(play, grid);
    }
  }
  return true;
}

static void thumbnail_offer_scout(struct thumbnail_worker* worker, struct thumbnail_image* image) {
  if (!image) return;
  struct thumbnail_grid* grid = &worker->grid;
  if (image->key.media != worker->play->media_generation) {
    free(image);
    return;
  }
  present_note('b', image->key.media, image->key.pts, image->first, grid->scouts, grid->map.count, 0);
  thumbnail_insert(worker, image);
  if (grid->kind != 1) thumbnail_refresh(worker->play, grid);
}

// A sequential index can take seconds on slow storage. During that time
// use spare decoder capacity for isolated, locally validated Cue pictures.
// A rejected Cue never falls back to another full walk. Exact hover,
// playback and the final index always have priority.
static void thumbnail_scout(struct playback* play, struct thumbnail_worker* worker,
                            uint64_t pixels, bool playing, ULONGLONG now) {
#ifdef WUFFS_VIEWER_AVC
  enum { N = THUMBNAIL_CACHE / 2 };
  struct thumbnail_grid* grid = &worker->grid;
  if (grid->scouts >= N || grid->starved || worker->active || worker->automatic ||
      worker->retry || worker->pressure || worker->settle || pixels > 3840 * 2160 ||
      !TryEnterCriticalSection(&play->mutex)) return;
  struct video_seek_table* table = play->seek_table;
  if (play->index || video_seek_priority_pending(table) || !video_seek_allows_local(table) ||
      (playing && !thumbnail_headroom(play))) {
    LeaveCriticalSection(&play->mutex);
    return;
  }
  // The UI is the sole owner that can detach this published table.
  LeaveCriticalSection(&play->mutex);
  int64_t start, end;
  video_seek_span(table, &start, &end);
  if (end <= start) return;
  uint64_t span = (uint64_t)end - (uint64_t)start;
  if (span < N || span > INT64_MAX) return;
  struct thumbnail_map plan = {.start = start, .span = span, .count = N,
                               .cursor = grid->scouts, .tail = true};
  int64_t at, cue;
  while (thumbnail_next(&plan, &at)) {
    if (!video_seek_adjacent_cue(table, at, false, &cue) || cue <= start) continue;
    unsigned i = 0;
    for (; i < grid->scouts; ++i) if (grid->attempted[i] == cue) break;
    if (i < grid->scouts) continue;
    if (!TryEnterCriticalSection(&play->mutex)) return;
    if (!play->index && !video_seek_priority_pending(table) && (!playing || thumbnail_headroom(play))) {
      grid->attempted[plan.cursor - 1] = cue;
      grid->scouts = plan.cursor;
      worker->key = (struct thumbnail_key){.media = play->media_generation, .pts = cue,
          .max_width = THUMBNAIL_WIDTH, .max_height = THUMBNAIL_HEIGHT, .provisional = true};
      worker->source_pixels = pixels;
      worker->plan = (struct thumbnail_map){0};
      worker->automatic = true;
      worker->idle = !playing;
      worker->completed = false;
      worker->expires = now + (playing ? 350 : 800);
      InterlockedIncrement64(&worker->serial);
      MS_TRACE(THUMB_SCOUT, worker->serial, cue, grid->scouts, playing);
      SetEvent(worker->changed);
    }
    LeaveCriticalSection(&play->mutex);
    return;
  }
  grid->scouts = N;
#else
  (void)play; (void)worker; (void)pixels; (void)playing; (void)now;
#endif
}

// Readmission of an exact request is independent of permission to
// generate more grid cells. A held drag can finish a stationary hover
// while the background transport remains suspended.
static bool thumbnail_retry(struct playback* play, struct thumbnail_worker* worker,
                            bool full, uint64_t pixels, ULONGLONG now) {
  if (!worker) return false;
  if (worker->grid.starved) thumbnail_poll(&worker->grid, pixels, now);
  // Slow storage can outlast all three attempts. Only a watchdog
  // expiry may rearm a retired target, after 1, 2, 4, then 8 seconds.
  // Decoder errors stay capped. Each repaint still respects pressure.
  bool reopen = !worker->active && worker->timeout && worker->failures >= 3 &&
      !worker->readmit && now >= worker->failed_at &&
      now - worker->failed_at >= (1000u << min(worker->failures - 3, 3u));
  if (worker->grid.starved || !worker->grid.hover ||
      !(worker->settle ? now >= worker->settle : worker->pressure ? full : worker->retry || reopen))
    return false;
  thumbnail_refresh(play, &worker->grid);
  if (worker->grid.posted) {
    if (reopen) worker->readmit = true;
    worker->settle = 0;
    worker->pressure = worker->retry = false;
  }
  return true;
}

static void thumbnail_maintain(struct playback* play) {
  struct thumbnail_worker* worker = play->thumbnail;
  if (!TryEnterCriticalSection(&play->mutex)) return;
  const struct video_index* index = play->index;
#ifdef WUFFS_VIEWER_AV1
  // Use the reader's existing atomic watermark. No additional read,
  // tell, directory lock or UI timer. Ignore restarts behind the mark.
  if (!index && worker && !play->scan_done) {
    uint64_t at, size;
    if (video_seek_scan_position(play->seek_table, &at, &size)) {
      unsigned pct = at == size ? 99 :
          (unsigned)(at <= UINT64_MAX / 100 ? (100 * at) / size : at / (size / 100 + 1));
      if (worker->grid.scan <= pct) {
        worker->grid.scan = pct + 1;
        present_note('i', play->media_generation, pct, at, size, 0, 0);
      }
    }
  }
#endif
  if (!index && play->scan_done && play->thumbnail_feed) {
    LeaveCriticalSection(&play->mutex);
    thumbnail_end(play);
    return;
  }
  bool playing = !play->paused && !play->ended;
  // A paused hover can consume its exact image before the decoder
  // finishes the neighbors. No further paint is required to free the
  // worker for the rail. Only the UI retires the matching request.
  if (worker && worker->active && worker->warmed_serial == worker->serial)
    worker->active = false;
  thumbnail_retire_failure(worker);
  // A full video queue and a painted seek target can precede usable
  // audio by seconds. Honor the foreground reader's existing reservation
  // until motion, pause, cancellation or expiry. Keep cached hovers live.
  bool reserved = video_seek_priority_pending(play->seek_table);
  bool refresh = worker && thumbnail_changed_locked(play, worker, reserved);
  if (worker && worker->active && thumbnail_pressure(play, playing, worker->source_pixels, true)) {
    // Pressure is not a failed decode. Keep the last sample and wake a
    // stationary hover when playback regains lead or the user pauses.
    thumbnail_withdraw_locked(worker);
    worker->pressure = worker->grid.hover;
  }
  bool blocked = reserved || play->first_picture_pending || play->seek_picture_pending ||
                 play->pending_step || play->resume_wait ||
                 (!play->visible.pixels && !play->visible.av1.i420);
  bool full = !playing || thumbnail_headroom(play);
  if (worker && (blocked || !full || play->controls_seek || worker->pressure))
    MS_TRACE(THUMB_PRESSURE, worker->serial, play->ready, play->slots,
             blocked | (!full << 1) | (play->controls_seek << 2) | (worker->pressure << 3) |
                 (reserved << 4));
  // Mouse capture is not a seek. Keep consuming playback donations and
  // filling other positions even after the hovered image is exact.
  if (blocked) {
    bool attach = index && worker && !worker->grid.rail && worker->grid.first;
    bool parked = worker && worker->park_until && thumbnail_park_locked(worker, GetTickCount64());
    if (worker && worker->active && (reserved || worker->parallel)) {
      thumbnail_withdraw_locked(worker);
      worker->grid.waiting = worker->grid.hover;
    }
    LeaveCriticalSection(&play->mutex);
    if (worker && worker->automatic && !parked) thumbnail_stop_sample(worker);
    if (refresh) thumbnail_refresh(play, &worker->grid);
    if (attach && thumbnail_attach(play, &worker->grid, index,
        (uint64_t)play->visible.width * play->visible.height, GetTickCount64()))
      thumbnail_drain(play, &worker->grid, index);
    return;
  }
  ULONGLONG now = GetTickCount64();
  bool reverse = play->decode_reverse;
  bool indexing = !index && !play->scan_done;
  const struct bitmap* deferred = thumbnail_deferred_locked(play, playing);
  // When the very large picture being decoded is almost ready, avoid
  // restarting it on a one-picture dip. The callback still requires
  // normal headroom before it can continue to the next picture.
  bool retain = worker && worker->automatic &&
                (worker->source_pixels > 3840 * 2160 ?
                 !thumbnail_pressure(play, playing, worker->source_pixels, true) ||
                 (worker->plan.survey && thumbnail_survey_lead(play, true)) :
                 thumbnail_keep_walk(play, index));
  if (worker && worker->automatic) {
    if (worker->park_until) {
      retain = now < worker->park_until;
      if (!retain) worker->plan.count = 0;
      else if (full) thumbnail_release_hold(worker);
    } else if (full || retain) thumbnail_release_hold(worker);
    else retain = thumbnail_hold(worker, index, now);
  }
  bool survey = playing && !play->finished && thumbnail_survey_lead(play, false);
  if (worker && worker->active &&
      ((!full && worker->parallel) || (playing && worker->paused_helpers))) {
    // Cancel via the normal per-packet serial guard. Retain the requested
    // target and immediately resume at one thread on the same mailbox.
    thumbnail_withdraw_locked(worker);
    worker->hover_threads = 1;
    if (play->controls_seek) worker->plan.count = 0;
    worker->playing = playing;
    worker->active = true;
    SetEvent(worker->changed);
  }
  struct thumbnail_image* scout;
  struct thumbnail_batch batch = thumbnail_collect(worker, &scout);
  ULONGLONG expires = worker ? worker->expires : 0;
  // A run of exact hits leaves no refinement pending. Retain the
  // direction across this run only until the last move settles.
  int toward = worker && play->controls_seek && worker->grid.hover && worker->grid.kind == 1 &&
      now - worker->last_move < THUMBNAIL_SETTLE_MS ? worker->direction : 0;
  int64_t focus = worker && (worker->focused || toward) ? worker->focus : INT64_MIN;
  LeaveCriticalSection(&play->mutex);
  thumbnail_offer_scout(worker, scout);
  if (refresh) thumbnail_refresh(play, &worker->grid);
  if (deferred) thumbnail_recover(play, deferred, index);
  uint64_t pixels = (uint64_t)play->visible.width * play->visible.height;
  bool retry = thumbnail_retry(play, worker, full, pixels, now);
#ifdef WUFFS_TEST_NO_PREVIEW_WORKER
  full = false;  // Isolate timeline coverage from playback alone.
  survey = false;
#endif
  if (!index) {
    if (worker && worker->automatic && (!full || now >= expires))
      thumbnail_stop_sample(worker);
    // A long initial scan must not keep the opening memory allowance.
    struct thumbnail_feed* feed = play->thumbnail_feed;
    if (feed && now >= feed->pressure) {
      unsigned limit = thumbnail_available();
      if (TryEnterCriticalSection(&play->mutex)) {
        feed->limit = limit;
        feed->pressure = now + 2000;
        LeaveCriticalSection(&play->mutex);
      }
    }
    if (worker && indexing && (!feed || feed->limit) && (full || pixels <= 1920 * 1080))
      thumbnail_early(play, &worker->grid);
    if (indexing && full && !retry && worker && (!feed || feed->limit))
      thumbnail_scout(play, worker, pixels, playing, now);
    thumbnail_discard(&batch);
    return;
  }
  if (!worker) play->thumbnail = worker = thumbnail_create(play);
  if (!worker) return;
  struct thumbnail_grid* grid = &worker->grid;
  unsigned previous = grid->filled;
  bool large = pixels > 1920 * 1080;
  if (worker->automatic && (!worker->plan.count || (!full && !retain) || now >= expires ||
                            (playing && worker->idle))) {
    thumbnail_stop_sample(worker);
  }
  if (!thumbnail_attach(play, grid, index, pixels, now)) {
    thumbnail_discard(&batch);
    return;
  }
  bool pending = thumbnail_drain(play, grid, index);
  // A read launched at a different width can still fill a current cell.
  thumbnail_merge(play, grid, batch);
  // Several retained cells can collide at a lower display density.
  // Memory limits total storage, occupancy limits work at this width.
  // One extra pass over still-empty cells when the movie rests. The
  // shorter active deadline or an interrupted read may have left holes.
  if (!playing && !grid->paused_pass && !worker->automatic) {
    grid->paused_pass = true;
    grid->map.cursor = 0;
  }
  struct thumbnail_key key = {.media = grid->media, .pts = play->visible.timestamp_ns,
      .max_width = THUMBNAIL_WIDTH, .max_height = THUMBNAIL_HEIGHT};
  if ((!grid->have_seed || grid->seeded != play->visible.index) &&
      grid->filled < grid->limit && grid->covered < grid->map.count) {
    grid->have_seed = true;
    grid->seeded = play->visible.index;
    int64_t first, end;
    if (video_index_frame_interval(index, play->visible.index, &first, &end) &&
        thumbnail_hole(&grid->map, thumbnail_cells(&grid->map, first, end)) < THUMBNAIL_GRID) {
      key.indexed = true;
      key.frame = play->visible.index;
      thumbnail_add(play, grid, thumbnail_snapshot_sample(key, &play->visible, index), true);
    }
  }
  if (grid->filled != previous && grid->kind != 1) thumbnail_refresh(play, grid);
  survey = survey && grid->surveys < 4 && grid->map.count > 64 && pixels > 3840 * 2160 &&
           !grid->dense && thumbnail_obu(index);
#ifdef WUFFS_VIEWER_AV1
  if (survey && video_index_program(index)) survey = false;
#endif
  // Give an already posted retry first use of the worker. Holding an
  // impossible target must not indefinitely veto every other position.
  if ((!full && !survey) || pending || retry || grid->starved || worker->active || worker->automatic ||
      (play->controls_seek && worker->failures && now - worker->failed_at < THUMBNAIL_SETTLE_MS) ||
      grid->filled >= grid->limit || grid->covered >= grid->map.count) return;
  if (grid->revisit) {
    grid->map.cursor = min(grid->map.cursor, grid->revisit - 1);
    grid->revisit = 0;
  }
  if (!grid->dense && grid->map.cursor >= 64) {
    grid->dense = true;
    grid->map.cursor = 0;
  }
  if (grid->map.cursor >= THUMBNAIL_ORDER) {
    if (grid->map.final_pass) return;
    grid->map.final_pass = true;
    grid->map.cursor = 0;
  }
  struct thumbnail_map plan = grid->map;
  plan.coarse = !grid->dense;
  thumbnail_prefer_gaps(&plan, play->visible.timestamp_ns, playing, reverse);
  plan.room = min(grid->limit - grid->filled, grid->map.count - grid->covered);
  bool streamable = grid->frames <= thumbnail_density(&plan) * plan.count;
  bool hevc = pixels <= 3840 * 2160 && thumbnail_hevc(index);
  plan.stream = !plan.coarse && plan.count > 64 && streamable &&
                (plan.room > THUMBNAIL_BATCH || hevc || plan.av1_walk);
  plan.sparse = plan.count > 64 && !streamable &&
                (plan.av1_walk || ((!large || hevc) && video_index_nal_preview(index)));
  bool long_run = plan.stream || ((hevc || plan.av1_walk) && plan.sparse && plan.final_pass);
  unsigned ceiling = long_run ? THUMBNAIL_RUN :
                     large ? (playing ? 2u : 4u) : (playing ? 8u : THUMBNAIL_BATCH);
  plan.room = min(plan.room, ceiling);
  // During a drag, spend the next dense walk on a gap near the pointer.
  // Do not interrupt a running walk or advance the ordinary sweep cursor.
  // Alternate with that sweep even if the pointer stays over a bad group.
  bool hint = !survey && play->controls_seek && focus != INT64_MIN && !grid->hinted &&
              plan.points && plan.stream && !plan.final_pass && pixels <= 3840 * 2160 &&
              (plan.av1_walk || video_index_nal_preview(index));
  if (hint) {
    unsigned slot = thumbnail_column(&plan, focus);
    // On a cache hit, spend the same borrowed walk on the first hole
    // ahead. Never walk around the ends or borrow more than one turn.
    for (unsigned i = 0; toward && i < 2 * THUMBNAIL_BATCH && slot < plan.count &&
         thumbnail_occupied(&plan, slot); ++i) {
      if (toward > 0) ++slot;
      else if (slot) --slot;
      else break;
    }
    hint = !thumbnail_occupied(&plan, slot) && !thumbnail_likely(&plan, slot);
    if (hint) key.pts = thumbnail_center(&plan, slot);
  }
  if (survey) {
    // Request one sample per quarter. Its decoder may need preroll.
    // No neighboring requests or helpers. Keep the regular cursor.
    static const unsigned quarter[] = {2, 1, 4, 3};
    key.pts = thumbnail_center(&plan, quarter[grid->surveys] * plan.count / 4 - 1);
    plan.survey = plan.coarse = true;
    plan.stream = false;
    plan.room = 1;
  } else if (!hint && !thumbnail_next(&plan, &key.pts)) {
    grid->map.cursor = THUMBNAIL_ORDER;
    return;
  }
  if (!TryEnterCriticalSection(&play->mutex)) return;
  // For a large source, require a producer actually waiting for ring
  // space. A transient near-full ring alone can be a single refill.
  if (survey) {
    if (!thumbnail_survey_lead(play, false)) {
      LeaveCriticalSection(&play->mutex);
      return;
    }
    ++grid->surveys;
  } else if (video_seek_priority_pending(play->seek_table) || (playing && (!thumbnail_headroom(play) ||
      (pixels > 3840 * 2160 && !play->finished && !play->producer_waiting) ||
      (plan.final_pass && !play->finished && play->ready < play->slots)))) {
    LeaveCriticalSection(&play->mutex);
    return;
  }
  key.indexed = false;
  grid->hinted = hint;
  plan.guided = hint;
  worker->key = key;
  worker->source_pixels = pixels;
  worker->plan = plan;
  worker->hold_until = worker->park_until = 0;
  worker->automatic = true;
  worker->idle = !playing;
  worker->completed = false;
  unsigned budget = plan.stream || plan.final_pass || plan.sparse ? THUMBNAIL_BUDGET_MS :
                    large ? (playing ? 500 : 1500) : (playing ? 180 : 800);
  worker->expires = now + budget;
  InterlockedIncrement64(&worker->serial);
  MS_TRACE(THUMB_PLAN, worker->serial, plan.cursor, plan.room,
           playing | (plan.coarse << 1) | (plan.stream << 2) | (plan.sparse << 3) |
           (plan.final_pass << 4) | (plan.survey << 5));
  SetEvent(worker->changed);
  LeaveCriticalSection(&play->mutex);
}

// The immutable grid stores no padding. Expand only the selected entry
// and reuse it while the pointer stays in its neighborhood.
static struct thumbnail_image* thumbnail_expand(struct thumbnail_grid* grid,
                                                 const struct thumbnail_cell* cell) {
  if (cell == grid->decoded) return grid->expanded;
  if (!grid->expanded)
    grid->expanded = malloc(sizeof(*grid->expanded) + THUMBNAIL_WIDTH * THUMBNAIL_HEIGHT * 4);
  if (!grid->expanded) return NULL;
  if (grid->original == grid->expanded) grid->original = NULL;
  grid->decoded = cell;
  *grid->expanded = cell->meta;
  const uint8_t* src = (const uint8_t*)(cell + 1);
  uint8_t* dst = (uint8_t*)(grid->expanded + 1);
  int pixels = cell->meta.width * cell->meta.height;
  for (int i = 0; i < pixels; ++i) {
    memcpy(dst + 4 * i, src + 3 * i, 3);
    dst[4 * i + 3] = 255;
  }
  return grid->expanded;
}

// Keep the full-quality target distinct from a nearby timestamp or a
// resized sample. Only the matching indexed frame and box can end refinement.
static struct thumbnail_image* thumbnail_nearest(struct thumbnail_worker* worker,
    struct thumbnail_key key, struct thumbnail_image* fallback) {
  struct thumbnail_grid* grid = &worker->grid;
  uint64_t distance = thumbnail_rank(key, fallback);
  struct thumbnail_image* best = NULL;
  // A missing opening picture must not hide another cache. A previous
  // resized card remains usable even if its source was just evicted.
  struct thumbnail_image* samples[] = {grid->first, grid->displayed,
      grid->resized && grid->resized->key.max_width == key.max_width &&
      grid->resized->key.max_height == key.max_height ? grid->resized : NULL};
  for (int group = 0; group < 3; ++group) {
    struct thumbnail_image** images = group == 0 ? samples :
        group == 1 ? grid->early : worker->cache;
    int count = group == 0 ? 3 : group == 1 ? THUMBNAIL_EARLY : THUMBNAIL_CACHE;
    for (int i = 0; i < count; ++i) {
      struct thumbnail_image* sample = images[i];
      uint64_t delta = thumbnail_rank(key, sample);
      if (delta >= distance) continue;
      best = sample;
      distance = delta;
    }
  }
  const struct thumbnail_cell* cell = NULL;
  if (!key.provisional && grid->media == key.media) {
    unsigned next = thumbnail_lower(grid, key.pts, 0);
    for (unsigned i = next ? next - 1 : 0; i <= next && i < grid->filled; ++i) {
      const struct thumbnail_entry* e = &grid->entries[i];
      uint64_t delta = thumbnail_rank(key, &e->cell->meta);
      if (delta > distance) continue;
      if (delta == distance && fallback && fallback->first != e->first) continue;
      cell = e->cell;
      distance = delta;
    }
    if (key.indexed) {
      // A late hover within one long frame may be nearer to the next
      // start by time, even though its own exact frame is already cached.
      int64_t first, end;
      if (video_index_frame_interval(worker->play->index, key.frame, &first, &end)) {
        unsigned i = thumbnail_lower(grid, first, key.frame);
        if (i < grid->filled && grid->entries[i].frame == key.frame)
          cell = grid->entries[i].cell;
      }
    }
  }
  if (cell) {
    struct thumbnail_image* expanded = thumbnail_expand(grid, cell);
    if (expanded) {
      best = expanded;
      if (thumbnail_compatible(key, best->key)) {
        best->sampled = cell->meta.sampled || !key.indexed || key.frame != best->key.frame;
        return best;
      }
    }
  }
  if (!best) return fallback;

  struct thumbnail_image* resized = grid->resized;
  if (best->sampled && best->key.max_width == key.max_width &&
      best->key.max_height == key.max_height &&
      (best == grid->displayed || best == resized)) return best;
  if (best == grid->original && resized && resized->key.max_width == key.max_width &&
      resized->key.max_height == key.max_height) return resized;
  int w, h;
  vp9_fit_viewport(key.max_width, key.max_height, best->width, best->height, &w, &h);
  size_t bytes = (size_t)w * h * sizeof(uint32_t);
  resized = malloc(sizeof(*resized) + bytes);
  if (!resized || !thumbnail_scale((uint32_t*)(resized + 1), w, h,
          (const uint32_t*)(best + 1), best->width, best->height)) {
    free(resized);
    return fallback;
  }
  *resized = *best;
  resized->width = w;
  resized->height = h;
  resized->key.max_width = key.max_width;
  resized->key.max_height = key.max_height;
  resized->sampled = true;
  resized->draft = false;
  free(grid->resized);
  grid->resized = resized;
  grid->original = best;
  return resized;
}

// The rail stores one frame per occupied cell. A later displayed
// picture in the same cell may be closer still. Capture only an
// improvement and only at preview size, off the playback queue lock.
static struct thumbnail_image* thumbnail_displayed(struct playback* play,
    struct thumbnail_key key, const struct video_index* index, struct thumbnail_image* hit) {
  const struct bitmap* b = &play->visible;
  struct thumbnail_grid* grid = &play->thumbnail->grid;
  if (!grid->first || grid->first->key.media != key.media || key.pts == INT64_MIN ||
      b->timestamp_ns == INT64_MIN || b->av1.skipped || b->av1.missing) return hit;
  bool known = index && b->index < PROVISIONAL_BASE;
  struct thumbnail_image current = {.key = {.media = key.media, .indexed = known,
      .provisional = !known, .frame = b->index, .pts = b->timestamp_ns,
      .max_width = key.max_width, .max_height = key.max_height}, .first = b->timestamp_ns};
  if (thumbnail_rank(key, &current) >= thumbnail_rank(key, hit)) return hit;
  struct thumbnail_image* image = thumbnail_snapshot_sample(current.key, b, known ? index : NULL);
  if (!image) return hit;
  image->sampled = true;
  if (grid->original == grid->displayed) grid->original = NULL;
  free(grid->displayed);
  grid->displayed = image;
  return image;
}

// An indexed seek and a local Cue can have the same timestamp but
// restart at different bytes. Upgrade a time-seek image only on the
// same ordinary timeline, independent restart and unique interval.
// Discard each proof after one check. No file I/O or decoder work.
static void thumbnail_adopt(struct thumbnail_worker* worker, const struct video_index* index) {
#ifdef WUFFS_VIEWER_AV1
  if (!index || video_index_program(index)) return;
  bool av1 = video_index_is_av1(index);
  if (!av1 && !video_index_nal_preview(index)) return;
  for (int i = 0; i < THUMBNAIL_CACHE && worker->cache[i]; ++i) {
    struct thumbnail_image* image = worker->cache[i];
    struct thumbnail_key* key = &image->key;
    if (!key->provisional || !key->restart) continue;
    uint64_t restart = key->restart, frame, offset;
    key->restart = 0;
    unsigned kind = key->restart_kind;
    if (image->draft || image->sampled || image->keyframe ||
        key->media != worker->play->media_generation || key->pts == INT64_MIN ||
        (av1 ? kind != VIEWER_RESTART_UNCHECKED :
             (kind != VIEWER_RESTART_IDR && kind != VIEWER_RESTART_IRAP &&
              kind != VIEWER_RESTART_FIRST_BLOCK))) continue;
    int64_t first, end;
    if (!video_index_frame_at_time(index, key->pts, &frame) ||
        !video_index_frame_interval(index, frame, &first, &end) ||
        first != image->first || key->pts < first || key->pts >= end ||
        !thumbnail_unique(index, frame, first, end) ||
        !video_index_restart_offset(index, key->pts, &offset) || offset != restart) continue;
    key->indexed = true;
    key->provisional = false;
    key->frame = frame;
    image->end = end;
    thumbnail_refine(&worker->grid, image);
  }
#else
  (void)worker;
  (void)index;
#endif
}

static bool thumbnail_sparse_avc(const struct playback* play,
                                 const struct thumbnail_worker* worker) {
  const struct thumbnail_grid* grid = &worker->grid;
  return grid->map.count > 64 && grid->frames > thumbnail_density(&grid->map) * grid->map.count &&
         worker->source_pixels > 1280 * 720 && worker->source_pixels <= 1920 * 1080 &&
         video_index_nal_preview(play->index) && video_index_fast_preview(play->index);
}

// The first hover may already have capture if button-down beat its paint.
// Keep that request immediate. Allow the usual restart and helpers only
// with headroom, after settling on later moves.
static bool thumbnail_drag_limited(const struct playback* play,
                                 const struct thumbnail_worker* worker, ULONGLONG now) {
  return play->controls_seek && ((!worker->grid.map.points && !thumbnail_sparse_avc(play, worker)) ||
      worker->source_pixels > 3840 * 2160 || !video_index_nal_preview(play->index) ||
      // Only a sequence of moves needs a settle interval. A settled
      // earlier hover can still be visible on a new button-down.
      (worker->direction && now - worker->last_move < THUMBNAIL_SETTLE_MS) ||
      (worker->playing && !thumbnail_headroom(play)));
}

static unsigned thumbnail_hover_budget(const struct playback* play,
    const struct thumbnail_worker* worker, ULONGLONG now) {
  if (thumbnail_drag_limited(play, worker, now) || play->threads < 12 || worker->failures ||
      worker->source_pixels <= 1280 * 720 ||
      (worker->playing && !thumbnail_headroom(play)) ||
      (worker->last_target && now - worker->last_target < 120)) return 1;
  if (!worker->playing && thumbnail_idle_vp9(play->index, worker->source_pixels))
    return THUMBNAIL_IDLE_THREADS;
  if (worker->source_pixels > 3840 * 2160) return 1;
  if (worker->source_pixels > 1920 * 1080)
    return thumbnail_hevc(play->index) ? (worker->playing ? 4 : THUMBNAIL_IDLE_THREADS) : 1;
  return play->threads >= 16 ? 6 : 4;
}

// Window thread. The returned view remains valid until the next request.
static const struct thumbnail_image* thumbnail_request(struct playback* play, int64_t pts,
                                                        int max_width, int max_height) {
  bool visible = play->visible.pixels || play->visible.av1.i420;
  if (max_width < 1 || max_height < 1 || (!visible && !play->thumbnail)) {
    thumbnail_cancel(play);
    return NULL;
  }
  bool seeking = !visible || play->pending_step || play->resume_wait || play->first_picture_pending ||
                 play->seek_picture_pending;
  if (!play->thumbnail && !play->pending_step) play->thumbnail = thumbnail_create(play);
  struct thumbnail_worker* worker = play->thumbnail;
  if (!worker) return NULL;
  EnterCriticalSection(&play->mutex);
  const struct video_index* index = play->index;
  struct thumbnail_key key = {.media = play->media_generation, .pts = pts,
      .max_width = min(max_width, 384), .max_height = min(max_height, 216), .provisional = !index};
  struct thumbnail_image* nearby[THUMBNAIL_NEIGHBORS];
  memcpy(nearby, worker->nearby, sizeof nearby);
  memset(worker->nearby, 0, sizeof worker->nearby);
  struct thumbnail_image* ready = worker->ready;
  bool arrived = ready != NULL;
  worker->ready = NULL;
  thumbnail_retire_failure(worker);
  struct thumbnail_image* scout;
  struct thumbnail_batch generated = thumbnail_collect(worker, &scout);
  LeaveCriticalSection(&play->mutex);
  thumbnail_offer_scout(worker, scout);
  thumbnail_merge(play, &worker->grid, generated);
  for (int i = 0; i < THUMBNAIL_NEIGHBORS; ++i) thumbnail_insert(worker, nearby[i]);
  thumbnail_insert(worker, ready);
  if (index && (arrived || !worker->grid.indexed)) thumbnail_adopt(worker, index);

  // Only this window thread releases a published index. Canonical display
  // numbers let sub-frame pointer jitter reuse both cached and pending work.
  if (pts != INT64_MIN) thumbnail_identify(&key, index, &play->visible);
  struct thumbnail_image* hit = thumbnail_find(worker, key);
  worker->grid.watch_queue = false;
  if ((!hit || hit->draft || hit->sampled) && !play->pending_step && key.indexed) {
    struct thumbnail_image* shown = thumbnail_snapshot(play, key, index);
    if (shown) {
      thumbnail_insert(worker, shown);
      hit = shown;
    }
  }
  struct thumbnail_grid* grid = &worker->grid;
  if (!hit || hit->draft || hit->sampled) hit = thumbnail_nearest(worker, key, hit);
  if (visible && (!hit || hit->draft || hit->sampled))
    hit = thumbnail_displayed(play, key, index, hit);
  bool refine = !hit || hit->draft || hit->sampled;
  if (!refine) grid->watch_queue = false;
  if (worker->failures && (!refine || !thumbnail_compatible(key, worker->failed_key) ||
                           !thumbnail_same_frame(key, worker->failed_key))) {
    worker->failures = 0;
    worker->retry = worker->readmit = false;
  }
  bool retry = worker->failures < 3 || worker->readmit;
  EnterCriticalSection(&play->mutex);
  worker->playing = !play->paused && !play->ended;
  bool same = worker->active && !(worker->playing && worker->paused_helpers) &&
              thumbnail_compatible(worker->key, key);
  bool current = same && thumbnail_same_frame(worker->key, key);
  bool retained = current || (same && pts >= worker->from && pts < worker->until);
  seeking = seeking || video_seek_priority_pending(play->seek_table);
  bool want = !seeking && pts != INT64_MIN && refine && retry && (play->index || play->seek_table);
  grid->waiting = refine && (seeking || (!index && !play->seek_table));
  grid->indexed = index != NULL;
  grid->table = play->seek_table != NULL;
  grid->identified = key.indexed;
  grid->wanted = key.frame;
  grid->seen = play->visible.index;
  grid->shown = play->visible.timestamp_ns;
  grid->posted = false;
  uint64_t pixels = (uint64_t)play->visible.width * play->visible.height;
  worker->pressure = want && (grid->starved ||
      thumbnail_pressure(play, worker->playing, pixels, retained));
  ULONGLONG now = GetTickCount64();
  // Repeatedly superseding a long exact seek can otherwise starve
  // every other preview. Keep the first request immediate. On motion
  // over an incomplete rail, let the worker finish useful background
  // pictures until the pointer settles. Repaints never extend the wait.
  bool sweep = index && grid->map.count > 64 && grid->covered < grid->map.count &&
               grid->filled < grid->limit &&
               (!grid->map.final_pass || grid->map.cursor < THUMBNAIL_ORDER || grid->revisit);
  bool moved = !grid->hover || grid->target != pts;
  bool moving = grid->hover && (worker->active || now - worker->last_move < THUMBNAIL_SETTLE_MS);
  if (moved) {
    worker->last_move = now;
    worker->direction = play->controls_seek && moving ? (pts > grid->target ? 1 : -1) : 0;
  } else if (!play->controls_seek) worker->direction = 0;
  // With only time seeks available, keep one in-flight request intact
  // during a sweep. A completed image retains its own PTS and goes
  // through nearest selection. On rest promptly request the new target.
  bool pending = worker->active && worker->key.provisional && want && !worker->pressure && !arrived;
  bool started = pending && worker->started == worker->serial;
  // There is nothing to preserve until the worker has sampled this
  // mailbox under the same lock. Keep one wake and the newest target.
  if (!index && pending && !started && same) retained = true;
  ULONGLONG beat = started ? (ULONGLONG)InterlockedCompareExchange64(&worker->progress, 0, 0) : 0;
  bool fresh = !started || now < beat || now - beat < THUMBNAIL_STALL_MS;
  bool finish = !index && pending && same && !retained && fresh && (moved || now < worker->settle);
  // The index can arrive during an otherwise successful read. Give
  // only the same target a chance to finish. Recheck even when paused.
  bool carry = index && started && fresh && worker->key.media == key.media &&
      worker->key.max_width == key.max_width && worker->key.max_height == key.max_height &&
      worker->key.pts == pts;
  if (carry) {
    worker->settle = beat + THUMBNAIL_STALL_MS;
  } else if (finish) {
    if (moved) worker->settle = now + THUMBNAIL_SETTLE_MS;
  } else if (!sweep || !want || retained || worker->pressure) worker->settle = 0;
  else if (moved && moving) worker->settle = now + THUMBNAIL_SETTLE_MS;
  else if (now >= worker->settle) worker->settle = 0;
  worker->focused = !carry && sweep && worker->settle != 0;
  worker->focus = pts;
  if (want && !worker->pressure && !worker->settle && !carry) {
    if (worker->automatic) {
      LeaveCriticalSection(&play->mutex);
      thumbnail_stop_sample(worker);
      EnterCriticalSection(&play->mutex);
    }
    worker->retry = false;
    if (!retained) {
      thumbnail_withdraw_locked(worker);
      worker->background = worker->readmit;
      worker->from = worker->until = 0;
      worker->source_pixels = pixels;
      worker->hover_threads = thumbnail_hover_budget(play, worker, now);
      if (key.indexed && (video_index_nal_preview(index) || thumbnail_obu(index))) {
        worker->plan = grid->map;
        // A captured pointer gets the extra guide read only with a
        // helper budget. Retry failures with the target alone.
        if (worker->failures || (play->controls_seek && worker->hover_threads == 1) ||
            (!worker->plan.points && video_index_fast_preview(index) &&
             (worker->hover_threads == 1 || !thumbnail_sparse_avc(play, worker))))
          worker->plan.count = 0;
        worker->plan.room = grid->filled < grid->limit ?
            min(grid->limit - grid->filled, grid->map.count - grid->covered) : 0;
      }
      worker->paused_helpers = worker->hover_threads == THUMBNAIL_IDLE_THREADS;
      worker->last_target = now;
      worker->have_draft = hit && hit->draft;
      worker->active = true;
      worker->warming = false;
      SetEvent(worker->changed);
    }
    worker->key = key;
  } else if (!finish && !carry && worker->active &&
             !(current && worker->warming && !worker->playing && !seeking)) {
    thumbnail_withdraw_locked(worker);
  }
  LeaveCriticalSection(&play->mutex);
  int kind = !hit ? 0 : hit->draft ? 2 : hit->sampled ? 3 : 1;
  int64_t source = hit ? hit->first : -1;
  if (!grid->hover || grid->kind != kind || grid->target != pts || grid->source != source) {
    MS_TRACE(THUMB_HOVER, pts, source, kind, grid->covered);
    present_note('H', key.media, pts, hit && hit->key.indexed ? (int64_t)hit->key.frame : -1,
                 source, kind, grid->covered);
    grid->hover = true;
    grid->kind = kind;
    grid->target = pts;
    grid->source = source;
  }
  return hit;
}

static void thumbnail_draw(HDC canvas, const struct thumbnail_image* image, RECT box) {
  if (!image || box.right - box.left != image->width || box.bottom - box.top != image->height)
    return;
  BITMAPINFO dib = {0};
  dib.bmiHeader.biSize = sizeof(dib.bmiHeader);
  dib.bmiHeader.biWidth = image->width;
  dib.bmiHeader.biHeight = -image->height;
  dib.bmiHeader.biPlanes = 1;
  dib.bmiHeader.biBitCount = 32;
  SetDIBitsToDevice(canvas, box.left, box.top, image->width, image->height, 0, 0, 0,
                    image->height, image + 1, &dib, DIB_RGB_COLORS);
}

static void thumbnail_close(struct playback* play) {
  struct thumbnail_worker* worker = play->thumbnail;
  if (!worker) {
    thumbnail_end(play);
    return;
  }
  EnterCriticalSection(&play->mutex);
  worker->closing = true;
  InterlockedIncrement64(&worker->serial);
  thumbnail_abort_locked(worker);
  LeaveCriticalSection(&play->mutex);
  SetEvent(worker->changed);
  WaitForSingleObject(worker->thread, INFINITE);
  if (worker->cancel_read) {
    WaitForThreadpoolWorkCallbacks(worker->cancel_read, FALSE);
    CloseThreadpoolWork(worker->cancel_read);
    worker->cancel_read = NULL;
  }
  thumbnail_reset(play);
  CloseHandle(worker->thread);
  CloseHandle(worker->changed);
  free(worker);
  play->thumbnail = NULL;
}
