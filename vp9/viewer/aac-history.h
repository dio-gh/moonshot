// Optional PNS snapshots for a read-only, deny-write FILE. The window's
// workers can share across ReOpenFile handles to one pinned open file.
// A caller-supplied FILE remains isolated. Unbind before closing the FILE.
#ifndef MOONSHOT_VIEWER_AAC_HISTORY_H
#define MOONSHOT_VIEWER_AAC_HISTORY_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  AAC_HISTORY_MP4 = 1,
  AAC_HISTORY_MKV,
  AAC_HISTORY_ADTS,
  AAC_HISTORY_LOAS,
  AAC_HISTORY_RECORDS = 16384,
};

void aac_history_bind(FILE* file);
void aac_history_unbind(void);
struct aac_history_pool;
struct native_opus_history;
struct mp3_seek_table;
struct aac_history_pool* aac_history_create(void);
void aac_history_free(struct aac_history_pool* pool);
void aac_history_bind_shared(FILE* file, struct aac_history_pool* pool,
                             struct native_opus_history* opus);
struct native_opus_history* aac_history_opus(FILE* file);
// A standalone MP3 table belongs to the pinned file. A successful first
// publication transfers *own to the pool. Pass NULL for lookup only.
struct mp3_seek_table* aac_history_mp3(FILE* file, struct mp3_seek_table** own);
// Exact positions before Matroska Clusters, MP4 packets or AVI audio
// frames (including their offset within a chunk). AC-3 and
// predictive ADPCM also save the pointer-free Wuffs decoder at that point.
enum {
  AUDIO_POINT_PCM = 1,
  AUDIO_POINT_AC3_MKV,
  AUDIO_POINT_AC3_MP4,
  AUDIO_POINT_AC3_RAW,
  AUDIO_POINT_AVI_MPEG,
};
struct audio_seek_point {
  uint64_t offset, index, position, skip;
  int64_t ready_ns;
};
struct audio_seek_history;
struct audio_seek_history* audio_seek_history_open(FILE* file, unsigned kind, uint64_t track,
                                                   size_t bytes);
void audio_seek_save(struct audio_seek_history* h, struct audio_seek_point point,
                     const void* decoder);
// A read-ahead hint only. Thinning can change the answer before resume.
bool audio_seek_indexed(struct audio_seek_history* h, int64_t ready_ns);
bool audio_seek_resume(struct audio_seek_history* h, struct audio_seek_point* point, void* decoder);
struct matroska_cluster_map;
// Borrow a stamped map from the video session or share a separately
// verified audio-only map across reopens of this pinned file.
typedef const struct matroska_cluster_map* (*aac_directory_reader)(
    FILE*, void*, int64_t, bool (*)(void*), void*);
void aac_history_bind_directory(FILE* file, aac_directory_reader read, void* table);
bool aac_history_directory(FILE* file, int64_t time_ns, bool (*live)(void*), void* context,
                           const struct matroska_cluster_map** out);
// A local video plan can nominate a single offset for a local LC seek.
// Keep it separate from every directory and checkpoint. The provider
// checks the pinned source and the current plan on each call.
typedef bool (*aac_local_reader)(FILE*, void*, int64_t planned_ns, int64_t latest_ns,
                                 uint64_t* offset, uint64_t* serial);
void aac_history_bind_local_cue(FILE* file, uint64_t id, int64_t planned_ns,
                                uint64_t required_serial, aac_local_reader read);
bool aac_history_local_cue(FILE* file, uint64_t token, uint64_t id, int64_t planned_ns,
                           int64_t latest_ns, uint64_t* offset, uint64_t* serial);
const struct matroska_cluster_map* aac_history_clusters(FILE* file, struct matroska_cluster_map** own);
uint64_t aac_history_track(FILE* file, unsigned kind, uint64_t track);
// Cache the state immediately after a complete LC unit. A miss requires
// parsing its spectral syntax and advancing the generator in Wuffs.
bool aac_history_step(uint64_t token, uint64_t key, bool restart, uint32_t* state);

