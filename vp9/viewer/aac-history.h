// Optional PNS snapshots for one worker's read-only, deny-write FILE.
// An owner must unbind on the same thread before closing its handle. Only
// the viewer's _wfopen_s(..., L"rb") workers bind. No implicit cache for
// caller-supplied streams, memory buffers or pathnames.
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
uint64_t aac_history_track(FILE* file, unsigned kind, uint64_t track);
// Cache the state immediately after a complete LC unit. A miss requires
// parsing its spectral syntax and advancing the generator in Wuffs.
bool aac_history_step(uint64_t token, uint64_t key, bool restart, uint32_t* state);

#ifdef AAC_PCM_IMPLEMENTATION
struct aac_history_points {
  uint64_t key[AAC_HISTORY_RECORDS];
  uint32_t state[AAC_HISTORY_RECORDS];
};

static __declspec(thread) struct {
  FILE* file;
  struct aac_history_points* points;
  uint64_t token, track;
  unsigned kind, first, count;
} aac_scope;

void aac_history_unbind(void) {
  free(aac_scope.points);
  aac_scope.points = NULL;
  aac_scope.file = NULL;
  aac_scope.kind = 0;
  aac_scope.first = aac_scope.count = 0;
}

void aac_history_bind(FILE* file) {
  aac_history_unbind();
  aac_scope.file = file;
}

uint64_t aac_history_track(FILE* file, unsigned kind, uint64_t track) {
  if (!file || file != aac_scope.file || !kind) return 0;
  if (!aac_scope.points) {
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

bool aac_history_step(uint64_t token, uint64_t key, bool restart, uint32_t* state) {
  struct aac_history_points* p = aac_scope.points;
  if (!token || token != aac_scope.token || !p) return false;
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
