// Included by matroska_avc_aac.c. Look for Clusters only at structural
// boundaries. A complete valid-looking Cluster can occur inside a compressed
// packet or Void. Checking its first few children would not exclude it.
#include "matroska_cluster_seek.h"

enum {
  CLUSTER_MAP_LIMIT = 16384,
  HEVC_CLUSTER_MAP_LIMIT = 32768,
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

static struct matroska_cluster_map* read_cluster_map(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context, bool allow_unordered) {
  if (!input || !scale || (live && !live(context))) return NULL;
  struct scan* scanner = calloc(1, sizeof(*scanner));
  if (!scanner) return NULL;
  struct matroska_cluster_map* map = NULL;
  struct ebml_stream* stream = &scanner->stream;
  if (!ebml_stream_init(stream, input, CLUSTER_READ_SIZE) ||
      !init_file_size(scanner, input) || !scanner->seekable) goto fail;
  size_t budget = 4u << 20;
  stream->read_budget = &budget;
  // The cancellable HEVC count worker can retain up to 512 KiB of
  // entries. The byte and header budgets still apply independently.
  const size_t limit = allow_unordered ? HEVC_CLUSTER_MAP_LIMIT : CLUSTER_MAP_LIMIT;
  size_t capacity = 0;
  bool header = false, segment = false, need_time = false;
  uint64_t cluster = 0, end = 0;
  for (unsigned i = 0; i < CLUSTER_HEADER_LIMIT; ++i) {
    if (live && !live(context)) goto fail;
    struct ebml_element e;
    int next = ebml_stream_next(stream, &e);
    if (next == 0 && !need_time && map && map->count) {
      free(scanner);
      return map;
    }
    if (next != 1 || e.payload_offset > scanner->file_size ||
        (!e.unknown && e.size > scanner->file_size - e.payload_offset)) goto fail;
    if (need_time && e.depth != 2) goto fail;
    if (!e.depth) {
      if (e.id == EBML_ID_HEADER && !header && !segment) {
        header = true;
      } else if (e.id == EBML_ID_SEGMENT && header && !segment) {
        segment = true;
        if (!ebml_stream_enter(stream, &e)) goto fail;
        continue;
      } else if (e.id != 0xEC && e.id != 0xBF) {
        goto fail;
      }
    } else if (e.depth == 1 && e.id == EBML_ID_CLUSTER && segment) {
      if (map && map->count >= limit) goto fail;
      cluster = e.header_offset;
      end = e.unknown ? 0 : e.payload_offset + e.size;
      need_time = true;
      if (!ebml_stream_enter(stream, &e)) goto fail;
      continue;
    } else if (e.depth == 2 && need_time && e.id == ID_TIMESTAMP) {
      uint64_t ticks;
      if (!read_uint(scanner, &e, &ticks) || ticks > INT64_MAX / scale) goto fail;
      int64_t time = (int64_t)(ticks * scale);
      if (map && time < map->entries[map->count - 1].time_ns) {
        if (!allow_unordered) goto fail;
        map->unordered = true;
      }
      if (!map || map->count == capacity) {
        size_t n = capacity ? capacity * 2 : 128;
        struct matroska_cluster_map* grown = realloc(map, sizeof(*map) + n * sizeof(map->entries[0]));
        if (!grown) goto fail;
        if (!capacity) {
          grown->count = 0;
          grown->unordered = false;
        }
        capacity = n;
        map = grown;
      }
      map->entries[map->count++] = (struct matroska_cluster_entry){time, cluster};
      need_time = false;
      // Only an unsized Cluster needs further child headers to locate
      // its end. ebml_stream_next applies the Matroska schema boundary.
      if (end && !cluster_advance(scanner, end)) goto fail;
      continue;
    } else if (need_time && (e.id == ID_SIMPLE_BLOCK || e.id == ID_BLOCK_GROUP)) {
      goto fail;
    }
    if (e.unknown || !cluster_advance(scanner, e.payload_offset + e.size)) goto fail;
  }
fail:
  free(scanner);
  free(map);
  return NULL;
}

struct matroska_cluster_map* matroska_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context) {
  return read_cluster_map(input, scale, live, context, false);
}

struct matroska_cluster_map* matroska_hevc_cluster_map_read(
    FILE* input, uint64_t scale, bool (*live)(void*), void* context) {
  return read_cluster_map(input, scale, live, context, true);
}