// Exact position before a previously traversed Cluster and end of the
// two independently verified LC units needed to restore overlap.
struct aac_history_cluster {
  uint64_t offset, index, position, skip;
  uint32_t noise;
  int64_t ready_ns;
};
bool aac_history_mkv(uint64_t token, struct aac_history_cluster* point, bool restore);
// The pinned AAC extent worker traverses the same bytes as a first seek.
// A decoder can follow its exact checkpoints until it reaches the last
// stretch. Both callers retain the open session independently.
struct aac_history_pool* aac_history_survey_begin(uint64_t token);
void aac_history_survey_end(struct aac_history_pool* survey);
void aac_history_follow(uint64_t token, int64_t threshold, struct aac_history_cluster* point,
                        bool (*live)(void*), void* context);
// The local mode needs a pinned shared track. Refuse it
// permanently for this track once a worker observes a contrary fact.
bool aac_history_mkv_local(uint64_t token, bool disallow);

#ifdef AAC_PCM_IMPLEMENTATION
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "player-stage.h"

struct aac_history_points {
  uint64_t key[AAC_HISTORY_RECORDS];
  uint32_t state[AAC_HISTORY_RECORDS];
};

// Shared storage is populated only on the decoder threads. 524288 access
// units cover just over three hours of 48 kHz AAC-LC. Keys are increasing
// but need not be consecutive (e.g. packets with an absent channel).
enum { AAC_HISTORY_SHARED = 524288 };
struct aac_history_records {
  uint64_t key[AAC_HISTORY_SHARED];
  uint32_t state[AAC_HISTORY_SHARED];
};
struct aac_history_pool {
  SRWLOCK lock;
  unsigned kind, count;
  uint64_t track;
  struct aac_history_records* records;
  struct aac_history_cluster* lc;
  unsigned lc_count;
  uint64_t lc_spacing;
  bool lc_irregular;
  CONDITION_VARIABLE ready;
  DWORD producer;
  unsigned followers;
  bool producer_latest;
  uint64_t epoch, advanced, interval;
  struct mp4_cached_plan* plan;
  struct mp4_audio_packet* packets;
  struct matroska_cluster_map* clusters;
  struct mp3_seek_table* mp3;
  struct audio_seek_history* sound;
};

struct aac_history_pool* aac_history_create(void) {
  struct aac_history_pool* p = calloc(1, sizeof *p);
  if (p) InitializeConditionVariable(&p->ready);
  return p;
}

void aac_history_free(struct aac_history_pool* pool) {
  if (!pool) return;
  free(pool->plan);
  free(pool->packets);
  free(pool->clusters);
  free(pool->mp3);
  free(pool->sound);
  free(pool->records);
  free(pool->lc);
  free(pool);
}

static __declspec(thread) struct {
  FILE* file;
  struct aac_history_points* points;
  struct aac_history_pool* pool;
  struct native_opus_history* opus;
  aac_directory_reader read_directory;
  void* video_table;
  aac_local_reader read_local;
  int64_t local_planned_ns;
  uint64_t local_id, required_serial;
  uint64_t token, track;
  unsigned kind, first, count;
} aac_scope;

void aac_history_unbind(void) {
  free(aac_scope.points);
  aac_scope.points = NULL;
  aac_scope.pool = NULL;
  aac_scope.opus = NULL;
  aac_scope.read_directory = NULL;
  aac_scope.video_table = NULL;
  aac_scope.read_local = NULL;
  aac_scope.file = NULL;
  aac_scope.kind = 0;
  aac_scope.first = aac_scope.count = 0;
}

void aac_history_bind(FILE* file) {
  aac_history_unbind();
  aac_scope.file = file;
}

void aac_history_bind_shared(FILE* file, struct aac_history_pool* pool,
                             struct native_opus_history* opus) {
  aac_history_bind(file);
  aac_scope.pool = pool;
  aac_scope.opus = opus;
}

struct native_opus_history* aac_history_opus(FILE* file) {
  return file && file == aac_scope.file ? aac_scope.opus : NULL;
}

