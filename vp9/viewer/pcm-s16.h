// Uncompressed PCM presentation shared by the viewer's MP4 and Matroska
// adapters: the integer sample formats that FFmpeg 9.0.1 demuxes from MP4,
// QuickTime and Matroska, and their conversion to S16 for the Wuffs
// resampler, as FFmpeg's PCM decoders and libswresample convert them.
//
// FFmpeg's PCM decoders output U8 for pcm_u8 and pcm_s8 (an S8 sample x
// becomes x + 128), S16 for 16-bit formats and S32 for 24- and 32-bit ones,
// left-aligned. libswresample's conversion to its S16 internal format
// (libswresample/audioconvert.c) then takes (x - 0x80) << 8 from U8 and
// x >> 16, an arithmetic shift without rounding or dither, from S32. So a
// 24-bit sample y becomes y >> 8 and a 32-bit one y >> 16.
//
// Floating-point samples (pcm_f32*, pcm_f64*) stay FLT or DBL, and
// libswresample takes av_clip_int16(lrintf(x * 32768)) from FLT (the float
// product, or its SSE2 conversion, which agrees) and
// av_clip_int16(lrint(x * 32768)) from DBL. lrint rounds half to even. On
// Windows its result is a 32-bit long, which takes INT32_MIN for NaN and
// for anything that rounds outside 32 bits (as cvtps2dq does), so those
// samples become -32768, positive ones included.
//
// pcm_u16*, pcm_u24* and pcm_u32* (QuickTime lpcm without its signed flag)
// decode to S16 and S32 less 0x8000 or 0x80000000 (libavcodec/pcm.c), so
// their top 16 bits with the sign bit flipped. pcm_s64* decode to S64, and
// libswresample takes x >> 48: the top 16 bits.
//
// G.711 (pcm_mulaw, pcm_alaw) decodes to S16 through FFmpeg's tables, which
// the Wuffs adpcm package holds (expand_g711!). ALAC decodes with the Wuffs
// alac package, to S32, then as S32 to S16: x >> 16. Include after both
// packages' declarations (wuffs-adpcm.c, wuffs-alac.c).
#ifndef MOONSHOT_VIEWER_PCM_S16_H
#define MOONSHOT_VIEWER_PCM_S16_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The numbering of MP4_SOUND_* (mp4/mp4_index.h).
enum pcm_s16_format {
  PCM_S16_NONE,
  PCM_S16_U8,
  PCM_S16_S8,
  PCM_S16_S16LE,
  PCM_S16_S16BE,
  PCM_S16_S24LE,
  PCM_S16_S24BE,
  PCM_S16_S32LE,
  PCM_S16_S32BE,
  PCM_S16_F32LE = 15,
  PCM_S16_F32BE,
  PCM_S16_F64LE,
  PCM_S16_F64BE,
  PCM_S16_ULAW = 19,
  PCM_S16_ALAW,
  PCM_S16_U16LE,
  PCM_S16_U16BE,
  PCM_S16_U24LE,
  PCM_S16_U24BE,
  PCM_S16_U32LE,
  PCM_S16_U32BE,
  PCM_S16_S64LE,
  PCM_S16_S64BE,
  // Decoded a frame at a time (wuffs-adpcm.c), not converted here.
  PCM_S16_ADPCM_MS = 29,
  PCM_S16_ADPCM_IMA_WAV,
  PCM_S16_ADPCM_IMA_QT,
  PCM_S16_ADPCM_ZORK,
  // Decoded a frame at a time (wuffs-alac.c).
  PCM_S16_ALAC,
};

// Whether format is one of the PCM formats above.
static inline int pcm_s16_known(unsigned format) {
  return (format >= PCM_S16_U8 && format <= PCM_S16_S32BE) ||
         (format >= PCM_S16_F32LE && format <= PCM_S16_F64BE) ||
         (format >= PCM_S16_ULAW && format <= PCM_S16_ALAC);
}

// Whether format is ADPCM, whose frames decode with the Wuffs adpcm package.
static inline int pcm_s16_adpcm(unsigned format) {
  return format >= PCM_S16_ADPCM_MS && format <= PCM_S16_ADPCM_ZORK;
}

// Decode the ADPCM frames of a packet in turn, as FFmpeg's decoder takes
// them, into out, room for capacity samples (pcm_s16_adpcm_capacity).
// bits is IMA WAV's sample size, 2 to 5. Returns the sample frames. A frame
// that fails drops the rest of the packet.
static inline size_t pcm_s16_adpcm_capacity(size_t size, unsigned channels) {
  // At most 4 samples a byte (2-bit IMA), and a header sample a channel.
  return 4 * size + 8 * (size_t)channels;
}

