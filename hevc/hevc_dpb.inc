// H.265 (V11), single-layer output-order DPB. The Wuffs header decoder
// supplies bounded syntax. picture-order.wuffs handles POC and list
// arithmetic. This file associates those values with host frame lifetimes.
#include "hevc_dpb.h"
#include <string.h>

// Removal from the DPB and release of a queued output are independent.
// Only the host hands a popped frame to the application or recycles it.
bool hevc_dpb_in_use(const hevc_dpb* d, const hevc_frame* f) {
  for (unsigned i = 0; i < d->size; ++i) {
    if (d->slot[i].frame == f) return true;
  }
  for (unsigned i = 0; i < d->queue_size; ++i) {
    if (d->queue[(d->queue_head + i) % 64] == f) return true;
  }
  return false;
}

hevc_frame* hevc_dpb_pop(hevc_dpb* d) {
  if (!d->queue_size) return NULL;
  hevc_frame* f = d->queue[d->queue_head];
  d->queue_head = (d->queue_head + 1) % 64;
  --d->queue_size;
  return f;
}

void hevc_dpb_eos(hevc_dpb* d) {
  // The next IRAP determines whether to emit or discard delayed pictures.
  d->active = false;
}

// C.5.2.2 through C.5.2.4. Output pictures one at a time by smallest POC.
// A slot may be needed long after output, so occupancy and output count
// are separate. No clock or guessed frame rate participates here.
static const char* hevc_dpb_bump(hevc_dpb* d, bool need_room, bool drain) {
  for (;;) {
    unsigned first = 16, waiting = 0;
    bool due = drain || (need_room && d->size >= d->capacity);
    for (unsigned i = 0; i < d->size; ++i) {
      const hevc_dpb_slot* s = &d->slot[i];
      if (!s->output) continue;
      ++waiting;
      if (s->latency >= d->latency_limit) due = true;
      if (first == 16 || s->frame->poc < d->slot[first].frame->poc) first = i;
    }
    if (!due && waiting <= d->reorder) return NULL;
    if (!waiting) {
      return drain ? NULL : "HEVC DPB has no releasable picture";
    }
    hevc_dpb_slot* s = &d->slot[first];
    if (d->have_output && s->frame->poc <= d->last_output)
      return "HEVC pictures exceed reorder limit";
    if (d->queue_size >= 64) return "HEVC output queue full";
    d->queue[(d->queue_head + d->queue_size++) % 64] = s->frame;
    d->last_output = s->frame->poc;
    d->have_output = true;
    s->output = false;
    if (!s->reference) *s = d->slot[--d->size];
  }
}

const char* hevc_dpb_drain(hevc_dpb* d) {
  if (d->pending) return "HEVC unfinished picture at drain";
  const char* err = hevc_dpb_bump(d, false, true);
  if (err) return err;
  d->size = 0;
  d->active = false;
  return NULL;
}

// 8.3.2. A missing following reference does not participate in prediction.
// A missing current reference must never silently select another surface.
static const char* hevc_dpb_make_key(const hevc_dpb* d, const hevc_params* p,
                                     const wuffs_hevc__picture_order* calc,
                                     unsigned i, hevc_dpb_key* key) {
  key->long_term = i >= d->neg + d->pos;
  if (!key->long_term) {
    int32_t delta = p->delta_poc[i];
    int32_t prev = (i && i != d->neg) ? p->delta_poc[i - 1] : 0;
    if (i < d->neg ? delta >= prev : delta <= prev)
      return "HEVC unordered short-term picture set";
    key->key = d->poc + delta;
    key->lsb_only = false;
    key->used = p->used_by_curr_pic[i] != 0;
  } else {
    unsigned j = i - d->neg - d->pos;
    uint32_t lsb = p->poc_lsb_lt[j];
    if (lsb >= (1u << d->poc_bits)) return "HEVC invalid long-term POC";
    key->lsb_only = !p->delta_poc_msb_present[j];
    key->used = p->used_by_curr_pic_lt[j] != 0;
    key->key = key->lsb_only ? (int64_t)lsb
        : wuffs_hevc__picture_order__long_term(calc, (int32_t)d->poc, lsb,
                                               p->delta_poc_msb_cycle_lt[j]);
  }
  return NULL;
}

static bool hevc_dpb_equal(int64_t a, int64_t b, uint32_t mask, bool lsb_only) {
  return lsb_only ? (((uint32_t)a ^ (uint32_t)b) & mask) == 0 : a == b;
}