struct mp3_seek_table* aac_history_mp3(FILE* file, struct mp3_seek_table** own) {
  struct aac_history_pool* p = aac_scope.pool;
  if (!file || file != aac_scope.file || !p) return NULL;
  AcquireSRWLockExclusive(&p->lock);
  if (!p->mp3 && own && *own) {
    p->mp3 = *own;
    *own = NULL;
  }
  struct mp3_seek_table* table = p->mp3;
  ReleaseSRWLockExclusive(&p->lock);
  return table;
}

// One table per pinned session, bounded even when track selection changes.
// Large decoder states include scratch arrays for every channel, coding
// tool and output sample. Skip only all-zero pieces. Restoring even unused
// bytes keeps this independent of the Wuffs layout and bitstream profile.
// A 16 MiB arena holds fewer than 65536 pieces. Links are one-based.
enum { AUDIO_POINT_COUNT = 4096, AUDIO_POINT_BYTES = 16 * 1024 * 1024,
       AUDIO_PIECE_BYTES = 256 };
struct audio_seek_piece {
  uint16_t next, block;
  uint8_t data[AUDIO_PIECE_BYTES];
};
struct audio_seek_slot {
  uint16_t first, last, pieces;
};
struct audio_seek_history {
  SRWLOCK lock;
  unsigned kind, count, required, available;
  uint16_t spare, issued;
  uint64_t track, spacing;
  size_t bytes;
  struct audio_seek_point points[AUDIO_POINT_COUNT];
  struct audio_seek_slot slot[AUDIO_POINT_COUNT];
};

struct audio_seek_history* audio_seek_history_open(FILE* file, unsigned kind, uint64_t track,
                                                   size_t bytes) {
  struct aac_history_pool* pool = aac_scope.pool;
  if (!file || file != aac_scope.file || !pool) return NULL;
  size_t budget = AUDIO_POINT_BYTES - sizeof(struct audio_seek_history);
  if (bytes > budget / 2) return NULL;
  // Keep the existing flat allocation for small states and positions.
  unsigned required = bytes > budget / AUDIO_POINT_COUNT
      ? (unsigned)((bytes + AUDIO_PIECE_BYTES - 1) / AUDIO_PIECE_BYTES) : 0;
  unsigned available = (unsigned)(budget / sizeof(struct audio_seek_piece));
  if (required * 2 > available) return NULL;
  AcquireSRWLockExclusive(&pool->lock);
  struct audio_seek_history* h = pool->sound;
  if (!h) {
    h = malloc(sizeof *h + (required ? budget : bytes * AUDIO_POINT_COUNT));
    if (h) {
      InitializeSRWLock(&h->lock);
      h->kind = kind;
      h->count = 0;
      h->required = required;
      h->available = available;
      h->spare = h->issued = 0;
      h->track = track;
      h->spacing = UINT64_C(1000000000);
      h->bytes = bytes;
      for (unsigned i = 0; i < AUDIO_POINT_COUNT; ++i)
        h->slot[i] = (struct audio_seek_slot){(uint16_t)i, 0, 0};
      pool->sound = h;
    }
  }
  ReleaseSRWLockExclusive(&pool->lock);
  return h && h->kind == kind && h->track == track && h->bytes == bytes ? h : NULL;
}

