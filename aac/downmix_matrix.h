// The stereo downmix of FFmpeg 9.0.1's libswresample with an integer
// internal format, as `aresample=48000:internal_sample_fmt=s16p` with
// `-ac 2` performs it, expressed as the Q15 matrix that the Wuffs AAC
// downmixer (downmix.wuffs) applies.
//
// FFmpeg derives the matrix in floating point (libswresample/rematrix.c):
// swr_build_matrix2 builds it from the input channel layout with the
// default center and surround mix levels, -3 dB stored as the float
// M_SQRT1_2, and an LFE mix level of 0, then divides it by its largest row
// sum of magnitudes when that exceeds 1, as for any integer output format.
// swri_rematrix_init quantizes each row to Q15 with error feedback (the
// "native" matrix) and, separately, each coefficient on its own
// ("matrix32"). swri_rematrix then mixes in one of four ways, each with the
// rounding of downmix.wuffs: 5.1 and 7.1 inputs take mix6to2 and mix8to2,
// which use the native matrix but give the right output the left output's
// center and LFE weights; otherwise an output with one or two nonzero
// coefficients uses the native matrix (copying when its single weight is
// exactly 1), and one with three or more uses matrix32. This header repeats
// that double and float arithmetic step for step, so its integers equal
// FFmpeg's. Wuffs has no floating point, so this part stays in C.
//
// When the input layout is unspecified, FFmpeg assumes its default layout
// for the channel count (av_channel_layout_default). It refuses layouts
// that sane_layout rejects, unspecified counts without a default, and 64
// channels, so these have no matrix here either.
//
// Two FFmpeg details are not reproduced, as they cannot change the matrix
// that FFmpeg's AAC decoder and the stereo output lead to: Dolby matrix
// encodings, which need downmix side data that the AAC decoder does not
// export, and output layouts other than stereo.
#ifndef MOONSHOT_AAC_DOWNMIX_MATRIX_H
#define MOONSHOT_AAC_DOWNMIX_MATRIX_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { AAC_DOWNMIX_MAX_INPUTS = 64 };

// M_SQRT1_2 as libavutil/mathematics.h defines it.
#define AAC_DOWNMIX_SQRT1_2 0.70710678118654752440

struct aac_downmix_matrix {
  unsigned inputs;
  // The input channel layout as FFmpeg's AVChannel mask: the decoder's, or
  // FFmpeg's default layout when the decoder leaves it unspecified.
  uint64_t layout;
  // A stereo input, which FFmpeg passes through unchanged.
  bool identity;
  // Where FFmpeg's sum for an output can leave the 16-bit range, because
  // its quantized coefficients add up to more than 1.0 in magnitude: there
  // FFmpeg wraps on its unsaturated paths, and the Wuffs downmixer
  // saturates.
  bool may_wrap;
  // Q15 weights per output (left, right) and input channel.
  int32_t coefficient[2][AAC_DOWNMIX_MAX_INPUTS];
};

// AVChannel numbers (libavutil/channel_layout.h).
enum {
  AAC_DOWNMIX_FL = 0,
  AAC_DOWNMIX_FR = 1,
  AAC_DOWNMIX_FC = 2,
  AAC_DOWNMIX_LFE = 3,
  AAC_DOWNMIX_BL = 4,
  AAC_DOWNMIX_BR = 5,
  AAC_DOWNMIX_FLC = 6,
  AAC_DOWNMIX_FRC = 7,
  AAC_DOWNMIX_BC = 8,
  AAC_DOWNMIX_SL = 9,
  AAC_DOWNMIX_SR = 10,
  AAC_DOWNMIX_TFL = 12,
  AAC_DOWNMIX_TFR = 14,
  // rematrix.c's NUM_NAMED_CHANNELS: build_matrix mixes only these.
  AAC_DOWNMIX_NAMED = 18,
  AAC_DOWNMIX_DL = 29,
  AAC_DOWNMIX_DR = 30,
};

