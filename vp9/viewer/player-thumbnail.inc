// One speculative transport, independent of the playback decoder and audio.
// The UI can also take a small copy of an already decoded picture.
enum {
  THUMBNAIL_READY = WM_APP + 47,
  THUMBNAIL_DELAY_MS = 40,
  THUMBNAIL_BUDGET_MS = 5000,
  THUMBNAIL_REFINE_MS = 60000,
  THUMBNAIL_CACHE = 32,  // 2.54 MiB at 192x108, 10.13 MiB at the DPI cap.
  THUMBNAIL_NEIGHBORS = 3,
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
};

struct thumbnail_image {
  struct thumbnail_key key;
  int width, height;
  bool draft;  // True only for a labeled keyframe while the target is pending.
  int64_t first, end;
  bool keyframe;  // Can stand in for the group [first,end) while labeled.
  bool sampled;   // Nearby timeline image, displayed with its true time.
  // Followed by width * height opaque BGRA pixels in top-down order.
};

// A snapshot for one background read. No grid pointers cross threads.
struct thumbnail_map {
  unsigned count;
  int64_t start;
  uint64_t span;
  uint64_t occupied[THUMBNAIL_GRID / 64];
  bool coarse, final_pass;
};

struct thumbnail_cell {
  struct thumbnail_image meta;
  // Followed by width * height packed BGR triples. Alpha is always 255.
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
  const struct thumbnail_cell* decoded;
  struct thumbnail_image* expanded;
  struct thumbnail_image* resized;
  const struct thumbnail_image* original;
  unsigned filled, allocated, covered, cursor, limit, rail;
  int reported;  // Last progress update on the window thread.
  uint64_t frames;
  ULONGLONG poll, seed, due, started, expires, pressure, measure;
  LONG media;
  bool hover, paused_pass, dense;
  int kind;
  int64_t target, source;
};

struct thumbnail_worker {
  struct playback* play;
  HANDLE thread, changed;
  volatile LONG64 serial;
  LONG64 failed_serial;
  // Mailboxes protected by play->mutex. No I/O or decoding under the lock.
  struct thumbnail_key key;
  uint64_t source_pixels;
  bool active, closing, have_draft, playing, warming;
  int64_t from, until;  // Unconsumed part of the current group, or empty.
  struct thumbnail_image* ready;
  struct thumbnail_image* nearby[THUMBNAIL_NEIGHBORS];
  bool automatic, completed, idle, skipped;
  struct thumbnail_map plan;
  ULONGLONG expires, finished_at;
  struct thumbnail_image* generated;
  // Only the window thread owns cache entries, including during GDI calls.
  struct thumbnail_image* cache[THUMBNAIL_CACHE];
  struct thumbnail_grid grid;
  // Window thread only. Keep the failed target apart from worker->key
  // so an automatic job can run during a held hover's retry delay.
  struct thumbnail_key failed_key;
  unsigned failures;
  ULONGLONG retry_at;
};

struct thumbnail_job {
  struct thumbnail_worker* worker;
  LONG64 serial;
  struct thumbnail_key key;
  ULONGLONG deadline;
  uint64_t frame;
  int64_t timestamp;
  struct thumbnail_image* image;
  struct bitmap scratch;
  struct viewer_seek_info info;
  struct video_index* index;
  uint64_t anchor, next;
  int64_t first, end;
  bool progressive, have_draft, following;
  unsigned neighbors;
  bool automatic, idle, skipped, sent_exact;
  struct thumbnail_map plan;
};

static unsigned thumbnail_slot(const struct thumbnail_map* map, int64_t pts) {
  // The range check also handles PTS values below the first presentation.
  uint64_t offset = (uint64_t)pts - (uint64_t)map->start;
  if (!map->count || offset >= map->span) return THUMBNAIL_GRID;
  if (map->span <= UINT64_MAX / map->count) return (unsigned)(offset * map->count / map->span);
  return min(map->count - 1, (unsigned)(offset / (map->span / map->count)));
}

static bool thumbnail_occupied(const struct thumbnail_map* map, unsigned slot) {
  return slot >= map->count || (map->occupied[slot / 64] & (UINT64_C(1) << (slot % 64)));
}

