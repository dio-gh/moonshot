#ifndef MOONSHOT_EBML_STREAM_H
#define MOONSHOT_EBML_STREAM_H

// Include after the generated wuffs-ebml.c with WUFFS_IMPLEMENTATION defined.
#include "../vp9/viewer/moon-trace.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef EBML_STREAM_TOOL_NAME
#define EBML_STREAM_TOOL_NAME "ebmldump"
#endif

enum {
  EBML_DEFAULT_CHUNK_SIZE = 4096,
  EBML_MAX_CHUNK_SIZE = 65536,
  EBML_MAX_DEPTH = 32,
  EBML_ID_HEADER = 0x1A45DFA3,
  EBML_ID_SEGMENT = 0x18538067,
  EBML_ID_CLUSTER = 0x1F43B675,
  EBML_ID_DOC_TYPE = 0x4282,
  EBML_ID_CODEC_ID = 0x86,
};

// Preserve declaration order in all three readers. Ordinary files need
// no allocation. Beyond eight numbers, Wuffs handles duplicate detection
// and per-Block/Cue lookups without rescanning the entire track list.
enum { EBML_INLINE_TRACKS = 8, EBML_MAX_TRACKS = 65536, EBML_TRACK_BYTES = 24 };

struct ebml_tracks {
  uint64_t first[EBML_INLINE_TRACKS];
  uint8_t* data;
  uint32_t count, capacity;
};

// One-based ordinal, zero for absent.
static inline uint32_t ebml_track_find(const struct ebml_tracks* tracks, uint64_t number) {
  if (tracks->count <= EBML_INLINE_TRACKS) {
    for (uint32_t i = 0; i < tracks->count; ++i) {
      if (tracks->first[i] == number) return i + 1;
    }
    return 0;
  }
  wuffs_base__slice_u8 data = wuffs_base__make_slice_u8(
      tracks->data, tracks->count * EBML_TRACK_BYTES);
  uint32_t index = wuffs_ebml__track_find(data, number);
  return index <= tracks->count ? index : 0;
}

// Append an already checked unique number. The C host owns storage.
// Growth is geometric and the largest workspace is 1.5 MiB.
static inline bool ebml_track_append(struct ebml_tracks* tracks, uint64_t number) {
  if (tracks->count < EBML_INLINE_TRACKS) {
    tracks->first[tracks->count++] = number;
    return true;
  }
  if (tracks->count >= EBML_MAX_TRACKS) return false;
  if (tracks->count >= tracks->capacity) {
    uint32_t capacity = tracks->capacity ? 2 * tracks->capacity : 2 * EBML_INLINE_TRACKS;
    uint8_t* data = realloc(tracks->data, capacity * EBML_TRACK_BYTES);
    if (!data) return false;
    tracks->data = data;
    tracks->capacity = capacity;
  }
  wuffs_base__slice_u8 data = wuffs_base__make_slice_u8(
      tracks->data, (tracks->count + 1) * EBML_TRACK_BYTES);
  if (tracks->count == EBML_INLINE_TRACKS) {
    for (uint32_t i = 0; i < EBML_INLINE_TRACKS; ++i) {
      if (!wuffs_ebml__track_insert(data, i, tracks->first[i])) return false;
    }
  }
  if (!wuffs_ebml__track_insert(data, tracks->count, number)) return false;
  ++tracks->count;
  return true;
}

enum ebml_element_kind { EBML_LEAF, EBML_MASTER, EBML_SEGMENT_CHILD };

struct ebml_element_info {
  uint32_t id;
  const char* name;
  enum ebml_element_kind kind;
};

