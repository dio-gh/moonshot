/* Host conformance driver for AV1 header sequencing and retained key output.
   The viewer includes this file with WUFFS_AV1_PLAYER to share the packet,
   reference and display paths without the command-line driver. */
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#define WUFFS_IMPLEMENTATION
#if defined(WUFFS_AV1_PLAYER) && defined(WUFFS_VIEWER_AV1)
// The combined viewer gets base and SHA-256 from the VP9 translation unit.
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__AV1
#else
#define WUFFS_CONFIG__MODULE__BASE__CORE
#ifdef WUFFS_AV1_PLAYER
#define WUFFS_CONFIG__MODULE__SHA256
#endif
#endif
#include "wuffs-av1.c"
#if defined(WUFFS_AV1_PLAYER) && !defined(WUFFS_VIEWER_AV1)
#include "wuffs-sha256.c"
#endif
#include "av1_frame_decode_job.h"

enum {
  MAX_PACKET_SIZE = 256 * 1024 * 1024,
  FIXTURE_PICTURE_SIZE = 16 * 16 * 3 / 2,
  CASE22_PICTURE_SIZE = 1920 * 1080 * 3 / 2,
  SEQUENCE_SLOTS = AV1_FRAME_SLOTS,
  SEQUENCE_PICTURES = SEQUENCE_SLOTS + 1,
};

#if !defined(WUFFS_AV1_PLAYER) || !defined(_WIN32)
static const uint64_t NANOSECONDS_PER_SECOND = UINT64_C(1000000000);
#endif

#ifndef WUFFS_AV1_PLAYER
static const uint64_t SEQUENCE_LIMIT_NS = UINT64_C(180000000000);

typedef struct {
  int64_t frame;
  uint32_t order_hint;
} binding;

// Each stdin record is size (u32 LE), PTS in nanoseconds (i64 LE), and packet bytes.
// The first record is the AV1 CodecPrivate sequence OBUs, without its four-byte prefix.
static int read_packet_header(uint32_t* size, int64_t* pts) {
  uint8_t header[12];
  size_t got = fread(header, 1, sizeof header, stdin);
  if (got == 0 && feof(stdin)) {
    return 0;
  }
  if (got != sizeof header) {
    fputs("av1_temporal: incomplete packet record\n", stderr);
    return -1;
  }
  *size = wuffs_base__peek_u32le__no_bounds_check(header);
  uint64_t raw_pts = wuffs_base__peek_u64le__no_bounds_check(header + 4);
  *pts = raw_pts <= INT64_MAX ? (int64_t)raw_pts : -1 - (int64_t)(UINT64_MAX - raw_pts);
  return 1;
}

typedef struct {
  uint8_t* bytes;
  size_t capacity;
} packet_input;

// Bound both the retained allocation and the effect of a truncated size
// prefix. Keep one allocation through the run. Configuration and media
// bytes are consumed or copied into their own slots before the next read.
static bool read_packet_payload(packet_input* buffer, wuffs_base__slice_u8* packet, uint32_t size) {
  if (size > MAX_PACKET_SIZE) {
    fputs("av1_temporal: packet exceeds 256 MiB input budget\n", stderr);
    return false;
  }
  size_t used = 0;
  do {
    if (used == buffer->capacity) {
      size_t next = used ? 2 * used : 65536;
      uint8_t* p = realloc(buffer->bytes, next);
      if (!p) {
        fputs("av1_temporal: packet allocation failed\n", stderr);
        return false;
      }
      buffer->bytes = p;
      buffer->capacity = next;
    }
    size_t end = size < buffer->capacity ? size : buffer->capacity;
    if (fread(buffer->bytes + used, 1, end - used, stdin) != end - used) {
      fputs("av1_temporal: incomplete packet\n", stderr);
      return false;
    }
    used = end;
  } while (used < size);
  *packet = wuffs_base__make_slice_u8(buffer->bytes, size);
  return true;
}

static int read_packet(packet_input* buffer, wuffs_base__slice_u8* packet, int64_t* pts) {
  uint32_t size = 0;
  int got = read_packet_header(&size, pts);
  return got == 1 && !read_packet_payload(buffer, packet, size) ? -1 : got;
}

static bool expect_status(wuffs_base__status status, const char* expected) {
  if (status.repr == expected) {
    return true;
  }
  fprintf(stderr, "av1_temporal: got %s, expected %s\n",
          status.repr ? status.repr : "success", expected ? expected : "success");
  return false;
}

static bool write_pts(int64_t pts) {
  uint8_t header[8];
  wuffs_base__poke_u64le__no_bounds_check(header, (uint64_t)pts);
  return fwrite(header, 1, sizeof header, stdout) == sizeof header;
}

static bool trace_frame(wuffs_av1__frame_prefix* reader, binding slots[8],
                        int64_t frame, int64_t packet, int64_t pts) {
  const uint32_t type = wuffs_av1__frame_prefix__frame_type(reader);
  const uint32_t shown = wuffs_av1__frame_prefix__shown(reader);
  const uint32_t showable = wuffs_av1__frame_prefix__showable(reader);
  const uint32_t hint = wuffs_av1__frame_prefix__resolved_order_hint(reader);
  const uint32_t refresh = wuffs_av1__frame_prefix__effective_refresh_flags(reader);
  const uint32_t mask = wuffs_av1__frame_prefix__valid_mask(reader);
  const uint32_t width = wuffs_av1__frame_prefix__width(reader);
  const uint32_t height = wuffs_av1__frame_prefix__height(reader);
  const uint32_t primary = wuffs_av1__frame_prefix__primary_slot(reader);
  int32_t existing = -1;
  binding current = {frame, hint};
  if (type == 4) {
    uint32_t slot = wuffs_av1__frame_prefix__existing_slot(reader);
    if (slot >= 8 || slots[slot].frame < 0 || slots[slot].order_hint != hint) {
      fputs("av1_temporal: existing slot did not resolve to a retained picture\n", stderr);
      return false;
    }
    existing = (int32_t)slot;
    current = slots[slot];
  }
  int32_t refs[7];
  int64_t sources[7];
  for (uint32_t i = 0; i < 7; i++) {
    uint32_t slot = wuffs_av1__frame_prefix__reference_slot(reader, i);
    refs[i] = slot < 8 ? (int32_t)slot : -1;
    sources[i] = -1;
    if (slot < 8) {
      if (slots[slot].frame < 0 ||
          slots[slot].order_hint != wuffs_av1__frame_prefix__reference_order_hint(reader, i)) {
        fputs("av1_temporal: inter reference did not resolve to a retained picture\n", stderr);
        return false;
      }
      sources[i] = slots[slot].frame;
    }
  }
  for (uint32_t i = 0; i < 8; i++) {
    if ((mask & (1u << i)) == 0) {
      slots[i] = (binding){-1, 0};
    } else if (refresh & (1u << i)) {
      slots[i] = current;
    } else if (slots[i].frame < 0) {
      fputs("av1_temporal: a valid slot has no retained picture\n", stderr);
      return false;
    }
  }
  printf("%" PRId64 "\t%" PRId64 "\t%" PRIu32 "\t%" PRIu32 "\t%" PRIu32
         "\t%" PRIu32 "\t%" PRIu32 "\t%" PRIu32 "\t%" PRIu32 "\t%" PRId32
         "\t%" PRId32 "\t%" PRId64,
         packet, pts, type, shown, showable, hint, refresh, width, height,
         primary < 8 ? (int32_t)primary : -1, existing, shown ? current.frame : -1);
  for (size_t i = 0; i < 7; i++) {
    printf("%c%" PRId32, i == 0 ? '\t' : ',', refs[i]);
  }
  for (size_t i = 0; i < 7; i++) {
    printf("%c%" PRId64, i == 0 ? '\t' : ',', sources[i]);
  }
  for (size_t i = 0; i < 8; i++) {
    printf("%c%" PRId64, i == 0 ? '\t' : ',', slots[i].frame);
  }
  return putchar('\n') != EOF;
}

static bool trace_packets(wuffs_av1__frame_prefix* reader, packet_input* buffer) {
  binding slots[8];
  for (size_t i = 0; i < 8; i++) {
    slots[i] = (binding){-1, 0};
  }
  int64_t frame = 0;
  int64_t packet_index = 0;
  int64_t pts = 0;
  wuffs_base__slice_u8 packet;
  int got;
  while ((got = read_packet(buffer, &packet, &pts)) == 1) {
    uint64_t offset = 0;
    for (;;) {
      wuffs_base__status status = wuffs_av1__frame_prefix__next_header(reader, packet, offset);
      if (status.repr == wuffs_base__note__end_of_data) {
        break;
      }
      if (!expect_status(status, NULL)) {
        fprintf(stderr, "av1_temporal: packet %" PRId64 ", OBU offset %" PRIu64 "\n",
                packet_index, offset);
        return false;
      }
      const uint64_t next = wuffs_av1__frame_prefix__next_offset(reader);
      if (next <= offset || next > packet.len ||
          !trace_frame(reader, slots, frame, packet_index, pts)) {
        return false;
      }
      offset = next;
      frame++;
    }
    packet_index++;
  }
  return got == 0 && frame > 0;
}

