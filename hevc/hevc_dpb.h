// H.265 single-layer decoded picture storage, output order and reference lists.
#ifndef MOONSHOT_HEVC_DPB_H
#define MOONSHOT_HEVC_DPB_H

#include "hevc_internal.h"

// Valid until completion of the current picture. A retained motion map uses
// POC and long-term flags, never these borrowed pointers.
struct hevc_refs {
  const hevc_frame* list[2][15];
  uint8_t count[2];
  bool long_term[2][15];
  const hevc_frame* collocated;
  bool no_backward;
};

typedef struct {
  hevc_frame* frame;
  uint64_t latency;
  unsigned tid;
  bool output, reference, long_term, slnr, rasl, before_irap, before_stsa;
} hevc_dpb_slot;

typedef struct {
  int64_t key;
  bool lsb_only, used, long_term;
} hevc_dpb_key;

typedef struct hevc_dpb {
  // Storage managed by the host. A picture may be both queued and retained
  // for reference. Once popped, the host separately tracks client ownership.
  hevc_dpb_slot slot[16];
  unsigned size;
  hevc_frame* queue[64];
  unsigned queue_head, queue_size;
  // State local to the current coded video sequence.
  int64_t poc, last_output, irap_poc, prev_tid0, max_rasl, min_radl;
  int64_t prior_irap, prior_output;
  unsigned irap_type, poc_bits, sps, capacity, reorder;
  unsigned coded_width, coded_height, ctb_log2, chroma, y_depth, c_depth;
  uint64_t latency_limit;
  bool have_output, active, no_rasl, trailing;
  // First-slice state pinned for the entire picture.
  unsigned nal_type, tid, pps;
  bool pending, pic_output, no_prior, tmvp;
  hevc_dpb_key keys[15];
  unsigned neg, pos, lt;
  const hevc_frame* current[15];
  const hevc_frame* collocated;
  unsigned before, after, total;
} hevc_dpb;

// Initialize by zeroing. The host calls begin before reserving frame storage.
// On success with *skip true, ignore the entire access unit and omit end.
// Otherwise set frame->poc = d->poc and derive refs for each slice. On error
// abort the sequence and reset before resuming at another random access point.
const char* hevc_dpb_begin(hevc_dpb* d, const hevc_params* p, bool* skip);
const char* hevc_dpb_refs(hevc_dpb* d, const hevc_params* p, hevc_refs* refs);
const char* hevc_dpb_end(hevc_dpb* d, hevc_frame* frame);
void hevc_dpb_eos(hevc_dpb* d);
const char* hevc_dpb_drain(hevc_dpb* d);
hevc_frame* hevc_dpb_pop(hevc_dpb* d);
bool hevc_dpb_in_use(const hevc_dpb* d, const hevc_frame* frame);

#endif