static const char* hevc_dpb_mark(hevc_dpb* d, const hevc_params* p,
                                 const wuffs_hevc__picture_order* calc) {
  unsigned n = d->neg + d->pos + d->lt;
  uint32_t mask = (1u << d->poc_bits) - 1;
  bool keep[16] = {false};
  bool promote[16] = {false};
  d->total = d->before = d->after = 0;
  for (unsigned i = 0; i < n; ++i) {
    hevc_dpb_key* key = &d->keys[i];
    const char* err = hevc_dpb_make_key(d, p, calc, i, key);
    if (err) return err;
    // Validate the five lists are disjoint before committing any change of
    // reference class. Thus an LT promotion cannot also appear as an ST.
    for (unsigned j = 0; j < i; ++j) {
      if (hevc_dpb_equal(key->key, d->keys[j].key, mask,
                         key->lsb_only || d->keys[j].lsb_only))
        return "HEVC overlapping picture sets";
    }
    unsigned found = 16;
    for (unsigned j = 0; j < d->size; ++j) {
      const hevc_dpb_slot* s = &d->slot[j];
      if (!s->reference || (!key->long_term && s->long_term)) continue;
      if (!hevc_dpb_equal(key->key, s->frame->poc, mask, key->lsb_only)) continue;
      if (found != 16) return "HEVC ambiguous long-term picture";
      found = j;
    }
    if (found == 16) {
      if (key->used) return "HEVC missing reference picture";
      continue;
    }
    const hevc_dpb_slot* s = &d->slot[found];
    int64_t poc = s->frame->poc;
    if (key->long_term && d->poc - poc >= (1 << 24))
      return "HEVC long-term picture too old";
    if ((d->nal_type == 2 || d->nal_type == 3) && s->tid >= d->tid)
      return "HEVC TSA reference violation";
    if ((d->nal_type < 6 || d->nal_type == 21) &&
        (s->before_irap || poc < d->irap_poc))
      return "HEVC reference crosses random access point";
    keep[found] = true;
    promote[found] = key->long_term;
    if (!key->used) continue;
    if (s->tid > d->tid ||
        (s->tid == d->tid && (s->slnr || s->before_stsa ||
                              d->nal_type == 4 || d->nal_type == 5)))
      return "HEVC temporal reference violation";
    if ((d->nal_type == 6 || d->nal_type == 7) && (s->before_irap || s->rasl))
      return "HEVC undecodable RADL reference";
    if (i < d->neg) ++d->before;
    else if (!key->long_term) ++d->after;
    d->current[d->total++] = s->frame;
  }
  if (p->num_pic_total_curr != d->total || (d->nal_type >= 16 && d->total))
    return "HEVC inconsistent reference count";
  // Stable compaction retains both reference pictures and pending outputs.
  unsigned size = 0;
  for (unsigned i = 0; i < d->size; ++i) {
    hevc_dpb_slot s = d->slot[i];
    if (s.frame->poc == d->poc) return "HEVC duplicate picture order count";
    if (!keep[i] && !s.output) continue;
    s.reference = keep[i];
    s.long_term = promote[i];
    if (d->nal_type >= 16) s.before_irap = true;
    if ((d->nal_type == 4 || d->nal_type == 5) && d->tid == s.tid)
      s.before_stsa = true;
    d->slot[size++] = s;
  }
  d->size = size;
  return NULL;
}

