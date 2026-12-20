#include "opuswebm.h"

#include <math.h>
#include <stdlib.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <wchar.h>
#include <windows.h>
#endif

// For a standalone Opus tool this unit owns generated EBML and core Wuffs.
// The VP9 viewer already links both implementations in its video units.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_NONMONOLITHIC
#ifndef OPUS_WEBM_SHARED_WUFFS
#define WUFFS_CONFIG__MODULE__BASE__CORE
#define WUFFS_CONFIG__MODULE__EBML
#endif
#include "wuffs-ebml.c"
// The native, reference and CELT tools link their generated packet
// implementation in another unit. The demux-only test embeds just packet.
#if defined(OPUS_WEBM_PACKET_ONLY)
#define WUFFS_CONFIG__MODULE__OPUS
#include "wuffs-opus-packet.c"
#elif defined(OPUS_WEBM_REFERENCE)
#include "wuffs-opus-head.c"
#elif defined(OPUS_WEBM_ENERGY)
#include "wuffs-opus-energy.c"
#else
#include "wuffs-opus-native.c"
#endif
#define EBML_STREAM_TOOL_NAME "opuswebm"
#include "../ebml/ebml_stream.h"
#include "../ebml/ebml_lacing.h"
#include "../ebml/matroska_ticks.h"
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
// The packet scanner's ContentEncodings (ebml/matroska_content.c): header
// stripping, zlib, bzlib and LZO1X, undone in Wuffs. Builds without it
// refuse an Opus track with ContentEncodings.
#include "../ebml/matroska_content.h"
#endif

enum {
  ID_EBML_VERSION = 0x4286,
  ID_EBML_READ_VERSION = 0x42F7,
  ID_DOC_TYPE_VERSION = 0x4287,
  ID_DOC_TYPE_READ_VERSION = 0x4285,
  ID_SEEK_HEAD = 0x114D9B74,
  ID_SEEK = 0x4DBB,
  ID_SEEK_ID = 0x53AB,
  ID_SEEK_POSITION = 0x53AC,
  ID_INFO = 0x1549A966,
  ID_TIMESTAMP_SCALE = 0x2AD7B1,
  ID_MUXING_APP = 0x4D80,
  ID_TRACKS = 0x1654AE6B,
  ID_TRACK_ENTRY = 0xAE,
  ID_TRACK_NUMBER = 0xD7,
  ID_TRACK_TYPE = 0x83,
  ID_FLAG_ENABLED = 0xB9,
  ID_FLAG_LACING = 0x9C,
  ID_CODEC_PRIVATE = 0x63A2,
  ID_CODEC_DELAY = 0x56AA,
  ID_SEEK_PRE_ROLL = 0x56BB,
  ID_TRACK_TIMESTAMP_SCALE = 0x23314F,
  ID_TRACK_OFFSET = 0x537F,
  ID_CONTENT_ENCODINGS = 0x6D80,
  ID_CONTENT_ENCODING = 0x6240,
  ID_CONTENT_ENCODING_ORDER = 0x5031,
  ID_CONTENT_ENCODING_SCOPE = 0x5032,
  ID_CONTENT_ENCODING_TYPE = 0x5033,
  ID_CONTENT_COMPRESSION = 0x5034,
  ID_CONTENT_COMP_ALGO = 0x4254,
  ID_CONTENT_COMP_SETTINGS = 0x4255,
  ID_TIMESTAMP = 0xE7,
  ID_SIMPLE_BLOCK = 0xA3,
  ID_BLOCK_GROUP = 0xA0,
  ID_BLOCK = 0xA1,
  ID_DISCARD_PADDING = 0x75A2,
  ID_CODEC_STATE = 0xA4,
  TRACK_AUDIO = 2,
  DEFAULT_TIMESTAMP_SCALE = 1000000,
#ifdef WUFFS_VIEWER_MP4_AUDIO
  INDEXED_CHUNK_SIZE = 32768,
#endif
  // FFmpeg reads any number of TrackEntries and, by default, up to 1000
  // streams (AVFormatContext.max_streams). The table grows to this many.
  MAX_TRACKS = 65536,
  // RFC 8486 permits an OpusHead demixing matrix up to this page budget.
  MAX_CODEC_PRIVATE = 65025,
  MAX_BLOCK = 16 * 1024 * 1024,
};

const char opus_webm_no_track[] = "no Opus audio track";
const char opus_webm_stopped[] = "Opus demux stopped";
static const char transport_error[] = "cannot read EBML input";

struct opus_track_entry {
  struct opus_webm_track track;
  uint64_t type;
  uint32_t seen;
  // TrackTimestampScale, 1.0 below 0.01 as in FFmpeg.
  double time_scale;
  bool is_opus;
  bool disabled;
  bool unsupported;
  // The last CodecPrivate exceeds MAX_CODEC_PRIVATE.
  bool private_oversized;
  bool has_encodings;
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
  struct matroska_content_encodings content;
#endif
  uint8_t codec_private[MAX_CODEC_PRIVATE];
};

struct opus_block_group {
  bool has_block;
  bool has_padding;
  bool has_codec_state;
  bool invisible;
  uint32_t lacing;
  uint64_t track;
  int32_t delta;
  int64_t padding;
  size_t size;
};

struct opus_reader {
  struct ebml_stream stream;
  wuffs_ebml__block_decoder block;
  wuffs_opus__packet timing;
  void* context;
  opus_webm_track_fn on_track;
  opus_webm_packet_fn on_packet;
  bool (*keep_going)(void*);
#ifdef WUFFS_VIEWER_MP4_AUDIO
  opus_webm_checkpoint_fn checkpoint;
  uint64_t file_size, last_skip_end;
  bool checkpoint_ready;
#endif
  uint64_t timestamp_scale;
  uint64_t cluster_timestamp;
  uint64_t segment_start;
  uint64_t metadata_position[2];  // Info and Tracks, relative to Segment.
  uint64_t indexed_position[2];
  unsigned indexed;
  unsigned seek_fields;
  uint64_t seek_id;
  uint64_t seek_position;
  uint64_t selected_track;
  bool lavf_timestamps;
  uint64_t wanted_track;  // Nonzero: only this TrackNumber may be selected.
  double track_scale;
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
  struct matroska_frame_decoder content;
  bool encoded;
  uint8_t* decoded;
  size_t decoded_capacity;
#endif
  uint64_t* track_numbers;
  size_t num_tracks;
  size_t track_capacity;
  bool saw_header;
  bool saw_doctype;
  unsigned seen_versions;
  uint64_t versions[4];  // EBML write/read, then DocType write/read.
  bool saw_segment;
  bool saw_info;
  bool saw_scale;
  bool saw_tracks;
  bool saw_cluster;
  bool saw_cluster_timestamp;
  bool in_cluster;
  bool in_seek;
  bool tracks_ready;
  bool info_ready;
  FILE* pending;
  bool pending_cluster;
  bool in_track;
  bool in_group;
  struct opus_track_entry entry;
  // FFmpeg ignores FlagEnabled: the first disabled Opus TrackEntry, which
  // plays only when no enabled audio track exists (select_fallback).
  struct opus_track_entry fallback;
  bool has_fallback;
  bool saw_enabled_audio;
  struct opus_block_group group;
  uint8_t* block_data;
  size_t block_capacity;
};

