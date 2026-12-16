#include "matroska_content.h"

#include <stdlib.h>
#include <string.h>

// The Wuffs standard library's zlib decoder with its adler32 and deflate
// dependencies, its bzip2 decoder, and lzo1x.wuffs. The base implementation
// is linked from another unit.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__ADLER32
#define WUFFS_CONFIG__MODULE__BZIP2
#define WUFFS_CONFIG__MODULE__DEFLATE
#define WUFFS_CONFIG__MODULE__LZO1X
#define WUFFS_CONFIG__MODULE__ZLIB
#define WUFFS_NONMONOLITHIC
#include "wuffs-std-zlib.c"
#include "wuffs-std-bzip2.c"
#include "wuffs-lzo1x.c"

static bool decompresses(enum matroska_compression step) {
  return step == MATROSKA_COMPRESSION_ZLIB || step == MATROSKA_COMPRESSION_BZLIB ||
         step == MATROSKA_COMPRESSION_LZO1X;
}

static const char memory[] = "Cannot allocate a decoded Matroska frame.";

// strip holds the strip_sizes[i] bytes of each header-stripping step in turn.
static void init_steps(struct matroska_frame_decoder* decoder, const enum matroska_compression* steps,
                       const size_t* strip_sizes, size_t count, const uint8_t* strip,
                       size_t strip_size, size_t limit) {
  memset(decoder, 0, sizeof *decoder);
  decoder->limit = limit;
  decoder->count = count;
  size_t total = 0;
  for (size_t i = 0; i < count; ++i) {
    decoder->steps[i] = steps[i];
    decoder->strip_sizes[i] = steps[i] == MATROSKA_COMPRESSION_HEADER_STRIP ? strip_sizes[i] : 0;
    total += decoder->strip_sizes[i];
  }
  if (total > strip_size || (total && !strip)) {
    // Inconsistent sizes: no bytes to put back.
    memset(decoder->strip_sizes, 0, sizeof decoder->strip_sizes);
    total = 0;
  }
  if (total) {
    decoder->strip = malloc(total);
    if (!decoder->strip) {
      decoder->error = memory;
      return;
    }
    memcpy(decoder->strip, strip, total);
  }
}

void matroska_frame_decoder_init(struct matroska_frame_decoder* decoder,
                                 const struct matroska_codec_track* track, size_t limit) {
  memset(decoder, 0, sizeof *decoder);
  decoder->limit = limit;
  if (!track) return;
  enum matroska_compression steps[MATROSKA_MAX_ENCODINGS];
  size_t strip_sizes[MATROSKA_MAX_ENCODINGS] = {0};
  size_t count = 0;
  if (track->encoding_count && track->encoding_count <= MATROSKA_MAX_ENCODINGS) {
    count = track->encoding_count;
    for (size_t i = 0; i < count; ++i) {
      steps[i] = track->encodings[i];
      strip_sizes[i] = track->strip_sizes[i];
    }
  } else if (track->compression != MATROSKA_COMPRESSION_NONE &&
             track->compression != MATROSKA_COMPRESSION_COMBINED) {
    // A track that names its one encoding only.
    count = 1;
    steps[0] = track->compression;
    strip_sizes[0] = track->header_strip_size;
  }
  init_steps(decoder, steps, strip_sizes, count, track->header_strip, track->header_strip_size,
             limit);
  decoder->compression = track->compression;
}

bool matroska_frame_may_drop(const struct matroska_codec_track* track) {
  if (!track->encoding_count) {
    return decompresses(track->compression) ||
           track->compression == MATROSKA_COMPRESSION_COMBINED;
  }
  for (size_t i = 0; i < track->encoding_count && i < MATROSKA_MAX_ENCODINGS; ++i) {
    if (decompresses(track->encodings[i])) return true;
  }
  return false;
}

void matroska_frame_decoder_free(struct matroska_frame_decoder* decoder) {
  free(decoder->zlib);
  free(decoder->bzip2);
  free(decoder->lzo1x);
  free(decoder->work);
  free(decoder->strip);
  decoder->strip = NULL;
  for (size_t i = 0; i < 2; ++i) {
    free(decoder->buffers[i]);
    decoder->buffers[i] = NULL;
    decoder->capacities[i] = 0;
  }
  decoder->zlib = NULL;
  decoder->bzip2 = NULL;
  decoder->lzo1x = NULL;
  decoder->work = NULL;
  decoder->work_size = 0;
}

static bool reserve(struct matroska_frame_decoder* decoder, size_t slot, size_t size) {
  if (size <= decoder->capacities[slot]) return true;
  uint8_t* grown = realloc(decoder->buffers[slot], size ? size : 1);
  if (!grown) return false;
  decoder->buffers[slot] = grown;
  decoder->capacities[slot] = size;
  return true;
}

