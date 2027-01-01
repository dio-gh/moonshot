#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>

#if defined(WUFFS_AV2_EXTRACT) && (defined(WUFFS_AV1_EXTRACT) || defined(WUFFS_VP9_VIEWER))
#error "The experimental AV2 extractor must be built as a separate tool"
#endif

#ifdef _WIN32
#include <io.h>
#include <share.h>
#include <wchar.h>
typedef wchar_t command_char;
#define COMMAND_TEXT(s) L##s
#define command_main wmain
#define command_compare wcscmp
#define command_to_ulong wcstoul
#define command_remove _wremove
#else
#include <unistd.h>
typedef char command_char;
#define COMMAND_TEXT(s) s
#define command_main main
#define command_compare strcmp
#define command_to_ulong strtoul
#define command_remove remove
#endif

#define WUFFS_IMPLEMENTATION
#ifdef WUFFS_VP9_VIEWER
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__EBML
#include "../vp9/viewer/vp9play.h"
#ifdef WUFFS_VIEWER_IVF
#include "../ivf/ivf.h"
#endif
#ifdef WUFFS_VIEWER_MP4_VIDEO
// MP4 files and bookmarks take the sample-table path in mp4-video.c.
#include "../vp9/viewer/mp4-video.h"
#endif
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_AVC)
// The probe also selects AVC and HEVC tracks, which play through avc-play.c.
#define VIEWER_SELECTS_AVC 1
#include "viewer_select.h"
#ifdef _WIN32
static __declspec(thread) struct video_request video_request;
#else
static _Thread_local struct video_request video_request;
#endif

void viewer_video_bind(struct video_request request) {
  video_request = request;
}

struct video_request viewer_video_request(void) {
  return video_request;
}

#ifdef WUFFS_VIEWER_CLASSIC
#include "matroska_classic.h"
#include "../avi/avi.h"
#endif
#endif
#else
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-ebml.c"
#ifdef WUFFS_VP9_VIEWER
// One prefix classifier shared by the viewer's audio, video and subtitle probes.
#define WUFFS_CONFIG__MODULE__SNIFF
#include "wuffs-sniff.c"
#endif
#ifdef WUFFS_VIEWER_AV1
#define VIDEO_EXTRACTOR_NAME "viewer"
#define VIDEO_CODEC_NAME "video"
#elif defined(WUFFS_AV1_EXTRACT)
#define VIDEO_EXTRACTOR_NAME "av1extract"
#define VIDEO_CODEC_ID "V_AV1"
#define VIDEO_CODEC_NAME "AV1"
#define VIDEO_INDEX_OPTION "--av1-index"
#elif defined(WUFFS_AV2_EXTRACT)
// Standalone demux only. V_AV2 is an experimental muxer convention.
#define WUFFS_CONFIG__MODULE__AV2PACK
#include "wuffs-av2pack.c"
#define VIDEO_EXTRACTOR_NAME "av2extract"
#define VIDEO_CODEC_ID "V_AV2"
#define VIDEO_CODEC_NAME "AV2"
#define VIDEO_INDEX_OPTION "--av2-index"
#else
#define VIDEO_EXTRACTOR_NAME "vp9extract"
#define VIDEO_CODEC_ID "V_VP9"
#define VIDEO_CODEC_NAME "VP9"
#endif
#define EBML_STREAM_TOOL_NAME VIDEO_EXTRACTOR_NAME
#include "ebml_stream.h"
#include "matroska_ticks.h"
#include <math.h>
#ifdef VIDEO_CONTENT_ENCODINGS
// ContentEncodings of the selected video track, undone frame by frame
// as the packet scanner's callers undo theirs: the program links
// matroska_content.c.
#include "matroska_content.h"
#endif

enum {
  ID_EBML_READ_VERSION = 0x42F7,
  ID_DOC_TYPE_READ_VERSION = 0x4285,
  ID_SEEK_HEAD = 0x114D9B74,
  ID_SEEK = 0x4DBB,
  ID_SEEK_ID = 0x53AB,
  ID_SEEK_POSITION = 0x53AC,
  ID_INFO = 0x1549A966,
  ID_TIMESTAMP_SCALE = 0x2AD7B1,
  ID_TRACKS = 0x1654AE6B,
  ID_TRACK_ENTRY = 0xAE,
  ID_TRACK_NUMBER = 0xD7,
  ID_TRACK_TYPE = 0x83,
  ID_FLAG_ENABLED = 0xB9,
  ID_FLAG_DEFAULT = 0x88,
  ID_CODEC_PRIVATE = 0x63A2,
  ID_CODEC_DELAY = 0x56AA,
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
  ID_DEFAULT_DURATION = 0x23E383,
  ID_VIDEO = 0xE0,
  ID_COLOUR = 0x55B0,
  ID_MATRIX_COEFFICIENTS = 0x55B1,
  ID_COLOUR_RANGE = 0x55B9,
  ID_TRANSFER_CHARACTERISTICS = 0x55BA,
  ID_PRIMARIES = 0x55BB,
  ID_TIMESTAMP = 0xE7,
  ID_SIMPLE_BLOCK = 0xA3,
  ID_BLOCK_GROUP = 0xA0,
  ID_BLOCK = 0xA1,
  ID_REFERENCE_BLOCK = 0xFB,
  ID_BLOCK_DURATION = 0x9B,
  ID_ENCRYPTED_BLOCK = 0xAF,
  DEFAULT_TIMESTAMP_SCALE = 1000000,
#ifdef WUFFS_VP9_VIEWER
  MAX_CODEC_PRIVATE = sizeof(((struct vp9_track_metadata*)0)->private_data),
#else
  MAX_CODEC_PRIVATE = 4096,
#endif
  // The experimental AV2 tool is an extraction oracle. Missing a packet
  // would invalidate comparisons even if the remaining stream can decode.
#ifdef WUFFS_AV2_EXTRACT
  STRICT_EXTRACTION = 1,
#else
  STRICT_EXTRACTION = 0,
#endif
  // FFmpeg reads any number of TrackEntries and, by default, up to 1000
  // streams (AVFormatContext.max_streams). The table grows to this many.
  MAX_TRACKS = EBML_MAX_TRACKS,
  // The largest Info or Tracks read through the SeekHead, as in the scanner.
  MAX_SEEK_METADATA = 16 * 1024 * 1024,
  // The largest frame, stored or decoded, that is read into memory: a
  // BlockGroup's Block, or one with ContentEncodings (the viewer's budget).
  MAX_BUFFERED_FRAME = 16 * 1024 * 1024,
};

struct track_entry {
  uint64_t number;
  uint64_t type;
  uint64_t codec_delay;
  bool supported_codec;
  bool is_av1;
  bool is_av2;
#ifdef VIEWER_SELECTS_AVC
  bool is_avc;
  bool is_hevc;
#ifdef WUFFS_VIEWER_CLASSIC
  enum matroska_classic_id classic;
#endif
#endif
  bool disabled;
  bool nondefault;
  double time_scale;  // TrackTimestampScale, or 0 if absent.
  uint64_t codec_private_size;
  uint32_t seen;
#ifdef WUFFS_VP9_VIEWER
  struct vp9_track_metadata metadata;
#else
  uint8_t codec_private[MAX_CODEC_PRIVATE];
#endif
#ifdef VIDEO_CONTENT_ENCODINGS
  struct matroska_content_encodings content;
#endif
#ifndef WUFFS_VP9_VIEWER
  uint64_t default_duration;
#endif
};

enum track_field {
  TRACK_NUMBER = 1 << 0,
  TRACK_TYPE = 1 << 1,
  TRACK_CODEC = 1 << 2,
  TRACK_PRIVATE = 1 << 3,
  TRACK_DELAY = 1 << 4,
  TRACK_SCALE = 1 << 5,
  TRACK_ENCODINGS = 1 << 7,
  TRACK_ENABLED = 1 << 8,
  TRACK_DEFAULT = 1 << 9,
};

struct extractor {
  struct ebml_stream stream;
  // Nonzero: after the first Cluster's setup, continue at the Cluster at
  // this offset (a Cue's), as matroska_scan_options.start_cluster_offset.
  uint64_t start_cluster;
  wuffs_ebml__block_decoder block;
  // Frames read into memory: always in the viewer, else for BlockGroups and
  // ContentEncodings.
  uint8_t* packet;
  size_t packet_capacity;
  // The selected track's Block in the current BlockGroup, if any, which is
  // emitted at the group's end: FFmpeg reads the whole group first, and a
  // ReferenceBlock in it marks the Block as not a keyframe. A later Block of
  // the group replaces it, as in FFmpeg.
  // Recovery from damaged data once the Clusters begin, as FFmpeg's
  // matroska_resync: damaged marks the current failure as one of the
  // input's bytes, resync_pos is the last element FFmpeg's syntax accepts.
  bool damaged;
  bool checking_bookmark;  // The viewer resumes at a bookmarked packet.
  bool recovered;
  bool ended;
  uint64_t resync_pos;
  uint64_t resyncs;
  bool in_group;
  bool group_pending;
  bool group_damaged;
  bool group_reference;
  uint64_t group_offset;  // The BlockGroup's header, a bookmark.
  const uint8_t* group_frame;
  size_t group_size;
  int64_t group_timestamp;
  uint64_t group_source_offset;
  uint64_t group_stored_size;
  uint64_t group_duration;  // The BlockGroup's BlockDuration, or zero.
  // A laced Block of the selected track: its stored frames, emitted at once
  // or, in a BlockGroup, at the group's end.
  uint64_t default_duration;  // The selected track's, in nanoseconds.
  // The selected track's time base, as FFmpeg's matroska_read_header sets
  // it once the Clusters begin.
  double track_scale;
  uint64_t codec_delay;
  uint64_t tick_ns;
  uint64_t delay_ticks;
  uint8_t* laced;
  size_t laced_capacity;
  uint64_t lace_sizes[256];
  uint32_t lace_count;
  uint32_t resume_lace;  // The viewer resumes at this frame of its Block.
  uint64_t lace_offset;
  int32_t lace_delta;
  bool group_laced;
#ifdef VIDEO_CONTENT_ENCODINGS
  struct matroska_frame_decoder content;
  bool encoded;  // The selected track has ContentEncodings.
#endif
#ifdef WUFFS_VP9_VIEWER
  struct vp9_packet_location group_location;
  vp9_play_packet emit;
  vp9_play_located_packet emit_located;
  vp9_play_continue keep_going;
  void* context;
  bool regular_file;
  uint64_t file_size;
  // Only for the local Cue probe. Ordinary windows can span Clusters.
  bool cue_only;
  bool cue_timestamp;
  enum vp9_video_result selection_failure;
  struct vp9_track_metadata* metadata;
  bool want_av1;
#ifdef WUFFS_VIEWER_AV1
  bool probe;
  bool selected_av1;
  bool selected_av2;
#ifdef VIEWER_SELECTS_AVC
  bool consider_avc;
  struct video_choices* catalog;
  bool selected_avc;
  bool selected_hevc;
  bool selected_classic;
#endif
  bool saw_unknown_video;
  const char* unsupported;
#endif
#else
  FILE* output;
#endif
  bool saw_header;
  bool saw_doc_type;
#if defined(WUFFS_VIEWER_AV1) || defined(WUFFS_AV2_EXTRACT)
  bool saw_read_version[2];
#endif
  bool saw_segment;
  bool saw_info;
  bool saw_tracks;
  bool saw_cluster;
  // Info and Tracks after the first Cluster, which FFmpeg reads through the
  // SeekHead before the Clusters (matroska_execute_seekhead).
  uint64_t segment_payload_offset;
  uint64_t seek_id;
  uint64_t seek_position;
  bool seek_has_id;
  bool seek_has_position;
  uint64_t late_info_offset;
  uint64_t late_tracks_offset;
  uint64_t timestamp_scale;
  uint64_t cluster_timestamp;
  struct track_entry track;
  bool in_track;
  struct ebml_tracks numbers;
#ifdef VIDEO_INDEX_OPTION
  size_t skip_matching_tracks;
#endif
  uint64_t selected_track;
  // The selection's rank: 2 for a disabled track, plus 1 for a non-default
  // one; fallback while a later track of lower rank may replace it.
  unsigned selected_rank;
  bool fallback;
  // Some TrackEntry describes an enabled video track, of any codec.
  bool saw_enabled_video;
  uint64_t packet_index;
  uint64_t output_offset;
};