static bool decode_key(wuffs_base__slice_u8 packet, wuffs_base__slice_u8 retained,
                       uint32_t width, uint32_t height, uint32_t shown) {
  wuffs_av1__decoder* decoder = malloc(sizeof *decoder);
  if (!decoder) {
    return false;
  }
  bool ok = expect_status(wuffs_av1__decoder__initialize(decoder, sizeof *decoder, WUFFS_VERSION, 0),
                          NULL) &&
            expect_status(wuffs_av1__decoder__parse(decoder, packet), NULL) &&
            wuffs_av1__decoder__width(decoder) == width &&
            wuffs_av1__decoder__height(decoder) == height &&
            wuffs_av1__decoder__bit_depth(decoder) == 8 &&
            wuffs_av1__decoder__subsampling_x(decoder) == 1 &&
            wuffs_av1__decoder__subsampling_y(decoder) == 1 &&
            wuffs_av1__decoder__monochrome(decoder) == 0 &&
            wuffs_av1__decoder__shown(decoder) == shown &&
            wuffs_av1__decoder__showable(decoder) == 1 - shown;
  if (ok) {
    size_t work_size = wuffs_av1__decoder__yuv420_workbuf_len(decoder);
    uint8_t* work = malloc(work_size);
    ok = work && expect_status(wuffs_av1__decoder__decode_yuv420_with_workbuf(
                                  decoder, retained, wuffs_base__make_slice_u8(work, work_size),
                                  packet),
                              NULL);
    free(work);
  }
  free(decoder);
  return ok;
}

// The fixture only keeps one coded key. Every valid slot refers to this host buffer.
static wuffs_base__status display_key(wuffs_av1__frame_prefix* reader,
                                     wuffs_base__slice_u8 packet, const uint8_t* retained,
                                     wuffs_base__slice_u8 output) {
  if (output.len < FIXTURE_PICTURE_SIZE) {
    return wuffs_base__make_status(wuffs_av1__error__short_av1_output_buffer);
  }
  wuffs_base__status status = wuffs_av1__frame_prefix__next_header(reader, packet, 0);
  if (status.repr) {
    return status;
  }
  if (wuffs_av1__frame_prefix__frame_type(reader) != 4 ||
      wuffs_av1__frame_prefix__resolved_frame_type(reader) != 0 ||
      wuffs_av1__frame_prefix__effective_refresh_flags(reader) != 255 ||
      wuffs_av1__frame_prefix__next_offset(reader) != packet.len) {
    return wuffs_base__make_status(wuffs_av1__error__bad_av1_bitstream);
  }
  memcpy(output.ptr, retained, FIXTURE_PICTURE_SIZE);
  return wuffs_base__make_status(NULL);
}

static bool test_retained_key(wuffs_av1__frame_prefix* reader, packet_input* buffer) {
  int64_t pts = 0;
  wuffs_base__slice_u8 packet;
  uint8_t retained[FIXTURE_PICTURE_SIZE];
  if (read_packet(buffer, &packet, &pts) != 1 ||
      !decode_key(packet, wuffs_base__make_slice_u8(retained, sizeof retained), 16, 16, 0) ||
      !expect_status(wuffs_av1__frame_prefix__next_header(reader, packet, 0), NULL) ||
      wuffs_av1__frame_prefix__frame_type(reader) != 0 ||
      wuffs_av1__frame_prefix__shown(reader) != 0 ||
      wuffs_av1__frame_prefix__showable(reader) != 1 ||
      wuffs_av1__frame_prefix__valid_mask(reader) != 255 ||
      read_packet(buffer, &packet, &pts) != 1 || packet.len != 5 || packet.ptr[4] != 0x88) {
    return false;
  }

  uint8_t output[FIXTURE_PICTURE_SIZE];
  uint8_t marker[sizeof output];
  memset(marker, 0xA5, sizeof marker);
  memcpy(output, marker, sizeof output);
  wuffs_base__slice_u8 full = wuffs_base__make_slice_u8(output, sizeof output);
  wuffs_base__slice_u8 short_buffer = wuffs_base__make_slice_u8(output, sizeof output - 1);
  if (!expect_status(display_key(reader, packet, retained, short_buffer),
                     wuffs_av1__error__short_av1_output_buffer) ||
      memcmp(output, marker, sizeof output)) {
    return false;
  }

  packet.ptr[4] = 0x80;  // Missing the mandatory trailing one bit.
  wuffs_base__status malformed = display_key(reader, packet, retained, full);
  packet.ptr[4] = 0x88;
  if (!expect_status(malformed, wuffs_av1__error__bad_av1_bitstream) ||
      memcmp(output, marker, sizeof output) ||
      !expect_status(display_key(reader, packet, retained, full), NULL) ||
      memcmp(output, retained, sizeof output)) {
    return false;
  }

  uint8_t second[sizeof output];
  memcpy(second, marker, sizeof second);
  wuffs_base__status replay = display_key(
      reader, packet, retained, wuffs_base__make_slice_u8(second, sizeof second));
  if (!wuffs_base__status__is_error(&replay) ||
      memcmp(second, marker, sizeof second)) {
    fputs("av1_temporal: a shown key could be shown again\n", stderr);
    return false;
  }
  return read_packet(buffer, &packet, &pts) == 0 && write_pts(pts) &&
         fwrite(output, 1, sizeof output, stdout) == sizeof output;
}

static bool inter_copy_packet(wuffs_av1__frame_prefix* reader, wuffs_base__slice_u8 packet,
                               wuffs_base__slice_u8 retained, wuffs_base__slice_u8 output,
                               size_t frames, bool first_shown) {
  // Every valid slot so far holds the retained key's pixels and only zero motion.
  uint32_t eligible = wuffs_av1__frame_prefix__valid_mask(reader);
  uint64_t offset = 0;
  for (size_t i = 0; i < frames; i++) {
    if (!expect_status(wuffs_av1__frame_prefix__next_header(reader, packet, offset), NULL) ||
        wuffs_av1__frame_prefix__frame_type(reader) != 1 ||
        wuffs_av1__frame_prefix__shown(reader) != (first_shown || i > 0)) {
      return false;
    }
    wuffs_base__slice_u8 dst = wuffs_base__make_slice_u8(output.ptr + i * retained.len, retained.len);
    memset(dst.ptr, 0xA5, dst.len);
    if (!expect_status(wuffs_av1__frame_prefix__decode_inter_copy(
                          reader, packet, wuffs_base__make_slice_u8(dst.ptr, dst.len - 1),
                          retained, eligible, eligible),
                      wuffs_av1__error__short_av1_output_buffer)) {
      return false;
    }
    for (size_t j = 0; j < dst.len; j++) {
      if (dst.ptr[j] != 0xA5) {
        fputs("av1_temporal: short inter output was modified\n", stderr);
        return false;
      }
    }
    if (!expect_status(wuffs_av1__frame_prefix__decode_inter_copy(
                          reader, packet, dst, retained, eligible, eligible),
                      NULL) ||
        memcmp(dst.ptr, retained.ptr, retained.len)) {
      return false;
    }
    // The checked copy preserved the retained samples and added only zero-motion blocks.
    eligible = wuffs_av1__frame_prefix__valid_mask(reader);
    offset = wuffs_av1__frame_prefix__next_offset(reader);
  }
  return (frames == 1 && !first_shown) || offset == packet.len;
}

static bool test_case22_copy(wuffs_av1__frame_prefix* reader, packet_input* buffer,
                             size_t frames, size_t later_packets) {
  uint8_t* pictures = malloc((frames + 1 + later_packets) * CASE22_PICTURE_SIZE);
  if (!pictures) {
    return false;
  }
  wuffs_base__slice_u8 retained = wuffs_base__make_slice_u8(pictures, CASE22_PICTURE_SIZE);
  wuffs_base__slice_u8 outputs =
      wuffs_base__make_slice_u8(pictures + retained.len, frames * retained.len);
  int64_t first_pts = 0;
  int64_t later_pts[2] = {0, 0};
  int64_t unused_pts = 0;
  wuffs_base__slice_u8 packet;
  bool ok = read_packet(buffer, &packet, &unused_pts) == 1 && decode_key(packet, retained, 1920, 1080, 1) &&
            expect_status(wuffs_av1__frame_prefix__next_header(reader, packet, 0), NULL) &&
            wuffs_av1__frame_prefix__frame_type(reader) == 0 &&
            wuffs_av1__frame_prefix__shown(reader) == 1 &&
            wuffs_av1__frame_prefix__valid_mask(reader) == 255 &&
            read_packet(buffer, &packet, &first_pts) == 1 &&
            inter_copy_packet(reader, packet, retained, outputs, frames, false);
  for (size_t i = 0; ok && i < later_packets; i++) {
    uint8_t* later = outputs.ptr + outputs.len + i * retained.len;
    ok = read_packet(buffer, &packet, &later_pts[i]) == 1 &&
         inter_copy_packet(reader, packet, retained,
                           wuffs_base__make_slice_u8(later, retained.len), 1, true);
  }
  ok = ok && read_packet(buffer, &packet, &unused_pts) == 0 && write_pts(first_pts) &&
       fwrite(outputs.ptr, 1, outputs.len, stdout) == outputs.len;
  for (size_t i = 0; ok && i < later_packets; i++) {
    const uint8_t* later = outputs.ptr + outputs.len + i * retained.len;
    ok = write_pts(later_pts[i]) && fwrite(later, 1, retained.len, stdout) == retained.len;
  }
  free(pictures);
  return ok;
}

