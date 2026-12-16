// TrueHD and MLP decoding for the viewer's Matroska and MP4 adapters, with
// the Wuffs decoder (truehd/decoder.wuffs), which equals FFmpeg 9.0.1's
// mlpdec.
//
// FFmpeg parses a Matroska TrueHD track as one byte stream (mlp_parser with
// AVSTREAM_PARSE_FULL): access units follow each other across Blocks and
// laced frames, so the bytes of each packet join those left from the last
// before the units are split by their length fields. Each unit gives a fixed
// number of samples (40, 80 or 160 per channel by rate), so a packet's
// count varies with the units it completes. FFmpeg's mov demuxer does not
// parse an MP4 mlpa track: each sample reaches the decoder as a packet
// (truehd_pcm_decode_sample).
//
// FFmpeg decodes the largest presentation (all substreams up to the third;
// an Atmos substream is not decoded), and outputs S32 for more than 16 bits,
// otherwise S16: the 24-bit sample shifted left by 8 or right by 8.
// libswresample takes either to its S16 internal format as the sample
// shifted right by 8, then resamples every rate but 48 kHz, and `-ac 2` mixes
// two or more channels to stereo with FFmpeg's matrix for the channel mask.
//
// The format (rate, channels, mask) is fixed by the first unit that gives
// samples; a later change of format fails the track.
//
// Include after aac-pcm.h and the Wuffs TrueHD declarations.
#ifndef MOONSHOT_VIEWER_TRUEHD_PCM_H
#define MOONSHOT_VIEWER_TRUEHD_PCM_H

enum {
  TRUEHD_PCM_UNIT_SAMPLES = 160,  // At most, per channel per unit.
  TRUEHD_PCM_MAX_CHANNELS = 8,
  TRUEHD_PCM_MAX_UNIT_BYTES = 8190,
  TRUEHD_PCM_MAX_PACKET_BYTES = 512 * TRUEHD_PCM_MAX_UNIT_BYTES,
  // Per channel, from one packet: about 11 s at 192 kHz, and at most 32 MiB
  // of S16, however many units the packet holds.
  TRUEHD_PCM_MAX_SAMPLES = 1 << 21,
};

struct truehd_pcm_decoder {
  wuffs_truehd__decoder* decoder;
  bool truehd;     // A_TRUEHD, otherwise A_MLP.
  uint8_t* carry;  // Bytes not yet split into units, then the packet's.
  size_t carry_size;
  size_t carry_capacity;
  uint8_t* unit;   // One unit's words.
  int16_t* pcm;    // The packet's interleaved S16.
  size_t pcm_capacity;  // In samples per channel.
  uint32_t samples;  // Per channel, in the last packet.
  uint32_t units;    // Units completed by the last packet.
  // Set after a seek: units dropped until the decoder's restart give
  // silence, until the first unit that decodes.
  bool fill;
  // Fixed by the first unit with samples.
  uint32_t rate;
  unsigned channels;
  uint64_t mask;
};

static inline void truehd_pcm_close(struct truehd_pcm_decoder* d) {
  free(d->decoder);
  free(d->carry);
  free(d->unit);
  free(d->pcm);
  memset(d, 0, sizeof *d);
}

// Start (or restart, as after a seek) decoding, keeping the format learned.
static inline const char* truehd_pcm_open(struct truehd_pcm_decoder* d, bool truehd) {
  if (!d->decoder) d->decoder = wuffs_truehd__decoder__alloc();
  if (!d->unit) d->unit = malloc((size_t)TRUEHD_PCM_UNIT_SAMPLES * TRUEHD_PCM_MAX_CHANNELS * 4);
  if (!d->decoder || !d->unit) return "Could not allocate the TrueHD decoder.";
  d->truehd = truehd;
  wuffs_truehd__decoder__set_truehd(d->decoder, truehd);
  wuffs_truehd__decoder__flush(d->decoder);
  wuffs_truehd__decoder__reset_parser(d->decoder);
  d->carry_size = 0;
  d->samples = 0;
  d->units = 0;
  d->fill = false;
  return NULL;
}

// Append a packet to the bytes left from the last one.
static inline const char* truehd_pcm_append(struct truehd_pcm_decoder* d, const uint8_t* data,
                                            size_t size) {
  if (size > TRUEHD_PCM_MAX_PACKET_BYTES) return "A TrueHD packet is too large.";
  if (d->carry_size + size > d->carry_capacity) {
    size_t capacity = d->carry_size + size + TRUEHD_PCM_MAX_UNIT_BYTES;
    uint8_t* grown = realloc(d->carry, capacity);
    if (!grown) return "Could not allocate the TrueHD packet buffer.";
    d->carry = grown;
    d->carry_capacity = capacity;
  }
  memcpy(d->carry + d->carry_size, data, size);
  d->carry_size += size;
  return NULL;
}

// Keep the bytes from at on for the next packet.
static inline void truehd_pcm_keep(struct truehd_pcm_decoder* d, size_t at) {
  memmove(d->carry, d->carry + at, d->carry_size - at);
  d->carry_size -= at;
}

