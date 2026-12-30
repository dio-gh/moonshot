#ifndef MOONSHOT_MATROSKA_CLUSTER_SEEK_H
#define MOONSHOT_MATROSKA_CLUSTER_SEEK_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

// A Cluster timestamp is a planning hint, never a keyframe or a frame PTS.
// Only offsets reached by walking the Segment's children are eligible.
struct matroska_cluster_entry {
  int64_t time_ns;
  uint64_t offset;
};

struct matroska_cluster_map {
  size_t count;
  uint64_t chapters_offset;
  size_t chapters_size;
  bool unordered;
  struct matroska_cluster_entry entries[];
};

// Reads headers on the count worker. The caller owns the returned
// immutable map (one free). On failure or cancellation use the full index.
struct matroska_cluster_map* matroska_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context);

// HEVC can validate the entire span of overlapping Cluster times before
// deciding on a restart. Keep entries in physical order even in this case.
struct matroska_cluster_map* matroska_hevc_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context);

// The observer sees the verified physical prefix at each new Timestamp.
// Its borrowed pointer expires on return. No Cue positions enter this walk.
enum matroska_walk_mode {
  MATROSKA_WALK_ORDERED,
  MATROSKA_WALK_HEVC,
  // Keep the ordinary size limit. Only physical membership is usable
  // after a reversal, never an ordered search over Cluster clocks.
  MATROSKA_WALK_PHYSICAL,
};
enum { MATROSKA_WALK_MAX_CLUSTERS = 32768 };
struct matroska_cluster_map* matroska_cluster_map_observe(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context, enum matroska_walk_mode mode,
    void (*observe)(void*, const struct matroska_cluster_map*), void* observer);

// Single owner, single logical scan, one immutable budget. The optional
// watermarks only pause it. They never supply an offset to seek or parse.
// The walk owns neither the input handle nor the callbacks. Keep those
// alive and do not reposition the file before finish.
struct matroska_cluster_walk;
struct matroska_cluster_walk* matroska_cluster_walk_begin(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context, enum matroska_walk_mode mode,
    void (*observe)(void*, const struct matroska_cluster_map*), void* observer);
void matroska_cluster_walk_step(struct matroska_cluster_walk* walk, uint64_t through);
// Offer a raw refill from an independent same-file handle. No-op unless
// the walk already reached this exact offset and needs a full refill.
bool matroska_cluster_walk_offer(struct matroska_cluster_walk* walk, FILE* source,
                                  uint64_t offset, const uint8_t* bytes, size_t size);
// Advance the same walk past the watermark of another reader. Unlike
// the lifetime callback, yielding at a header leaves the walk resumable.
// Returns true only at EOF or permanent refusal. Finish still owns cleanup.
bool matroska_cluster_walk_ahead(struct matroska_cluster_walk* walk,
    bool (*keep_going)(void*), void* context);
struct matroska_cluster_map* matroska_cluster_walk_finish(struct matroska_cluster_walk* walk);

#endif
