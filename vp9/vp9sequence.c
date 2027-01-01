// Native WebM packet-sequence test host. The caller supplies the packets and
// an index of little-endian (i64 timestamp_ns, u32 length) records.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <wchar.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef wchar_t command_char;
#define command_main wmain
#define command_compare wcscmp
#define COMMAND_TEXT(s) L##s
#else
#include <time.h>
#include <unistd.h>
typedef char command_char;
#define command_main main
#define command_compare strcmp
#define COMMAND_TEXT(s) s
#endif

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULE__BASE__CORE
#define WUFFS_CONFIG__MODULE__SHA256
#include "wuffs-vp9first.c"
#include "wuffs-sha256.c"
#ifdef WUFFS_VP9_VIEWER
#include "viewer/vp9play.h"
#include "viewer/video-orient.h"
#include "viewer/picture-costs.h"
#include "viewer/video-file.h"
#include "viewer/hdr-video.h"
// The container's HDR metadata needs hdr-video.c (and the Wuffs hdr
// package). Harnesses that link this unit without it (the audio tests)
// get pictures without HDR metadata: the linker takes this stub only when
// no hdr_container_metadata is linked (MSVC and LLD /alternatename).
void vp9_sequence_no_hdr_metadata(const struct hdr_container* container,
                                  struct vp9_hdr_metadata* out) {
  (void)container;
  memset(out, 0, sizeof *out);
}
#pragma comment(linker, "/alternatename:hdr_container_metadata=vp9_sequence_no_hdr_metadata")
#endif

enum {
  REF_SLOTS = 8,
  PICTURE_BUFFERS = REF_SLOTS + 1,
  MAX_PACKET_SIZE = 16 * 1024 * 1024,
  MAX_CODED_PICTURES = 8,
};

struct buffer {
  uint8_t* data;
  size_t capacity;
};

struct picture {
  struct buffer storage;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t storage_height;
  uint32_t sub_x;
  uint32_t sub_y;
  uint32_t depth;
  size_t length;
#ifdef WUFFS_VP9_VIEWER
  uint32_t render_width;
  uint32_t render_height;
  uint32_t color_space;
  uint32_t color_range;
#endif
};

struct tile_pool;

struct picture_timing {
  uint64_t ticks;
  uint8_t prefix;
};

// Byte 0 of a Profile 0 frame: marker 10, profile 00, show_existing (8),
// frame_type (4: inter), show_frame (2), error_resilient_mode (1). A hidden
// inter frame's next bit is intra_only. Profiles 1 and 2 keep these
// positions. Profile 3 inserts a reserved zero bit after the profile bits.
// Returns the Profile 0 equivalent of byte 0, or 0 for an invalid marker or
// reserved bit. *next receives the equivalent following byte and *existing
// the size of a show-existing frame.
// The bits are read by wuffs_vp9first__frame_header__frame_prefix.
static uint8_t vp9_frame_prefix(const uint8_t* p, size_t n, uint8_t* next, size_t* existing) {
  wuffs_vp9first__frame_header reader;
  uint32_t packed = 0x10000;
  if (!wuffs_vp9first__frame_header__initialize(&reader, sizeof reader, WUFFS_VERSION,
          WUFFS_INITIALIZE__LEAVE_INTERNAL_BUFFERS_UNINITIALIZED).repr) {
    packed = wuffs_vp9first__frame_header__frame_prefix(
        &reader, wuffs_base__make_slice_u8((uint8_t*)p, p ? n : 0));
  }
  *next = (uint8_t)(packed >> 8);
  *existing = (packed >> 16) == 2 ? 2 : 1;
  return (uint8_t)packed;
}

#ifdef WUFFS_VP9_VIEWER
// Bytes of the decoder's padded planar layout for one picture.
static uint64_t picture_surface_bytes(uint32_t width, uint32_t height, uint32_t sub_x,
                                      uint32_t sub_y, uint32_t depth) {
  uint64_t stride = (width + 63) & ~63u, rows = (height + 63) & ~63u;
  uint64_t samples = stride * rows + 2 * (stride >> sub_x) * (rows >> sub_y);
  return depth > 8 ? 2 * samples : samples;
}
#endif

#ifdef WUFFS_VP9_VIEWER
enum {
  INDEX_PTS_LIMIT = 4 * 1024 * 1024,
  INDEX_ANCHOR_BYTES = 32 * 1024 * 1024,
  REVERSE_FRAME_LIMIT = 24,
  REVERSE_BYTES_LIMIT = 96 * 1024 * 1024,
  REVERSE_SPOOL_RECORD_LIMIT = 8192,
  REVERSE_SPOOL_BYTES_LIMIT = 768 * 1024 * 1024,
  REVERSE_CHECKPOINT_INTERVAL = 24,
  REVERSE_CHECKPOINT_COUNT = 12,
  REVERSE_CHECKPOINT_BYTES = 192 * 1024 * 1024,
};

struct vp9_seek_point {
  struct vp9_packet_location location;
  uint64_t packet;
  uint64_t picture;
  uint64_t signature;
  size_t packet_size;
  uint32_t coded_picture;
  uint32_t surface_bytes;
};

struct reverse_checkpoint {
  struct vp9_seek_point point;
  wuffs_vp9first__lossy_decoder decoder;
  struct picture pictures[PICTURE_BUFFERS];
  uint8_t slot[REF_SLOTS];
  uint32_t reference_width;
  uint32_t reference_height;
  size_t work_size;
  size_t size;
  uint8_t payload[];
};

struct reverse_history {
  struct video_file_stamp stamp;
  struct reverse_checkpoint* checkpoints[REVERSE_CHECKPOINT_COUNT];
  // Display ordinals only. These preferences never own another payload.
  uint64_t landing[2];
  uint64_t approach[2];
  unsigned count;
  size_t bytes;
#ifdef _WIN32
  bool preview;
  struct reverse_checkpoint* borrowed;
#endif
};

#ifdef _WIN32
// The display decoder owns its rolling history. A speculative decoder
// can offer immutable packet boundaries without touching that history.
// The exchange belongs to exactly one retained, file-stamped index.
enum { PREVIEW_CHECKPOINTS = 4, PREVIEW_BYTES = 48 * 1024 * 1024 };
struct preview_exchange {
  SRWLOCK lock;
  struct reverse_checkpoint* slots[PREVIEW_CHECKPOINTS];
  uint64_t landing;
  unsigned count;
  size_t bytes;
};
#endif

struct vp9_play_index {
#ifdef _WIN32
  volatile LONG refs;
  struct preview_exchange previews;
#else
  unsigned refs;
#endif
  struct video_file_stamp stamp;
  struct vp9_track_metadata metadata;
  struct vp9_video_timing timing;
  int64_t* pts;
  size_t pts_capacity;
  struct vp9_seek_point* points;
  size_t point_count;
  size_t point_capacity;
  bool nonmonotone;
  bool hidden_start;
};

static uint64_t packet_signature(const uint8_t* input, size_t length) {
  uint64_t hash = UINT64_C(0xcbf29ce484222325);
  for (size_t i = 0; i < length; ++i) {
    hash = (hash ^ input[i]) * UINT64_C(0x100000001b3);
  }
  return hash;
}
#endif

struct sequence {
  wuffs_vp9first__lossy_decoder decoder;
  wuffs_vp9first__superframe packet_index;
  struct buffer packet;
  struct buffer work;
#ifdef WUFFS_VP9_VIEWER
  struct buffer packed;  // Tightly packed planes for the native-layout path.
#endif
  struct picture pictures[PICTURE_BUFFERS];
  uint8_t slot[REF_SLOTS];
  uint32_t reference_width;
  uint32_t reference_height;
#ifdef WUFFS_VP9_VIEWER
  vp9_play_display display;
  vp9_play_continue keep_going;
  void* context;
  const char* detail;
  struct vp9_track_metadata metadata;
  const struct vp9_play_index* index;
  const struct vp9_seek_point* pending_seek;
  struct reverse_history* history;
  uint64_t next_index;
  uint64_t checkpoint_start;
  uint64_t next_checkpoint;
  uint64_t first_index;
  // Added to the shown pictures' numbers (seeks by time).
  uint64_t number_offset;
  uint64_t stop_index;
  uint32_t skip_coded_pictures;
  bool range_complete;
#else
  uint64_t ticks_per_second;
#endif
  struct tile_pool* tile_pool;
  unsigned threads;
  bool benchmark;
};

#ifndef WUFFS_VP9_VIEWER
static uint64_t timer_frequency(void) {
#ifdef _WIN32
  LARGE_INTEGER frequency;
  return QueryPerformanceFrequency(&frequency) ? (uint64_t)frequency.QuadPart : 0;
#else
  return 1000000000;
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
  return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
#endif
}

#ifndef WUFFS_VP9_VIEWER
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
#endif

static bool ensure_capacity(struct buffer* buffer, size_t required) {
  if (required <= buffer->capacity) {
    return true;
  }
  uint8_t* data = realloc(buffer->data, required);
  if (!data) {
    return false;
  }
  buffer->data = data;
  buffer->capacity = required;
  return true;
}

#include "vp9workers.h"

static unsigned choose_unused_picture(const struct sequence* sequence) {
  bool live[PICTURE_BUFFERS] = {false};
  for (unsigned slot = 0; slot < REF_SLOTS; ++slot) {
    if (sequence->slot[slot] < PICTURE_BUFFERS) {
      live[sequence->slot[slot]] = true;
    }
  }
  for (unsigned index = 0; index < PICTURE_BUFFERS; ++index) {
    if (!live[index]) {
      return index;
    }
  }
  return PICTURE_BUFFERS;
}

#ifdef WUFFS_VP9_VIEWER
static uint32_t effective_color_space(uint64_t matrix, uint32_t bitstream_space) {
  switch (matrix) {
    case 1: return 2;  // BT.709.
    case 5: return 1;  // BT.470BG (BT.601 matrix).
    case 6: return 3;  // SMPTE 170M (BT.601 matrix).
    case 7: return 4;  // SMPTE 240M.
    case 9: return 5;  // BT.2020 nonconstant luminance.
    default: return bitstream_space;
  }
}

static uint32_t effective_color_range(uint64_t range, uint32_t bitstream_range) {
  return range == 1 ? 0 : range == 2 ? 1 : bitstream_range;
}

// The H.273 matrix of a VP9 color_space (VP9 7.2: 1 BT.601, 2 BT.709,
// 3 SMPTE 170M, 4 SMPTE 240M, 5 BT.2020, 7 sRGB/GBR), 2 when unknown.
static uint32_t vp9_matrix_code(uint32_t space) {
  static const uint8_t codes[8] = {2, 5, 1, 6, 7, 9, 2, 0};
  return codes[space & 7];
}

// Pictures other than even-sized 8-bit 4:2:0 take the AV1 conversion path, which reads
// tightly packed planes at the native depth (16-bit little-endian above 8
// bits) in 4:2:0, 4:2:2 or 4:4:4. A 4:4:0 picture repeats each chroma row
// as 4:4:4, which is how the 4:2:0 conversion upsamples rows.
static const char* pack_picture(struct sequence* sequence, const struct picture* picture,
                                struct vp9_play_frame* frame) {
  size_t sample = picture->depth > 8 ? 2 : 1;
  uint32_t width = picture->width, height = picture->height;
  uint32_t cw = (width + picture->sub_x) >> picture->sub_x;
  uint32_t ch = (height + picture->sub_y) >> picture->sub_y;
  uint32_t out_ch = picture->sub_x ? ch : height;  // 4:4:0 repeats rows.
  size_t luma = (size_t)width * height * sample;
  size_t chroma = (size_t)cw * out_ch * sample;
  if (!ensure_capacity(&sequence->packed, luma + 2 * chroma)) return "allocating picture failed";
  size_t stride = (size_t)picture->stride * sample;
  size_t chroma_stride = stride >> picture->sub_x;
  const uint8_t* source = picture->storage.data;
  uint8_t* out = sequence->packed.data;
  const int8_t* orient = sequence->metadata.orient;
  frame->layout = picture->sub_x ? (picture->sub_y ? 0 : 1) : 2;
  bool transform = video_needs_orientation(orient, frame->layout);
  if (transform) {
    video_orient_plane(out, source, stride, width, height, (unsigned)sample, orient, false);
  } else {
    for (uint32_t y = 0; y < height; ++y) {
      memcpy(out + y * (size_t)width * sample, source + y * stride, (size_t)width * sample);
    }
  }
  for (unsigned plane = 0; plane < 2; ++plane) {
    const uint8_t* from = source + stride * picture->storage_height +
        plane * chroma_stride * (picture->storage_height >> picture->sub_y);
    uint8_t* to = out + luma + plane * chroma;
    if (transform) {
      video_orient_plane(to, from, chroma_stride, cw, out_ch, (unsigned)sample, orient,
                         !picture->sub_x && picture->sub_y);
      continue;
    }
    for (uint32_t y = 0; y < out_ch; ++y) {
      uint32_t row = picture->sub_x ? y : y >> picture->sub_y;
      memcpy(to + y * (size_t)cw * sample, from + row * chroma_stride, (size_t)cw * sample);
    }
  }
  frame->i420 = out;
  frame->stride = width;
  frame->storage_height = height;
  frame->depth = picture->depth;
  frame->bytes = luma + 2 * chroma;
  if (transform && orient[1]) video_swap_display_axes(frame);
  return NULL;
}
#endif