static bool continuing(const struct opus_reader* reader) {
  return !reader->keep_going || reader->keep_going(reader->context);
}

static const char* enter(struct opus_reader* reader,
                         const struct ebml_element* element) {
  return ebml_stream_enter(&reader->stream, element) ? NULL : transport_error;
}

static const char* consume(struct opus_reader* reader,
                           uint64_t size,
                           uint8_t* capture) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
  // Only the pinned viewer file admits jumps. The Wuffs element header
  // already checked the parent limit. Keep the stream path on truncation.
  if (!capture && reader->file_size && size >= INDEXED_CHUNK_SIZE) {
    wuffs_base__io_buffer* src = &reader->stream.src;
    uint64_t pos = wuffs_base__io_buffer__reader_position(src);
    if (pos <= reader->file_size && size <= reader->file_size - pos) {
      if (!continuing(reader)) return opus_webm_stopped;
      if (_fseeki64(reader->stream.file, (int64_t)(pos + size), SEEK_SET)) return transport_error;
      // As in the Matroska indexer, adapt to twice the inter-frame gap.
      // Avoid reading 32 KiB of video per Block while keeping larger
      // refills for dense runs of audio or closely spaced small frames.
      uint64_t gap = pos - reader->last_skip_end;
      reader->stream.chunk_size = gap < INDEXED_CHUNK_SIZE / 2
          ? 4096 + (((size_t)gap * 2) & ~(size_t)4095) : INDEXED_CHUNK_SIZE;
      reader->last_skip_end = pos + size;
      src->meta = (wuffs_base__io_buffer_meta){.pos = pos + size};
      return NULL;
    }
  }
  if (reader->file_size && size > reader->stream.chunk_size)
    reader->stream.chunk_size = INDEXED_CHUNK_SIZE;
#endif
  while (size) {
    if (!continuing(reader)) {
      return opus_webm_stopped;
    }
    // Bound the bytes consumed with each cancellation check, even for
    // unrelated tracks, Attachments, and other skipped elements.
    size_t chunk =
        size > EBML_MAX_CHUNK_SIZE ? EBML_MAX_CHUNK_SIZE : (size_t)size;
    if (!ebml_stream_consume(&reader->stream, chunk, capture, NULL)) {
      return transport_error;
    }
    if (capture) {
      capture += chunk;
    }
    size -= chunk;
  }
  return NULL;
}

// The Wuffs payload decoder reads the integer (ebml_stream.h): unsigned, or
// signed and sign-extended to 64 bits in two's complement.
static const char* read_integer(struct opus_reader* reader,
                                const struct ebml_element* element,
                                uint64_t* value,
                                bool sign_extend) {
  if (element->size > 8) {
    return "oversized Matroska integer";
  }
  if (!continuing(reader)) {
    return opus_webm_stopped;
  }
  return ebml_stream_read_number(&reader->stream, element->size,
                                 sign_extend ? EBML_INT : EBML_UINT, value)
             ? NULL
             : transport_error;
}

// EBML ASCII strings may be padded at the end with zero bytes.
static const char* read_label(struct opus_reader* reader,
                              const struct ebml_element* element,
                              uint8_t* value,
                              size_t width,
                              bool* fits) {
  memset(value, 0, width);
  size_t prefix = element->size < width ? (size_t)element->size : width;
  const char* error = consume(reader, prefix, value);
  uint64_t remaining = element->size - prefix;
  *fits = true;
  uint8_t suffix[256];
  while (!error && remaining && *fits) {
    size_t size = remaining < sizeof suffix ? (size_t)remaining : sizeof suffix;
    error = consume(reader, size, suffix);
    if (error) {
      return error;
    }
    for (size_t i = 0; i < size; ++i) {
      *fits &= suffix[i] == 0;
    }
    remaining -= size;
  }
  return error ? error : consume(reader, remaining, NULL);
}

static uint32_t track_field_bit(uint32_t id) {
  switch (id) {
    case ID_TRACK_NUMBER:
      return 1u << 0;
    case ID_TRACK_TYPE:
      return 1u << 1;
    case EBML_ID_CODEC_ID:
      return 1u << 2;
    case ID_CODEC_PRIVATE:
      return 1u << 3;
    case ID_CODEC_DELAY:
      return 1u << 4;
    case ID_SEEK_PRE_ROLL:
      return 1u << 5;
    case ID_FLAG_LACING:
      return 1u << 6;
    case ID_TRACK_TIMESTAMP_SCALE:
      return 1u << 7;
    case ID_TRACK_OFFSET:
      return 1u << 8;
    case ID_CONTENT_ENCODINGS:
      return 1u << 9;
    case ID_FLAG_ENABLED:
      return 1u << 10;
    default:
      return 0;
  }
}