// Only these master types are expanded. The Segment children also serve as
// schema boundaries when a preceding Cluster has unknown size.
static const struct ebml_element_info ebml_elements[] = {
    {0xA3, "SimpleBlock", EBML_LEAF},
    {0xA1, "Block", EBML_LEAF},
    {0xE7, "Timestamp", EBML_LEAF},
    {EBML_ID_HEADER, "EBML", EBML_MASTER},
    {0x4286, "EBMLVersion", EBML_LEAF},
    {0x42F7, "EBMLReadVersion", EBML_LEAF},
    {0x42F2, "EBMLMaxIDLength", EBML_LEAF},
    {0x42F3, "EBMLMaxSizeLength", EBML_LEAF},
    {EBML_ID_DOC_TYPE, "DocType", EBML_LEAF},
    {0x4287, "DocTypeVersion", EBML_LEAF},
    {0x4285, "DocTypeReadVersion", EBML_LEAF},
    {EBML_ID_SEGMENT, "Segment", EBML_MASTER},
    {0x114D9B74, "SeekHead", EBML_SEGMENT_CHILD},
    {0x1549A966, "Info", EBML_SEGMENT_CHILD},
    {0x1654AE6B, "Tracks", EBML_SEGMENT_CHILD},
    {EBML_ID_CLUSTER, "Cluster", EBML_SEGMENT_CHILD},
    {0x1C53BB6B, "Cues", EBML_SEGMENT_CHILD},
    {0x1941A469, "Attachments", EBML_SEGMENT_CHILD},
    {0x1043A770, "Chapters", EBML_SEGMENT_CHILD},
    {0x1254C367, "Tags", EBML_SEGMENT_CHILD},
    {0x4DBB, "Seek", EBML_MASTER},
    {0x53AB, "SeekID", EBML_LEAF},
    {0x53AC, "SeekPosition", EBML_LEAF},
    {0x2AD7B1, "TimestampScale", EBML_LEAF},
    {0x4489, "Duration", EBML_LEAF},
    {0xAE, "TrackEntry", EBML_MASTER},
    {0xD7, "TrackNumber", EBML_LEAF},
    {0x73C5, "TrackUID", EBML_LEAF},
    {0x83, "TrackType", EBML_LEAF},
    {EBML_ID_CODEC_ID, "CodecID", EBML_LEAF},
    {0x63A2, "CodecPrivate", EBML_LEAF},
    {0x56AA, "CodecDelay", EBML_LEAF},
    {0x56BB, "SeekPreRoll", EBML_LEAF},
    {0xE0, "Video", EBML_MASTER},
    {0xB0, "PixelWidth", EBML_LEAF},
    {0xBA, "PixelHeight", EBML_LEAF},
    {0x55B0, "Colour", EBML_MASTER},
    {0x55D0, "MasteringMetadata", EBML_MASTER},
    {0xE1, "Audio", EBML_MASTER},
    {0xB5, "SamplingFrequency", EBML_LEAF},
    {0x9F, "Channels", EBML_LEAF},
    {0x6264, "BitDepth", EBML_LEAF},
    {0x5854, "SilentTracks", EBML_MASTER},
    {0xA0, "BlockGroup", EBML_MASTER},
    {0x9B, "BlockDuration", EBML_LEAF},
    {0xFB, "ReferenceBlock", EBML_LEAF},
    {0x75A2, "DiscardPadding", EBML_LEAF},
    {0x75A1, "BlockAdditions", EBML_MASTER},
    {0xA6, "BlockMore", EBML_MASTER},
    {0xBB, "CuePoint", EBML_MASTER},
    {0xB7, "CueTrackPositions", EBML_MASTER},
    {0x61A7, "AttachedFile", EBML_MASTER},
    {0x45B9, "EditionEntry", EBML_MASTER},
    {0xB6, "ChapterAtom", EBML_MASTER},
    {0x7373, "Tag", EBML_MASTER},
    {0x63C0, "Targets", EBML_MASTER},
    {0x67C8, "SimpleTag", EBML_MASTER},
    {0x6D80, "ContentEncodings", EBML_MASTER},
    {0x6240, "ContentEncoding", EBML_MASTER},
    {0x5031, "ContentEncodingOrder", EBML_LEAF},
    {0x5032, "ContentEncodingScope", EBML_LEAF},
    {0x5033, "ContentEncodingType", EBML_LEAF},
    {0x5034, "ContentCompression", EBML_MASTER},
    {0x4254, "ContentCompAlgo", EBML_LEAF},
    {0x4255, "ContentCompSettings", EBML_LEAF},
    {0x5035, "ContentEncryption", EBML_MASTER},
    {0xEC, "Void", EBML_LEAF},
    {0xBF, "CRC-32", EBML_LEAF},
};

struct ebml_parent {
  uint32_t id;
  bool unknown;
  uint64_t end;
};