const char matroska_frame_undecodable[] = "Undecodable or empty compressed Matroska frame.";
static const char oversized[] = "A decoded Matroska frame exceeds the frame budget.";

// Allocates and initializes the Wuffs decoder of a decompressing step.
static const char* prepare(struct matroska_frame_decoder* decoder, enum matroska_compression step,
                           void** state) {
  void** slot = step == MATROSKA_COMPRESSION_ZLIB    ? &decoder->zlib
                : step == MATROSKA_COMPRESSION_BZLIB ? &decoder->bzip2
                                                     : &decoder->lzo1x;
  size_t size = step == MATROSKA_COMPRESSION_ZLIB    ? sizeof__wuffs_zlib__decoder()
                : step == MATROSKA_COMPRESSION_BZLIB ? sizeof__wuffs_bzip2__decoder()
                                                     : sizeof__wuffs_lzo1x__decoder();
  if (!*slot) {
    *slot = malloc(size);
    if (!*slot) return memory;
  }
  *state = *slot;
  const uint32_t flags = WUFFS_INITIALIZE__LEAVE_INTERNAL_BUFFERS_UNINITIALIZED;
  wuffs_base__status status =
      step == MATROSKA_COMPRESSION_ZLIB
          ? wuffs_zlib__decoder__initialize(*slot, size, WUFFS_VERSION, flags)
      : step == MATROSKA_COMPRESSION_BZLIB
          ? wuffs_bzip2__decoder__initialize(*slot, size, WUFFS_VERSION, flags)
          : wuffs_lzo1x__decoder__initialize(*slot, size, WUFFS_VERSION, flags);
  if (status.repr) return matroska_frame_undecodable;
  uint64_t work = step == MATROSKA_COMPRESSION_ZLIB    ? wuffs_zlib__decoder__workbuf_len(*slot).max_incl
                  : step == MATROSKA_COMPRESSION_BZLIB ? wuffs_bzip2__decoder__workbuf_len(*slot).max_incl
                                                       : 0;
  if (work > SIZE_MAX) return memory;
  if (work > decoder->work_size) {
    uint8_t* grown = realloc(decoder->work, (size_t)work);
    if (!grown) return memory;
    decoder->work = grown;
    decoder->work_size = (size_t)work;
  }
  return NULL;
}

// Decompress one stream into buffers[slot]. The whole output stays in the
// buffer, from its first byte: LZO1X matches copy from it.
static const char* decompress(struct matroska_frame_decoder* decoder, enum matroska_compression step,
                              const uint8_t* input, size_t size, size_t slot, size_t* output_size) {
  // FFmpeg's matroska_decode_buffer fails an empty frame.
  if (!size) return matroska_frame_undecodable;
  void* state;
  const char* error = prepare(decoder, step, &state);
  if (error) return error;
  size_t capacity = size < decoder->limit / 4 ? size * 4 : decoder->limit;
  if (capacity < 4096) capacity = decoder->limit < 4096 ? decoder->limit : 4096;
  if (capacity < decoder->capacities[slot]) capacity = decoder->capacities[slot];
  if (!reserve(decoder, slot, capacity)) return memory;
  wuffs_base__io_buffer src = wuffs_base__ptr_u8__reader((uint8_t*)input, size, true);
  wuffs_base__io_buffer dst =
      wuffs_base__ptr_u8__writer(decoder->buffers[slot], decoder->capacities[slot]);
  wuffs_base__slice_u8 work = wuffs_base__make_slice_u8(decoder->work, decoder->work_size);
  for (;;) {
    wuffs_base__status status =
        step == MATROSKA_COMPRESSION_ZLIB    ? wuffs_zlib__decoder__transform_io(state, &dst, &src, work)
        : step == MATROSKA_COMPRESSION_BZLIB ? wuffs_bzip2__decoder__transform_io(state, &dst, &src, work)
                                             : wuffs_lzo1x__decoder__transform_io(state, &dst, &src);
    if (!status.repr) break;
    if (status.repr != wuffs_base__suspension__short_write) return matroska_frame_undecodable;
    if (decoder->capacities[slot] >= decoder->limit) return oversized;
    size_t grown = decoder->capacities[slot] <= decoder->limit / 2 ? decoder->capacities[slot] * 2
                                                                   : decoder->limit;
    if (!reserve(decoder, slot, grown)) return memory;
    dst.data.ptr = decoder->buffers[slot];
    dst.data.len = decoder->capacities[slot];
  }
  if (dst.meta.wi > decoder->limit) return oversized;
  *output_size = dst.meta.wi;
  return NULL;
}