static const char* display_frame(struct sequence* sequence,
                                 const struct picture* picture,
                                 uint64_t packet_number, uint32_t frame_number,
                                 int64_t timestamp) {
#ifdef WUFFS_VP9_VIEWER
  (void)packet_number;
  (void)frame_number;
  uint64_t index = sequence->next_index++;
  if (sequence->index && (index >= sequence->index->timing.count ||
      timestamp != sequence->index->pts[index])) return "VP9 presentation index disagrees with source";
  if (index < sequence->first_index) return NULL;
  struct vp9_play_frame frame = {
      picture->storage.data, picture->width, picture->height,
      picture->stride, picture->storage_height, picture->render_width,
      picture->render_height,
      effective_color_space(sequence->metadata.color.matrix, picture->color_space),
      effective_color_range(sequence->metadata.color.range, picture->color_range),
      timestamp, index + sequence->number_offset, 0, 0, 0, VP9_PLAY_CODEC_IMPLIED, false, 0, 0, 0, {0}, false, false, 0,
  };
  // Colour (hdr.md section 2): VP9 codes only the matrix and range, so the
  // transfer, primaries and HDR metadata come from the container (WebM
  // Colour, MP4 colr/vpcC and mdcv/clli/SmDm/CoLL).
  const struct vp9_container_color* color = &sequence->metadata.color;
  frame.transfer = hdr_effective_code(HDR_CODE_TRANSFER, 2, color->transfer);
  frame.primaries = hdr_effective_code(HDR_CODE_PRIMARIES, 2, color->primaries);
  frame.matrix = hdr_effective_code(HDR_CODE_MATRIX, vp9_matrix_code(frame.color_space), 0);
  hdr_container_metadata(&sequence->metadata.hdr, &frame.hdr);
  // PQ, HLG and BT.2020 pictures take the exact conversion of the AV1 path;
  // the legacy I420 path is 8-bit SDR only and also requires even
  // dimensions.
  struct vp9_play_frame native = frame;
  native.depth = picture->depth;
  if (picture->depth != 8 || !picture->sub_x || !picture->sub_y || ((picture->width | picture->height) & 1) ||
      hdr_frame_converts(&native)) {
    const char* error = pack_picture(sequence, picture, &frame);
    if (error) return error;
  } else if (video_needs_orientation(sequence->metadata.orient, 0)) {
    const char* error = pack_picture(sequence, picture, &frame);
    if (error) return error;
    // Keep the 8-bit SDR callback and conversion used by the upright track.
    frame.depth = 0;
    frame.bytes = 0;
  }
  if (!sequence->display(sequence->context, &frame)) return "display stopped";
  if (sequence->stop_index && sequence->next_index == sequence->stop_index) {
    sequence->range_complete = true;
    return "presentation range complete";
  }
  return NULL;
#else
  (void)sequence;
  uint32_t width = picture->width;
  uint32_t height = picture->height;
  uint32_t stride = picture->stride;
  uint32_t storage_height = picture->storage_height;
  uint32_t sample = picture->depth > 8 ? 2 : 1;
  if (!width || !height || ((stride | storage_height) & 63) ||
      width > stride || height > storage_height) {
    return "invalid output picture layout";
  }
  wuffs_sha256__hasher hasher;
  wuffs_base__status status = wuffs_sha256__hasher__initialize(
      &hasher, sizeof hasher, WUFFS_VERSION, 0);
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  // Hash the visible samples in FFmpeg's planar layout: yuv420p, yuv444p,
  // yuv420p10le and so on (16-bit little-endian samples above 8 bits).
  uint8_t* pixels = picture->storage.data;
  for (unsigned plane = 0; plane < 3; ++plane) {
    for (uint32_t row = 0; row < height; ++row) {
      wuffs_sha256__hasher__update(
          &hasher, wuffs_base__make_slice_u8(pixels + (size_t)row * stride * sample,
                                             (size_t)width * sample));
    }
    pixels += (size_t)stride * storage_height * sample;
    if (plane == 0) {
      width = (width + picture->sub_x) >> picture->sub_x;
      height = (height + picture->sub_y) >> picture->sub_y;
      stride >>= picture->sub_x;
      storage_height >>= picture->sub_y;
    }
  }
  wuffs_base__bitvec256 hash = wuffs_sha256__hasher__checksum_bitvec256(&hasher);
  if (printf("frame\t%" PRIu64 "\t%" PRIu32 "\t%" PRIi64 "\t%" PRIu32
             "\t%" PRIu32 "\t%016" PRIx64 "%016" PRIx64 "%016" PRIx64
             "%016" PRIx64 "\n",
             packet_number, frame_number, timestamp, picture->width, picture->height,
             hash.elements_u64[3], hash.elements_u64[2],
             hash.elements_u64[1], hash.elements_u64[0]) < 0 ||
      fflush(stdout) != 0) {
    return "writing frame hash failed";
  }
  return NULL;
#endif
}

static struct picture* reference_picture(struct sequence* sequence, uint32_t slot) {
  if (slot >= REF_SLOTS || sequence->slot[slot] >= PICTURE_BUFFERS) {
    return NULL;
  }
  return &sequence->pictures[sequence->slot[slot]];
}

static const char* decode_coded_frame(struct sequence* sequence,
                                      wuffs_base__slice_u8 input,
                                      uint64_t packet_number, uint32_t frame_number,
                                      int64_t timestamp) {
  uint8_t next = 0;
  size_t existing_size = 1;
  uint8_t prefix = vp9_frame_prefix(input.ptr, input.len, &next, &existing_size);
  if (!prefix) {
    return "expected a VP9 frame";
  }
  if (prefix & 8) {
    if (input.len != existing_size) {
      return "invalid show-existing frame size";
    }
    struct picture* picture = reference_picture(sequence, prefix & 7);
    if (!picture) {
      return "show-existing references an empty slot";
    }
    return sequence->benchmark ? NULL
                               : display_frame(sequence, picture, packet_number,
                                               frame_number, timestamp);
  }

  bool inter = (prefix & 4) != 0;
  // A hidden non-key frame's next bit is intra_only. Such a picture uses no
  // references, so it may also start a stream, as in libvpx.
  bool intra_only = inter && !(prefix & 2) && (next & 0x80);
  uint32_t refresh = 0xFF;
  struct picture* references[3] = {NULL};
  wuffs_vp9first__lossy_decoder* decoder = &sequence->decoder;
  wuffs_base__status status;
  if (inter) {
    if (!sequence->reference_width && !intra_only) {
      return "expected a keyframe before inter frames";
    }
    // A frame may take its size from a reference slot, and references of
    // another size are scaled, so the decoder needs every slot's size.
    for (uint32_t slot = 0; slot < REF_SLOTS; ++slot) {
      const struct picture* held = reference_picture(sequence, slot);
      wuffs_vp9first__lossy_decoder__set_slot_size(
          decoder, slot, held ? held->width : 0, held ? held->height : 0);
    }
    status = wuffs_vp9first__lossy_decoder__decode_inter_config(
        decoder, input, sequence->reference_width, sequence->reference_height);
    if (!status.repr && (intra_only != !!wuffs_vp9first__lossy_decoder__intra_only_frame(decoder))) {
      return "inconsistent VP9 intra-only flag";
    }
    if (!status.repr) {
      for (uint32_t i = 0; i < 3 && !intra_only; ++i) {
        references[i] = reference_picture(
            sequence, wuffs_vp9first__lossy_decoder__inter_reference_slot(decoder, i));
        if (!references[i]) {
          return "inter frame references an empty slot";
        }
      }
      refresh = wuffs_vp9first__lossy_decoder__inter_refresh_flags(decoder);
    }
  } else {
    status = wuffs_vp9first__lossy_decoder__decode_config(decoder, input);
  }
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }

  unsigned index = choose_unused_picture(sequence);
  if (index >= PICTURE_BUFFERS) {
    return "no free picture buffer";
  }
  struct picture* target = &sequence->pictures[index];
  target->width = wuffs_vp9first__lossy_decoder__width(decoder);
  target->height = wuffs_vp9first__lossy_decoder__height(decoder);
  target->stride = wuffs_vp9first__lossy_decoder__stride(decoder);
  target->storage_height = wuffs_vp9first__lossy_decoder__storage_height(decoder);
  target->sub_x = wuffs_vp9first__lossy_decoder__subsampling_x(decoder);
  target->sub_y = wuffs_vp9first__lossy_decoder__subsampling_y(decoder);
  target->depth = wuffs_vp9first__lossy_decoder__bit_depth(decoder);
#ifdef WUFFS_VP9_VIEWER
  if (!vp9_play_valid_dimensions(target->width, target->height)) {
    return "VP9 viewer requires dimensions up to 8192 per axis and at most 35,389,440 pixels";
  }
  target->render_width = wuffs_vp9first__lossy_decoder__render_width(decoder);
  target->render_height = wuffs_vp9first__lossy_decoder__render_height(decoder);
  target->color_space = wuffs_vp9first__lossy_decoder__color_space(decoder);
  target->color_range = wuffs_vp9first__lossy_decoder__color_range(decoder);
#endif
  uint64_t length = wuffs_vp9first__lossy_decoder__pixelbuf_len(decoder);
  uint64_t work_length = wuffs_vp9first__lossy_decoder__workbuf_len(decoder);
  if (!length || length > SIZE_MAX || work_length > SIZE_MAX) {
    return "invalid picture or work buffer size";
  }
  target->length = (size_t)length;
  bool recycled = target->storage.capacity >= target->length;
  if (!ensure_capacity(&target->storage, target->length) ||
      !ensure_capacity(&sequence->work, (size_t)work_length)) {
    return "allocating picture or work buffer failed";
  }
  wuffs_base__slice_u8 pixels =
      wuffs_base__make_slice_u8(target->storage.data, target->length);
  wuffs_base__slice_u8 work =
      wuffs_base__make_slice_u8(sequence->work.data, (size_t)work_length);
  wuffs_base__slice_u8 views[3] = {0};
  if (inter && !intra_only) {
    for (unsigned i = 0; i < 3; ++i) {
      const struct picture* reference = references[i];
      // libvpx: "Referenced frame has incompatible color format". The
      // decoder scales a reference of another size from its own layout.
      if (reference->sub_x != target->sub_x || reference->sub_y != target->sub_y ||
          reference->depth != target->depth ||
          reference->length < wuffs_vp9first__lossy_decoder__reference_pixelbuf_len(decoder, i)) {
        return "unsupported reference picture layout";
      }
      views[i] = wuffs_base__make_slice_u8(reference->storage.data, reference->length);
    }
  }
  uint32_t tiles = wuffs_vp9first__lossy_decoder__tile_count(decoder);
  // Only pre-output shown pictures can be discarded. Keep all header,
  // reference, packet and display-ordinal checks, including on a seek
  // that stops partway through a superframe. Hidden pictures, retained
  // slot contents and the first requested ordinal always reconstruct.
  bool preroll = false;
#ifdef WUFFS_VP9_VIEWER
  preroll = (sequence->next_index < sequence->first_index) && !refresh && (prefix & 2) &&
      wuffs_vp9first__lossy_decoder__preroll_eligible(decoder);