static const struct ebml_element_info* ebml_lookup_element(uint32_t id) {
  static const struct ebml_element_info unrecognized = {0, "Unknown",
                                                        EBML_LEAF};
  for (size_t i = 0; i < sizeof ebml_elements / sizeof ebml_elements[0]; i++) {
    if (ebml_elements[i].id == id) {
      return &ebml_elements[i];
    }
  }
  return &unrecognized;
}

static bool ebml_ends_unknown_parent(uint32_t parent_id, uint32_t next_id,
                                     enum ebml_element_kind next_kind) {
  // Global elements cannot end an unknown-sized parent.
  return next_id == EBML_ID_HEADER || next_id == EBML_ID_SEGMENT ||
         (parent_id == EBML_ID_CLUSTER && next_kind == EBML_SEGMENT_CHILD);
}

struct ebml_element {
  uint32_t id;
  uint64_t size;
  bool unknown;
  uint64_t header_offset;
  uint64_t payload_offset;
  size_t depth;
  bool master;
  const char* name;
};

struct ebml_stream {
#ifdef EBML_INTERLEAVED
  struct interleave_ticket shared;
#endif
  // Read this buffer directly when passing a bounded payload to Wuffs.
  wuffs_base__io_buffer src;
  FILE* file;
  // Optional synchronous refill. Return the number of bytes consumed
  // through the output parameter and preserve the original FILE position
  // and EOF semantics of fread. Failure of the reader itself aborts.
  bool (*read_large)(void*, FILE*, uint8_t*, size_t, size_t*);
  void* large_context;
  size_t chunk_size;
  // Optional shared refill cap for discovery and speculative seek windows.
  size_t* read_budget;
  bool (*read_live)(void*);
  void* read_context;
  // After next returns an element, parents[0..depth) is its read-only ancestry.
  size_t depth;
  struct ebml_parent parents[EBML_MAX_DEPTH];
  // Set when a call fails on the input's bytes (an invalid or truncated
  // header, payload or master), as opposed to a read error (io_error).
  bool damaged;
  bool io_error;
  wuffs_ebml__decoder decoder;
  // Integer, signed integer and float payloads (ebml_stream_read_number).
  wuffs_ebml__payload_decoder payload;
  uint8_t buffer[EBML_MAX_CHUNK_SIZE];
};

// The caller owns file. Keep the initialized stream at a stable address.
static bool ebml_stream_init(struct ebml_stream* stream, FILE* file,
                             size_t chunk_size) {
  if (!file || chunk_size < 1 || chunk_size > EBML_MAX_CHUNK_SIZE) {
    fputs(EBML_STREAM_TOOL_NAME ": invalid input or chunk size\n", stderr);
    return false;
  }
#ifdef EBML_INTERLEAVED
  stream->shared = (struct interleave_ticket){0};
#endif
  stream->file = file;
  stream->read_large = NULL;
  stream->large_context = NULL;
  stream->chunk_size = chunk_size;
  stream->read_budget = NULL;
  stream->read_live = NULL;
  stream->read_context = NULL;
  stream->depth = 0;
  stream->src =
      wuffs_base__ptr_u8__writer(stream->buffer, sizeof stream->buffer);
  wuffs_base__status status = wuffs_ebml__decoder__initialize(
      &stream->decoder, sizeof stream->decoder, WUFFS_VERSION, 0);
  if (!status.repr) {
    status = wuffs_ebml__payload_decoder__initialize(
        &stream->payload, sizeof stream->payload, WUFFS_VERSION, 0);
  }
  if (status.repr) {
    fprintf(stderr, EBML_STREAM_TOOL_NAME ": %s\n",
            wuffs_base__status__message(&status));
    return false;
  }
  return true;
}

