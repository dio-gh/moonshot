// Host-only adapters to HEVC syntax decoding. The generated decoder never
// retains a pointer across calls. All coordinates here are escaped offsets.
#include "entropy.h"

#define HE_READ(method) wuffs_hevc__cabac_reader__##method(&e->reader, e->src)
#define HE_SYNTAX(method, ...) wuffs_hevc__cabac_reader__##method(&e->reader, e->src, __VA_ARGS__)

static bool
he_ok(wuffs_base__status status) {
  return wuffs_base__status__is_ok(&status);
}

bool
he_entropy_start(he_entropy* e, const uint8_t* nal, size_t nal_size,
                 size_t offset, size_t end, unsigned slice_type, int qp,
                 bool cabac_init_flag, const he_contexts* prev) {
  if (!e || !nal || offset < 2 || offset >= end || end > nal_size) return false;
  e->src = wuffs_base__make_slice_u8((uint8_t*)nal, end);
  wuffs_base__slice_u8 snapshot = wuffs_base__make_slice_u8(
      prev ? (uint8_t*)prev->bytes : NULL, prev ? sizeof prev->bytes : 0);
  return he_ok(wuffs_hevc__cabac_reader__initialize(
             &e->reader, sizeof e->reader, WUFFS_VERSION, 0)) &&
         he_ok(HE_SYNTAX(start_entry, offset, slice_type, qp, cabac_init_flag, snapshot));
}

bool
he_entropy_save(he_entropy* e, he_contexts* dst) {
  return e && dst && he_ok(wuffs_hevc__cabac_reader__save_models(
      &e->reader, wuffs_base__make_slice_u8(dst->bytes, sizeof dst->bytes)));
}

bool
he_entropy_restore(he_entropy* e, const he_contexts* src) {
  return e && src && he_ok(wuffs_hevc__cabac_reader__restore_models(
      &e->reader, wuffs_base__make_slice_u8((uint8_t*)src->bytes, sizeof src->bytes)));
}

bool
he_entropy_finish(he_entropy* e, bool slice_end) {
  return e && he_ok(HE_SYNTAX(finish_entry, slice_end));
}

unsigned he_bin(he_entropy* e, unsigned ctx) { return HE_SYNTAX(bin, ctx); }
unsigned he_bypass(he_entropy* e) { return HE_READ(bypass); }
unsigned he_bypass_n(he_entropy* e, unsigned n) { return HE_SYNTAX(bypass_n, n); }
unsigned he_terminate(he_entropy* e) { return HE_READ(terminate); }
bool he_fail(he_entropy* e) { return wuffs_hevc__cabac_reader__failed(&e->reader) != 0; }

unsigned
he_part_mode(he_entropy* e, bool intra, unsigned log2_cb,
             unsigned min_cb_log2, bool amp) {
  return HE_SYNTAX(part_mode, intra, log2_cb, min_cb_log2, amp);
}

unsigned he_intra_mode_idx(he_entropy* e) { return HE_READ(mpm_idx); }
unsigned he_intra_mode_rem(he_entropy* e) { return HE_SYNTAX(bypass_n, 5); }
unsigned he_chroma_mode(he_entropy* e) { return HE_READ(chroma_mode); }
unsigned he_merge_idx(he_entropy* e, unsigned max_num_merge_cand) {
  return HE_SYNTAX(list_index, max_num_merge_cand, 1);
}
unsigned he_inter_pred_idc(he_entropy* e, unsigned ct_depth, unsigned width, unsigned height) {
  return HE_SYNTAX(inter_pred_idc, ct_depth, width, height);
}
unsigned he_ref_idx(he_entropy* e, unsigned num_active) {
  return HE_SYNTAX(list_index, num_active, 0);
}
bool he_mvd(he_entropy* e, int32_t* dx, int32_t* dy) {
  if (!dx || !dy || !he_ok(HE_READ(read_mvd))) return false;
  *dx = wuffs_hevc__cabac_reader__mvd_component(&e->reader, 0);
  *dy = wuffs_hevc__cabac_reader__mvd_component(&e->reader, 1);
  return true;
}
int he_qp_delta(he_entropy* e) { return HE_READ(qp_delta); }
unsigned he_chroma_qp_offset_idx(he_entropy* e, unsigned list_len) {
  return HE_SYNTAX(chroma_qp_offset_idx, list_len);
}
int he_cross_scale(he_entropy* e, unsigned component) {
  return HE_SYNTAX(cross_scale, component);
}

bool he_pcm_align(he_entropy* e) { return he_ok(HE_READ(align_pcm)); }
unsigned he_pcm_sample(he_entropy* e, unsigned n) { return HE_SYNTAX(pcm_sample, n); }
bool he_pcm_restart(he_entropy* e) { return he_ok(HE_READ(restart_pcm)); }
bool he_sao_read(he_entropy* e, unsigned enabled, unsigned neighbors, unsigned depth_y, unsigned depth_c) {
  return he_ok(HE_SYNTAX(read_ctu_sao, enabled, neighbors, depth_y, depth_c));
}
unsigned he_sao_merge(he_entropy* e) { return wuffs_hevc__cabac_reader__sao_merge_direction(&e->reader); }
unsigned he_sao_kind(he_entropy* e, unsigned c) { return wuffs_hevc__cabac_reader__sao_kind(&e->reader, c); }
unsigned he_sao_position(he_entropy* e, unsigned c) { return wuffs_hevc__cabac_reader__sao_position(&e->reader, c); }
int he_sao_offset(he_entropy* e, unsigned c, unsigned i) {
  return wuffs_hevc__cabac_reader__sao_offset(&e->reader, c, i);
}

#undef HE_SYNTAX
#undef HE_READ