void audio_seek_save(struct audio_seek_history* h, struct audio_seek_point point,
                     const void* decoder) {
  if (!h) return;
  AcquireSRWLockExclusive(&h->lock);
  if (h->count) {
    const struct audio_seek_point* last = &h->points[h->count - 1];
    if (point.offset <= last->offset || point.ready_ns <= last->ready_ns ||
        (uint64_t)point.ready_ns - (uint64_t)last->ready_ns < h->spacing) {
      ReleaseSRWLockExclusive(&h->lock);
      return;
    }
  }
  struct audio_seek_piece* arena = (struct audio_seek_piece*)(h + 1);
  // Reserve for an incompressible snapshot before touching the decoder.
  // Unlink dropped chains in O(1) each. Never compact the arena under
  // the lock. Thinning can repeat when only small states were evicted.
  while (h->count == AUDIO_POINT_COUNT || h->available < h->required) {
    unsigned kept = 0;
    for (unsigned i = 0; i < h->count; i += 2) {
      struct audio_seek_slot drop = h->slot[i];
      if (drop.pieces) {
        arena[drop.last - 1].next = h->spare;
        h->spare = drop.first;
        h->available += drop.pieces;
      }
      if (i + 1 < h->count) {
        struct audio_seek_slot slot = h->slot[kept];
        h->slot[kept] = h->slot[i + 1];
        h->slot[i + 1] = slot;
        h->points[kept++] = h->points[i + 1];
      }
    }
    h->count = kept;
    if (h->spacing <= UINT64_MAX / 2) h->spacing *= 2;
  }
  struct audio_seek_slot* slot = &h->slot[h->count];
  if (h->required) {
    static const uint8_t zero[AUDIO_PIECE_BYTES] = {0};
    *slot = (struct audio_seek_slot){0};
    for (size_t i = 0; i < h->bytes; i += AUDIO_PIECE_BYTES) {
      size_t n = h->bytes - i < AUDIO_PIECE_BYTES ? h->bytes - i : AUDIO_PIECE_BYTES;
      const uint8_t* src = (const uint8_t*)decoder + i;
      if (!memcmp(src, zero, n)) continue;
      uint16_t id = h->spare ? h->spare : ++h->issued;
      struct audio_seek_piece* piece = &arena[id - 1];
      if (h->spare) h->spare = piece->next;
      piece->next = slot->first;
      piece->block = (uint16_t)(i / AUDIO_PIECE_BYTES);
      memcpy(piece->data, src, n);
      if (!slot->pieces) slot->last = id;
      slot->first = id;
      ++slot->pieces;
      --h->available;
    }
  } else if (h->bytes) {
    memcpy((uint8_t*)(h + 1) + slot->first * h->bytes, decoder, h->bytes);
  }
  h->points[h->count++] = point;
  ReleaseSRWLockExclusive(&h->lock);
}

bool audio_seek_indexed(struct audio_seek_history* h, int64_t ready_ns) {
  if (!h) return false;
  AcquireSRWLockShared(&h->lock);
  bool known = h->count && h->points[0].ready_ns <= ready_ns;
  ReleaseSRWLockShared(&h->lock);
  return known;
}

bool audio_seek_resume(struct audio_seek_history* h, struct audio_seek_point* point, void* decoder) {
  if (!h) return false;
  AcquireSRWLockShared(&h->lock);
  unsigned lo = 0, hi = h->count;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    if (h->points[mid].ready_ns <= point->ready_ns) lo = mid + 1;
    else hi = mid;
  }
  bool use = lo && h->points[lo - 1].offset > point->offset;
  if (use) {
    *point = h->points[lo - 1];
    uint16_t id = h->slot[lo - 1].first;
    if (h->required) {
      const struct audio_seek_piece* arena = (const struct audio_seek_piece*)(h + 1);
      memset(decoder, 0, h->bytes);
      while (id) {
        const struct audio_seek_piece* piece = &arena[id - 1];
        size_t i = (size_t)piece->block * AUDIO_PIECE_BYTES;
        size_t n = h->bytes - i < AUDIO_PIECE_BYTES ? h->bytes - i : AUDIO_PIECE_BYTES;
        memcpy((uint8_t*)decoder + i, piece->data, n);
        id = piece->next;
      }
    } else if (h->bytes) {
      memcpy(decoder, (uint8_t*)(h + 1) + id * h->bytes, h->bytes);
    }
  }
  ReleaseSRWLockShared(&h->lock);
  return use;
}

void aac_history_bind_directory(FILE* file, aac_directory_reader read, void* table) {
  if (file && file == aac_scope.file && table) {
    aac_scope.read_local = NULL;
    aac_scope.read_directory = read;
    aac_scope.video_table = table;
  }
}