#endif  // !WUFFS_AV1_PLAYER

typedef struct {
  uint8_t* data;
  size_t capacity;
} byte_buffer;

typedef struct {
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t bindings;
  // Wire tags 0, 1, 2 represent 4:2:0, 4:2:2, 4:4:4. Monochrome
  // continues to use the established 4:2:0 surface with neutral chroma.
  uint32_t layout;
} sequence_picture;

typedef struct {
  byte_buffer buffer;
#ifdef _WIN64
  size_t reserved;
#endif
  size_t stride;
  size_t lengths[AV1_FRAME_SURFACES];
#ifdef AV1_PIXEL_LOANS
  struct av1_pixel_loans* loans;
  uint8_t physical[SEQUENCE_PICTURES];
#endif
} picture_bank;

typedef struct {
  uint64_t frequency;
  uint64_t started;
  uint64_t elapsed;
  uint64_t coded_pictures;
  uint64_t coded_keys;
} benchmark_timer;

struct av1_tile_pool;
struct av1_frame_sequence;

typedef struct {
  wuffs_av1__frame_prefix* reader;
  benchmark_timer* timing;
  struct av1_tile_pool* tile_pool;
  struct av1_frame_sequence* frames;
  unsigned threads;
  // Zero-initialized clients accept only 8/10-bit 4:2:0.
  bool layout_output;
  bool native_mono;
  uint8_t recovery_slots;  // A skipped pre-seek dependency requires an immediate show of this key.
  // The client starts decoding at a delayed random access point partway
  // through the bitstream (AV1 7.6.3): its first packet counts as the first.
  bool delayed_start;
  byte_buffer sequence;
  byte_buffer key_input;
  byte_buffer work;
  // The coordinator owns one reusable display buffer for grained output.
  // Reference cells always contain the clean reconstructed picture.
  byte_buffer display;
  unsigned displayed_surface;  // 1 + clean surface, or 0 if no reusable display.
  wuffs_av1__grain_synth* synth;
  wuffs_base__slice_u8 visible;
  uint8_t grain[AV1_FRAME_SURFACES][WUFFS_AV1__GRAIN_PARAMS_BYTES];
  picture_bank pixels;
  picture_bank motion;
  size_t sequence_size;
  bool explicit_op;
  int last_layer;
  bool layer_shown;
  sequence_picture pictures[AV1_FRAME_SURFACES];
  int slots[SEQUENCE_SLOTS];
#ifdef WUFFS_AV1_PLAYER
  struct av1_bridge* player;
#ifdef WUFFS_VIEWER_IVF
  byte_buffer annex_packet;
#endif
  const char* error;
  bool scan;
  bool preroll;  // Header belongs to the invisible prefix of an indexed seek.
#endif
} sequence_host;

#ifdef WUFFS_AV1_PLAYER
#define BRIDGE_GRAIN 1
#define BRIDGE_LAYOUT 1
#define BRIDGE_RECOVERY 1
#define BRIDGE_PREROLL 1
// The including adapter supplies both callbacks. A display is borrowed until
// on_display returns. A scan only parses headers and never publishes pixels.
static const char* on_header(sequence_host* host, uint64_t packet, int64_t pts, uint32_t type);
static bool on_display(sequence_host* host, int current, int64_t pts);
// The colour and HDR metadata state of a temporal unit, recorded before its
// first frame OBU so the picture it shows keeps it (vp9/viewer/hdr.md 2.5).
static void on_unit_colour(sequence_host* host, int64_t pts);
#endif

enum {
  OBU_SEQUENCE_HEADER = 1,
  OBU_TEMPORAL_DELIMITER = 2,
  OBU_FRAME_HEADER = 3,
  OBU_TILE_GROUP = 4,
  OBU_METADATA = 5,
  OBU_FRAME = 6,
  OBU_REDUNDANT_FRAME_HEADER = 7,
  OBU_TILE_LIST = 8,
};

#ifndef WUFFS_AV1_PLAYER
static uint64_t timer_frequency(void) {
#ifdef _WIN32
  LARGE_INTEGER frequency;
  return QueryPerformanceFrequency(&frequency) ? (uint64_t)frequency.QuadPart : 0;
#else
  return NANOSECONDS_PER_SECOND;
#endif
}
#endif

static uint64_t timer_ticks(void) {
#ifdef _WIN32
  LARGE_INTEGER now;
  return QueryPerformanceCounter(&now) ? (uint64_t)now.QuadPart : 0;
#else
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
    return 0;
  }
  return ((uint64_t)now.tv_sec * NANOSECONDS_PER_SECOND) + (uint64_t)now.tv_nsec;
#endif
}

static bool resume_benchmark(benchmark_timer* timing) {
  timing->started = timer_ticks();
  return timing->started != 0;
}

static bool pause_benchmark(benchmark_timer* timing) {
  uint64_t now = timer_ticks();
  if (!now || now < timing->started || now - timing->started > UINT64_MAX - timing->elapsed) {
    return false;
  }
  timing->elapsed += now - timing->started;
  return true;
}

static bool reserve_bytes(byte_buffer* buffer, size_t size) {
  if (size <= buffer->capacity) {
    return true;
  }
  uint8_t* data = realloc(buffer->data, size);
  if (!data) {
    return false;
  }
  buffer->data = data;
  buffer->capacity = size;
  return true;
}

#include "av1_tile_workers.h"

// AV1 5.3: the OBU framing (header, extension and leb128 size) is read in
// Wuffs (obu_framer, obu.wuffs). The host hands the picture decoder the
// original key OBUs and reports offsets into the original packet.
static void init_framer(wuffs_av1__obu_framer* framer) {
  // On failure every later call reports "#initialize not called".
  wuffs_base__status status = wuffs_av1__obu_framer__initialize(
      framer, sizeof *framer, WUFFS_VERSION, WUFFS_INITIALIZE__DEFAULT_OPTIONS);
  (void)status;
}

static const char* sequence_obu(wuffs_av1__obu_framer* framer, wuffs_base__slice_u8 packet,
                                size_t start, size_t* end, uint32_t* kind) {
  wuffs_base__status status = wuffs_av1__obu_framer__next(framer, packet, start);
  if (status.repr) {
    return status.repr;
  }
  *end = (size_t)wuffs_av1__obu_framer__end(framer);
  *kind = wuffs_av1__obu_framer__kind(framer);
  return NULL;
}

static void replace_slot(sequence_host* host, uint32_t slot, int picture) {
  int old = host->slots[slot];
  if (old == picture) {
    return;
  }
  if (picture >= 0) {
    host->pictures[picture].bindings++;
  }
  if (old >= 0) {
    host->pictures[old].bindings--;
  }
  host->slots[slot] = picture;
}

static const char* install_sequence(sequence_host* host, wuffs_base__slice_u8 obu) {
  wuffs_base__status status = wuffs_av1__frame_prefix__next_header(host->reader, obu, 0);
  if (status.repr != wuffs_base__note__end_of_data) {
    return status.repr ? status.repr : wuffs_av1__error__bad_av1_bitstream;
  }
  // This OBU is later prepended to each isolated key. Give an implicitly
  // sized final OBU an explicit length before it stops being the last one.
  if (obu.len > SIZE_MAX - 5 || !reserve_bytes(&host->sequence, obu.len + 5)) {
    return "could not allocate sequence header";
  }
  wuffs_av1__obu_framer framer;
  init_framer(&framer);
  host->sequence_size = (size_t)wuffs_av1__obu_framer__write_sized(
      &framer, wuffs_base__make_slice_u8(host->sequence.data, obu.len + 5), obu);
  if (!host->sequence_size) {
    return wuffs_av1__error__bad_av1_bitstream;
  }
  uint32_t valid = wuffs_av1__frame_prefix__valid_mask(host->reader);
  for (uint32_t i = 0; i < SEQUENCE_SLOTS; i++) {
    if ((valid & (1u << i)) == 0) {
      replace_slot(host, i, -1);
    }
  }
  return NULL;
}

static size_t picture_offset(const picture_bank* bank, int index) {
#ifdef AV1_PIXEL_LOANS
  if (bank->loans) index = bank->physical[index];
#endif
  return (size_t)index * bank->stride;
}

