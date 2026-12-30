// Included by matroska_avc_aac.c. Look for Clusters only at structural
// boundaries. A complete valid-looking Cluster can occur inside a compressed
// packet or Void. Checking its first few children would not exclude it.
#include "matroska_cluster_seek.h"

enum {
  CLUSTER_MAP_LIMIT = 16384,
  CLUSTER_HEADER_LIMIT = 65536,
  CLUSTER_READ_SIZE = 128,
};

// Skip packet data with a seek, even for small Clusters. Keep the stream's
// read-ahead when the next header is already buffered.
static bool cluster_advance(struct scan* scanner, uint64_t end) {
  wuffs_base__io_buffer* src = &scanner->stream.src;
  uint64_t now = wuffs_base__io_buffer__reader_position(src);
  if (end < now || end > scanner->file_size) return false;
  if (end - now <= src->meta.wi - src->meta.ri) {
    src->meta.ri += (size_t)(end - now);
    return true;
  }
  return seek_input(scanner, end);
}

struct matroska_cluster_walk {
  struct scan scanner;
  struct matroska_cluster_map* map;
  size_t capacity, budget, limit;
  unsigned headers;
  uint64_t scale, cluster, end;
  bool header, segment, need_time, seen_chapters, allow_unordered, done;
  bool (*live)(void*);
  void* context;
  void (*observe)(void*, const struct matroska_cluster_map*);
  void* observer;
};

struct matroska_cluster_walk* matroska_cluster_walk_begin(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context, enum matroska_walk_mode mode,
    void (*observe)(void*, const struct matroska_cluster_map*), void* observer) {
  if (!input || !scale || (live && !live(context))) return NULL;
  struct matroska_cluster_walk* w = calloc(1, sizeof(*w));
  if (!w) return NULL;
  struct scan* scanner = &w->scanner;
  if (!ebml_stream_init(&scanner->stream, input, CLUSTER_READ_SIZE) ||
      !init_file_size(scanner, input) || !scanner->seekable) {
    free(w);
    return NULL;
  }
  w->budget = 4u << 20;
  scanner->stream.read_budget = &w->budget;
  w->limit = mode == MATROSKA_WALK_HEVC ? MATROSKA_WALK_MAX_CLUSTERS : CLUSTER_MAP_LIMIT;
  w->scale = scale;
  w->live = live;
  w->context = context;
  w->allow_unordered = mode == MATROSKA_WALK_HEVC || mode == MATROSKA_WALK_PHYSICAL;
  w->observe = observe;
  w->observer = observer;
  return w;
}

static void cluster_step(struct matroska_cluster_walk* w, uint64_t through,
                         bool (*keep_going)(void*), void* context) {
  if (!w || w->done) return;
  struct scan* scanner = &w->scanner;
  struct ebml_stream* stream = &scanner->stream;
  while (w->headers < CLUSTER_HEADER_LIMIT) {
    // A sequential reader may already have warmed this part of the file.
    // Always use the next structural boundary, even for a bogus watermark.
    if (wuffs_base__io_buffer__reader_position(&stream->src) > through) return;
    // A superseded seek gives the parser back at a complete element
    // boundary. Neither the header nor read budget restarts on handoff.
    if (keep_going && !keep_going(context)) return;
    if (w->live && !w->live(w->context)) goto fail;
    ++w->headers;
    struct ebml_element e;
    int next = ebml_stream_next(stream, &e);
    if (next == 0 && !w->need_time && w->map && w->map->count) {
      MS_TRACE(MKV_DIRECTORY_END, w->headers, w->map->count, w->budget, w->map->unordered);
      w->done = true;
      return;
    }
    if (next != 1 || e.payload_offset > scanner->file_size ||
        (!e.unknown && e.size > scanner->file_size - e.payload_offset)) goto fail;
    if (w->need_time && e.depth != 2) goto fail;
    if (!e.depth) {
      if (e.id == EBML_ID_HEADER && !w->header && !w->segment) {
        w->header = true;
      } else if (e.id == EBML_ID_SEGMENT && w->header && !w->segment) {
        w->segment = true;
        if (!ebml_stream_enter(stream, &e)) goto fail;
        continue;
      } else if (e.id != 0xEC && e.id != 0xBF) {
        goto fail;
      }
    } else if (e.depth == 1 && e.id == ID_CHAPTERS && w->segment) {
      // Only a unique, late, structurally located payload can supply
      // optional labels. Early chapters belong to the initial survey.
      if (w->map) {
        w->map->chapters_offset = e.payload_offset;
        w->map->chapters_size = !w->seen_chapters && !e.unknown && e.size <= MAX_SEEK_METADATA
                                    ? (size_t)e.size : 0;
      }
      w->seen_chapters = true;
    } else if (e.depth == 1 && e.id == EBML_ID_CLUSTER && w->segment) {
      if (w->map && w->map->count >= w->limit) goto fail;
      w->cluster = e.header_offset;
      w->end = e.unknown ? 0 : e.payload_offset + e.size;
      w->need_time = true;
      if (!ebml_stream_enter(stream, &e)) goto fail;
      continue;
    } else if (e.depth == 2 && w->need_time && e.id == ID_TIMESTAMP) {
      uint64_t ticks;
      if (!read_uint(scanner, &e, &ticks) || ticks > INT64_MAX / w->scale) goto fail;
      int64_t time = (int64_t)(ticks * w->scale);
      if (w->map && time < w->map->entries[w->map->count - 1].time_ns) {
        w->map->unordered = true;
        if (!w->allow_unordered) {
          if (w->observe) w->observe(w->observer, w->map);
          goto fail;
        }
      }
      if (!w->map || w->map->count == w->capacity) {
        size_t n = w->capacity ? w->capacity * 2 : 128;
        size_t bytes = sizeof(*w->map) + n * sizeof(w->map->entries[0]);
        struct matroska_cluster_map* grown = realloc(w->map, bytes);
        if (!grown) goto fail;
        if (!w->capacity) {
          grown->count = 0;
          grown->chapters_offset = 0;
          grown->chapters_size = 0;
          grown->unordered = false;
        }
        w->capacity = n;
        w->map = grown;
      }
      MS_TRACE(MKV_DIRECTORY_ENTRY, w->map->count, w->cluster, time, w->budget);
      w->map->entries[w->map->count++] = (struct matroska_cluster_entry){time, w->cluster};
      if (w->observe) w->observe(w->observer, w->map);
      w->need_time = false;
      // Only an unsized Cluster needs further child headers to locate
      // its end. ebml_stream_next applies the Matroska schema boundary.
      if (w->end && !cluster_advance(scanner, w->end)) goto fail;
      continue;
    } else if (w->need_time && (e.id == ID_SIMPLE_BLOCK || e.id == ID_BLOCK_GROUP)) {
      goto fail;
    }
    if (e.unknown || !cluster_advance(scanner, e.payload_offset + e.size)) goto fail;
  }
fail:
  MS_TRACE(MKV_DIRECTORY_FAILED, w->headers, w->map ? w->map->count : 0, w->budget, w->need_time);
  free(w->map);
  w->map = NULL;
  w->done = true;
}