static bool ebml_stream_refill(struct ebml_stream* stream) {
  wuffs_base__io_buffer* src = &stream->src;
  wuffs_base__io_buffer__compact(src);
  size_t available = wuffs_base__io_buffer__writer_length(src);
  if (available == 0) {
    fputs(EBML_STREAM_TOOL_NAME
          ": decoder requested more input with a full buffer\n",
          stderr);
    stream->io_error = true;
    return false;
  }
  if (available > stream->chunk_size) {
    available = stream->chunk_size;
  }
  if (stream->read_live && !stream->read_live(stream->read_context)) {
    MS_TRACE(EBML_CANCEL, src->meta.pos, src->meta.wi, available, 0);
    stream->io_error = true;
    return false;
  }
  if (stream->read_budget && available > *stream->read_budget) {
    available = *stream->read_budget;
    if (!available) {
      MS_TRACE(EBML_BUDGET, src->meta.pos, src->meta.wi, stream->chunk_size, 0);
      stream->io_error = true;
      return false;
    }
  }
  size_t n;
  uint8_t* dst = wuffs_base__io_buffer__writer_pointer(src);
#ifdef EBML_INTERLEAVED
  uint64_t pos = src->meta.pos + src->meta.wi;
  bool share = available <= INTERLEAVE_READ && !stream->read_large &&
               interleave_eligible(stream->file, &stream->shared);
  if (share && !ferror(stream->file) && !feof(stream->file) &&
      interleave_copy(&stream->shared, pos, dst, available, false)) {
    // Keep the FILE cursor and the parser budget identical to a full read.
    if (file_seek(stream->file, (file_offset_t)(pos + available), SEEK_SET)) {
      interleave_end(stream->shared.epoch);
      stream->io_error = true;
      return false;
    }
    if (stream->read_budget) *stream->read_budget -= available;
    src->meta.wi += available;
    MS_TRACE(EBML_SHARED_HIT, pos, available, 0, 0);
    return true;
  }
#endif
  MS_TRACE(EBML_READ, src->meta.pos + src->meta.wi, available, stream->read_large != NULL,
           stream->read_budget ? *stream->read_budget : UINT64_MAX);
  if (stream->read_large) {
    if (!stream->read_large(stream->large_context, stream->file, dst, available, &n)) {
      MS_TRACE(EBML_READ_FAILED, src->meta.pos + src->meta.wi, available, 1, 0);
      stream->io_error = true;
      return false;
    }
  } else {
    n = fread(dst, 1, available, stream->file);
  }
  if (stream->read_budget) *stream->read_budget -= n;
  src->meta.wi += n;
#ifdef EBML_INTERLEAVED
  if (share && (n != available || ferror(stream->file))) interleave_end(stream->shared.epoch);
#endif
  if (ferror(stream->file)) {
    perror(EBML_STREAM_TOOL_NAME ": read input");
    MS_TRACE(EBML_READ_FAILED, src->meta.pos + src->meta.wi - n, available, 0, n);
    stream->io_error = true;
    return false;
  }
  src->meta.closed = feof(stream->file) != 0;
#ifdef EBML_INTERLEAVED
  if (share && n == INTERLEAVE_READ && interleave_copy(&stream->shared, pos, dst, n, true))
    MS_TRACE(EBML_SHARED_WRITE, pos, n, 0, 0);
#endif
  MS_TRACE(EBML_READ_DONE, src->meta.pos + src->meta.wi - n, n, available, src->meta.closed);
  return true;
}

enum ebml_number { EBML_UINT, EBML_INT, EBML_FLOAT };

// Read the payload of size bytes after an element header as an unsigned
// integer, a signed integer or a float (RFC 8794 sections 7.1 to 7.3) with
// the Wuffs payload decoder. *bits gets the integer, the signed integer's
// two's complement or the float's IEEE 754 binary64 bits. A width the type
// does not allow, or a payload cut short by the end of the input, marks the
// stream damaged.
static inline bool ebml_stream_read_number(struct ebml_stream* stream, uint64_t size,
                                           enum ebml_number kind, uint64_t* bits) {
  wuffs_base__io_buffer* src = &stream->src;
  uint64_t position = wuffs_base__io_buffer__reader_position(src);
  wuffs_base__status status;
  for (;;) {
    status = kind == EBML_UINT
                 ? wuffs_ebml__payload_decoder__read_uint(&stream->payload, src, size)
             : kind == EBML_INT
                 ? wuffs_ebml__payload_decoder__read_int(&stream->payload, src, size)
                 : wuffs_ebml__payload_decoder__read_float(&stream->payload, src, size);
    if (status.repr != wuffs_base__suspension__short_read) {
      break;
    }
    if (!ebml_stream_refill(stream)) {
      break;
    }
  }
  if (!status.repr) {
    *bits = wuffs_ebml__payload_decoder__value(&stream->payload);
    return true;
  }
  // A Wuffs error, or an abandoned suspension, needs a fresh decoder.
  wuffs_base__status reset = wuffs_ebml__payload_decoder__initialize(
      &stream->payload, sizeof stream->payload, WUFFS_VERSION, 0);
  (void)reset;  // It only fails for a mismatched size or version.
  if (status.repr != wuffs_base__suspension__short_read) {
    fprintf(stderr, EBML_STREAM_TOOL_NAME ": %s at offset %" PRIu64 "\n",
            wuffs_base__status__message(&status), position);
    stream->damaged = true;
  }
  return false;
}