#endif
  // Syntax-only preroll validates the destination but never reads,
  // publishes or references its samples. Reuse will clear it as usual.
  if (!preroll && (!recycled || !wuffs_vp9first__lossy_decoder__clear_recycled_padding(decoder, pixels))) {
    memset(pixels.ptr, 0, pixels.len);
  }
  // Tile workers can parse independently. A row worker can only
  // replay reconstruction, precisely the work omitted in preroll.
  // A superblock-row command holds at most one 4:2:0 superblock's
  // coefficients, so other chroma layouts decode tile-parallel only.
  // Row replay also cannot vary the dequantizers by segment, and it parses
  // one coded tile per column, so frames with tile rows decode tile-parallel.
  bool try_rows = !preroll && tiles && (sequence->threads > tiles) && target->sub_x && target->sub_y &&
      !wuffs_vp9first__lossy_decoder__segmentation_enabled(decoder) &&
      !wuffs_vp9first__lossy_decoder__tile_rows_log2(decoder) &&
      (wuffs_vp9first__lossy_decoder__row_frame_sb_rows(decoder) >= 2);
  if ((sequence->threads > 1) && ((tiles > 1) || try_rows)) {
    if (!sequence->tile_pool) {
      sequence->tile_pool = tile_pool_create(sequence->threads - 1);
      if (!sequence->tile_pool) {
        return "allocating tile worker pool failed";
      }
    }
    unsigned active = sequence->threads - 1;
    const char* error = tile_pool_decode(
        sequence->tile_pool, active, decoder, tiles, try_rows, preroll, input, views, pixels, work);
    if (error) {
      return error;
    }
  } else if (preroll) {
    status = wuffs_vp9first__lossy_decoder__decode_preroll_frame(
        decoder, input, views[0], views[1], views[2], pixels, work);
  } else {
    status = wuffs_vp9first__lossy_decoder__decode_prepared_frame(
        decoder, input, views[0], views[1], views[2], pixels, work);
  }
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  for (uint32_t slot = 0; slot < REF_SLOTS; ++slot) {
    if (refresh & (1u << slot)) {
      sequence->slot[slot] = (uint8_t)index;
    }
  }
  sequence->reference_width = target->width;
  sequence->reference_height = target->height;
  if (!sequence->benchmark && (prefix & 2)) {
    return display_frame(sequence, target, packet_number, frame_number, timestamp);
  }
  return NULL;
}

static const char* decode_packet(struct sequence* sequence, uint8_t* input,
                                 size_t length,
                                 uint64_t packet_number, int64_t timestamp,
                                 uint32_t* frame_number, uint32_t* displayed,
                                 struct picture_timing* timings) {
  wuffs_base__status status = wuffs_vp9first__superframe__decode(
      &sequence->packet_index, wuffs_base__make_slice_u8(input, length));
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  uint32_t count = wuffs_vp9first__superframe__frame_count(&sequence->packet_index);
  if (!count || count > MAX_CODED_PICTURES) {
    return "invalid VP9 packet picture count";
  }
  uint32_t first_coded = 0;
#ifdef WUFFS_VP9_VIEWER
  first_coded = sequence->skip_coded_pictures;
  sequence->skip_coded_pictures = 0;
#endif
  if (first_coded >= count) return "VP9 seek picture no longer in packet";
  for (uint32_t i = first_coded; i < count; ++i) {
    *frame_number = i;
    uint64_t start = wuffs_vp9first__superframe__frame_start(&sequence->packet_index, i);
    uint64_t size = wuffs_vp9first__superframe__frame_size(&sequence->packet_index, i);
    if (!size || start > length || size > length - start) {
      return "invalid VP9 frame boundary";
    }
    uint8_t next = 0;
    size_t existing_size = 1;
    uint8_t prefix = vp9_frame_prefix(input + start, (size_t)size, &next, &existing_size);
    uint64_t begin = timings ? timer_ticks() : 0;
#ifdef WUFFS_VP9_VIEWER
    double costs_begin = picture_costs_file ? picture_costs_now() : 0;
#endif
    const char* error = decode_coded_frame(
        sequence, wuffs_base__make_slice_u8(input + start, (size_t)size),
        packet_number, i, timestamp);
    if (error) {
      return error;
    }
#ifdef WUFFS_VP9_VIEWER
    if (picture_costs_file) {
      // Byte 0: marker, profile, show_existing (8), frame_type (4: inter),
      // show_frame (2). A hidden inter frame's next bit is intra_only.
      bool shown = (prefix & 2) != 0;
      char type = (prefix & 8) ? 'S' : !(prefix & 4) ? 'K' :
                  (!shown && (next & 0x80)) ? 'I' : 'P';
      char text[2] = {(char)(shown || type == 'S' ? type : type + 32), 0};
      picture_costs_note('v', text, (size_t)size, picture_costs_now() - costs_begin);
    }
#endif
    if (timings) {
      uint64_t end = timer_ticks();
      if (!begin || end < begin) {
        return "the monotonic timer failed";
      }
      timings[i] = (struct picture_timing){end - begin, prefix};
    }
    if (prefix & 0x0A) {
      ++*displayed;
    }
  }
  return NULL;
}

static const char* initialize_sequence(struct sequence* sequence, unsigned threads) {
  sequence->threads = threads;
  memset(sequence->slot, 255, sizeof sequence->slot);
  wuffs_base__status status = wuffs_vp9first__lossy_decoder__initialize(
      &sequence->decoder, sizeof sequence->decoder, WUFFS_VERSION, 0);
  if (!status.repr) {
    status = wuffs_vp9first__superframe__initialize(
        &sequence->packet_index, sizeof sequence->packet_index, WUFFS_VERSION, 0);
  }
  return status.repr ? wuffs_base__status__message(&status) : NULL;
}

static void release_sequence(struct sequence* sequence) {
  tile_pool_destroy(sequence->tile_pool);
  for (unsigned i = 0; i < PICTURE_BUFFERS; ++i) {
    free(sequence->pictures[i].storage.data);
  }
  free(sequence->work.data);
#ifdef WUFFS_VP9_VIEWER
  free(sequence->packed.data);
#endif
  free(sequence->packet.data);
  free(sequence);
}

#ifdef WUFFS_VP9_VIEWER
// Keep two recent jump destinations when there is room for six or more
// checkpoints. Smaller histories favor the contiguous reverse window.
static void touch_landing(struct reverse_history* history, uint64_t picture) {
  if (history->landing[0] != picture) {
    history->landing[1] = history->landing[0];
    history->approach[1] = history->approach[0];
    history->landing[0] = picture;
  }
  // An exact hit alone cannot serve a backward step after a long jump.
  // Keep the nearest preceding full window when the budget allows it.
  uint64_t prior = 0;
  for (unsigned i = 0; i < history->count; ++i) {
    uint64_t at = history->checkpoints[i]->point.picture;
    if (at > prior && at < picture && picture - at >= REVERSE_CHECKPOINT_INTERVAL &&
        picture - at < 2 * REVERSE_CHECKPOINT_INTERVAL) prior = at;
  }
  history->approach[0] = prior;
}

static struct reverse_checkpoint* remove_oldest_checkpoint(struct reverse_history* history) {
  unsigned pos = 0;
  while (pos + 1 < history->count) {
    uint64_t picture = history->checkpoints[pos]->point.picture;
    if ((history->count < 4 || picture != history->landing[0]) &&
        (history->count < 5 || picture != history->approach[0]) &&
        (history->count < 6 || picture != history->landing[1]) &&
        (history->count < 7 || picture != history->approach[1])) break;
    ++pos;
  }
  struct reverse_checkpoint* oldest = history->checkpoints[pos];
  history->bytes -= oldest->size;
  --history->count;
  memmove(history->checkpoints + pos, history->checkpoints + pos + 1,
          (history->count - pos) * sizeof history->checkpoints[0]);
  return oldest;
}

static void discard_oldest_checkpoint(struct reverse_history* history) {
  free(remove_oldest_checkpoint(history));
}

#ifdef _WIN32
// Ownership passes in one direction. No lock is held when allocating,
// copying or freeing a payload, reading from disk, or calling the decoder.
static void offer_preview(const struct vp9_play_index* index, struct reverse_checkpoint* saved,
                          bool landing) {
  struct preview_exchange* e = (struct preview_exchange*)&index->previews;
  struct reverse_checkpoint* retired[PREVIEW_CHECKPOINTS];
  unsigned n = 0;
  if (TryAcquireSRWLockExclusive(&e->lock)) {
    bool duplicate = false;
    for (unsigned i = 0; i < e->count; ++i) {
      if (e->slots[i]->point.packet == saved->point.packet) duplicate = true;
    }
    if (!duplicate) {
      while (e->count == PREVIEW_CHECKPOINTS || e->bytes > PREVIEW_BYTES - saved->size) {
        // A sweep can keep making progress while a click near the last
        // deep preview can still restart before its destination.
        unsigned pos = !landing && e->count > 1 && e->slots[0]->point.picture == e->landing ? 1 : 0;
        retired[n++] = e->slots[pos];
        e->bytes -= e->slots[pos]->size;
        --e->count;
        memmove(e->slots + pos, e->slots + pos + 1, (e->count - pos) * sizeof e->slots[0]);
      }
      if (landing) e->landing = saved->point.picture;
      e->slots[e->count++] = saved;
      e->bytes += saved->size;
      saved = NULL;
    }
    ReleaseSRWLockExclusive(&e->lock);
  }
  while (n) free(retired[--n]);
  free(saved);
}

static struct reverse_checkpoint* take_preview(const struct vp9_play_index* index,
                                               uint64_t after, uint64_t through) {
  struct preview_exchange* e = (struct preview_exchange*)&index->previews;
  if (after >= through || !TryAcquireSRWLockExclusive(&e->lock)) return NULL;
  unsigned pos = e->count;
  struct reverse_checkpoint* saved = NULL;
  for (unsigned i = 0; i < e->count; ++i) {
    uint64_t at = e->slots[i]->point.picture;
    if (at > after && at <= through) {
      after = at;
      pos = i;
    }
  }
  if (pos < e->count) {
    saved = e->slots[pos];
    e->bytes -= saved->size;
    --e->count;
    memmove(e->slots + pos, e->slots + pos + 1, (e->count - pos) * sizeof e->slots[0]);
  }
  ReleaseSRWLockExclusive(&e->lock);
  return saved;
}
#endif

// A landing between regular saves is optional. Leave room for three
// preceding checkpoints. Use actual payload sizes where available.
static bool landing_fits(const struct reverse_history* history, size_t bytes) {
  if (bytes > REVERSE_CHECKPOINT_BYTES) return false;
  size_t available = REVERSE_CHECKPOINT_BYTES - bytes;
  for (unsigned i = 0; i < 3; ++i) {
    size_t prior = i < history->count ? history->checkpoints[history->count - 1 - i]->size : bytes;
    if (prior > available) return false;
    available -= prior;
  }
  return true;
}

static void remember_checkpoint(struct sequence* sequence, const struct vp9_packet_location* location,
                               uint64_t packet, const uint8_t* input, size_t length) {
  struct reverse_history* history = sequence->history;
  for (unsigned i = 0; i < history->count; ++i) {
    if (history->checkpoints[i]->point.packet == packet) return;
  }

  bool live[PICTURE_BUFFERS] = {false};
  for (unsigned i = 0; i < REF_SLOTS; ++i) {
    if (sequence->slot[i] < PICTURE_BUFFERS) live[sequence->slot[i]] = true;
  }
  size_t work_size = (size_t)wuffs_vp9first__lossy_decoder__workbuf_len(&sequence->decoder);
  if (work_size > sequence->work.capacity || work_size > REVERSE_CHECKPOINT_BYTES) return;
  size_t prefix = (size_t)wuffs_vp9first__lossy_decoder__checkpoint_scratch_prefix(&sequence->decoder);
  if (prefix > work_size) return;
  work_size -= prefix;
  size_t bytes = sizeof(struct reverse_checkpoint) + work_size;
  for (unsigned i = 0; i < PICTURE_BUFFERS; ++i) {
    if (live[i]) bytes += sequence->pictures[i].length;
  }
  if (bytes > REVERSE_CHECKPOINT_BYTES) return;
  bool extra = sequence->next_index == sequence->first_index &&
               (sequence->next_index - sequence->checkpoint_start) % REVERSE_CHECKPOINT_INTERVAL;
#ifdef _WIN32
  if (history->preview && bytes > PREVIEW_BYTES) return;
  if (history->preview) extra = false;
#endif
  if (extra && !landing_fits(history, bytes)) return;
  // Recycle an evicted payload only on an exact size match. The owner
  // has finished restoring it before the first located packet arrives.
  struct reverse_checkpoint* saved = NULL;
  while (history->count == REVERSE_CHECKPOINT_COUNT || history->bytes > REVERSE_CHECKPOINT_BYTES - bytes) {
    struct reverse_checkpoint* retired = remove_oldest_checkpoint(history);
    if (retired->size == bytes) {
      saved = retired;
      break;
    }
    free(retired);
  }
  if (!saved) saved = malloc(bytes);
  if (!saved) return;
  *saved = (struct reverse_checkpoint){0};
  uint64_t surface = picture_surface_bytes(sequence->reference_width, sequence->reference_height,
      wuffs_vp9first__lossy_decoder__subsampling_x(&sequence->decoder),
      wuffs_vp9first__lossy_decoder__subsampling_y(&sequence->decoder),
      wuffs_vp9first__lossy_decoder__bit_depth(&sequence->decoder));
  saved->point = (struct vp9_seek_point){*location, packet, sequence->next_index,
      packet_signature(input, length), length, 0, (uint32_t)surface};
  // Capture between packets, after the tile workers have joined. The Wuffs
  // object is copied whole. Its caller-owned work buffer holds temporal MVs.
  saved->decoder = sequence->decoder;
  memcpy(saved->slot, sequence->slot, sizeof saved->slot);
  saved->reference_width = sequence->reference_width;
  saved->reference_height = sequence->reference_height;
  saved->work_size = work_size;
  saved->size = bytes;
  uint8_t* dest = saved->payload;
  if (work_size) memcpy(dest, sequence->work.data + prefix, work_size);
  dest += work_size;
  for (unsigned i = 0; i < PICTURE_BUFFERS; ++i) {
    if (!live[i]) continue;
    const struct picture* picture = &sequence->pictures[i];
    saved->pictures[i] = *picture;
    saved->pictures[i].storage = (struct buffer){0};
    memcpy(dest, picture->storage.data, picture->length);
    dest += picture->length;
  }
#ifdef _WIN32
  if (history->preview) {
    // Keep an approach checkpoint as well as the most recent arrival
    // when both fit. If a later shallow read replaces one, prefer the
    // earlier restart, which also serves nearby and reverse requests.
    uint64_t remaining = sequence->first_index > saved->point.picture
        ? sequence->first_index - saved->point.picture : 0;
    offer_preview(sequence->index, saved, remaining >= REVERSE_CHECKPOINT_INTERVAL &&
                  remaining <= REVERSE_CHECKPOINT_INTERVAL + REVERSE_CHECKPOINT_INTERVAL / 2);
    return;
  }
#endif
  if (saved->point.picture == sequence->first_index) touch_landing(history, saved->point.picture);
  history->checkpoints[history->count++] = saved;
  history->bytes += bytes;
}