// Place a picture by the middle of its display interval. A millisecond
// timebase can round a frame start just below the intended cell boundary.
static unsigned thumbnail_frame_slot(const struct thumbnail_map* map, int64_t first, int64_t end) {
  if (end > first) first += (int64_t)(((uint64_t)end - (uint64_t)first) / 2);
  return thumbnail_slot(map, first);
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

// Transfer the only mailbox slot. An exact image may overtake an unread
// draft. A superseded or cancelled job cannot publish either one.
static void thumbnail_publish(struct thumbnail_job* job) {
  struct thumbnail_worker* worker = job->worker;
  struct playback* play = worker->play;
  struct thumbnail_image* discard = job->image;
  EnterCriticalSection(&play->mutex);
  bool current = thumbnail_live(job);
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
        // Yield bandwidth between full-size pictures when playing short
        // of the normal priming level. Never wait for a full FIFO.
        if (yield) Sleep(8);
        return thumbnail_live(job);
      }
    } else if (!video_index_frame_at_time(job->index, job->key.pts, &job->frame) ||
               job->frame != f->index) return false;
  } else if (job->key.provisional) {
    // The transport renumbers its proven, time-selected picture to zero.
    // Never use an unverified restart, even as a temporary preview.
    if (!job->info.proven || f->index) return false;
  } else if (f->index != job->frame || f->timestamp_ns != job->timestamp) return false;
  if (!job->following && !job->progressive) first = f->timestamp_ns;
  if (job->automatic) end = job->end;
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
  int w, h;
  vp9_fit_viewport(job->key.max_width, job->key.max_height,
      f->render_width ? f->render_width : f->width,
      f->render_height ? f->render_height : f->height, &w, &h);

  // Use the ordinary SDR display path, including orientation, HDR tone mapping
  // and sparse conversion. Only the small fitted view survives the callback.
  struct bitmap* b = &job->scratch;
  bool ok;
#ifdef VIEWER_HAS_AV1
  ok = f->depth ? av1_convert_single(b, f, w, h) : vp9_preview_i420(b, f, w, h);
#else
  ok = vp9_bitmap_convert(b, f);
#endif
  if (ok && thumbnail_live(job)) {
    size_t bytes = (size_t)w * h * sizeof(uint32_t);
    struct thumbnail_image* image = malloc(sizeof(*image) + bytes);
    if (image) {
      uint32_t* pixels = (uint32_t*)(image + 1);
      if (b->width == (unsigned)w && b->height == (unsigned)h) memcpy(pixels, b->pixels, bytes);
      else ok = vp9_scale_bgra(pixels, w, h, b->pixels, (int)b->width, (int)b->height);
      if (ok) {
        *image = (struct thumbnail_image){key, w, h, draft, first, end, draft, false};
        job->image = image;
      } else {
        free(image);
      }
    }
  }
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
  if (job->image && job->key.indexed && !job->progressive && !job->automatic &&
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
      ULONGLONG until = GetTickCount64() + THUMBNAIL_DELAY_MS;
      if (job->deadline > until) job->deadline = until;
      job->next = f->index + 1;
      return thumbnail_live(job);
    }
  }
  return false;
}

// Only linear AV1 indexes guarantee nondecreasing display times here.
// Avoid navigating across ordered cuts, or paying to decode an earlier
// group when the requested picture has its own restart.
static void thumbnail_plan(struct thumbnail_job* job, uint64_t source_pixels) {
  struct video_index* index = job->index;
  if (!job->frame || !video_index_is_av1(index)) return;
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
  job->progressive = true;
  job->anchor = job->next = key;
  job->deadline = GetTickCount64() + THUMBNAIL_REFINE_MS;
  struct thumbnail_worker* worker = job->worker;
  EnterCriticalSection(&worker->play->mutex);
  if (thumbnail_live(job)) {
    worker->from = job->first;
    worker->until = job->end;
  }
  LeaveCriticalSection(&worker->play->mutex);
}

// Avoid long chains of inter pictures for speculative samples. On large
// sources take just an indexed restart and mark its real location occupied.
// The frame requested by a hover is always decoded separately if necessary.
static bool thumbnail_plan_sample(struct thumbnail_job* job, uint64_t pixels) {
  // One last idle-only pass through 1080p can try the actual indexed
  // picture beyond the normal chain limit. Keep the same time budget.
  if (job->frame && !(job->idle && job->plan.final_pass && pixels <= 1920 * 1080)) {
    uint64_t anchor = 0;
    if (!video_index_adjacent_keyframe(job->index, job->frame + 1, false, &anchor) &&
        !video_index_adjacent_keyframe(job->index, job->frame, false, &anchor)) anchor = 0;
    if (anchor > job->frame) return false;
    // Cover widely separated restart points first. Then permit short
    // chains for progressively finer cells, within the same time budget.
    unsigned allowance = pixels > 3840 * 2160 ? (job->idle ? 3 : 0) :
                         pixels > 1920 * 1080 ? (job->idle ? 8 : 0) :
                         pixels > 1280 * 720 ? (job->idle ? 80 : 24) : (job->idle ? 192 : 64);
    if (job->plan.coarse || job->frame - anchor > allowance) job->frame = anchor;
  }
  if (!video_index_frame_interval(job->index, job->frame, &job->timestamp, &job->end)) return false;
  if (thumbnail_occupied(&job->plan, thumbnail_frame_slot(&job->plan, job->timestamp, job->end))) {
    job->skipped = true;
    return false;
  }
  job->key.pts = job->timestamp;
  return true;
}