// Consume exactly remaining bytes. The caller derives this count from the
// bounded current payload. If supplied, capture has space for that many bytes
// and output is already open for binary writing. Two NULLs skip the bytes.
static bool ebml_stream_consume(struct ebml_stream* stream, uint64_t remaining,
                                uint8_t* capture, FILE* output) {
  wuffs_base__io_buffer* src = &stream->src;
  while (remaining > 0) {
    size_t available = wuffs_base__io_buffer__reader_length(src);
    if (available == 0) {
      if (src->meta.closed) {
        fprintf(stderr,
                EBML_STREAM_TOOL_NAME ": truncated payload at offset %" PRIu64
                                      "\n",
                wuffs_base__io_buffer__reader_position(src));
        stream->damaged = true;
        return false;
      }
      if (!ebml_stream_refill(stream)) {
        return false;
      }
      continue;
    }
    if (remaining < available) {
      available = (size_t)remaining;
    }
    const uint8_t* data = wuffs_base__io_buffer__reader_pointer(src);
    if (output && fwrite(data, 1, available, output) != available) {
      perror(EBML_STREAM_TOOL_NAME ": write payload");
      return false;
    }
    if (capture) {
      memcpy(capture, data, available);
      capture += available;
    }
    src->meta.ri += available;
    remaining -= available;
  }
  return true;
}

// Return 1 at an element's payload, 0 at clean end, or -1 on failure. Before
// calling again, enter a Master or finish consuming the finite payload.
static int ebml_stream_next(struct ebml_stream* stream,
                            struct ebml_element* element) {
  // A scan can jump over very large payloads between refills. Check the
  // generation here too, including nested metadata walks.
  if (stream->read_live && !stream->read_live(stream->read_context)) {
    stream->io_error = true;
    return -1;
  }
  wuffs_base__io_buffer* src = &stream->src;
  struct ebml_parent* parents = stream->parents;
  size_t depth = stream->depth;
  uint64_t position = wuffs_base__io_buffer__reader_position(src);
  while (depth && position == parents[depth - 1].end) {
    depth--;
  }
  uint64_t limit = depth ? parents[depth - 1].end : UINT64_MAX;

  wuffs_base__status status;
  for (;;) {
    status = wuffs_ebml__decoder__read_header(&stream->decoder, src, limit);
    if (status.repr != wuffs_base__suspension__short_read) {
      break;
    }
    if (src->meta.closed) {
      fprintf(stderr,
              EBML_STREAM_TOOL_NAME ": truncated header at offset %" PRIu64
                                    "\n",
              position);
      stream->damaged = true;
      return -1;
    }
    if (!ebml_stream_refill(stream)) {
      return -1;
    }
  }
  if (status.repr == wuffs_base__note__end_of_data) {
    for (size_t i = 0; i < depth; i++) {
      if (!parents[i].unknown) {
        fprintf(stderr,
                EBML_STREAM_TOOL_NAME ": truncated master 0x%" PRIX32
                                      " at offset %" PRIu64
                                      " (expected end %" PRIu64 ")\n",
                parents[i].id, wuffs_base__io_buffer__reader_position(src),
                parents[i].end);
        stream->damaged = true;
        return -1;
      }
    }
    return 0;
  }
  if (status.repr) {
    fprintf(stderr,
            EBML_STREAM_TOOL_NAME ": header at offset %" PRIu64 ": %s\n",
            position, wuffs_base__status__message(&status));
    stream->damaged = true;
    return -1;
  }

  uint32_t id = wuffs_ebml__decoder__element_id(&stream->decoder);
  bool unknown = wuffs_ebml__decoder__unknown_size(&stream->decoder) != 0;
  uint64_t header_offset = wuffs_ebml__decoder__header_offset(&stream->decoder);
  const struct ebml_element_info* info = ebml_lookup_element(id);
  while (depth && parents[depth - 1].unknown &&
         ebml_ends_unknown_parent(parents[depth - 1].id, id, info->kind)) {
    depth--;
  }
  if (depth && (id == EBML_ID_HEADER || id == EBML_ID_SEGMENT)) {
    fprintf(stderr,
            EBML_STREAM_TOOL_NAME ": root element 0x%" PRIX32
                                  " inside a finite master at offset %" PRIu64
                                  "\n",
            id, header_offset);
    stream->damaged = true;
    return -1;
  }
  if (unknown && id != EBML_ID_SEGMENT &&
      !(id == EBML_ID_CLUSTER && depth == 1 &&
        parents[0].id == EBML_ID_SEGMENT)) {
    fprintf(stderr,
            EBML_STREAM_TOOL_NAME
            ": unsupported unknown-size element 0x%" PRIX32
            " at offset %" PRIu64 "\n",
            id, header_offset);
    stream->damaged = true;
    return -1;
  }

  stream->depth = depth;
  *element = (struct ebml_element){
      .id = id,
      .size = wuffs_ebml__decoder__payload_size(&stream->decoder),
      .unknown = unknown,
      .header_offset = header_offset,
      .payload_offset = wuffs_ebml__decoder__payload_offset(&stream->decoder),
      .depth = depth,
      .master = info->kind != EBML_LEAF,
      .name = info->name,
  };
  MS_TRACE(EBML_ELEMENT, element->id, header_offset, element->size, depth);
  return 1;
}