bool aac_history_directory(FILE* file, int64_t time_ns, bool (*live)(void*), void* context,
                           const struct matroska_cluster_map** out) {
  if (!file || file != aac_scope.file || !aac_scope.read_directory) return false;
  *out = aac_scope.read_directory(file, aac_scope.video_table, time_ns, live, context);
  return true;  // A bound provider also owns refusals. Do not retry the walk.
}

const struct matroska_cluster_map* aac_history_clusters(FILE* file, struct matroska_cluster_map** own) {
  if (!file || file != aac_scope.file) return *own;
  struct aac_history_pool* p = aac_scope.pool;
  if (!p) return *own;
  AcquireSRWLockExclusive(&p->lock);
  if (!p->clusters && *own) {
    p->clusters = *own;
    *own = NULL;
  }
  const struct matroska_cluster_map* map = p->clusters;
  ReleaseSRWLockExclusive(&p->lock);
  return map;
}

uint64_t aac_history_track(FILE* file, unsigned kind, uint64_t track) {
  if (!file || file != aac_scope.file || !kind) return 0;
  if (aac_scope.pool) {
    struct aac_history_pool* p = aac_scope.pool;
    AcquireSRWLockExclusive(&p->lock);
    if (!p->kind) {
      p->records = malloc(sizeof *p->records);
      if (kind == AAC_HISTORY_MKV) p->lc = malloc(AAC_HISTORY_RECORDS * sizeof *p->lc);
      p->kind = kind;
      p->track = track;
    }
    ReleaseSRWLockExclusive(&p->lock);
    if (!p->records || kind != p->kind || track != p->track) aac_scope.pool = NULL;
  }
  if (!aac_scope.pool && !aac_scope.points) {
    aac_scope.points = malloc(sizeof *aac_scope.points);
    if (!aac_scope.points) return 0;
  }
  if (kind != aac_scope.kind || track != aac_scope.track) {
    if (!++aac_scope.token) ++aac_scope.token;
    aac_scope.kind = kind;
    aac_scope.track = track;
    aac_scope.first = aac_scope.count = 0;
  }
  return aac_scope.token;
}

static bool aac_history_mkv_shared(uint64_t token) {
  return token && token == aac_scope.token && aac_scope.kind == AAC_HISTORY_MKV &&
         aac_scope.pool && aac_scope.pool->lc;
}

void aac_history_bind_local_cue(FILE* file, uint64_t id, int64_t planned_ns,
                                uint64_t required_serial, aac_local_reader read) {
  if (!file || file != aac_scope.file || !aac_scope.pool || !aac_scope.video_table) return;
  aac_scope.local_id = id;
  aac_scope.local_planned_ns = planned_ns;
  aac_scope.required_serial = required_serial;
  aac_scope.read_local = planned_ns > 0 && required_serial ? read : NULL;
}

bool aac_history_local_cue(FILE* file, uint64_t token, uint64_t id, int64_t planned_ns,
                           int64_t latest_ns, uint64_t* offset, uint64_t* serial) {
  return file && file == aac_scope.file && offset && serial && aac_history_mkv_shared(token) &&
         aac_scope.read_local && id == aac_scope.local_id && (!id || id == aac_scope.track) &&
         planned_ns == aac_scope.local_planned_ns && latest_ns > 0 && latest_ns < planned_ns &&
         aac_scope.read_local(file, aac_scope.video_table, planned_ns, latest_ns, offset, serial) &&
         *serial && *serial == aac_scope.required_serial && *offset && *offset <= INT64_MAX;
}

bool aac_history_mkv_local(uint64_t token, bool disallow) {
  if (!aac_history_mkv_shared(token)) return false;
  struct aac_history_pool* p = aac_scope.pool;
  AcquireSRWLockExclusive(&p->lock);
  if (disallow) p->lc_irregular = true;
  bool allowed = !p->lc_irregular;
  ReleaseSRWLockExclusive(&p->lock);
  return allowed;
}