void matroska_cluster_walk_step(struct matroska_cluster_walk* w, uint64_t through) {
  cluster_step(w, through, NULL, NULL);
}

bool matroska_cluster_walk_offer(struct matroska_cluster_walk* w, FILE* source,
                                  uint64_t offset, const uint8_t* bytes, size_t size) {
  if (!w || w->done || !w->segment || w->need_time || !bytes || !source ||
      size < CLUSTER_READ_SIZE || w->budget < CLUSTER_READ_SIZE) return false;
  struct scan* scanner = &w->scanner;
  struct ebml_stream* stream = &scanner->stream;
  wuffs_base__io_buffer* src = &stream->src;
  // Equivalent to one ordinary 128-byte refill. Never move the logical
  // position, grant trust to a Cue or waive the independent Wuffs parse.
  // The directory can retain ownership across a foreground handoff.
  if (source == stream->file || stream->io_error || src->meta.closed ||
      src->meta.wi != src->meta.ri || offset != wuffs_base__io_buffer__reader_position(src) ||
      offset > scanner->file_size || scanner->file_size - offset < CLUSTER_READ_SIZE) return false;
  if (!seek_input(scanner, offset + CLUSTER_READ_SIZE)) {
    // Never let an uncertain physical file position feed an index.
    free(w->map);
    w->map = NULL;
    w->done = true;
    return false;
  }
  memcpy(src->data.ptr, bytes, CLUSTER_READ_SIZE);
  src->meta = wuffs_base__make_io_buffer_meta(CLUSTER_READ_SIZE, 0, offset, false);
  w->budget -= CLUSTER_READ_SIZE;
  MS_TRACE(MKV_DIRECTORY_LOAN, offset, CLUSTER_READ_SIZE, w->budget, 0);
  return true;
}

bool matroska_cluster_walk_ahead(struct matroska_cluster_walk* w,
    bool (*keep_going)(void*), void* context) {
  cluster_step(w, UINT64_MAX, keep_going, context);
  return w && w->done;
}

struct matroska_cluster_map* matroska_cluster_walk_finish(struct matroska_cluster_walk* w) {
  if (!w) return NULL;
  matroska_cluster_walk_step(w, UINT64_MAX);
  struct matroska_cluster_map* map = w->map;
  free(w);
  return map;
}

struct matroska_cluster_map* matroska_cluster_map_observe(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context, enum matroska_walk_mode mode,
    void (*observe)(void*, const struct matroska_cluster_map*), void* observer) {
  return matroska_cluster_walk_finish(matroska_cluster_walk_begin(
      input, scale, live, context, mode, observe, observer));
}

struct matroska_cluster_map* matroska_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context) {
  return matroska_cluster_map_observe(input, scale, live, context, MATROSKA_WALK_ORDERED, NULL, NULL);
}

struct matroska_cluster_map* matroska_hevc_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context) {
  return matroska_cluster_map_observe(input, scale, live, context, MATROSKA_WALK_HEVC, NULL, NULL);
}