#define AAC_DOWNMIX_BIT(channel) ((uint64_t)1 << (channel))
#define AAC_DOWNMIX_STEREO (AAC_DOWNMIX_BIT(AAC_DOWNMIX_FL) | AAC_DOWNMIX_BIT(AAC_DOWNMIX_FR))
#define AAC_DOWNMIX_SURROUND (AAC_DOWNMIX_STEREO | AAC_DOWNMIX_BIT(AAC_DOWNMIX_FC))
#define AAC_DOWNMIX_5POINT1_BACK UINT64_C(0x3F)
#define AAC_DOWNMIX_5POINT1 UINT64_C(0x60F)
#define AAC_DOWNMIX_7POINT1 UINT64_C(0x63F)
#define AAC_DOWNMIX_7POINT1_WIDE_BACK UINT64_C(0xFF)
#define AAC_DOWNMIX_9POINT1POINT6 UINT64_C(0x300002D6FF)
// 9.1.6 with BC, LFE2, TFC, TC, TBC, BFC, BFL and BFR.
#define AAC_DOWNMIX_22POINT2 \
  (AAC_DOWNMIX_9POINT1POINT6 | UINT64_C(0x100) | UINT64_C(0x800000000) | UINT64_C(0x2000) | \
   UINT64_C(0x800) | UINT64_C(0x10000) | UINT64_C(0x1C000000000))

static inline unsigned aac_downmix_popcount(uint64_t mask) {
  unsigned n = 0;
  for (; mask; mask &= mask - 1) ++n;
  return n;
}

// FFmpeg's av_channel_layout_default: the first layout of its table with
// the given channel count, or 0 when it has none.
static inline uint64_t aac_downmix_default_layout(unsigned channels) {
  switch (channels) {
    case 1: return UINT64_C(0x4);          // mono
    case 2: return AAC_DOWNMIX_STEREO;     // stereo
    case 3: return UINT64_C(0xB);          // 2.1
    case 4: return UINT64_C(0x107);        // 4.0
    case 5: return UINT64_C(0x37);         // 5.0
    case 6: return AAC_DOWNMIX_5POINT1_BACK;  // 5.1
    case 7: return UINT64_C(0x70F);        // 6.1
    case 8: return AAC_DOWNMIX_7POINT1;    // 7.1
    case 10: return UINT64_C(0x2D60F);     // 5.1.4
    case 12: return UINT64_C(0x2D63F);     // 7.1.4
    case 14: return UINT64_C(0x2D6FF);     // 9.1.4
    case 16: return AAC_DOWNMIX_9POINT1POINT6;  // 9.1.6
    case 24: return AAC_DOWNMIX_22POINT2;  // 22.2
  }
  return 0;
}

// rematrix.c's even(): a pair is symmetric when both or neither are present.
static inline bool aac_downmix_pair(uint64_t layout, unsigned left, unsigned right) {
  uint64_t pair = layout & (AAC_DOWNMIX_BIT(left) | AAC_DOWNMIX_BIT(right));
  return !pair || (pair & (pair - 1));
}

// rematrix.c's sane_layout for a native layout.
static inline bool aac_downmix_sane(uint64_t layout) {
  return aac_downmix_popcount(layout) < 64 && (layout & AAC_DOWNMIX_SURROUND) &&
         aac_downmix_pair(layout, AAC_DOWNMIX_FL, AAC_DOWNMIX_FR) &&
         aac_downmix_pair(layout, AAC_DOWNMIX_SL, AAC_DOWNMIX_SR) &&
         aac_downmix_pair(layout, AAC_DOWNMIX_BL, AAC_DOWNMIX_BR) &&
         aac_downmix_pair(layout, AAC_DOWNMIX_FLC, AAC_DOWNMIX_FRC) &&
         aac_downmix_pair(layout, AAC_DOWNMIX_TFL, AAC_DOWNMIX_TFR);
}

// av_channel_layout_index_from_channel for a native layout.
static inline unsigned aac_downmix_index(uint64_t layout, unsigned channel) {
  return aac_downmix_popcount(layout & (AAC_DOWNMIX_BIT(channel) - 1));
}

