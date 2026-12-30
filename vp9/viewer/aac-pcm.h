// AAC-LC and HE-AAC v1 (SBR) decoding and presentation shared by the
// viewer's MP4 and Matroska audio adapters: configuration checks, the general
// Wuffs AAC decoder, Q24 to S16 rounding, libfaac's name, the Wuffs resampler
// onto the 48 kHz clock and the Wuffs stereo downmix.
//
// SBR follows FFmpeg's framing: explicit SBR is known from the configuration,
// implicit SBR from the first access unit after the decoder starts; with SBR
// each access unit gives 2048 samples (1024 when the SBR output is
// downsampled) at the SBR output rate, and mono is decoded as two identical
// channels. Without SBR an access unit gives the core frame: 1024 samples, or
// 960 with frameLengthFlag 1 (whose SBR the decoder does not support).
// HE-AAC v2 (parametric stereo, in a mono program's SBR payloads) gives two
// channels once its first PS header arrives, and two identical channels
// before, as FFmpeg's decoder does.
//
// Presentation follows FFmpeg 9.0.1 decoding with
// `-af aresample=48000:internal_sample_fmt=s16p`: libswresample converts
// every decoded channel to S16 and resamples each to 48 kHz. Mono stays mono
// and stereo stays stereo. Wider layouts depend on the speakers
// (aac_pcm_speakers):
//
//  - Surround output. When the default render endpoint's mix format names
//    more than two speakers, and among them every speaker of the layout,
//    layouts of up to eight channels pass through, in
//    FFmpeg's order and with FFmpeg's channel mask, as FFmpeg presents them
//    without `-ac 2`. FFmpeg's AVChannel masks and Windows' speaker masks
//    (WAVEFORMATEXTENSIBLE's dwChannelMask) number their first 18 speakers
//    alike: bit 0 FL (SPEAKER_FRONT_LEFT), 1 FR, 2 FC, 3 LFE
//    (SPEAKER_LOW_FREQUENCY), 4 BL, 5 BR, 6 FLC (FRONT_LEFT_OF_CENTER),
//    7 FRC, 8 BC, 9 SL (SIDE_LEFT), 10 SR, 11 TC (TOP_CENTER), 12 TFL,
//    13 TFC, 14 TFR, 15 TBL, 16 TBC and 17 TBR. Both order a frame's
//    samples by ascending bit, so the decoded frames and mask go to WASAPI
//    unchanged to speakers that the endpoint has, so Windows never mixes
//    them. Layouts that name a speaker beyond bit 17 (such as 22.2's) are
//    downmixed.
//  - Stereo output. Otherwise, as for every stereo or mono endpoint, a
//    layout that the endpoint lacks speakers for, and more than eight
//    channels, the channels are rematrixed to stereo with FFmpeg's default
//    levels, as `-ac 2` does. The Wuffs downmixer applies FFmpeg's integer
//    matrix (aac/downmix_matrix.h); Windows' own downmix is never relied on.
//
// The Wuffs resampler takes up to eight channels per run, so wider tracks use
// one run per group of eight, which is exact. A test or the viewer's
// environment can force either output (aac_pcm_force_speakers,
// MOONSHOT_AUDIO_SPEAKERS=stereo or surround).
//
// Include after the Wuffs AAC declarations (wuffs-aac.c). This header
// includes the Wuffs AAC transport declarations (wuffs-aacframe.c). Exactly
// one viewer unit, mp4-audio.c, holds their implementations and defines
// AAC_PCM_IMPLEMENTATION for the speaker query below.
#ifndef MOONSHOT_VIEWER_AAC_PCM_H
#define MOONSHOT_VIEWER_AAC_PCM_H

#include "audio-output.h"
#include "aac-history.h"
#include "../../aac/downmix_matrix.h"
#include "wuffs-aacframe.c"

#include <stdlib.h>
#include <string.h>

enum {
  // The viewer's clock. Other rates are resampled onto it.
  AAC_PCM_SAMPLE_RATE = 48000,
  AAC_PCM_CD_RATE = 44100,
  // Frames per emitted chunk, and per call to present at most (a core frame
  // of 1024 or 960 samples is one chunk).
  AAC_PCM_CHUNK = 1024,
  AAC_PCM_MAX_CHANNELS = 64,
  // Channels that a presentation passes through unmixed.
  AAC_PCM_MAX_OUTPUT_CHANNELS = 8,
  AAC_PCM_GROUP_CHANNELS = 8,  // Per Wuffs resampler run.
  AAC_PCM_MAX_GROUPS = AAC_PCM_MAX_CHANNELS / AAC_PCM_GROUP_CHANNELS,
  AAC_PCM_MAX_CONFIG_BYTES = 256,
  // AAC allows 6,144 bits per channel and access unit.
  AAC_PCM_MAX_PACKET_BYTES = 768 * AAC_PCM_MAX_CHANNELS,
  // LC seeks resume synthesis ahead of the requested sample. Allow
  // two complete units to restore the resampler before presenting PCM.
  AAC_PCM_SEEK_PREROLL_SAMPLES = 4096,
  AAC_PCM_SEEK_WARMUP_UNITS = 2,
  // For a short prefix it is simpler to keep synthesizing.
  AAC_PCM_SEEK_PREFIX_UNITS = 64,
  // FFmpeg's decoder skips libfaac's encoder delay, 1,024 samples, from a
  // frame that names libfaac in a fill element, whatever the frame length.
  AAC_PCM_LIBFAAC_SKIP = 1024,
};

// What a configuration decodes to and how it is presented.
struct aac_pcm_format {
  uint32_t rate;       // The decoder's output sampling frequency.
  uint32_t frame;      // Samples per channel in each access unit.
  unsigned channels;   // Decoded channels, in FFmpeg's order.
  unsigned presented;  // 1 for mono, otherwise 2.
  struct aac_downmix_matrix matrix;  // For two or more channels.
  uint32_t core_rate;      // The AAC core's sampling frequency.
  unsigned core_channels;  // The AAC core's channels.
  uint64_t core_mask;      // The AAC core's channel mask.
  bool sbr_output;     // The decoder runs with SBR output enabled.
  uint8_t sbr_mode;    // 0 no SBR, 1 SBR, 2 decided by the first access unit.
};

enum {
  // Fields of wuffs_aac__decoder__sbr_info.
  AAC_PCM_SBR_MODE = 200,
  AAC_PCM_SBR_RATE = 201,
  AAC_PCM_SBR_CHANNELS = 202,
  AAC_PCM_SBR_DOWNSAMPLED = 203,
  // The Wuffs decoder synthesizes SBR for up to eight channels.
  AAC_PCM_SBR_MAX_CHANNELS = 8,
};

