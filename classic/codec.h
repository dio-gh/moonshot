// Packet-oriented software video decoders. One instance per decode pass.
#ifndef MOONSHOT_CLASSIC_CODEC_H
#define MOONSHOT_CLASSIC_CODEC_H

#include "../vp9/viewer/vp9play.h"

enum classic_kind {
  CLASSIC_NONE = 0,
  CLASSIC_VP8,
  CLASSIC_MPEG4,
  CLASSIC_H263,
  CLASSIC_MJPEG,
  CLASSIC_MPEG2,  // Also accepts MPEG-1 video.
  CLASSIC_UTVIDEO,
  CLASSIC_VP6,
  CLASSIC_VC1,
  CLASSIC_BINK,
  CLASSIC_RV20,
  CLASSIC_I420,  // Uncompressed planar 4:2:0 (I420 or YV12).
};

struct classic_config {
  uint32_t width, height;   // Container hints. Verify against the bitstream.
  const uint8_t* extra;      // Codec configuration, borrowed until close.
  size_t extra_len;
  unsigned threads;
  uint32_t fourcc;          // First character in most significant byte.
};

// Inspect packet headers in decoding order. Each coded picture has its own
// span within the packet, with any preceding inline configuration. An empty
// list is permissible for a packet carrying only headers. Header-only scans
// may read a prefix provided that they do not guess at missing fields.
struct classic_unit {
  size_t offset, length;
  bool key;          // Independent restart.
  bool hidden;       // Decode without presentation.
  bool b_picture;    // Display before the preceding anchor picture.
  bool repeat;       // Uncoded VOP. May be padding in a packed stream.
  bool reorder;      // One-picture decode delay on a decode-time clock.
  bool packed;       // Explicit packed-bitstream indication in user data.
};

enum { CLASSIC_MAX_UNITS = 16 };
struct classic_packet {
  unsigned count;
  struct classic_unit unit[CLASSIC_MAX_UNITS];
  // Packed MPEG-4: distances to the B and future anchor from the
  // preceding reference, in ticks of the visual object's clock.
  uint32_t m4_resolution, m4_b_delta, m4_anchor_delta;
};

// NULL status means success. On failure discard the instance. Use a fresh
// instance for decoding after an inspection pass. A decode call consumes
// exactly one unit in bitstream order and supplies that unit's picture
// immediately, without reordering. The caller handles presentation order.
// Borrowed pixels last until the next call or close. Supply tight Y/U/V
// planes, depth=8, bytes and layout as for AVC. The host sets codec, index
// and timestamp. Always zero fields that do not apply.
struct classic_codec {
  const char* (*open)(void** state, const struct classic_config* config);
  const char* (*inspect)(void* state, const uint8_t* data, size_t length,
                         struct classic_packet* packet);
  const char* (*decode)(void* state, const uint8_t* data, size_t length,
                        struct vp9_play_frame* frame);
  void (*close)(void* state);
};

extern const struct classic_codec classic_vp8;
extern const struct classic_codec classic_mpeg4;
extern const struct classic_codec classic_h263;
extern const struct classic_codec classic_mjpeg;
extern const struct classic_codec classic_mpeg2;
// Includes the Ut Video decoder's lookup tables, excluding frame storage.
enum { CLASSIC_UTVIDEO_STATE_BYTES = 80 * 1024 };
extern const struct classic_codec classic_utvideo;
extern const struct classic_codec classic_vp6;
extern const struct classic_codec classic_vc1;
extern const struct classic_codec classic_bink;
extern const struct classic_codec classic_rv20;
extern const struct classic_codec classic_i420;

#endif
