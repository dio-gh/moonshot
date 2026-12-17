// Private picture metadata. The host allocates a CTB-padded 4x4 grid and a
// separate grid with one record per CTU. Origins are relative to coded luma.
#ifndef MOONSHOT_HEVC_MAP_H
#define MOONSHOT_HEVC_MAP_H
#include <stdint.h>

typedef struct hevc_block {
  uint8_t depth, skip, intra, intra_mode;
  // Seven flags share one storage unit. The worker owning this CU is
  // their only writer. Finish all writes before publishing the CTU to
  // other workers. No filter or consumer may modify these fields.
  uint8_t pcm : 1, bypass : 1, cbf_y : 1;
  uint8_t pu_left : 1, pu_top : 1, tu_left : 1, tu_top : 1;
  int8_t qp;  // QpY before bit depth offset.
  int8_t ref_idx[2];  // -1 when unused.
  int16_t mv[2][2];  // list, x or y in quarter samples.
} hevc_block;

// Four map entries fit in each 64-byte cache line on supported targets.
// No serialized format or pixel arithmetic depends on bit-field order.
#if defined(__clang__) || defined(__GNUC__) || defined(_MSC_VER)
typedef char hevc_block_must_be_16_bytes[sizeof(hevc_block) == 16 ? 1 : -1];
#endif

typedef struct hevc_ctu {
  uint32_t slice, tile;  // Dependent segments share their slice ID.
  int64_t ref_poc[2][16];
  uint16_t ref_long[2];  // One bit per ref_idx.
  uint8_t db_disabled, across_slices, sao_kind[3], sao_pos[3];
  int8_t beta_div2, tc_div2, sao_offset[3][4];
} hevc_ctu;
#endif