static wuffs_base__slice_u8 picture_bytes(const picture_bank* bank, int index) {
  return wuffs_base__make_slice_u8(bank->buffer.data + picture_offset(bank, index),
                                  bank->lengths[index]);
}

#ifdef AV1_PIXEL_LOANS
static void av1_retire_loans(struct av1_pixel_loans* loans);
#endif

static void release_picture_bank(picture_bank* bank) {
#ifdef AV1_PIXEL_LOANS
  if (bank->loans) {
    av1_retire_loans(bank->loans);
    return;
  }
#endif
#ifdef _WIN64
  if (bank->buffer.data) {
    VirtualFree(bank->buffer.data, 0, MEM_RELEASE);
  }
#else
  free(bank->buffer.data);
#endif
}

static bool grow_picture_bank(picture_bank* bank, size_t size, size_t stride, size_t limit) {
#ifdef _WIN64
  if (size <= bank->buffer.capacity) {
    return true;
  }
  if (size <= bank->reserved) {
    if (!VirtualAlloc(bank->buffer.data + bank->buffer.capacity,
                      size - bank->buffer.capacity, MEM_COMMIT, PAGE_READWRITE)) {
      return false;
    }
    bank->buffer.capacity = size;
    return true;
  }
  // Reallocating for each new cell can repeatedly move all prior pictures.
  // Reserve the bounded address range on 64-bit Windows. Only commit the
  // requested prefix, and expose only those bytes to the Wuffs decoder.
  size_t reserve = stride <= SIZE_MAX / limit ? stride * limit : size;
  uint8_t* data = VirtualAlloc(NULL, reserve, MEM_RESERVE, PAGE_READWRITE);
  if (!data && reserve > size) {
    reserve = size;
    data = VirtualAlloc(NULL, reserve, MEM_RESERVE, PAGE_READWRITE);
  }
  if (!data) {
    return false;
  }
  if (!VirtualAlloc(data, size, MEM_COMMIT, PAGE_READWRITE)) {
    VirtualFree(data, 0, MEM_RELEASE);
    return false;
  }
  if (bank->buffer.capacity) {
    memcpy(data, bank->buffer.data, bank->buffer.capacity);
    release_picture_bank(bank);
  }
  bank->buffer = (byte_buffer){data, size};
  bank->reserved = reserve;
  return true;
#else
  (void)stride;
  (void)limit;
  return reserve_bytes(&bank->buffer, size);
#endif
}

static bool reserve_picture(sequence_host* host, picture_bank* bank, int index, size_t size) {
  size_t stride = bank->stride > size ? bank->stride : size;
  size_t cells = (size_t)index + 1;
  size_t limit = host->frames ? AV1_FRAME_SURFACES : SEQUENCE_PICTURES;
  for (size_t i = cells; i < limit; i++) {
    if (host->pictures[i].bindings) {
      cells = i + 1;
    }
  }
  if (stride > SIZE_MAX / cells || !grow_picture_bank(bank, cells * stride, stride, limit)) {
    return false;
  }
  if (stride != bank->stride) {
    for (size_t i = cells; i-- > 0;) {
      if (host->pictures[i].bindings) {
        memmove(bank->buffer.data + i * stride,
                bank->buffer.data + i * bank->stride, bank->lengths[i]);
      }
    }
    bank->stride = stride;
  }
  // Both sequential reconstruction and frame enqueue reserve the clean
  // surface here before assigning new pixels or a new grain snapshot.
  if (bank == &host->pixels && host->displayed_surface == 1u + (unsigned)index) {
    host->displayed_surface = 0;
  }
  bank->lengths[index] = size;
  return true;
}

#ifdef AV1_PIXEL_LOANS
#include "av1_pixel_loans.h"
#endif

static const char* reconstruct_tiles(
    sequence_host* host, uint32_t tiles, wuffs_base__slice_u8 input,
    wuffs_base__slice_u8 dst, wuffs_base__slice_u8 work, wuffs_base__slice_u8 references,
    wuffs_base__slice_u8 reference_motion, wuffs_base__slice_u8 motion) {
  if (!host->tile_pool) {
    host->tile_pool = av1_tile_pool_create();
    if (!host->tile_pool) {
      return "could not initialize tile pool";
    }
  }
  return av1_tile_pool_decode(host->tile_pool, host->threads, tiles, host->reader, input,
                              dst, work, references, reference_motion, motion);
}

static const char* reconstruct_key(sequence_host* host, wuffs_base__slice_u8 packet,
                                   size_t start, size_t end, int current) {
  size_t prefix = host->sequence_size;
  if (!prefix || start >= end || end > packet.len || prefix > SIZE_MAX - (end - start)) {
    return wuffs_av1__error__bad_av1_bitstream;
  }
  // The ordered host joins all workers before this packet is reused.
  // An adjacent, byte-identical sized sequence OBU already gives us the
  // isolated key input. Keep staging for CodecPrivate or intervening OBUs.
  size_t size = prefix + (end - start);
  wuffs_base__slice_u8 input;
  if (start >= prefix && !memcmp(packet.ptr + (start - prefix), host->sequence.data, prefix)) {
    input = wuffs_base__make_slice_u8(packet.ptr + (start - prefix), size);
  } else {
    if (!reserve_bytes(&host->key_input, size)) {
      return "could not allocate key packet";
    }
    memcpy(host->key_input.data, host->sequence.data, prefix);
    memcpy(host->key_input.data + prefix, packet.ptr + start, end - start);
    input = wuffs_base__make_slice_u8(host->key_input.data, size);
  }
  wuffs_av1__frame_prefix* reader = host->reader;
  wuffs_base__status status = wuffs_av1__frame_prefix__prepare_key(reader, input);
  if (status.repr) {
    return status.repr;
  }
  uint32_t tiles = host->threads > 1
                       ? wuffs_av1__frame_prefix__frame_tile_count(reader) : 0;
  size_t work_size = tiles ? wuffs_av1__frame_prefix__key_tile_workbuf_len(reader)
                           : wuffs_av1__frame_prefix__key_cell_workbuf_len(reader);
  // An inter frame can need a per-block filter grid and a projected
  // motion field beyond the compact key layout. Avoid relocating the whole
  // key scratch on that first dependency. Limit spare capacity to 25% and
  // never exceed the original staged key size. Retry at the exact minimum.
  if (work_size > host->work.capacity && work_size >= 1024 * 1024) {
    size_t staged = wuffs_av1__frame_prefix__key_workbuf_len(reader);
    if (staged > work_size) {
      size_t spare = staged - work_size;
      if (spare > work_size / 4) spare = work_size / 4;
      reserve_bytes(&host->work, work_size + spare);
    }
  }
  if (!reserve_bytes(&host->work, work_size)) {
    return "could not allocate key workspace";
  }
  wuffs_base__slice_u8 dst = picture_bytes(&host->pixels, current);
  wuffs_base__slice_u8 work = wuffs_base__make_slice_u8(host->work.data, work_size);
  const char* error;
  if (tiles) {
    wuffs_base__slice_u8 empty = wuffs_base__make_slice_u8(NULL, 0);
    error = reconstruct_tiles(host, tiles, input, dst, work, empty, empty, empty);
  } else {
    error = wuffs_av1__frame_prefix__decode_key_to_cell(reader, input, dst, work).repr;
  }
  if (!error) {
    wuffs_base__slice_u8 motion = picture_bytes(&host->motion, current);
    error = wuffs_av1__frame_prefix__save_key_motion(reader, motion, work).repr;
  }
  return error;
}

static const char* reconstruct_inter(sequence_host* host, wuffs_base__slice_u8 packet,
                                      int current) {
  wuffs_av1__frame_prefix* reader = host->reader;
  uint32_t bound = 0;
  for (uint32_t ref = 0; ref < 7; ref++) {
    uint32_t slot = wuffs_av1__frame_prefix__reference_slot(reader, ref);
    if (slot >= SEQUENCE_SLOTS || host->slots[slot] < 0) {
      return wuffs_av1__error__bad_av1_bitstream;
    }
    if ((bound & (1u << slot)) == 0) {
      int reference = host->slots[slot];
      if (reference == current || !host->pictures[reference].bindings ||
          host->pictures[reference].depth != host->pictures[current].depth ||
          host->pictures[reference].layout != host->pictures[current].layout) {
        return wuffs_av1__error__bad_av1_bitstream;
      }
      wuffs_av1__frame_prefix__bind_inter_reference(
          reader, slot, picture_offset(&host->pixels, reference),
          picture_offset(&host->motion, reference));
      bound |= 1u << slot;
    }
  }
  uint32_t tiles = host->threads > 1
                       ? wuffs_av1__frame_prefix__frame_tile_count(reader) : 0;
  uint64_t work_size = tiles ? wuffs_av1__frame_prefix__inter_tile_workbuf_len(reader)
                             : wuffs_av1__frame_prefix__inter_cell_workbuf_len(reader);
  if (work_size > SIZE_MAX || !reserve_bytes(&host->work, (size_t)work_size)) {
    return "could not allocate inter workspace";
  }
  // As in the frame worker path, each bank has an unbound destination cell
  // disjoint from every reference. Wuffs may write these cells during
  // reconstruction. sequence_frame publishes them only on success.
  wuffs_base__slice_u8 dst = picture_bytes(&host->pixels, current);
  wuffs_base__slice_u8 motion = picture_bytes(&host->motion, current);
  wuffs_base__slice_u8 work = wuffs_base__make_slice_u8(host->work.data, (size_t)work_size);
  wuffs_base__slice_u8 references =
      wuffs_base__make_slice_u8(host->pixels.buffer.data, host->pixels.buffer.capacity);
  wuffs_base__slice_u8 reference_motion =
      wuffs_base__make_slice_u8(host->motion.buffer.data, host->motion.buffer.capacity);
  if (tiles) {
    return reconstruct_tiles(host, tiles, packet, dst, work, references, reference_motion, motion);
  }
  return wuffs_av1__frame_prefix__decode_inter_to_cell(
      reader, packet, dst, work, references, reference_motion, motion).repr;
}

