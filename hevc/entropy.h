// H.265 section 9.3. All raw reads are performed by Wuffs.
// Include after wuffs-hevc.c. A he_entropy belongs to one worker.
#ifndef MOONSHOT_HEVC_ENTROPY_H
#define MOONSHOT_HEVC_ENTROPY_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct he_entropy {
  wuffs_hevc__cabac_reader reader;
  wuffs_base__slice_u8 src;
} he_entropy;
enum {
  HE_CTX_SAO_MERGE_FLAG = 0,
  HE_CTX_SAO_TYPE_IDX = 1,
  HE_CTX_SPLIT_CU_FLAG = 2,
  HE_CTX_CU_TRANSQUANT_BYPASS_FLAG = 5,
  HE_CTX_CU_SKIP_FLAG = 6,
  HE_CTX_PRED_MODE_FLAG = 9,
  HE_CTX_PART_MODE = 10,
  HE_CTX_PREV_INTRA_LUMA_PRED_FLAG = 14,
  HE_CTX_INTRA_CHROMA_PRED_MODE = 15,
  HE_CTX_RQT_ROOT_CBF = 16,
  HE_CTX_MERGE_FLAG = 17,
  HE_CTX_MERGE_IDX = 18,
  HE_CTX_INTER_PRED_IDC = 19,
  HE_CTX_REF_IDX = 24,
  HE_CTX_MVP_FLAG = 26,
  HE_CTX_SPLIT_TRANSFORM_FLAG = 27,
  HE_CTX_CBF_LUMA = 30,
  HE_CTX_CBF_CB = 32,
  HE_CTX_ABS_MVD_GREATER0_FLAG = 37,
  HE_CTX_CU_QP_DELTA_ABS = 39,
  HE_CTX_TRANSFORM_SKIP_FLAG = 41,
  HE_CTX_LAST_SIG_COEFF_X_PREFIX = 43,
  HE_CTX_LAST_SIG_COEFF_Y_PREFIX = 61,
  HE_CTX_CODED_SUB_BLOCK_FLAG = 79,
  HE_CTX_SIG_COEFF_FLAG = 83,
  HE_CTX_COEFF_ABS_LEVEL_GREATER1_FLAG = 127,
  HE_CTX_COEFF_ABS_LEVEL_GREATER2_FLAG = 151,
  HE_CTX_EXPLICIT_RDPCM_FLAG = 157,
  HE_CTX_EXPLICIT_RDPCM_DIR_FLAG = 159,
  HE_CTX_CU_CHROMA_QP_OFFSET_FLAG = 161,
  HE_CTX_CU_CHROMA_QP_OFFSET_IDX = 162,
  HE_CTX_LOG2_RES_SCALE_ABS_PLUS1 = 163,
  HE_CTX_RES_SCALE_SIGN_FLAG = 171,
  HE_CTX_PALETTE_MODE_FLAG = 173,
  HE_CTX_TU_RESIDUAL_ACT_FLAG = 174,
  HE_CTX_PALETTE_RUN_PREFIX = 175,
  HE_CTX_COPY_ABOVE_PALETTE_INDICES_FLAG = 183,
  HE_CTX_PALETTE_TRANSPOSE_FLAG = 184,
  HE_CTX_CBF_CR = HE_CTX_CBF_CB,
  HE_CTX_ABS_MVD_GREATER1_FLAG = HE_CTX_ABS_MVD_GREATER0_FLAG + 1,
  HE_CTX_COUNT = 185
};

typedef struct he_contexts { uint8_t bytes[HE_CTX_COUNT + 4]; } he_contexts;

// offset and end are escaped byte positions including the two header bytes.
// offset is after alignment. end is exclusive. QP is SliceQpY.
// Slice type = 0 B, 1 P, 2 I. Restore prev after arithmetic init if supplied.
bool he_entropy_start(he_entropy* e, const uint8_t* nal, size_t nal_size,
                      size_t offset, size_t end, unsigned slice_type, int qp,
                      bool cabac_init_flag, const he_contexts* prev);
bool he_entropy_save(he_entropy* e, he_contexts* dst);
bool he_entropy_restore(he_entropy* e, const he_contexts* src);
// Call he_terminate for end_of_slice_segment_flag after each CTU.
// If it returns 1, call finish(e,true) to check alignment and trailing words.
// If it returns 0 at the subset boundary, call finish(e,false) to read
// end_of_subset_one_bit and check alignment at the exact byte boundary.
bool he_entropy_finish(he_entropy* e, bool slice_end);
unsigned he_bin(he_entropy* e, unsigned ctx);
unsigned he_bypass(he_entropy* e);
unsigned he_bypass_n(he_entropy* e, unsigned n);
unsigned he_terminate(he_entropy* e);
bool he_fail(he_entropy* e);
// Raw syntax values per 7.4.9. Part mode values 0..7 are
// 2Nx2N, 2NxN, Nx2N, NxN, 2NxnU, 2NxnD, nLx2N, nRx2N.
unsigned he_part_mode(he_entropy* e, bool intra, unsigned log2_cb,
                      unsigned min_cb_log2, bool amp);
unsigned he_intra_mode_idx(he_entropy* e);
unsigned he_intra_mode_rem(he_entropy* e);
unsigned he_chroma_mode(he_entropy* e); // 4 for derived
unsigned he_merge_idx(he_entropy* e, unsigned max_num_merge_cand);
unsigned he_inter_pred_idc(he_entropy* e, unsigned ct_depth, unsigned width, unsigned height);
unsigned he_ref_idx(he_entropy* e, unsigned num_active);
bool he_mvd(he_entropy* e, int32_t* dx, int32_t* dy);
int he_qp_delta(he_entropy* e);
unsigned he_chroma_qp_offset_idx(he_entropy* e, unsigned list_len);
int he_cross_scale(he_entropy* e, unsigned component); // 1 Cb, 2 Cr
// Call after pcm_flag = he_terminate(e) returns 1. Read luma then chroma.
bool he_pcm_align(he_entropy* e);
unsigned he_pcm_sample(he_entropy* e, unsigned n);
bool he_pcm_restart(he_entropy* e);
// enabled: 1 luma, 2 chroma. neighbors: 1 left, 2 up.
bool he_sao_read(he_entropy* e, unsigned enabled, unsigned neighbors, unsigned depth_y, unsigned depth_c);
unsigned he_sao_merge(he_entropy* e);
unsigned he_sao_kind(he_entropy* e, unsigned c);
unsigned he_sao_position(he_entropy* e, unsigned c);
int he_sao_offset(he_entropy* e, unsigned c, unsigned i);
#endif