static inline size_t pcm_s16_adpcm_packet(wuffs_adpcm__decoder* d, unsigned format,
                                          const uint8_t* in, size_t size, unsigned channels,
                                          uint32_t block_align, uint32_t bits, int16_t* out,
                                          size_t capacity) {
  size_t frames = 0;
  for (size_t at = 0; at < size;) {
    size_t room = capacity / channels - frames;
    wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)in + at, size - at);
    wuffs_base__slice_u8 dst =
        wuffs_base__make_slice_u8((uint8_t*)(out + frames * channels), 2 * room * channels);
    uint64_t n = format == PCM_S16_ADPCM_MS
                     ? wuffs_adpcm__decoder__decode_ms(d, src, dst, channels, block_align)
                 : format == PCM_S16_ADPCM_ZORK
                     ? wuffs_adpcm__decoder__decode_zork(d, src, dst, channels)
                 : format == PCM_S16_ADPCM_IMA_WAV
                     ? wuffs_adpcm__decoder__decode_ima_wav(d, src, dst, channels, block_align, bits)
                     : wuffs_adpcm__decoder__decode_ima_qt(d, src, dst, channels);
    uint64_t used = wuffs_adpcm__decoder__consumed(d);
    if (n > room) break;  // Not reached: capacity bounds every frame.
    frames += (size_t)n;
    if (!used || used > size - at) break;
    at += (size_t)used;
  }
  return frames;
}

// Whether format decodes a packet at a time: ADPCM or ALAC.
static inline int pcm_s16_framed(unsigned format) {
  return pcm_s16_adpcm(format) || format == PCM_S16_ALAC;
}

// ALAC: an ALACSpecificConfig's channel layout (ff_alac_ch_layouts) as a
// WAVE channel mask, for 1 to 8 channels.
static inline uint64_t pcm_s16_alac_mask(unsigned channels) {
  static const uint64_t masks[8] = {0x4, 0x3, 0x7, 0x107, 0x37, 0x3F, 0x13F, 0xFF};
  return channels >= 1 && channels <= 8 ? masks[channels - 1] : 0;
}

// The buffers of an ALAC track: its decoded words, the decoder's scratch,
// and the S16 samples.
struct pcm_s16_alac_buffers {
  uint8_t* words;
  size_t words_size;
  uint8_t* work;
  size_t work_size;
  int16_t* pcm;
};

static inline bool pcm_s16_alac_alloc(struct pcm_s16_alac_buffers* b, wuffs_alac__decoder* d) {
  size_t frame = wuffs_alac__decoder__max_frame_samples(d);
  size_t channels = wuffs_alac__decoder__num_channels(d);
  b->words_size = 4 * frame * channels;
  b->work_size = 8 * frame;
  b->words = malloc(b->words_size);
  b->work = malloc(b->work_size);
  b->pcm = malloc(2 * frame * channels);
  return b->words && b->work && b->pcm;
}

static inline void pcm_s16_alac_free(struct pcm_s16_alac_buffers* b) {
  free(b->words);
  free(b->work);
  free(b->pcm);
  memset(b, 0, sizeof *b);
}

// Decodes one ALAC packet into b->pcm as S16. Returns its sample frames, 0
// when FFmpeg's decoder outputs none for it.
static inline uint32_t pcm_s16_alac_packet(wuffs_alac__decoder* d, struct pcm_s16_alac_buffers* b,
                                           const uint8_t* in, size_t size);

// lrint to a 32-bit long, then av_clip_int16 (see above).
static inline int16_t pcm_s16_from_float(double v) {
  if (v != v || v >= 2147483647.5) return INT16_MIN;
  if (v >= 32767.5) return INT16_MAX;
  if (v <= -32768.5) return INT16_MIN;
  double whole = floor(v);
  int r = (int)whole;
  double rest = v - whole;
  if (rest > 0.5 || (rest == 0.5 && (r & 1))) ++r;
  return (int16_t)r;
}

// Bytes per sample of one channel, or 0 for an unknown format.
static inline unsigned pcm_s16_bytes(unsigned format) {
  switch (format) {
    case PCM_S16_U8: case PCM_S16_S8: return 1;
    case PCM_S16_ULAW: case PCM_S16_ALAW: return 1;
    case PCM_S16_U16LE: case PCM_S16_U16BE: return 2;
    case PCM_S16_U24LE: case PCM_S16_U24BE: return 3;
    case PCM_S16_U32LE: case PCM_S16_U32BE: return 4;
    case PCM_S16_S64LE: case PCM_S16_S64BE: return 8;
    case PCM_S16_S16LE: case PCM_S16_S16BE: return 2;
    case PCM_S16_S24LE: case PCM_S16_S24BE: return 3;
    case PCM_S16_S32LE: case PCM_S16_S32BE: return 4;
    case PCM_S16_F32LE: case PCM_S16_F32BE: return 4;
    case PCM_S16_F64LE: case PCM_S16_F64BE: return 8;
  }
  return 0;
}