// Room in d->pcm for n more samples per channel after d->samples.
static inline const char* truehd_pcm_reserve(struct truehd_pcm_decoder* d, uint32_t n) {
  size_t need = (size_t)d->samples + n;
  if (need > (size_t)TRUEHD_PCM_MAX_SAMPLES) return "A TrueHD packet holds too many samples.";
  if (need <= d->pcm_capacity) return NULL;
  size_t capacity = d->pcm_capacity ? d->pcm_capacity : (size_t)64 * TRUEHD_PCM_UNIT_SAMPLES;
  while (capacity < need) capacity *= 2;
  int16_t* grown = realloc(d->pcm, capacity * TRUEHD_PCM_MAX_CHANNELS * sizeof *d->pcm);
  if (!grown) return "Could not allocate the TrueHD output.";
  d->pcm = grown;
  d->pcm_capacity = capacity;
  return NULL;
}

// Restart decoding where counting left off (a seek): the units keep being
// split where they were, and the decoder is flushed, so that it waits for
// its next restart as FFmpeg's does after a seek. The units it drops until
// then give silence (d->fill).
static inline void truehd_pcm_restart(struct truehd_pcm_decoder* d) {
  wuffs_truehd__decoder__flush(d->decoder);
  d->fill = true;
}

// Append the samples of the unit just decoded to d->pcm (S16). While
// d->fill is set, a unit the decoder drops (as while it waits for a restart
// after a seek) gives the unit's samples of silence instead, which keeps the
// timeline.
static inline const char* truehd_pcm_take(struct truehd_pcm_decoder* d) {
  const char* detail;
  uint32_t n = wuffs_truehd__decoder__samples(d->decoder);
  if (!n) {
    uint32_t nominal = wuffs_truehd__decoder__unit_samples(d->decoder);
    if (d->fill && d->channels && nominal <= TRUEHD_PCM_UNIT_SAMPLES) {
      detail = truehd_pcm_reserve(d, nominal);
      if (detail) return detail;
      memset(d->pcm + (size_t)d->samples * d->channels, 0,
             (size_t)nominal * d->channels * sizeof *d->pcm);
      d->samples += nominal;
    }
    return NULL;
  }
  unsigned channels = wuffs_truehd__decoder__channels(d->decoder);
  uint64_t mask = wuffs_truehd__decoder__channel_mask(d->decoder);
  uint32_t rate = wuffs_truehd__decoder__sample_rate(d->decoder);
  if (!d->channels) {
    d->channels = channels;
    d->mask = mask;
    d->rate = rate;
  } else if (channels != d->channels || mask != d->mask || rate != d->rate) {
    return "The TrueHD channel layout or rate changes mid-stream.";
  }
  if (channels < 1 || channels > TRUEHD_PCM_MAX_CHANNELS || n > TRUEHD_PCM_UNIT_SAMPLES) {
    return "Unsupported TrueHD channel count.";
  }
  detail = truehd_pcm_reserve(d, n);
  if (detail) return detail;
  // The 24-bit sample, shifted right by 8 (arithmetically) to S16.
  int16_t* out = d->pcm + (size_t)d->samples * channels;
  for (size_t k = 0; k < (size_t)n * channels; ++k) {
    const uint8_t* p = d->unit + 4 * k;
    uint32_t word = p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
                    ((uint32_t)p[3] << 24);
    out[k] = (int16_t)(uint16_t)(word >> 8);
  }
  d->samples += n;
  d->fill = false;
  return NULL;
}

// Decode every unit that a packet completes into d->pcm (S16, interleaved).
// While d->fill is set, a unit the decoder drops (as while it waits for a
// restart after a seek) gives the unit's samples of silence instead, which
// keeps the timeline. Returns NULL or an error.
static inline const char* truehd_pcm_decode(struct truehd_pcm_decoder* d, const uint8_t* data,
                                            size_t size) {
  d->samples = 0;
  d->units = 0;
  const char* detail = truehd_pcm_append(d, data, size);
  if (detail) return detail;
  size_t pos = 0;
  for (;;) {
    wuffs_truehd__decoder__find_unit(
        d->decoder, wuffs_base__make_slice_u8(d->carry + pos, d->carry_size - pos), false);
    uint64_t offset = wuffs_truehd__decoder__unit_offset(d->decoder);
    uint64_t length = wuffs_truehd__decoder__unit_length(d->decoder);
    if (!length) {
      pos += (size_t)offset;
      break;
    }
    wuffs_base__status status = wuffs_truehd__decoder__decode_unit(
        d->decoder,
        wuffs_base__make_slice_u8(d->carry + pos + offset, (size_t)length),
        wuffs_base__make_slice_u8(d->unit,
                                  (size_t)TRUEHD_PCM_UNIT_SAMPLES * TRUEHD_PCM_MAX_CHANNELS * 4));
    pos += (size_t)(offset + length);
    if (status.repr) return status.repr;
    d->units++;
    detail = truehd_pcm_take(d);
    if (detail) return detail;
  }
  truehd_pcm_keep(d, pos);
  return NULL;
}