static bool fail(const char* message) {
  fprintf(stderr, VIDEO_EXTRACTOR_NAME ": %s\n", message);
  return false;
}

static bool fail_at(const struct ebml_element* element, const char* message) {
  fprintf(stderr, VIDEO_EXTRACTOR_NAME ": %s at offset %" PRIu64 "\n", message,
          element->header_offset);
  return false;
}

// A failure caused by damaged input, from which the extraction recovers.
static bool damage_at(struct extractor* extractor, const struct ebml_element* element,
                      const char* message) {
  extractor->damaged = true;
  return fail_at(element, message);
}

static bool seek_offset(FILE* input, uint64_t offset) {
  if (offset > INT64_MAX) return false;
#ifdef _WIN32
  return _fseeki64(input, (int64_t)offset, SEEK_SET) == 0;
#else
  off_t target = (off_t)offset;
  return target >= 0 && (uint64_t)target == offset && fseeko(input, target, SEEK_SET) == 0;
#endif
}

// Continue reading the input at offset.
static bool seek_stream(struct extractor* extractor, uint64_t offset) {
#ifdef WUFFS_VP9_VIEWER
  if (extractor->regular_file && offset > extractor->file_size) return false;
#endif
  if (!seek_offset(extractor->stream.file, offset)) return false;
  extractor->stream.src.meta = wuffs_base__make_io_buffer_meta(0, 0, offset, false);
  return true;
}


static bool skip_bytes(struct extractor* extractor, uint64_t size) {
#ifdef WUFFS_VP9_VIEWER
  // Skip large unselected elements without walking their payloads. Validate
  // against the physical extent before allowing a seek on a regular file.
  struct ebml_stream* stream = &extractor->stream;
  if (extractor->regular_file && size > EBML_MAX_CHUNK_SIZE) {
    uint64_t pos = wuffs_base__io_buffer__reader_position(&stream->src);
    if (pos > extractor->file_size || size > extractor->file_size - pos) {
      // A payload past the end, as ebml_stream_consume reports it: damage.
      stream->damaged = true;
      return fail("cannot skip payload within the input file");
    }
    if (!seek_offset(stream->file, pos + size)) {
      return fail("cannot skip payload within the input file");
    }
    stream->src.meta = wuffs_base__make_io_buffer_meta(0, 0, pos + size, false);
    return true;
  }
#endif
  return ebml_stream_consume(&extractor->stream, size, NULL, NULL);
}

static bool skip(struct extractor* extractor,
                 const struct ebml_element* element) {
  return skip_bytes(extractor, element->size);
}

// The Wuffs payload decoder reads the integer (ebml_stream.h).
static bool read_uint(struct extractor* extractor,
                      const struct ebml_element* element, uint64_t* value) {
  return ebml_stream_read_number(&extractor->stream, element->size, EBML_UINT, value);
}

// EBML ASCII may include padding after a NUL. Keep a byte beyond the
// longest recognized identifier so that e.g. V_AV10 never matches V_AV1.
static bool read_label(struct extractor* extractor,
                       const struct ebml_element* element, char* label, size_t capacity) {
  size_t count = element->size > capacity - 1 ? capacity - 1 : (size_t)element->size;
  if (!ebml_stream_consume(&extractor->stream, count, (uint8_t*)label, NULL)) {
    return false;
  }
  label[count] = 0;
  return skip_bytes(extractor, element->size - count);
}

static bool read_track_field(struct extractor* extractor,
                             const struct ebml_element* element) {
  struct track_entry* track = &extractor->track;
  enum track_field field;
  switch (element->id) {
    case ID_TRACK_NUMBER:
      field = TRACK_NUMBER;
      break;
    case ID_TRACK_TYPE:
      field = TRACK_TYPE;
      break;
#ifdef WUFFS_VIEWER_AV1
    case ID_FLAG_ENABLED:
      field = TRACK_ENABLED;
      break;
    case ID_FLAG_DEFAULT:
      field = TRACK_DEFAULT;
      break;
#endif
    case EBML_ID_CODEC_ID:
      field = TRACK_CODEC;
      break;
    case ID_CODEC_PRIVATE:
      field = TRACK_PRIVATE;
      break;
    case ID_CODEC_DELAY:
      field = TRACK_DELAY;
      break;
    case ID_TRACK_TIMESTAMP_SCALE:
      field = TRACK_SCALE;
      break;
    case ID_TRACK_OFFSET:
      // RFC 9559 gives TrackOffset maxver 0, in no Matroska version, and
      // FFmpeg ignores it, whatever its value.
      return skip(extractor, element);
    case ID_CONTENT_ENCODINGS:
      field = TRACK_ENCODINGS;
      break;
    default:
      return skip(extractor, element);
  }
  // A repeated field replaces the earlier one, as in FFmpeg's ebml_parse;
  // seen records which were present.
  track->seen |= field;

  switch (field) {
    case TRACK_NUMBER:
      return read_uint(extractor, element, &track->number);
    case TRACK_TYPE:
      return read_uint(extractor, element, &track->type);
    case TRACK_CODEC: {
#ifdef VIEWER_SELECTS_AVC
      char id[17];
#else
      char id[7];
#endif
      if (!read_label(extractor, element, id, sizeof id)) return false;
#ifdef WUFFS_VIEWER_AV1
      track->is_av1 = !strcmp(id, "V_AV1");
      track->supported_codec = track->is_av1 || !strcmp(id, "V_VP9");
#ifdef VIEWER_SELECTS_AVC
      // The combined probe applies the same default and enabled ranks
      // as the ordinary reader. Route AV2 payloads to its own carrier.
#ifdef WUFFS_VIEWER_AV2
      track->is_av2 = extractor->consider_avc && element->size == 5 && !strcmp(id, "V_AV2");
      track->supported_codec |= track->is_av2;
#endif
      track->is_avc = extractor->consider_avc && !strcmp(id, "V_MPEG4/ISO/AVC");
      track->is_hevc = extractor->consider_avc && element->size == 16 && !strcmp(id, "V_MPEGH/ISO/HEVC");
      track->supported_codec |= track->is_avc || track->is_hevc;
#ifdef WUFFS_VIEWER_CLASSIC
      track->classic = extractor->consider_avc ? matroska_classic_id(id) : MKV_UNKNOWN;
      track->supported_codec |= track->classic != MKV_UNKNOWN;
#endif
#endif
#else
      track->supported_codec = !strcmp(id, VIDEO_CODEC_ID);
#endif
      return true;
    }
    case TRACK_ENABLED:
    case TRACK_DEFAULT: {
      // Both flags default to 1, including an empty element.
      uint64_t value;
      // FFmpeg takes any nonzero value as set.
      if (!read_uint(extractor, element, &value)) return false;
      bool off = element->size && value == 0;
      if (field == TRACK_ENABLED) track->disabled = off;
      else track->nondefault = off;
      return true;
    }
    case TRACK_PRIVATE: {
      track->codec_private_size = element->size;
      if ((extractor->selected_track && !extractor->fallback) ||
          element->size > MAX_CODEC_PRIVATE) {
        return skip(extractor, element);
      }
#ifdef WUFFS_VP9_VIEWER
      uint8_t* private_data = track->metadata.private_data;
#else
      uint8_t* private_data = track->codec_private;
#endif
      return ebml_stream_consume(&extractor->stream, element->size, private_data, NULL);
    }
    case TRACK_DELAY:
      return read_uint(extractor, element, &track->codec_delay);
    case TRACK_ENCODINGS:
#ifdef VIDEO_CONTENT_ENCODINGS
      return ebml_stream_enter(&extractor->stream, element);
#else
      return skip(extractor, element);
#endif
    case TRACK_SCALE: {
      // A float of 0, 4 or 8 bytes, as FFmpeg's ebml_read_float reads it.
      uint64_t bits = 0;
      if (element->size &&
          !ebml_stream_read_number(&extractor->stream, element->size, EBML_FLOAT, &bits)) {
        return false;
      }
      memcpy(&track->time_scale, &bits, sizeof track->time_scale);
      return true;
    }
  }
  return false;
}

#ifdef VIDEO_CONTENT_ENCODINGS
// A ContentEncoding element of the TrackEntry (RFC 9559 section 5.1.4.1.31),
// as the packet scanner reads it.
static bool read_content_encoding(struct extractor* extractor, const struct ebml_element* element,
                                  uint32_t parent) {
  struct matroska_content_encodings* content = &extractor->track.content;
  uint32_t id = element->id;
  if (element->depth == 4 && parent == ID_CONTENT_ENCODINGS && id == ID_CONTENT_ENCODING) {
    if (content->count == MATROSKA_MAX_ENCODINGS) {
      content->error = "more than four ContentEncodings";
      return skip(extractor, element);
    }
    content->encoding[content->count++] = (struct matroska_content_encoding){.scope = 1};
    return ebml_stream_enter(&extractor->stream, element);
  }
  if (!content->count) return skip(extractor, element);
  struct matroska_content_encoding* encoding = &content->encoding[content->count - 1];
  if (element->depth == 5 && parent == ID_CONTENT_ENCODING) {
    switch (id) {
      case ID_CONTENT_ENCODING_ORDER: return read_uint(extractor, element, &encoding->order);
      case ID_CONTENT_ENCODING_SCOPE: return read_uint(extractor, element, &encoding->scope);
      case ID_CONTENT_ENCODING_TYPE: return read_uint(extractor, element, &encoding->type);
      case ID_CONTENT_COMPRESSION: return ebml_stream_enter(&extractor->stream, element);
    }
  }
  if (element->depth == 6 && parent == ID_CONTENT_COMPRESSION) {
    if (id == ID_CONTENT_COMP_ALGO) return read_uint(extractor, element, &encoding->algo);
    if (id == ID_CONTENT_COMP_SETTINGS) {
      uint8_t* settings = matroska_content_settings(content, element->size);
      if (!settings) return skip(extractor, element);
      return ebml_stream_consume(&extractor->stream, element->size, settings, NULL);
    }
  }
  return skip(extractor, element);
}

// Sets up the decoder of a selected track's ContentEncodings, and decodes
// its CodecPrivate in place when they cover it. Returns NULL or the reason
// the track is unsupported.
static const char* setup_content(struct extractor* extractor, struct track_entry* track) {
#ifdef WUFFS_VP9_VIEWER
  uint8_t* stored = track->metadata.private_data;
#else
  uint8_t* stored = track->codec_private;
#endif
  struct matroska_codec_track content = {.private_size = track->codec_private_size};
  const char* reason = NULL;
  if (!matroska_content_setup(&track->content, true, true, stored, &content)) {
    reason = content.unsupported_encoding;
  } else if (content.private_size > MAX_CODEC_PRIVATE) {
    reason = "selected " VIDEO_CODEC_NAME " CodecPrivate exceeds 4096 bytes";
  } else {
    if (content.private_data) memcpy(stored, content.private_data, (size_t)content.private_size);
    track->codec_private_size = content.private_size;
    matroska_frame_decoder_free(&extractor->content);
    matroska_frame_decoder_init(&extractor->content, &content, MAX_BUFFERED_FRAME);
    extractor->encoded = content.encoding_count != 0;
  }
  matroska_codec_track_free(&content);
  return reason;
}
#endif