static const char* read_track_field(struct opus_reader* reader,
                                    const struct ebml_element* element) {
  struct opus_track_entry* entry = &reader->entry;
  uint32_t id = element->id;
  // A repeated field replaces the earlier one, as in FFmpeg's ebml_parse;
  // seen records which were present.
  entry->seen |= track_field_bit(id);
  switch (id) {
    case ID_TRACK_NUMBER:
      return read_integer(reader, element, &entry->track.number, false);
    case ID_TRACK_TYPE:
      return read_integer(reader, element, &entry->type, false);
    case ID_CODEC_DELAY:
      entry->track.has_codec_delay = true;
      return read_integer(reader, element, &entry->track.codec_delay_ns, false);
    case ID_SEEK_PRE_ROLL:
      return read_integer(reader, element, &entry->track.seek_preroll_ns,
                          false);
    case EBML_ID_CODEC_ID: {
      uint8_t codec_id[6];
      bool fits;
      const char* error =
          read_label(reader, element, codec_id, sizeof codec_id, &fits);
      if (!error) {
        entry->is_opus =
            fits && memcmp(codec_id, "A_OPUS", sizeof codec_id) == 0;
      }
      return error;
    }
    case ID_CODEC_PRIVATE:
      entry->private_oversized = element->size > sizeof entry->codec_private;
      if (!entry->private_oversized) {
        entry->track.codec_private = entry->codec_private;
        entry->track.codec_private_len = (size_t)element->size;
        return consume(reader, element->size, entry->codec_private);
      }
      break;
    case ID_CONTENT_ENCODINGS:
      entry->has_encodings = true;
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
      return enter(reader, element);
#else
      break;
#endif
    case ID_TRACK_OFFSET:
      // RFC 9559 gives TrackOffset maxver 0, in no Matroska version, and
      // FFmpeg ignores it: so does this reader, whatever its value.
      break;
    case ID_TRACK_TIMESTAMP_SCALE: {
      // FFmpeg's ebml_read_float: an empty element is the default, 1.0.
      // The Wuffs payload decoder widens a binary32 exactly to binary64.
      uint64_t bits;
      if (element->size != 0 && element->size != 4 && element->size != 8) {
        return "invalid Matroska TrackTimestampScale";
      }
      if (!continuing(reader)) {
        return opus_webm_stopped;
      }
      if (!ebml_stream_read_number(&reader->stream, element->size, EBML_FLOAT,
                                   &bits)) {
        return transport_error;
      }
      if (element->size) {
        memcpy(&entry->time_scale, &bits, sizeof entry->time_scale);
      } else {
        entry->time_scale = 1.0;
      }
      // FFmpeg takes a scale below 0.01 as 1.0; its time base needs a
      // finite one.
      if (entry->time_scale < 0.01) {
        entry->time_scale = 1.0;
      }
      return NULL;
    }
    case ID_FLAG_LACING:
    case ID_FLAG_ENABLED: {
      uint64_t value;
      const char* error = read_integer(reader, element, &value, false);
      if (error) {
        return error;
      }
      // FFmpeg reads laced Blocks whatever FlagLacing says, and takes any
      // nonzero FlagEnabled as set.
      if (id == ID_FLAG_ENABLED) {
        entry->disabled = element->size && value == 0;
      }
      return NULL;
    }
  }
  return consume(reader, element->size, NULL);
}

#ifdef OPUS_WEBM_CONTENT_ENCODINGS
// A ContentEncoding element of the TrackEntry (RFC 9559 section
// 5.1.4.1.31), as vp9extract and the packet scanner read it.
static const char* read_content_encoding(struct opus_reader* reader,
                                         const struct ebml_element* element,
                                         uint32_t parent) {
  struct matroska_content_encodings* content = &reader->entry.content;
  uint32_t id = element->id;
  if (element->depth == 4 && parent == ID_CONTENT_ENCODINGS && id == ID_CONTENT_ENCODING) {
    if (content->count == MATROSKA_MAX_ENCODINGS) {
      content->error = "more than four ContentEncodings";
      return consume(reader, element->size, NULL);
    }
    content->encoding[content->count++] = (struct matroska_content_encoding){.scope = 1};
    return enter(reader, element);
  }
  if (content->count) {
    struct matroska_content_encoding* encoding = &content->encoding[content->count - 1];
    if (element->depth == 5 && parent == ID_CONTENT_ENCODING) {
      switch (id) {
        case ID_CONTENT_ENCODING_ORDER:
          return read_integer(reader, element, &encoding->order, false);
        case ID_CONTENT_ENCODING_SCOPE:
          return read_integer(reader, element, &encoding->scope, false);
        case ID_CONTENT_ENCODING_TYPE:
          return read_integer(reader, element, &encoding->type, false);
        case ID_CONTENT_COMPRESSION:
          return enter(reader, element);
      }
    }
    if (element->depth == 6 && parent == ID_CONTENT_COMPRESSION) {
      if (id == ID_CONTENT_COMP_ALGO) {
        return read_integer(reader, element, &encoding->algo, false);
      }
      if (id == ID_CONTENT_COMP_SETTINGS) {
        uint8_t* settings = matroska_content_settings(content, element->size);
        return consume(reader, element->size, settings);
      }
    }
  }
  return consume(reader, element->size, NULL);
}

// Sets up the selected track's frame decoder, and decodes its CodecPrivate
// in place when the encodings cover it. Returns NULL or the reason the
// track is unsupported.
static const char* setup_content(struct opus_reader* reader, struct opus_track_entry* entry) {
  struct matroska_codec_track content = {
      .private_size = entry->track.codec_private ? entry->track.codec_private_len : 0};
  const char* reason = NULL;
  if (!matroska_content_setup(&entry->content, true, true, entry->codec_private, &content)) {
    reason = content.unsupported_encoding ? content.unsupported_encoding
                                          : "unsupported Opus ContentEncodings";
  } else if (content.private_size > sizeof entry->codec_private) {
    reason = "decoded Opus CodecPrivate is too large";
  } else {
    if (content.private_data) {
      memcpy(entry->codec_private, content.private_data, (size_t)content.private_size);
    }
    entry->track.codec_private = entry->codec_private;
    entry->track.codec_private_len = (size_t)content.private_size;
    matroska_frame_decoder_free(&reader->content);
    matroska_frame_decoder_init(&reader->content, &content, MAX_BLOCK);
    reader->encoded = content.encoding_count != 0;
    if (reader->content.error) reason = reader->content.error;
  }
  matroska_codec_track_free(&content);
  return reason;
}
#endif

static const char* select_entry(struct opus_reader* reader, struct opus_track_entry* entry,
                                uint64_t number);

