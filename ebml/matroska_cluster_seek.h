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
  bool unordered;
  struct matroska_cluster_entry entries[];
};

// Reads headers on demand on a seek worker. The caller owns the returned
// immutable map (one free). On failure or cancellation use the full index.
struct matroska_cluster_map* matroska_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context);

// HEVC can validate the entire span of overlapping Cluster times before
// deciding on a restart. Keep entries in physical order even in this case.
struct matroska_cluster_map* matroska_hevc_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context);

#endif