static bool restore_checkpoint(struct sequence* sequence, const struct reverse_checkpoint* saved) {
  size_t prefix = (size_t)wuffs_vp9first__lossy_decoder__checkpoint_scratch_prefix(&saved->decoder);
  if (prefix > REVERSE_CHECKPOINT_BYTES - saved->work_size ||
      !ensure_capacity(&sequence->work, prefix + saved->work_size)) return false;
  const uint8_t* data = saved->payload;
  if (prefix) memset(sequence->work.data, 0, prefix);
  if (saved->work_size) memcpy(sequence->work.data + prefix, data, saved->work_size);
  data += saved->work_size;
  for (unsigned i = 0; i < PICTURE_BUFFERS; ++i) {
    if (!saved->pictures[i].length) continue;
    struct picture* picture = &sequence->pictures[i];
    struct buffer storage = picture->storage;
    if (!ensure_capacity(&storage, saved->pictures[i].length)) return false;
    *picture = saved->pictures[i];
    picture->storage = storage;
    memcpy(storage.data, data, picture->length);
    data += picture->length;
  }
  sequence->decoder = saved->decoder;
  memcpy(sequence->slot, saved->slot, sizeof sequence->slot);
  sequence->reference_width = saved->reference_width;
  sequence->reference_height = saved->reference_height;
  return true;
}

static bool play_packet(void* context, uint8_t* input, size_t length,
                        uint64_t packet_number, int64_t timestamp) {
  struct sequence* sequence = context;
  if (sequence->pending_seek) {
    const struct vp9_seek_point* point = sequence->pending_seek;
    sequence->pending_seek = NULL;
    if (packet_number != point->packet || length != point->packet_size ||
        packet_signature(input, length) != point->signature) {
      sequence->detail = "VP9 seek packet changed since indexing";
      return false;
    }
    sequence->skip_coded_pictures = point->coded_picture;
  }
  uint32_t frame_number = 0;
  uint32_t displayed = 0;
  sequence->detail = decode_packet(sequence, input, length, packet_number,
                                   timestamp, &frame_number, &displayed, NULL);
  if (sequence->detail && !sequence->range_complete && strcmp(sequence->detail, "display stopped")) {
    fprintf(stderr, "packet %" PRIu64 ", coded frame %" PRIu32
                    ", PTS %" PRIi64 " ns: %s\n",
            packet_number, frame_number, timestamp, sequence->detail);
  }
  return !sequence->detail;
}

// Preserve the regular packet boundaries at both ends of a seek. Keep
// the first two intervals for interrupted reads. Skip only alternate
// middle copies, never the last two full intervals before the target.
// An extra landing must not shift the subsequent playback saves.
static uint64_t checkpoint_after(const struct reverse_history* history, uint64_t start,
                                 uint64_t picture, uint64_t target) {
  const uint64_t step = REVERSE_CHECKPOINT_INTERVAL;
  if (picture == target) return picture + step - (picture - start) % step;
  if (picture > target || picture == start) return picture + step;
  uint64_t left = target - picture;
#ifdef _WIN32
  // With two preview slots hand the foreground both the landing and
  // one full interval of reverse runway. Avoid a near-duplicate copy
  // when the current packet already gives a suitable restart.
  if (history->preview && left < 3 * step)
    return left > step + step / 2 ? target - step : target;
#else
  (void)history;
#endif
  if (left < step) return target;
  return picture + ((picture - start >= 2 * step && left >= 4 * step) ? 2 * step : step);
}

static bool play_located_packet(void* context, uint8_t* input, size_t length,
    uint64_t packet, int64_t timestamp, const struct vp9_packet_location* location) {
  struct sequence* sequence = context;
  if (sequence->reference_width && sequence->next_index >= sequence->next_checkpoint && length) {
    // At a normal keyframe the index can already restart without a snapshot.
    if ((input[0] & 0xFE) != 0x82)
      remember_checkpoint(sequence, location, packet, input, length);
    sequence->next_checkpoint = checkpoint_after(sequence->history, sequence->checkpoint_start,
                                                  sequence->next_index, sequence->first_index);
  }
  return play_packet(context, input, length, packet, timestamp);
}

static bool keep_playing(void* context) {
  struct sequence* sequence = context;
  return !sequence->keep_going || sequence->keep_going(sequence->context);
}

static enum vp9_video_result play_stream_with_history(
    FILE* source, unsigned threads, vp9_play_display display,
    vp9_play_continue keep_going, void* context, struct reverse_history* history,
    const char** detail) {
  struct sequence* sequence = calloc(1, sizeof *sequence);
  if (!sequence) {
    *detail = "allocating decoder failed";
    return VP9_VIDEO_ERROR;
  }
  const char* error = initialize_sequence(sequence, threads);
  sequence->display = display;
  sequence->keep_going = keep_going;
  sequence->context = context;
  sequence->history = history;
  sequence->next_checkpoint = REVERSE_CHECKPOINT_INTERVAL;
  enum vp9_video_result result = error ? VP9_VIDEO_ERROR : history
      ? vp9_play_extract_located(source, play_located_packet, keep_playing, sequence, &sequence->metadata)
      : vp9_play_extract_video_metadata(source, play_packet, keep_playing, sequence, &sequence->metadata);
  *detail = error ? error : sequence->detail;
  if (result == VP9_VIDEO_NO_TRACK) {
    *detail = "No VP9 video track found.";
  } else if (result == VP9_VIDEO_ERROR && !*detail) {
    *detail = sequence->metadata.extraction_error ? sequence->metadata.extraction_error
                                                  : "WebM extraction stopped or failed (see console).";
  }
  release_sequence(sequence);
  return result;
}

enum vp9_video_result vp9_play_webm_video(
    FILE* source, unsigned threads, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return play_stream_with_history(source, threads, display, keep_going, context, NULL, detail);
}

bool vp9_play_webm(FILE* source, unsigned threads, vp9_play_display display,
                   vp9_play_continue keep_going, void* context,
                   const char** detail) {
  return vp9_play_webm_video(source, threads, display, keep_going, context,
                             detail) == VP9_VIDEO_COMPLETE;
}

struct count_scan {
  wuffs_vp9first__superframe packet;
  vp9_play_continue keep_going;
  void* context;
  struct vp9_track_metadata metadata;
  struct vp9_play_index* index;
  uint64_t count;
  int64_t first_pts_ns;
  int64_t last_pts_ns;
  uint64_t last_interval_ns;
  const char* error;
};

static void* grow_index(void* old, size_t* capacity, size_t size, size_t limit) {
  if (*capacity == limit) return NULL;
  size_t next = *capacity ? *capacity * 2 : 128;
  if (next > limit) next = limit;
  void* resized = realloc(old, size * next);
  if (resized) *capacity = next;
  return resized;
}

static bool add_timestamp(struct vp9_play_index* index, size_t picture, int64_t timestamp) {
  if (picture == index->pts_capacity) {
    int64_t* grown = grow_index(index->pts, &index->pts_capacity, sizeof *grown, INDEX_PTS_LIMIT);
    if (!grown) return false;
    index->pts = grown;
  }
  if (picture && timestamp < index->pts[picture - 1]) index->nonmonotone = true;
  index->pts[picture] = timestamp;
  return true;
}

static bool add_point(struct vp9_play_index* index, struct vp9_seek_point point) {
  if (index->point_count == index->point_capacity) {
    struct vp9_seek_point* grown = grow_index(index->points, &index->point_capacity,
        sizeof *grown, INDEX_ANCHOR_BYTES / sizeof *grown);
    if (!grown) return false;
    index->points = grown;
  }
  index->points[index->point_count++] = point;
  return true;
}

static bool count_continues(void* context) {
  struct count_scan* scan = context;
  return !scan->keep_going || scan->keep_going(scan->context);
}

static bool count_located_packet(void* context, uint8_t* input, size_t length,
    uint64_t packet_number, int64_t timestamp, const struct vp9_packet_location* location) {
  struct count_scan* scan = context;
  wuffs_base__status status = wuffs_vp9first__superframe__decode(
      &scan->packet, wuffs_base__make_slice_u8(input, length));
  if (status.repr) {
    scan->error = wuffs_base__status__message(&status);
    return false;
  }
  uint32_t count = wuffs_vp9first__superframe__frame_count(&scan->packet);
  uint64_t signature = 0;
  bool signed_packet = false;
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t start = wuffs_vp9first__superframe__frame_start(&scan->packet, i);
    uint64_t size = wuffs_vp9first__superframe__frame_size(&scan->packet, i);
    uint8_t next = 0;
    size_t existing_size = 1;
    uint8_t prefix = !size || start >= length || size > length - start ? 0
        : vp9_frame_prefix(input + start, (size_t)size, &next, &existing_size);
    if (!prefix) {
      scan->error = "Expected a VP9 frame prefix.";
      return false;
    }
    // At the start of an IVF stream a hidden intra-only frame can
    // initialize references for the first visible picture. It is not
    // a general reset: later intra-only frames may retain old slots.
    bool intra_start = !packet_number && !i && location && location->ivf &&
                       (prefix & 0xFE) == 0x84 && (next & 0x80);
    if (scan->index && ((prefix & 0xFE) == 0x82 || intra_start)) {
      wuffs_vp9first__lossy_header header;
      status = wuffs_vp9first__lossy_header__initialize(
          &header, sizeof header, WUFFS_VERSION,
          intra_start ? 0 : WUFFS_INITIALIZE__LEAVE_INTERNAL_BUFFERS_UNINITIALIZED);
      if (!status.repr) {
        wuffs_base__slice_u8 frame = wuffs_base__make_slice_u8(input + start, (size_t)size);
        status = intra_start ? wuffs_vp9first__lossy_header__decode_inter(&header, frame, 0, 0)
                             : wuffs_vp9first__lossy_header__decode(&header, frame);
      }
      if (status.repr) {
        scan->error = wuffs_base__status__message(&status);
        return false;
      }
      if (!signed_packet) {
        signature = packet_signature(input, length);
        signed_packet = true;
      }
      uint32_t width = wuffs_vp9first__lossy_header__width(&header);
      uint32_t height = wuffs_vp9first__lossy_header__height(&header);
      uint64_t surface = picture_surface_bytes(width, height,
          wuffs_vp9first__lossy_header__subsampling_x(&header),
          wuffs_vp9first__lossy_header__subsampling_y(&header),
          wuffs_vp9first__lossy_header__bit_depth(&header));
      struct vp9_seek_point point = {*location, packet_number, scan->count, signature, length, i,
                                     (uint32_t)surface};
      if (!add_point(scan->index, point)) {
        scan->error = "VP9 seek-point index exceeds memory budget or allocation failed.";
        return false;
      }
      if (intra_start) scan->index->hidden_start = true;
    }
    if (prefix & 0x0A) {
      if (scan->count == UINT64_MAX) {
        scan->error = "VP9 presentation count overflow.";
        return false;
      }
      if (scan->index && (((prefix & 8) && size != existing_size) ||
          !add_timestamp(scan->index, (size_t)scan->count, timestamp))) {
        scan->error = (prefix & 8) && size != existing_size ? "Invalid indexed show-existing frame size."
            : "VP9 timestamp index exceeds memory budget or allocation failed.";
        return false;
      }
      if (!scan->count) {
        scan->first_pts_ns = timestamp;
        scan->last_pts_ns = timestamp;
      } else if (timestamp > scan->last_pts_ns) {
        scan->last_interval_ns = (uint64_t)timestamp - (uint64_t)scan->last_pts_ns;
        scan->last_pts_ns = timestamp;
      }
      ++scan->count;
    }
  }
  return true;
}

