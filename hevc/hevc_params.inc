// Copy parsed values from the same translation unit as wuffs-hevc.c.
// Header parsing and derivation belong to Wuffs. No pointer into the
// decoder escapes, so concurrent slice workers only use frozen snapshots.
#include "hevc_params.h"
#include <stdbool.h>
#include <string.h>

static bool
hevc_params_parse(wuffs_hevc__header_decoder* dec, hevc_params* out,
                  const uint8_t* nal, size_t len) {
  if (!dec || !out || !nal || len < 2) return false;
  wuffs_base__status st = wuffs_hevc__header_decoder__read_nal(
      dec, wuffs_base__make_slice_u8((uint8_t*)nal, len));
  if (st.repr) return false;
  memset(out, 0, sizeof(*out));
  out->nal_type = wuffs_hevc__header_decoder__nal_unit_type(dec);
  out->temporal_id = wuffs_hevc__header_decoder__nuh_temporal_id_plus1(dec) - 1;
  out->layer_id = wuffs_hevc__header_decoder__nuh_layer_id(dec);
  out->vps_id = wuffs_hevc__header_decoder__vps_id(dec);
  out->sps_id = wuffs_hevc__header_decoder__sps_id(dec);
  out->pps_id = wuffs_hevc__header_decoder__pps_id(dec);
#define HEVC_FIELD(source, name) out->name = (source)->private_impl.f_##name
#define HEVC_ARRAY(source, name) memcpy(out->name, (source)->private_impl.f_##name, sizeof(out->name))
  if (out->nal_type > 34 || out->nal_type == 32) return true;
  if (out->sps_id > 15 || out->pps_id > 63) return false;
  // PPS may precede the SPS it names. Only publish IDs until bound.
  if (out->nal_type == 34 && !dec->private_data.f_pps[out->pps_id].private_impl.f_bound)
    return true;
  const wuffs_hevc__sequence_parameters* sps = &dec->private_data.f_sps[out->sps_id];
  if (!sps->private_impl.f_valid || sps->private_impl.f_separate) return false;
  HEVC_FIELD(sps, profile);
  HEVC_FIELD(sps, tier);
  HEVC_FIELD(sps, level);
  HEVC_FIELD(sps, sub_layers);
  HEVC_FIELD(sps, chroma);
  HEVC_FIELD(sps, luma_depth);
  HEVC_FIELD(sps, chroma_depth);
  HEVC_FIELD(sps, width);
  HEVC_FIELD(sps, height);
  HEVC_FIELD(sps, coded_width);
  HEVC_FIELD(sps, coded_height);
  HEVC_FIELD(sps, crop_left);
  HEVC_FIELD(sps, crop_top);
  HEVC_FIELD(sps, primaries);
  HEVC_FIELD(sps, transfer);
  HEVC_FIELD(sps, matrix);
  HEVC_FIELD(sps, full_range);
  HEVC_FIELD(sps, range_present);
  HEVC_FIELD(sps, sar_width);
  HEVC_FIELD(sps, sar_height);
  HEVC_FIELD(sps, num_units_in_tick);
  HEVC_FIELD(sps, time_scale);
  HEVC_FIELD(sps, chroma_sample_loc_type_top_field);
  HEVC_FIELD(sps, chroma_sample_loc_type_bottom_field);
  HEVC_FIELD(sps, field_seq);
  HEVC_FIELD(sps, frame_field_info);
  HEVC_FIELD(sps, poc_bits);
  HEVC_FIELD(sps, max_dec_pic_buffering);
  HEVC_FIELD(sps, max_num_reorder_pics);
  HEVC_FIELD(sps, max_latency_increase_plus1);
  HEVC_FIELD(sps, ctb_log2);
  HEVC_FIELD(sps, min_cb_log2);
  HEVC_FIELD(sps, min_tb_log2);
  HEVC_FIELD(sps, max_tb_log2);
  HEVC_FIELD(sps, max_transform_hierarchy_depth_inter);
  HEVC_FIELD(sps, max_transform_hierarchy_depth_intra);
  HEVC_FIELD(sps, amp_enabled);
  HEVC_FIELD(sps, sao_enabled);
  HEVC_FIELD(sps, strong_intra_smoothing_enabled);
  HEVC_FIELD(sps, pcm_enabled);
  HEVC_FIELD(sps, pcm_luma_depth);
  HEVC_FIELD(sps, pcm_chroma_depth);
  HEVC_FIELD(sps, pcm_min_log2);
  HEVC_FIELD(sps, pcm_max_log2);
  HEVC_FIELD(sps, pcm_loop_filter_disabled);
  HEVC_FIELD(sps, transform_skip_rotation_enabled);
  HEVC_FIELD(sps, transform_skip_context_enabled);
  HEVC_FIELD(sps, implicit_rdpcm_enabled);
  HEVC_FIELD(sps, explicit_rdpcm_enabled);
  HEVC_FIELD(sps, extended_precision_processing);
  HEVC_FIELD(sps, intra_smoothing_disabled);
  HEVC_FIELD(sps, high_precision_offsets_enabled);
  HEVC_FIELD(sps, persistent_rice_adaptation_enabled);
  HEVC_FIELD(sps, cabac_bypass_alignment_enabled);
  HEVC_FIELD(sps, scaling_list_enabled);
  const wuffs_hevc__picture_parameters* pps = &dec->private_data.f_pps[out->pps_id];
  if (out->scaling_list_enabled) {
    unsigned index = out->nal_type != 33 && pps->private_impl.f_scaling_present
                       ? 16 + out->pps_id : out->sps_id;
    const wuffs_hevc__scaling_matrices* m = &dec->private_data.f_bank[index];
    for (unsigned j = 0; j < 4; j++) {
      memcpy(out->scaling_dc[j], m->private_impl.f_scaling_dc[j], 6);
      for (unsigned k = 0; k < 6; k++) {
        memcpy(out->scaling_list[j][k], m->private_impl.f_scaling_list[j][k], j ? 64 : 16);
      }
    }
  } else {
    memset(out->scaling_dc, 16, sizeof(out->scaling_dc));
    memset(out->scaling_list, 16, sizeof(out->scaling_list));
  }
  if (out->nal_type == 33) return true;
  if (!pps->private_impl.f_valid) return false;
  HEVC_FIELD(pps, sign_data_hiding_enabled);
  HEVC_FIELD(pps, constrained_intra_pred);
  HEVC_FIELD(pps, transform_skip_enabled);
  HEVC_FIELD(pps, max_transform_skip_log2);
  HEVC_FIELD(pps, cu_qp_delta_enabled);
  HEVC_FIELD(pps, diff_cu_qp_delta_depth);
  HEVC_FIELD(pps, weighted_pred);
  HEVC_FIELD(pps, weighted_bipred);
  HEVC_FIELD(pps, transquant_bypass_enabled);
  HEVC_FIELD(pps, tiles_enabled);
  HEVC_FIELD(pps, wpp);
  HEVC_FIELD(pps, num_tile_columns);
  HEVC_FIELD(pps, num_tile_rows);
  HEVC_ARRAY(pps, column_width);
  HEVC_ARRAY(pps, row_height);
  HEVC_FIELD(pps, loop_filter_across_tiles_enabled);
  HEVC_FIELD(pps, log2_parallel_merge_level);
  HEVC_FIELD(pps, cross_component_prediction_enabled);
  HEVC_FIELD(pps, chroma_qp_offset_list_enabled);
  HEVC_FIELD(pps, diff_cu_chroma_qp_offset_depth);
  HEVC_FIELD(pps, chroma_qp_offset_list_len);
  HEVC_ARRAY(pps, cb_qp_offset_list);
  HEVC_ARRAY(pps, cr_qp_offset_list);
  HEVC_FIELD(pps, log2_sao_offset_scale_luma);
  HEVC_FIELD(pps, log2_sao_offset_scale_chroma);
  HEVC_FIELD(pps, pps_cb_qp_offset);
  HEVC_FIELD(pps, pps_cr_qp_offset);
  if (out->nal_type == 34) return true;
  out->first_slice = wuffs_hevc__header_decoder__first_slice_segment_in_pic_flag(dec);
  out->dependent_slice = wuffs_hevc__header_decoder__dependent_slice_segment_flag(dec);
  out->slice_address = wuffs_hevc__header_decoder__slice_segment_address(dec);
  out->slice_type = wuffs_hevc__header_decoder__slice_type(dec);
  const wuffs_hevc__segment_parameters* seg = &dec->private_data.f_seg[0];
  HEVC_FIELD(seg, no_output_of_prior_pics);
  HEVC_FIELD(seg, pic_output_flag);
  HEVC_FIELD(seg, poc_lsb);
  const wuffs_hevc__reference_set* rps = &seg->private_impl.f_st;
  HEVC_FIELD(rps, num_negative_pics);
  HEVC_FIELD(rps, num_positive_pics);
  HEVC_ARRAY(rps, delta_poc);
  HEVC_ARRAY(rps, used_by_curr_pic);
  HEVC_FIELD(seg, num_long_term_pics);
  HEVC_ARRAY(seg, poc_lsb_lt);
  HEVC_ARRAY(seg, used_by_curr_pic_lt);
  HEVC_ARRAY(seg, delta_poc_msb_present);
  HEVC_ARRAY(seg, delta_poc_msb_cycle_lt);
  HEVC_FIELD(seg, num_pic_total_curr);
  HEVC_FIELD(seg, temporal_mvp_enabled);
  HEVC_FIELD(seg, sao_luma);
  HEVC_FIELD(seg, sao_chroma);
  HEVC_ARRAY(seg, num_ref_idx_active);
  HEVC_ARRAY(seg, list_modification_flag);
  HEVC_FIELD(seg, mvd_l1_zero);
  HEVC_FIELD(seg, cabac_init_flag);
  HEVC_FIELD(seg, collocated_from_l0);
  HEVC_FIELD(seg, collocated_ref_idx);
  HEVC_FIELD(seg, luma_log2_weight_denom);
  HEVC_FIELD(seg, chroma_log2_weight_denom);
  for (unsigned l = 0; l < 2; l++) {
    memcpy(out->list_entry[l], seg->private_impl.f_list_entry[l], sizeof(out->list_entry[l]));
    for (unsigned i = 0; i < 15; i++) {
      memcpy(out->weight[l][i], seg->private_impl.f_weight[l][i], sizeof(out->weight[l][i]));
      memcpy(out->offset[l][i], seg->private_impl.f_offset[l][i], sizeof(out->offset[l][i]));
    }
  }
  HEVC_FIELD(seg, max_num_merge_cand);
  HEVC_FIELD(seg, slice_qp);
  HEVC_FIELD(seg, slice_cb_qp_offset);
  HEVC_FIELD(seg, slice_cr_qp_offset);
  HEVC_FIELD(seg, cu_chroma_qp_offset_enabled);
  HEVC_FIELD(seg, deblocking_filter_disabled);
  HEVC_FIELD(seg, beta_offset_div2);
  HEVC_FIELD(seg, tc_offset_div2);
  HEVC_FIELD(seg, loop_filter_across_slices_enabled);
  out->slice_data_bit_offset = wuffs_hevc__header_decoder__slice_data_bit_offset(dec);
  HEVC_FIELD(dec, slice_data_byte);
  HEVC_FIELD(dec, num_entry_points);
  if (out->num_entry_points > 4096) return false;
  memcpy(out->entry_offset, dec->private_data.f_entry_offset,
         out->num_entry_points * sizeof(out->entry_offset[0]));
#undef HEVC_FIELD
#undef HEVC_ARRAY
  return true;
}