// The matrix that FFmpeg applies to downmix channels of the given AVChannel
// mask (0 for an unspecified layout) to stereo. Returns false where FFmpeg
// refuses. Stereo input gives an identity matrix.
static inline bool aac_downmix_stereo_matrix(unsigned channels, uint64_t mask,
                                             struct aac_downmix_matrix* m) {
  memset(m, 0, sizeof *m);
  if (channels < 2 || channels > AAC_DOWNMIX_MAX_INPUTS) return false;
  // swr_init: an unspecified input layout takes the default for its count.
  uint64_t layout = mask ? mask : aac_downmix_default_layout(channels);
  if (!layout || aac_downmix_popcount(layout) != channels) return false;
  m->inputs = channels;
  m->layout = layout;
  if (layout == AAC_DOWNMIX_STEREO) {
    // Matching layouts need no rematrixing.
    m->identity = true;
    m->coefficient[0][0] = m->coefficient[1][1] = 32768;
    return true;
  }

  // swr_build_matrix2's substitutions, then sane_layout. Replacing 22.2
  // keeps the indices of its first nine channels, the only ones mixed.
  uint64_t in = layout;
  const uint64_t out = AAC_DOWNMIX_STEREO;
  if (in == (AAC_DOWNMIX_BIT(AAC_DOWNMIX_DL) | AAC_DOWNMIX_BIT(AAC_DOWNMIX_DR))) in = out;
  if (in == AAC_DOWNMIX_22POINT2) in = AAC_DOWNMIX_7POINT1_WIDE_BACK | AAC_DOWNMIX_BIT(AAC_DOWNMIX_BC);
  if (!aac_downmix_sane(in)) return false;

  // build_matrix, for a stereo output and no matrix encoding. The swr
  // options clev and slev are floats holding C_30DB, M_SQRT1_2.
  const double center_mix_level = (float)AAC_DOWNMIX_SQRT1_2;
  const double surround_mix_level = (float)AAC_DOWNMIX_SQRT1_2;
  const double lfe_mix_level = 0;
  double matrix[AAC_DOWNMIX_NAMED][AAC_DOWNMIX_NAMED] = {{0}};
  const uint64_t unaccounted = in & ~out;
  for (unsigned i = 0; i < AAC_DOWNMIX_NAMED; ++i) {
    if ((in & AAC_DOWNMIX_BIT(i)) && (out & AAC_DOWNMIX_BIT(i))) matrix[i][i] = 1.0;
  }
  if (unaccounted & AAC_DOWNMIX_BIT(AAC_DOWNMIX_FC)) {
    if (in & AAC_DOWNMIX_STEREO) {
      matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_FC] += center_mix_level;
      matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_FC] += center_mix_level;
    } else {
      matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_FC] += AAC_DOWNMIX_SQRT1_2;
      matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_FC] += AAC_DOWNMIX_SQRT1_2;
    }
  }
  // Front left and right are never unaccounted with a stereo output.
  if (unaccounted & AAC_DOWNMIX_BIT(AAC_DOWNMIX_BC)) {
    matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_BC] += surround_mix_level * AAC_DOWNMIX_SQRT1_2;
    matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_BC] += surround_mix_level * AAC_DOWNMIX_SQRT1_2;
  }
  if (unaccounted & AAC_DOWNMIX_BIT(AAC_DOWNMIX_BL)) {
    matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_BL] += surround_mix_level;
    matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_BR] += surround_mix_level;
  }
  if (unaccounted & AAC_DOWNMIX_BIT(AAC_DOWNMIX_SL)) {
    matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_SL] += surround_mix_level;
    matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_SR] += surround_mix_level;
  }
  if (unaccounted & AAC_DOWNMIX_BIT(AAC_DOWNMIX_FLC)) {
    matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_FLC] += 1.0;
    matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_FRC] += 1.0;
  }
  if (unaccounted & AAC_DOWNMIX_BIT(AAC_DOWNMIX_TFL)) {
    if (in & AAC_DOWNMIX_BIT(AAC_DOWNMIX_FL)) {
      matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_TFL] += AAC_DOWNMIX_SQRT1_2;
      matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_TFR] += AAC_DOWNMIX_SQRT1_2;
    } else {
      matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_TFL] += 1.0;
      matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_TFR] += 1.0;
    }
  }
  if (unaccounted & AAC_DOWNMIX_BIT(AAC_DOWNMIX_LFE)) {
    matrix[AAC_DOWNMIX_FL][AAC_DOWNMIX_LFE] += lfe_mix_level * AAC_DOWNMIX_SQRT1_2;
    matrix[AAC_DOWNMIX_FR][AAC_DOWNMIX_LFE] += lfe_mix_level * AAC_DOWNMIX_SQRT1_2;
  }

  // The coefficients by input index, summed in channel order for the
  // normalization, which divides by the largest row sum above 1.0.
  double weight[2][AAC_DOWNMIX_MAX_INPUTS] = {{0}};
  double maxcoef = 0;
  for (unsigned i = 0; i < 2; ++i) {
    double sum = 0;
    for (unsigned j = 0; j < 64; ++j) {
      if (!(in & AAC_DOWNMIX_BIT(j))) continue;
      double value = j < AAC_DOWNMIX_NAMED ? matrix[i][j] : 0;
      weight[i][aac_downmix_index(in, j)] = value;
      sum += fabs(value);
    }
    if (sum > maxcoef) maxcoef = sum;
  }
  if (maxcoef > 1.0) {
    for (unsigned i = 0; i < 2; ++i) {
      for (unsigned j = 0; j < AAC_DOWNMIX_MAX_INPUTS; ++j) weight[i][j] /= maxcoef;
    }
  }

  // swri_rematrix_init for S16P: the native matrix with error feedback, and
  // matrix32. lrintf rounds the double to float, then to nearest even.
  int32_t native[2][AAC_DOWNMIX_MAX_INPUTS] = {{0}};
  int32_t single[2][AAC_DOWNMIX_MAX_INPUTS] = {{0}};
  for (unsigned i = 0; i < 2; ++i) {
    double rem = 0;
    for (unsigned j = 0; j < channels; ++j) {
      double target = weight[i][j] * 32768 + rem;
      native[i][j] = (int32_t)lrintf((float)target);
      rem += target - native[i][j];
    }
    for (unsigned j = 0; j < AAC_DOWNMIX_MAX_INPUTS; ++j) {
      single[i][j] = (int32_t)lrintf((float)(weight[i][j] * 32768));
    }
  }

  // swri_rematrix's choice. get_mix_any_func compares the swr context's
  // input layout, which is the decoder's or the default, not the
  // substitution above.
  // With native rows summing to more than 32768 in magnitude, the native
  // paths saturate (the TEMPLATE_CLIP functions). Otherwise they wrap.
  int64_t maxsum = 0;
  for (unsigned i = 0; i < 2; ++i) {
    int64_t sum = 0;
    for (unsigned j = 0; j < channels; ++j) sum += native[i][j] < 0 ? -native[i][j] : native[i][j];
    if (sum > maxsum) maxsum = sum;
  }
  bool clips = maxsum > 32768;
  bool six = layout == AAC_DOWNMIX_5POINT1 || layout == AAC_DOWNMIX_5POINT1_BACK;
  bool eight = layout == AAC_DOWNMIX_7POINT1;
  bool any = (six || eight) && weight[0][2] == weight[1][2] && weight[0][3] == weight[1][3] &&
             !weight[0][1] && !weight[0][5] && !weight[1][0] && !weight[1][4] &&
             (six || (!weight[0][7] && !weight[1][6]));
  bool wraps[2] = {false, false};
  if (any) {
    // mix6to2 and mix8to2 share the center and LFE terms of the left row.
    m->coefficient[0][0] = native[0][0];
    m->coefficient[0][4] = native[0][4];
    m->coefficient[1][1] = native[1][1];
    m->coefficient[1][5] = native[1][5];
    if (eight) {
      m->coefficient[0][6] = native[0][6];
      m->coefficient[1][7] = native[1][7];
    }
    for (unsigned i = 0; i < 2; ++i) {
      m->coefficient[i][2] = native[0][2];
      m->coefficient[i][3] = native[0][3];
      wraps[i] = !clips;
    }
  } else {
    for (unsigned i = 0; i < 2; ++i) {
      unsigned nonzero = 0;
      for (unsigned j = 0; j < AAC_DOWNMIX_MAX_INPUTS; ++j) nonzero += weight[i][j] != 0;
      // The general path stores without saturating. The one- and
      // two-weight paths cannot leave the range unless they clip.
      wraps[i] = nonzero >= 3;
      for (unsigned j = 0; j < channels; ++j) {
        if (!weight[i][j]) continue;
        if (nonzero >= 3) {
          m->coefficient[i][j] = single[i][j];
        } else if (nonzero == 1 && weight[i][j] == 1.0) {
          m->coefficient[i][j] = 32768;  // A copy.
        } else {
          // mix_1_1 and mix_2_1. Their SSE2 versions, which FFmpeg runs on
          // all but the last len % 16 samples, halve every weight of the row
          // when one reaches 32768. That needs a lone weight of 1.0, which
          // copies instead, or weights that sum to more than 1.0, which the
          // normalization prevents, so both versions compute the same.
          m->coefficient[i][j] = native[i][j];
        }
      }
    }
  }
  for (unsigned i = 0; i < 2; ++i) {
    int64_t sum = 0;
    for (unsigned j = 0; j < channels; ++j) {
      sum += m->coefficient[i][j] < 0 ? -(int64_t)m->coefficient[i][j] : m->coefficient[i][j];
    }
    if (wraps[i] && sum > 32768) m->may_wrap = true;
  }
  return true;
}

#endif