// Convert count samples, interleaved as stored, to S16.
static inline void pcm_s16_convert(unsigned format, const uint8_t* in, size_t count,
                                   int16_t* out) {
  if (format == PCM_S16_ULAW || format == PCM_S16_ALAW) {
    wuffs_adpcm__decoder g711;
    if (wuffs_adpcm__decoder__initialize(&g711, sizeof g711, WUFFS_VERSION,
                                         WUFFS_INITIALIZE__DEFAULT_OPTIONS).repr) {
      memset(out, 0, count * sizeof *out);
      return;
    }
    wuffs_adpcm__decoder__expand_g711(&g711, wuffs_base__make_slice_u8((uint8_t*)in, count),
                                      wuffs_base__make_slice_u8((uint8_t*)out, 2 * count),
                                      format == PCM_S16_ALAW);
    return;
  }
  if (format >= PCM_S16_F32LE && format <= PCM_S16_F64BE) {
    unsigned width = format <= PCM_S16_F32BE ? 4 : 8;
    bool big = format == PCM_S16_F32BE || format == PCM_S16_F64BE;
    for (size_t i = 0; i < count; ++i) {
      uint64_t bits = 0;
      for (unsigned k = 0; k < width; ++k) {
        bits |= (uint64_t)in[width * i + (big ? width - 1 - k : k)] << (8 * k);
      }
      double v;
      if (width == 4) {
        uint32_t b32 = (uint32_t)bits;
        float f;
        memcpy(&f, &b32, 4);
        v = (double)(f * 32768.0f);
      } else {
        memcpy(&v, &bits, 8);
        v *= 32768.0;
      }
      out[i] = pcm_s16_from_float(v);
    }
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    uint32_t v = 0;
    switch (format) {
      case PCM_S16_U8: v = (uint32_t)(in[i] ^ 0x80) << 8; break;
      case PCM_S16_S8: v = (uint32_t)in[i] << 8; break;
      case PCM_S16_S16LE: v = in[2 * i] | ((uint32_t)in[2 * i + 1] << 8); break;
      case PCM_S16_S16BE: v = in[2 * i + 1] | ((uint32_t)in[2 * i] << 8); break;
      // The top 16 bits of a 24- or 32-bit sample.
      case PCM_S16_S24LE: v = in[3 * i + 1] | ((uint32_t)in[3 * i + 2] << 8); break;
      case PCM_S16_S24BE: v = in[3 * i + 1] | ((uint32_t)in[3 * i] << 8); break;
      case PCM_S16_S32LE: v = in[4 * i + 2] | ((uint32_t)in[4 * i + 3] << 8); break;
      case PCM_S16_S32BE: v = in[4 * i + 1] | ((uint32_t)in[4 * i] << 8); break;
      case PCM_S16_U16LE: v = (in[2 * i] | ((uint32_t)in[2 * i + 1] << 8)) ^ 0x8000; break;
      case PCM_S16_U16BE: v = (in[2 * i + 1] | ((uint32_t)in[2 * i] << 8)) ^ 0x8000; break;
      case PCM_S16_U24LE: v = (in[3 * i + 1] | ((uint32_t)in[3 * i + 2] << 8)) ^ 0x8000; break;
      case PCM_S16_U24BE: v = (in[3 * i + 1] | ((uint32_t)in[3 * i] << 8)) ^ 0x8000; break;
      case PCM_S16_U32LE: v = (in[4 * i + 2] | ((uint32_t)in[4 * i + 3] << 8)) ^ 0x8000; break;
      case PCM_S16_U32BE: v = (in[4 * i + 1] | ((uint32_t)in[4 * i] << 8)) ^ 0x8000; break;
      case PCM_S16_S64LE: v = in[8 * i + 6] | ((uint32_t)in[8 * i + 7] << 8); break;
      case PCM_S16_S64BE: v = in[8 * i + 1] | ((uint32_t)in[8 * i] << 8); break;
    }
    out[i] = (int16_t)(uint16_t)v;
  }
}

static inline uint32_t pcm_s16_alac_packet(wuffs_alac__decoder* d, struct pcm_s16_alac_buffers* b,
                                           const uint8_t* in, size_t size) {
  uint32_t frames = wuffs_alac__decoder__decode_frame(
      d, wuffs_base__make_slice_u8((uint8_t*)in, size),
      wuffs_base__make_slice_u8(b->words, b->words_size),
      wuffs_base__make_slice_u8(b->work, b->work_size));
  pcm_s16_convert(PCM_S16_S32LE, b->words,
                  (size_t)frames * wuffs_alac__decoder__num_channels(d), b->pcm);
  return frames;
}

// The sampling frequencies that the Wuffs resampler takes, and 48 kHz.
static inline int pcm_s16_rate_supported(uint32_t rate) {
  static const uint32_t rates[] = {7350,  8000,  11025, 12000,  16000,  22050,
                                   24000, 32000, 44100, 48000,  64000,  88200,
                                   96000, 176400, 192000, 352800, 384000};
  for (size_t i = 0; i < sizeof rates / sizeof *rates; ++i) {
    if (rates[i] == rate) return 1;
  }
  return 0;
}

#endif
