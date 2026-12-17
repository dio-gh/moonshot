#ifndef MOONSHOT_HDR_VIDEO_H
#define MOONSHOT_HDR_VIDEO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vp9play.h"

// HDR metadata glue between the decoders and containers and the Wuffs hdr
// package (hdr/metadata.wuffs). The rules are those of hdr.md section 2.

// The latest metadata a bitstream carried: SEI messages (H.264, later HEVC)
// or AV1 metadata OBUs. It persists until replaced.
struct hdr_latch {
  struct vp9_hdr_metadata metadata;
  bool has_transfer;
  uint32_t transfer;        // An alternative_transfer_characteristics SEI's.
  uint32_t av1_mdcv_seen;   // The AV1 frame_prefix counters last read.
  uint32_t av1_cll_seen;
};

// A copy of a latch, with the effective colour code points, keyed by the
// access unit (H.264 tag, AV1 timestamp), kept for the last HDR_SNAPSHOTS
// access units so each picture finds the state of its own access unit
// after reordering and queueing (hdr.md section 2.5). Access units whose
// pictures wait longer than that (more than the H.264 DPB and AV1 reference
// slots plus the frame threads) use the newest state.
#define HDR_SNAPSHOTS 256
struct hdr_snapshot {
  bool valid;
  uint64_t key;
  struct hdr_latch latch;
  uint32_t transfer, primaries, matrix, range;  // AV1 only.
};
struct hdr_snapshots {
  size_t next;
  struct hdr_snapshot slot[HDR_SNAPSHOTS];
};
struct hdr_snapshot* hdr_snapshot_store(struct hdr_snapshots* ring, uint64_t key,
                                        const struct hdr_latch* latch);
// The newest snapshot of key, or NULL when it has left the ring.
const struct hdr_snapshot* hdr_snapshot_find(const struct hdr_snapshots* ring, uint64_t key);

// Applies the metadata an access unit carried (each kind present replaces
// the latch's) and its alternative transfer.
void hdr_latch_merge(struct hdr_latch* latch, const struct hdr_latch* unit);

// One SEI RBSP (emulation prevention removed, NAL header skipped).
void hdr_latch_sei(struct hdr_latch* latch, const uint8_t* rbsp, size_t size);
// AV1 HDR_MDCV and HDR_CLL payloads (after metadata_type); either may be NULL.
void hdr_latch_av1(struct hdr_latch* latch, const uint8_t* mdcv24, const uint8_t* cll4);

// A container's description in canonical form. MP4: the first mastering
// box (mdcv or SmDm) and light box (clli or CoLL). Matroska, as FFmpeg's
// matroskadec: the primaries when all eight chromaticities are positive,
// the luminances when LuminanceMax exceeds a non-negative LuminanceMin, each
// on its own; MaxCLL/MaxFALL when either is nonzero.
void hdr_container_metadata(const struct hdr_container* container, struct vp9_hdr_metadata* out);

// Bitstream metadata replaces the container's, kind by kind (mastering
// display as a whole, light level), as FFmpeg's ff_frame_new_side_data does.
void hdr_effective_metadata(const struct vp9_hdr_metadata* bitstream,
                            const struct vp9_hdr_metadata* container, struct vp9_hdr_metadata* out);

// The effective colour code point of a kind: the bitstream's when H.273
// defines it (not 2, 3, reserved, or 0 for primaries and transfer), else
// the container's when defined, else 2. (H.264's alternative transfer SEI
// is applied by the caller.)
// Inline, like hdr_frame_converts, so that a unit linked without
// hdr-video.c (vp9sequence.c in the audio test harnesses) can use them.
enum { HDR_CODE_PRIMARIES, HDR_CODE_TRANSFER, HDR_CODE_MATRIX };
static inline bool hdr_code_defined(uint32_t kind, uint64_t code) {
  switch (kind) {
    case HDR_CODE_PRIMARIES: return code == 1 || (code >= 4 && code <= 12) || code == 22;
    case HDR_CODE_TRANSFER: return code == 1 || (code >= 4 && code <= 18);
    default: return code <= 1 || (code >= 4 && code <= 14);
  }
}
static inline uint32_t hdr_effective_code(uint32_t kind, uint32_t bitstream, uint64_t container) {
  if (hdr_code_defined(kind, bitstream)) return bitstream;
  // A container value of 0 means the container has none.
  return container && hdr_code_defined(kind, container) ? (uint32_t)container : 2;
}

// The display conversion of hdr.md section 3 (hdr/convert.wuffs) for a
// PQ, HLG and wide-gamut Y'CbCr or full-range GBR, 8 through 14 bits.
// hdr_frame_begin returns false when f takes the ordinary SDR path or
// setup fails. After a successful begin, any threads may convert rows.
// Call hdr_frame_end once after all such threads finish, even on failure.
struct hdr_frame {
  struct hdr_converter* converter;  // One reference held across all row jobs.
  const struct vp9_play_frame* f;
  uint32_t* out;
  uint32_t width, height; // Converted output extent. Defaults to native.
  bool hdr10;             // R10G10B10A2 PQ instead of tone-mapped BGRA8.
};
// Spaces 8 (FCC), 9 (YCgCo) and 10 (derived NCL) have no other converter.
static inline bool hdr_frame_converts(const struct vp9_play_frame* f) {
  bool hdr = f->transfer == 16 || f->transfer == 18;
  bool exact_only = f->color_space == 8 || f->color_space == 9 || f->color_space == 10;
  bool identity_ok = f->color_space != 7 || (f->layout == 2 && f->color_range == 1);
  return (hdr || f->primaries == 9 || exact_only) && identity_ok && f->depth >= 8 &&
         f->depth <= 14;
}
// Only BT.2020 sources have a direct HDR10 path. Unspecified primaries
// follow the same BT.2100 default as hdr_frame_begin.
static inline bool hdr_frame_can_output_pq(const struct vp9_play_frame* f) {
  return hdr_frame_converts(f) && (f->transfer == 16 || f->transfer == 18) &&
         (f->primaries == 9 || f->primaries == 2);
}
bool hdr_frame_begin(struct hdr_frame* h, const struct vp9_play_frame* f, uint32_t* out);
bool hdr_frame_rows(const struct hdr_frame* h, uint32_t first, uint32_t end);
void hdr_frame_end(struct hdr_frame* h);

#endif
