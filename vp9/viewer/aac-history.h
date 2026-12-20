// Optional PNS snapshots for a read-only, deny-write FILE. The window's
// workers can share across ReOpenFile handles to one pinned open file.
// A caller-supplied FILE remains isolated. Unbind before closing the FILE.
#ifndef MOONSHOT_VIEWER_AAC_HISTORY_H
#define MOONSHOT_VIEWER_AAC_HISTORY_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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
struct aac_history_pool* aac_history_create(void);
void aac_history_free(struct aac_history_pool* pool);
void aac_history_bind_shared(FILE* file, struct aac_history_pool* pool,
                             struct native_opus_history* opus);
struct native_opus_history* aac_history_opus(FILE* file);
struct matroska_cluster_map;
// Borrow a stamped map from the video session or share a separately
// verified audio-only map across reopens of this pinned file.
typedef const struct matroska_cluster_map* (*aac_directory_reader)(
    FILE*, void*, int64_t, bool (*)(void*), void*);
void aac_history_bind_directory(FILE* file, aac_directory_reader read, void* table);
bool aac_history_directory(FILE* file, int64_t time_ns, bool (*live)(void*), void* context,
                           const struct matroska_cluster_map** out);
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

#ifdef AAC_PCM_IMPLEMENTATION
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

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
  struct mp4_cached_plan* plan;
  struct lc_packet* packets;
  struct matroska_cluster_map* clusters;
};

struct aac_history_pool* aac_history_create(void) {
  return calloc(1, sizeof(struct aac_history_pool));
}

void aac_history_free(struct aac_history_pool* pool) {
  if (!pool) return;
  free(pool->plan);
  free(pool->packets);
  free(pool->clusters);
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

void aac_history_bind_directory(FILE* file, aac_directory_reader read, void* table) {
  if (file && file == aac_scope.file && table) {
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

bool aac_history_mkv(uint64_t token, struct aac_history_cluster* point, bool restore) {
  struct aac_history_pool* p = aac_scope.pool;
  if (!token || token != aac_scope.token || aac_scope.kind != AAC_HISTORY_MKV || !p || !p->lc)
    return false;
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
  if (n < AAC_HISTORY_RECORDS && (!n || (p->lc[n - 1].offset < point->offset &&
                                       p->lc[n - 1].ready_ns <= point->ready_ns))) {
    p->lc[n] = *point;
    ++p->lc_count;
  }
  ReleaseSRWLockExclusive(&p->lock);
  return true;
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