static bool emit_picture(sequence_host* host, int current, uint64_t packet, uint32_t offset,
                         int64_t pts, uint32_t flags) {
#ifdef WUFFS_AV1_PLAYER
  (void)packet;
  (void)offset;
  (void)flags;
  return on_display(host, current, pts);
#else
  const sequence_picture* picture = &host->pictures[current];
  uint8_t header[64];
  wuffs_base__poke_u64le__no_bounds_check(header, packet);
  wuffs_base__poke_u32le__no_bounds_check(header + 8, offset);
  wuffs_base__poke_u64le__no_bounds_check(header + 12, (uint64_t)pts);
  wuffs_base__poke_u32le__no_bounds_check(header + 20, picture->width);
  wuffs_base__poke_u32le__no_bounds_check(header + 24, picture->height);
  // Both record formats have the same first 36 bytes. Extend the depth
  // word only for an explicitly selected layout output mode. An old
  // reader validating 8/10 therefore fails before interpreting these bytes.
  wuffs_base__poke_u32le__no_bounds_check(header + 28, picture->depth | (picture->layout << 8));
  wuffs_base__slice_u8 pixels = host->visible;
  if (picture->layout == 3) {
    // The full reference surface stays available to predictors and grain.
    // Send only the contiguous Y prefix, without a crop or copy.
    uint64_t bytes = (uint64_t)picture->width * picture->height * (picture->depth == 8 ? 1 : 2);
    if (bytes > pixels.len) return false;
    pixels.len = (size_t)bytes;
  }
  wuffs_base__poke_u32le__no_bounds_check(header + 32, (uint32_t)pixels.len);
  if (host->timing) {
    // Benchmark records append service ns, coded pictures, coded keys and
    // display flags to the ordinary 36-byte header. They carry no pixels.
    benchmark_timer* timing = host->timing;
    uint64_t seconds = timing->elapsed / timing->frequency;
    uint64_t fraction = timing->elapsed % timing->frequency;
    uint64_t subsecond_ns = (fraction * NANOSECONDS_PER_SECOND) / timing->frequency;
    if (seconds > (UINT64_MAX - subsecond_ns) / NANOSECONDS_PER_SECOND) {
      return false;
    }
    uint64_t ns = seconds * NANOSECONDS_PER_SECOND + subsecond_ns;
    wuffs_base__poke_u64le__no_bounds_check(header + 36, ns);
    wuffs_base__poke_u64le__no_bounds_check(header + 44, timing->coded_pictures);
    wuffs_base__poke_u64le__no_bounds_check(header + 52, timing->coded_keys);
    wuffs_base__poke_u32le__no_bounds_check(header + 60, flags);
    return fwrite(header, 1, sizeof header, stdout) == sizeof header && fflush(stdout) == 0;
  }
  return fwrite(header, 1, 36, stdout) == 36 &&
         fwrite(pixels.ptr, 1, pixels.len, stdout) == pixels.len && fflush(stdout) == 0;
#endif
}

static const char* present_picture(sequence_host* host, int surface, uint64_t packet,
                                   uint32_t offset, int64_t pts, uint32_t flags) {
  host->visible = picture_bytes(&host->pixels, surface);
  bool apply_grain = host->grain[surface][0] != 0;
#ifdef WUFFS_AV1_PLAYER
  // Preroll needs clean references but never displays these pictures.
  apply_grain = apply_grain && host->player->next >= host->player->first;
#endif
  if (apply_grain) {
    const unsigned tag = 1u + (unsigned)surface;
    if (host->displayed_surface != tag) {
      const sequence_picture* picture = &host->pictures[surface];
      if (!host->synth) {
        host->synth = malloc(sizeof *host->synth);
        if (!host->synth) {
          return "could not allocate grain workspace";
        }
        wuffs_base__status status = wuffs_av1__grain_synth__initialize(
            host->synth, sizeof *host->synth, WUFFS_VERSION, 0);
        if (status.repr) {
          return status.repr;
        }
      }
      host->displayed_surface = 0;
      if (!reserve_bytes(&host->display, host->visible.len)) {
        return "could not allocate display picture";
      }
      wuffs_base__status status = wuffs_av1__grain_synth__render_layout(
          host->synth, wuffs_base__make_slice_u8(host->display.data, host->visible.len),
          host->visible, wuffs_base__make_slice_u8(host->grain[surface], sizeof host->grain[surface]),
          picture->width, picture->height, picture->depth, picture->layout != 2,
          picture->layout == 0 || picture->layout == 3);
      if (status.repr) {
        return status.repr;
      }
      host->displayed_surface = tag;
    }
    host->visible.ptr = host->display.data;
  }
  if (host->timing && !pause_benchmark(host->timing)) {
    return "benchmark timer failed";
  }
  if (!emit_picture(host, surface, packet, offset, pts, flags)) {
    return "could not write decoded picture";
  }
  if (host->timing) {
    host->timing->elapsed = 0;
    host->timing->coded_pictures = 0;
    host->timing->coded_keys = 0;
    if (!resume_benchmark(host->timing)) {
      return "benchmark timer failed";
    }
  }
  return NULL;
}

#include "av1_frame_sequence.h"