static const char* unsupported_track(const struct track_entry* track) {
#ifdef VIDEO_CONTENT_ENCODINGS
#ifdef VIEWER_SELECTS_AVC
  // H.264 plays through the packet scanner, which undoes its encodings.
  if ((track->seen & TRACK_ENCODINGS) && (track->is_avc || track->is_hevc)) {
    return "selected " VIDEO_CODEC_NAME " track uses unsupported ContentEncodings";
  }
#endif
#else
  if (track->seen & TRACK_ENCODINGS) {
    return "selected " VIDEO_CODEC_NAME " track uses unsupported ContentEncodings";
  }
#endif
  // FFmpeg assumes 1.0 below 0.01, and its time base needs a number.
  if (!isfinite(track->time_scale)) {
    return "selected " VIDEO_CODEC_NAME " track has an invalid TrackTimestampScale";
  }
  if (track->codec_delay > (uint64_t)INT64_MAX) {
    return "selected " VIDEO_CODEC_NAME " track has an invalid CodecDelay";
  }
#ifdef VIEWER_SELECTS_AVC
  // The AVC/HEVC reader loads its own decoder configuration of up to 1 MiB.
  if (track->is_avc || track->is_hevc) return NULL;
#endif
  if (track->codec_private_size > MAX_CODEC_PRIVATE) {
    return "selected " VIDEO_CODEC_NAME " CodecPrivate exceeds 4096 bytes";
  }
  return NULL;
}

static bool finish_track(struct extractor* extractor) {
  struct track_entry* track = &extractor->track;
  extractor->in_track = false;
  // FFmpeg makes no stream of an entry without a TrackNumber, a TrackType
  // or a CodecID, and its Blocks go to the first TrackEntry of a number: so
  // such an entry, or a later one of a number, is never selected.
  if (track->number == 0 || track->number > UINT64_C(0x00ffffffffffffff)) return true;
  if (ebml_track_find(&extractor->numbers, track->number)) return true;
  if (extractor->numbers.count == MAX_TRACKS) {
    return fail("too many TrackEntry elements (limit is 65536)");
  }
  if (!ebml_track_append(&extractor->numbers, track->number)) {
    return fail("allocating TrackEntry numbers failed");
  }
  if (track->type == 0 || !(track->seen & TRACK_CODEC)) return true;

  // In the combined player, prefer the first enabled supported default.
  // If none exists keep the first enabled supported non-default instead.
  // FFmpeg ignores FlagEnabled, so a disabled track plays when no enabled
  // video track exists (drop_disabled_selection).
  // Standalone tools still select by codec and ordinal in TrackEntry order.
  if (track->type != 1) return true;
  if (!track->disabled) extractor->saw_enabled_video = true;
#ifdef VIEWER_SELECTS_AVC
  if (!viewer_video_accept(track->number)) return true;
#endif
  if (!track->supported_codec) {
#ifdef WUFFS_VIEWER_AV1
    extractor->saw_unknown_video = true;
#endif
    return true;
  }
  unsigned rank = 2u * track->disabled + track->nondefault;
  bool better = !extractor->selected_track || rank < extractor->selected_rank;
#ifdef VIEWER_SELECTS_AVC
  bool catalog = extractor->catalog && !track->disabled &&
                 extractor->catalog->count < VIDEO_CHOICE_LIMIT;
  if (!better && !catalog) return true;
#else
  if (!better) return true;
#endif
#ifdef VIDEO_INDEX_OPTION
  // Count matching video tracks in TrackEntry order. Audio and video
  // encoded with a different codec do not consume an index.
  if (extractor->skip_matching_tracks) {
    extractor->skip_matching_tracks--;
    return true;
  }
#endif
  const char* reason = unsupported_track(track);
#ifdef VIDEO_CONTENT_ENCODINGS
#ifdef VIEWER_SELECTS_AVC
  bool avc = track->is_avc || track->is_hevc;
#else
  bool avc = false;
#endif
  if (!reason && !avc) {
    // The selected track's encodings, or none.
    reason = setup_content(extractor, track);
  }
  matroska_content_encodings_free(&track->content);
#endif
#if defined(VIEWER_SELECTS_AVC) && defined(WUFFS_VIEWER_CLASSIC)
  // A default VfW track with an unsupported compression code must not
  // displace another playable track. Inspect after private decompression.
  if (!reason && track->classic == MKV_VFW) {
    avi_track vfw = {0};
    if (!avi_vfw_header(&vfw, track->metadata.private_data, (size_t)track->codec_private_size) ||
        !vfw.codec) reason = "unsupported Video for Windows track";
  }
#endif
  if (reason) {
#ifdef WUFFS_VIEWER_AV1
    // Signal a packaging error if every matching track fails these checks.
    extractor->unsupported = reason;
    return true;
#else
    return fail(reason);
#endif
  }

#ifdef VIEWER_SELECTS_AVC
  if (catalog) video_choice_add(extractor->catalog, track->number, NULL);
  if (!better) return true;  // Probe only. Keep the highest ranked track.
#endif
  extractor->selected_track = track->number;
  extractor->selected_rank = rank;
  extractor->fallback = rank != 0;
#ifdef VIEWER_SELECTS_AVC
  if (extractor->catalog) extractor->fallback = true;
#endif
  extractor->track_scale = track->time_scale < 0.01 ? 1.0 : track->time_scale;
  extractor->codec_delay = track->codec_delay;
#ifdef WUFFS_VP9_VIEWER
  extractor->default_duration = track->metadata.default_duration_ns;
#else
  extractor->default_duration = track->default_duration;
#endif
#ifdef WUFFS_VIEWER_AV1
  extractor->selected_av1 = track->is_av1;
  extractor->selected_av2 = track->is_av2;
#ifdef VIEWER_SELECTS_AVC
  extractor->selected_avc = track->is_avc;
  extractor->selected_hevc = track->is_hevc;
#ifdef WUFFS_VIEWER_CLASSIC
  extractor->selected_classic = track->classic != MKV_UNKNOWN;
#endif
#endif
#endif
#ifdef WUFFS_VP9_VIEWER
  if (extractor->metadata) {
    *extractor->metadata = track->metadata;
    extractor->metadata->private_size = (size_t)track->codec_private_size;
  }
#else
  printf("track\t%" PRIu64 "\t" VIDEO_CODEC_ID "\t", track->number);
  if (!(track->seen & TRACK_PRIVATE)) {
    putchar('-');
  }
  for (size_t i = 0; i < track->codec_private_size; i++) {
    printf("%02x", (unsigned)track->codec_private[i]);
  }
  putchar('\n');
#endif
  return true;
}

// FFmpeg ignores FlagEnabled. The readers prefer an enabled track, and
// take a disabled one only when no enabled video track exists: once the
// TrackEntries are read, a disabled selection yields to any enabled one.
static void drop_disabled_selection(struct extractor* extractor) {
  if (extractor->selected_rank < 2 || !extractor->saw_enabled_video) return;
  extractor->selected_track = 0;
#ifdef WUFFS_VIEWER_AV1
  extractor->selected_av1 = false;
  extractor->selected_av2 = false;
#ifdef VIEWER_SELECTS_AVC
  extractor->selected_avc = false;
  extractor->selected_hevc = false;
  extractor->selected_classic = false;
#endif
#endif
}

#ifdef WUFFS_VP9_VIEWER
static bool selected_video(struct extractor* extractor) {
  drop_disabled_selection(extractor);
#ifdef WUFFS_VIEWER_AV1
  if (!extractor->selected_track && extractor->unsupported) return fail(extractor->unsupported);
  if (!extractor->selected_track && extractor->saw_unknown_video) {
    extractor->selection_failure = VP9_VIDEO_UNSUPPORTED;
    return false;
  }
  if (!extractor->probe && extractor->want_av1 != extractor->selected_av1) {
    extractor->selection_failure = VP9_VIDEO_NO_TRACK;
    return false;
  }
#endif
  if (!extractor->selected_track) extractor->selection_failure = VP9_VIDEO_NO_TRACK;
  return extractor->selected_track != 0;
}
#endif

// Apply RFC 9559 Section 11.2 with TrackTimestampScale 1.0 and zero delay.
// The unsigned magnitude also represents the absolute value of INT64_MIN.
// A Block's time, as FFmpeg's matroska_parse_block computes it in track
// ticks: (uint64_t)((double)Cluster Timestamp / TrackTimestampScale) plus
// the Block's delta, minus the CodecDelay ticks, plus after (the ticks of a
// laced frame after the Block's first), in uint64_t arithmetic and then
// signed, times the tick.
static bool block_time(const struct extractor* extractor, int32_t delta, uint64_t after,
                       int64_t* result) {
  uint64_t cluster;
  if (!matroska_cluster_ticks(extractor->cluster_timestamp, extractor->track_scale,
                              18446744073709551616.0, &cluster)) {
    return false;
  }
  uint64_t ticks = cluster + (uint64_t)(int64_t)delta - extractor->delay_ticks + after;
  int64_t signed_ticks = (int64_t)ticks;
  int64_t tick = (int64_t)extractor->tick_ns;
  if (signed_ticks > INT64_MAX / tick || signed_ticks < INT64_MIN / tick) return false;
  *result = signed_ticks * tick;
  return true;
}

static bool reserve_packet(struct extractor* extractor, size_t size) {
  if (size <= extractor->packet_capacity) return true;
  uint8_t* packet = realloc(extractor->packet, size);
  if (!packet) return false;
  extractor->packet = packet;
  extractor->packet_capacity = size;
  return true;
}

// Emit one frame read into memory. stored_size bytes at source_offset hold
// it in the input (with ContentEncodings, still encoded).
static bool emit_frame(struct extractor* extractor, const uint8_t* frame, size_t size,
                       int64_t timestamp, bool timed, bool keyframe, uint64_t source_offset,
                       uint64_t stored_size
#ifdef WUFFS_VP9_VIEWER
                       , const struct vp9_packet_location* location
#endif
                       ) {
#ifdef WUFFS_VP9_VIEWER
  // The player shows a frame without a timestamp at the previous one's.
  (void)timed;
  (void)keyframe;
  (void)source_offset;
  (void)stored_size;
  MS_TRACE(WEBM_PACKET, extractor->packet_index, timestamp, source_offset, size);
  MS_TRACE(WEBM_FLAGS, extractor->selected_track, keyframe, timed, stored_size);
  if (frame != extractor->packet) {
    // A decoded frame: the callbacks take the packet buffer.
    if (!reserve_packet(extractor, size)) return fail("allocating packet buffer failed");
    memmove(extractor->packet, frame, size);
  }
  extractor->checking_bookmark = false;
  if (extractor->emit_located) {
    if (!extractor->emit_located(extractor->context, extractor->packet, size,
                                 extractor->packet_index, timestamp, location)) return false;
  } else if (!extractor->emit(extractor->context, extractor->packet, size,
                              extractor->packet_index, timestamp)) {
    return false;
  }
#else
#ifdef WUFFS_AV2_EXTRACT
  wuffs_av2pack__transport transport;
  wuffs_base__status status = wuffs_av2pack__transport__initialize(
      &transport, sizeof transport, WUFFS_VERSION, 0);
  if (!status.repr) status = wuffs_av2pack__transport__matroska_packet(
      &transport, wuffs_base__make_slice_u8((uint8_t*)frame, size));
  if (status.repr) return fail(wuffs_base__status__message(&status));
#endif
  if (extractor->output && fwrite(frame, 1, size, extractor->output) != size) {
    return fail("writing the output failed");
  }
  char when[24] = "nopts";
  if (timed) snprintf(when, sizeof when, "%" PRId64, timestamp);
  printf("packet\t%" PRIu64 "\t%s\t%u\t%" PRIu64 "\t%" PRIu64 "\n",
         extractor->packet_index, when, keyframe ? 1u : 0u,
         extractor->output ? extractor->output_offset : source_offset,
         extractor->output ? (uint64_t)size : stored_size);
#endif
  extractor->packet_index++;
  extractor->output_offset += size;
  return true;
}