static bool count_packet(void* context, uint8_t* input, size_t length,
    uint64_t packet_number, int64_t timestamp) {
  return count_located_packet(context, input, length, packet_number, timestamp, NULL);
}

static enum vp9_video_result scan_video(FILE* source, struct vp9_video_timing* timing,
    struct vp9_play_index* index, vp9_play_continue keep_going, void* context, const char** detail) {
  struct count_scan scan = {0};
  scan.keep_going = keep_going;
  scan.context = context;
  scan.index = index;
  wuffs_base__status status = wuffs_vp9first__superframe__initialize(
      &scan.packet, sizeof scan.packet, WUFFS_VERSION, 0);
  if (status.repr) {
    *detail = wuffs_base__status__message(&status);
    return VP9_VIDEO_ERROR;
  }
  enum vp9_video_result result = index
      ? vp9_play_extract_located(source, count_located_packet, count_continues, &scan, &scan.metadata)
      : vp9_play_extract_video_metadata(source, count_packet, count_continues, &scan, &scan.metadata);
  if (result == VP9_VIDEO_COMPLETE && count_continues(&scan)) {
    uint64_t duration = scan.metadata.default_duration_ns;
    if (!duration) duration = scan.last_interval_ns;
    if (!duration || duration > INT64_MAX) duration = UINT64_C(33333333);
    int64_t last = scan.last_pts_ns;
    int64_t end = last > INT64_MAX - (int64_t)duration ? INT64_MAX : last + (int64_t)duration;
    *timing = (struct vp9_video_timing){scan.count, scan.first_pts_ns, scan.count ? end : 0};
    if (index) index->metadata = scan.metadata;
    *detail = NULL;
    return VP9_VIDEO_COMPLETE;
  }
  *detail = scan.error ? scan.error : scan.metadata.extraction_error
      ? scan.metadata.extraction_error : (result == VP9_VIDEO_NO_TRACK
      ? "No VP9 video track found." : "WebM presentation-count scan stopped or failed.");
  return result == VP9_VIDEO_COMPLETE ? VP9_VIDEO_ERROR : result;
}

enum vp9_video_result vp9_play_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return scan_video(source, timing, NULL, keep_going, context, detail);
}

enum vp9_video_result vp9_play_count_video(FILE* source, uint64_t* count,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct vp9_video_timing timing;
  enum vp9_video_result result = vp9_play_scan_video(source, &timing, keep_going, context, detail);
  if (result == VP9_VIDEO_COMPLETE) *count = timing.count;
  return result;
}

void vp9_play_index_retain(struct vp9_play_index* index) {
  if (!index) return;
#ifdef _WIN32
  InterlockedIncrement(&index->refs);
#else
  __atomic_add_fetch(&index->refs, 1, __ATOMIC_RELAXED);
#endif
}

void vp9_play_index_release(struct vp9_play_index* index) {
  if (!index) return;
#ifdef _WIN32
  if (InterlockedDecrement(&index->refs)) return;
  while (index->previews.count) free(index->previews.slots[--index->previews.count]);
#else
  if (__atomic_sub_fetch(&index->refs, 1, __ATOMIC_ACQ_REL)) return;
#endif
  free(index->points);
  free(index->pts);
  free(index);
}

enum vp9_video_result vp9_play_build_index(FILE* source, struct vp9_play_index** out,
    vp9_play_continue keep_going, void* context, const char** detail) {
  *out = NULL;
  struct video_file_stamp stamp;
  if (!file_stamp(source, &stamp)
#ifdef _WIN32
      || _ftelli64(source) != 0
#else
      || ftello(source) != 0
#endif
      ) {
    *detail = "VP9 indexed playback requires a regular file at its beginning.";
    return VP9_VIDEO_ERROR;
  }
  struct vp9_play_index* index = calloc(1, sizeof *index);
  if (!index) {
    *detail = "allocating VP9 presentation index failed";
    return VP9_VIDEO_ERROR;
  }
  index->refs = 1;
#ifdef _WIN32
  InitializeSRWLock(&index->previews.lock);
#endif
  index->stamp = stamp;
  enum vp9_video_result result = scan_video(source, &index->timing, index, keep_going, context, detail);
  if (result == VP9_VIDEO_COMPLETE && (!index->timing.count || !index->point_count ||
      index->points[0].picture || index->points[0].packet || index->points[0].coded_picture)) {
    *detail = "VP9 index cannot start with a supported random-access keyframe.";
    result = VP9_VIDEO_ERROR;
  }
  if (result == VP9_VIDEO_COMPLETE && !same_file(source, &index->stamp)) {
    *detail = "WebM changed while building the VP9 presentation index.";
    result = VP9_VIDEO_ERROR;
  }
  if (result == VP9_VIDEO_COMPLETE) {
    *out = index;
  } else {
    vp9_play_index_release(index);
  }
  return result;
}

bool vp9_play_index_timing(const struct vp9_play_index* index, struct vp9_video_timing* timing) {
  if (!index || !timing) return false;
  *timing = index->timing;
  return true;
}

bool vp9_play_index_frame_interval(const struct vp9_play_index* index,
    uint64_t frame, int64_t* timestamp_ns, int64_t* end_ns) {
  if (!index || frame >= index->timing.count || !timestamp_ns || !end_ns) return false;
  *timestamp_ns = index->pts[frame];
  int64_t end = frame + 1 == index->timing.count ? index->timing.end_pts_ns : index->pts[frame + 1];
  *end_ns = end < *timestamp_ns ? *timestamp_ns : end;
  return true;
}

bool vp9_play_index_frame_at_time(const struct vp9_play_index* index, int64_t timestamp, uint64_t* frame) {
  if (!index || !index->timing.count || !frame) return false;
  uint64_t count = index->timing.count;
  if (index->nonmonotone) {
    uint64_t earliest = 0;
    uint64_t best = 0;
    bool found = false;
    for (uint64_t i = 0; i < count; ++i) {
      int64_t pts = index->pts[i];
      if (pts < index->pts[earliest]) earliest = i;
      if (pts <= timestamp && (!found || pts >= index->pts[best])) {
        best = i;
        found = true;
      }
    }
    *frame = found ? best : earliest;
    return true;
  }
  uint64_t lo = 0;
  uint64_t hi = count;
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    if (index->pts[mid] > timestamp) hi = mid;
    else lo = mid + 1;
  }
  *frame = lo ? lo - 1 : 0;
  return true;
}

bool vp9_play_index_adjacent_keyframe(const struct vp9_play_index* index,
    uint64_t current_frame, bool next, uint64_t* frame) {
  if (!index || current_frame >= index->timing.count || !frame) return false;
  // Skip the hidden origin, if present. The remaining points are shown
  // keyframes ordered by display index, independent of timestamps.
  const uint64_t boundary = current_frame + next;
  size_t first = index->hidden_start ? 1 : 0;
  size_t lo = first, hi = index->point_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (index->points[mid].picture < boundary) lo = mid + 1;
    else hi = mid;
  }
  if (next ? lo == index->point_count : lo == first) return false;
  *frame = index->points[next ? lo : lo - 1].picture;
  return true;
}

static const struct vp9_seek_point* seek_point(const struct vp9_play_index* index, uint64_t frame) {
  size_t lo = 0;
  size_t hi = index->point_count;
  while (hi - lo > 1) {
    size_t mid = lo + (hi - lo) / 2;
    if (index->points[mid].picture <= frame) lo = mid;
    else hi = mid;
  }
  return &index->points[lo];
}

static const char checkpoint_restore_error[] = "allocating VP9 checkpoint storage failed";

static enum vp9_video_result play_indexed_range(FILE* source, unsigned threads,
    struct sequence* sequence, const struct vp9_play_index* index, const struct vp9_seek_point* point,
    const struct reverse_checkpoint* checkpoint, uint64_t first_index, uint64_t stop_index,
    vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  if (!same_file(source, &index->stamp)) {
    *detail = "WebM no longer matches the VP9 presentation index.";
    return VP9_VIDEO_ERROR;
  }
  *detail = initialize_sequence(sequence, threads);
  if (*detail) return VP9_VIDEO_ERROR;
  sequence->reference_width = 0;
  sequence->reference_height = 0;
  sequence->display = display;
  sequence->keep_going = keep_going;
  sequence->context = context;
  sequence->detail = NULL;
  sequence->metadata = index->metadata;
  sequence->index = index;
  sequence->pending_seek = point;
  sequence->next_index = point->picture;
  sequence->checkpoint_start = point->picture;
  sequence->next_checkpoint = point->picture + REVERSE_CHECKPOINT_INTERVAL;
  sequence->first_index = first_index;
  sequence->stop_index = stop_index;
  sequence->skip_coded_pictures = 0;
  sequence->range_complete = false;
  if (checkpoint && !restore_checkpoint(sequence, checkpoint)) {
    *detail = checkpoint_restore_error;
    return VP9_VIDEO_ERROR;
  }
#ifdef _WIN32
  if (sequence->history && sequence->history->borrowed) {
    // play_forward_from copied the seek point. Restore has now copied
    // all decoder state too, so playback can reclaim this checkpoint
    // without waiting for any packet or presentation callback.
    struct reverse_checkpoint* returned = sequence->history->borrowed;
    sequence->history->borrowed = NULL;
    offer_preview(index, returned, false);
  }
#endif
  enum vp9_video_result result = sequence->history
      ? vp9_play_extract_from_located(source, &point->location, point->packet,
          play_located_packet, keep_playing, sequence)
      : vp9_play_extract_from(source, &point->location,
          point->packet, play_packet, keep_playing, sequence);
  if (sequence->range_complete || (!stop_index && result == VP9_VIDEO_COMPLETE &&
      sequence->next_index == index->timing.count)) return VP9_VIDEO_COMPLETE;
  *detail = sequence->detail ? sequence->detail : "VP9 indexed playback ended before its expected range.";
  return VP9_VIDEO_ERROR;
}

static enum vp9_video_result play_forward_from(FILE* source, unsigned threads,
    const struct vp9_play_index* index, const struct vp9_seek_point* point,
    const struct reverse_checkpoint* checkpoint, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, struct reverse_history* history,
    const char** detail) {
  struct sequence* sequence = calloc(1, sizeof *sequence);
  if (!sequence) {
    *detail = "allocating decoder failed";
    return VP9_VIDEO_ERROR;
  }
  sequence->history = history;
  // The rolling history may evict the restored checkpoint during decoding.
  const bool has_checkpoint = checkpoint != NULL;
  const struct vp9_seek_point start = checkpoint ? checkpoint->point : *point;
  enum vp9_video_result result = play_indexed_range(source, threads, sequence, index,
      &start, checkpoint, first_index, 0, display, keep_going, context, detail);
  if (has_checkpoint && *detail == checkpoint_restore_error) {
    result = play_indexed_range(source, threads, sequence, index,
        point, NULL, first_index, 0, display, keep_going, context, detail);
  }
  release_sequence(sequence);
  return result;
}

enum vp9_video_result vp9_play_webm_from(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  if (!index || first_index >= index->timing.count || !display) {
    *detail = "VP9 seek is outside the presentation index.";
    return VP9_VIDEO_ERROR;
  }
  return play_forward_from(source, threads, index, seek_point(index, first_index), NULL, first_index,
      display, keep_going, context, NULL, detail);
}

#ifdef WUFFS_VIEWER_AV1
// ---------------- Seeking by time without an index (Cues)

// A partial index of the pictures from a Cluster (scan->index), as the
// full scan builds it, numbered from that Cluster. It stops at the first
// shown picture after `until`.
struct window_scan {
  struct count_scan scan;
  int64_t until;
  uint64_t track;
  bool stopped;
};

static bool window_packet(void* context, uint8_t* input, size_t length,
    uint64_t packet_number, int64_t timestamp, const struct vp9_packet_location* location) {
  struct window_scan* w = context;
  if (packet_number >= 16384 || w->scan.count >= 16384) return false;
  if (!w->track && location) w->track = location->track;
  if (!count_located_packet(&w->scan, input, length, packet_number, timestamp, location)) return false;
  if (w->scan.count && w->scan.index->pts[w->scan.count - 1] > w->until) {
    w->stopped = true;
    return false;
  }
  return true;
}