static const char* sequence_frame(sequence_host* host, wuffs_base__slice_u8 packet,
                                  uint64_t packet_index, int64_t pts, size_t start,
                                  size_t* end, bool split) {
  wuffs_av1__frame_prefix* reader = host->reader;
  wuffs_base__status status = wuffs_av1__frame_prefix__next_header(reader, packet, start);
  if (status.repr) {
    return status.repr;
  }
  if (wuffs_av1__frame_prefix__next_offset(reader) != *end) {
    return wuffs_av1__error__bad_av1_bitstream;
  }
  uint32_t type = wuffs_av1__frame_prefix__frame_type(reader);
  if (host->recovery_slots) {
    // next_header already checked trailing bits, showability and any display ID.
    uint32_t slot = wuffs_av1__frame_prefix__existing_slot(reader);
    if (type != FRAME_SHOW_EXISTING || slot >= 8 || !(host->recovery_slots & (1u << slot)) ||
        wuffs_av1__frame_prefix__resolved_frame_type(reader) != FRAME_KEY) {
      return wuffs_av1__error__bad_av1_bitstream;
    }
    host->recovery_slots = 0;
  }
  uint32_t width = wuffs_av1__frame_prefix__width(reader);
  uint32_t height = wuffs_av1__frame_prefix__height(reader);
  uint32_t depth = wuffs_av1__frame_prefix__bit_depth(reader);
  if (host->explicit_op) {
    // AV1 Errata 1 Â§7.5. An unlayered TU may have hidden frames
    // after its only display. For a scalable TU each layer must
    // end with its shown frame. show_existing counts as a display.
    bool shown = wuffs_av1__frame_prefix__shown(reader) != 0;
    if (host->layer_shown &&
        (shown || wuffs_av1__frame_prefix__operating_point_idc(
                      reader, wuffs_av1__frame_prefix__operating_point(reader)))) {
      return wuffs_av1__error__bad_av1_bitstream;
    }
    host->layer_shown |= shown;
  }
  uint32_t sx = wuffs_av1__frame_prefix__subsampling_x(reader);
  uint32_t sy = wuffs_av1__frame_prefix__subsampling_y(reader);
  if (sx > 1 || sy > sx) return wuffs_av1__error__unsupported_av1_feature;
  // Tag the surface when enqueued. The reader may already be decoding
  // a different sequence by the time frame workers retire this picture.
  bool mono = host->native_mono && wuffs_av1__frame_prefix__monochrome(reader);
  uint32_t layout = mono ? 3 : 2 - sx - sy;
  if ((layout || depth > 10) && !host->layout_output) {
    return wuffs_av1__error__unsupported_av1_feature;
  }
  uint64_t size = 0;
  uint64_t motion_size = 0;
  if (type != FRAME_SHOW_EXISTING) {
    if (!av1_coded_intra(type) && !av1_coded_inter(type)) {
      return wuffs_av1__error__unsupported_av1_feature;
    }
    if (!width || !height || (depth != 8 && depth != 10 && depth != 12)) {
      return wuffs_av1__error__unsupported_av1_feature;
    }
    uint64_t chroma = (((uint64_t)width + sx) >> sx) * (((uint64_t)height + sy) >> sy);
    size = ((uint64_t)width * height + 2 * chroma) * (depth == 8 ? 1 : 2);
    if (size > UINT32_MAX) {
      return wuffs_av1__error__unsupported_av1_feature;
    }
    if (split) {
      // Separate tile groups belong to this frame through the next frame,
      // sequence or delimiter OBU. Keep metadata and padding in that span.
      wuffs_av1__obu_framer framer;
      init_framer(&framer);
      while (*end < packet.len) {
        size_t next = 0;
        uint32_t kind = 0;
        const char* error = sequence_obu(&framer, packet, *end, &next, &kind);
        if (error) {
          return error;
        }
        if (kind == OBU_SEQUENCE_HEADER || kind == OBU_TEMPORAL_DELIMITER ||
            kind == OBU_FRAME_HEADER || kind == OBU_FRAME) {
          break;
        }
        *end = next;
      }
    }
    motion_size = wuffs_av1__frame_prefix__inter_motionbuf_len(reader);
    if (motion_size == 0 || motion_size > SIZE_MAX) {
      return wuffs_av1__error__unsupported_av1_feature;
    }
  }
#ifdef WUFFS_AV1_PLAYER
  const char* header_error = on_header(host, packet_index, pts, type);
  if (header_error || host->scan) return header_error;
#endif
  if (host->frames) {
    return av1_frame_enqueue(host->frames, packet, packet_index, pts, start, *end,
                             type, width, height, depth, layout, (size_t)size, (size_t)motion_size);
  }
  int current = -1;
  if (type == FRAME_SHOW_EXISTING) {
    uint32_t slot = wuffs_av1__frame_prefix__existing_slot(reader);
    if (slot < SEQUENCE_SLOTS) {
      current = host->slots[slot];
    }
    if (current < 0 || host->pictures[current].width != width ||
        host->pictures[current].height != height || host->pictures[current].depth != depth ||
        host->pictures[current].layout != layout) {
      return wuffs_av1__error__bad_av1_bitstream;
    }
#ifdef WUFFS_AV1_PLAYER
  } else if (host->preroll && type == FRAME_INTER &&
             !wuffs_av1__frame_prefix__effective_refresh_flags(reader)) {
    // AV1 7.20. No slot receives pixels, motion or entropy from this
    // picture. next_header has already committed the header, including
    // invalidations. Keep the common slot checks and retirement below.
#endif
  } else {
    current = 0;
    while (current < SEQUENCE_PICTURES && host->pictures[current].bindings) {
      current++;
    }
    if (current == SEQUENCE_PICTURES ||
#ifdef AV1_PIXEL_LOANS
        !av1_reserve_clean(host, current, (size_t)size, width, height, depth, layout) ||
#else
        !reserve_picture(host, &host->pixels, current, (size_t)size) ||
#endif
        !reserve_picture(host, &host->motion, current, (size_t)motion_size)) {
      return "could not allocate decoded picture";
    }
    host->pictures[current] = (sequence_picture){width, height, depth, 0, layout};
    wuffs_av1__frame_prefix__export_grain(
        reader, wuffs_base__make_slice_u8(host->grain[current], sizeof host->grain[current]));
    const char* error = av1_coded_intra(type)
                            ? reconstruct_key(host, packet, start, *end, current)
                            : reconstruct_inter(host, packet, current);
    if (error) {
      return error;
    }
#if defined(WUFFS_AV1_PLAYER) && defined(MS_TRACE)
    if (host->threads == 1 || !wuffs_av1__frame_prefix__frame_tile_count(reader)) {
      MS_TRACE(AV1_RECONSTRUCT, host->threads, 1, wuffs_av1__frame_prefix__frame_tile_count(reader), 0);
    }
#endif
  }
  uint32_t valid = wuffs_av1__frame_prefix__valid_mask(reader);
  uint32_t refresh = wuffs_av1__frame_prefix__effective_refresh_flags(reader);
  for (uint32_t i = 0; i < SEQUENCE_SLOTS; i++) {
    if (((valid & ~refresh) & (1u << i)) && host->slots[i] < 0) {
      return wuffs_av1__error__bad_av1_bitstream;
    }
  }
  for (uint32_t i = 0; i < SEQUENCE_SLOTS; i++) {
    uint32_t bit = 1u << i;
    if ((valid & bit) == 0) {
      replace_slot(host, i, -1);
    } else if (refresh & bit) {
      replace_slot(host, i, current);
    }
  }
#ifdef WUFFS_AV1_PLAYER
  // Reference pictures above are always reconstructed cleanly. Film
  // grain is applied only for display and cannot affect their consumers.
  if (host->preroll) return NULL;
#endif
  if (host->timing && type != FRAME_SHOW_EXISTING) {
    host->timing->coded_pictures++;
    host->timing->coded_keys += type == FRAME_KEY;
  }
  if (wuffs_av1__frame_prefix__shown(reader)) {
    uint32_t flags = (wuffs_av1__frame_prefix__resolved_frame_type(reader) == FRAME_KEY) |
                     ((type == FRAME_SHOW_EXISTING) ? 2 : 0);
    return present_picture(host, current, packet_index, (uint32_t)start, pts, flags);
  }
  return NULL;
}

// AV1 7.6.3. Starting at a delayed key can leave the shown frame in the
// same temporal unit dependent on an unavailable, pre-seek picture. Only
// that frame may be discarded, never the hidden key or a later display.
// Bound every remaining OBU and require tile data on split coded frames.
static bool delayed_access_tail(wuffs_base__slice_u8 packet, size_t start, size_t pos, bool split) {
  bool tiles = false;
  size_t end = 0;
  uint32_t kind = 0;
  wuffs_av1__obu_framer framer;
  init_framer(&framer);
  // Tile groups must carry the extension of the frame header OBU at start.
  if (sequence_obu(&framer, packet, start, &end, &kind)) {
    return false;
  }
  uint32_t has_extension = wuffs_av1__obu_framer__has_extension(&framer);
  uint32_t extension = wuffs_av1__obu_framer__extension(&framer);
  while (pos < packet.len) {
    if (sequence_obu(&framer, packet, pos, &end, &kind)) {
      return false;
    }
    if (split && kind == OBU_TILE_GROUP) {
      if (wuffs_av1__obu_framer__has_extension(&framer) != has_extension ||
          wuffs_av1__obu_framer__extension(&framer) != extension) {
        return false;
      }
      if (wuffs_av1__obu_framer__payload_start(&framer) >= end) {
        return false;
      }
      tiles = true;
    } else if (kind != 5 && kind != 15) {  // Metadata or padding.
      return false;
    }
    pos = end;
  }
  return !split || tiles;
}