#ifdef WUFFS_VP9_VIEWER
// Where the viewer resumes at a Block's frame.
static struct vp9_packet_location block_location(const struct extractor* extractor,
                                                 const struct ebml_element* element, bool grouped) {
  const struct ebml_parent* parents = extractor->stream.parents;
  return (struct vp9_packet_location){
    .offset = grouped ? extractor->group_offset : element->header_offset,
    .segment_end = parents[0].end, .cluster_end = parents[1].end,
    .cluster_timestamp = extractor->cluster_timestamp, .track = extractor->selected_track,
    .timestamp_scale = extractor->timestamp_scale, .segment_unknown = parents[0].unknown,
    .cluster_unknown = parents[1].unknown,
#ifdef WUFFS_VIEWER_AV1
    .is_av1 = extractor->selected_av1,
#endif
#ifdef VIDEO_CONTENT_ENCODINGS
    .encoded = extractor->encoded,
#endif
    .default_duration = extractor->default_duration,
    .track_timestamp_scale = extractor->track_scale, .tick_ns = extractor->tick_ns,
    .delay_ticks = extractor->delay_ticks,
  };
}
#endif

// FFmpeg's vp9_parser: whether a frame is a keyframe, or -1 when it cannot
// tell (an unsupported profile). FFmpeg's packets take this flag.
#ifndef VIDEO_INDEX_OPTION
static int vp9_parser_keyframe(const uint8_t* frame, size_t size) {
  if (!size) return -1;
  // The frame marker, then the profile's low and high bits.
  unsigned bits = frame[0];
  unsigned profile = ((bits >> 5) & 1) | (((bits >> 4) & 1) << 1);
  unsigned at = 3;
  if (profile == 3) profile += (bits >> at--) & 1;
  if (profile > 3) return -1;
  if ((bits >> at) & 1) return 0;  // show_existing_frame.
  at--;
  return !((bits >> at) & 1);  // frame_type 0 is KEY_FRAME.
}
#endif

// The frames of the stored laced Block, as FFmpeg's matroska_parse_block
// times them, in track ticks: the first at the Block's time, each next one
// a lace duration later. The Block's duration is the BlockGroup's
// BlockDuration or else DefaultDuration * frames / TimestampScale, and lace
// n lasts duration * (n + 1) / frames - duration * n / frames. After a lace
// of no duration, the frames have no timestamp (AV_NOPTS_VALUE).
static bool emit_laces(struct extractor* extractor, uint64_t duration, bool block_key) {
  uint32_t count = extractor->lace_count;
  if (duration > (uint64_t)INT64_MAX) duration = (uint64_t)INT64_MAX;
  if (!duration && extractor->default_duration) {
    duration = extractor->default_duration * count / extractor->timestamp_scale;
  }
  bool timed = true;
  uint64_t ticks = 0;  // After the Block's time.
  int64_t timestamp = 0;
  uint64_t position = 0;
  for (uint32_t n = 0; n < count; n++) {
    uint64_t lace_duration = duration * (n + 1) / count - duration * n / count;
    uint64_t stored = extractor->lace_sizes[n];
    if (STRICT_EXTRACTION && !stored) return fail("empty selected lace");
    const uint8_t* frame = extractor->laced + position;
    uint64_t source_offset = extractor->lace_offset + position;
    position += stored;
    if (timed && !block_time(extractor, extractor->lace_delta, ticks, &timestamp)) {
      return fail("selected packet timestamp overflows signed nanoseconds");
    }
    bool skip = false;
#ifdef WUFFS_VP9_VIEWER
    // A bookmark resumes at its frame of the Block.
    skip = extractor->checking_bookmark && n < extractor->resume_lace;
#endif
    size_t size = (size_t)stored;
#ifdef VIDEO_CONTENT_ENCODINGS
    if (!skip && extractor->encoded) {
      const char* error = matroska_frame_decode(&extractor->content, frame, size, &frame, &size);
      if (error == matroska_frame_undecodable) {
        if (STRICT_EXTRACTION) return fail(error);
        fprintf(stderr, VIDEO_EXTRACTOR_NAME ": dropped an undecodable frame of a laced Block\n");
        skip = true;
      } else if (error) {
        return fail(error);
      }
    }
#endif
    if (STRICT_EXTRACTION && !size) return fail("empty decoded lace");
    // As in FFmpeg, an empty frame gives no packet.
    if (!skip && size) {
#ifdef VIDEO_INDEX_OPTION
      bool key = block_key && !n;
#else
      int parsed = -1;
#ifdef WUFFS_VIEWER_AV1
      if (!extractor->selected_av1) parsed = vp9_parser_keyframe(frame, size);
#else
      parsed = vp9_parser_keyframe(frame, size);
#endif
      // FFmpeg's AV1 parser reads the frame header; the first frame keeps
      // the Block's flag here, and the later ones are not keyframes.
      bool key = parsed >= 0 ? parsed == 1 : block_key && !n;
#endif
#ifdef WUFFS_VP9_VIEWER
      struct vp9_packet_location location = extractor->group_location;
      location.lace = n;
#endif
      if (!emit_frame(extractor, frame, size, timestamp, timed, key, source_offset, stored
#ifdef WUFFS_VP9_VIEWER
                      , &location
#endif
                      )) return false;
    }
    if (timed) {
      if (lace_duration && ticks <= UINT64_MAX - lace_duration) {
        ticks += lace_duration;
      } else {
        timed = false;
      }
    }
  }
  return true;
}

// A laced Block of the selected track. The Wuffs Block decoder reads the
// lace sizes as FFmpeg's matroska_parse_laces does; an invalid lace is
// damage. The frames are read whole into memory.
static bool read_laced_block(struct extractor* extractor, const struct ebml_element* element,
                             bool grouped, uint32_t flags) {
  wuffs_base__io_buffer* src = &extractor->stream.src;
  wuffs_ebml__block_decoder* block = &extractor->block;
  uint64_t end = element->payload_offset + element->size;
  wuffs_base__status status;
  for (;;) {
    status = wuffs_ebml__block_decoder__read_frames(block, src, end, (flags >> 1) & 3);
    if (status.repr != wuffs_base__suspension__short_read) break;
    if (!ebml_stream_refill(&extractor->stream)) return false;
  }
  if (status.repr) {
    const char* damage = wuffs_base__status__message(&status);
    if (grouped && !extractor->checking_bookmark) {
      fail_at(element, damage);
      extractor->group_damaged = true;
      return skip_bytes(extractor, end - wuffs_base__io_buffer__reader_position(src));
    }
    return damage_at(extractor, element, damage);
  }
  uint64_t offset = wuffs_base__io_buffer__reader_position(src);
  uint64_t size = end - offset;
  if (size > MAX_BUFFERED_FRAME) {
    return fail_at(element, "packet exceeds the 16 MiB input budget");
  }
  if (size > extractor->laced_capacity) {
    uint8_t* laced = realloc(extractor->laced, (size_t)size);
    if (!laced) return fail_at(element, "allocating packet buffer failed");
    extractor->laced = laced;
    extractor->laced_capacity = (size_t)size;
  }
  if (!ebml_stream_consume(&extractor->stream, size, extractor->laced, NULL)) return false;
  extractor->lace_count = wuffs_ebml__block_decoder__frame_count(block);
  for (uint32_t i = 0; i < extractor->lace_count; i++) {
    extractor->lace_sizes[i] = wuffs_ebml__block_decoder__frame_size(block, i);
  }
  extractor->lace_offset = offset;
  extractor->lace_delta = wuffs_ebml__block_decoder__timestamp_delta(block);
#ifdef WUFFS_VP9_VIEWER
  extractor->group_location = block_location(extractor, element, grouped);
#endif
  if (grouped) {
    extractor->group_pending = extractor->group_laced = true;
    return true;
  }
  return emit_laces(extractor, 0, (flags & 0x80) != 0);
}

static bool read_block(struct extractor* extractor,
                       const struct ebml_element* element) {
  wuffs_base__io_buffer* src = &extractor->stream.src;
  wuffs_ebml__block_decoder* block = &extractor->block;
  uint64_t end = element->payload_offset + element->size;
  wuffs_base__status status;
  for (;;) {
    status = wuffs_ebml__block_decoder__read_header(block, src, end);
    if (status.repr != wuffs_base__suspension__short_read) {
      break;
    }
    if (!ebml_stream_refill(&extractor->stream)) {
      return false;
    }
  }
  // FFmpeg keeps a BlockGroup's last Block, whatever its track.
  bool grouped = element->id == ID_BLOCK;
  if (grouped) extractor->group_pending = false;
  // FFmpeg's matroska_parse_block treats these as damage: an invalid
  // TrackNumber, a Block shorter than its header, an unknown track. FFmpeg
  // parses a whole BlockGroup before its Block, so a damaged Block recovers
  // from the group's last element.
  const char* damage = status.repr ? wuffs_base__status__message(&status) : NULL;
  uint64_t number = wuffs_ebml__block_decoder__track_number(block);
  // A bookmark resumes after the Tracks, which are then unknown here.
  if (!damage && extractor->numbers.count && !ebml_track_find(&extractor->numbers, number)) {
    damage = "Block references unknown TrackNumber";
  }
  if (damage && grouped && !extractor->checking_bookmark) {
    fail_at(element, damage);
    extractor->group_damaged = true;
    return skip_bytes(extractor, end - wuffs_base__io_buffer__reader_position(src));
  }
  if (damage) return damage_at(extractor, element, damage);
  uint64_t source_offset = wuffs_base__io_buffer__reader_position(src);
  uint64_t size = end - source_offset;
  if (number != extractor->selected_track) {
#ifdef WUFFS_VP9_VIEWER
    if (extractor->checking_bookmark) return fail_at(element, "video bookmark track changed");
#endif
    return skip_bytes(extractor, size);
  }

  uint32_t flags = wuffs_ebml__block_decoder__flags(block);
  if (flags & 0x06) return read_laced_block(extractor, element, grouped, flags);
  if (size == 0 || size > UINT64_MAX - extractor->output_offset) {
    return fail_at(element, "invalid selected packet size");
  }
  int64_t timestamp;
  if (!block_time(extractor, wuffs_ebml__block_decoder__timestamp_delta(block), 0, &timestamp)) {
    return fail_at(element,
                   "selected packet timestamp overflows signed nanoseconds");
  }
  // Each frame is read whole before it is emitted, so that a recovery from
  // damage leaves no partial frame in the output.
  if (size > MAX_BUFFERED_FRAME) {
    return fail_at(element, "packet exceeds the 16 MiB input budget");
  }
  if (!reserve_packet(extractor, (size_t)size)) {
    return fail_at(element, "allocating packet buffer failed");
  }
  if (!ebml_stream_consume(&extractor->stream, size, extractor->packet, NULL)) return false;
  const uint8_t* frame = extractor->packet;
  size_t frame_size = (size_t)size;
#ifdef VIDEO_CONTENT_ENCODINGS
  if (extractor->encoded) {
    const char* error = matroska_frame_decode(&extractor->content, extractor->packet, (size_t)size,
                                              &frame, &frame_size);
    if (error == matroska_frame_undecodable) {
      if (STRICT_EXTRACTION) return fail_at(element, error);
      // FFmpeg drops such a frame, and then the rest of its Cluster; the
      // player drops it alone (README.md).
      fprintf(stderr, VIDEO_EXTRACTOR_NAME ": dropped an undecodable frame at offset %" PRIu64 "\n",
              element->header_offset);
      return true;
    }
    if (error) return fail_at(element, error);
  }
#endif
#ifdef WUFFS_VP9_VIEWER
  struct vp9_packet_location location = block_location(extractor, element, grouped);
#endif
  if (grouped) {
    extractor->group_pending = true;
    extractor->group_laced = false;
    extractor->group_frame = frame;
    extractor->group_size = frame_size;
    extractor->group_timestamp = timestamp;
    extractor->group_source_offset = source_offset;
    extractor->group_stored_size = size;
#ifdef WUFFS_VP9_VIEWER
    extractor->group_location = location;
#endif
    return true;
  }
  return emit_frame(extractor, frame, frame_size, timestamp, true, (flags & 0x80) != 0, source_offset, size
#ifdef WUFFS_VP9_VIEWER
                    , &location
#endif
                    );
}