static void thumbnail_decode(struct thumbnail_job* job, struct video_seek_table* table,
                             const wchar_t* path, uint64_t source_pixels) {
  // Leave headroom for the main decoder. A second 8K decoder can have a
  // substantial reference set even though the retained image is tiny.
  MEMORYSTATUSEX memory = {.dwLength = sizeof(memory)};
  uint64_t reserve = 256 * 1024 * 1024 + source_pixels * 64;
  if (!GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < reserve ||
      memory.ullAvailPageFile < reserve) return;
  struct video_index* index = job->index;
  if (index) {
    int64_t end;
    if (!video_index_frame_at_time(index, job->key.pts, &job->frame) ||
        !video_index_frame_interval(index, job->frame, &job->timestamp, &end) ||
        !thumbnail_live(job)) return;
    if (job->automatic && !thumbnail_plan_sample(job, source_pixels)) return;
    job->key.indexed = true;
    job->key.frame = job->frame;
    if (!job->automatic) thumbnail_plan(job, source_pixels);
  }
  if (!thumbnail_live(job)) return;
  FILE* file;
#ifdef WUFFS_VIEWER_AV1
  struct matroska_roster* roster = video_index_roster(index);
  if (roster) file = matroska_roster_open(roster, 0);
  else
#endif
    file = vp9_open_source(path);
  if (file) {
    const char* detail = NULL;
    if (thumbnail_live(job)) {
      if (index)
        video_webm_remember(file, 1, index, job->progressive ? job->anchor : job->frame,
                            NULL, thumbnail_capture, thumbnail_live, job, &detail);
      else
        video_seek_time(file, 1, table, job->key.pts, 0, &job->info,
                        thumbnail_capture, thumbnail_live, job, &detail);
    }
    fclose(file);
  }
}

static unsigned __stdcall thumbnail_thread(void* opaque) {
  struct thumbnail_worker* worker = opaque;
  struct playback* play = worker->play;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
  wchar_t path[MAX_MEDIA_PATH];
  DWORD timeout = INFINITE;
  ULONGLONG due = 0;
  for (;;) {
    DWORD status = WaitForSingleObject(worker->changed, timeout);
    EnterCriticalSection(&play->mutex);
    if (status == WAIT_FAILED || worker->closing || !running(play)) {
      LeaveCriticalSection(&play->mutex);
      return 0;
    }
    // Sample the latest request at the end of a short coalescing window.
    // Resetting that window on every mouse move can starve it forever.
    ULONGLONG now = GetTickCount64();
    if (!due && !worker->automatic) {
      bool priming = worker->playing && !play->finished && play->ready < play->prime_count;
      bool large = worker->source_pixels >= 3840 * 2160;
      due = now + (priming || (large && worker->playing && worker->have_draft)
          ? 3 * THUMBNAIL_DELAY_MS : large && worker->playing ? THUMBNAIL_DELAY_MS : 12);
    }
    if (now < due) {
      timeout = (DWORD)(due - now);
      LeaveCriticalSection(&play->mutex);
      continue;
    }
    due = 0;
    timeout = INFINITE;
    ResetEvent(worker->changed);  // Consume any changes already in the mailbox.
    if ((!worker->active && !worker->automatic) || (!play->index && !play->seek_table) ||
        (worker->automatic && (!play->index || worker->completed)) ||
        worker->key.media != play->media_generation) {
      LeaveCriticalSection(&play->mutex);
      continue;
    }
    worker->key.provisional = !play->index;
    struct thumbnail_job job = {.worker = worker, .serial = worker->serial, .key = worker->key,
                                .deadline = now + THUMBNAIL_BUDGET_MS, .index = play->index,
                                .have_draft = worker->have_draft, .automatic = worker->automatic};
    if (job.automatic) {
      job.plan = worker->plan;
      job.deadline = worker->expires;
      job.idle = worker->idle;
    }
    uint64_t source_pixels = worker->source_pixels;
    struct video_seek_table* table = job.index ? NULL : play->seek_table;
    video_index_retain(job.index);
    video_seek_retain(table);
    wmemcpy(path, play->path, wcslen(play->path) + 1);
    LeaveCriticalSection(&play->mutex);

    // Windows background mode lowers I/O priority as well as CPU priority.
    // Foreground hover requests keep the normal preview priority.
    int64_t initial = job.key.pts;
    present_note('t', job.key.media, job.serial, initial, job.automatic, source_pixels, 0);
    bool lowered = job.automatic && SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    thumbnail_decode(&job, table, path, source_pixels);
    video_index_release(job.index);
    video_seek_release(table);
    free(job.scratch.pixels);
    if (lowered) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    present_note('x', job.key.media, job.serial, initial, job.automatic, source_pixels, job.image != NULL);
    EnterCriticalSection(&play->mutex);
    if (job.automatic) {
      if (worker->serial == job.serial) {
        worker->finished_at = GetTickCount64();
        worker->completed = true;
        worker->skipped = job.skipped;
        if (thumbnail_live(&job)) {
          worker->generated = job.image;
          job.image = NULL;
        }
      }
      LeaveCriticalSection(&play->mutex);
      free(job.image);
      continue;
    }
    if (worker->serial == job.serial) {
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
      if (worker->serial == job.serial && thumbnail_same_frame(worker->key, job.key))
        worker->failed_serial = job.serial;
      LeaveCriticalSection(&play->mutex);
    }
  }
}