static void window_free(struct vp9_play_index* index) {
  free(index->pts);
  free(index->points);
  memset(index, 0, sizeof *index);
}

static bool window(FILE* source, uint64_t cluster, int64_t until, struct vp9_play_index* index,
                   struct window_scan* w, vp9_play_continue keep_going, void* context, size_t* budget,
                   bool cue_only) {
  window_free(index);
  memset(w, 0, sizeof *w);
  w->until = until;
  w->scan.keep_going = keep_going;
  w->scan.context = context;
  w->scan.index = index;
  if (wuffs_vp9first__superframe__initialize(&w->scan.packet, sizeof w->scan.packet,
                                              WUFFS_VERSION, 0).repr ||
      fseek(source, 0, SEEK_SET)) return false;
  enum vp9_video_result result = (cue_only ? viewer_extract_located_in_cluster
                                          : viewer_extract_located_from_cluster)(
      source, false, cluster, window_packet, count_continues, w, &w->scan.metadata, budget);
  index->timing.count = w->scan.count;
  return (result == VP9_VIDEO_COMPLETE || w->stopped) && !w->scan.error && w->scan.count &&
         index->point_count;
}

bool vp9_play_index_restart_offset(const struct vp9_play_index* index, int64_t time_ns,
                                   uint64_t* offset) {
  uint64_t frame;
  if (!vp9_play_index_frame_at_time(index, time_ns, &frame) || !index->point_count) return false;
  *offset = seek_point(index, frame)->location.offset;
  return true;
}

bool vp9_play_seek_probe(FILE* source, uint64_t* track, int64_t* first_pts,
                         vp9_play_continue keep_going, void* context) {
  struct vp9_play_index index = {0};
  struct window_scan w;
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  bool okay = window(source, 0, INT64_MIN, &index, &w, keep_going, context, &budget, false);
  if (okay) {
    *track = w.track;
    *first_pts = index.pts[0];
  }
  window_free(&index);
  return okay && *track;
}

bool vp9_play_validate_cue(FILE* source, uint64_t track, const struct viewer_cue* cue,
                           vp9_play_continue keep_going, void* context) {
  if (!source || !track || !cue || !cue->cluster || cue->time_ns < 0 ||
      (keep_going && !keep_going(context))) return false;
  struct vp9_play_index index = {0};
  struct window_scan w;
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  // Stop at the first displayed packet reaching CueTime. Only a Wuffs
  // key header at that ordinal qualifies, never an older point followed
  // by a show-existing command or a container key flag alone.
  bool okay = window(source, cue->cluster, cue->time_ns - 1, &index, &w,
                     keep_going, context, &budget, true);
  if (okay) {
    uint64_t n = index.timing.count - 1;
    const struct vp9_seek_point* p = &index.points[index.point_count - 1];
    okay = !index.nonmonotone && w.track == track && index.pts[n] == cue->time_ns &&
           p->picture == n && p->location.track == track;
  }
  window_free(&index);
  return okay && (!keep_going || keep_going(context));
}

enum vp9_video_result vp9_play_seek_time(FILE* source, unsigned threads,
    const struct viewer_cue* cues, size_t cue_count, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue keep_going,
    void* context, const char** detail) {
  if (info) *info = (struct viewer_seek_info){0};
  if (!cues || !cue_count || !display) {
    *detail = "Invalid VP9 seek request.";
    return VP9_VIDEO_ERROR;
  }
  size_t lo = 0, hi = cue_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (cues[mid].time_ns <= time_ns) lo = mid + 1;
    else hi = mid;
  }
  // The VP9 index restarts at the latest keyframe point at or before the
  // picture (seek_point). Pictures are shown in decoding order, so a window
  // from a Cluster holds every point between it and the picture: the latest
  // one there is the index's, once one exists at or before the picture.
  struct vp9_play_index index = {0};
  struct window_scan w;
  const struct vp9_seek_point* point = NULL;
  uint64_t target = 0;
  size_t budget = VIEWER_SEEK_PLAN_BYTES;
  for (size_t back = 1; !point && back <= VIEWER_SEEK_WINDOWS; ++back) {
    if (!budget || lo < back || (keep_going && !keep_going(context))) break;
    bool from_start = !cues[lo - back].cluster;
    if (!window(source, from_start ? 0 : cues[lo - back].cluster, time_ns, &index, &w,
                keep_going, context, &budget, false)) {
      if (from_start) break;
      continue;
    }
    for (uint64_t i = 1; i < index.timing.count; ++i) {
      if (index.pts[i] < index.pts[i - 1]) index.nonmonotone = true;
    }
    if (index.nonmonotone) break;  // The index then searches every picture.
    if (!vp9_play_index_frame_at_time(&index, time_ns, &target)) break;
    if (index.pts[target] > time_ns && !from_start) continue;  // Before the window.
    const struct vp9_seek_point* candidate = seek_point(&index, target);
    if (candidate->picture <= target) point = candidate;
    if (from_start) break;
  }
  if (!point) {
    window_free(&index);
    *detail = "Cannot plan a VP9 seek from the Cues.";
    return VP9_VIDEO_ERROR;
  }
  struct vp9_seek_point start = *point;
  window_free(&index);
  if (info) *info = (struct viewer_seek_info){.restart_offset = start.location.offset, .proven = true};
  struct sequence* sequence = calloc(1, sizeof *sequence);
  if (!sequence) {
    *detail = "allocating decoder failed";
    return VP9_VIDEO_ERROR;
  }
  *detail = initialize_sequence(sequence, threads);
  if (*detail) {
    release_sequence(sequence);
    return VP9_VIDEO_ERROR;
  }
  sequence->display = display;
  sequence->keep_going = keep_going;
  sequence->context = context;
  sequence->metadata = w.scan.metadata;
  sequence->pending_seek = &start;
  sequence->next_index = start.picture;
  sequence->first_index = target;
  sequence->number_offset = number_base - target;
  enum vp9_video_result result = vp9_play_extract_from(source, &start.location, start.packet,
      play_packet, keep_playing, sequence);
  *detail = sequence->detail ? sequence->detail : "VP9 playback from the Cues failed.";
  release_sequence(sequence);
  return result;
}
#endif

struct reverse_picture {
  struct vp9_play_frame frame;
  uint8_t* pixels;
  size_t length;
};

struct spool_picture {
  struct vp9_play_frame frame;
  size_t offset;
  size_t length;
};

struct reverse_spool {
  FILE* file;
  struct spool_picture* pictures;
  struct buffer read;
  size_t capacity;
  size_t count;
  size_t bytes;
  bool unavailable;
  bool failed;
};

struct reverse_batch {
  struct reverse_picture pictures[REVERSE_FRAME_LIMIT];
  unsigned count;
  size_t bytes;
  vp9_play_continue keep_going;
  void* context;
  const char* error;
  struct reverse_spool spool;
  bool use_spool;
  bool cancelled;
};

static FILE* open_reverse_spool(void) {
#ifdef _WIN32
  // CREATE_NEW protects existing files. The OS removes this file when the
  // stream closes, including on process termination.
  static volatile LONG sequence;
  wchar_t name[MAX_PATH];
  DWORD length = GetTempPathW(MAX_PATH, name);
  if (!length || length >= MAX_PATH - 48) return NULL;
  if (swprintf(name + length, MAX_PATH - length, L"wuffs-vp9-%08lx-%08lx-%08lx.tmp",
      (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId(),
      (unsigned long)InterlockedIncrement(&sequence)) <= 0) return NULL;
  HANDLE file = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW,
      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_RANDOM_ACCESS, NULL);
  if (file == INVALID_HANDLE_VALUE) return NULL;
  int descriptor = _open_osfhandle((intptr_t)file, _O_BINARY | _O_RDWR);
  if (descriptor < 0) {
    CloseHandle(file);
    return NULL;
  }
  FILE* stream = _fdopen(descriptor, "w+b");
  if (!stream) _close(descriptor);
  return stream;
#else
  return tmpfile();
#endif
}

static void disable_reverse_spool(struct reverse_spool* spool) {
  if (spool->file) fclose(spool->file);
  spool->file = NULL;
  spool->unavailable = true;
}

static bool start_reverse_spool(struct reverse_spool* spool, size_t count) {
  if (spool->unavailable) return false;
  if (count > spool->capacity) {
    struct spool_picture* pictures = realloc(spool->pictures, count * sizeof *pictures);
    if (!pictures) {
      disable_reverse_spool(spool);
      return false;
    }
    spool->pictures = pictures;
    spool->capacity = count;
  }
  if (!spool->file) spool->file = open_reverse_spool();
  if (!spool->file || fseek(spool->file, 0, SEEK_SET)) {
    disable_reverse_spool(spool);
    return false;
  }
  spool->count = 0;
  spool->bytes = 0;
  spool->failed = false;
  return true;
}

static bool write_spool_picture(struct reverse_spool* spool, const struct vp9_play_frame* frame,
                                size_t length) {
  if (spool->count == spool->capacity || length > REVERSE_SPOOL_BYTES_LIMIT - spool->bytes ||
      fwrite(frame->i420, 1, length, spool->file) != length) {
    spool->failed = true;
    return false;
  }
  struct spool_picture* picture = &spool->pictures[spool->count++];
  *picture = (struct spool_picture){*frame, spool->bytes, length};
  picture->frame.i420 = NULL;
  spool->bytes += length;
  return true;
}

static bool read_spool_picture(struct reverse_spool* spool, struct spool_picture* picture) {
  if (!ensure_capacity(&spool->read, picture->length) ||
      fseek(spool->file, (long)picture->offset, SEEK_SET) ||
      fread(spool->read.data, 1, picture->length, spool->file) != picture->length) return false;
  picture->frame.i420 = spool->read.data;
  return true;
}

static void pop_reverse_picture(struct reverse_batch* batch) {
  struct reverse_picture* picture = &batch->pictures[--batch->count];
  batch->bytes -= picture->length;
  free(picture->pixels);
}

static bool capture_reverse_picture(void* context, const struct vp9_play_frame* frame) {
  struct reverse_batch* batch = context;
  // 8-bit 4:2:0 pictures borrow the decoder's padded, contiguous I420.
  // Other formats arrive tightly packed with their size in bytes.
  uint64_t luma = (uint64_t)frame->stride * frame->storage_height;
  uint64_t bytes = frame->depth ? (uint64_t)frame->bytes : luma + luma / 2;
  if (luma > REVERSE_BYTES_LIMIT || bytes > REVERSE_BYTES_LIMIT) {
    batch->error = "VP9 reverse picture exceeds the batch memory limit.";
    return false;
  }
  size_t length = (size_t)bytes;
  if (batch->use_spool) return write_spool_picture(&batch->spool, frame, length);
  while (batch->count == REVERSE_FRAME_LIMIT || batch->bytes > REVERSE_BYTES_LIMIT - length) {
    struct reverse_picture* oldest = &batch->pictures[0];
    batch->bytes -= oldest->length;
    free(oldest->pixels);
    --batch->count;
    memmove(batch->pictures, batch->pictures + 1, batch->count * sizeof batch->pictures[0]);
  }
  uint8_t* pixels = malloc(length);
  if (!pixels) {
    batch->error = "allocating VP9 reverse picture failed";
    return false;
  }
  memcpy(pixels, frame->i420, length);
  struct reverse_picture* picture = &batch->pictures[batch->count++];
  *picture = (struct reverse_picture){*frame, pixels, length};
  picture->frame.i420 = pixels;
  batch->bytes += length;
  return true;
}

static bool reverse_continues(void* context) {
  struct reverse_batch* batch = context;
  batch->cancelled = batch->keep_going && !batch->keep_going(batch->context);
  return !batch->cancelled;
}

struct reverse_prepare {
  FILE* source;
  struct sequence* sequence;
  const struct vp9_play_index* index;
  const struct reverse_history* history;
  unsigned threads;
  struct reverse_batch* batch;
  uint64_t end;
  enum vp9_video_result result;
  const char* detail;
#ifdef _WIN32
  bool initial;
  volatile LONG cancelled;
#endif
};

static size_t reverse_count(const struct reverse_batch* batch) {
  return batch->use_spool ? batch->spool.count : batch->count;
}

static void discard_reverse_batch(struct reverse_batch* batch) {
  while (batch->count) pop_reverse_picture(batch);
  batch->spool.count = 0;
}

static void release_reverse_batch(struct reverse_batch* batch) {
  discard_reverse_batch(batch);
  if (batch->spool.file) fclose(batch->spool.file);
  free(batch->spool.pictures);
  free(batch->spool.read.data);
}