static inline wuffs_aac__decoder* aac_pcm_configured(const uint8_t* config, size_t size,
                                                     bool sbr_output,
                                                     wuffs_base__status* status) {
  wuffs_aac__decoder* d = wuffs_aac__decoder__alloc();
  if (!d) {
    *status = wuffs_base__make_status("Could not allocate the AAC decoder.");
    return NULL;
  }
  wuffs_aac__decoder__set_sbr_output(d, sbr_output);
  *status = wuffs_aac__decoder__configure(d, wuffs_base__make_slice_u8((uint8_t*)config, size));
  if (status->repr) {
    free(d);
    return NULL;
  }
  return d;
}

// Set the decoded rate, frame, channels and matrix from the decoder's SBR
// mode (sbr_info field 200). False if the layout cannot be presented.
static inline bool aac_pcm_format_mode(struct aac_pcm_format* format, wuffs_aac__decoder* d) {
  format->rate = format->core_rate;
  // The core frame: 1024 samples, or 960 with frameLengthFlag 1.
  format->frame = wuffs_aac__decoder__frame_samples(d);
  format->channels = format->core_channels;
  uint64_t mask = format->core_mask;
  if (format->sbr_mode == 1) {
    format->rate = (uint32_t)wuffs_aac__decoder__sbr_info(d, 0, AAC_PCM_SBR_RATE, 0);
    format->frame = wuffs_aac__decoder__sbr_info(d, 0, AAC_PCM_SBR_DOWNSAMPLED, 0) ? 1024 : 2048;
    format->channels = (unsigned)wuffs_aac__decoder__sbr_info(d, 0, AAC_PCM_SBR_CHANNELS, 0);
    // Mono is decoded as two identical channels, as FFmpeg does.
    if (format->core_channels == 1) mask = 3;
  }
  if (!format->rate || format->channels < 1 || format->channels > AAC_PCM_MAX_CHANNELS) {
    return false;
  }
  format->presented = format->channels == 1 ? 1 : 2;
  return format->channels == 1 ||
         aac_downmix_stereo_matrix(format->channels, mask, &format->matrix);
}

// Parse an AudioSpecificConfig. True for the playable subset: AAC-LC at
// 7.35 to 96 kHz with 1,024-sample frames, 1 to 64 channels, with or without
// SBR (HE-AAC v1, up to eight channels) or SBR and PS (HE-AAC v2), or with
// 960-sample frames and no SBR or PS (implicit SBR then makes the first
// access unit unsupported, in aac_pcm_probe_format), and for two or more
// channels a layout that FFmpeg can downmix to stereo. Implicit SBR is
// decided by aac_pcm_probe_format; until then the format is the core's.
static inline bool aac_pcm_config(const uint8_t* config, size_t size,
                                  struct aac_pcm_format* format) {
  memset(format, 0, sizeof *format);
  if (!size || size > AAC_PCM_MAX_CONFIG_BYTES) return false;
  wuffs_base__status status;
  format->sbr_output = true;
  wuffs_aac__decoder* d = aac_pcm_configured(config, size, true, &status);
  if (!d) {
    // Wider programs play without SBR output (and decline SBR).
    format->sbr_output = false;
    d = aac_pcm_configured(config, size, false, &status);
    if (!d || wuffs_aac__decoder__channels(d) <= AAC_PCM_SBR_MAX_CHANNELS) {
      free(d);
      return false;
    }
  }
  format->core_rate = wuffs_aac__decoder__sample_rate(d);
  format->core_channels = wuffs_aac__decoder__channels(d);
  format->core_mask = wuffs_aac__decoder__channel_mask(d);
  format->sbr_mode = format->sbr_output
      ? (uint8_t)wuffs_aac__decoder__sbr_info(d, 0, AAC_PCM_SBR_MODE, 0) : 0;
  bool ok = aac_pcm_format_mode(format, d);
  free(d);
  return ok;
}

static inline int16_t aac_pcm_quantize_q24(const uint8_t* p) {
  uint32_t word = p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
                  ((uint32_t)p[3] << 24);
  int64_t sample = word <= INT32_MAX ? word : (int64_t)word - INT64_C(4294967296);
  // Q24 to S16 uses nearest-even division by 512 followed by saturation.
  int64_t value = sample / 512;
  int64_t remainder = sample % 512;
  if (remainder > 256 || (remainder == 256 && value % 2)) ++value;
  if (remainder < -256 || (remainder == -256 && value % 2)) --value;
  if (value > INT16_MAX) return INT16_MAX;
  if (value < INT16_MIN) return INT16_MIN;
  return (int16_t)value;
}

// Two complete LC blocks suffice for MDCT overlap, including the previous
// window shape. Keep compressed data so a sparse unit can restore all of
// the channels it omits before decoding it normally.
struct aac_pcm_saved {
  uint64_t end_bit;
  size_t size;
  uint32_t state;
  uint8_t bytes[AAC_PCM_MAX_PACKET_BYTES];
};

struct aac_pcm_decoder {
  wuffs_aac__decoder* decoder;
  struct aac_pcm_saved* saved;
  unsigned pending, front;
  uint64_t token, key;
  bool scan;
  uint8_t* words;  // One access unit: frame Q24 words per channel.
  size_t words_size;
  uint32_t units;  // Access units decoded since the decoder was opened.
  // The Wuffs transport parsers (aacframe), allocated when first needed:
  // their structs are opaque outside mp4-audio.c.
  wuffs_aacframe__adts_header* adts;
  wuffs_aacframe__adif_header* blocks;
};

static inline void aac_pcm_close(struct aac_pcm_decoder* d) {
  free(d->saved);
  free(d->decoder);
  free(d->words);
  free(d->adts);
  free(d->blocks);
  memset(d, 0, sizeof *d);
}

// Replace any decoder with fresh state for the configuration.
static inline wuffs_base__status aac_pcm_open(struct aac_pcm_decoder* d,
                                              const struct aac_pcm_format* format,
                                              const uint8_t* config, size_t size) {
  free(d->decoder);
  d->decoder = NULL;
  d->units = 0;
  d->front = d->pending = 0;
  d->scan = false;
  // With SBR output, the decoder takes 8192 bytes per output channel.
  size_t words = format->sbr_output
      ? (size_t)8192 * (format->core_channels < 2 ? 2 : format->core_channels)
      : (size_t)format->frame * format->channels * 4;
  if (d->words_size != words) {
    free(d->words);
    d->words = malloc(words);
    d->words_size = d->words ? words : 0;
    if (!d->words) return wuffs_base__make_status("Could not allocate AAC output.");
  }
  wuffs_base__status status;
  d->decoder = aac_pcm_configured(config, size, format->sbr_output, &status);
  if (d->decoder && (wuffs_aac__decoder__channels(d->decoder) != format->core_channels ||
                     wuffs_aac__decoder__sample_rate(d->decoder) != format->core_rate)) {
    free(d->decoder);
    d->decoder = NULL;
    return wuffs_base__make_status("The AAC configuration changed.");
  }
  return status;
}