static const char* finish_track(struct opus_reader* reader) {
  reader->in_track = false;
  struct opus_track_entry* entry = &reader->entry;
  uint64_t number = entry->track.number;
  if (!number) {
    // FFmpeg makes no stream of an entry without a TrackNumber.
    return NULL;
  }
  // FFmpeg's Blocks go to the first TrackEntry of a number: a later one
  // gets none, so it is never selected.
  for (size_t i = 0; i < reader->num_tracks; ++i) {
    if (reader->track_numbers[i] == number) {
      return NULL;
    }
  }
  if (reader->num_tracks == MAX_TRACKS) {
    return "too many Matroska tracks";
  }
  if (reader->num_tracks == reader->track_capacity) {
    size_t capacity = reader->track_capacity ? 2 * reader->track_capacity : 16;
    uint64_t* numbers = realloc(reader->track_numbers, capacity * sizeof *numbers);
    if (!numbers) {
      return "cannot allocate Matroska track numbers";
    }
    reader->track_numbers = numbers;
    reader->track_capacity = capacity;
  }
  reader->track_numbers[reader->num_tracks++] = number;
  // Nor of one without a CodecID or of an unknown type.
  bool has_codec = entry->seen & track_field_bit(EBML_ID_CODEC_ID);
  if (entry->type == TRACK_AUDIO && has_codec && !entry->disabled) {
    reader->saw_enabled_audio = true;
  }
  if (reader->selected_track || entry->type != TRACK_AUDIO || !entry->is_opus || !has_codec ||
      number >= (UINT64_C(1) << 56) || (reader->wanted_track && number != reader->wanted_track)) {
    return NULL;
  }
  if (entry->disabled) {
    if (!reader->has_fallback) {
      // The entry moves, with its ContentEncodings.
      reader->fallback = *entry;
      if (entry->track.codec_private) {
        reader->fallback.track.codec_private = reader->fallback.codec_private;
      }
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
      memset(&entry->content, 0, sizeof entry->content);
#endif
      reader->has_fallback = true;
    }
    return NULL;
  }
  return select_entry(reader, entry, number);
}

// Once the TrackEntries are read: with no enabled audio track, of any codec,
// the first disabled Opus one plays.
static const char* select_fallback(struct opus_reader* reader) {
  if (reader->selected_track || !reader->has_fallback || reader->saw_enabled_audio) {
    return NULL;
  }
  return select_entry(reader, &reader->fallback, reader->fallback.track.number);
}

static const char* select_entry(struct opus_reader* reader, struct opus_track_entry* entry,
                                uint64_t number) {
  if (entry->unsupported || entry->private_oversized || !isfinite(entry->time_scale)) {
    return "unsupported Opus track metadata";
  }
  if (entry->has_encodings) {
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
    const char* reason = setup_content(reader, entry);
    if (reason) {
      return reason;
    }
#else
    return "unsupported Opus track metadata";
#endif
  }
  if (entry->track.codec_private_len < 19 ||
      memcmp(entry->codec_private, "OpusHead", 8) != 0) {
    return "missing or invalid OpusHead CodecPrivate";
  }
  reader->selected_track = number;
  reader->track_scale = entry->time_scale;
  return reader->on_track ? reader->on_track(reader->context, &entry->track)
                          : NULL;
}

static const char* emit_block(struct opus_reader* reader,
                              const struct opus_block_group* block, int64_t timestamp) {
  size_t sizes[EBML_MAX_LACES];
  uint32_t samples[EBML_MAX_LACES];
  size_t count, offset;
  const uint8_t* data = reader->block_data;
  if (!ebml_lace_sizes(data, block->size, block->lacing, sizes, &count, &offset)) {
    return "invalid Matroska Opus lacing";
  }
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
  if (reader->encoded) {
    // Each frame decodes alone, as in FFmpeg's matroska_parse_frame. One
    // that does not decode, or decodes to nothing, gives no packet; header
    // stripping gives an empty stored frame its stripped bytes.
    size_t stored = offset, used = 0;
    for (size_t i = 0; i < count; ++i) {
      const uint8_t* frame;
      size_t frame_size;
      const char* error = matroska_frame_decode(&reader->content, data + stored, sizes[i],
                                                &frame, &frame_size);
      stored += sizes[i];
      if (error == matroska_frame_undecodable) {
        sizes[i] = 0;
        continue;
      }
      if (error) {
        return error;
      }
      if (frame_size > reader->decoded_capacity - used) {
        size_t capacity = used + frame_size;
        if (capacity < 2 * reader->decoded_capacity) capacity = 2 * reader->decoded_capacity;
        uint8_t* grown = realloc(reader->decoded, capacity);
        if (!grown) return "cannot allocate Opus frame buffer";
        reader->decoded = grown;
        reader->decoded_capacity = capacity;
      }
      memcpy(reader->decoded + used, frame, frame_size);
      used += frame_size;
      sizes[i] = frame_size;
    }
    data = reader->decoded;
    offset = 0;
  }
#endif
  int64_t total = 0;
  size_t end = offset;
  for (size_t i = 0; i < count; ++i) {
    // An empty frame gives no packet, as in FFmpeg's matroska_parse_frame.
    samples[i] = 0;
    if (!sizes[i]) {
      continue;
    }
    samples[i] = wuffs_opus__packet__duration_from_prefix(
        &reader->timing, wuffs_base__make_slice_u8((uint8_t*)(data + end), sizes[i]));
    if (!samples[i]) {
      return "invalid Opus TOC duration";
    }
    total += (samples[i] / 120) * INT64_C(2500000);
    end += sizes[i];
  }
  if (block->padding < -total || block->padding > total) {
    return "DiscardPadding exceeds Opus Block duration";
  }
  int64_t last = (samples[count - 1] / 120) * INT64_C(2500000);
  if (timestamp > INT64_MAX - (total - last)) {
    return "laced Opus timestamp overflows signed nanoseconds";
  }
  int64_t elapsed = 0;
  for (size_t i = 0; i < count; ++i) {
    if (!continuing(reader)) {
      return opus_webm_stopped;
    }
    if (!sizes[i]) {
      continue;
    }
    int64_t duration = (samples[i] / 120) * INT64_C(2500000);
    int64_t padding = 0;
    if (block->padding < 0 && elapsed < -block->padding) {
      padding = block->padding + elapsed;
      if (padding < -duration) {
        padding = -duration;
      }
    } else if (block->padding > 0) {
      padding = block->padding - (total - elapsed - duration);
      if (padding < 0) {
        padding = 0;
      } else if (padding > duration) {
        padding = duration;
      }
    }
    const struct opus_webm_packet packet = {
        .data = data + offset,
        .len = sizes[i],
        .timestamp_ns = timestamp + elapsed,
        .discard_padding_ns = padding,
        .duration_samples = samples[i],
        .invisible = block->invisible,
        .rounding_tick_ns = reader->lavf_timestamps ? reader->timestamp_scale : 0,
    };
    const char* error = reader->on_packet(reader->context, &packet);
    if (error) {
      return error;
    }
    offset += packet.len;
    elapsed += duration;
  }
  return NULL;
}

