#ifndef MOONSHOT_MATROSKA_CONTENT_H
#define MOONSHOT_MATROSKA_CONTENT_H

// Undo a Matroska track's frame-scope ContentEncodings (RFC 9559 section
// 5.1.4.1.31) frame by frame, for every caller of the packet scanner: video,
// audio and subtitle tracks alike. The scanner reports the encodings in
// matroska_codec_track when the scan sets allow_header_stripping or
// allow_zlib, and marks any other encoding unsupported.
//
//  - Header stripping (ContentCompAlgo 3) puts ContentCompSettings back in
//    front of each stored frame.
//  - zlib (0), bzlib (1) and LZO1X (2) decompress each stored frame as one
//    stream: zlib (RFC 1950) with the Wuffs standard library's std/zlib,
//    which checks the Adler-32; bzip2 with std/bzip2, which checks the block
//    and stream CRCs. LZO1X uses lzo1x.wuffs with a frame-local history
//    and short end marker compatibility inherited from the earlier
//    FFmpeg av_lzo1x_decode model. As in FFmpeg's matroska_decode_buffer,
//    an empty frame, a stream that does not end or fails its checksum, or a zlib preset
//    dictionary is an error, and bytes after the end of the stream are
//    ignored.
//  - Several encodings are undone in turn, the highest ContentEncodingOrder
//    first. FFmpeg passes such frames on still encoded.
//  - Encodings of ContentEncodingScope 2 decode the CodecPrivate in the same
//    order (matroska_content_setup), as FFmpeg decodes it with one encoding.
//
// A frame that decodes to no bytes gives no packet, as in FFmpeg's
// matroska_parse_frame, so it is undecodable too.
//
// matroska_content.c holds the Wuffs adler32, bzip2, deflate, zlib and lzo1x
// implementations. It takes the Wuffs base from the program's other units
// (WUFFS_NONMONOLITHIC), and the build generates them beside the other
// generated Wuffs code (ebml/generate-content.ps1).

#include "matroska_avc_aac.h"

// A TrackEntry's ContentEncoding elements as read, in file order, with the
// RFC 9559 defaults: order 0, scope 1 (frames), type 0 (compression) and
// ContentCompAlgo 0 (zlib), which FFmpeg also takes for a ContentEncoding
// without ContentCompression.
struct matroska_content_encodings {
  uint32_t count;
  struct matroska_content_encoding {
    uint64_t order;
    uint64_t scope;
    uint64_t type;
    uint64_t algo;
    // The encoding's ContentCompSettings within settings.
    size_t settings_offset;
    size_t settings_size;
  } encoding[MATROSKA_MAX_ENCODINGS];
  // Every encoding's ContentCompSettings, in file order: heap data, up to
  // MATROSKA_MAX_CONTENT bytes.
  uint8_t* settings;
  size_t settings_size;
  // A reason the reader found, such as more than four encodings, or NULL.
  const char* error;
};

// Reads a ContentCompSettings payload of size bytes into encodings (for the
// last ContentEncoding). Returns the buffer to read it into, or NULL with
// encodings->error set when it is too large or memory runs out: then skip it.
uint8_t* matroska_content_settings(struct matroska_content_encodings* encodings, uint64_t size);
// Frees the settings.
void matroska_content_encodings_free(struct matroska_content_encodings* encodings);

// Sets the track's frame-scope encodings in decoding order (compression,
// encodings, strip_sizes, encoding_count and a new header_strip), and
// decodes the CodecPrivate: private_size bytes of stored_private, or none
// when it was not read (MATROSKA_MAX_CONTENT bytes or more), into a new
// private_data. allow_header_stripping and allow_compression (zlib, bzlib
// and LZO1X) are the scan's options. Returns false with
// track->unsupported_encoding set when the frames' encodings cannot be undone,
// or memory runs out.
bool matroska_content_setup(const struct matroska_content_encodings* encodings,
                            bool allow_header_stripping, bool allow_compression,
                            const uint8_t* stored_private, struct matroska_codec_track* track);

struct matroska_frame_decoder {
  // As the track's: NONE, one algorithm, or COMBINED.
  enum matroska_compression compression;
  enum matroska_compression steps[MATROSKA_MAX_ENCODINGS];
  size_t strip_sizes[MATROSKA_MAX_ENCODINGS];
  uint8_t* strip;  // A copy of the track's header_strip.
  const char* error;  // Memory ran out at init.
  size_t count;
  size_t limit;      // The largest decoded frame accepted.
  // Wuffs decoders, allocated on first use.
  void* zlib;
  void* bzip2;
  void* lzo1x;
  uint8_t* work;
  size_t work_size;
  // A step decodes from one buffer into the other.
  uint8_t* buffers[2];
  size_t capacities[2];
};

// The error for a stored frame whose encoding cannot be undone, or that
// decodes to no bytes: a stream that is empty, damaged or fails its
// checksum. FFmpeg's matroskadec drops such a frame (matroska_decode_buffer
// and matroska_parse_frame), and the player's callers drop it too, alone
// (ebml/README.md). Other errors, the frame budget and memory, are the
// caller's.
extern const char matroska_frame_undecodable[];

// Whether a frame of the track may be undecodable: it decompresses.
bool matroska_frame_may_drop(const struct matroska_codec_track* track);

// limit bounds the decoded frame size. track may be NULL for no encoding.
void matroska_frame_decoder_init(struct matroska_frame_decoder* decoder,
                                 const struct matroska_codec_track* track, size_t limit);
void matroska_frame_decoder_free(struct matroska_frame_decoder* decoder);

// Decode one stored frame. On success *frame points at stored itself when
// the track has no encoding, else at the decoder's buffer, valid until the
// next call, and *frame_size gives its size. Returns NULL or an error.
const char* matroska_frame_decode(struct matroska_frame_decoder* decoder, const uint8_t* stored,
                                  size_t size, const uint8_t** frame, size_t* frame_size);

#endif