static const char aac_pcm_changed_detail[] = "The AAC configuration changed.";

static const char aac_pcm_adts_detail[] = "#invalid ADTS header";
static const char aac_pcm_memory_detail[] = "#out of memory";
static const char aac_pcm_no_audio_detail[] = "#AAC block without an audio element";

// The raw data block of a packet as FFmpeg's AAC decoder finds it
// (aac_decode_frame and aac_decode_frame_int):
//  - A packet that starts with the 12 bits 0xFFF holds an ADTS header (ISO
//    14496-3 1.A.2), which some MP4 and Matroska muxers leave in and raw
//    ADTS streams carry. Its block follows the header and, when
//    protection_absent is 0, a 16-bit CRC that is not checked. The header
//    must parse as ff_adts_header_parse reads it (aacframe/adts.wuffs).
//    FFmpeg reconfigures its decoder from the header; here a header for
//    another sampling frequency or channel count fails the packet, and one
//    for another object type than AAC-LC (Main, SSR or LTP) is unsupported.
//  - Zero bytes after the block are consumed with it. A block's last byte
//    holds the last bit of its END element, so the block ends at the last
//    nonzero byte unless other data follows it.
//  - A block without an audio element gives no frame and leaves the
//    decoder's state as it was: aac_pcm_no_audio_detail, before decoding.
static inline wuffs_base__status aac_pcm_block(struct aac_pcm_decoder* d,
                                               const struct aac_pcm_format* format,
                                               const uint8_t** packet, size_t* size) {
  if (*size >= 2 && (*packet)[0] == 0xFF && ((*packet)[1] & 0xF0) == 0xF0) {
    if (!d->adts && !(d->adts = wuffs_aacframe__adts_header__alloc())) {
      return wuffs_base__make_status(aac_pcm_memory_detail);
    }
    wuffs_aacframe__adts_header* header = d->adts;
    const char* error = NULL;
    size_t skip = 0;
    static const uint32_t rates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                       22050, 16000, 12000, 11025, 8000, 7350};
    static const unsigned channels[8] = {0, 1, 2, 3, 4, 5, 6, 8};
    if (!wuffs_aacframe__adts_header__parse(
            header, wuffs_base__make_slice_u8((uint8_t*)*packet, *size))) {
      error = aac_pcm_adts_detail;
    } else if (wuffs_aacframe__adts_header__object_type(header) != 2) {
      error = wuffs_aac__error__unsupported_aac_spectral_frame;
    } else {
      uint32_t rate = rates[wuffs_aacframe__adts_header__rate_index(header) % 13];
      unsigned layout = wuffs_aacframe__adts_header__channel_configuration(header) & 7;
      skip = wuffs_aacframe__adts_header__header_length(header);
      if (rate != format->core_rate || (layout && channels[layout] != format->core_channels)) {
        error = aac_pcm_changed_detail;
      } else if (skip > *size) {
        error = aac_pcm_adts_detail;
      }
    }
    if (error) return wuffs_base__make_status(error);
    *packet += skip;
    *size -= skip;
  }
  while (*size && !(*packet)[*size - 1]) --*size;
  if (!d->blocks && !(d->blocks = wuffs_aacframe__adif_header__alloc())) {
    return wuffs_base__make_status(aac_pcm_memory_detail);
  }
  if (!wuffs_aacframe__adif_header__audio_in_block(
          d->blocks, wuffs_base__make_slice_u8((uint8_t*)*packet, *size), 0)) {
    return wuffs_base__make_status(aac_pcm_no_audio_detail);
  }
  return wuffs_base__make_status(NULL);
}

// The Wuffs decode of one raw_data_block into d->words. A framed block
// fills the packet. An unframed one (ADIF, LATM) starts at bit start_bit of
// src and ends by end_bit (0: the end of src); *bits then receives its
// length through its END element. An unframed block without an audio
// element gives aac_pcm_no_audio_detail and its length, before decoding.
static inline wuffs_base__status aac_pcm_words(struct aac_pcm_decoder* d, const uint8_t* src,
                                               size_t size, uint64_t start_bit,
                                               uint64_t end_bit, uint64_t* bits) {
  wuffs_base__slice_u8 data = wuffs_base__make_slice_u8((uint8_t*)src, size);
  wuffs_base__slice_u8 pcm = wuffs_base__make_slice_u8(d->words, d->words_size);
  if (!bits) return wuffs_aac__decoder__decode(d->decoder, data, pcm);
  if (!d->blocks && !(d->blocks = wuffs_aacframe__adif_header__alloc())) {
    return wuffs_base__make_status(aac_pcm_memory_detail);
  }
  if (!wuffs_aacframe__adif_header__audio_in_block(d->blocks, data, start_bit)) {
    uint64_t end = wuffs_aacframe__adif_header__block_end(d->blocks);
    if (end > start_bit && (!end_bit || end <= end_bit) && end <= (uint64_t)size * 8) {
      *bits = end - start_bit;
      return wuffs_base__make_status(aac_pcm_no_audio_detail);
    }
  }
  wuffs_base__status status =
      wuffs_aac__decoder__decode_unframed(d->decoder, data, start_bit, end_bit, pcm);
  if (!status.repr) *bits = wuffs_aac__decoder__consumed_bits(d->decoder);
  return status;
}

// After a scan, replay the last two complete units with their original
// noise state before any more PCM is needed. There are no PCM callbacks.
static inline wuffs_base__status aac_pcm_drain(struct aac_pcm_decoder* d) {
  if (d->pending) {
    wuffs_aac__decoder__restore_pns_state(d->decoder, d->saved[d->front].state);
    while (d->pending) {
      struct aac_pcm_saved* s = &d->saved[d->front];
      uint64_t bits;
      wuffs_base__status status = aac_pcm_words(d, s->bytes, s->size, 0, s->end_bit,
                                               s->end_bit ? &bits : NULL);
      if (status.repr) return status;
      d->front ^= 1;
      --d->pending;
    }
  }
  return wuffs_base__make_status(NULL);
}