// The Block's time before CodecDelay, as FFmpeg's matroska_parse_block
// times it in the track's ticks: (unsigned)(TimestampScale x
// TrackTimestampScale) ns, which avpriv_set_pts_info takes, and the Cluster
// Timestamp divided by TrackTimestampScale as a double and truncated, plus
// the Block's delta. Where that is negative FFmpeg gives no timestamp, this
// reader a negative one (RFC 9559 section 11.2). FFmpeg refuses a file
// whose tick exceeds 4294967295 ns; RFC 9559 sets no limit, so with unit
// TrackTimestampScale the tick is TimestampScale. The consumer subtracts
// CodecDelay exactly, in nanoseconds.
static bool block_time(const struct opus_reader* reader, uint64_t cluster, int32_t delta,
                       int64_t* result) {
  uint64_t tick, scaled;
  if (!matroska_track_tick(reader->timestamp_scale, reader->track_scale, &tick) ||
      !matroska_cluster_ticks(cluster, reader->track_scale, 9223372036854775808.0, &scaled)) {
    return false;
  }
  int64_t ticks = (int64_t)scaled;
  if (delta > 0 && ticks > INT64_MAX - delta) {
    return false;
  }
  ticks += delta;
  int64_t factor = (int64_t)tick;
  if (ticks > INT64_MAX / factor || ticks < INT64_MIN / factor) {
    return false;
  }
  *result = ticks * factor;
  return true;
}

static const char* reserve_block(struct opus_reader* reader, size_t size) {
  if (size > reader->block_capacity) {
    size_t capacity = size;
    if (capacity < 2 * reader->block_capacity) {
      capacity = 2 * reader->block_capacity;
    }
    if (capacity > MAX_BLOCK) {
      capacity = MAX_BLOCK;
    }
    uint8_t* data = realloc(reader->block_data, capacity);
    if (!data) {
      return "cannot allocate Opus Block buffer";
    }
    reader->block_data = data;
    reader->block_capacity = capacity;
  }
  return NULL;
}

static const char* read_block(struct opus_reader* reader,
                              const struct ebml_element* element,
                              struct opus_block_group* group) {
  // FFmpeg keeps a BlockGroup's last Block (ebml_parse_elem replaces a
  // repeated binary element), whatever its track.
  group->has_block = true;
  wuffs_base__io_buffer* src = &reader->stream.src;
  uint64_t end = element->payload_offset + element->size;
  wuffs_base__status status;
  for (;;) {
    status = wuffs_ebml__block_decoder__read_header(&reader->block, src, end);
    if (status.repr != wuffs_base__suspension__short_read) {
      break;
    }
    if (!ebml_stream_refill(&reader->stream)) {
      return transport_error;
    }
  }
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  uint64_t size = end - wuffs_base__io_buffer__reader_position(src);
  group->track = wuffs_ebml__block_decoder__track_number(&reader->block);
  if (reader->tracks_ready && group->track != reader->selected_track) {
    return consume(reader, size, NULL);
  }
  group->delta = wuffs_ebml__block_decoder__timestamp_delta(&reader->block);
  uint32_t flags = wuffs_ebml__block_decoder__flags(&reader->block);
  group->lacing = (flags >> 1) & 3;
  group->invisible = (flags & 8) != 0;
  if (!size || size > MAX_BLOCK) {
    // Defer this error until track selection if Tracks follows the Cluster.
    // Large unrelated video frames never need to be retained.
    return reader->tracks_ready ? "empty or oversized Opus Block" : consume(reader, size, NULL);
  }
  group->size = (size_t)size;
  const char* error = reserve_block(reader, group->size);
  return error ? error : consume(reader, size, reader->block_data);
}

static const char* present_block(struct opus_reader* reader,
                                 const struct opus_block_group* block,
                                 uint64_t cluster_timestamp) {
  if (block->track != reader->selected_track) {
    return NULL;
  }
  if (!block->size) {
    return "empty or oversized Opus Block";
  }
  if (block->has_codec_state) {
    return "changing Opus CodecState is unsupported";
  }
  int64_t timestamp;
  if (!block_time(reader, cluster_timestamp, block->delta, &timestamp)) {
    return "Opus Block timestamp overflows signed nanoseconds";
  }
  return emit_block(reader, block, timestamp);
}

// A streaming source cannot rewind to Blocks that precede indexed
// Tracks/Info. Stage only those Blocks on disk. A zero track record starts a
// Cluster, or a repeated Timestamp in it, and carries its absolute Timestamp.
static const char pending_error[] = "cannot stage Matroska Blocks awaiting metadata";

static FILE* open_pending(void) {
#ifdef _WIN32
  // The Windows CRT tmpfile uses the drive root, which a standard user
  // typically cannot write. Atomically create in the user's temp directory.
  wchar_t path[MAX_PATH + 48];
  DWORD length = GetTempPathW(MAX_PATH + 1, path);
  if (!length || length > MAX_PATH) return NULL;
  static volatile LONG sequence;
  for (unsigned attempt = 0; attempt < 128; ++attempt) {
    DWORD sequence_number = (DWORD)InterlockedIncrement(&sequence);
    if (swprintf(path + length, 48, L"wuffs-opus-%08lx-%08lx.tmp",
                 GetCurrentProcessId(), sequence_number) < 0) return NULL;
    HANDLE handle = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                                CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
      if (GetLastError() == ERROR_FILE_EXISTS) continue;
      return NULL;
    }
    int fd = _open_osfhandle((intptr_t)handle, _O_RDWR | _O_BINARY);
    if (fd < 0) {
      CloseHandle(handle);
      return NULL;
    }
    FILE* file = _fdopen(fd, "w+b");
    if (!file) _close(fd);
    return file;
  }
  return NULL;
#else
  return tmpfile();
#endif
}