// 7.4.2.2, 8.1.3, 8.3.1. The previous temporal-zero anchor is independent
// of the DPB. It can already have been output and recycled.
static const char* hevc_dpb_start(hevc_dpb* d, const hevc_params* p, bool* skip) {
  unsigned t = p->nal_type;
  bool irap = t >= 16 && t <= 21;
  bool idr = t == 19 || t == 20;
  bool radl = t == 6 || t == 7;
  bool rasl = t == 8 || t == 9;
  bool restart = irap && (t != 21 || !d->active);
  if (d->pending || !p->first_slice || p->dependent_slice ||
      p->layer_id || (!irap && t > 9) || p->slice_type > 2 ||
      p->temporal_id > 6 || (irap && (p->temporal_id || p->slice_type != 2)) ||
      (!p->temporal_id && t >= 2 && t <= 5))
    return "HEVC invalid start of picture";
  if (!irap && !d->active) return "HEVC sequence requires IRAP";
  if (p->poc_bits < 4 || p->poc_bits > 16 ||
      !p->max_dec_pic_buffering || p->max_dec_pic_buffering > 16 ||
      p->max_num_reorder_pics >= p->max_dec_pic_buffering ||
      p->num_negative_pics > 15 || p->num_positive_pics > 15 ||
      p->num_long_term_pics > 15 ||
      p->num_negative_pics + p->num_positive_pics + p->num_long_term_pics >=
          p->max_dec_pic_buffering ||
      (idr && (p->poc_lsb || p->num_negative_pics || p->num_positive_pics ||
               p->num_long_term_pics)))
    return "HEVC invalid DPB parameters";
  // 7.4.2.4.2. A reused SPS id alone does not establish that references
  // have compatible planes, bit depths and collocated CTU geometry.
  if (!restart && (p->sps_id != d->sps || p->poc_bits != d->poc_bits ||
                   p->coded_width != d->coded_width || p->coded_height != d->coded_height ||
                   p->ctb_log2 != d->ctb_log2 || p->chroma != d->chroma ||
                   p->luma_depth != d->y_depth || p->chroma_depth != d->c_depth ||
                   p->max_dec_pic_buffering != d->capacity ||
                   p->max_num_reorder_pics != d->reorder))
    return "HEVC sequence settings changed without restart";
  if (restart) {
    if (t != 21 && !p->no_output_of_prior_pics) {
      const char* err = hevc_dpb_drain(d);
      if (err) return err;
    }
    d->size = 0;
    d->have_output = false;
    d->sps = p->sps_id;
    d->poc_bits = p->poc_bits;
    d->coded_width = p->coded_width;
    d->coded_height = p->coded_height;
    d->ctb_log2 = p->ctb_log2;
    d->chroma = p->chroma;
    d->y_depth = p->luma_depth;
    d->c_depth = p->chroma_depth;
    d->capacity = p->max_dec_pic_buffering;
    d->reorder = p->max_num_reorder_pics;
    d->latency_limit = p->max_latency_increase_plus1 ?
        (uint64_t)d->reorder + p->max_latency_increase_plus1 - 1 : UINT64_MAX;
  }
  wuffs_hevc__picture_order calc;
  if (wuffs_hevc__picture_order__initialize(&calc, sizeof(calc), WUFFS_VERSION, 0).repr)
    return "HEVC picture order initialization";
  wuffs_hevc__picture_order__configure(&calc, d->poc_bits);
  d->poc = wuffs_hevc__picture_order__unfold(&calc, (int32_t)d->prev_tid0,
                                            p->poc_lsb, restart);
  if (d->poc < INT32_MIN || d->poc > INT32_MAX)
    return "HEVC invalid picture order count";
  if (radl || rasl) {
    if (d->trailing || d->poc >= d->irap_poc ||
        (rasl && d->irap_type != 16 && d->irap_type != 21) ||
        (radl && (d->irap_type == 18 || d->irap_type == 20)))
      return "HEVC invalid leading picture";
    // 8.3.3.1 permits ignoring all suppressed RASLs. In particular these
    // never require invented pictures or destructively re-mark the DPB.
    if (rasl && d->no_rasl) {
      *skip = true;
      return NULL;
    }
    if ((rasl && d->poc <= d->prior_irap) || (radl && d->poc <= d->prior_output))
      return "HEVC leading picture precedes random access boundary";
    if (rasl && d->poc > d->max_rasl) d->max_rasl = d->poc;
    if (radl && d->poc < d->min_radl) d->min_radl = d->poc;
    if (d->max_rasl >= d->min_radl) return "HEVC invalid leading picture order";
  } else if (!restart && d->poc <= d->irap_poc) {
    return "HEVC invalid trailing picture order";
  }
  d->nal_type = t;
  d->tid = p->temporal_id;
  d->pps = p->pps_id;
  d->pic_output = p->pic_output_flag != 0;
  d->no_prior = p->no_output_of_prior_pics != 0;
  d->tmvp = p->temporal_mvp_enabled != 0;
  d->collocated = NULL;
  d->neg = p->num_negative_pics;
  d->pos = p->num_positive_pics;
  d->lt = p->num_long_term_pics;
  const char* err = hevc_dpb_mark(d, p, &calc);
  if (err) return err;
  if (irap) {
    d->prior_irap = restart ? INT64_MIN : d->irap_poc;
    d->prior_output = d->have_output ? d->last_output : INT64_MIN;
    for (unsigned i = 0; i < d->size; ++i) {
      if (d->slot[i].output && d->slot[i].frame->poc > d->prior_output)
        d->prior_output = d->slot[i].frame->poc;
    }
    if (d->prior_output >= d->poc)
      return "HEVC invalid IRAP order";
    d->active = true;
    d->no_rasl = restart;
    d->trailing = false;
    d->irap_type = t;
    d->irap_poc = d->poc;
    d->max_rasl = INT64_MIN;
    d->min_radl = INT64_MAX;
  } else if (!radl && !rasl) {
    d->trailing = true;
  }
  if (!d->tid && (irap || t == 1)) d->prev_tid0 = d->poc;
  d->pending = true;
  return hevc_dpb_bump(d, true, false);
}

