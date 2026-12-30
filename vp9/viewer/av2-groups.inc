// Forward AV2 only. The caller retains the file, immutable index, player
// callbacks and their context until all jobs have joined. Each producer
// owns a separate reader, decoder, worker budget and native-picture FIFO.
// Only a contiguous prefix of verified output can reach the player.
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include "av2-independent.inc"

enum { AV2_LANES = 6, AV2_SLOTS = 96, AV2_MIB = 1 << 20 };
struct av2_groups;
struct av2_lane {
  struct av2_groups* batch;
  FILE* file;
  HANDLE thread;
  CONDITION_VARIABLE writable;
  uint32_t first, end, next;
  unsigned threads;
  bool busy, retired;
  uint8_t* pixels;
  size_t stride;
  unsigned read, count, capacity;
  struct vp9_play_frame slot[AV2_SLOTS];
};

struct av2_groups {
  const struct av2_carrier* ix;
  SRWLOCK lock;
  CONDITION_VARIABLE changed;
  struct av2_lane worker[AV2_LANES];
  unsigned lanes, threads, slots, ring_bytes, job_bytes;
  volatile LONG stop;
};

static void av2_groups_trace(unsigned stage, const struct av2_groups* b, uint32_t ordinal,
                             unsigned capacity) {
  MS_TRACE(AV2_GROUPS, stage, b->lanes, b->threads, ordinal);
  MOONSHOT_STAGE(133, stage, b->lanes, b->threads, ordinal, capacity);
}

static FILE* av2_groups_cursor(FILE* source) {
  // Duplicating the handle would share the file offset. Reopen the same
  // file object by identity, denying writers while the readers are live.
  intptr_t raw = _get_osfhandle(_fileno(source));
  if (raw == -1 || GetFileType((HANDLE)raw) != FILE_TYPE_DISK) return NULL;
  HANDLE h = ReOpenFile((HANDLE)raw, GENERIC_READ, FILE_SHARE_READ, FILE_FLAG_SEQUENTIAL_SCAN);
  if (h == INVALID_HANDLE_VALUE) return NULL;
  int fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
  if (fd < 0) { CloseHandle(h); return NULL; }
  FILE* f = _fdopen(fd, "rb");
  if (!f) _close(fd);
  return f;
}

static void av2_groups_stop(struct av2_groups* b) {
  // Lock held. Wake both idle producers and producers waiting for room.
  InterlockedExchange(&b->stop, 1);
  WakeAllConditionVariable(&b->changed);
  for (unsigned i = 0; i < b->lanes; i++) WakeConditionVariable(&b->worker[i].writable);
}

static bool av2_lane_live(void* arg) {
  struct av2_lane* lane = arg;
  return !InterlockedCompareExchange(&lane->batch->stop, 0, 0);
}

static bool av2_lane_write(void* arg, const struct vp9_play_frame* f) {
  struct av2_lane* lane = arg;
  struct av2_groups* b = lane->batch;
  if (!av2_lane_live(lane) || lane->next >= lane->end || f->index != lane->next ||
      f->timestamp_ns != b->ix->rows[lane->next].pts || f->codec != VP9_PLAY_CODEC_AV2 ||
      !f->i420 || !f->bytes || f->skipped || f->missing) return false;
  if (!lane->pixels) {
    // Derive the stride from the verified output, never a container hint.
    // Later growth, even within a group, is handled by the serial decoder.
    if (f->bytes > b->ring_bytes) return false;
    size_t n = b->ring_bytes / f->bytes;
    lane->capacity = n < b->slots ? (unsigned)n : b->slots;
    lane->stride = f->bytes;
    lane->pixels = malloc(lane->stride * lane->capacity);
    if (!lane->pixels) return false;
  }
  if (f->bytes > lane->stride) return false;
  AcquireSRWLockExclusive(&b->lock);
  while (lane->count == lane->capacity && !b->stop)
    SleepConditionVariableSRW(&lane->writable, &b->lock, INFINITE, 0);
  unsigned tail = (lane->read + lane->count) % lane->capacity;
  ReleaseSRWLockExclusive(&b->lock);
  if (!av2_lane_live(lane)) return false;
  // Only this producer writes tail. Popping older entries keeps the
  // sum of read and count unchanged modulo capacity.
  uint8_t* dst = lane->pixels + (size_t)tail * lane->stride;
  memcpy(dst, f->i420, f->bytes);
  lane->slot[tail] = *f;
  lane->slot[tail].i420 = dst;
  AcquireSRWLockExclusive(&b->lock);
  bool ok = !b->stop;
  if (ok) {
    lane->next++;
    if (++lane->count == 1) WakeAllConditionVariable(&b->changed);
  }
  ReleaseSRWLockExclusive(&b->lock);
  return ok;
}