// The selected BlockGroup's Block, at the end of the group.
static bool finish_group(struct extractor* extractor) {
  extractor->in_group = false;
  if (extractor->group_damaged) {
    extractor->group_damaged = extractor->group_pending = false;
    extractor->damaged = true;
    return fail("damaged Block in BlockGroup");
  }
  if (!extractor->group_pending) return true;
  extractor->group_pending = false;
  if (extractor->group_laced) return emit_laces(extractor, extractor->group_duration, !extractor->group_reference);
  return emit_frame(extractor, extractor->group_frame, extractor->group_size,
                    extractor->group_timestamp, true, !extractor->group_reference,
                    extractor->group_source_offset, extractor->group_stored_size
#ifdef WUFFS_VP9_VIEWER
                    , &extractor->group_location
#endif
                    );
}

// A SeekHead's Seek: the first position of Info and of Tracks, as FFmpeg
// reads them (later entries find the element already read).
static bool read_seek_entry(struct extractor* extractor, const struct ebml_element* element) {
  if (element->id == ID_SEEK_ID || element->id == ID_SEEK_POSITION) {
    bool is_id = element->id == ID_SEEK_ID;
    if ((is_id ? extractor->seek_has_id : extractor->seek_has_position) || !element->size ||
        element->size > 8 ||
        !read_uint(extractor, element, is_id ? &extractor->seek_id : &extractor->seek_position)) {
      return fail_at(element, is_id ? "invalid SeekID" : "invalid SeekPosition");
    }
    *(is_id ? &extractor->seek_has_id : &extractor->seek_has_position) = true;
  } else {
    return skip(extractor, element);
  }
  if (extractor->seek_has_id && extractor->seek_has_position &&
      extractor->seek_position <= UINT64_MAX - extractor->segment_payload_offset) {
    uint64_t absolute = extractor->segment_payload_offset + extractor->seek_position;
    if (extractor->seek_id == ID_INFO && !extractor->late_info_offset) {
      extractor->late_info_offset = absolute;
    } else if (extractor->seek_id == ID_TRACKS && !extractor->late_tracks_offset) {
      extractor->late_tracks_offset = absolute;
    }
  }
  return true;
}

static bool load_late_metadata(struct extractor* extractor, const struct ebml_element* cluster);

// FFmpeg's track time base: ticks of TimestampScale * TrackTimestampScale
// ns, which avpriv_set_pts_info takes as an unsigned int, and CodecDelay
// converted to them by av_rescale_q, which rounds to the nearest, halves up
// (its divisor, the tick times 10^9 over their divisor, is even).
static bool track_time_base(struct extractor* extractor) {
  uint64_t tick;
  if (!matroska_track_tick(extractor->timestamp_scale, extractor->track_scale, &tick)) {
    // FFmpeg refuses a product above 4294967295; RFC 9559 sets no limit,
    // and with unit TrackTimestampScale its tick is TimestampScale (section
    // 11.2).
    return fail(tick ? "TimestampScale times TrackTimestampScale exceeds 4294967295"
                     : "the track's time base is zero");
  }
  extractor->tick_ns = tick;
  extractor->delay_ticks = matroska_delay_ticks(extractor->codec_delay, tick);
  return true;
}

static bool process_element(struct extractor* extractor,
                            const struct ebml_element* element) {
  struct ebml_stream* stream = &extractor->stream;
  size_t depth = element->depth;
  uint32_t parent = depth ? stream->parents[depth - 1].id : 0;
  uint32_t id = element->id;

#ifdef WUFFS_VP9_VIEWER
  // No later Cluster can establish the nominated Cluster's restart. A
  // pending BlockGroup has already been delivered by extract_started.
  if (extractor->cue_only && extractor->saw_cluster && depth < 2) return false;
#endif
  if (extractor->in_track && depth <= 2 && !finish_track(extractor)) {
    return false;
  }
  if (depth == 0 && extractor->saw_cluster) {
    // FFmpeg resynchronizes when a file extends beyond its Segment, as
    // concatenated files do: the next Clusters play on.
    return damage_at(extractor, element, "data after the Matroska Segment");
  }
  if (depth == 0 && id == EBML_ID_HEADER) {
    if (extractor->saw_header) {
      return fail_at(element, "multiple EBML documents are unsupported");
    }
    extractor->saw_header = true;
    return ebml_stream_enter(stream, element);
  }
  if (depth == 1 && parent == EBML_ID_HEADER && id == EBML_ID_DOC_TYPE) {
    char doc_type[10];
    if (extractor->saw_doc_type) {
      return fail_at(element, "duplicate DocType");
    }
    if (!read_label(extractor, element, doc_type, sizeof doc_type)) {
      return false;
    }
#if defined(WUFFS_VIEWER_AV1) || defined(WUFFS_AV2_EXTRACT)
    if (strcmp(doc_type, "webm") && strcmp(doc_type, "matroska")) {
      return fail_at(element, "DocType must be webm or matroska");
    }
#else
    if (strcmp(doc_type, "webm")) {
      return fail_at(element, "DocType must be webm");
    }
#endif
    extractor->saw_doc_type = true;
    return true;
  }
#if defined(WUFFS_VIEWER_AV1) || defined(WUFFS_AV2_EXTRACT)
  if (depth == 1 && parent == EBML_ID_HEADER &&
      (id == ID_EBML_READ_VERSION || id == ID_DOC_TYPE_READ_VERSION)) {
    unsigned field = id == ID_DOC_TYPE_READ_VERSION;
    uint64_t version;
    if (extractor->saw_read_version[field] || !read_uint(extractor, element, &version) ||
        !version || version > (field ? 4u : 1u)) {
      return fail_at(element, "invalid or unsupported EBML reader version");
    }
    extractor->saw_read_version[field] = true;
    return true;
  }
#endif
  if (depth == 0 && id == EBML_ID_SEGMENT) {
    if (!extractor->saw_doc_type) {
      return fail_at(element, "Segment precedes EBML DocType");
    }
    if (extractor->saw_segment) {
      return fail_at(element, "multiple Segments are unsupported");
    }
    extractor->saw_segment = true;
    extractor->segment_payload_offset = element->payload_offset;
    return ebml_stream_enter(stream, element);
  }
  if (depth == 1 && parent == EBML_ID_SEGMENT) {
    switch (id) {
      case ID_SEEK_HEAD:
        if (extractor->saw_cluster || element->size > MAX_SEEK_METADATA) break;
        return ebml_stream_enter(stream, element);
      case ID_INFO:
        // After the first Cluster FFmpeg skips Info and Tracks.
        if (extractor->recovered || extractor->saw_cluster) return skip(extractor, element);
        // Before it, a second Info replaces the first, from the defaults.
        extractor->saw_info = true;
        extractor->timestamp_scale = DEFAULT_TIMESTAMP_SCALE;
        return ebml_stream_enter(stream, element);
      case ID_TRACKS:
        // A second Tracks adds its tracks, as in FFmpeg.
        if (extractor->recovered || extractor->saw_cluster) return skip(extractor, element);
        extractor->saw_tracks = true;
        return ebml_stream_enter(stream, element);
      case EBML_ID_CLUSTER:
        if (!extractor->saw_cluster && !load_late_metadata(extractor, element)) return false;
        if (!extractor->saw_info || !extractor->saw_tracks) {
          return fail_at(element,
                         "Info and Tracks must precede the first Cluster");
        }
#ifdef WUFFS_VP9_VIEWER
        if (!selected_video(extractor)) return false;
#else
        drop_disabled_selection(extractor);
        if (!extractor->selected_track) {
          return fail_at(element, "no " VIDEO_CODEC_NAME " video track found before Cluster");
        }
#endif
        if (!extractor->saw_cluster && !track_time_base(extractor)) return false;
        extractor->saw_cluster = true;
        // RFC 9559 makes the Timestamp mandatory. FFmpeg's ebml_parse_nest
        // starts each Cluster from its default, 0, so Blocks before the
        // Timestamp, or in a Cluster without one, are timed from 0.
        extractor->cluster_timestamp = 0;
        if (extractor->start_cluster && extractor->start_cluster != element->header_offset) {
          uint64_t target = extractor->start_cluster;
          extractor->start_cluster = 0;
          struct ebml_element cluster;
          stream->depth = 1;
          if (target < element->header_offset || target >= stream->parents[0].end ||
              !seek_stream(extractor, target) || ebml_stream_next(stream, &cluster) != 1 ||
              cluster.depth != 1 || cluster.id != EBML_ID_CLUSTER) {
            return fail("restart position is not a Cluster");
          }
          return ebml_stream_enter(stream, &cluster);
        }
        extractor->start_cluster = 0;
        return ebml_stream_enter(stream, element);
    }
  }
  if (depth == 2 && parent == ID_SEEK_HEAD && id == ID_SEEK) {
    extractor->seek_has_id = extractor->seek_has_position = false;
    return ebml_stream_enter(stream, element);
  }
  if (depth == 3 && parent == ID_SEEK) return read_seek_entry(extractor, element);
  if (depth == 2 && parent == ID_INFO && id == ID_TIMESTAMP_SCALE) {
    // As in FFmpeg, a later TimestampScale replaces an earlier one, and an
    // empty or zero one means the default.
    if (element->size && !read_uint(extractor, element, &extractor->timestamp_scale)) {
      return false;
    }
    if (!element->size || !extractor->timestamp_scale) {
      extractor->timestamp_scale = DEFAULT_TIMESTAMP_SCALE;
    }
    return true;
  }
  if (depth == 2 && parent == ID_TRACKS && id == ID_TRACK_ENTRY) {
#ifdef VIDEO_CONTENT_ENCODINGS
    matroska_content_encodings_free(&extractor->track.content);
#endif
    memset(&extractor->track, 0, sizeof extractor->track);
#ifdef WUFFS_VP9_VIEWER
    extractor->track.metadata.color.matrix = 2;  // Unspecified.
#endif
    extractor->in_track = true;
    return ebml_stream_enter(stream, element);
  }
#ifdef WUFFS_VP9_VIEWER
  if (extractor->in_track && (!extractor->selected_track || extractor->fallback)) {
    if ((depth == 3 && parent == ID_TRACK_ENTRY && id == ID_VIDEO) ||
        (depth == 4 && parent == ID_VIDEO && id == ID_COLOUR)) {
      return ebml_stream_enter(stream, element);
    }
    if (depth == 5 && parent == ID_COLOUR && element->size > 0 && element->size <= 8) {
      if (id == ID_MATRIX_COEFFICIENTS) {
        return read_uint(extractor, element, &extractor->track.metadata.color.matrix);
      }
      if (id == ID_TRANSFER_CHARACTERISTICS) {
        return read_uint(extractor, element, &extractor->track.metadata.color.transfer);
      }
      if (id == ID_PRIMARIES) {
        return read_uint(extractor, element, &extractor->track.metadata.color.primaries);
      }
      if (id == ID_COLOUR_RANGE) {
        return read_uint(extractor, element, &extractor->track.metadata.color.range);
      }
      struct hdr_container* hdr = &extractor->track.metadata.hdr;
      if (id == HDR_MKV_ID_MAX_CLL) {
        hdr->has_max_cll = true;
        return read_uint(extractor, element, &hdr->max_cll);
      }
      if (id == HDR_MKV_ID_MAX_FALL) {
        hdr->has_max_fall = true;
        return read_uint(extractor, element, &hdr->max_fall);
      }
    }
    if (depth == 5 && parent == ID_COLOUR && id == HDR_MKV_ID_MASTERING) {
      return ebml_stream_enter(stream, element);
    }
    // The floats keep their bits; the hdr package converts them exactly.
    if (depth == 6 && parent == HDR_MKV_ID_MASTERING && id >= HDR_MKV_ID_MASTERING_FIRST &&
        id <= HDR_MKV_ID_MASTERING_LAST && (element->size == 4 || element->size == 8)) {
      unsigned i = (unsigned)(id - HDR_MKV_ID_MASTERING_FIRST);
      extractor->track.metadata.hdr.mastering_width[i] = (uint8_t)element->size;
      return read_uint(extractor, element, &extractor->track.metadata.hdr.mastering_bits[i]);
    }
    if (depth == 3 && parent == ID_TRACK_ENTRY && id == ID_DEFAULT_DURATION &&
        element->size > 0 && element->size <= 8) {
      return read_uint(extractor, element, &extractor->track.metadata.default_duration_ns);
    }
  }
#endif
#ifndef WUFFS_VP9_VIEWER
  if (depth == 3 && parent == ID_TRACK_ENTRY && extractor->in_track && id == ID_DEFAULT_DURATION &&
      element->size <= 8) {
    return read_uint(extractor, element, &extractor->track.default_duration);
  }
#endif
  if (depth == 3 && parent == ID_TRACK_ENTRY && extractor->in_track) {
    return read_track_field(extractor, element);
  }
#ifdef VIDEO_CONTENT_ENCODINGS
  if (depth >= 4 && extractor->in_track && (extractor->track.seen & TRACK_ENCODINGS)) {
    return read_content_encoding(extractor, element, parent);
  }
#endif
  if (depth == 2 && parent == EBML_ID_CLUSTER) {
#ifdef WUFFS_VP9_VIEWER
    if (extractor->cue_only) {
      if (!extractor->regular_file || stream->parents[1].unknown ||
          stream->parents[1].end > extractor->file_size) return false;
      if (id == ID_TIMESTAMP) {
        if (extractor->cue_timestamp || !element->size) return false;
        extractor->cue_timestamp = true;
      } else if (!extractor->cue_timestamp && (id == ID_SIMPLE_BLOCK || id == ID_BLOCK_GROUP)) {
        return false;
      }
    }
#endif
    switch (id) {
      case ID_TIMESTAMP:
        // A repeated one replaces the earlier one for the Blocks after it,
        // as in FFmpeg's matroska_parse_cluster.
        return read_uint(extractor, element, &extractor->cluster_timestamp);
      case ID_SIMPLE_BLOCK:
        return read_block(extractor, element);
      case ID_BLOCK_GROUP:
        extractor->in_group = true;
        extractor->group_pending = extractor->group_damaged = false;
        extractor->group_reference = false;
        extractor->group_laced = false;
        extractor->group_duration = 0;
        extractor->group_offset = element->header_offset;
        return ebml_stream_enter(stream, element);
      case ID_ENCRYPTED_BLOCK:
        // FFmpeg's syntax does not know this deprecated element, so it skips
        // it, as the packet scanner does.
        return skip(extractor, element);
    }
  }
  if (depth == 3 && parent == ID_BLOCK_GROUP && id == ID_BLOCK) {
    return read_block(extractor, element);
  }
  if (depth == 3 && parent == ID_BLOCK_GROUP && id == ID_BLOCK_DURATION && element->size <= 8) {
    // As in FFmpeg, a later BlockDuration replaces an earlier one.
    return read_uint(extractor, element, &extractor->group_duration);
  }
  if (depth == 3 && parent == ID_BLOCK_GROUP && id == ID_REFERENCE_BLOCK) {
    // Any ReferenceBlock, as FFmpeg counts them.
    extractor->group_reference = true;
  }
  return skip(extractor, element);
}