// Decode an MP4 sample: FFmpeg's mov demuxer does not parse TrueHD, so the
// decoder takes each sample as a packet. mlp_decode_frame consumes one unit
// (its length field) and libavcodec/decode.c gives it the rest of the packet
// again, until a unit fails: an error drops the rest of the packet. Units
// read bits past their end from the packet's next bytes, then zeros.
static inline const char* truehd_pcm_decode_sample(struct truehd_pcm_decoder* d,
                                                   const uint8_t* data, size_t size) {
  d->samples = 0;
  d->units = 0;
  for (size_t pos = 0; pos < size;) {
    uint64_t errors = wuffs_truehd__decoder__decode_errors(d->decoder);
    wuffs_base__status status = wuffs_truehd__decoder__decode_unit(
        d->decoder, wuffs_base__make_slice_u8((uint8_t*)data + pos, size - pos),
        wuffs_base__make_slice_u8(d->unit,
                                  (size_t)TRUEHD_PCM_UNIT_SAMPLES * TRUEHD_PCM_MAX_CHANNELS * 4));
    if (status.repr) return status.repr;
    if (wuffs_truehd__decoder__decode_errors(d->decoder) != errors) break;
    // Without an error the length field was at least 4 and within the rest.
    uint64_t length = wuffs_truehd__decoder__decoded_unit_length(d->decoder);
    if (length < 4 || length > size - pos) break;
    pos += (size_t)length;
    d->units++;
    const char* detail = truehd_pcm_take(d);
    if (detail) return detail;
  }
  return NULL;
}

// The channels of a TrueHD channel assignment (dmlp, major sync): FFmpeg's
// thd_chancount summed over its bits.
static inline unsigned truehd_pcm_assignment_channels(uint32_t assignment) {
  static const uint8_t count[13] = {2, 1, 1, 2, 2, 2, 2, 1, 1, 2, 2, 1, 1};
  unsigned n = 0;
  for (unsigned i = 0; i < 13; ++i) n += (assignment >> i & 1) ? count[i] : 0;
  return n;
}

// The samples per channel of the units a packet completes, from their
// lengths and the latest major sync alone, without decoding them.
static inline const char* truehd_pcm_count(struct truehd_pcm_decoder* d, const uint8_t* data,
                                           size_t size) {
  d->samples = 0;
  d->units = 0;
  const char* detail = truehd_pcm_append(d, data, size);
  if (detail) return detail;
  size_t pos = 0;
  for (;;) {
    wuffs_truehd__decoder__find_unit(
        d->decoder, wuffs_base__make_slice_u8(d->carry + pos, d->carry_size - pos), false);
    uint64_t offset = wuffs_truehd__decoder__unit_offset(d->decoder);
    uint64_t length = wuffs_truehd__decoder__unit_length(d->decoder);
    if (!length) {
      pos += (size_t)offset;
      break;
    }
    pos += (size_t)(offset + length);
    d->units++;
    d->samples += wuffs_truehd__decoder__unit_samples(d->decoder);
  }
  truehd_pcm_keep(d, pos);
  return NULL;
}

// The format of a track from its first packets, decoded by a fresh decoder
// until a unit gives samples: rate, unit (MP4: sample) size, channels and
// the stereo matrix. next(context, &data, &size) gives the next packet,
// false at the end. With mp4 each packet is an unparsed sample (truehd_pcm_decode_sample)
// and the decoder starts from initial_channels (the dmlp box's, as FFmpeg's
// does); otherwise the packets form one byte stream (Matroska). Returns NULL
// when the track plays, otherwise why not.
static inline const char* truehd_pcm_probe(bool truehd, bool mp4, unsigned initial_channels,
                                           bool (*next)(void*, const uint8_t**, size_t*),
                                           void* context, struct aac_pcm_format* format) {
  memset(format, 0, sizeof *format);
  struct truehd_pcm_decoder d = {0};
  const char* detail = truehd_pcm_open(&d, truehd);
  if (!detail && mp4) {
    wuffs_truehd__decoder__set_initial_channels(d.decoder, initial_channels);
  }
  const uint8_t* data;
  size_t size;
  while (!detail && !d.channels && next(context, &data, &size)) {
    detail = mp4 ? truehd_pcm_decode_sample(&d, data, size) : truehd_pcm_decode(&d, data, size);
  }
  if (!detail && !d.channels) detail = "The TrueHD track gives no audio.";
  if (!detail) {
    format->rate = d.rate;
    // An MP4 sample may hold several units: its samples are the frame.
    format->frame = mp4 ? d.samples : wuffs_truehd__decoder__unit_samples(d.decoder);
    format->channels = d.channels;
    format->presented = d.channels > 1 ? 2 : 1;
    format->core_rate = d.rate;
    format->core_channels = d.channels;
    format->core_mask = d.mask;
    if (d.channels > 1 && !aac_downmix_stereo_matrix(d.channels, d.mask, &format->matrix)) {
      detail = "FFmpeg does not downmix this TrueHD channel layout to stereo.";
    }
  }
  truehd_pcm_close(&d);
  return detail;
}

#endif