static bool sequence_packet(sequence_host* host, wuffs_base__slice_u8 packet,
                             uint64_t index, int64_t pts, bool configuration) {
  bool require_recovery = host->recovery_slots != 0;
  bool first = !configuration && (index == 0 || host->delayed_start) &&
               !wuffs_av1__frame_prefix__valid_mask(host->reader);
  bool in_band_sequence = false;
  bool delayed_key = false;
  bool drop_frames = false;
#ifdef WUFFS_AV1_PLAYER
  bool unit_colour = false;
#endif
  wuffs_av1__obu_framer framer;
  init_framer(&framer);
  for (size_t start = 0; start < packet.len;) {
    size_t end = 0;
    uint32_t kind = 0;
    const char* error = sequence_obu(&framer, packet, start, &end, &kind);
#if defined(WUFFS_AV1_PLAYER) && defined(WUFFS_VIEWER_IVF)
    if (!error && start && kind == OBU_TEMPORAL_DELIMITER && host->player->location.ivf)
      error = "An IVF record cannot time multiple AV1 temporal units.";
#endif
    bool extended = !error && wuffs_av1__obu_framer__has_extension(&framer);
    uint32_t layer = extended ? wuffs_av1__obu_framer__extension(&framer) : 0;
    if (!error && host->explicit_op) {
      // A packet bounds one temporal unit. Also reset on an in-band delimiter.
      if (!start || kind == OBU_TEMPORAL_DELIMITER) {
        host->last_layer = -1;
        host->layer_shown = false;
      }
      if (!wuffs_av1__frame_prefix__valid_extension(host->reader, kind, extended)) {
        error = wuffs_av1__error__bad_av1_bitstream;
      } else if (extended) {
        int previous = host->last_layer;
        if (previous >= 0 && ((int)(layer & 24) < (previous & 24) ||
            ((int)(layer & 24) == (previous & 24) && (int)layer != previous))) {
          error = wuffs_av1__error__bad_av1_bitstream;
        }
        if (previous != (int)layer) host->layer_shown = false;
        host->last_layer = (int)layer;
      }
    }
    if (!error && drop_frames && (kind == OBU_FRAME_HEADER || kind == OBU_FRAME ||
                                  kind == OBU_TILE_GROUP || kind == OBU_REDUNDANT_FRAME_HEADER)) {
      start = end;
      continue;
    }
    if (!error) {
      if (kind > OBU_TEMPORAL_DELIMITER && extended &&
          !wuffs_av1__frame_prefix__accepts_layer(host->reader, layer)) {
        start = end;
        continue;
      }
      if (kind == OBU_SEQUENCE_HEADER) {
        in_band_sequence = true;
        delayed_key = false;
#ifdef WUFFS_AV1_PLAYER
        host->player->inband = true;
#endif
        error = install_sequence(host, wuffs_base__make_slice_u8(packet.ptr + start, end - start));
        // A nonzero layer ID earlier in this TU requires a scalable sequence.
        if (!error && host->explicit_op && host->last_layer > 0 &&
            !wuffs_av1__frame_prefix__operating_point_idc(
                host->reader, wuffs_av1__frame_prefix__operating_point(host->reader))) {
          error = wuffs_av1__error__bad_av1_bitstream;
        }
        if (!error && host->frames) {
          error = av1_frame_sequence_reconfigure(host->frames,
              (uint8_t)wuffs_av1__frame_prefix__valid_mask(host->reader));
        }
      } else if (!configuration && (kind == OBU_FRAME_HEADER || kind == OBU_FRAME)) {
#ifdef WUFFS_AV1_PLAYER
        if (!unit_colour) on_unit_colour(host, pts);
        unit_colour = true;
#endif
        error = sequence_frame(host, packet, index, pts, start, &end, kind == OBU_FRAME_HEADER);
        if (delayed_key && error == wuffs_av1__error__bad_av1_bitstream) {
          uint32_t mask = wuffs_av1__frame_prefix__delayed_recovery_candidates(host->reader);
          bool split = kind == OBU_FRAME_HEADER &&
                       wuffs_av1__frame_prefix__frame_type(host->reader) != FRAME_SHOW_EXISTING;
          if (mask && delayed_access_tail(packet, start, end, split)) {
            host->recovery_slots = (uint8_t)mask;
            return true;
          }
        }
        delayed_key = first && in_band_sequence && !error &&
                      wuffs_av1__frame_prefix__frame_type(host->reader) == FRAME_KEY &&
                      !wuffs_av1__frame_prefix__shown(host->reader) &&
                      wuffs_av1__frame_prefix__showable(host->reader);
        if (delayed_key && host->delayed_start) {
          // The client starts at this delayed random access point and drops
          // the temporal units before its key frame dependent recovery point
          // (AV1 7.6.3). The later frames of this unit precede that point
          // too: drop them undecoded. The next frame must show this key.
          host->delayed_start = false;
          host->recovery_slots = (uint8_t)wuffs_av1__frame_prefix__refresh_flags(host->reader);
          drop_frames = host->recovery_slots != 0;
        }
        first = false;
      } else if (kind == OBU_METADATA) {
        // HDR metadata for the player (hdr.md section 2.2).
        wuffs_av1__frame_prefix__metadata_obu(host->reader,
            wuffs_base__make_slice_u8(packet.ptr + start, end - start));
      } else if (kind == OBU_TEMPORAL_DELIMITER) {
        delayed_key = false;
        in_band_sequence = false;
      } else if (kind == OBU_FRAME_HEADER || kind == OBU_TILE_GROUP || kind == OBU_FRAME ||
                 kind == OBU_REDUNDANT_FRAME_HEADER || kind == OBU_TILE_LIST) {
        error = wuffs_av1__error__unsupported_av1_feature;
      }
    }
    if (error) {
      if (host->frames && (host->frames->failed || !av1_frame_drain_all(host->frames))) {
        return false;
      }
#ifdef WUFFS_AV1_PLAYER
      host->error = error;
#else
      fprintf(stderr, "av1_temporal: packet %" PRIu64 " pts_ns %" PRId64 " OBU offset %zu: %s\n",
              index, pts, start, error);
#endif
      return false;
    }
    start = end;
  }
  if (require_recovery && host->recovery_slots) {
#ifdef WUFFS_AV1_PLAYER
    host->error = "Missing delayed AV1 key recovery frame.";
#else
    fputs("av1_temporal: missing delayed key recovery frame\n", stderr);
#endif
    return false;
  }
  return true;
}

#ifndef WUFFS_AV1_PLAYER
// Annex B has no container timestamp. Use zero PTS, a temporal-unit index,
// and offsets in the normalized low-overhead packet. The prefix stays in
// the harness only until Wuffs has established the bounded input length.
enum input_framing { PACKET_RECORDS, PACKET_UNITS, ANNEX_STRICT, ANNEX_UNITS };

static bool isolated_units(enum input_framing wire) {
  return wire == PACKET_UNITS || wire == ANNEX_UNITS;
}

static bool stream_annex_b(sequence_host* host, packet_input* buffer, bool units_only) {
  wuffs_av1__annex_b_reader adapter;
  byte_buffer packet = {0};
  const char* error = wuffs_av1__annex_b_reader__initialize(
      &adapter, sizeof adapter, WUFFS_VERSION, 0).repr;
  uint64_t index = 0;
  while (!error) {
    uint8_t prefix[8];
    size_t count = 0;
    do {
      int b = fgetc(stdin);
      if (b == EOF) {
        if (count || !index || ferror(stdin)) {
          error = "truncated Annex B temporal unit prefix";
        }
        goto done;
      }
      prefix[count++] = (uint8_t)b;
    } while (count < sizeof prefix && (prefix[count - 1] & 128));
    error = wuffs_av1__annex_b_reader__begin_temporal_unit(
        &adapter, wuffs_base__make_slice_u8(prefix, count)).repr;
    if (error) break;
    uint64_t length = wuffs_av1__annex_b_reader__temporal_unit_size(&adapter);
    if (length > MAX_PACKET_SIZE) {
      error = "Annex B temporal unit exceeds host packet limit";
      break;
    }
    wuffs_base__slice_u8 raw;
    if (!read_packet_payload(buffer, &raw, (uint32_t)length)) {
      error = "truncated Annex B temporal unit";
      break;
    }
    if (!reserve_bytes(&packet, (size_t)length)) {
      error = "could not allocate Annex B packet";
      break;
    }
    wuffs_base__slice_u8 dst = wuffs_base__make_slice_u8(packet.data, (size_t)length);
    error = units_only ? wuffs_av1__annex_b_reader__unpack_unit(&adapter, raw, dst).repr
                       : wuffs_av1__annex_b_reader__unpack(&adapter, raw, dst).repr;
    if (error) break;
    size_t size = (size_t)wuffs_av1__annex_b_reader__packet_size(&adapter);
    if (!sequence_packet(host, wuffs_base__make_slice_u8(packet.data, size), index, 0, false)) {
      error = "Annex B decode failed";
      break;
    }
    index++;
  }
done:
  if (error) {
    fprintf(stderr, "av1_temporal: temporal unit %" PRIu64 ": %s\n", index, error);
  }
  free(packet.data);
  return error == NULL;
}