static const char* transfer_pending(struct opus_reader* reader, size_t size, bool writing) {
  for (size_t offset = 0; offset < size;) {
    if (!continuing(reader)) return opus_webm_stopped;
    size_t n = size - offset;
    if (n > EBML_MAX_CHUNK_SIZE) n = EBML_MAX_CHUNK_SIZE;
    uint8_t* bytes = reader->block_data + offset;
    size_t count = writing ? fwrite(bytes, 1, n, reader->pending) : fread(bytes, 1, n, reader->pending);
    if (count != n) return pending_error;
    offset += count;
  }
  return NULL;
}

static const char* dispatch_block(struct opus_reader* reader, const struct opus_block_group* block) {
  if (reader->tracks_ready && block->track != reader->selected_track) {
    return NULL;
  }
  if (reader->info_ready && reader->tracks_ready && reader->saw_cluster_timestamp) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
    reader->checkpoint_ready = true;
#endif
    return present_block(reader, block, reader->cluster_timestamp);
  }
  if (!reader->pending) {
    reader->pending = open_pending();
    if (!reader->pending) return pending_error;
  }
  if (!reader->pending_cluster) {
    const struct opus_block_group marker = {0};
    if (fwrite(&marker, sizeof marker, 1, reader->pending) != 1 ||
        fwrite(&reader->cluster_timestamp, sizeof reader->cluster_timestamp, 1, reader->pending) != 1) {
      return pending_error;
    }
    reader->pending_cluster = true;
  }
  if (fwrite(block, sizeof *block, 1, reader->pending) != 1) return pending_error;
  return transfer_pending(reader, block->size, true);
}

// The Timestamp times the Blocks after it, as in FFmpeg's
// matroska_parse_cluster, and a repeated one replaces the earlier one:
// Blocks staged from here on start a new record of it.
static const char* read_cluster_timestamp(struct opus_reader* reader, const struct ebml_element* element) {
  reader->pending_cluster = false;
  return read_integer(reader, element, &reader->cluster_timestamp, false);
}

static const char* replay_pending(struct opus_reader* reader) {
  if (!reader->selected_track) return opus_webm_no_track;
  if (fseek(reader->pending, 0, SEEK_SET)) return pending_error;
  uint64_t timestamp = 0;
  for (;;) {
    if (!continuing(reader)) return opus_webm_stopped;
    struct opus_block_group block;
    size_t read = fread(&block, 1, sizeof block, reader->pending);
    if (!read && feof(reader->pending)) break;
    if (read != sizeof block) return pending_error;
    if (!block.track) {
      if (fread(&timestamp, sizeof timestamp, 1, reader->pending) != 1) return pending_error;
    } else if (block.track != reader->selected_track) {
      if (fseek(reader->pending, (long)block.size, SEEK_CUR)) return pending_error;
    } else {
      const char* error = reserve_block(reader, block.size);
      if (error) return error;
      error = transfer_pending(reader, block.size, false);
      if (error) return error;
      error = present_block(reader, &block, timestamp);
      if (error) return error;
    }
  }
  fclose(reader->pending);
  reader->pending = NULL;
  reader->pending_cluster = false;
  return NULL;
}

static const char* finish_group(struct opus_reader* reader) {
  reader->in_group = false;
  // FFmpeg skips a BlockGroup without a Block.
  return reader->group.has_block ? dispatch_block(reader, &reader->group) : NULL;
}

