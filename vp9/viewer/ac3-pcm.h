// AC-3 and E-AC-3 decoding shared by the viewer's Matroska and MP4 audio
// adapters, with the Wuffs AC-3 decoder (ac3/decoder.wuffs). A packet holds
// whole syncframes; the decoder groups them into FFmpeg's parser packets (an
// independent frame and its dependent frames) and decodes each to Q24 words
// in FFmpeg's channel order. Presentation is aac-pcm.h's: Q24 to S16, the
// Wuffs resampler onto 48 kHz and FFmpeg's stereo downmix for the channel
// mask, as FFmpeg 9.0.1 presents `-af aresample=48000 -ac 2`.
//
// Every packet must give the same samples per channel as the first one, as
// the adapters' timelines assume fixed frames, and the same layout. E-AC-3
// with enhanced coupling or a reduced sample rate is declined (as by FFmpeg).
//
// Include after aac-pcm.h and the Wuffs AC-3 declarations (wuffs-ac3.c).
// Exactly one viewer unit, mp4-audio.c, holds their implementation.
#ifndef MOONSHOT_VIEWER_AC3_PCM_H
#define MOONSHOT_VIEWER_AC3_PCM_H

enum {
  AC3_PCM_UNIT_SAMPLES = 1536,  // At most, per channel per unit.
  AC3_PCM_MAX_CHANNELS = 16,
  AC3_PCM_MAX_UNITS = 4,  // Per packet.
  AC3_PCM_MAX_PACKET_BYTES = AC3_PCM_MAX_UNITS * 8 * 4096,
};

static const char ac3_pcm_unsupported_detail[] =
    "E-AC-3 with enhanced coupling or a reduced sample rate is not supported.";

struct ac3_pcm_decoder {
  wuffs_ac3__decoder* decoder;
  uint8_t* unit;   // One unit's Q24 words.
  uint8_t* words;  // The packet's interleaved Q24 words.
  uint32_t samples;  // Per channel, in the last packet.
  // Fixed by the first unit with samples.
  uint32_t rate;
  unsigned channels;
  uint64_t mask;
};

static inline void ac3_pcm_close(struct ac3_pcm_decoder* d) {
  free(d->decoder);
  free(d->unit);
  free(d->words);
  memset(d, 0, sizeof *d);
}

// Start (or restart) decoding, keeping the layout already learned.
static inline const char* ac3_pcm_open(struct ac3_pcm_decoder* d) {
  size_t unit = (size_t)AC3_PCM_UNIT_SAMPLES * AC3_PCM_MAX_CHANNELS * 4;
  if (!d->decoder) d->decoder = wuffs_ac3__decoder__alloc();
  if (!d->unit) d->unit = malloc(unit);
  if (!d->words) d->words = malloc(unit * AC3_PCM_MAX_UNITS);
  if (!d->decoder || !d->unit || !d->words) return "Could not allocate the AC-3 decoder.";
  wuffs_ac3__decoder__flush(d->decoder);
  d->samples = 0;
  return NULL;
}

// Decode every unit of one packet. A seek may discard the words, while
// preserving sample counts, layout checks and exact future decoder state.
static inline const char* ac3_pcm_packet(struct ac3_pcm_decoder* d, const uint8_t* data,
                                        size_t size, bool discard) {
  d->samples = 0;
  size_t pos = 0;
  while (pos < size) {
    wuffs_ac3__decoder__find_unit(d->decoder, wuffs_base__make_slice_u8((uint8_t*)data + pos,
                                                                        size - pos), true);
    uint64_t offset = wuffs_ac3__decoder__unit_offset(d->decoder);
    uint64_t length = wuffs_ac3__decoder__unit_length(d->decoder);
    if (!length) break;
    wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)data + pos + offset, (size_t)length);
    wuffs_base__status status = discard
        ? wuffs_ac3__decoder__scan_unit(d->decoder, src)
        : wuffs_ac3__decoder__decode_unit(d->decoder, src, wuffs_base__make_slice_u8(
            d->unit, (size_t)AC3_PCM_UNIT_SAMPLES * AC3_PCM_MAX_CHANNELS * 4));
    pos += (size_t)(offset + length);
    if (status.repr == wuffs_ac3__error__unsupported_e_ac_3_feature) {
      return ac3_pcm_unsupported_detail;
    }
    if (status.repr) return status.repr;
    uint32_t n = wuffs_ac3__decoder__samples(d->decoder);
    if (!n) continue;
    unsigned channels = wuffs_ac3__decoder__channels(d->decoder);
    uint64_t mask = wuffs_ac3__decoder__channel_mask(d->decoder);
    uint32_t rate = wuffs_ac3__decoder__sample_rate(d->decoder);
    if (!d->channels) {
      d->channels = channels;
      d->mask = mask;
      d->rate = rate;
    } else if (channels != d->channels || mask != d->mask || rate != d->rate) {
      return "The AC-3 channel layout or rate changes mid-stream.";
    }
    if (d->samples + n > (uint32_t)AC3_PCM_UNIT_SAMPLES * AC3_PCM_MAX_UNITS) {
      return "Too many AC-3 frames in one packet.";
    }
    if (!discard)
      memcpy(d->words + (size_t)d->samples * channels * 4, d->unit, (size_t)n * channels * 4);
    d->samples += n;
  }
  return NULL;
}

static inline const char* ac3_pcm_decode(struct ac3_pcm_decoder* d, const uint8_t* data,
                                        size_t size) {
  return ac3_pcm_packet(d, data, size, false);
}

// The format of a track whose first packet is given, decoded by a fresh
// decoder: rate, samples per packet, channels and the stereo matrix. Returns
// NULL when the track plays, otherwise why not.
static inline const char* ac3_pcm_probe(const uint8_t* packet, size_t size,
                                        struct aac_pcm_format* format) {
  memset(format, 0, sizeof *format);
  struct ac3_pcm_decoder d = {0};
  const char* detail = ac3_pcm_open(&d);
  if (!detail) detail = ac3_pcm_decode(&d, packet, size);
  if (!detail && !d.samples) detail = "The first AC-3 packet gives no audio.";
  if (!detail) {
    format->rate = d.rate;
    format->frame = d.samples;
    format->channels = d.channels;
    format->presented = d.channels > 1 ? 2 : 1;
    format->core_rate = d.rate;
    format->core_channels = d.channels;
    format->core_mask = d.mask;
    if (d.channels > 1 && !aac_downmix_stereo_matrix(d.channels, d.mask, &format->matrix)) {
      detail = "FFmpeg does not downmix this AC-3 channel layout to stereo.";
    }
  }
  ac3_pcm_close(&d);
  return detail;
}

#endif