// At the first Cluster, Info or Tracks not yet read are read where the
// SeekHead places them, as FFmpeg and the packet scanner do; the Cluster is
// then read from its payload. Without any Info, FFmpeg's default
// TimestampScale applies.
static bool load_late_metadata(struct extractor* extractor, const struct ebml_element* cluster) {
  struct ebml_stream* stream = &extractor->stream;
  bool moved = false;
  for (int i = 0; i < 2; i++) {
    bool tracks = i == 1;
    uint64_t offset = tracks ? extractor->late_tracks_offset : extractor->late_info_offset;
    if (tracks ? extractor->saw_tracks : extractor->saw_info) continue;
    if (!offset) {
      if (!tracks) extractor->saw_info = true;
      continue;
    }
    moved = true;
    struct ebml_element e;
    stream->depth = 1;
    if (offset < extractor->segment_payload_offset || offset >= stream->parents[0].end ||
        !seek_stream(extractor, offset)) {
      return fail("cannot locate late Info or Tracks through SeekHead");
    }
    if (ebml_stream_next(stream, &e) != 1 || e.depth != 1 || e.id != (tracks ? ID_TRACKS : ID_INFO) ||
        e.unknown || e.size > MAX_SEEK_METADATA) {
      return fail("invalid SeekHead metadata target");
    }
    uint64_t end = e.payload_offset + e.size;
    if (!process_element(extractor, &e)) return false;
    while (wuffs_base__io_buffer__reader_position(&stream->src) < end) {
      if (ebml_stream_next(stream, &e) != 1) return fail("incomplete SeekHead metadata target");
      if (!process_element(extractor, &e)) return false;
    }
    if (extractor->in_track && !finish_track(extractor)) return false;
  }
  if (!moved) return true;
  stream->depth = 1;
  return seek_stream(extractor, cluster->payload_offset) ||
         fail("cannot return to the first Cluster");
}

static bool initialize_extractor(struct extractor* extractor, FILE* input, size_t chunk_size) {
#ifdef WUFFS_VP9_VIEWER
#ifdef _WIN32
  struct _stat64 file_info;
  extractor->regular_file = input && _fstat64(_fileno(input), &file_info) == 0 &&
      (file_info.st_mode & _S_IFMT) == _S_IFREG && file_info.st_size >= 0;
#else
  struct stat file_info;
  extractor->regular_file = input && fstat(fileno(input), &file_info) == 0 &&
      S_ISREG(file_info.st_mode) && file_info.st_size >= 0;
#endif
  if (extractor->regular_file) extractor->file_size = (uint64_t)file_info.st_size;
#endif
  extractor->timestamp_scale = DEFAULT_TIMESTAMP_SCALE;
  wuffs_base__status status = wuffs_ebml__block_decoder__initialize(
      &extractor->block, sizeof extractor->block, WUFFS_VERSION, 0);
  if (status.repr) {
    return fail(wuffs_base__status__message(&status));
  }
  return ebml_stream_init(&extractor->stream, input, chunk_size);
}

// The elements that FFmpeg's matroskadec syntax accepts at their level once
// the Clusters begin: a recovery searches from one byte after the last of
// them (MatroskaDemuxContext.resync_pos), as the packet scanner does.
static void note_element(struct extractor* extractor, const struct ebml_element* e) {
  uint32_t parent = e->depth ? extractor->stream.parents[e->depth - 1].id : 0;
  if (!extractor->saw_cluster && !(e->depth == 1 && e->id == EBML_ID_CLUSTER)) return;
  bool known = e->id == 0xEC || e->id == 0xBF;  // Void, CRC-32.
  if (e->depth == 1 && parent == EBML_ID_SEGMENT) {
    // SeekHead, Info, Tracks, Cues, Tags, Attachments, Chapters, Cluster.
    known |= e->id == 0x114D9B74 || e->id == ID_INFO || e->id == ID_TRACKS || e->id == 0x1C53BB6B ||
             e->id == 0x1254C367 || e->id == 0x1941A469 || e->id == 0x1043A770 || e->id == EBML_ID_CLUSTER;
  } else if (e->depth == 2 && parent == EBML_ID_CLUSTER) {
    // SimpleBlock, BlockGroup, Timestamp, Position, PrevSize.
    known |= e->id == ID_SIMPLE_BLOCK || e->id == ID_BLOCK_GROUP || e->id == ID_TIMESTAMP ||
             e->id == 0xA7 || e->id == 0xAB;
  } else if (e->depth == 3 && parent == ID_BLOCK_GROUP) {
    // Block, BlockAdditions, BlockDuration, DiscardPadding, ReferenceBlock,
    // CodecState.
    known |= e->id == ID_BLOCK || e->id == 0x75A1 || e->id == 0x9B || e->id == 0x75A2 ||
             e->id == ID_REFERENCE_BLOCK || e->id == 0xA4;
  } else {
    known = false;
  }
  if (known) extractor->resync_pos = e->header_offset;
}

// FFmpeg's matroska_resync: search the input from one byte after the
// recovery point for a Top-Level Element ID and continue there inside a
// Segment of unknown size. The end of the input ends the extraction.
static bool recover(struct extractor* extractor) {
  struct ebml_stream* stream = &extractor->stream;
  uint64_t from = extractor->resync_pos + 1;
  extractor->damaged = stream->damaged = false;
  if (wuffs_ebml__block_decoder__initialize(&extractor->block, sizeof extractor->block,
                                            WUFFS_VERSION, 0).repr) {
    return fail("cannot reinitialize the Block decoder");
  }
  uint64_t position = wuffs_base__io_buffer__reader_position(&stream->src);
  if (!seek_offset(stream->file, from)) {
    // A pipe cannot go back: search from where the reader is.
    if (from < position || !ebml_stream_consume(stream, from - position, NULL, NULL)) {
      extractor->ended = !stream->io_error;
      return !stream->io_error;
    }
  } else {
    stream->src.meta = wuffs_base__make_io_buffer_meta(0, 0, from, false);
  }
  uint64_t found;
  int result = ebml_stream_resync(stream, true, &found);
  if (result < 0) return fail("cannot read the input to resynchronize");
  extractor->resyncs++;
  extractor->recovered = true;
  extractor->in_group = extractor->group_pending = extractor->group_damaged = false;
  if (!result) {
    extractor->ended = true;
    return true;
  }
  fprintf(stderr, VIDEO_EXTRACTOR_NAME ": resynchronized at offset %" PRIu64 "\n", found);
  extractor->resync_pos = found;
  return true;
}

