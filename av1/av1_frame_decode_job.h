#ifndef MOONSHOT_AV1_FRAME_DECODE_JOB_H
#define MOONSHOT_AV1_FRAME_DECODE_JOB_H

#include "av1_frame_frontier.h"
#include "wuffs-av1.c"

// FrameIsIntra is true for both KEY and INTRA_ONLY. Only an actual KEY
// may acquire key semantics on display or be counted as a coded key.
enum {
  FRAME_KEY = 0,
  FRAME_INTER = 1,
  FRAME_INTRA_ONLY = 2,
  FRAME_SWITCH = 3,
  FRAME_SHOW_EXISTING = 4,
};

static inline bool av1_coded_intra(uint32_t type) {
  return type == FRAME_KEY || type == FRAME_INTRA_ONLY;
}

static inline bool av1_coded_inter(uint32_t type) {
  return type == FRAME_INTER || type == FRAME_SWITCH;
}

typedef struct {
  uint64_t pixel_offset;
  uint64_t motion_offset;
  uint32_t saved_altref_hint;
  wuffs_base__slice_u8 entropy;
} av1_frame_decode_reference;

typedef struct {
  const av1_frame_event* event;
  wuffs_av1__frame_prefix* snapshot;
  wuffs_base__slice_u8 input;
  wuffs_base__slice_u8 dst;
  wuffs_base__slice_u8 motion;
  wuffs_base__slice_u8 entropy;
} av1_frame_decode_job;

// For KEY and INTRA_ONLY, input contains the sequence and complete intra
// OBUs. INTER and SWITCH retain the original packet and header offsets.
// The job owns the snapshot, its three outputs and the supplied workspace.
// Bank addresses and the reference cells selected by event stay immutable.
// An output may occupy a different, exclusively owned cell of its bank.
const char* av1_frame_decode_job_workbuf_len(av1_frame_decode_job* job, uint64_t* size);
const char* av1_frame_decode_job_bind(
    av1_frame_decode_job* job, const av1_frame_decode_reference surfaces[AV1_FRAME_SURFACES]);
const char* av1_frame_decode_job_run(
    av1_frame_decode_job* job, wuffs_base__slice_u8 work,
    wuffs_base__slice_u8 pixels, wuffs_base__slice_u8 motion,
    const av1_frame_decode_reference surfaces[AV1_FRAME_SURFACES]);

#endif