static uint64_t reverse_memory_frames(const struct vp9_seek_point* point) {
  uint64_t by_memory = point->surface_bytes ? REVERSE_BYTES_LIMIT / point->surface_bytes : 0;
  return by_memory && by_memory < REVERSE_FRAME_LIMIT ? by_memory : REVERSE_FRAME_LIMIT;
}

static uint64_t configure_reverse_batch(struct reverse_batch* batch,
    const struct vp9_seek_point* point, uint64_t end) {
  uint64_t gop_frames = end - point->picture;
  uint64_t memory_frames = reverse_memory_frames(point);
  uint64_t spool_frames = 0;
  if (point->surface_bytes) {
    spool_frames = REVERSE_SPOOL_BYTES_LIMIT / point->surface_bytes;
    if (spool_frames > REVERSE_SPOOL_RECORD_LIMIT) spool_frames = REVERSE_SPOOL_RECORD_LIMIT;
    if (spool_frames > gop_frames) spool_frames = gop_frames;
  }
  batch->use_spool = gop_frames > memory_frames && spool_frames > memory_frames &&
      start_reverse_spool(&batch->spool, (size_t)spool_frames);
  // Keep each window within a GOP to avoid restarting from an earlier key.
  uint64_t window = batch->use_spool ? spool_frames : memory_frames;
  return gop_frames > window ? end - window : point->picture;
}

struct vp9_reverse_cache {
  struct reverse_batch batch;
  struct vp9_play_index* index;
  uint64_t target;
  struct reverse_history history;
};

void vp9_reverse_cache_clear(struct vp9_reverse_cache** cache) {
  if (!cache || !*cache) return;
  struct vp9_reverse_cache* old = *cache;
  *cache = NULL;
  release_reverse_batch(&old->batch);
  vp9_play_index_release(old->index);
  while (old->history.count) discard_oldest_checkpoint(&old->history);
  free(old);
}

static struct reverse_history* prepare_history(FILE* source, struct vp9_reverse_cache** cache) {
  if (!cache) return NULL;
  if (*cache && !same_file(source, &(*cache)->history.stamp)) vp9_reverse_cache_clear(cache);
  if (!*cache) {
    struct video_file_stamp stamp;
    if (!file_stamp(source, &stamp) || !(*cache = calloc(1, sizeof **cache))) return NULL;
    (*cache)->history.stamp = stamp;
  }
  return &(*cache)->history;
}

static const struct reverse_checkpoint* latest_checkpoint(const struct reverse_history* history,
    const struct vp9_seek_point* key, uint64_t latest) {
  if (!history) return NULL;
  const struct reverse_checkpoint* best = NULL;
  for (unsigned i = 0; i < history->count; ++i) {
    const struct reverse_checkpoint* candidate = history->checkpoints[i];
    if (candidate->point.picture > key->picture && candidate->point.picture <= latest &&
        (!best || candidate->point.picture > best->point.picture)) best = candidate;
  }
  return best;
}

static const struct reverse_checkpoint* forward_checkpoint(FILE* source,
    const struct vp9_play_index* index, struct reverse_history* history,
    const struct vp9_seek_point* key, uint64_t through) {
  const struct reverse_checkpoint* best = latest_checkpoint(history, key, through);
#ifdef _WIN32
  if (!history || !index->stamp.file || through <= key->picture || !same_file(source, &index->stamp))
    return best;
  struct reverse_checkpoint* preview = take_preview(index,
      best ? best->point.picture : key->picture, through);
  if (preview) {
    // Move the payload into the ordinary byte budget. A repeat seek can
    // reuse it, and an uninterrupted decode does not pin an extra snapshot.
    while (history->count == REVERSE_CHECKPOINT_COUNT ||
           history->bytes > REVERSE_CHECKPOINT_BYTES - preview->size)
      discard_oldest_checkpoint(history);
    history->checkpoints[history->count++] = preview;
    history->bytes += preview->size;
    best = preview;
  }
#else
  (void)source;
  (void)index;
#endif
  if (best && through == best->point.picture)
    touch_landing(history, best->point.picture);
  return best;
}

enum vp9_video_result vp9_play_webm_remember(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, struct vp9_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  struct reverse_history* history = prepare_history(source, cache);
  // An indexed request must check the file stamp and restore the
  // bookmarked packet even when the requested picture happens to be zero.
  if (!first_index && !index)
    return play_stream_with_history(source, threads, display, keep_going, context, history, detail);
  if (!index || first_index >= index->timing.count || !display) {
    *detail = "VP9 forward seek is outside the presentation index.";
    return VP9_VIDEO_ERROR;
  }
  const struct vp9_seek_point* key = seek_point(index, first_index);
  const struct reverse_checkpoint* best = forward_checkpoint(source, index, history, key, first_index);
  return play_forward_from(source, threads, index, key, best,
      first_index, display, keep_going, context, history, detail);
}

#ifdef _WIN32
enum vp9_video_result vp9_play_webm_preview(FILE* source, unsigned threads, const struct vp9_play_index* index,
    uint64_t first_index, vp9_play_display display, vp9_play_continue keep_going,
    void* context, const char** detail) {
  if (!index || !index->stamp.file || first_index >= index->timing.count || !display)
    return vp9_play_webm_from(source, threads, index, first_index, display, keep_going, context, detail);
  const struct vp9_seek_point* key = seek_point(index, first_index);
  struct reverse_history delivery = {.preview = true};
  if (first_index > key->picture && same_file(source, &index->stamp))
    delivery.borrowed = take_preview(index, key->picture, first_index);
  enum vp9_video_result result = play_forward_from(source, threads, index, key, delivery.borrowed,
      first_index, display, keep_going, context, &delivery, detail);
  if (delivery.borrowed) offer_preview(index, delivery.borrowed, false);
  return result;
}
#endif

struct reverse_seek_capture {
  struct vp9_reverse_cache* cache;
  vp9_play_display display;
  vp9_play_continue keep_going;
  void* context;
  bool failed;
  bool ready;
};

static bool seek_reverse_continues(void* context) {
  struct reverse_seek_capture* capture = context;
  return !capture->keep_going || capture->keep_going(capture->context);
}

static bool capture_reverse_seek(void* context, const struct vp9_play_frame* frame) {
  struct reverse_seek_capture* capture = context;
  struct vp9_reverse_cache* cache = capture->cache;
  if (!capture->failed && frame->index <= cache->target) {
    capture->failed = !capture_reverse_picture(&cache->batch, frame);
    if (!capture->failed && frame->index == cache->target)
      capture->ready = !cache->batch.use_spool || !fflush(cache->batch.spool.file);
  }
  return frame->index < cache->target || capture->display(capture->context, frame);
}

enum vp9_video_result vp9_play_webm_seek_for_reverse(FILE* source, unsigned threads,
    struct vp9_play_index* index, uint64_t first_index, struct vp9_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  vp9_reverse_cache_clear(cache);
  if (!index || first_index >= index->timing.count || !display || !prepare_history(source, cache))
    return vp9_play_webm_from(source, threads, index, first_index, display, keep_going, context, detail);
  const struct vp9_seek_point* point = seek_point(index, first_index);
  (*cache)->index = index;
  vp9_play_index_retain(index);
  (*cache)->target = first_index;
  uint64_t start = configure_reverse_batch(&(*cache)->batch, point, first_index + 1);
  struct reverse_seek_capture capture = {*cache, display, keep_going, context, false, false};
  // Keep the immediate reverse runway, but avoid decoding the entire
  // group just because it would fit on disk. A batch longer than the
  // in-memory window can overlap reconstruction of its predecessor.
  uint64_t through = start;
  if (first_index - start > REVERSE_FRAME_LIMIT)
    through = first_index - REVERSE_FRAME_LIMIT;
  const struct reverse_checkpoint* best =
      forward_checkpoint(source, index, &(*cache)->history, point, through);
  if (best && best->point.picture > start) start = best->point.picture;
  enum vp9_video_result result = play_forward_from(source, threads, index, point, best, start,
      capture_reverse_seek, seek_reverse_continues, &capture, &(*cache)->history, detail);
  if (!capture.ready) {
    release_reverse_batch(&(*cache)->batch);
    (*cache)->batch = (struct reverse_batch){0};
    vp9_play_index_release((*cache)->index);
    (*cache)->index = NULL;
  }
  return result;
}

static const struct reverse_checkpoint* find_checkpoint(const struct reverse_history* history,
    const struct vp9_seek_point* key, uint64_t end) {
  return end > key->picture && end - key->picture > REVERSE_CHECKPOINT_INTERVAL ?
      latest_checkpoint(history, key, end - REVERSE_CHECKPOINT_INTERVAL) : NULL;
}

#ifdef _WIN32
// A direction change can arrive with several checkpoints from indexed
// forward playback. Use a shorter first batch only when its predecessor
// also has a restart within one interval. Subsequent batches stay full.
static const struct reverse_checkpoint* short_reverse_start(
    const struct reverse_history* history, const struct vp9_seek_point* key, uint64_t end) {
  const uint64_t runway = REVERSE_CHECKPOINT_INTERVAL / 2;
  if (!history || end <= key->picture || end - key->picture <= runway) return NULL;
  const struct reverse_checkpoint* latest = latest_checkpoint(history, key, end - runway);
  if (!latest || end - latest->point.picture >= REVERSE_CHECKPOINT_INTERVAL) return NULL;
  const struct reverse_checkpoint* previous = find_checkpoint(history, key, latest->point.picture);
  uint64_t from = previous ? previous->point.picture : key->picture;
  return latest->point.picture - from <= REVERSE_CHECKPOINT_INTERVAL ? latest : NULL;
}
#endif

static void prepare_reverse_batch(struct reverse_prepare* prep) {
  struct reverse_batch* batch = prep->batch;
  discard_reverse_batch(batch);
  batch->error = NULL;
  batch->cancelled = false;
  const struct vp9_seek_point* key = seek_point(prep->index, prep->end - 1);
  const struct reverse_checkpoint* checkpoint = find_checkpoint(prep->history, key, prep->end);
  struct reverse_checkpoint* borrowed = NULL;
#ifdef _WIN32
  if (prep->initial) {
    const struct reverse_checkpoint* shorter = short_reverse_start(prep->history, key, prep->end);
    if (shorter) checkpoint = shorter;
  }
  // A paused seek can start late in a long GOP. While its pictures play,
  // borrow an earlier preview checkpoint for the preceding window. Prefer
  // two intervals so the following reconstruction has time to overlap it.
  if (!checkpoint && prep->history && prep->index->stamp.file && prep->end > key->picture &&
      prep->end - key->picture > 2 * REVERSE_CHECKPOINT_INTERVAL &&
      same_file(prep->source, &prep->index->stamp)) {
    borrowed = take_preview(prep->index, key->picture, prep->end - 2 * REVERSE_CHECKPOINT_INTERVAL);
    if (!borrowed)
      borrowed = take_preview(prep->index, key->picture, prep->end - REVERSE_CHECKPOINT_INTERVAL);
    checkpoint = borrowed;
  }
#endif
  for (;;) {
    const struct vp9_seek_point* point = checkpoint ? &checkpoint->point : key;
    // Keep the original spool policy even for a short borrowed window.
    uint64_t first = configure_reverse_batch(batch, borrowed ? key : point, prep->end);
    if (first < point->picture) first = point->picture;
    prep->result = play_indexed_range(prep->source, prep->threads, prep->sequence, prep->index,
        point, checkpoint, first, prep->end, capture_reverse_picture, reverse_continues, batch, &prep->detail);
    if (checkpoint && prep->detail == checkpoint_restore_error) {
      checkpoint = NULL;
      continue;
    }
    struct reverse_spool* spool = &batch->spool;
    if (batch->use_spool && (spool->failed || (prep->result == VP9_VIDEO_COMPLETE && fflush(spool->file)))) {
      disable_reverse_spool(spool);
      spool->count = 0;
      continue;
    }
    if (prep->result == VP9_VIDEO_COMPLETE && !reverse_count(batch)) {
      prep->detail = "VP9 reverse reconstruction did not reach its target.";
      prep->result = VP9_VIDEO_ERROR;
    }
    if (batch->error) prep->detail = batch->error;
    if (batch->cancelled) prep->detail = "display stopped";
#ifdef _WIN32
    // Both restore and spool retries may still need the same seek point.
    if (borrowed) offer_preview(prep->index, borrowed, false);
#endif
    return;
  }
}