// Call at the payload start of the Master returned by ebml_stream_next.
static bool ebml_stream_enter(struct ebml_stream* stream,
                              const struct ebml_element* element) {
  size_t depth = stream->depth;
  if (!element->master || element->depth != depth ||
      element->payload_offset !=
          wuffs_base__io_buffer__reader_position(&stream->src)) {
    fputs(EBML_STREAM_TOOL_NAME ": cannot enter master at current position\n",
          stderr);
    return false;
  }
  if (depth == EBML_MAX_DEPTH) {
    fprintf(stderr,
            EBML_STREAM_TOOL_NAME ": nesting exceeds %d at offset %" PRIu64
                                  "\n",
            EBML_MAX_DEPTH, element->header_offset);
    return false;
  }
  // The Wuffs header reader checked that a finite payload fits in its parent.
  uint64_t end = element->unknown
                     ? (depth ? stream->parents[depth - 1].end : UINT64_MAX)
                     : element->payload_offset + element->size;
  stream->parents[depth] =
      (struct ebml_parent){element->id, element->unknown, end};
  stream->depth++;
  return true;
}

// Resynchronize after damaged data as FFmpeg's matroska_resync does: from the
// current reader position, which the caller has set, find the next Matroska
// Top-Level Element ID (the Wuffs decoder's find_level1) and continue there
// as a child of a Segment of unknown size. Returns 1 at that ID, 0 when the
// input ends first, or -1 on a read error. The decoder is reinitialized
// first, since a Wuffs error status disables it.
static inline int ebml_stream_resync(struct ebml_stream* stream,
                                     bool lenient_ids, uint64_t* found) {
  wuffs_base__status status = wuffs_ebml__decoder__initialize(
      &stream->decoder, sizeof stream->decoder, WUFFS_VERSION, 0);
  if (status.repr) {
    return -1;
  }
  wuffs_ebml__decoder__set_lenient_element_ids(&stream->decoder, lenient_ids);
  stream->damaged = false;
  for (;;) {
    status = wuffs_ebml__decoder__find_level1(&stream->decoder, &stream->src);
    if (status.repr != wuffs_base__suspension__short_read) {
      break;
    }
    if (!ebml_stream_refill(stream)) {
      return -1;
    }
  }
  if (status.repr == wuffs_base__note__end_of_data) {
    return 0;
  }
  if (status.repr) {
    return -1;
  }
  *found = wuffs_ebml__decoder__header_offset(&stream->decoder);
  stream->depth = 1;
  stream->parents[0] =
      (struct ebml_parent){EBML_ID_SEGMENT, true, UINT64_MAX};
  return 1;
}

#endif