const char* hevc_dpb_begin(hevc_dpb* d, const hevc_params* p, bool* skip) {
  // Stage all changes locally so a failed RPS or a full queue cannot
  // publish earlier pictures twice on retry.
  hevc_dpb temp = *d;
  *skip = false;
  const char* err = hevc_dpb_start(&temp, p, skip);
  if (!err) *d = temp;
  return err;
}

// 7.4.7.1 and 8.3.4-5. A new independent slice can change its lists,
// weights and slice type, but cannot change the picture-level RPS.
const char* hevc_dpb_refs(hevc_dpb* d, const hevc_params* p, hevc_refs* refs) {
  memset(refs, 0, sizeof(*refs));
  if (!d->pending || p->layer_id || d->nal_type != p->nal_type ||
      d->tid != p->temporal_id || d->pps != p->pps_id || d->sps != p->sps_id ||
      d->poc_bits != p->poc_bits || d->pic_output != !!p->pic_output_flag ||
      d->no_prior != !!p->no_output_of_prior_pics ||
      d->tmvp != !!p->temporal_mvp_enabled ||
      ((uint32_t)d->poc & ((1u << d->poc_bits) - 1)) != p->poc_lsb ||
      p->num_negative_pics != d->neg || p->num_positive_pics != d->pos ||
      p->num_long_term_pics != d->lt || p->num_pic_total_curr != d->total ||
      p->slice_type > 2)
    return "HEVC slice disagrees with picture";
  wuffs_hevc__picture_order calc;
  if (wuffs_hevc__picture_order__initialize(&calc, sizeof(calc), WUFFS_VERSION, 0).repr)
    return "HEVC picture order initialization";
  wuffs_hevc__picture_order__configure(&calc, d->poc_bits);
  for (unsigned i = 0; i < d->neg + d->pos + d->lt; ++i) {
    hevc_dpb_key k;
    const char* err = hevc_dpb_make_key(d, p, &calc, i, &k);
    if (err || k.key != d->keys[i].key || k.lsb_only != d->keys[i].lsb_only ||
        k.used != d->keys[i].used) return "HEVC inconsistent picture sets";
  }
  refs->no_backward = true;
  if (p->slice_type == 2) return NULL;
  if (!d->total) return "HEVC empty inter reference list";
  for (unsigned l = 0; l < 2 - p->slice_type; ++l) {
    unsigned count = p->num_ref_idx_active[l];
    if (!count || count > 15) return "HEVC invalid list size";
    refs->count[l] = (uint8_t)count;
    for (unsigned j = 0; j < count; ++j) {
      unsigned idx = j;
      if (p->list_modification_flag[l]) {
        idx = p->list_entry[l][j];
        if (idx >= d->total) return "HEVC list entry out of bounds";
      }
      unsigned k = wuffs_hevc__picture_order__index(&calc, d->before, d->after,
                                                   d->total, l != 0, idx);
      if (k >= d->total) return "HEVC invalid list index";
      refs->list[l][j] = d->current[k];
      refs->long_term[l][j] = k >= d->before + d->after;
      if (d->current[k]->poc > d->poc) refs->no_backward = false;
    }
  }
  if (d->tmvp) {
    unsigned l = !p->slice_type && !p->collocated_from_l0;
    if (p->collocated_ref_idx >= refs->count[l])
      return "HEVC invalid collocated reference";
    refs->collocated = refs->list[l][p->collocated_ref_idx];
    if (d->collocated && d->collocated != refs->collocated)
      return "HEVC inconsistent collocated picture";
    d->collocated = refs->collocated;
  }
  return NULL;
}

const char* hevc_dpb_end(hevc_dpb* d, hevc_frame* f) {
  if (!d->pending || d->size >= d->capacity || d->size >= 16 ||
      !f || f->poc != d->poc || hevc_dpb_in_use(d, f))
    return "HEVC invalid picture storage";
  hevc_dpb temp = *d;
  if (temp.pic_output) {
    if (temp.have_output && temp.poc <= temp.last_output)
      return "HEVC nonmonotone output POC";
    for (unsigned i = 0; i < temp.size; ++i) {
      hevc_dpb_slot* s = &temp.slot[i];
      if (s->output && s->frame->poc > temp.poc) ++s->latency;
    }
  }
  // C.3.4. Even an SLNR can be predicted from by a higher temporal layer.
  hevc_dpb_slot* s = &temp.slot[temp.size++];
  memset(s, 0, sizeof(*s));
  s->frame = f;
  s->output = temp.pic_output;
  s->reference = true;
  s->tid = temp.tid;
  s->slnr = temp.nal_type < 10 && !(temp.nal_type & 1);
  s->rasl = temp.nal_type == 8 || temp.nal_type == 9;
  temp.pending = false;
  const char* err = hevc_dpb_bump(&temp, false, false);
  if (!err) *d = temp;
  return err;
}