static bool stream_sequence(wuffs_av1__frame_prefix* reader, packet_input* buffer,
                            wuffs_base__slice_u8 configuration, bool benchmark, unsigned threads,
                            bool frame_parallel, bool layout_output, enum input_framing wire, bool explicit_op,
                            bool native_mono) {
  bool annex_b = wire == ANNEX_STRICT || wire == ANNEX_UNITS;
  benchmark_timer timing = {0};
  sequence_host host = {
      .reader = reader,
      .timing = benchmark ? &timing : NULL,
      .threads = threads,
      .layout_output = layout_output,
      .native_mono = native_mono,
      .explicit_op = explicit_op && !isolated_units(wire),
  };
  if (frame_parallel) {
    host.frames = av1_frame_sequence_create(&host);
    if (!host.frames) {
      fputs("av1_temporal: could not initialize frame scheduling\n", stderr);
      return false;
    }
  }
  for (uint32_t i = 0; i < SEQUENCE_SLOTS; i++) {
    host.slots[i] = -1;
  }
  bool ok = sequence_packet(&host, configuration, 0, 0, true);
  if (ok && benchmark) {
    timing.frequency = timer_frequency();
    if (!timing.frequency || timing.frequency > UINT64_MAX / NANOSECONDS_PER_SECOND) {
      fputs("av1_temporal: benchmark timer unavailable\n", stderr);
      ok = false;
    } else {
      // Start barrier: the caller can wait for every worker before delivering
      // the first media packet. Configuration and process startup are untimed.
      ok = fwrite("AV1BENCH", 1, 8, stdout) == 8 && fflush(stdout) == 0;
    }
  }
  int got = 0;
  int64_t origin = 0;
  int64_t pts = 0;
  uint32_t size = 0;
  wuffs_base__slice_u8 packet;
  if (ok && annex_b) {
    ok = stream_annex_b(&host, buffer, wire == ANNEX_UNITS);
  }
  for (uint64_t index = 0; ok && !annex_b && (got = read_packet_header(&size, &pts)) == 1; index++) {
    if (index == 0) {
      origin = pts;
    }
    if (pts >= origin && (uint64_t)pts - (uint64_t)origin >= SEQUENCE_LIMIT_NS) {
      break;
    }
    ok = read_packet_payload(buffer, &packet, size);
    if (ok && benchmark && !resume_benchmark(&timing)) {
      fputs("av1_temporal: benchmark timer failed\n", stderr);
      ok = false;
    }
    if (ok) {
      ok = sequence_packet(&host, packet, index, pts, false);
    }
    if (ok && benchmark && !pause_benchmark(&timing)) {
      fputs("av1_temporal: benchmark timer failed\n", stderr);
      ok = false;
    }
  }
  if (ok && host.recovery_slots) {
    fputs("av1_temporal: incomplete delayed key recovery\n", stderr);
    ok = false;
  }
  if (host.frames && !host.frames->failed && host.frames->frontier.front != host.frames->frontier.next) {
    if (benchmark && !resume_benchmark(&timing)) {
      fputs("av1_temporal: benchmark timer failed\n", stderr);
      ok = false;
    } else if (!av1_frame_drain_all(host.frames)) {
      ok = false;
    }
  }
  av1_tile_pool_destroy(host.tile_pool);
  av1_frame_sequence_destroy(host.frames, benchmark && ok && got >= 0);
  free(host.sequence.data);
  free(host.key_input.data);
  free(host.work.data);
  free(host.display.data);
  free(host.synth);
  release_picture_bank(&host.pixels);
  release_picture_bank(&host.motion);
  return ok && got >= 0;
}

static unsigned parse_threads(const char* number) {
  unsigned value = 0;
  for (; *number; number++) {
    if (*number < '0' || *number > '9') {
      return 0;
    }
    value = value * 10 + (unsigned)(*number - '0');
    if (value > AV1_MAX_TILE_THREADS) {
      return 0;
    }
  }
  return value;
}

static bool stream_options(int argc, char** argv, bool* benchmark, unsigned* threads,
                           bool* frame_parallel, bool* layout_output, enum input_framing* wire) {
  if (argc != 2 && argc != 4) {
    return false;
  }
  bool threads_first = argc == 4 &&
                       (!strcmp(argv[1], "--threads") || !strcmp(argv[1], "--frame-threads"));
  size_t mode = threads_first ? 3 : 1;
  if (!strcmp(argv[mode], "--annex-b-units")) {
    *wire = ANNEX_UNITS;
  } else if (!strcmp(argv[mode], "--sequence-units")) {
    *wire = PACKET_UNITS;
  } else if (!strcmp(argv[mode], "--annex-b") || !strcmp(argv[mode], "--annex-b-layout")) {
    *wire = ANNEX_STRICT;
  }
  *benchmark = !strcmp(argv[mode], "--benchmark") || !strcmp(argv[mode], "--benchmark-layout");
  *layout_output = isolated_units(*wire) || !strcmp(argv[mode], "--sequence-layout") ||
                   !strcmp(argv[mode], "--benchmark-layout") || !strcmp(argv[mode], "--annex-b-layout");
  if (!*benchmark && !*layout_output && *wire == PACKET_RECORDS && strcmp(argv[mode], "--sequence")) {
    return false;
  }
  if (argc == 4) {
    size_t option = threads_first ? 1 : 2;
    *frame_parallel = !strcmp(argv[option], "--frame-threads");
    if (!*frame_parallel && strcmp(argv[option], "--threads")) {
      return false;
    }
    *threads = parse_threads(argv[option + 1]);
  }
  return *threads != 0;
}

int main(int argc, char** argv) {
  unsigned op = 32;
  bool native_mono = false;
  while (argc > 1) {
    if (!native_mono && !strcmp(argv[1], "--native-mono")) {
      native_mono = true;
      --argc;
      ++argv;
      continue;
    }
    if (op < 32 || argc < 4 || strcmp(argv[1], "--operating-point")) break;
    const char* number = argv[2];
    if (!*number) return 2;
    op = 0;
    for (; *number; ++number) {
      if (*number < '0' || *number > '9') return 2;
      op = 10 * op + (unsigned)(*number - '0');
      if (op > 31) return 2;
    }
    argc -= 2;
    argv += 2;
  }
  bool benchmark = false;
  enum input_framing wire = PACKET_RECORDS;
  bool frame_parallel = false;
  bool layout_output = false;
  unsigned threads = 1;
  bool sequence = stream_options(argc, argv, &benchmark, &threads, &frame_parallel, &layout_output, &wire);
  bool key_test = argc == 2 && !strcmp(argv[1], "--show-existing");
  bool hidden_only = argc == 3 && !strcmp(argv[2], "--hidden-only");
  bool through_p2 = argc == 3 && !strcmp(argv[2], "--through-p2");
  bool through_p3 = argc == 3 && !strcmp(argv[2], "--through-p3");
  bool case22_test = (argc == 2 || argc == 3) && !strcmp(argv[1], "--case22-copy") &&
                     (argc == 2 || hidden_only || through_p2 || through_p3);
  if ((native_mono && (!sequence || !layout_output || benchmark)) ||
      (op < 32 && !sequence) || (argc != 1 && !sequence && !key_test && !case22_test)) {
    fputs("Usage: av1_temporal [--sequence | --benchmark] [--threads N | --frame-threads N] < records\n"
          "       av1_temporal [--sequence-layout | --benchmark-layout] [--threads N | --frame-threads N] < records\n"
          "Layout depth word: low byte = depth, bits 8..9 = 0 for 420, 1 for 422, 2 for 444.\n"
          "       av1_temporal [--annex-b | --annex-b-layout] [--threads N | --frame-threads N] < raw.annexb\n"
          "       av1_temporal [--show-existing | "
          "--case22-copy [--hidden-only | --through-p2 | --through-p3]] < records\n"
          "       av1_temporal --sequence-units < records (layout output, isolated units)\n"
          "       av1_temporal --annex-b-units < fragments.annexb (layout output, envelope checks only)\n"
          "Prefix a stream mode with --operating-point 0..31 to output every selected spatial layer.\n"
          "Prefix layout or isolated-unit modes with --native-mono\n"
          "       to emit Y alone for monochrome (layout tag 3). The default includes neutral U/V.\n"
          "N is the maximum total decode workers (1 to 64, default 1).\n",
          stderr);
    return 2;
  }
#ifdef _WIN32
  if (_setmode(_fileno(stdin), _O_BINARY) < 0 || _setmode(_fileno(stdout), _O_BINARY) < 0) {
    return 1;
  }
#endif
  packet_input input = {0};
  packet_input* buffer = &input;
  wuffs_av1__frame_prefix* reader = malloc(sizeof *reader);
  wuffs_base__slice_u8 configuration = wuffs_base__make_slice_u8(NULL, 0);
  int64_t pts = 0;
  bool ok = reader &&
            expect_status(wuffs_av1__frame_prefix__initialize(reader, sizeof *reader, WUFFS_VERSION, 0),
                          NULL) &&
            (wire == ANNEX_STRICT || wire == ANNEX_UNITS || read_packet(buffer, &configuration, &pts) == 1);
  if (ok && op < 32) {
    ok = expect_status(isolated_units(wire)
                           ? wuffs_av1__frame_prefix__set_unit_operating_point(reader, op)
                           : wuffs_av1__frame_prefix__set_operating_point(reader, op),
                       NULL);
  }
  if (ok && !sequence) {
    ok = expect_status(wuffs_av1__frame_prefix__next_header(reader, configuration, 0),
                       wuffs_base__note__end_of_data);
  }
  if (ok) {
    if (sequence) {
      ok = stream_sequence(reader, buffer, configuration, benchmark, threads, frame_parallel,
                           layout_output, wire, op < 32, native_mono);
    } else if (case22_test) {
      size_t later_packets = through_p3 ? 2 : (size_t)through_p2;
      ok = test_case22_copy(reader, buffer, hidden_only ? 1 : 2, later_packets);
    } else {
      ok = key_test ? test_retained_key(reader, buffer) : trace_packets(reader, buffer);
    }
  }
  free(reader);
  free(input.bytes);
  if (!ok) {
    fputs("av1_temporal: verification failed\n", stderr);
  }
  return ok && fflush(stdout) == 0 ? 0 : 1;
}
#endif  // !WUFFS_AV1_PLAYER