struct aac_history_pool* aac_history_survey_begin(uint64_t token) {
  if (!aac_history_mkv_shared(token)) return NULL;
  struct aac_history_pool* p = aac_scope.pool;
  AcquireSRWLockExclusive(&p->lock);
  bool take = !p->producer;
  if (take) {
    p->producer = GetCurrentThreadId();
    p->producer_latest = false;
    p->interval = 0;
    ++p->epoch;
  }
  ReleaseSRWLockExclusive(&p->lock);
  return take ? p : NULL;
}

void aac_history_survey_end(struct aac_history_pool* p) {
  if (!p) return;
  AcquireSRWLockExclusive(&p->lock);
  p->producer = 0;
  WakeAllConditionVariable(&p->ready);
  ReleaseSRWLockExclusive(&p->lock);
}

bool aac_history_mkv(uint64_t token, struct aac_history_cluster* point, bool restore) {
  struct aac_history_pool* p = aac_scope.pool;
  if (!aac_history_mkv_shared(token)) return false;
  if (restore) {
    AcquireSRWLockShared(&p->lock);
    unsigned lo = 0, hi = p->lc_count;
    while (lo < hi) {
      unsigned mid = lo + (hi - lo) / 2;
      if (p->lc[mid].ready_ns <= point->ready_ns) lo = mid + 1;
      else hi = mid;
    }
    if (lo) *point = p->lc[lo - 1];
    ReleaseSRWLockShared(&p->lock);
    return lo != 0;
  }
  AcquireSRWLockExclusive(&p->lock);
  unsigned n = p->lc_count;
  if (!n || (p->lc[n - 1].offset < point->offset && p->lc[n - 1].ready_ns <= point->ready_ns &&
             point->index > p->lc[n - 1].index &&
             point->index - p->lc[n - 1].index >= p->lc_spacing)) {
    if (n == AAC_HISTORY_RECORDS) {
      // Keep every second verified boundary, including the last. Match
      // the new average spacing in units, even across fully trimmed runs
      // whose retained sample times are identical. Readers copy snapshots
      // under this lock and never retain a slot number or address.
      p->lc_spacing = (p->lc[n - 1].index - p->lc[0].index) / (n / 2) + 1;
      n /= 2;
      for (unsigned i = 0; i < n; ++i) p->lc[i] = p->lc[2 * i + 1];
      p->lc_count = n;
    }
    p->lc[n] = *point;
    ++p->lc_count;
    if (p->producer == GetCurrentThreadId()) {
      uint64_t now = GetTickCount64();
      if (p->producer_latest) p->interval = now - p->advanced;
      p->advanced = now;
      p->producer_latest = true;
    } else p->producer_latest = false;
    if (p->followers) WakeAllConditionVariable(&p->ready);
  }
  ReleaseSRWLockExclusive(&p->lock);
  return true;
}