static bool extract_started(struct extractor* extractor) {
  struct ebml_element element;
  int next;
  for (;;) {
    next = ebml_stream_next(&extractor->stream, &element);
    if (next == 0) break;
    bool okay = next == 1;
#ifdef WUFFS_VP9_VIEWER
    if (okay && extractor->keep_going && !extractor->keep_going(extractor->context)) {
      return false;
    }
    // A bookmark points to a SimpleBlock or a BlockGroup.
    if (okay && extractor->checking_bookmark &&
        !(element.depth == 2 && (element.id == ID_SIMPLE_BLOCK || element.id == ID_BLOCK_GROUP)) &&
        !(element.depth == 3 && extractor->in_group)) {
      return fail_at(&element, "video bookmark no longer points to a SimpleBlock or BlockGroup");
    }
#endif
    if (okay) {
      // The group's end, before the next element is noted.
      if (extractor->in_group && element.depth <= 2) okay = finish_group(extractor);
      if (okay) note_element(extractor, &element);
      if (okay) okay = process_element(extractor, &element);
    }
    if (!okay) {
      // Damage after the first Cluster: resynchronize as FFmpeg does. A
      // bookmark must still point at its packet.
      struct ebml_stream* stream = &extractor->stream;
      if (STRICT_EXTRACTION || !(extractor->damaged || stream->damaged) || stream->io_error || stream->read_budget ||
          !extractor->saw_cluster ||
          extractor->checking_bookmark) {
        return false;
      }
      if (!recover(extractor)) return false;
      if (extractor->ended) {
        next = 0;
        break;
      }
      continue;
    }
#ifdef WUFFS_VIEWER_AV1
    if (extractor->probe && extractor->saw_cluster) return true;
#endif
  }
  if (next < 0 || (extractor->in_track && !finish_track(extractor))) {
    return false;
  }
  if (extractor->in_group && !finish_group(extractor)) {
    // A damaged last BlockGroup is dropped: nothing follows it.
    if (STRICT_EXTRACTION || !extractor->damaged) return false;
    extractor->damaged = false;
  }
  if (!extractor->saw_segment || !extractor->saw_info || !extractor->saw_tracks) {
    return fail("input is missing Segment, Info, or Tracks");
  }
#ifdef WUFFS_VP9_VIEWER
  if (extractor->checking_bookmark) return fail("video bookmark points past available packets");
  return selected_video(extractor);
#else
  drop_disabled_selection(extractor);
  return extractor->selected_track || fail("no " VIDEO_CODEC_NAME " video track found");
#endif
}

static bool extract(struct extractor* extractor, FILE* input, size_t chunk_size) {
  return initialize_extractor(extractor, input, chunk_size) && extract_started(extractor);
}

static void release_extractor(struct extractor* extractor) {
  free(extractor->numbers.data);
  extractor->numbers = (struct ebml_tracks){0};
  free(extractor->packet);
  extractor->packet = NULL;
  extractor->packet_capacity = 0;
  free(extractor->laced);
  extractor->laced = NULL;
  extractor->laced_capacity = 0;
#ifdef VIDEO_CONTENT_ENCODINGS
  matroska_content_encodings_free(&extractor->track.content);
  matroska_frame_decoder_free(&extractor->content);
#endif
}

#ifdef WUFFS_VP9_VIEWER
#ifdef WUFFS_VIEWER_AV1
// Use exactly the packet reader's TrackEntry logic. Probe only the preamble,
// never dispatch packets, and leave the caller's seekable file where it was.
enum vp9_video_result viewer_detect_codec(FILE* source, bool* is_av1,
    vp9_play_continue keep_going, void* context) {
  fpos_t position;
  if (!source || !is_av1) return VP9_VIDEO_ERROR;
#ifdef WUFFS_VIEWER_MP4_VIDEO
  if (mp4_video_source(source)) return mp4_video_detect_codec(source, is_av1, keep_going, context);
#endif
  if (fgetpos(source, &position) || fseek(source, 0, SEEK_SET)) return VP9_VIDEO_ERROR;
  struct extractor extractor = {0};
  extractor.probe = true;
  extractor.keep_going = keep_going;
  extractor.context = context;
  bool okay = extract(&extractor, source, EBML_DEFAULT_CHUNK_SIZE);
  release_extractor(&extractor);
  if (fsetpos(source, &position)) return VP9_VIDEO_ERROR;
  if (extractor.selection_failure) return extractor.selection_failure;
  if (!okay) return VP9_VIDEO_ERROR;
  *is_av1 = extractor.selected_av1;
  return VP9_VIDEO_COMPLETE;
}

#ifdef VIEWER_SELECTS_AVC
void viewer_video_catalog(FILE* source, struct video_choices* tracks,
                          vp9_play_continue keep_going, void* context) {
  if (tracks->count < 2) return;
  struct video_choices result = {0};
  struct extractor e = {.probe = true, .consider_avc = true, .catalog = &result,
                        .keep_going = keep_going, .context = context};
  fpos_t position;
  bool ok = false;
  if (source && !fgetpos(source, &position) && !fseek(source, 0, SEEK_SET)) {
    ok = extract(&e, source, EBML_DEFAULT_CHUNK_SIZE);
    release_extractor(&e);
    if (fsetpos(source, &position)) ok = false;
  }
  bool selected = false;
  for (unsigned i = 0; ok && i < result.count; ++i) {
    if (result.tracks[i].id == e.selected_track) {
      result.selected = i;
      selected = true;
    }
    for (unsigned j = 0; j < tracks->count; ++j) {
      if (result.tracks[i].id == tracks->tracks[j].id) {
        result.tracks[i] = tracks->tracks[j];
        break;
      }
    }
  }
  if (selected) *tracks = result;
  else tracks->count = 0;
}

enum vp9_video_result viewer_detect_video(FILE* source, struct viewer_video_choice* choice,
    vp9_play_continue keep_going, void* context) {
  fpos_t position;
  if (!source || !choice) return VP9_VIDEO_ERROR;
  choice->track = 0;
#ifdef WUFFS_VIEWER_MP4_VIDEO
  if (mp4_video_source(source)) {
    bool av1 = false;
    enum vp9_video_result result = mp4_video_detect_codec(source, &av1, keep_going, context);
    choice->codec = av1 ? VIEWER_VIDEO_AV1 : VIEWER_VIDEO_VP9;
    return result;
  }
#endif
  if (fgetpos(source, &position) || fseek(source, 0, SEEK_SET)) return VP9_VIDEO_ERROR;
  struct extractor extractor = {0};
  extractor.probe = true;
  extractor.consider_avc = true;
  extractor.keep_going = keep_going;
  extractor.context = context;
  bool okay = extract(&extractor, source, EBML_DEFAULT_CHUNK_SIZE);
  release_extractor(&extractor);
  if (fsetpos(source, &position)) return VP9_VIDEO_ERROR;
  if (extractor.selection_failure) return extractor.selection_failure;
  if (!okay) return VP9_VIDEO_ERROR;
  choice->codec = extractor.selected_av2 ? VIEWER_VIDEO_AV2 :
                  extractor.selected_hevc ? VIEWER_VIDEO_HEVC :
                  extractor.selected_avc ? VIEWER_VIDEO_AVC :
                  extractor.selected_classic ? VIEWER_VIDEO_CLASSIC :
                  extractor.selected_av1 ? VIEWER_VIDEO_AV1 : VIEWER_VIDEO_VP9;
  choice->track = extractor.selected_track;
  return VP9_VIDEO_COMPLETE;
}
#endif
#endif

static enum vp9_video_result extract_video_at(FILE* source, bool want_av1, uint64_t cluster,
    vp9_play_packet packet, vp9_play_located_packet located,
    vp9_play_continue keep_going, void* context, struct vp9_track_metadata* metadata,
    size_t* read_budget, bool cue_only) {
  if (!source || (!packet && !located)) return VP9_VIDEO_ERROR;
#ifdef WUFFS_VIEWER_MP4_VIDEO
  if (cluster && mp4_video_source(source)) return VP9_VIDEO_ERROR;
  if (mp4_video_source(source)) {
    return mp4_video_extract(source, want_av1, packet, located, keep_going, context, metadata);
  }
#endif
#ifdef WUFFS_VIEWER_IVF
  if (!cluster && !read_budget && ivf_probe(source, NULL) != IVF_NONE)
    return ivf_extract(source, want_av1, NULL, 0, packet, located, keep_going, context, metadata);
#endif
  struct extractor extractor = {0};
  extractor.want_av1 = want_av1;
  extractor.start_cluster = cluster;
  extractor.cue_only = cue_only;
  extractor.emit = packet;
  extractor.emit_located = located;
  extractor.keep_going = keep_going;
  extractor.context = context;
  extractor.metadata = metadata;
  bool okay = initialize_extractor(&extractor, source, EBML_DEFAULT_CHUNK_SIZE);
  if (okay) {
    // Full VP9/AV1 scans already own a 64 KiB buffer. Use all of it
    // for regular files and check cancellation before every refill.
    // Keep probes, bounded Cue windows and pipes on the small reader.
    bool sequential = located && extractor.regular_file && !read_budget;
    if (sequential) extractor.stream.chunk_size = EBML_MAX_CHUNK_SIZE;
    extractor.stream.read_budget = read_budget;
    if (read_budget || sequential) {
      extractor.stream.read_live = keep_going;
      extractor.stream.read_context = context;
    }
    okay = extract_started(&extractor);
  }
  release_extractor(&extractor);
  if (extractor.selection_failure) return extractor.selection_failure;
  return okay ? VP9_VIDEO_COMPLETE : VP9_VIDEO_ERROR;
}

static enum vp9_video_result extract_video(FILE* source, bool want_av1,
    vp9_play_packet packet, vp9_play_located_packet located,
    vp9_play_continue keep_going, void* context, struct vp9_track_metadata* metadata) {
  return extract_video_at(source, want_av1, 0, packet, located, keep_going, context, metadata, NULL, false);
}

#ifdef WUFFS_VIEWER_AV1
// Packets from the Cluster at cluster (a Cue's; zero: the first), numbered
// from zero there. The located bookmarks are absolute.
enum vp9_video_result viewer_extract_located_from_cluster(FILE* source, bool want_av1,
    uint64_t cluster, vp9_play_located_packet packet, vp9_play_continue keep_going,
    void* context, struct vp9_track_metadata* metadata, size_t* read_budget) {
  return extract_video_at(source, want_av1, cluster, NULL, packet, keep_going, context, metadata,
                          read_budget, false);
}

enum vp9_video_result viewer_extract_located_in_cluster(FILE* source, bool want_av1,
    uint64_t cluster, vp9_play_located_packet packet, vp9_play_continue keep_going,
    void* context, struct vp9_track_metadata* metadata, size_t* read_budget) {
  if (!cluster || !read_budget) return VP9_VIDEO_ERROR;
  return extract_video_at(source, want_av1, cluster, NULL, packet, keep_going, context, metadata,
                          read_budget, true);
}
#endif

enum vp9_video_result vp9_play_extract_video_metadata(
    FILE* source, vp9_play_packet packet, vp9_play_continue keep_going,
    void* context, struct vp9_track_metadata* metadata) {
  return extract_video(source, false, packet, NULL, keep_going, context, metadata);
}