const char* matroska_frame_decode(struct matroska_frame_decoder* decoder, const uint8_t* stored,
                                  size_t size, const uint8_t** frame, size_t* frame_size) {
  if (decoder->error) return decoder->error;
  if (!decoder->count) {
    if (size > decoder->limit) return "A Matroska frame exceeds the frame budget.";
    *frame = stored;
    *frame_size = size;
    return NULL;
  }
  const uint8_t* input = stored;
  size_t input_size = size;
  size_t strip = 0;
  for (size_t i = 0; i < decoder->count; ++i) {
    size_t slot = i & 1, output_size = 0;
    if (decoder->steps[i] == MATROSKA_COMPRESSION_HEADER_STRIP) {
      size_t n = decoder->strip_sizes[i];
      if (input_size > decoder->limit || n > decoder->limit - input_size) {
        return "A Matroska frame exceeds the frame budget.";
      }
      output_size = n + input_size;
      if (!reserve(decoder, slot, output_size)) return memory;
      memcpy(decoder->buffers[slot], decoder->strip + strip, n);
      if (input_size) memcpy(decoder->buffers[slot] + n, input, input_size);
      strip += n;
    } else if (decompresses(decoder->steps[i])) {
      const char* error = decompress(decoder, decoder->steps[i], input, input_size, slot, &output_size);
      if (error) return error;
    } else {
      return "Unsupported Matroska ContentEncoding.";
    }
    input = decoder->buffers[slot];
    input_size = output_size;
  }
  // FFmpeg's matroska_parse_frame makes no packet of an empty frame.
  if (!input_size) return matroska_frame_undecodable;
  *frame = input;
  *frame_size = input_size;
  return NULL;
}

// ---------------- Tracks and ContentEncodings

bool matroska_codec_track_copy(struct matroska_codec_track* to,
                               const struct matroska_codec_track* from) {
  *to = *from;
  to->header_strip = NULL;
  to->private_data = NULL;
  if (from->header_strip && from->header_strip_size) {
    to->header_strip = malloc(from->header_strip_size);
    if (!to->header_strip) goto failed;
    memcpy(to->header_strip, from->header_strip, from->header_strip_size);
  }
  if (from->private_data) {
    to->private_data = malloc(from->private_size ? (size_t)from->private_size : 1);
    if (!to->private_data) goto failed;
    memcpy(to->private_data, from->private_data, (size_t)from->private_size);
  }
  return true;
failed:
  free(to->header_strip);
  memset(to, 0, sizeof *to);
  return false;
}

void matroska_codec_track_free(struct matroska_codec_track* track) {
  free(track->header_strip);
  free(track->private_data);
  track->header_strip = NULL;
  track->header_strip_size = 0;
  track->private_data = NULL;
}


uint8_t* matroska_content_settings(struct matroska_content_encodings* encodings, uint64_t size) {
  if (!encodings->count) return NULL;
  struct matroska_content_encoding* e = &encodings->encoding[encodings->count - 1];
  if (size > MATROSKA_MAX_CONTENT - encodings->settings_size) {
    encodings->error = "ContentCompSettings beyond 10 MB";
    return NULL;
  }
  uint8_t* grown = realloc(encodings->settings, encodings->settings_size + (size_t)size + 1);
  if (!grown) {
    encodings->error = memory;
    return NULL;
  }
  encodings->settings = grown;
  // A repeated ContentCompSettings replaces the first, as in FFmpeg.
  e->settings_offset = encodings->settings_size;
  e->settings_size = (size_t)size;
  encodings->settings_size += (size_t)size;
  return grown + e->settings_offset;
}

void matroska_content_encodings_free(struct matroska_content_encodings* encodings) {
  free(encodings->settings);
  encodings->settings = NULL;
  encodings->settings_size = 0;
}

static const enum matroska_compression algorithms[] = {
    MATROSKA_COMPRESSION_ZLIB, MATROSKA_COMPRESSION_BZLIB, MATROSKA_COMPRESSION_LZO1X,
    MATROSKA_COMPRESSION_HEADER_STRIP};

// The steps of one scope bit, from the encodings in decoding order: their
// algorithms, header-stripping sizes and settings (a new buffer, or NULL
// when there are none). Returns false when memory runs out.
static bool scope_steps(const struct matroska_content_encodings* encodings,
                        const struct matroska_content_encoding* const* order, size_t count,
                        uint64_t bit, enum matroska_compression* steps, size_t* strip_sizes,
                        size_t* step_count, uint8_t** strip, size_t* strip_size) {
  size_t total = 0, n = 0;
  for (size_t i = 0; i < count; ++i) {
    if ((order[i]->scope & bit) && order[i]->algo == 3) total += order[i]->settings_size;
  }
  *strip = NULL;
  *strip_size = total;
  if (total && !(*strip = malloc(total))) return false;
  total = 0;
  for (size_t i = 0; i < count; ++i) {
    const struct matroska_content_encoding* e = order[i];
    if (!(e->scope & bit)) continue;
    steps[n] = algorithms[e->algo];
    strip_sizes[n] = 0;
    if (e->algo == 3) {
      memcpy(*strip + total, encodings->settings + e->settings_offset, e->settings_size);
      strip_sizes[n] = e->settings_size;
      total += e->settings_size;
    }
    ++n;
  }
  *step_count = n;
  return true;
}