static struct thumbnail_worker* thumbnail_create(struct playback* play) {
  struct thumbnail_worker* worker = calloc(1, sizeof(*worker));
  if (!worker) return NULL;
  worker->play = play;
  worker->changed = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (worker->changed) {
    worker->thread = (HANDLE)_beginthreadex(NULL, 0, thumbnail_thread, worker, 0, NULL);
    if (worker->thread) return worker;
    CloseHandle(worker->changed);
  }
  free(worker);
  return NULL;
}

static void thumbnail_cancel(struct playback* play) {
  struct thumbnail_worker* worker = play->thumbnail;
  if (worker && worker->grid.hover) {
    present_note('C', play->media_generation, 0, 0, 0, 0, 0);
    worker->grid.hover = false;
    worker->failures = 0;
    worker->retry_at = 0;
  }
  // Only the window thread writes active. Avoid the lock on normal paints.
  if (!worker || !worker->active) return;
  EnterCriticalSection(&play->mutex);
  worker->active = false;
  InterlockedIncrement64(&worker->serial);
  LeaveCriticalSection(&play->mutex);
  // A seek or media change also withdraws a blocked speculative read.
  // The worker has its own file handle. No wait on the window thread.
  CancelSynchronousIo(worker->thread);
}

// A seek or real request has precedence over background I/O. Ordinary
// paints which merely lack a hovered control must leave generation alone.
static void thumbnail_stop_sample(struct thumbnail_worker* worker) {
  if (!worker->automatic) return;
  EnterCriticalSection(&worker->play->mutex);
  worker->automatic = false;
  InterlockedIncrement64(&worker->serial);
  struct thumbnail_image* old = worker->generated;
  worker->generated = NULL;
  LeaveCriticalSection(&worker->play->mutex);
  CancelSynchronousIo(worker->thread);
  free(old);
}

static void thumbnail_interrupt(struct playback* play) {
  thumbnail_cancel(play);
  if (!play->thumbnail) return;
  struct thumbnail_worker* worker = play->thumbnail;
  thumbnail_stop_sample(worker);
  worker->grid.due = GetTickCount64() + 500;
}