void aac_history_follow(uint64_t token, int64_t threshold, struct aac_history_cluster* point,
                        bool (*live)(void*), void* context) {
  if (!point->offset || !live || !aac_history_mkv_shared(token)) return;
  struct aac_history_pool* p = aac_scope.pool;
  AcquireSRWLockExclusive(&p->lock);
  // Only follow the currently advancing extent. A concurrent decoder
  // ahead of it or a sparse gap favors independent work.
  if (!p->producer || p->producer == GetCurrentThreadId() || !p->producer_latest ||
      p->lc_count < 2) {
    ReleaseSRWLockExclusive(&p->lock);
    return;
  }
  uint64_t epoch = p->epoch, start = GetTickCount64(), initial = point->index;
  unsigned wakes = 0, reason = 0;
  for (;;) {
    unsigned n = p->lc_count;
    if (!p->producer || p->epoch != epoch || !p->producer_latest) {
      reason = 1;
      break;
    }
    // Let the consumer decode the final Cluster in parallel. The last
    // interval is only a work estimate. Restoration below still uses
    // the two-unit overlap and retained-sample test at the actual target.
    int64_t at = p->lc[n - 1].ready_ns, prior = p->lc[n - 2].ready_ns;
    if (at >= threshold || at < prior ||
        (uint64_t)threshold - (uint64_t)at <= (uint64_t)at - (uint64_t)prior) break;
    // No disk operation, decoder, supplied callback or event sink runs
    // under this lock. The watchdog bounds a stalled producer, including
    // long Clusters. Normal progress wakes readers at each publication.
    uint64_t idle = GetTickCount64() - p->advanced;
    uint64_t limit = p->interval > 96 ? 384 : 96 + 3 * p->interval;
    if (idle >= limit) {
      reason = 2;
      break;
    }
    ++p->followers;
    ++wakes;
    bool ok = SleepConditionVariableSRW(&p->ready, &p->lock, 8, 0) ||
              GetLastError() == ERROR_TIMEOUT;
    --p->followers;
    ReleaseSRWLockExclusive(&p->lock);
    if (wakes == 1) MOONSHOT_STAGE(135, -1, initial, initial, 0, wakes);
    if (!live(context)) {
      uint64_t elapsed = GetTickCount64() - start;
      MOONSHOT_STAGE(135, 3, initial, initial, elapsed, wakes);
      return;
    }
    AcquireSRWLockExclusive(&p->lock);
    if (!ok) {
      reason = 4;
      break;
    }
  }
  ReleaseSRWLockExclusive(&p->lock);
  struct aac_history_cluster fresh = {.ready_ns = threshold};
  if (aac_history_mkv(token, &fresh, true) && fresh.offset > point->offset) *point = fresh;
  if (wakes) {
    uint64_t elapsed = GetTickCount64() - start;
    MOONSHOT_STAGE(135, reason, initial, point->index, elapsed, wakes);
  }
}

bool aac_history_step(uint64_t token, uint64_t key, bool restart, uint32_t* state) {
  if (!token || token != aac_scope.token || !aac_scope.file || !aac_scope.kind) return false;
  struct aac_history_pool* shared = aac_scope.pool;
  if (shared) {
    bool ok = false;
    if (restart) {
      AcquireSRWLockShared(&shared->lock);
      unsigned lo = 0, hi = shared->count;
      // MP4 usually has consecutive zero-based packet ordinals.
      if (key < hi && shared->records->key[key] == key) lo = (unsigned)key;
      else while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (shared->records->key[mid] < key) lo = mid + 1;
        else hi = mid;
      }
      if (lo < shared->count && shared->records->key[lo] == key) {
        *state = shared->records->state[lo];
        ok = true;
      }
      ReleaseSRWLockShared(&shared->lock);
    } else {
      AcquireSRWLockExclusive(&shared->lock);
      unsigned n = shared->count;
      if (n && key <= shared->records->key[n - 1]) ok = true;
      else if (n < AAC_HISTORY_SHARED) {
        shared->records->key[n] = key;
        shared->records->state[n] = *state;
        shared->count = n + 1;
        ok = true;
      }
      ReleaseSRWLockExclusive(&shared->lock);
    }
    return ok;
  }
  struct aac_history_points* p = aac_scope.points;
  if (!p) return false;
  unsigned first = aac_scope.first, count = aac_scope.count;
  if (restart) {
    unsigned lo = 0, hi = count;
    while (lo < hi) {
      unsigned mid = lo + (hi - lo) / 2;
      unsigned i = (first + mid) % AAC_HISTORY_RECORDS;
      if (p->key[i] == key) {
        *state = p->state[i];
        return true;
      }
      if (p->key[i] < key) lo = mid + 1;
      else hi = mid;
    }
    return false;
  }
  // Forward runs append. A replay of an already covered region must not
  // evict the tail. Keys are the sample ordinal in MP4, the packet offset
  // in Matroska, and the end byte position in ADTS and LOAS.
  unsigned tail = first + count;
  if (count && key <= p->key[(tail - 1) % AAC_HISTORY_RECORDS]) return true;
  p->key[tail % AAC_HISTORY_RECORDS] = key;
  p->state[tail % AAC_HISTORY_RECORDS] = *state;
  if (count < AAC_HISTORY_RECORDS) ++aac_scope.count;
  else aac_scope.first = (first + 1) % AAC_HISTORY_RECORDS;
  return true;
}
#endif
#endif