// Survey skipped LC units in the same decoder. Packet syntax and noise
// generation belong to Wuffs. Only a history hit on this very open file,
// container, track and packet can omit the syntax pass.
static inline wuffs_base__status aac_pcm_advance(struct aac_pcm_decoder* d,
                                                 const uint8_t* src, size_t size,
                                                 uint64_t start_bit, uint64_t end_bit,
                                                 uint64_t* bits) {
  wuffs_base__status status = wuffs_base__make_status(NULL);
  if (d->scan && !start_bit && (!bits || end_bit) && size <= AAC_PCM_MAX_PACKET_BYTES) {
    if (!d->saved) d->saved = malloc(2 * sizeof *d->saved);
    // Lack of scratch space only costs time. Keep synthesizing the prefix.
    if (d->saved) {
      uint32_t before = wuffs_aac__decoder__pns_state(d->decoder);
      uint32_t after;
      bool hit = d->token && aac_history_step(d->token, d->key, true, &after);
      if (hit) {
        wuffs_aac__decoder__restore_pns_state(d->decoder, after);
      } else {
        wuffs_aac__decoder__scan_lc(d->decoder, true);
        status = aac_pcm_words(d, src, size, start_bit, end_bit, bits);
        wuffs_aac__decoder__scan_lc(d->decoder, false);
        if (status.repr) return status;
      }
      if (hit || wuffs_aac__decoder__all_channels_present(d->decoder)) {
        if (!hit && d->token) {
          after = wuffs_aac__decoder__pns_state(d->decoder);
          aac_history_step(d->token, d->key, false, &after);
        }
        if (d->pending == 2) {
          d->front ^= 1;
          --d->pending;
        }
        struct aac_pcm_saved* s = &d->saved[(d->front + d->pending++) & 1];
        s->state = before;
        s->end_bit = end_bit;
        s->size = size;
        memcpy(s->bytes, src, size);
        return status;
      }
      // An omitted channel retains its old overlap indefinitely. Resolve
      // the preceding complete units, then synthesize this sparse unit.
      wuffs_aac__decoder__restore_pns_state(d->decoder, before);
    }
  }
  if (d->pending) status = aac_pcm_drain(d);
  if (!status.repr) status = aac_pcm_words(d, src, size, start_bit, end_bit, bits);
  if (!status.repr && d->token && wuffs_aac__decoder__all_channels_present(d->decoder)) {
    uint32_t after = wuffs_aac__decoder__pns_state(d->decoder);
    aac_history_step(d->token, d->key, false, &after);
  }
  return status;
}

static inline wuffs_base__status aac_pcm_decode_block(struct aac_pcm_decoder* d,
                                                      const struct aac_pcm_format* format,
                                                      const uint8_t* packet, size_t size,
                                                      uint64_t start_bit, uint64_t end_bit,
                                                      uint64_t* bits) {
  wuffs_base__status status = wuffs_base__make_status(NULL);
  if (!bits) status = aac_pcm_block(d, format, &packet, &size);
  if (!status.repr) status = aac_pcm_advance(d, packet, size, start_bit, end_bit, bits);
  if (!status.repr && format->sbr_output &&
      wuffs_aac__decoder__sbr_info(d->decoder, 0, AAC_PCM_SBR_MODE, 0) != format->sbr_mode) {
    status = wuffs_base__make_status(aac_pcm_changed_detail);
  }
  if (!status.repr) ++d->units;
  return status;
}

// Decode one access unit into d->words: format->frame samples of
// format->channels channels. A restarted decoder decides implicit SBR anew
// from its first access unit; a different decision fails.
static inline wuffs_base__status aac_pcm_decode(struct aac_pcm_decoder* d,
                                                const struct aac_pcm_format* format,
                                                const uint8_t* packet, size_t size) {
  return aac_pcm_decode_block(d, format, packet, size, 0, 0, NULL);
}

// Decode the unframed raw_data_block that starts at bit start_bit of src
// (ADIF, LATM) as aac_pcm_decode does, and give its length in bits in
// *bits, also for a block without an audio element (which gives
// aac_pcm_no_audio_detail).
static inline wuffs_base__status aac_pcm_decode_unframed(struct aac_pcm_decoder* d,
                                                         const struct aac_pcm_format* format,
                                                         const uint8_t* src, size_t size,
                                                         uint64_t start_bit, uint64_t end_bit,
                                                         uint64_t* bits) {
  return aac_pcm_decode_block(d, format, src, size, start_bit, end_bit, bits);
}

static inline bool aac_pcm_no_audio(wuffs_base__status status) {
  return status.repr == aac_pcm_no_audio_detail;
}

// Skip the scan for a short prefix. Unsigned subtraction also covers
// origins before zero.
static inline bool aac_pcm_seek_prefix(const struct aac_pcm_format* format,
                                        int64_t origin_ns, int64_t skip_end) {
  return skip_end <= origin_ns ||
         (uint64_t)skip_end - (uint64_t)origin_ns <=
             UINT64_C(1000000000) * AAC_PCM_SEEK_PREFIX_UNITS * format->frame / format->rate;
}

// The Wuffs decoder's status for access units that need a tool it lacks,
// such as SBR for a program of more than eight channels.
static inline bool aac_pcm_unsupported(wuffs_base__status status) {
  return status.repr == wuffs_aac__error__unsupported_aac_spectral_frame;
}

static const char aac_pcm_unsupported_detail[] =
    "This AAC audio needs a tool that the viewer does not decode, such as SBR in a "
    "program of more than eight channels.";

// Decode a track's first access unit from fresh decoder state, as FFmpeg's
// decoder first sees it. False when the unit needs a tool that the Wuffs
// decoder lacks, which makes the track unsupported. *libfaac reports whether
// the unit has libfaac's name in a fill element, as FFmpeg's decoder reads it.
// aac_pcm_probe_format also decides implicit SBR in *format, which then
// gives the decoded rate, frame and channels.
static inline wuffs_base__status aac_pcm_probe_block(struct aac_pcm_format* format,
                                                     const uint8_t* config, size_t config_size,
                                                     const uint8_t* packet, size_t size,
                                                     bool* libfaac, uint64_t start_bit,
                                                     uint64_t end_bit, bool unframed) {
  struct aac_pcm_decoder d = {0};
  uint64_t bits = 0;
  wuffs_base__status status = aac_pcm_open(&d, format, config, config_size);
  if (!status.repr && !unframed) status = aac_pcm_block(&d, format, &packet, &size);
  if (!status.repr) {
    status = aac_pcm_words(&d, packet, size, start_bit, end_bit, unframed ? &bits : NULL);
  }
  *libfaac = !status.repr && wuffs_aac__decoder__libfaac_signature(d.decoder);
  if (d.decoder && !aac_pcm_no_audio(status) && format->sbr_output && format->sbr_mode == 2) {
    uint64_t mode = wuffs_aac__decoder__sbr_info(d.decoder, 0, AAC_PCM_SBR_MODE, 0);
    if (mode != 2) {
      format->sbr_mode = (uint8_t)mode;
      if (!aac_pcm_format_mode(format, d.decoder)) {
        status = wuffs_base__make_status(wuffs_aac__error__unsupported_aac_spectral_frame);
      }
    }
  }
  aac_pcm_close(&d);
  return status;
}