static unsigned __stdcall av2_produce(void* arg) {
  struct av2_lane* lane = arg;
  struct av2_groups* b = lane->batch;
  AcquireSRWLockExclusive(&b->lock);
  for (;;) {
    while (!b->stop && !lane->busy)
      SleepConditionVariableSRW(&b->changed, &b->lock, INFINITE, 0);
    if (b->stop) break;
    ReleaseSRWLockExclusive(&b->lock);
    const char* reason = NULL;
    enum vp9_video_result status =
        av2_play_group(lane->file, lane->threads, b->ix, lane->first, lane->end,
                       b->job_bytes, av2_lane_write, av2_lane_live, lane, &reason);
    AcquireSRWLockExclusive(&b->lock);
    lane->busy = false;
    if (status != VP9_VIDEO_COMPLETE || lane->next != lane->end) {
      av2_groups_stop(b);
      break;
    }
    WakeAllConditionVariable(&b->changed);
  }
  // The coordinator owns all storage. A failed OS handle wait must never
  // let it start serial recovery or release a reader that is still in use.
  lane->retired = true;
  WakeAllConditionVariable(&b->changed);
  ReleaseSRWLockExclusive(&b->lock);
  return 0;
}

// A changed anchor is only a candidate. Every packet and the actual
// restart are checked in av2_play_group before publishing their output.
static uint32_t av2_assign(struct av2_lane* lane, uint32_t start) {
  const struct av2_carrier* ix = lane->batch->ix;
  uint64_t next;
  lane->first = lane->next = start;
  lane->end = av2_play_key(ix, start, true, &next) &&
              video_av2_independent(ix, (uint32_t)next) ? (uint32_t)next : ix->count;
  lane->busy = true;
  return lane->end;
}

struct av2_consumer {
  vp9_play_display display;
  vp9_play_continue live;
  void* context;
  uint32_t first, next;
};

static bool av2_consumer_live(void* arg) {
  struct av2_consumer* c = arg;
  return !c->live || c->live(c->context);
}

static bool av2_consumer_retry(void* arg, const struct vp9_play_frame* f) {
  struct av2_consumer* c = arg;
  if (f->index < c->next) return true;
  if (f->index != c->next || !c->display(c->context, f)) return false;
  c->next++;
  return true;
}

enum av2_group_status { AV2_GROUP_RETRY, AV2_GROUP_COMPLETE, AV2_GROUP_STOP };
static enum av2_group_status av2_deliver(struct av2_groups* b, uint32_t assign,
                                         struct av2_consumer* c, const char** detail) {
  unsigned head = 0;
  for (;;) {
    struct av2_lane* lane = &b->worker[head];
    for (;;) {
      if (!av2_consumer_live(c)) {
        *detail = "AV2 request superseded.";
        return AV2_GROUP_STOP;
      }
      AcquireSRWLockExclusive(&b->lock);
      if (b->stop) {
        ReleaseSRWLockExclusive(&b->lock);
        return AV2_GROUP_RETRY;
      }
      if (!lane->count) {
        if (lane->busy) {
          SleepConditionVariableSRW(&b->changed, &b->lock, 8, 0);
          ReleaseSRWLockExclusive(&b->lock);
          continue;
        }
        // Only recycle a drained and completely validated decoder.
        if (lane->end != c->next) {
          ReleaseSRWLockExclusive(&b->lock);
          return AV2_GROUP_RETRY;
        }
        // Even after the last callback, this lane must have completed
        // its packet, EOF drain, output-count check and file-stamp check.
        if (c->next == b->ix->count) {
          ReleaseSRWLockExclusive(&b->lock);
          return AV2_GROUP_COMPLETE;
        }
        if (assign < b->ix->count) {
          assign = av2_assign(lane, assign);
          WakeAllConditionVariable(&b->changed);
        }
        ReleaseSRWLockExclusive(&b->lock);
        head = (head + 1) % b->lanes;
        break;
      }
      const struct vp9_play_frame* f = &lane->slot[lane->read];
      ReleaseSRWLockExclusive(&b->lock);
      if (f->index != c->next) return AV2_GROUP_RETRY;
      if (!c->display(c->context, f)) {
        *detail = "AV2 presentation stopped.";
        return AV2_GROUP_STOP;
      }
      // The slot remains occupied throughout the synchronous callback.
      if (c->next == lane->first) {
        c->first = lane->first;
        av2_groups_trace(1, b, c->next, lane->capacity);
      }
      c->next++;
      AcquireSRWLockExclusive(&b->lock);
      lane->read = (lane->read + 1) % lane->capacity;
      if (--lane->count + 1 == lane->capacity) WakeConditionVariable(&lane->writable);
      ReleaseSRWLockExclusive(&b->lock);
    }
  }
}