static void thumbnail_reset(struct playback* play) {
  struct thumbnail_worker* worker = play->thumbnail;
  if (!worker) return;
  thumbnail_interrupt(play);
  // An obsolete job cannot publish after cancellation. Clear images even
  // when the next file is audio-only and never requests another preview.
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
static void thumbnail_retire_failure(struct thumbnail_worker* worker, ULONGLONG now) {
  if (!worker || !worker->failed_serial) return;
  if (worker->active && worker->serial == worker->failed_serial) {
    worker->active = false;
    worker->failed_key = worker->key;
    ++worker->failures;
    worker->retry_at = worker->failures == 1 ? now + 1000 :
                       worker->failures == 2 ? now + 4000 : 0;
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

static void thumbnail_insert(struct thumbnail_worker* worker, struct thumbnail_image* image) {
  if (!image) return;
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
  if (visible->av1.i420 || video_index_is_av1(index) ||
      (video_index_timing(index, &timing) && timing.count <= 8192))
    key->indexed = video_index_frame_at_time(index, key->pts, &key->frame);
}

// Visible and history are owned by the UI. For a ready slot, complete
// this bounded conversion under the queue lock: no borrowed plane or
// descriptor survives its owning slot. Only small SDR pixels escape.
static struct thumbnail_image* thumbnail_copy(struct thumbnail_key key, const struct bitmap* b,
                                               const struct video_index* index) {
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
  if (b->av1.i420) {
#ifdef VIEWER_HAS_AV1
    const struct vp9_play_frame* f = &b->av1;
    if (!f->depth || f->missing || f->skipped || f->index != b->index ||
        f->timestamp_ns != first || f->width != sw || f->height != sh) return NULL;
    if (bgra && !b->view_hdr10 && vp9_view_fits(b, b->view_width, b->view_height, w, h) &&
        b->view_offset <= b->capacity &&
        (size_t)b->view_width * b->view_height <= b->capacity - b->view_offset) {
      bgra += b->view_offset;
      sw = b->view_width;
      sh = b->view_height;
    } else {
      // Never re-filter a smaller display view or do full-frame/HDR work
      // on the UI. Allow only the direct single-threaded small SDR path.
      uint32_t vw, vh;
      av1_view_size(f, w, h, &vw, &vh);
      if (hdr_frame_converts(f) || vw != (unsigned)w || vh != (unsigned)h) return NULL;
      bgra = NULL;
    }
#else
    return NULL;
#endif
  } else if (!bgra || (size_t)sw * sh > b->capacity) return NULL;
  struct thumbnail_image* image = malloc(sizeof(*image) + count * sizeof(uint32_t));
  if (!image) return NULL;
  uint32_t* pixels = (uint32_t*)(image + 1);
  bool ok;
#ifdef VIEWER_HAS_AV1
  if (!bgra) {
    struct bitmap out = {.pixels = pixels, .capacity = count};
    ok = av1_convert_single(&out, &b->av1, w, h);
  } else
#endif
    ok = vp9_scale_bgra(pixels, w, h, bgra, sw, sh);
  if (!ok) {
    free(image);
    return NULL;
  }
  *image = (struct thumbnail_image){key, w, h, false, first, end, false, false};
  return image;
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
  struct thumbnail_image* image = thumbnail_copy(key, b, NULL);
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
      av1_view_size(&b->av1, w, h, &vw, &vh);
      if ((uint64_t)vw * vh > 8u * THUMBNAIL_WIDTH * THUMBNAIL_HEIGHT ||
          !av1_convert_single(&sdr, &b->av1, w, h)) {
        free(sdr.pixels);
        return;
      }
      view = &sdr;
    }
#else
    if (hdr10 || !view) return;
#endif
    image = malloc(sizeof(*image) + (size_t)w * h * 4);
    if (!image || !vp9_scale_bgra((uint32_t*)(image + 1), w, h,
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

static struct thumbnail_image* thumbnail_snapshot(struct playback* play, struct thumbnail_key key,
                                                   const struct video_index* index) {
  if (play->visible.index == key.frame) return thumbnail_copy(key, &play->visible, index);
  for (unsigned i = 0; i < play->cached; ++i) {
    if (play->history[i].index == key.frame) return thumbnail_copy(key, &play->history[i], index);
  }
  struct thumbnail_image* image = NULL;
  EnterCriticalSection(&play->mutex);
  for (unsigned i = 0; i < play->ready; ++i) {
    const struct bitmap* ready = &play->queue[(play->first + i) % play->slots];
    if (ready->index == key.frame) {
      image = thumbnail_copy(key, ready, index);
      break;
    }
  }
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

static void thumbnail_mark(struct thumbnail_grid* grid, unsigned slot) {
  if (thumbnail_occupied(&grid->map, slot)) return;
  grid->map.occupied[slot / 64] |= UINT64_C(1) << (slot % 64);
  ++grid->covered;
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
  if (grid->map.count != count) {
    grid->map.count = count;
    grid->covered = grid->cursor = 0;
    grid->map.final_pass = false;
    grid->dense = count <= 64 || grid->filled >= 64;
    memset(grid->map.occupied, 0, sizeof grid->map.occupied);
    for (unsigned i = 0; i < grid->filled; ++i) {
      const struct thumbnail_entry* e = &grid->entries[i];
      thumbnail_mark(grid, thumbnail_frame_slot(&grid->map, e->first, e->end));
    }
  }
  present_note('g', grid->media, rail, count, grid->filled, grid->covered, grid->limit);
}

static void thumbnail_add(struct thumbnail_grid* grid, struct thumbnail_image* image, bool seed) {
  if (!image) return;
  unsigned slot = thumbnail_frame_slot(&grid->map, image->first, image->end);
  if (image->key.media != grid->media || !image->key.indexed ||
      grid->filled >= grid->limit || grid->covered >= grid->map.count ||
      image->width > THUMBNAIL_WIDTH ||
      image->height > THUMBNAIL_HEIGHT ||
      thumbnail_occupied(&grid->map, slot)) {
    free(image);
    return;
  }
  if (grid->filled == grid->allocated) {
    unsigned capacity = grid->allocated ? 2 * grid->allocated : 32;
    struct thumbnail_entry* next = realloc(grid->entries, capacity * sizeof(*next));
    if (!next) {
      free(image);
      return;
    }
    grid->entries = next;
    grid->allocated = capacity;
  }
  size_t pixels = (size_t)image->width * image->height;
  struct thumbnail_cell* cell = malloc(sizeof(*cell) + 3 * pixels);
  if (!cell) {
    free(image);
    return;
  }
  cell->meta = *image;
  const uint8_t* src = (const uint8_t*)(image + 1);
  uint8_t* dst = (uint8_t*)(cell + 1);
  for (size_t i = 0; i < pixels; ++i) memcpy(dst + 3 * i, src + 4 * i, 3);
  unsigned i = thumbnail_lower(grid, image->first, image->key.frame);
  memmove(grid->entries + i + 1, grid->entries + i, (grid->filled - i) * sizeof(*grid->entries));
  grid->entries[i] = (struct thumbnail_entry){image->first, image->end, image->key.frame, cell};
  thumbnail_mark(grid, slot);
  ++grid->filled;
  int count = (int)grid->map.count;
  present_note('U', grid->media, slot, seed ? -count : count, image->key.frame,
               image->first, grid->covered);
  free(image);
}

// Visit midpoints in bit-reversed order. Each pass halves the spacing
// throughout the movie before the next, finer pass starts. Try each
// location once per pass. Duplicate starts or sparse keyframes can leave gaps.
static bool thumbnail_next(struct thumbnail_grid* grid, int64_t* pts) {
  const struct thumbnail_map* map = &grid->map;
  unsigned extent = 1;
  while (extent < map->count) extent *= 2;
  while (grid->cursor < extent) {
    unsigned n = grid->cursor++, code = 0;
    for (unsigned bit = 1; bit < extent; bit <<= 1)
      code = 2 * code + ((n & bit) != 0);
    unsigned slot = code;
    if (thumbnail_occupied(map, slot)) continue;
    uint64_t twice = 2 * map->count, center = 2 * slot + 1;
    uint64_t offset = map->span / twice * center + (map->span % twice) * center / twice;
    *pts = map->start + (int64_t)offset;
    return true;
  }
  return false;
}

// Window thread under the lock. A hover can arrive between completion
// and the next maintenance tick. Transfer that result before consulting
// the grid, so it can already prevent another read.
static struct thumbnail_image* thumbnail_collect(struct thumbnail_worker* worker,
                                                   ULONGLONG now, bool playing) {
  if (!worker || !worker->automatic || !worker->completed) return NULL;
  struct thumbnail_image* image = worker->generated;
  worker->generated = NULL;
  worker->automatic = false;
  // Include blocked reads and reconstruction in the duty cycle. A slow
  // or failed sample reduces the rate of subsequent disk reads.
  struct thumbnail_grid* grid = &worker->grid;
  bool large = worker->source_pixels > 1920 * 1080;
  // During idle refinement the 20 ms polling interval can exceed the
  // actual read + decode cost. Do not penalize that wait a second time.
  // Leave the active playback and high-resolution limits unchanged.
  bool idle = worker->idle && !playing && !large && image;
  ULONGLONG cost = (idle ? worker->finished_at : now) - grid->started;
  unsigned cooldown = large ? (playing ? 1800 : 400) : (playing ? 180 : idle ? 20 : 50);
  if (!image) cooldown = max(cooldown, 1000u);
  grid->due = now + max(cooldown, cost * (playing ? 7 : 2));
  if (worker->skipped) grid->due = now;  // A covered restart required no read.
  return image;
}

// Defined alongside the control geometry, including the hidden fullscreen strip.
static unsigned thumbnail_rail_width(struct playback* play);

// Window thread, after presentation. No file I/O, decoder calls, waits
// for queue space or frame-sized copies. Skip this tick if the lock is busy.
static void thumbnail_maintain(struct playback* play) {
  struct thumbnail_worker* worker = play->thumbnail;
  if (play->pending_step || play->resume_wait || play->controls_seek ||
      (!play->visible.pixels && !play->visible.av1.i420)) {
    if (worker && worker->automatic) thumbnail_interrupt(play);
    return;
  }
  ULONGLONG now = GetTickCount64();
  if (worker && now < worker->grid.poll) return;
  if (!TryEnterCriticalSection(&play->mutex)) return;
  const struct video_index* index = play->index;
  bool playing = !play->paused && !play->ended;
  bool full = !playing || play->finished ||
              (play->slots && play->ready >= play->prime_count && play->ready + 1 >= play->slots);
  thumbnail_retire_failure(worker, now);
  struct thumbnail_image* image = thumbnail_collect(worker, now, playing);
  LeaveCriticalSection(&play->mutex);
  if (worker && worker->retry_at && now >= worker->retry_at && worker->grid.hover) {
    if (PostMessageW(play->window, THUMBNAIL_READY, 0, 0)) worker->retry_at = 0;
  }
  if (!index) {
    free(image);
    return;
  }
  if (!worker) play->thumbnail = worker = thumbnail_create(play);
  if (!worker) return;
  struct thumbnail_grid* grid = &worker->grid;
  grid->poll = now + (playing ? 40 : 20);
  unsigned previous = grid->filled;
  uint64_t pixels = (uint64_t)play->visible.width * play->visible.height;
  bool large = pixels > 1920 * 1080;
  if (worker->automatic && (!full || now >= grid->expires || (playing && worker->idle))) {
    thumbnail_stop_sample(worker);
    grid->due = now + (now >= grid->expires ? 5000 : large ? 1800 : 1000);
  }
  if (!grid->frames) {
    struct vp9_video_timing timing;
    if (!video_index_timing(index, &timing) || !timing.count ||
        timing.end_pts_ns <= timing.first_pts_ns) {
      free(image);
      return;
    }
    uint64_t span = (uint64_t)timing.end_pts_ns - (uint64_t)timing.first_pts_ns;
    if (span > INT64_MAX) {
      free(image);
      return;
    }
    grid->frames = timing.count;
    grid->map = (struct thumbnail_map){.start = timing.first_pts_ns, .span = span};
    grid->media = play->media_generation;
    grid->due = now;
  }
  if (grid->media != play->media_generation) {
    free(image);
    return;
  }
  // Never reserve pixel storage up front. Recheck both physical RAM and
  // commit headroom. Cap growth at 1/32 of free memory, keeping 512 MiB
  // clear and retaining existing cells when playback itself uses more.
  if (now >= grid->pressure) {
    MEMORYSTATUSEX memory = {.dwLength = sizeof(memory)};
    uint64_t free_bytes = GlobalMemoryStatusEx(&memory)
        ? min(memory.ullAvailPhys, memory.ullAvailPageFile) : 0;
    grid->limit = thumbnail_budget(free_bytes);
    grid->pressure = now + 2000;
  }
  if (now >= grid->measure) {
    bool first = !grid->rail;
    thumbnail_resize(grid, thumbnail_rail_width(play));
    grid->measure = now + 100;
    if (first && grid->rail) {
      present_note('I', grid->media, grid->map.count, grid->map.start,
                   grid->map.start + (int64_t)grid->map.span, grid->frames, grid->rail);
      if (grid->hover) PostMessageW(play->window, THUMBNAIL_READY, 0, 0);
    }
  }
  // A read launched at a different width can still fill a current cell.
  thumbnail_add(grid, image, false);
  // Several retained cells can collide at a lower display density.
  // Memory limits total storage, occupancy limits work at this width.
  // One extra pass over still-empty cells when the movie rests. The
  // shorter active deadline or an interrupted read may have left holes.
  if (!playing && !grid->paused_pass) {
    grid->paused_pass = true;
    grid->cursor = 0;
  }
  struct thumbnail_key key = {.media = grid->media, .pts = play->visible.timestamp_ns,
      .max_width = THUMBNAIL_WIDTH, .max_height = THUMBNAIL_HEIGHT};
  if (now >= grid->seed && grid->filled < grid->limit && grid->covered < grid->map.count) {
    grid->seed = now + (large || !full ? 500 : 100);
    int64_t first, end;
    if (video_index_frame_interval(index, play->visible.index, &first, &end) &&
        !thumbnail_occupied(&grid->map, thumbnail_frame_slot(&grid->map, first, end))) {
      key.indexed = true;
      key.frame = play->visible.index;
      thumbnail_add(grid, thumbnail_copy(key, &play->visible, index), true);
    }
  }
  if (grid->filled != previous && grid->hover && grid->kind != 1)
    PostMessageW(play->window, THUMBNAIL_READY, 0, 0);
  if (!full || worker->active || worker->automatic || now < grid->due ||
      grid->filled >= grid->limit || grid->covered >= grid->map.count) return;
  if (!grid->dense && grid->cursor >= 64) {
    grid->dense = true;
    grid->cursor = 0;
  }
  if (grid->map.final_pass && (playing || large)) return;
  if (grid->cursor >= THUMBNAIL_ORDER) {
    if (playing || large || grid->map.final_pass) return;
    grid->map.final_pass = true;
    grid->cursor = 0;
  }
  if (!thumbnail_next(grid, &key.pts)) {
    grid->cursor = THUMBNAIL_ORDER;
    return;
  }
  if (!TryEnterCriticalSection(&play->mutex)) {
    --grid->cursor;  // Retry just this candidate.
    return;
  }
  key.indexed = false;
  worker->key = key;
  worker->source_pixels = pixels;
  worker->plan = grid->map;
  worker->plan.coarse = !grid->dense;
  worker->automatic = true;
  worker->idle = !playing;
  worker->completed = false;
  grid->started = now;
  worker->expires = grid->expires = now + (large ? (playing ? 500 : 1500) : (playing ? 180 : 800));
  InterlockedIncrement64(&worker->serial);
  SetEvent(worker->changed);
  LeaveCriticalSection(&play->mutex);
}

static uint64_t thumbnail_distance(int64_t a, int64_t b) {
  return a > b ? (uint64_t)a - (uint64_t)b : (uint64_t)b - (uint64_t)a;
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
  uint64_t distance = fallback ? thumbnail_distance(key.pts, fallback->first) : UINT64_MAX;
  struct thumbnail_image* best = NULL;
  if (grid->first && grid->first->key.media == key.media) {
    // The first display and previous hovers stay usable across index
    // publication. Never silently upgrade a provisional frame to exact.
    for (int i = -1; i < THUMBNAIL_CACHE; ++i) {
      struct thumbnail_image* sample = i < 0 ? grid->first : worker->cache[i];
      if (!sample) break;
      if (sample->key.media != key.media) continue;
      uint64_t delta = thumbnail_distance(key.pts, sample->first);
      if (delta < distance || (!fallback && !best)) {
        best = sample;
        distance = delta;
      }
    }
  }
  const struct thumbnail_cell* cell = NULL;
  if (!key.provisional && grid->media == key.media) {
    unsigned next = thumbnail_lower(grid, key.pts, 0);
    for (unsigned i = next ? next - 1 : 0; i <= next && i < grid->filled; ++i) {
      const struct thumbnail_entry* e = &grid->entries[i];
      uint64_t delta = thumbnail_distance(key.pts, e->first);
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
        best->sampled = !key.indexed || key.frame != best->key.frame;
        return best;
      }
    }
  }
  if (!best) return fallback;

  struct thumbnail_image* resized = grid->resized;
  if (best == grid->original && resized && resized->key.max_width == key.max_width &&
      resized->key.max_height == key.max_height) return resized;
  int w, h;
  vp9_fit_viewport(key.max_width, key.max_height, best->width, best->height, &w, &h);
  size_t bytes = (size_t)w * h * sizeof(uint32_t);
  resized = malloc(sizeof(*resized) + bytes);
  if (!resized || !vp9_scale_bgra((uint32_t*)(resized + 1), w, h,
          (const uint32_t*)(best + 1), best->width, best->height)) {
    free(resized);
    return fallback ? fallback : grid->first;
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

// Window thread. The returned view remains valid until the next request.
static const struct thumbnail_image* thumbnail_request(struct playback* play, int64_t pts,
                                                        int max_width, int max_height) {
  if (max_width < 1 || max_height < 1 || (!play->visible.pixels && !play->visible.av1.i420 &&
      (!play->thumbnail || !play->thumbnail->grid.first))) {
    thumbnail_cancel(play);
    return NULL;
  }
  bool seeking = play->pending_step || play->resume_wait;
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
  worker->ready = NULL;
  ULONGLONG now = GetTickCount64();
  thumbnail_retire_failure(worker, now);
  struct thumbnail_image* generated = thumbnail_collect(worker, now,
                                                        !play->paused && !play->ended);
  LeaveCriticalSection(&play->mutex);
  thumbnail_add(&worker->grid, generated, false);
  for (int i = 0; i < THUMBNAIL_NEIGHBORS; ++i) thumbnail_insert(worker, nearby[i]);
  thumbnail_insert(worker, ready);

  // Only this window thread releases a published index. Canonical display
  // numbers let sub-frame pointer jitter reuse both cached and pending work.
  if (pts != INT64_MIN) thumbnail_identify(&key, index, &play->visible);
  struct thumbnail_image* hit = thumbnail_find(worker, key);
  if ((!hit || hit->draft) && !play->pending_step && key.indexed) {
    struct thumbnail_image* shown = thumbnail_snapshot(play, key, index);
    if (shown) {
      thumbnail_insert(worker, shown);
      hit = shown;
    }
  }
  struct thumbnail_grid* grid = &worker->grid;
  if (!hit || hit->draft) hit = thumbnail_nearest(worker, key, hit);
  bool refine = !hit || hit->draft || hit->sampled;
  if (worker->failures && (!refine || !thumbnail_compatible(key, worker->failed_key) ||
                           !thumbnail_same_frame(key, worker->failed_key))) {
    worker->failures = 0;
    worker->retry_at = 0;
  }
  bool retry = worker->failures < 3 && now >= worker->retry_at;
  if (refine && retry && worker->automatic) {
    thumbnail_stop_sample(worker);
    grid->due = GetTickCount64() + 500;
  }
  EnterCriticalSection(&play->mutex);
  worker->playing = !play->paused && !play->ended;
  bool same = worker->active && thumbnail_compatible(worker->key, key);
  bool current = same && thumbnail_same_frame(worker->key, key);
  if (!seeking && pts != INT64_MIN && refine && retry && (play->index || play->seek_table)) {
    worker->retry_at = 0;
    if (!current && (!same || pts < worker->from || pts >= worker->until)) {
      worker->from = worker->until = 0;
      worker->source_pixels = (uint64_t)play->visible.width * play->visible.height;
      worker->have_draft = hit && hit->draft;
      worker->active = true;
      worker->warming = false;
      InterlockedIncrement64(&worker->serial);
      SetEvent(worker->changed);
    }
    worker->key = key;
  } else if (worker->active &&
             !(current && worker->warming && !worker->playing && !seeking)) {
    worker->active = false;
    InterlockedIncrement64(&worker->serial);
  }
  LeaveCriticalSection(&play->mutex);
  int kind = !hit ? 0 : hit->draft ? 2 : hit->sampled ? 3 : 1;
  int64_t source = hit ? hit->first : -1;
  if (!grid->hover || grid->kind != kind || grid->target != pts || grid->source != source) {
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
  if (!worker) return;
  EnterCriticalSection(&play->mutex);
  worker->closing = true;
  InterlockedIncrement64(&worker->serial);
  LeaveCriticalSection(&play->mutex);
  SetEvent(worker->changed);
  CancelSynchronousIo(worker->thread);
  WaitForSingleObject(worker->thread, INFINITE);
  thumbnail_reset(play);
  CloseHandle(worker->thread);
  CloseHandle(worker->changed);
  free(worker);
  play->thumbnail = NULL;
}