static const char* process_element(struct opus_reader* reader,
                                   const struct ebml_element* element) {
  size_t depth = element->depth;
  uint32_t parent = depth ? reader->stream.parents[depth - 1].id : 0;
  uint32_t id = element->id;
  if (depth == 0 && id == EBML_ID_HEADER) {
    if (reader->saw_header) {
      return "multiple EBML documents are unsupported";
    }
    reader->saw_header = true;
    return enter(reader, element);
  }
  if (depth == 1 && parent == EBML_ID_HEADER &&
      (id == ID_EBML_VERSION || id == ID_EBML_READ_VERSION ||
       id == ID_DOC_TYPE_VERSION || id == ID_DOC_TYPE_READ_VERSION)) {
    unsigned field = id == ID_EBML_VERSION ? 0 : id == ID_EBML_READ_VERSION ? 1 :
                     id == ID_DOC_TYPE_VERSION ? 2 : 3;
    if (reader->seen_versions & (1u << field)) {
      return "duplicate EBML header version";
    }
    reader->seen_versions |= 1u << field;
    // All four version elements default to one, including empty elements.
    if (!element->size) {
      return NULL;
    }
    const char* error = read_integer(reader, element, &reader->versions[field], false);
    if (error || !reader->versions[field]) {
      return error ? error : "zero EBML header version";
    }
    return NULL;
  }
  if (depth == 1 && parent == EBML_ID_HEADER && id == EBML_ID_DOC_TYPE) {
    uint8_t doc_type[8];
    if (reader->saw_doctype) {
      return "expected single webm or matroska DocType";
    }
    bool fits;
    const char* error =
        read_label(reader, element, doc_type, sizeof doc_type, &fits);
    if (error) {
      return error;
    }
    if (!fits || (memcmp(doc_type, "webm\0\0\0", 8) != 0 &&
                  memcmp(doc_type, "matroska", 8) != 0)) {
      return "expected webm or matroska DocType";
    }
    reader->saw_doctype = true;
    return NULL;
  }
  if (depth == 0 && id == EBML_ID_SEGMENT) {
    if (!reader->saw_doctype || reader->saw_segment) {
      return "expected single Matroska Segment after DocType";
    }
    if (reader->versions[1] > 1 || reader->versions[3] > 4) {
      return "unsupported EBML or Matroska DocType read version";
    }
    if (reader->versions[1] > reader->versions[0] ||
        reader->versions[3] > reader->versions[2]) {
      return "EBML header read version exceeds writer version";
    }
    reader->saw_segment = true;
    reader->segment_start = element->payload_offset;
    return enter(reader, element);
  }
  if (depth == 1 && parent == EBML_ID_SEGMENT) {
    if (id == ID_SEEK_HEAD && !reader->saw_cluster) return enter(reader, element);
    if (id == ID_INFO || id == ID_TRACKS) {
      bool* seen = id == ID_INFO ? &reader->saw_info : &reader->saw_tracks;
      unsigned index = id == ID_INFO ? 0 : 1;
      if (*seen) {
        // As in FFmpeg: a second Info or Tracks before the Clusters is read
        // again, the Info from its defaults (ebml_parse_nest) and the
        // Tracks' entries beside the first's; one among the Clusters is
        // skipped.
        if (element->unknown) {
          return "unknown-size second Matroska Info or Tracks";
        }
        if (reader->saw_cluster) {
          return consume(reader, element->size, NULL);
        }
        if (id == ID_INFO) {
          reader->timestamp_scale = DEFAULT_TIMESTAMP_SCALE;
          reader->lavf_timestamps = false;
        }
        return enter(reader, element);
      }
      reader->metadata_position[index] = element->header_offset - reader->segment_start;
      if (reader->saw_cluster && reader->indexed_position[index] != reader->metadata_position[index]) {
        return "SeekHead position disagrees with late Matroska metadata";
      }
      *seen = true;
      return enter(reader, element);
    }
    if (id == EBML_ID_CLUSTER) {
      if (!reader->saw_info && !(reader->indexed & 1)) {
        // No Info before the Clusters, and none indexed: FFmpeg's
        // matroska_read_header takes the default TimestampScale.
        reader->saw_info = true;
        reader->info_ready = true;
        // A missing Info already uses Lavf's default Segment clock.
        // Preserve timing across stream copies that omit this element.
        reader->lavf_timestamps = true;
      }
      if (!reader->saw_tracks || !reader->saw_info) {
        if (reader->indexed != 3 ||
            (reader->saw_info && reader->indexed_position[0] != reader->metadata_position[0]) ||
            (reader->saw_tracks && reader->indexed_position[1] != reader->metadata_position[1])) {
          return "late Matroska Info and Tracks require a preceding SeekHead index";
        }
      }
      if (reader->tracks_ready) {
        const char* error = select_fallback(reader);
        if (error) {
          return error;
        }
        if (!reader->selected_track) {
          return opus_webm_no_track;
        }
      }
      reader->saw_cluster = true;
      reader->in_cluster = true;
      reader->pending_cluster = false;
      // RFC 9559 makes the Timestamp mandatory. FFmpeg's ebml_parse_nest
      // starts each Cluster from its default, 0, so Blocks before the
      // Timestamp, or in a Cluster without one, are timed from 0.
      reader->cluster_timestamp = 0;
      reader->saw_cluster_timestamp = true;
      return enter(reader, element);
    }
  }
  if (depth == 2 && parent == ID_SEEK_HEAD && id == ID_SEEK) {
    reader->in_seek = true;
    reader->seek_fields = 0;
    return enter(reader, element);
  }
  if (depth == 3 && parent == ID_SEEK && (id == ID_SEEK_ID || id == ID_SEEK_POSITION)) {
    unsigned field = id == ID_SEEK_ID ? 1 : 2;
    if (reader->seek_fields & field) return "duplicate Matroska Seek field";
    reader->seek_fields |= field;
    if (id == ID_SEEK_ID && element->size != 4) return "invalid Matroska SeekID";
    return read_integer(reader, element, id == ID_SEEK_ID ? &reader->seek_id : &reader->seek_position,
                        false);
  }
  if (depth == 2 && parent == ID_INFO && id == ID_MUXING_APP) {
    uint8_t prefix[4];
    bool fits;
    const char* error = read_label(reader, element, prefix, sizeof prefix, &fits);
    reader->lavf_timestamps = memcmp(prefix, "Lavf", 4) == 0;
    return error;
  }
  if (depth == 2 && parent == ID_INFO && id == ID_TIMESTAMP_SCALE) {
    // As in FFmpeg: a repeated TimestampScale replaces the earlier one, and
    // an empty or zero one is the default (matroska_read_header).
    reader->saw_scale = true;
    const char* error =
        read_integer(reader, element, &reader->timestamp_scale, false);
    if (!reader->timestamp_scale) {
      reader->timestamp_scale = DEFAULT_TIMESTAMP_SCALE;
    }
    return error;
  }
  if (depth == 2 && parent == ID_TRACKS && id == ID_TRACK_ENTRY) {
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
    matroska_content_encodings_free(&reader->entry.content);
#endif
    memset(&reader->entry, 0, sizeof reader->entry);
    reader->entry.time_scale = 1.0;
    reader->in_track = true;
    return enter(reader, element);
  }
  if (depth == 3 && parent == ID_TRACK_ENTRY && reader->in_track) {
    return read_track_field(reader, element);
  }
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
  if (depth >= 4 && reader->in_track && reader->stream.parents[3].id == ID_CONTENT_ENCODINGS) {
    return read_content_encoding(reader, element, parent);
  }
#endif
  if (depth == 2 && parent == EBML_ID_CLUSTER) {
    if (id == ID_TIMESTAMP) {
      return read_cluster_timestamp(reader, element);
    }
    if (id == ID_SIMPLE_BLOCK) {
      struct opus_block_group block = {0};
      const char* error = read_block(reader, element, &block);
      return error ? error : dispatch_block(reader, &block);
    }
    if (id == ID_BLOCK_GROUP) {
      reader->in_group = true;
      memset(&reader->group, 0, sizeof reader->group);
      return enter(reader, element);
    }
  }
  if (depth == 3 && parent == ID_BLOCK_GROUP && reader->in_group) {
    if (id == ID_BLOCK) {
      return read_block(reader, element, &reader->group);
    }
    if (id == ID_DISCARD_PADDING) {
      // A repeated one replaces the earlier one, as in FFmpeg's ebml_parse.
      reader->group.has_padding = true;
      uint64_t bits;
      const char* error = read_integer(reader, element, &bits, true);
      if (!error) {
        reader->group.padding = bits <= INT64_MAX
                                    ? (int64_t)bits
                                    : INT64_MIN + (int64_t)(bits & INT64_MAX);
      }
      return error;
    }
    if (id == ID_CODEC_STATE) {
      reader->group.has_codec_state = true;
    }
  }
  return consume(reader, element->size, NULL);
}