static inline bool aac_pcm_probe_format(struct aac_pcm_format* format, const uint8_t* config,
                                        size_t config_size, const uint8_t* packet, size_t size,
                                        bool* libfaac) {
  return !aac_pcm_unsupported(
      aac_pcm_probe_block(format, config, config_size, packet, size, libfaac, 0, 0, false));
}

// aac_pcm_probe_format for an unframed block at bit start_bit of src (ADIF,
// LATM). Returns the decode's status: an unsupported tool, a block without
// an audio element (which decides nothing), or the decode's own result.
static inline wuffs_base__status aac_pcm_probe_unframed(struct aac_pcm_format* format,
                                                        const uint8_t* config,
                                                        size_t config_size, const uint8_t* src,
                                                        size_t size, uint64_t start_bit,
                                                        uint64_t end_bit) {
  bool libfaac;
  return aac_pcm_probe_block(format, config, config_size, src, size, &libfaac, start_bit,
                             end_bit, true);
}

static inline bool aac_pcm_probe(const struct aac_pcm_format* format, const uint8_t* config,
                                 size_t config_size, const uint8_t* packet, size_t size,
                                 bool* libfaac) {
  struct aac_pcm_format copy = *format;
  return aac_pcm_probe_format(&copy, config, config_size, packet, size, libfaac);
}

// The speakers that presentations of more than two channels target.
enum aac_pcm_speakers {
  AAC_PCM_SPEAKERS_ENDPOINT,  // The default render endpoint's mix format.
  AAC_PCM_SPEAKERS_STEREO,    // Downmix to stereo.
  AAC_PCM_SPEAKERS_SURROUND,  // Pass up to eight channels through.
};

// Force the speakers for presentations opened from now on, or return to
// the endpoint's (and the environment's) with AAC_PCM_SPEAKERS_ENDPOINT.
void aac_pcm_force_speakers(enum aac_pcm_speakers speakers);

// The speakers, as a Windows speaker mask, that presentations opened now
// may pass channels through to: when forced, else when
// MOONSHOT_AUDIO_SPEAKERS is "stereo" (FL and FR) or "surround" (all 18
// named speakers), else the default multimedia render endpoint's
// shared-mode mix format: its dwChannelMask when extensible, else FC for
// one channel and FL and FR for two. Stereo when the endpoint cannot be
// queried or reports no mask.
uint32_t aac_pcm_speakers(void);
// A playback producer owns one ring or preview cache across all its loops.
// Keep the original layout there, including across default endpoint changes.
void aac_pcm_pin_worker_speakers(void);
#ifdef WUFFS_VIEWER_WAVE
void aac_pcm_pin_analysis_speakers(void);
bool aac_pcm_analysis_worker(void);
#endif

#ifdef AAC_PCM_IMPLEMENTATION
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include "speaker-mask.h"
#pragma comment(lib, "ole32.lib")

static volatile LONG aac_pcm_forced_speakers = AAC_PCM_SPEAKERS_ENDPOINT;

void aac_pcm_force_speakers(enum aac_pcm_speakers speakers) {
  InterlockedExchange(&aac_pcm_forced_speakers, (LONG)speakers);
}