// Decoding order: the highest ContentEncodingOrder first (RFC 9559 section
// 5.1.4.1.31.1). An encoding whose ContentEncodingScope leaves out both the
// frames (bit 1) and the CodecPrivate (bit 2) changes neither, as FFmpeg's
// matroskadec reads it. zlib takes no settings (RFC 9559 section
// 5.1.4.1.31.8), which FFmpeg ignores, as here. FFmpeg undoes one encoding
// only and passes the frames of several on still encoded, which RFC 9559
// does not allow.
bool matroska_content_setup(const struct matroska_content_encodings* encodings,
                            bool allow_header_stripping, bool allow_compression,
                            const uint8_t* stored_private, struct matroska_codec_track* track) {
  track->compression = MATROSKA_COMPRESSION_NONE;
  track->encoding_count = 0;
  track->header_strip = NULL;
  track->header_strip_size = 0;
  track->private_data = NULL;
  track->unsupported_encoding = encodings->error;
  const struct matroska_content_encoding* order[MATROSKA_MAX_ENCODINGS];
  size_t count = 0;
  bool frames = false, codec_private = false;
  for (uint32_t i = 0; i < encodings->count && i < MATROSKA_MAX_ENCODINGS; ++i) {
    const struct matroska_content_encoding* e = &encodings->encoding[i];
    if (!(e->scope & 3)) continue;
    if ((e->scope & 4) && encodings->count > 1) {
      // With one encoding there is no next one to encode, as FFmpeg reads it.
      track->unsupported_encoding = "unsupported ContentEncoding of a ContentEncoding";
    }
    if (e->type == 1) {
      track->unsupported_encoding = "encrypted Matroska track (ContentEncryption)";
    } else if (e->type) {
      track->unsupported_encoding = "invalid ContentEncodingType";
    } else if (e->algo > 3) {
      track->unsupported_encoding = "unknown ContentCompAlgo";
    } else if (e->algo == 3 ? !allow_header_stripping : !allow_compression) {
      track->unsupported_encoding = "unsupported ContentCompression";
    }
    // Sorted by ContentEncodingOrder, highest first; it must be unique.
    size_t at = count;
    while (at && order[at - 1]->order < e->order) {
      order[at] = order[at - 1];
      --at;
    }
    if (at && order[at - 1]->order == e->order) {
      track->unsupported_encoding = "duplicate ContentEncodingOrder";
    }
    order[at] = e;
    ++count;
    frames |= (e->scope & 1) != 0;
    codec_private |= (e->scope & 2) != 0;
  }
  if (track->unsupported_encoding) return false;
  size_t n = 0;
  if (frames && !scope_steps(encodings, order, count, 1, track->encodings, track->strip_sizes, &n,
                             &track->header_strip, &track->header_strip_size)) {
    track->unsupported_encoding = memory;
    return false;
  }
  track->encoding_count = (uint8_t)n;
  track->compression = n > 1 ? MATROSKA_COMPRESSION_COMBINED
                       : n   ? track->encodings[0]
                             : MATROSKA_COMPRESSION_NONE;
  if (!codec_private || !track->private_size) return true;
  // FFmpeg empties a CodecPrivate that does not decode, and does not decode
  // one of 10 MB or more.
  uint64_t stored_size = track->private_size;
  track->private_size = 0;
  track->private_offset = 0;
  if (!stored_private || stored_size >= MATROSKA_MAX_CONTENT) return true;
  enum matroska_compression steps[MATROSKA_MAX_ENCODINGS];
  size_t strip_sizes[MATROSKA_MAX_ENCODINGS], strip_size;
  uint8_t* strip;
  if (!scope_steps(encodings, order, count, 2, steps, strip_sizes, &n, &strip, &strip_size)) {
    track->unsupported_encoding = memory;
    return false;
  }
  struct matroska_frame_decoder decoder;
  init_steps(&decoder, steps, strip_sizes, n, strip, strip_size, MATROSKA_MAX_CONTENT);
  free(strip);
  const uint8_t* decoded;
  size_t size;
  const char* error = matroska_frame_decode(&decoder, stored_private, (size_t)stored_size,
                                            &decoded, &size);
  if (error == memory) {
    track->unsupported_encoding = memory;
  } else if (!error && (track->private_data = malloc(size))) {
    memcpy(track->private_data, decoded, size);
    track->private_size = size;
  } else if (!error) {
    track->unsupported_encoding = memory;
  }
  matroska_frame_decoder_free(&decoder);
  return !track->unsupported_encoding;
}