static const char* read_stream(struct opus_reader* reader,
                               FILE* input,
                               size_t chunk_size) {
  if (!ebml_stream_init(&reader->stream, input, chunk_size)) {
    return transport_error;
  }
  wuffs_base__status status = wuffs_opus__packet__initialize(
      &reader->timing, sizeof reader->timing, WUFFS_VERSION, 0);
  if (status.repr) return wuffs_base__status__message(&status);
  status = wuffs_ebml__block_decoder__initialize(
      &reader->block, sizeof reader->block, WUFFS_VERSION, 0);
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  for (;;) {
    if (!continuing(reader)) {
      return opus_webm_stopped;
    }
    struct ebml_element element;
    int next = ebml_stream_next(&reader->stream, &element);
    if (next < 0) {
      return transport_error;
    }
    if (reader->in_cluster && (!next || element.depth <= 1)) {
      reader->in_cluster = false;
      reader->pending_cluster = false;
    }
    if (next == 0) {
      if (!reader->saw_segment || !reader->saw_info || !reader->saw_tracks) {
        return "missing Matroska Segment, Info or Tracks";
      }
      return reader->selected_track ? NULL : opus_webm_no_track;
    }
    const char* error = process_element(reader, &element);
    if (error) {
      return error;
    }
    // These masters have a finite size. Finish without
    // waiting for another element's header on a streaming input.
    uint64_t position = wuffs_base__io_buffer__reader_position(&reader->stream.src);
    if ((reader->in_track || reader->in_group) && reader->stream.parents[2].end == position) {
      error = reader->in_track ? finish_track(reader) : finish_group(reader);
      if (error) {
        return error;
      }
    }
    if (reader->in_seek && reader->stream.parents[2].end == position) {
      reader->in_seek = false;
      if (reader->seek_fields != 3) return "incomplete Matroska Seek";
      if (reader->seek_id == ID_INFO || reader->seek_id == ID_TRACKS) {
        unsigned index = reader->seek_id == ID_INFO ? 0 : 1;
        if (!(reader->indexed & (1u << index))) reader->indexed_position[index] = reader->seek_position;
        reader->indexed |= 1u << index;
      }
    }
    if (reader->stream.depth >= 2 && reader->stream.parents[1].end == position) {
      uint32_t parent = reader->stream.parents[1].id;
      if (parent == ID_INFO) reader->info_ready = true;
      if (parent == ID_TRACKS) {
        reader->tracks_ready = true;
        // Tracks after the Clusters: no later Cluster selects.
        if (reader->saw_cluster) {
          error = select_fallback(reader);
          if (error) return error;
        }
      }
    }
    if (reader->pending && reader->info_ready && reader->tracks_ready &&
        (!reader->in_cluster || reader->saw_cluster_timestamp)) {
      error = replay_pending(reader);
      if (error) return error;
    }
#ifdef WUFFS_VIEWER_MP4_AUDIO
    if (reader->checkpoint_ready && reader->checkpoint && reader->file_size) {
      reader->checkpoint_ready = false;
      struct ebml_parent* cluster = &reader->stream.parents[1];
      struct opus_webm_boundary point = {position, cluster->end, reader->cluster_timestamp,
                                         cluster->unknown};
      if (reader->checkpoint(reader->context, &point)) {
        // Prefix metadata was selected normally. Only this complete
        // Block and its containing Cluster change. Later Clusters cannot
        // change the selected TrackEntry or timestamp scale.
        if (point.position <= position || point.position > reader->file_size ||
            point.position > point.cluster_end || point.cluster_end > reader->stream.parents[0].end ||
            _fseeki64(input, (int64_t)point.position, SEEK_SET)) return transport_error;
        reader->stream.depth = 2;
        *cluster = (struct ebml_parent){EBML_ID_CLUSTER, point.unknown, point.cluster_end};
        reader->cluster_timestamp = point.timestamp;
        reader->stream.src.meta = (wuffs_base__io_buffer_meta){.pos = point.position};
      }
    }
#endif
  }
}

const char* opus_webm_read(FILE* input,
                           size_t chunk_size,
                           void* context,
                           opus_webm_track_fn on_track,
                           opus_webm_packet_fn on_packet,
                           bool (*keep_going)(void*)) {
  return opus_webm_read_track(input, chunk_size, 0, context, on_track, on_packet, keep_going);
}

static const char* read_selected(FILE* input,
                                 size_t chunk_size,
                                 uint64_t track,
                                 void* context,
                                 opus_webm_track_fn on_track,
                                 opus_webm_packet_fn on_packet,
#ifdef WUFFS_VIEWER_MP4_AUDIO
                                 opus_webm_checkpoint_fn checkpoint,
#endif
                                 bool (*keep_going)(void*)) {
  if (!input || !on_packet || chunk_size > EBML_MAX_CHUNK_SIZE) {
    return "invalid Opus demux arguments";
  }
  struct opus_reader* reader = calloc(1, sizeof *reader);
  if (!reader) {
    return "cannot allocate Opus demux state";
  }
  reader->wanted_track = track;
  reader->context = context;
  reader->on_track = on_track;
  reader->on_packet = on_packet;
  reader->keep_going = keep_going;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (checkpoint && !_ftelli64(input)) {
    int64_t size = _filelengthi64(_fileno(input));
    if (size > 0) {
      reader->file_size = (uint64_t)size;
      reader->checkpoint = checkpoint;
    }
  }
#endif
  reader->timestamp_scale = DEFAULT_TIMESTAMP_SCALE;
  reader->track_scale = 1.0;
  for (size_t i = 0; i < 4; ++i) reader->versions[i] = 1;
  const char* error = read_stream(
      reader, input, chunk_size ? chunk_size : EBML_DEFAULT_CHUNK_SIZE);
  if (reader->pending) fclose(reader->pending);
#ifdef OPUS_WEBM_CONTENT_ENCODINGS
  matroska_content_encodings_free(&reader->entry.content);
  matroska_content_encodings_free(&reader->fallback.content);
  matroska_frame_decoder_free(&reader->content);
  free(reader->decoded);
#endif
  free(reader->block_data);
  free(reader->track_numbers);
  free(reader);
  return error;
}

const char* opus_webm_read_track(FILE* input, size_t chunk_size, uint64_t track, void* context,
                                 opus_webm_track_fn on_track, opus_webm_packet_fn on_packet,
                                 bool (*keep_going)(void*)) {
  return read_selected(input, chunk_size, track, context, on_track, on_packet,
#ifdef WUFFS_VIEWER_MP4_AUDIO
                       NULL,
#endif
                       keep_going);
}

#ifdef WUFFS_VIEWER_MP4_AUDIO
const char* opus_webm_read_indexed(FILE* input, uint64_t track, void* context,
                                 opus_webm_track_fn on_track, opus_webm_packet_fn on_packet,
                                 bool (*keep_going)(void*), opus_webm_checkpoint_fn checkpoint) {
  return read_selected(input, INDEXED_CHUNK_SIZE, track, context, on_track, on_packet,
                       checkpoint, keep_going);
}
#endif