static bool emit_reverse_batch(struct reverse_batch* batch, vp9_play_display display,
    vp9_play_continue keep_going, void* context, uint64_t* end) {
  while (reverse_count(batch)) {
    if (keep_going && !keep_going(context)) return false;
    const struct vp9_play_frame* frame;
    if (batch->use_spool) {
      struct spool_picture* picture = &batch->spool.pictures[--batch->spool.count];
      if (!read_spool_picture(&batch->spool, picture)) {
        // The next window resumes at the first unread picture in memory.
        disable_reverse_spool(&batch->spool);
        discard_reverse_batch(batch);
        return true;
      }
      frame = &picture->frame;
    } else {
      frame = &batch->pictures[batch->count - 1].frame;
    }
    if (!display(context, frame)) return false;
    *end = frame->index;
    if (!batch->use_spool) pop_reverse_picture(batch);
  }
  return true;
}

#ifdef _WIN32
static bool reverse_prepare_continues(void* context) {
  struct reverse_prepare* prep = context;
  return !InterlockedCompareExchange(&prep->cancelled, 0, 0);
}

static unsigned __stdcall reverse_prepare_thread(void* context) {
  struct reverse_prepare* prep = context;
  prep->batch->keep_going = reverse_prepare_continues;
  prep->batch->context = prep;
  prepare_reverse_batch(prep);
  return 0;
}
#endif

enum vp9_video_result vp9_play_webm_reverse_cached(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, bool loop,
    struct vp9_reverse_cache** cache, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  if (!index || first_index >= index->timing.count || !display) {
    vp9_reverse_cache_clear(cache);
    *detail = "VP9 reverse seek is outside the presentation index.";
    return VP9_VIDEO_ERROR;
  }
  struct sequence* sequence = calloc(1, sizeof *sequence);
  if (!sequence) {
    vp9_reverse_cache_clear(cache);
    *detail = "allocating decoder failed";
    return VP9_VIDEO_ERROR;
  }
  struct reverse_batch batches[2] = {0};
  unsigned current = 0;
  uint64_t end = first_index + 1;
  bool ready = false;
  struct vp9_reverse_cache* retained = cache ? *cache : NULL;
  if (cache) *cache = NULL;
  const struct reverse_history* history = retained && same_file(source, &retained->history.stamp)
      ? &retained->history : NULL;
  if (history && retained->index == index && retained->target == first_index &&
      same_file(source, &index->stamp)) {
    batches[0] = retained->batch;
    retained->batch = (struct reverse_batch){0};
    ready = true;
  }
  enum vp9_video_result result = VP9_VIDEO_COMPLETE;
#ifdef _WIN32
  bool starting = true;
#endif
  *detail = NULL;
  while (end) {
    if (keep_going && !keep_going(context)) {
      *detail = "display stopped";
      result = VP9_VIDEO_ERROR;
      break;
    }
    struct reverse_batch* batch = &batches[current];
    if (!ready) {
      struct reverse_prepare prep = {.source = source, .sequence = sequence, .index = index,
          .history = history, .threads = threads, .batch = batch, .end = end};
#ifdef _WIN32
      prep.initial = starting;
#endif
      batch->keep_going = keep_going;
      batch->context = context;
      prepare_reverse_batch(&prep);
      result = prep.result;
      *detail = prep.detail;
      if (result != VP9_VIDEO_COMPLETE) break;
    }
    ready = false;
#ifdef _WIN32
    uint64_t after = batch->use_spool ? batch->spool.pictures[0].frame.index : batch->pictures[0].frame.index;
    if (!after && loop) after = index->timing.count;
    struct reverse_prepare prefetch = {.source = source, .sequence = sequence, .index = index,
        .history = history, .threads = threads, .batch = &batches[current ^ 1], .end = after};
    HANDLE worker = NULL;
    const struct vp9_seek_point* next = starting && after && reverse_count(batch) <= REVERSE_FRAME_LIMIT &&
        !batch->spool.unavailable ? seek_point(index, after - 1) : NULL;
    bool preroll = next && after - next->picture > reverse_memory_frames(next);
    if (preroll && reverse_count(batch) >= REVERSE_CHECKPOINT_INTERVAL / 2) {
      const struct reverse_checkpoint* earlier = find_checkpoint(history, next, after);
      if (earlier && after - earlier->point.picture <= REVERSE_CHECKPOINT_INTERVAL)
        preroll = false;
    }
    starting = false;
    if (preroll) {
      // A small first GOP tail leaves little overlap for a larger dependency
      // replay. Buffer the next window before releasing any timed pictures.
      prefetch.batch->keep_going = keep_going;
      prefetch.batch->context = context;
      prepare_reverse_batch(&prefetch);
      result = prefetch.result;
      *detail = prefetch.detail;
      if (result != VP9_VIDEO_COMPLETE) break;
    } else if (after && reverse_count(batch) >= 4 && !batch->spool.unavailable) {
      // Only the prepare thread touches the source or decoder while the
      // caller emits the current batch. User callbacks stay on this thread.
      worker = (HANDLE)_beginthreadex(NULL, 0, reverse_prepare_thread, &prefetch, 0, NULL);
    }
#endif
    bool emitted = emit_reverse_batch(batch, display, keep_going, context, &end);
    if (!end && loop) end = index->timing.count;
#ifdef _WIN32
    if (worker || preroll) {
      bool wanted = emitted && end == prefetch.end;
      if (worker) {
        if (!wanted) InterlockedExchange(&prefetch.cancelled, 1);
        while (WaitForSingleObject(worker, 10) == WAIT_TIMEOUT) {
          if (wanted && keep_going && !keep_going(context)) {
            wanted = false;
            emitted = false;
            InterlockedExchange(&prefetch.cancelled, 1);
          }
        }
        CloseHandle(worker);
      }
      if (wanted) {
        result = prefetch.result;
        *detail = prefetch.detail;
        if (result != VP9_VIDEO_COMPLETE) break;
        current ^= 1;
        ready = true;
      } else {
        discard_reverse_batch(prefetch.batch);
      }
    }
#endif
    if (!emitted) {
      *detail = "display stopped";
      result = VP9_VIDEO_ERROR;
      break;
    }
  }
  for (unsigned i = 0; i < 2; ++i) release_reverse_batch(&batches[i]);
  vp9_reverse_cache_clear(&retained);
  release_sequence(sequence);
  return result;
}

enum vp9_video_result vp9_play_webm_reverse(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return vp9_play_webm_reverse_cached(source, threads, index, first_index, false, NULL,
      display, keep_going, context, detail);
}

enum vp9_video_result vp9_play_webm_reverse_loop(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return vp9_play_webm_reverse_cached(source, threads, index, first_index, true, NULL,
      display, keep_going, context, detail);
}
#else
static bool write_picture_timing(const struct picture_timing* timing, uint64_t packet,
                                 uint32_t picture, double ns_per_tick) {
  const char* kind = (timing->prefix & 8) ? "existing" : (timing->prefix & 4) ? "inter" : "key";
  return printf("picture-timing\t%" PRIu64 "\t%" PRIu32 "\t%s\t%d\t%.0f\n",
                packet, picture, kind, (timing->prefix & 0x0A) != 0,
                (double)timing->ticks * ns_per_tick) >= 0;
}

static bool compare_index(struct sequence* sequence, FILE* index, FILE* packets,
                          bool benchmark_pictures) {
  char signature[8];
  if (fread(signature, 1, sizeof signature, index) != sizeof signature ||
      memcmp(signature, "VP9SEQ1\n", sizeof signature) != 0) {
    fputs("vp9sequence: invalid packet index signature\n", stderr);
    return false;
  }
  uint64_t packet_number = 0;
  for (;;) {
    uint8_t record[12];
    size_t read = fread(record, 1, sizeof record, index);
    if (!read && feof(index)) {
      if (fgetc(packets) == EOF && !ferror(packets)) {
        return true;
      }
      fputs("vp9sequence: bytes remain after the final indexed packet\n", stderr);
      return false;
    }
    if (read != sizeof record) {
      fputs("vp9sequence: truncated packet index\n", stderr);
      return false;
    }
    uint64_t timestamp_bits = wuffs_base__peek_u64le__no_bounds_check(record);
    int64_t timestamp = timestamp_bits <= INT64_MAX
                            ? (int64_t)timestamp_bits
                            : INT64_MIN + (int64_t)(timestamp_bits & INT64_MAX);
    uint32_t length = wuffs_base__peek_u32le__no_bounds_check(record + 8);
    uint32_t frame_number = 0;
    uint32_t displayed = 0;
    const char* error;
    if (!length || length > MAX_PACKET_SIZE) {
      error = "packet exceeds the 16 MiB input budget or is empty";
    } else if (!ensure_capacity(&sequence->packet, length)) {
      error = "allocating packet buffer failed";
    } else if (fread(sequence->packet.data, 1, length, packets) != length) {
      error = "truncated packet file";
    } else {
      struct picture_timing timings[MAX_CODED_PICTURES];
      uint64_t start = sequence->benchmark ? timer_ticks() : 0;
      error = decode_packet(sequence, sequence->packet.data, length, packet_number,
                            timestamp, &frame_number, &displayed, benchmark_pictures ? timings : NULL);
      if (!error && sequence->benchmark) {
        uint64_t end = timer_ticks();
        if (!start || end < start) {
          error = "the monotonic timer failed";
        } else {
          double ns_per_tick = 1.0e9 / sequence->ticks_per_second;
          double nanoseconds = (double)(end - start) * ns_per_tick;
          if (printf("timing\t%" PRIu64 "\t%" PRIi64 "\t%" PRIu32 "\t%" PRIu32
                     "\t%.0f\n", packet_number, timestamp, frame_number + 1,
                     displayed, nanoseconds) < 0) {
            error = "writing packet timing failed";
          }
          if (!error && benchmark_pictures) {
            for (uint32_t i = 0; i <= frame_number; ++i) {
              if (!write_picture_timing(&timings[i], packet_number, i, ns_per_tick)) {
                error = "writing picture timing failed";
                break;
              }
            }
          }
        }
      }
    }
    if (error) {
      fprintf(stderr, "packet %" PRIu64 ", coded frame %" PRIu32
                      ", PTS %" PRIi64 " ns: %s\n",
              packet_number, frame_number, timestamp, error);
      return false;
    }
    ++packet_number;
  }
}

static unsigned parse_threads(const command_char* s) {
  unsigned threads = 0;
  for (; *s; ++s) {
    if (*s < '0' || *s > '9') {
      return 0;
    }
    threads = (10 * threads) + (unsigned)(*s - '0');
    if (threads > MAX_TILE_THREADS) {
      return 0;
    }
  }
  return threads;
}

int command_main(int argc, command_char** argv) {
  bool help = argc == 2 && !command_compare(argv[1], COMMAND_TEXT("--help"));
  bool benchmark = false;
  bool benchmark_pictures = false;
  bool valid = argc >= 3;
  unsigned threads = 0;
  for (int i = 1; valid && (i < argc - 2); ++i) {
    if (!benchmark && !command_compare(argv[i], COMMAND_TEXT("--benchmark"))) {
      benchmark = true;
    } else if (!benchmark && !command_compare(argv[i], COMMAND_TEXT("--benchmark-pictures"))) {
      benchmark = true;
      benchmark_pictures = true;
    } else if (!threads && !command_compare(argv[i], COMMAND_TEXT("--threads")) &&
               (i + 1 < argc - 2)) {
      threads = parse_threads(argv[++i]);
      valid = threads > 0;
    } else {
      valid = false;
    }
  }
  if (help || !valid) {
    fputs("Usage: vp9sequence [--threads N] [--benchmark | --benchmark-pictures] INDEX PACKETS\n"
          "Prints one line of display metadata and SHA-256 per decoded frame.\n"
          "With --threads N (1 to 64), decodes independent tiles or superblock rows concurrently.\n"
          "With --benchmark, reports packet decoding times without hashing pixels.\n"
          "With --benchmark-pictures, also reports each coded picture's decode time.\n",
          help ? stdout : stderr);
    return help ? 0 : 2;
  }
  FILE* index = open_input(argv[argc - 2]);
  FILE* packets = open_input(argv[argc - 1]);
  struct sequence* sequence = calloc(1, sizeof *sequence);
  bool success = false;
  if (!index || !packets || !sequence) {
    fputs("vp9sequence: opening input or allocating decoder failed\n", stderr);
  } else {
    sequence->benchmark = benchmark;
    if (benchmark) {
      sequence->ticks_per_second = timer_frequency();
    }
    const char* error = initialize_sequence(sequence, threads ? threads : 1);
    if (benchmark && !sequence->ticks_per_second) {
      fputs("vp9sequence: monotonic timer unavailable\n", stderr);
    } else if (error) {
      fprintf(stderr, "vp9sequence: %s\n", error);
    } else {
      success = compare_index(sequence, index, packets, benchmark_pictures);
    }
  }
  if (index) {
    fclose(index);
  }
  if (packets) {
    fclose(packets);
  }
  if (sequence) {
    release_sequence(sequence);
  }
  return success ? 0 : 1;
}
#endif
