#ifndef MOONSHOT_AV2_CARRIER_H
#define MOONSHOT_AV2_CARRIER_H

#include "vp9play.h"

enum av2_carrier_kind {
  AV2_NONE, AV2_ISO, AV2_MKV, AV2_IVF, AV2_OBU, AV2_LE32,
};

struct av2_event {
  uint64_t pos;                    // On-disk sample position.
  int64_t pts, limit;              // Presentation interval in nanoseconds.
  uint32_t anchor, decode_ordinal; // Presentation index of reset, coded index.
  bool sync;
};

// Annex F. Set 16 means no selection at that scope. A selected
// global point and local point are intersected inside each XLayer.
struct av2_point {
  uint32_t global_set, global_index, local_set, local_index;
};

// Immutable after publication. An index borrows no FILE* or caller buffers.
// Each selected texture in a temporal unit represents one presentation
// event. Decode all packets from rows[rows[i].anchor].decode_ordinal.
struct av2_carrier {
  const struct av2_event* rows;      // Sorted by presentation time.
  const uint32_t* display_ordinal;    // Coded rank -> unfiltered presentation rank.
  uint32_t units;                    // Packet count, including other layers.
  uint32_t view, views;              // One-based selected texture and total.
  uint32_t xlayer, mlayer, view_type, view_id;
  bool layered;
  bool primary;                      // Direct ISO children apply to this layer.
  struct av2_point point;
  uint32_t count, width, height;    // Nominal bounds from container/sequence.
  uint32_t max_width, max_height;   // First coded sequence maximum.
  uint32_t primaries, transfer, matrix, full_range;
  uint32_t sar_num, sar_den;
  int32_t display[9];
  uint64_t track;                    // ISO track ID or Matroska TrackNumber.
  size_t packet_bytes;              // Upper bound after reconstruction.
  enum av2_carrier_kind kind;
  bool assumed_rate;                // Untimed raw (30 Hz), or bundled IVF cadence.
  bool reordered;
  char name[128];
};
struct av2_carrier_reader;

// Probe raw/IVF only, leaving the original file position untouched.
enum av2_carrier_kind av2_carrier_probe(FILE* file);
enum vp9_video_result av2_carrier_open(FILE* file, enum av2_carrier_kind kind,
    uint64_t track, struct av2_carrier** out, vp9_play_continue live, void* context,
    const char** detail);
void av2_carrier_free(struct av2_carrier* index);
bool av2_carrier_same_file(FILE* file, const struct av2_carrier* index);

// Required at each ISO output, before presentation or cache publication.
// The decoder's selected texture and its presentation rank must describe
// the same output. Reject conflicting bitstream declarations first. The
// caller receives CICP primaries, transfer, matrix and full-range in out.
// Other carriers do not use ISO colour precedence and leave out unchanged.
bool av2_carrier_colour(const struct av2_carrier* index, uint32_t presentation_rank,
                        uint32_t packed_colour, uint32_t layer_tag, uint32_t out[4]);

// Resolve the queued picture's sample aspect, in place. Supply 0/0
// if the coded stream provides no ratio. Reject inconsistent metadata.
bool av2_carrier_aspect(const struct av2_carrier* index, uint32_t presentation_rank,
                        uint32_t* num, uint32_t* den);

// Allocate a private, forward-only reader at a closed reset. Call read
// for each consecutive coded rank. The output TU is borrowed until the next
// read or reader close. Each reader needs its own independent FILE* and
// must be closed before its file and shared index are released.
enum vp9_video_result av2_carrier_begin(FILE* file, const struct av2_carrier* index,
    uint32_t first_decode, struct av2_carrier_reader** out, const char** detail);
enum vp9_video_result av2_carrier_read(struct av2_carrier_reader* reader,
    uint32_t decode, const uint8_t** bytes, size_t* size, vp9_play_continue live,
    void* context, const char** detail);
void av2_carrier_end(struct av2_carrier_reader* reader);

#endif
