#ifndef MOONSHOT_IVF_H
#define MOONSHOT_IVF_H

#include "../vp9/viewer/vp9play.h"
#include "../classic/container.h"

enum ivf_codec {
  IVF_NONE, IVF_INVALID, IVF_UNKNOWN, IVF_AV1, IVF_AV2, IVF_VP9,
  IVF_CLASSIC, IVF_H264, IVF_HEVC,
};

struct ivf_header {
  uint32_t first, tag, width, height, rate, scale, count;
  enum classic_kind classic;
  bool bottom_up;
};

// Non-consuming. Distinguish invalid IVF and unsupported FourCC from
// non-IVF input so that unrelated elementary-stream probes cannot claim it.
enum ivf_codec ivf_probe(FILE* file, const char** detail);
enum ivf_codec ivf_header_parse(const uint8_t* src, size_t length, struct ivf_header* header,
                                const char** detail);
bool ivf_record_parse(const uint8_t* src, size_t length, uint64_t remaining,
                      uint32_t* size, uint64_t* stamp, const char** detail);
bool ivf_padding(const uint8_t* src, size_t n, uint64_t length, uint64_t records,
                 const struct ivf_header* h);
bool ivf_nanoseconds(uint64_t ticks, uint32_t scale, uint32_t rate, int64_t* ns);

struct ivf_packet {
  uint8_t* bytes;  // Borrowed just for this callback.
  size_t length;
  uint64_t position;  // Absolute offset of bytes, after the record prefix.
  int64_t pts_ns;
  uint64_t tick_ns;   // One tick at pts_ns, not a frame duration for VFR.
};

typedef bool (*ivf_visit)(void*, const struct ivf_packet*);
// Stops successfully on a false visit. Cancellation is an error.
enum vp9_video_result ivf_read(FILE* file, enum ivf_codec codec, ivf_visit visit,
                               vp9_play_continue live, void* context, const char** detail);
classic_extract_fn ivf_classic;
enum vp9_video_result ivf_extract(FILE* file, bool av1, const struct vp9_packet_location* resume,
                                  uint64_t ordinal, vp9_play_packet packet,
                                  vp9_play_located_packet located, vp9_play_continue live,
                                  void* context, struct vp9_track_metadata* metadata);

#endif
