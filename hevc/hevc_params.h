// Active H.265 parameter snapshot. One independent copy per in-flight slice.
// Scalar depths and logarithms are actual values (not syntax minus offsets).
#ifndef MOONSHOT_HEVC_PARAMS_H
#define MOONSHOT_HEVC_PARAMS_H
#include <stdint.h>

typedef struct hevc_params {
  uint32_t nal_type, temporal_id, layer_id;
  uint32_t vps_id, sps_id, pps_id, profile, tier, level, sub_layers;
  uint32_t chroma, luma_depth, chroma_depth; // chroma_format_idc
  uint32_t width, height, coded_width, coded_height, crop_left, crop_top; // luma pixels
  uint32_t primaries, transfer, matrix, full_range, range_present;
  uint32_t sar_width, sar_height, num_units_in_tick, time_scale;
  uint32_t chroma_sample_loc_type_top_field, chroma_sample_loc_type_bottom_field;
  uint32_t field_seq, frame_field_info;
  uint32_t poc_bits, max_dec_pic_buffering, max_num_reorder_pics, max_latency_increase_plus1;
  uint32_t ctb_log2, min_cb_log2, min_tb_log2, max_tb_log2;
  uint32_t max_transform_hierarchy_depth_inter, max_transform_hierarchy_depth_intra;
  uint32_t amp_enabled, sao_enabled, strong_intra_smoothing_enabled;
  uint32_t pcm_enabled, pcm_luma_depth, pcm_chroma_depth, pcm_min_log2, pcm_max_log2;
  uint32_t pcm_loop_filter_disabled;
  uint32_t transform_skip_rotation_enabled, transform_skip_context_enabled;
  uint32_t implicit_rdpcm_enabled, explicit_rdpcm_enabled, extended_precision_processing;
  uint32_t intra_smoothing_disabled, high_precision_offsets_enabled;
  uint32_t persistent_rice_adaptation_enabled, cabac_bypass_alignment_enabled;
  uint32_t scaling_list_enabled;
  // [log2(size)-2][(intra ? 0 : 3) + component][raster index, 4x4 or 8x8].
  // For 16/32, expand each entry 2x/4x horizontally and vertically. DC separate.
  uint8_t scaling_list[4][6][64], scaling_dc[4][6];

  uint32_t sign_data_hiding_enabled, constrained_intra_pred, transform_skip_enabled;
  uint32_t max_transform_skip_log2, cu_qp_delta_enabled, diff_cu_qp_delta_depth;
  uint32_t weighted_pred, weighted_bipred, transquant_bypass_enabled;
  uint32_t tiles_enabled, wpp, num_tile_columns, num_tile_rows;
  uint32_t column_width[20], row_height[22]; // CTUs, includes final column and row
  uint32_t loop_filter_across_tiles_enabled, log2_parallel_merge_level;
  uint32_t cross_component_prediction_enabled, chroma_qp_offset_list_enabled;
  uint32_t diff_cu_chroma_qp_offset_depth, chroma_qp_offset_list_len;
  int32_t cb_qp_offset_list[6], cr_qp_offset_list[6];
  uint32_t log2_sao_offset_scale_luma, log2_sao_offset_scale_chroma;
  int32_t pps_cb_qp_offset, pps_cr_qp_offset;

  uint32_t first_slice, dependent_slice, slice_address, slice_type;
  uint32_t no_output_of_prior_pics, pic_output_flag, poc_lsb;
  uint32_t num_negative_pics, num_positive_pics, num_long_term_pics;
  int32_t delta_poc[16]; // negative first, then positive
  uint32_t used_by_curr_pic[16];
  uint32_t poc_lsb_lt[16], used_by_curr_pic_lt[16];
  uint32_t delta_poc_msb_present[16], delta_poc_msb_cycle_lt[16]; // accumulated
  uint32_t num_pic_total_curr;
  uint32_t temporal_mvp_enabled, sao_luma, sao_chroma;
  uint32_t num_ref_idx_active[2], list_modification_flag[2], list_entry[2][15];
  uint32_t mvd_l1_zero, cabac_init_flag, collocated_from_l0, collocated_ref_idx;
  uint32_t luma_log2_weight_denom, chroma_log2_weight_denom;
  int32_t weight[2][15][3], offset[2][15][3]; // component Y/Cb/Cr, offsets scaled to sample depth
  uint32_t max_num_merge_cand;
  int32_t slice_qp, slice_cb_qp_offset, slice_cr_qp_offset;
  uint32_t cu_chroma_qp_offset_enabled, deblocking_filter_disabled;
  int32_t beta_offset_div2, tc_offset_div2;
  uint32_t loop_filter_across_slices_enabled;
  uint64_t slice_data_bit_offset; // RBSP bits before byte_alignment()
  uint32_t slice_data_byte; // byte offset from start of escaped NAL including 2 header bytes
  uint32_t num_entry_points, entry_offset[4096]; // cumulative escaped bytes from slice_data_byte
} hevc_params;

#endif