enum vp9_video_result vp9_play_extract_located(FILE* source, vp9_play_located_packet packet,
    vp9_play_continue keep_going, void* context, struct vp9_track_metadata* metadata) {
  return extract_video(source, false, NULL, packet, keep_going, context, metadata);
}

#ifdef WUFFS_VIEWER_AV1
enum vp9_video_result av1_play_extract_located(FILE* source, vp9_play_located_packet packet,
    vp9_play_continue keep_going, void* context, struct vp9_track_metadata* metadata) {
  return extract_video(source, true, NULL, packet, keep_going, context, metadata);
}
#endif

static enum vp9_video_result extract_from(FILE* source, bool want_av1, const struct vp9_packet_location* location,
    uint64_t packet_number, vp9_play_packet packet, vp9_play_located_packet located,
    vp9_play_continue keep_going, void* context) {
#ifdef WUFFS_VIEWER_IVF
  if (location && location->ivf)
    return ivf_extract(source, want_av1, location, packet_number, packet, located,
                       keep_going, context, NULL);
#endif
#ifdef WUFFS_VIEWER_MP4_VIDEO
  if (location && location->mp4) {
    return mp4_video_extract_from(source, want_av1, location, packet_number, packet, located,
                                  keep_going, context);
  }
#endif
  if (!source || (!packet && !located) || !location || location->mp4 || !location->track || !location->timestamp_scale ||
      !location->tick_ns ||
      location->offset >= location->cluster_end || location->cluster_end > location->segment_end) {
    return VP9_VIDEO_ERROR;
  }
  struct extractor extractor = {0};
#ifdef WUFFS_VIEWER_AV1
  if (location->is_av1 != want_av1) return VP9_VIDEO_ERROR;
  extractor.selected_av1 = want_av1;
#endif
  extractor.want_av1 = want_av1;
#ifdef VIDEO_CONTENT_ENCODINGS
  if (location->encoded) {
    // The bookmark keeps no ContentEncodings: read the Tracks again, as the
    // first scan selected the track, up to the first Cluster.
#ifdef WUFFS_VIEWER_AV1
    struct extractor probe = {0};
    probe.probe = true;
    probe.want_av1 = want_av1;
    probe.keep_going = keep_going;
    probe.context = context;
    bool found = seek_offset(source, 0) && extract(&probe, source, EBML_DEFAULT_CHUNK_SIZE) &&
                 probe.selected_track == location->track && probe.encoded;
    extractor.content = probe.content;
    extractor.encoded = found;
    // The TrackEntry numbers move too.
    extractor.numbers = probe.numbers;
    probe.numbers = (struct ebml_tracks){0};
    memset(&probe.content, 0, sizeof probe.content);
    release_extractor(&probe);
    if (!found) {
      release_extractor(&extractor);
      return VP9_VIDEO_ERROR;
    }
#else
    return VP9_VIDEO_ERROR;
#endif
  }
#endif
  if (!seek_offset(source, location->offset) ||
      !initialize_extractor(&extractor, source, EBML_DEFAULT_CHUNK_SIZE)) {
    release_extractor(&extractor);
    return VP9_VIDEO_ERROR;
  }
  extractor.emit = packet;
  extractor.emit_located = located;
  extractor.keep_going = keep_going;
  extractor.context = context;
  // The index captured these absolute bounds while walking the containing
  // masters. Continue through the normal bounded EBML reader from the block.
  extractor.stream.src.meta.pos = location->offset;
  extractor.stream.depth = 2;
  extractor.stream.parents[0] = (struct ebml_parent){EBML_ID_SEGMENT, location->segment_unknown,
                                                    location->segment_end};
  extractor.stream.parents[1] = (struct ebml_parent){EBML_ID_CLUSTER, location->cluster_unknown,
                                                    location->cluster_end};
  extractor.timestamp_scale = location->timestamp_scale;
  extractor.cluster_timestamp = location->cluster_timestamp;
  extractor.selected_track = location->track;
  extractor.default_duration = location->default_duration;
  extractor.track_scale = location->track_timestamp_scale;
  extractor.tick_ns = location->tick_ns;
  extractor.delay_ticks = location->delay_ticks;
  extractor.resume_lace = location->lace;
  extractor.packet_index = packet_number;
  extractor.saw_header = extractor.saw_doc_type = extractor.saw_segment = true;
  extractor.saw_info = extractor.saw_tracks = extractor.saw_cluster = true;
  extractor.checking_bookmark = true;
  bool okay = extract_started(&extractor);
  release_extractor(&extractor);
  return okay ? VP9_VIDEO_COMPLETE : VP9_VIDEO_ERROR;
}

enum vp9_video_result vp9_play_extract_from(FILE* source, const struct vp9_packet_location* location,
    uint64_t packet_number, vp9_play_packet packet, vp9_play_continue keep_going, void* context) {
  return extract_from(source, false, location, packet_number, packet, NULL, keep_going, context);
}

enum vp9_video_result vp9_play_extract_from_located(FILE* source, const struct vp9_packet_location* location,
    uint64_t packet_number, vp9_play_located_packet packet, vp9_play_continue keep_going, void* context) {
  return extract_from(source, false, location, packet_number, NULL, packet, keep_going, context);
}

#ifdef WUFFS_VIEWER_AV1
enum vp9_video_result av1_play_extract_from_located(FILE* source, const struct vp9_packet_location* location,
    uint64_t packet_number, vp9_play_located_packet packet, vp9_play_continue keep_going, void* context) {
  return extract_from(source, true, location, packet_number, NULL, packet, keep_going, context);
}
#endif

enum vp9_video_result vp9_play_extract_video(
    FILE* source, vp9_play_packet packet, vp9_play_continue keep_going,
    void* context) {
  return vp9_play_extract_video_metadata(source, packet, keep_going, context, NULL);
}

bool vp9_play_extract(FILE* source, vp9_play_packet packet,
                      vp9_play_continue keep_going, void* context) {
  return vp9_play_extract_video(source, packet, keep_going, context) == VP9_VIDEO_COMPLETE;
}
#else
static void usage(FILE* output) {
#ifdef VIDEO_INDEX_OPTION
  fputs("Usage: " VIDEO_EXTRACTOR_NAME " [--chunk-size 1..65536] [" VIDEO_INDEX_OPTION " 0..65535] INPUT OUTPUT\n"
        "       " VIDEO_EXTRACTOR_NAME " [--chunk-size 1..65536] [" VIDEO_INDEX_OPTION " 0..65535] --index-only INPUT\n"
        "The " VIDEO_CODEC_NAME " index counts " VIDEO_CODEC_NAME " video tracks in TrackEntry order. The default is 0.\n", output);
#else
  fputs("Usage: " VIDEO_EXTRACTOR_NAME " [--chunk-size 1..65536] INPUT OUTPUT\n"
        "       " VIDEO_EXTRACTOR_NAME " [--chunk-size 1..65536] --index-only INPUT\n", output);
#endif
}

static FILE* open_input(const command_char* path) {
#ifdef _MSC_VER
  FILE* file = NULL;
  errno = _wfopen_s(&file, path, L"rb");
  return file;
#elif defined(_WIN32)
  return _wfopen(path, L"rb");
#else
  return fopen(path, "rb");
#endif
}

static FILE* create_output(const command_char* path) {
#ifdef _MSC_VER
  int fd;
  errno = _wsopen_s(&fd, path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                    _SH_DENYRW, _S_IREAD | _S_IWRITE);
  if (errno) {
    return NULL;
  }
#elif defined(_WIN32)
  int fd = _wopen(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                  _S_IREAD | _S_IWRITE);
#else
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
#endif
  if (fd < 0) {
    return NULL;
  }
#ifdef _WIN32
  FILE* file = _fdopen(fd, "wb");
#else
  FILE* file = fdopen(fd, "wb");
#endif
  if (!file) {
    int saved_errno = errno;
#ifdef _WIN32
    _close(fd);
#else
    close(fd);
#endif
    if (command_remove(path) != 0) {
      perror(VIDEO_EXTRACTOR_NAME ": remove partial output");
    }
    errno = saved_errno;
  }
  return file;
}

int command_main(int argc, command_char** argv) {
  if (argc == 2 && !command_compare(argv[1], COMMAND_TEXT("--help"))) {
    usage(stdout);
    return 0;
  }
  size_t chunk_size = EBML_DEFAULT_CHUNK_SIZE;
  int input_arg = 1;
  if (argc > 3 && !command_compare(argv[1], COMMAND_TEXT("--chunk-size"))) {
    command_char* end;
    errno = 0;
    unsigned long count = command_to_ulong(argv[2], &end, 10);
    if (argv[2][0] < '0' || argv[2][0] > '9' || *end != 0 || errno ||
        count < 1 || count > EBML_MAX_CHUNK_SIZE) {
      usage(stderr);
      return 2;
    }
    chunk_size = (size_t)count;
    input_arg = 3;
  }
#ifdef VIDEO_INDEX_OPTION
#define INDEX_ARGUMENT(s) COMMAND_TEXT(s)
  size_t skip_matching_tracks = 0;
  if (argc > input_arg && !command_compare(argv[input_arg], INDEX_ARGUMENT(VIDEO_INDEX_OPTION))) {
    if (argc <= input_arg + 1) {
      usage(stderr);
      return 2;
    }
    const command_char* value = argv[input_arg + 1];
    command_char* end;
    errno = 0;
    unsigned long count = command_to_ulong(value, &end, 10);
    if (value[0] < '0' || value[0] > '9' || *end != 0 || errno || count >= MAX_TRACKS) {
      usage(stderr);
      return 2;
    }
    skip_matching_tracks = (size_t)count;
    input_arg += 2;
  }
#endif
  bool index_only = argc > input_arg &&
      !command_compare(argv[input_arg], COMMAND_TEXT("--index-only"));
  if (index_only) {
    input_arg++;
  }
  if (argc != input_arg + (index_only ? 1 : 2) ||
      !command_compare(argv[input_arg], COMMAND_TEXT("--chunk-size"))) {
    usage(stderr);
    return 2;
  }

#ifdef SIGPIPE
  signal(SIGPIPE, SIG_IGN);
#endif
  FILE* input = open_input(argv[input_arg]);
  if (!input) {
    perror(VIDEO_EXTRACTOR_NAME ": open input");
    return 1;
  }
  const command_char* output_path = index_only ? NULL : argv[input_arg + 1];
  FILE* output = output_path ? create_output(output_path) : NULL;
  if (output_path && !output) {
    perror(VIDEO_EXTRACTOR_NAME ": create new output");
    fclose(input);
    return 1;
  }

  struct extractor extractor = {0};
  extractor.output = output;
#ifdef VIDEO_INDEX_OPTION
  extractor.skip_matching_tracks = skip_matching_tracks;
#endif
  bool okay = extract(&extractor, input, chunk_size);
  release_extractor(&extractor);
  if (fclose(input) != 0) {
    perror(VIDEO_EXTRACTOR_NAME ": close input");
    okay = false;
  }
  if (output && fclose(output) != 0) {
    perror(VIDEO_EXTRACTOR_NAME ": close output");
    okay = false;
  }
  if (fflush(stdout) != 0 || ferror(stdout)) {
    perror(VIDEO_EXTRACTOR_NAME ": write index");
    okay = false;
  }
  if (!okay && output_path && command_remove(output_path) != 0) {
    perror(VIDEO_EXTRACTOR_NAME ": remove partial output");
  }
  return okay ? 0 : 1;
}
#endif