// The endpoint's mix format speakers, or 0.
static uint32_t aac_pcm_endpoint_speakers(void) {
  static const GUID enumerator_clsid =
      {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
  static const GUID enumerator_iid =
      {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
  static const GUID client_iid =
      {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
  HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  uint32_t speakers = 0;
  IMMDeviceEnumerator* devices = NULL;
  IMMDevice* device = NULL;
  IAudioClient* client = NULL;
  WAVEFORMATEX* mix = NULL;
  // A thread already in a single-threaded apartment can still query.
  if ((SUCCEEDED(com) || com == RPC_E_CHANGED_MODE) &&
      SUCCEEDED(CoCreateInstance(&enumerator_clsid, NULL, CLSCTX_ALL, &enumerator_iid,
                                 (void**)&devices)) &&
      SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(devices, eRender, eMultimedia,
                                                            &device)) &&
      SUCCEEDED(IMMDevice_Activate(device, &client_iid, CLSCTX_ALL, NULL, (void**)&client)) &&
      SUCCEEDED(IAudioClient_GetMixFormat(client, &mix)) && mix) {
    speakers = mix_speaker_mask(mix);
  }
  if (mix) CoTaskMemFree(mix);
  if (client) IAudioClient_Release(client);
  if (device) IMMDevice_Release(device);
  if (devices) IMMDeviceEnumerator_Release(devices);
  if (SUCCEEDED(com)) CoUninitialize();
  return speakers;
}

static __declspec(thread) bool aac_pcm_worker;
static __declspec(thread) uint32_t aac_pcm_worker_mask;

#ifdef WUFFS_VIEWER_WAVE
// Only the dedicated analysis worker calls this. Never query or alter
// a render device, including for a new layout in a chained stream.
static __declspec(thread) bool aac_pcm_analysis;
void aac_pcm_pin_analysis_speakers(void) {
  aac_pcm_worker = true;
  aac_pcm_worker_mask = 0x3FFFF;
  aac_pcm_analysis = true;
}
bool aac_pcm_analysis_worker(void) { return aac_pcm_analysis; }
#endif

void aac_pcm_pin_worker_speakers(void) {
  aac_pcm_worker = true;
}

static uint32_t aac_pcm_query_speakers(void) {
  enum { STEREO = 0x3, ALL = 0x3FFFF };
  LONG forced = InterlockedCompareExchange(&aac_pcm_forced_speakers, 0, 0);
  if (forced != AAC_PCM_SPEAKERS_ENDPOINT) {
    return forced == AAC_PCM_SPEAKERS_SURROUND ? ALL : STEREO;
  }
  char value[16];
  DWORD n = GetEnvironmentVariableA("MOONSHOT_AUDIO_SPEAKERS", value, sizeof value);
  if (n && n < sizeof value) {
    if (!_stricmp(value, "stereo")) return STEREO;
    if (!_stricmp(value, "surround")) return ALL;
  }
  uint32_t speakers = aac_pcm_endpoint_speakers();
  return speakers ? speakers : STEREO;
}

uint32_t aac_pcm_speakers(void) {
  if (!aac_pcm_worker) return aac_pcm_query_speakers();
  if (!aac_pcm_worker_mask) aac_pcm_worker_mask = aac_pcm_query_speakers();
  return aac_pcm_worker_mask;
}
#endif

// Whether a layout of channels passes through to speakers: up to eight
// channels whose FFmpeg mask names only speakers among them, of which there
// are more than two.
static inline bool aac_pcm_passes_through(unsigned channels, uint64_t layout,
                                          uint32_t speakers) {
  return channels > 2 && channels <= AAC_PCM_MAX_OUTPUT_CHANNELS &&
         aac_downmix_popcount(speakers) > 2 && !(layout & ~(uint64_t)speakers) &&
         aac_downmix_popcount(layout) == channels;
}

// FFmpeg's mono-to-stereo matrix: front center to both fronts at -3 dB.
static inline void aac_pcm_upmix_matrix(struct aac_downmix_matrix* m) {
  memset(m, 0, sizeof *m);
  m->inputs = 1;
  m->layout = AAC_DOWNMIX_BIT(AAC_DOWNMIX_FC);
  m->coefficient[0][0] = m->coefficient[1][0] =
      (int32_t)lrintf((float)(AAC_DOWNMIX_SQRT1_2 * 32768));
}

// A later segment can have fewer speakers than a stream's original
// surround layout. Keep each named position and explicitly silence unused
// ones. Segments that need other speakers arrive already mixed to L/R.
struct aac_pcm_placement {
  unsigned from, to;
  unsigned slot[AAC_PCM_MAX_OUTPUT_CHANNELS];
};

static inline bool aac_pcm_placement_init(struct aac_pcm_placement* place,
                                          unsigned from, unsigned to) {
  unsigned in = audio_pcm_channels(from), out = audio_pcm_channels(to);
  uint32_t mask = in == 1 ? 4 : in == 2 ? 3 : audio_pcm_mask(from);
  uint32_t target = audio_pcm_mask(to);
  if (!in || in > out || out > AAC_PCM_MAX_OUTPUT_CHANNELS || (mask & ~target) ||
      (target >> 18) || aac_downmix_popcount(mask) != in ||
      aac_downmix_popcount(target) != out) return false;
  place->from = from;
  place->to = to;
  for (unsigned bit = 0; bit < 18; ++bit) {
    if (mask & (1u << bit))
      place->slot[aac_downmix_index(mask, bit)] = aac_downmix_index(target, bit);
  }
  return true;
}

static inline bool aac_pcm_place(const struct aac_pcm_placement* place, const int16_t* pcm,
                                  size_t frames, int64_t pts, audio_emit_pcm emit, void* context) {
  unsigned in = audio_pcm_channels(place->from), out = audio_pcm_channels(place->to);
  if (frames > AAC_PCM_CHUNK) return false;
  int16_t expanded[AAC_PCM_CHUNK * AAC_PCM_MAX_OUTPUT_CHANNELS];
  memset(expanded, 0, frames * out * sizeof *expanded);
  for (size_t i = 0; i < frames; ++i) {
    for (unsigned j = 0; j < in; ++j) expanded[i * out + place->slot[j]] = pcm[i * in + j];
  }
  return emit(context, expanded, frames, place->to, pts);
}

// Presentation of interleaved S16 frames at the source rate. Resampled output
// frame k is presented k / 48 kHz after the track's first presented sample,
// so a seek keeps the frame grid of continuous playback.
struct aac_pcm_output {
  unsigned channels;   // Channels in.
  unsigned presented;  // Channels emitted.
  // The emitted layout: audio_emit_pcm's channels argument, which carries
  // FFmpeg's mask when more than two channels pass through.
  unsigned layout;
  uint32_t rate;
  unsigned groups;     // Resampler runs, none at 48 kHz.
  wuffs_aac__resampler* resampler[AAC_PCM_MAX_GROUPS];
  wuffs_aac__fractional_resampler* fractional;  // A single group at an unlisted FLAC rate.
  audio_continue keep_going;
  void* keep_context;
  wuffs_aac__downmixer* downmixer;  // NULL when channels pass through.
  int16_t* pcm;        // AAC_PCM_CHUNK frames in, for aac_pcm_present.
  int16_t* resampled;  // AAC_PCM_CHUNK frames from the resamplers.
  uint8_t* bytes;      // AAC_PCM_CHUNK frames as little-endian bytes.
  uint8_t* staging;    // One group of AAC_PCM_CHUNK frames.
  int16_t* mixed;      // AAC_PCM_CHUNK stereo frames.
  int64_t origin_ns;
  bool active;
  bool restarted;  // The next run follows a skip.
};

static inline void aac_pcm_output_close(struct aac_pcm_output* out) {
  for (unsigned g = 0; g < AAC_PCM_MAX_GROUPS; ++g) free(out->resampler[g]);
  free(out->fractional);
  free(out->downmixer);
  free(out->pcm);
  memset(out, 0, sizeof *out);
}

// Prepare to present channels at rate. matrix, unless NULL, names the
// layout and FFmpeg's stereo downmix, which applies unless it is an identity
// or the channels pass through to surround speakers (aac_pcm_speakers).
// Returns NULL or an error message.
static inline const char* aac_pcm_output_for_speakers(struct aac_pcm_output* out, uint32_t rate,
    unsigned channels, const struct aac_downmix_matrix* matrix, uint32_t speakers) {
  aac_pcm_output_close(out);
  bool mix = matrix && !matrix->identity;
  bool through = mix && aac_pcm_passes_through(channels, matrix->layout, speakers);
  if (through) mix = false;
#ifdef WUFFS_VIEWER_WAVE
  if (mix && aac_pcm_analysis_worker()) return "Waveform source layout cannot pass through.";
#endif
  if (!channels || channels > AAC_PCM_MAX_CHANNELS ||
      (!mix && channels > AAC_PCM_MAX_OUTPUT_CHANNELS)) {
    return "Unsupported audio channel count.";
  }
  out->channels = channels;
  out->presented = mix ? 2 : channels;
  out->layout = through ? AUDIO_PCM_LAYOUT(channels, (uint32_t)matrix->layout) : out->presented;
  out->rate = rate;
  out->groups = rate == AAC_PCM_SAMPLE_RATE
      ? 0 : (channels + AAC_PCM_GROUP_CHANNELS - 1) / AAC_PCM_GROUP_CHANNELS;
  size_t frame = (size_t)AAC_PCM_CHUNK * channels;
  size_t group = (size_t)AAC_PCM_CHUNK * AAC_PCM_GROUP_CHANNELS * 2;
  size_t stereo = (size_t)AAC_PCM_CHUNK * 2;
  // One block: pcm, resampled, mixed, bytes, staging.
  out->pcm = malloc(frame * 2 * sizeof(int16_t) + stereo * sizeof(int16_t) + frame * 2 + group);
  if (!out->pcm) return "Could not allocate audio buffers.";
  out->resampled = out->pcm + frame;
  out->mixed = out->resampled + frame;
  out->bytes = (uint8_t*)(out->mixed + stereo);
  out->staging = out->bytes + frame * 2;
  if (!wuffs_aac__resampler_has_bank(rate)) {
    if (!rate || rate > 0x200000 || out->groups != 1) return "Unsupported resampling format.";
    // The filter rows are written on demand. A short segment should not
    // have to clear the entire cache at every format change.
    size_t size = sizeof__wuffs_aac__fractional_resampler();
    out->fractional = malloc(size);
    if (!out->fractional ||
        wuffs_aac__fractional_resampler__initialize(out->fractional, size, WUFFS_VERSION,
            WUFFS_INITIALIZE__LEAVE_INTERNAL_BUFFERS_UNINITIALIZED).repr) {
      return "Could not allocate the fractional audio resampler.";
    }
  } else {
    for (unsigned g = 0; g < out->groups; ++g) {
      out->resampler[g] = wuffs_aac__resampler__alloc();
      if (!out->resampler[g]) return "Could not allocate the audio resampler.";
    }
  }
  if (mix) {
    out->downmixer = wuffs_aac__downmixer__alloc();
    if (!out->downmixer) return "Could not allocate the audio downmixer.";
    wuffs_base__status status = wuffs_aac__downmixer__configure(out->downmixer, channels, 2);
    for (unsigned i = 0; i < 2 && !status.repr; ++i) {
      for (unsigned j = 0; j < channels && !status.repr; ++j) {
        status = wuffs_aac__downmixer__set_coefficient(out->downmixer, i, j,
                                                       (uint32_t)matrix->coefficient[i][j]);
      }
    }
    if (status.repr) return status.repr;
  }
  return NULL;
}

static inline const char* aac_pcm_output_open(struct aac_pcm_output* out, uint32_t rate,
                                              unsigned channels,
                                              const struct aac_downmix_matrix* matrix) {
  uint32_t speakers = channels > 2 && matrix && !matrix->identity ? aac_pcm_speakers() : 0;
  return aac_pcm_output_for_speakers(out, rate, channels, matrix, speakers);
}

// Whether the output runs through resamplers, which take the last warm-up
// unit after a restart as history.
static inline bool aac_pcm_resampling(const struct aac_pcm_output* out) {
  return out->groups != 0;
}

static inline bool aac_pcm_resampled_ns(const struct aac_pcm_output* r, uint64_t frame, int64_t* pts) {
  uint64_t sec = frame / AAC_PCM_SAMPLE_RATE;
  if (sec >= (uint64_t)(INT64_MAX / INT64_C(1000000000))) return false;
  int64_t offset = (int64_t)sec * INT64_C(1000000000) +
                   (int64_t)(frame % AAC_PCM_SAMPLE_RATE) * INT64_C(1000000000) / AAC_PCM_SAMPLE_RATE;
  if (r->origin_ns > INT64_MAX - offset) return false;
  *pts = r->origin_ns + offset;
  return true;
}

// Emit frames at the output rate, downmixed when the output mixes.
static inline enum audio_decode_result aac_pcm_emit(struct aac_pcm_output* out,
                                                    const int16_t* pcm, size_t frames,
                                                    int64_t pts, audio_emit_pcm emit,
                                                    void* context, const char** detail) {
  if (out->downmixer) {
    size_t values = frames * out->channels;
    for (size_t i = 0; i < values; ++i) {
      out->bytes[2 * i] = (uint8_t)(uint16_t)pcm[i];
      out->bytes[2 * i + 1] = (uint8_t)((uint16_t)pcm[i] >> 8);
    }
    uint8_t* mixed = out->staging;  // Free between pulls.
    uint64_t count = wuffs_aac__downmixer__mix(
        out->downmixer, wuffs_base__make_slice_u8(mixed, frames * 4),
        wuffs_base__make_slice_u8(out->bytes, values * 2));
    if (count != frames) {
      *detail = "The audio downmix failed.";
      return AUDIO_DECODE_ERROR;
    }
    for (size_t i = 0; i < frames * 2; ++i) {
      out->mixed[i] = (int16_t)(uint16_t)(mixed[2 * i] | (mixed[2 * i + 1] << 8));
    }
    pcm = out->mixed;
  }
  // One decoded block can yield several PCM callbacks. Fractional
  // resampling already polls before every pull, including the final drain.
  if (out->keep_going && !out->fractional && !out->keep_going(out->keep_context))
    return AUDIO_DECODE_STOPPED;
  return emit(context, pcm, frames, out->layout, pts) ? AUDIO_DECODE_COMPLETE
                                                         : AUDIO_DECODE_STOPPED;
}

// Push frames into every group's run, silence when pcm is NULL, or finish
// the runs when frames is SIZE_MAX.
static inline wuffs_base__status aac_pcm_push(struct aac_pcm_output* out, const int16_t* pcm,
                                              size_t frames) {
  unsigned channels = out->channels;
  for (unsigned g = 0; g < out->groups; ++g) {
    wuffs_base__status status;
    if (frames == SIZE_MAX) {
      status = out->fractional ? wuffs_aac__fractional_resampler__finish(out->fractional)
                               : wuffs_aac__resampler__finish(out->resampler[g]);
    } else {
      unsigned first = g * AAC_PCM_GROUP_CHANNELS;
      unsigned width = channels - first < AAC_PCM_GROUP_CHANNELS ? channels - first
                                                                 : AAC_PCM_GROUP_CHANNELS;
      uint8_t* p = out->staging;
      for (size_t f = 0; f < frames; ++f) {
        for (unsigned c = 0; c < width; ++c, p += 2) {
          uint16_t value = pcm ? (uint16_t)pcm[f * channels + first + c] : 0;
          p[0] = (uint8_t)value;
          p[1] = (uint8_t)(value >> 8);
        }
      }
      wuffs_base__slice_u8 input = wuffs_base__make_slice_u8(out->staging, frames * width * 2);
      status = out->fractional ? wuffs_aac__fractional_resampler__push(out->fractional, input)
                               : wuffs_aac__resampler__push(out->resampler[g], input);
    }
    if (status.repr) return status;
  }
  return wuffs_base__make_status(NULL);
}

// Push frames (see aac_pcm_push), then emit every output frame the input
// determines. A run holds at most one access unit between calls.
static inline enum audio_decode_result aac_pcm_resample(struct aac_pcm_output* out,
                                                        const int16_t* pcm, size_t frames,
                                                        audio_emit_pcm emit, void* context,
                                                        const char** detail) {
  unsigned channels = out->channels;
  // The longest fractional filters need more history. Each call carries at
  // most 1024 audio frames or 1442 silent frames of restart history.
  while (out->fractional && frames > 512 && frames != SIZE_MAX) {
    enum audio_decode_result step = aac_pcm_resample(out, pcm, 512, emit, context, detail);
    if (step != AUDIO_DECODE_COMPLETE) return step;
    if (pcm) pcm += 512 * channels;
    frames -= 512;
  }
  if (frames) {
    wuffs_base__status status = aac_pcm_push(out, pcm, frames);
    if (status.repr) {
      *detail = status.repr;
      return AUDIO_DECODE_ERROR;
    }
  }
  if (frames == SIZE_MAX) out->active = false;
  for (;;) {
    // One 1 Hz input frame spans 48000 output frames. A stop request
    // must not wait for an entire input block to drain.
    if (out->fractional && out->keep_going && !out->keep_going(out->keep_context)) {
      return AUDIO_DECODE_STOPPED;
    }
    uint64_t next = out->fractional ? wuffs_aac__fractional_resampler__next_output_frame(out->fractional)
                                    : wuffs_aac__resampler__next_output_frame(out->resampler[0]);
    size_t count = 0;
    for (unsigned g = 0; g < out->groups; ++g) {
      unsigned first = g * AAC_PCM_GROUP_CHANNELS;
      unsigned width = channels - first < AAC_PCM_GROUP_CHANNELS ? channels - first
                                                                 : AAC_PCM_GROUP_CHANNELS;
      wuffs_base__slice_u8 dst = wuffs_base__make_slice_u8(out->staging, (size_t)AAC_PCM_CHUNK * width * 2);
      uint64_t pulled = out->fractional ? wuffs_aac__fractional_resampler__pull(out->fractional, dst)
                                        : wuffs_aac__resampler__pull(out->resampler[g], dst);
      if (g && pulled != count) {
        *detail = "The audio resampler runs disagree.";
        return AUDIO_DECODE_ERROR;
      }
      count = (size_t)pulled;
      const uint8_t* p = out->staging;
      for (size_t f = 0; f < count; ++f) {
        for (unsigned c = 0; c < width; ++c, p += 2) {
          out->resampled[f * channels + first + c] = (int16_t)(uint16_t)(p[0] | (p[1] << 8));
        }
      }
    }
    if (!count) return AUDIO_DECODE_COMPLETE;
    int64_t pts;
    if (!aac_pcm_resampled_ns(out, next, &pts)) {
      *detail = "Audio exceeds the playback clock range.";
      return AUDIO_DECODE_ERROR;
    }
    enum audio_decode_result step = aac_pcm_emit(out, out->resampled, count, pts, emit, context, detail);
    if (step != AUDIO_DECODE_COMPLETE) return step;
  }
}

// The silent frames that start a run after a skip: at least the resampling
// filter's length. Its first output frames, which precede the seek, then fall
// between the chunk boundaries of continuous playback, and a run of only the
// final unit has enough frames to end where continuous playback ends.
static inline uint64_t aac_pcm_restart_lead(uint32_t rate) {
  // Smallest even length >= 32 / min(1, 0.97 * 48000 / rate).
  return rate <= 46560 ? 32 : 2 * (((uint64_t)rate + 2909) / 2910);
}

// Present S16 frames, the presentation's samples from position on, which
// begin at begin_ns. At most AAC_PCM_CHUNK frames per call. 48 kHz samples go
// straight to emit. Other rates feed the resampler runs, which a call starts
// at position when none is active.
static inline enum audio_decode_result aac_pcm_present_s16(
    struct aac_pcm_output* out, const int16_t* pcm, uint32_t frames, uint64_t position,
    int64_t begin_ns, audio_emit_pcm emit, void* context, const char** detail) {
  if (!out->groups) return aac_pcm_emit(out, pcm, frames, begin_ns, emit, context, detail);
  if (!out->active) {
    uint64_t lead = aac_pcm_restart_lead(out->rate);
    if (!out->restarted) lead = 0;
    if (lead > position) lead = position;
    for (unsigned g = 0; g < out->groups; ++g) {
      unsigned width = out->channels - g * AAC_PCM_GROUP_CHANNELS;
      if (width > AAC_PCM_GROUP_CHANNELS) width = AAC_PCM_GROUP_CHANNELS;
      wuffs_base__status status = out->fractional
          ? wuffs_aac__fractional_resampler__start(out->fractional, out->rate, width, position - lead)
          : wuffs_aac__resampler__start(out->resampler[g], out->rate, width, position - lead);
      if (status.repr) {
        *detail = status.repr;
        return AUDIO_DECODE_ERROR;
      }
    }
    out->active = true;
    out->restarted = false;
    if (lead) {
      enum audio_decode_result step =
          aac_pcm_resample(out, NULL, (size_t)lead, emit, context, detail);
      if (step != AUDIO_DECODE_COMPLETE) return step;
    }
  }
  return aac_pcm_resample(out, pcm, frames, emit, context, detail);
}

// Present decoded Q24 words [start, start + frames), rounded to S16. At most
// AAC_PCM_CHUNK frames per call.
static inline enum audio_decode_result aac_pcm_present(
    struct aac_pcm_output* out, const uint8_t* words, uint32_t start, uint32_t frames,
    uint64_t position, int64_t begin_ns, audio_emit_pcm emit, void* context,
    const char** detail) {
  size_t start_word = (size_t)start * out->channels;
  for (size_t k = 0; k < (size_t)frames * out->channels; ++k) {
    out->pcm[k] = aac_pcm_quantize_q24(words + ((start_word + k) * 4));
  }
  return aac_pcm_present_s16(out, out->pcm, frames, position, begin_ns, emit, context, detail);
}

// Flush active resampler runs.
static inline enum audio_decode_result aac_pcm_finish(struct aac_pcm_output* out,
                                                      audio_emit_pcm emit, void* context,
                                                      const char** detail) {
  if (!out->active) return AUDIO_DECODE_COMPLETE;
  return aac_pcm_resample(out, NULL, SIZE_MAX, emit, context, detail);
}

#endif