static enum vp9_video_result av2_groups_forward(FILE* file, unsigned threads,
    struct av2_selection selected, const struct av2_carrier* index, uint64_t first,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  if (!file || !display)
    return av2_play_run(file, threads, selected, index, first, AV2_FORWARD, false, NULL,
                        display, live, context, detail);
  if (live && !live(context)) {
    *detail = "AV2 request superseded.";
    return VP9_VIDEO_ERROR;
  }
  struct av2_carrier* local = NULL;
  if (!index) {
    enum vp9_video_result r = av2_play_index(file, selected, &local, live, context, detail);
    if (r != VP9_VIDEO_COMPLETE) return r;
    index = local;
  }
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  enum av2_group_status status = AV2_GROUP_RETRY;
  struct av2_consumer c = {display, live, context, (uint32_t)first, (uint32_t)first};
  struct av2_groups* b = NULL;
  MEMORYSTATUSEX mem = {0};
  mem.dwLength = sizeof mem;
  if (first >= index->count || !video_av2_independent(index, index->rows[first].anchor) ||
      index->packet_bytes > 32 * AV2_MIB || !GlobalMemoryStatusEx(&mem)) goto serial;
  uint64_t available = mem.ullAvailPhys < mem.ullAvailPageFile ? mem.ullAvailPhys : mem.ullAvailPageFile;
  if (available < UINT64_C(1536) * AV2_MIB) goto serial;
  bool roomy = available >= UINT64_C(4096) * AV2_MIB;
  // Prefer independent entropy and reconstruction whenever six cores
  // can be kept productive without exhausting output or decoder memory.
  bool wide = available >= UINT64_C(8192) * AV2_MIB && threads >= AV2_LANES;
  unsigned max_lanes = wide ? AV2_LANES : (roomy && threads >= 6 ? 3u : 2u);
  b = calloc(1, sizeof *b);
  if (!b) goto serial;
  b->ix = index;
  b->threads = threads;
  b->slots = roomy ? AV2_SLOTS : 40;
  b->job_bytes = (roomy ? 384u : 192u) * AV2_MIB;
  InitializeSRWLock(&b->lock);
  InitializeConditionVariable(&b->changed);
  uint32_t assign = (uint32_t)first;
  while (b->lanes < max_lanes && assign < index->count) {
    struct av2_lane* lane = &b->worker[b->lanes++];
    lane->batch = b;
    InitializeConditionVariable(&lane->writable);
    assign = av2_assign(lane, assign);
  }
  if (b->lanes < 2 || b->worker[0].end - index->rows[first].anchor < 8) goto serial;
  // Keep the per-producer budget unchanged above three lanes. Even
  // the largest configuration reserves at most 768 MiB across FIFOs.
  b->ring_bytes = b->lanes > 3 ? 128u * AV2_MIB :
      (roomy ? 384u : 112u) * AV2_MIB / b->lanes;
  for (unsigned i = 0; i < b->lanes; i++) {
    struct av2_lane* lane = &b->worker[i];
    lane->threads = threads / b->lanes + (i < threads % b->lanes ? 1u : 0u);
    lane->file = av2_groups_cursor(file);
    if (!lane->file) goto serial;
  }
  av2_groups_trace(0, b, c.next, b->slots);
  for (unsigned i = 0; i < b->lanes; i++) {
    struct av2_lane* lane = &b->worker[i];
    lane->thread = (HANDLE)_beginthreadex(NULL, 0, av2_produce, lane, 0, NULL);
    if (!lane->thread) goto stop;
  }
  status = av2_deliver(b, assign, &c, detail);
stop:
  AcquireSRWLockExclusive(&b->lock);
  av2_groups_stop(b);
  ReleaseSRWLockExclusive(&b->lock);
  for (unsigned i = 0; i < b->lanes; i++) {
    HANDLE thread = b->worker[i].thread;
    if (thread) {
      if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) {
        AcquireSRWLockExclusive(&b->lock);
        while (!b->worker[i].retired)
          SleepConditionVariableSRW(&b->changed, &b->lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&b->lock);
      }
      CloseHandle(thread);
    }
  }
  if (status == AV2_GROUP_COMPLETE) {
    result = VP9_VIDEO_COMPLETE;
    *detail = NULL;
    av2_groups_trace(2, b, c.next, 0);
  } else if (status == AV2_GROUP_STOP) {
    av2_groups_trace(3, b, c.next, 0);
  } else {
    av2_groups_trace(4, b, c.next, 0);
  }
  first = c.first;
  if (status == AV2_GROUP_RETRY && c.next != first) {
    display = av2_consumer_retry;
    live = av2_consumer_live;
    context = &c;
  }
serial:
  if (b) {
    for (unsigned i = 0; i < b->lanes; i++) {
      if (b->worker[i].file) fclose(b->worker[i].file);
      free(b->worker[i].pixels);
    }
    free(b);
  }
  if (status == AV2_GROUP_RETRY)
    result = av2_play_run(file, threads, selected, index, first, AV2_FORWARD, false, NULL,
                          display, live, context, detail);
  av2_carrier_free(local);
  return result;
}
