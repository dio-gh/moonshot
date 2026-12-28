// MP4 and QuickTime sound tracks other than AAC: uncompressed PCM, G.711,
// ADPCM, Opus and MP3. Included by mp4-audio.c, whose track timing helpers it shares.
//
// PCM follows FFmpeg 9.0.1 (libavformat/mov.c). The sample entry gives the
// format (mp4/sound.wuffs). When the sample table has a single time-to-sample
// entry of duration 1, FFmpeg reads each chunk as samples_in_chunk frames of
// frame_bytes, whatever the sample sizes say (QuickTime's version 0 and 1
// descriptions count frames, not bytes), and each frame lasts one media tick.
// Otherwise each sample is a packet of size / frame_bytes frames. The frames
// play back to back. An edit starts the presentation at its media time and
// ends it after the least of the edit's duration, the mdhd duration and the
// sample table total, as for AAC; without an edit the presentation starts
// with the first frame. Samples convert to S16 as pcm-s16.h describes.
//
// Opus follows "Encapsulation of Opus in ISO Base Media File Format"
// (version 1.0, 4.3 and 4.4): every packet is decoded, and the edit list
// alone trims the decoded samples. The presentation starts at the edit's
// media time and lasts its segment duration. The dOps PreSkip is
// informative only; without an edit list, which the encapsulation requires,
// the presentation starts after the pre-skip, as in Ogg and WebM. FFmpeg
// differs: it skips the pre-skip whatever the edit says, so a track whose
// edit starts at media time 0 loses its first PreSkip samples, and it does
// not end the presentation with the edit. dOps converts to an OpusHead
// (big-endian fields to little-endian ones) for the WebM reader's decoders.
//
// MP3 ('.mp3' entries and mp4a with object type 0x69 or 0x6B) decodes with
// the Wuffs mp3 package (mp3-audio.h). FFmpeg parses MP3 tracks into frames
// (libavformat/mov.c sets full parsing), so every frame of a sample decodes
// in turn, and its frames play back to back. The presentation is trimmed as
// for PCM: from the edit's media time to the least of the edit's duration,
// the mdhd duration and the sample table total. The sampling frequency and
// channel count come from the first frame, as FFmpeg's decoder reports them.
//
// Microsoft and IMA ADPCM ("ms" 0x0002 and 0x0011, 'ima4') decode with the
// Wuffs adpcm package, each packet's frames in turn as FFmpeg's
// adpcm_decode_frame takes them (pcm-s16.h), and play back to back. Packets
// are samples, or in chunk mode (as for PCM) mov_build_index's cuts of each
// chunk: one frame a packet from 160 samples a frame, else whole frames up to
// 1024 samples, or without a frame size 1024 samples of the sample size.
// Without an edit, every decoded frame plays. An explicit media edit
// trims both boundaries in decoded samples before resampling, even when
// the end falls inside a packet. FFmpeg leaves the last packet untrimmed.
// FLAC ('fLaC' entries with a dfLa box, "Encapsulation of FLAC in ISO Base
// Media File Format") decodes with the Wuffs flac package, configured from
// the dfLa STREAMINFO as FFmpeg's mov_read_dfla takes it (version 0, and
// STREAMINFO first). FFmpeg does not parse FLAC tracks, so a sample is one
// packet whose frames its decoder takes in turn, as for a Matroska Block
// (mkv-audio.c): a frame that fails ends the sample's frames, and its
// CRC-16 footer is not checked. The frames play back to back. For a track
// that keeps its format, the presentation is trimmed as for MP3, and a seek
// skips decoding the samples whose every block it skips, counting a sample's
// frames from its first frame header when the sample's duration agrees with
// that one frame. A frame that changes the sample rate or channel count is
// followed as FFmpeg's decoder follows it (RFC 9639 section 9;
// sound_flac_segmented): every sample decodes in turn and the decoded frames,
// not the sample table, place them, so an edit's length does not trim them.
// An edit that starts after 0, or a track timed by several edits
// (sound_edited), refuses such a frame. A seek of such a track decodes from
// the start, reading only the headers of the samples it skips when the
// sample's duration agrees with that one frame.
//
// ALAC ('alac' entries, whose alac box payload, after its version and
// flags, is the ALACSpecificConfig, as FFmpeg's extradata) decodes a sample
// at a time with the Wuffs alac package (pcm-s16.h), in the channel count,
// layout and sampling frequency the configuration gives, as FFmpeg's decoder
// takes them. A sample that fails to decode is dropped, as FFmpeg drops it.
// It is timed and trimmed as FLAC, and a seek skips decoding the samples it
// skips whose duration agrees with the frame length in their first header.
//
// A track with several edits, or an edit at another rate, is timed by its
// cursor as ISO 14496-12 8.6.6 presents it (sound_edited below); FFmpeg
// agrees only where its edit boundaries fall between units.
//
// A sample marked discard (overlapping track fragments) is decoded and
// presents nothing, as AV_PKT_FLAG_DISCARD drops its frame in FFmpeg's
// decoder; the frames that follow close up behind it. A sample of no bytes is
// skipped, as FFmpeg's command line drops empty packets. In a fragmented
// track without an edit FFmpeg trims no end (libavformat/mov.c sets the end
// discard only without track fragments): every frame decoded plays, so the
// frames are counted from the samples themselves, whatever their durations.
//
// All present in blocks of AAC_PCM_CHUNK frames on the presentation's grid,
// through aac-pcm.h's resampler and speaker presentation. A seek skips the
// blocks that end AAC_PCM_SEEK_PREROLL_SAMPLES before the requested instant,
// keeping the first block, which carries the track origin, and the last.
// PCM can skip reading them. MP3 retains a reservoir warm-up. Opus can
// resume only from complete decoder state on the same pinned track.

#include "pcm-s16.h"
#include "mp3-audio.h"
#include "flac-pcm.h"
#include "../../opus/native_opus.h"
#include "../../opus/opus_speaker_layout.h"

enum {
  SOUND_BLOCK = AAC_PCM_CHUNK,
  SOUND_MAX_PACKET_BYTES = 1 << 20,
  // Frames decoded from one MP3 sample; FFmpeg's parser would split more.
  SOUND_MP3_FRAMES = 64,
  // A seek decodes at least this many MP3 frames before the presented ones,
  // which covers the bit reservoir (at most 511 bytes) and the overlap.
  SOUND_MP3_WARM_FRAMES = 8,
};

// The samples of the frames that a sample holds, from their headers alone,
// counting those of the track's sampling frequency and channel count.
static uint32_t sound_mp3_count(wuffs_mp3__decoder* d, const uint8_t* packet, size_t size,
                                uint32_t rate, unsigned channels) {
  uint32_t frames = 0;
  size_t at = 0;
  const wuffs_base__slice_u8 all = wuffs_base__make_slice_u8((uint8_t*)packet, size);
  for (unsigned i = 0; i < SOUND_MP3_FRAMES; ++i) {
    uint32_t header = wuffs_mp3__decoder__header_at(d, all, at);
    uint32_t length = wuffs_mp3__decoder__frame_cut(d, all, at);
    if (!length) break;
    at += length;
    if (wuffs_mp3__decoder__header_sample_rate(d, header) == rate &&
        wuffs_mp3__decoder__header_channels(d, header) == channels) {
      frames += wuffs_mp3__decoder__header_samples(d, header);
    }
  }
  return frames;
}

// Decode the MP3 frames that a sample holds, one after another, into pcm.
// Frames that fail to decode, or change the sampling frequency or channel
// count, present nothing, as FFmpeg's decoder drops them.
static uint32_t sound_mp3_decode(wuffs_mp3__decoder* d, const uint8_t* packet, size_t size,
                                 uint32_t rate, unsigned channels, uint8_t* bytes,
                                 int16_t* pcm) {
  uint32_t frames = 0;
  size_t at = 0;
  const wuffs_base__slice_u8 all = wuffs_base__make_slice_u8((uint8_t*)packet, size);
  for (unsigned i = 0; i < SOUND_MP3_FRAMES; ++i) {
    size_t n = wuffs_mp3__decoder__frame_cut(d, all, at);
    if (!n) break;
    wuffs_base__status status = wuffs_mp3__decoder__decode(
        d, wuffs_base__make_slice_u8((uint8_t*)packet + at, n),
        wuffs_base__make_slice_u8(bytes, WUFFS_MP3__DECODER_DST_BYTES_MAX));
    at += n;
    if (status.repr || wuffs_mp3__decoder__sample_rate(d) != rate ||
        wuffs_mp3__decoder__channels(d) != channels) {
      continue;
    }
    uint32_t count = wuffs_mp3__decoder__samples(d);
    int16_t* out = pcm + (size_t)frames * channels;
    for (size_t k = 0; k < (size_t)count * channels; ++k) {
      out[k] = (int16_t)(uint16_t)(bytes[2 * k] | (bytes[2 * k + 1] << 8));
    }
    frames += count;
  }
  return frames;
}

struct sound_run {
  struct mp4_audio_track* track;
  struct aac_pcm_output out;
  audio_emit_pcm emit;
  void* context;
  unsigned channels;
  uint64_t frames;      // Presented frames N.
  uint64_t blocks;      // Blocks on the grid.
  uint64_t block;       // The block being filled.
  uint32_t filled;      // Its frames so far.
  int16_t* pcm;         // One block, interleaved.
  int64_t skip_end;     // Blocks ending at or before it are skipped.
  bool skipped;         // A block was skipped since the last presented one.
  const char** detail;
};

static uint32_t sound_block_frames(const struct sound_run* r, uint64_t block) {
  uint64_t left = r->frames - block * SOUND_BLOCK;
  return left < SOUND_BLOCK ? (uint32_t)left : SOUND_BLOCK;
}

// Whether a seek skips the block.
static bool sound_block_skipped(const struct sound_run* r, uint64_t block) {
  if (r->skip_end == INT64_MIN || !block || block + 1 >= r->blocks) return false;
  int64_t end_ns;
  if (!timestamp(r->track, block * SOUND_BLOCK + sound_block_frames(r, block), &end_ns)) {
    return false;
  }
  return end_ns <= r->skip_end;
}

static enum audio_decode_result sound_present_block(struct sound_run* r) {
  uint64_t position = r->block * SOUND_BLOCK;
  int64_t begin_ns;
  if (!timestamp(r->track, position, &begin_ns)) {
    *r->detail = "MP4 audio timestamp exceeds the playback clock range.";
    return AUDIO_DECODE_ERROR;
  }
  if (r->skipped) {
    r->skipped = false;
    r->out.restarted = true;
  }
  enum audio_decode_result step = aac_pcm_present_s16(&r->out, r->pcm, r->filled, position,
                                                      begin_ns, r->emit, r->context, r->detail);
  r->filled = 0;
  return step;
}

// Skip a block for a seek. Its pending resampler output precedes the seek,
// so the run is abandoned and restarts with the next presented block.
static void sound_skip(struct sound_run* r) {
  r->out.active = false;
  r->skipped = true;
}

// Take presented frames [position, position + count), which pcm holds
// interleaved. Frames arrive in order; those of skipped blocks never do.
static enum audio_decode_result sound_put(struct sound_run* r, uint64_t position,
                                          const int16_t* pcm, uint32_t count) {
  while (count) {
    uint64_t block = position / SOUND_BLOCK;
    if (block != r->block) {
      if (r->filled) {
        enum audio_decode_result step = sound_present_block(r);
        if (step != AUDIO_DECODE_COMPLETE) return step;
      }
      r->block = block;
    }
    uint32_t at = (uint32_t)(position % SOUND_BLOCK);
    uint32_t n = SOUND_BLOCK - at < count ? SOUND_BLOCK - at : count;
    if (at != r->filled) {
      *r->detail = "MP4 audio frames arrived out of order.";
      return AUDIO_DECODE_ERROR;
    }
    memcpy(r->pcm + (size_t)at * r->channels, pcm, (size_t)n * r->channels * sizeof *pcm);
    r->filled += n;
    pcm += (size_t)n * r->channels;
    position += n;
    count -= n;
    if (r->filled == sound_block_frames(r, block)) {
      enum audio_decode_result step = sound_present_block(r);
      if (step != AUDIO_DECODE_COMPLETE) return step;
      r->block = block + 1;
    }
  }
  return AUDIO_DECODE_COMPLETE;
}

// A FLAC track's decoder and the S16 frames of its last sample, in the
// format rate and channels. With follow set a sample may change the
// format, as FFmpeg follows it (RFC 9639 section 9).
struct sound_flac {
  wuffs_flac__decoder* decoder;
  uint8_t* cells;  // One decoded frame.
  size_t cells_size;
  uint32_t rate, depth;
  unsigned channels;
  bool follow;
  size_t resume;  // With follow: where a frame in another format starts, or 0.
  int16_t* pcm;
  size_t capacity;  // Frames of FLAC_PCM_MAX_CHANNELS.
};

// Decode every frame of a sample in turn into f->pcm. Returns the frames,
// or UINT32_MAX after setting *detail.
static uint32_t sound_flac_decode(struct sound_flac* f, const uint8_t* packet, size_t size,
                                  const char** detail) {
  uint32_t total = 0;
  size_t at = 0;
  f->resume = 0;
  // Fewer than 10 bytes left are too short for a frame and ignored, as
  // FFmpeg's decoder ignores them.
  while (size - at >= 10) {
    wuffs_base__status status = wuffs_flac__decoder__decode(
        f->decoder, wuffs_base__make_slice_u8((uint8_t*)packet + at, size - at),
        wuffs_base__make_slice_u8(f->cells, f->cells_size));
    if (status.repr) break;
    uint32_t rate = wuffs_flac__decoder__sample_rate(f->decoder);
    unsigned channels = wuffs_flac__decoder__channel_count(f->decoder);
    if (rate != f->rate || channels != f->channels) {
      if (!f->follow) {
        *detail = "An MP4 FLAC frame changes the sample rate or channel count.";
        return UINT32_MAX;
      }
      if (total) {
        f->resume = at;
        return total;
      }
      f->rate = rate;
      f->channels = channels;
    }
    uint32_t samples = wuffs_flac__decoder__samples_per_channel(f->decoder);
    if (total > UINT32_MAX / 2 - samples) break;
    if ((size_t)total + samples > f->capacity) {
      size_t capacity = 2 * ((size_t)total + samples);
      int16_t* grown = realloc(f->pcm, capacity * FLAC_PCM_MAX_CHANNELS * sizeof *grown);
      if (!grown) {
        *detail = "Could not allocate MP4 FLAC buffers.";
        return UINT32_MAX;
      }
      f->pcm = grown;
      f->capacity = capacity;
    }
    flac_pcm_to_s16(f->cells, f->channels, f->depth, samples, 0, samples,
                    f->pcm + (size_t)total * f->channels);
    total += samples;
    at += (size_t)wuffs_flac__decoder__frame_size(f->decoder);
  }
  return total;
}

// Media ticks to frames: one each in chunk mode, else rescaled.
static bool sound_frames(const struct mp4_audio_track* track, bool chunked, int64_t ticks,
                         int64_t* frames) {
  if (chunked) {
    *frames = ticks;
    return true;
  }
  return rescale(ticks, track->rate, track->info.timescale, frames);
}

// A packet's ADPCM frames, decoded into a buffer that grows to fit.
struct sound_adpcm {
  wuffs_adpcm__decoder decoder;
  int16_t* pcm;
  size_t capacity;
};

static bool sound_adpcm_decode(struct sound_adpcm* a, const mp4_sound* sound, unsigned channels,
                               const uint8_t* bytes, size_t size, uint32_t* frames) {
  size_t need = pcm_s16_adpcm_capacity(size, channels);
  if (need > a->capacity) {
    int16_t* grown = realloc(a->pcm, need * sizeof *grown);
    if (!grown) return false;
    a->pcm = grown;
    a->capacity = need;
  }
  // mov_parse_stsd_audio's block_align: the bytes per frame.
  size_t n = pcm_s16_adpcm_packet(&a->decoder, sound->format, bytes, size, channels,
                                  sound->block_bytes, 4, a->pcm, a->capacity);
  *frames = (uint32_t)n;
  return true;
}

// Present the frames [f, f + n) of the decoded media, which pcm holds, or
// for PCM read them from offset. Frames outside [m, m + N) are dropped.
struct sound_source {
  mp4_index* index;
  const mp4_sound* sound;
  uint8_t* bytes;
  int16_t* converted;
};

static enum audio_decode_result sound_packet(struct sound_run* r, struct sound_source* src,
                                             int64_t m, int64_t f, uint64_t n,
                                             const int16_t* pcm, uint64_t offset) {
  // Every count stays below 2^62, so the sums cannot overflow.
  int64_t lo = f > m ? f : m;
  int64_t hi = f + (int64_t)n;
  if (hi > m + (int64_t)r->frames) hi = m + (int64_t)r->frames;
  while (lo < hi) {
    // A single uncompressed chunk can cover the entire track.
    if (!pcm && r->out.keep_going && !r->out.keep_going(r->out.keep_context))
      return AUDIO_DECODE_STOPPED;
    uint64_t p = (uint64_t)(lo - m);
    uint64_t block = p / SOUND_BLOCK;
    uint64_t block_end = (block + 1) * SOUND_BLOCK;
    uint32_t k = (uint32_t)((uint64_t)(hi - lo) < block_end - p ? (uint64_t)(hi - lo)
                                                                 : block_end - p);
    if (sound_block_skipped(r, block)) {
      sound_skip(r);
    } else {
      const int16_t* frames;
      if (pcm) {
        frames = pcm + (size_t)(lo - f) * r->channels;
      } else {
        uint32_t fb = src->sound->frame_bytes;
        if (!mp4_index_read(src->index, offset + (uint64_t)(lo - f) * fb, src->bytes,
                            (size_t)k * fb)) {
          *r->detail = "Could not read MP4 PCM samples.";
          return AUDIO_DECODE_ERROR;
        }
        pcm_s16_convert(src->sound->format, src->bytes, (size_t)k * r->channels,
                        src->converted);
        frames = src->converted;
      }
      enum audio_decode_result step = sound_put(r, p, frames, k);
      if (step != AUDIO_DECODE_COMPLETE) return step;
    }
    lo += k;
  }
  return AUDIO_DECODE_COMPLETE;
}

// A track timed by its edits (edited_sound in mp4-audio.c) plays the
// cursor's units in turn, every one decoded. A unit marked discard presents
// nothing; the others present their frames inside their edit at their dts,
// and the frames between units, of an empty edit or a dwell, are silent
// (ISO 14496-12 8.6.6). Positions come from the ticks, rescaled, so units
// close up without drift. A PCM unit's frames are its bytes, or its chunk's
// frames, and a unit decoded short of its duration ends in silence. There
// is no Opus pre-skip: the edits alone trim the decoded samples. A FLAC
// unit's frames decode in turn; a frame that changes the format is refused.
struct sound_decoders {
  struct native_opus_stream* opus;
  wuffs_mp3__decoder* mp3;
  uint8_t* mp3_bytes;
  struct sound_flac* flac;
  struct sound_adpcm* adpcm;
  struct amr_stream* amr;
  wuffs_alac__decoder* alac;
  struct pcm_s16_alac_buffers* alac_buffers;
  size_t max_packet;  // The largest unit read, at least SOUND_MAX_PACKET_BYTES.
};

static enum audio_decode_result sound_edited(mp4_index* index, size_t number,
                                             struct sound_run* r, struct sound_source* src,
                                             struct sound_decoders* d, uint32_t rate,
                                             const struct aac_downmix_matrix* matrix,
                                             int64_t skip_before_ns, audio_continue keep_going,
                                             int64_t* first, int64_t* end) {
  struct mp4_audio_track* track = r->track;
  const mp4_track_info* info = &track->info;
  const unsigned channels = r->channels;
  const bool decoded = d->opus || d->mp3 || d->flac || d->adpcm || d->alac || d->amr;
  const size_t max_packet = d->max_packet > SOUND_MAX_PACKET_BYTES ? d->max_packet
                                                                   : SOUND_MAX_PACKET_BYTES;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  int16_t* silence = NULL;
  int16_t* ordered = NULL;
  mp4_cursor* cursor = NULL;
  mp4_sample sample;
  int next;
  track->rate = rate;
  track->frame = SOUND_BLOCK;
  track->ticks = 0;
  if (!info->timescale) goto timing;

  // The presented ticks [low, last) and whether units are chunks.
  bool found = false, chunks = false;
  int64_t last = 0;
  cursor = mp4_index_cursor(index, number);
  if (!cursor) {
    *r->detail = "Could not initialize the MP4 audio cursor.";
    return AUDIO_DECODE_ERROR;
  }
  while ((next = mp4_cursor_next(cursor, &sample)) > 0) {
    chunks = sample.chunk_unit;
    uint64_t trims = (uint64_t)sample.trim_start + sample.trim_end;
    if (sample.discard || !sample.size || trims >= sample.duration) continue;
    if (!found) track->low = sample.dts;
    found = true;
    last = sample.dts + (int64_t)(sample.duration - trims);
  }
  mp4_cursor_free(cursor);
  cursor = NULL;
  if (next < 0) {
    *r->detail = "Malformed MP4 audio sample table.";
    return AUDIO_DECODE_ERROR;
  }
  track->ticks = chunks ? 1
      : info->timescale % rate == 0 ? info->timescale / rate : 0;
  int64_t total = 0;
  if (found && !sound_frames(track, chunks, last - track->low, &total)) goto timing;
  r->frames = total > 0 ? (uint64_t)total : 0;
  r->blocks = (r->frames + SOUND_BLOCK - 1) / SOUND_BLOCK;
  if (!r->frames) return AUDIO_DECODE_NO_TRACK;
  if (!r->emit) {
    if (!timestamp(track, 0, first) || !timestamp(track, r->frames, end)) goto timing;
    return AUDIO_DECODE_COMPLETE;
  }

  *r->detail = aac_pcm_output_open(&r->out, rate, channels, matrix);
  if (*r->detail) return AUDIO_DECODE_ERROR;
  r->out.keep_going = keep_going;
  r->out.keep_context = r->context;
  if (!timestamp(track, 0, &r->out.origin_ns)) goto timing;
  if (skip_before_ns != INT64_MIN) {
    int64_t preroll = (int64_t)AAC_PCM_SEEK_PREROLL_SAMPLES * INT64_C(1000000000) / rate;
    r->skip_end = skip_before_ns > INT64_MIN + preroll ? skip_before_ns - preroll : INT64_MIN;
  }
  r->pcm = malloc((size_t)SOUND_BLOCK * channels * sizeof *r->pcm);
  size_t converted = d->mp3 ? (size_t)SOUND_MP3_FRAMES * 1152 : SOUND_BLOCK;
  src->converted = malloc(converted * channels * sizeof *src->converted);
  src->bytes = malloc(decoded ? max_packet : (size_t)SOUND_BLOCK * src->sound->frame_bytes);
  silence = calloc((size_t)SOUND_BLOCK * channels, sizeof *silence);
  if (d->opus && channels > 2) {
    ordered = malloc((size_t)OPUS_PLAY_MAX_PACKET_FRAMES * channels * sizeof *ordered);
  }
  if (!r->pcm || !src->converted || !src->bytes || !silence || (d->opus && channels > 2 && !ordered)) {
    *r->detail = "Could not allocate MP4 audio buffers.";
    goto done;
  }
  cursor = mp4_index_cursor(index, number);
  if (!cursor) {
    *r->detail = "Could not initialize the MP4 audio cursor.";
    goto done;
  }
  int64_t at = 0;  // Frames presented so far, silence included.
  while ((next = mp4_cursor_next(cursor, &sample)) > 0) {
    if (keep_going && !keep_going(r->context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    if (at >= (int64_t)r->frames) break;
    if (d->adpcm && sample.adpcm_restart) wuffs_adpcm__decoder__flush(&d->adpcm->decoder);
    if (!sample.size) continue;
    // The unit's decoded frames: PCM in place, else decoded into pcm.
    const int16_t* pcm = NULL;
    int64_t frames = 0;
    if (!decoded) {
      frames = sample.chunk_unit ? (int64_t)sample.duration
                                 : (int64_t)(sample.size / src->sound->frame_bytes);
    } else {
      if (sample.size > max_packet ||
          !mp4_index_read(index, sample.offset, src->bytes, sample.size)) {
        *r->detail = "Could not read an MP4 audio sample.";
        goto done;
      }
      uint32_t n;
      if (d->mp3) {
        n = sound_mp3_decode(d->mp3, src->bytes, sample.size, rate, channels, d->mp3_bytes,
                             src->converted);
        pcm = src->converted;
      } else if (d->flac) {
        n = sound_flac_decode(d->flac, src->bytes, sample.size, r->detail);
        if (n == UINT32_MAX) goto done;
        pcm = d->flac->pcm;
#ifdef WUFFS_VIEWER_CLASSIC
      } else if (d->amr) {
        n = amr_packet(d->amr, src->bytes, sample.size, &pcm);
        if (!n) {
          *r->detail = "Malformed or unsupported AMR sample.";
          goto done;
        }
#endif
      } else if (d->alac) {
        n = pcm_s16_alac_packet(d->alac, d->alac_buffers, src->bytes, sample.size);
        pcm = d->alac_buffers->pcm;
      } else if (d->adpcm) {
        if (!sound_adpcm_decode(d->adpcm, src->sound, channels, src->bytes, sample.size, &n)) {
          *r->detail = "Could not allocate MP4 ADPCM buffers.";
          goto done;
        }
        pcm = d->adpcm->pcm;
      } else {
        *r->detail = native_opus_stream_decode(d->opus, src->bytes, sample.size, &pcm, &n);
        if (*r->detail) goto done;
        if (ordered && n) {
          const uint8_t* order = opus_speaker_layouts[channels].wave_to_vorbis;
          for (size_t i = 0; i < (size_t)n * channels; i += channels) {
            for (unsigned c = 0; c < channels; ++c) ordered[i + c] = pcm[i + order[c]];
          }
          pcm = ordered;
        }
      }
      frames = n;
    }
    uint64_t trims = (uint64_t)sample.trim_start + sample.trim_end;
    if (sample.discard || trims >= sample.duration) continue;
    // The presented frames [begin, finish), and the first one's place in
    // the unit's frames.
    int64_t begin, finish, head;
    if (!sound_frames(track, chunks, sample.dts - track->low, &begin) ||
        !sound_frames(track, chunks, sample.dts + (int64_t)(sample.duration - trims) - track->low,
                      &finish) ||
        !sound_frames(track, chunks, sample.trim_start, &head)) {
      goto timing;
    }
    if (finish > (int64_t)r->frames) finish = (int64_t)r->frames;
    if (begin < at) {
      head += at - begin;
      begin = at;
    }
    enum audio_decode_result step = AUDIO_DECODE_COMPLETE;
    while (step == AUDIO_DECODE_COMPLETE && at < begin) {
      int64_t n = begin - at < SOUND_BLOCK ? begin - at : SOUND_BLOCK;
      step = sound_packet(r, src, 0, at, (uint64_t)n, silence, 0);
      at += n;
    }
    int64_t kept = frames - head < finish - begin ? frames - head : finish - begin;
    if (step == AUDIO_DECODE_COMPLETE && kept > 0) {
      step = pcm ? sound_packet(r, src, 0, at, (uint64_t)kept, pcm + (size_t)head * channels, 0)
                 : sound_packet(r, src, 0, at, (uint64_t)kept, NULL,
                                sample.offset + (uint64_t)head * src->sound->frame_bytes);
      at += kept;
    }
    while (step == AUDIO_DECODE_COMPLETE && at < finish) {
      int64_t n = finish - at < SOUND_BLOCK ? finish - at : SOUND_BLOCK;
      step = sound_packet(r, src, 0, at, (uint64_t)n, silence, 0);
      at += n;
    }
    if (step != AUDIO_DECODE_COMPLETE) {
      result = step;
      goto done;
    }
  }
  if (next < 0) {
    *r->detail = "Malformed MP4 audio sample table.";
    goto done;
  }
  if (r->filled) {
    result = sound_present_block(r);
    if (result != AUDIO_DECODE_COMPLETE) goto done;
  }
  result = aac_pcm_finish(&r->out, r->emit, r->context, r->detail);
  goto done;

timing:
  *r->detail = "Unsupported MP4 audio timing.";
  result = AUDIO_DECODE_ERROR;
done:
  mp4_cursor_free(cursor);
  free(src->bytes);
  src->bytes = NULL;
  free(silence);
  free(ordered);
  return result;
}

// A FLAC track whose sample rate or channel count changes (RFC 9639 section
// 9), as FFmpeg plays it: each sample decodes in turn, and the output
// follows the changes (flac_pcm_follow), its time running on from the
// track's start across them. The sample table times only the first
// format, so samples are placed by their decoded frames. A seek decodes
// from the start, reading only the headers of the samples it skips when
// each holds the one frame its duration shows; the last sample is always
// presented. Not for edited tracks.
static enum audio_decode_result sound_flac_segmented(mp4_index* index, size_t number,
                                                     struct mp4_audio_track* track,
                                                     struct sound_flac* fs, uint8_t* packet,
                                                     size_t max_packet, int64_t skip_before_ns,
                                                     audio_emit_pcm emit,
                                                     audio_continue keep_going, void* context,
                                                     int64_t* first, int64_t* end,
                                                     const char** detail) {
  struct flac_pcm_follower follow = {.depth = fs->depth, .emit = emit, .keep_going = keep_going,
                                     .context = context};
  struct aac_pcm_output out = {0};
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  mp4_cursor* cursor = NULL;
  int64_t skip_end = INT64_MIN;
  if (skip_before_ns != INT64_MIN) {
    int64_t preroll = (int64_t)AAC_PCM_SEEK_PREROLL_SAMPLES * INT64_C(1000000000) / track->rate;
    if (skip_before_ns > INT64_MIN + preroll) skip_end = skip_before_ns - preroll;
  }
  if (!timestamp(track, 0, &follow.zero_ns)) {
    *detail = "Unsupported MP4 audio timing.";
    goto done;
  }
  cursor = mp4_index_cursor(index, number);
  if (!cursor) {
    *detail = "Could not initialize the MP4 audio cursor.";
    goto done;
  }
  fs->follow = true;
  const uint32_t stream_rate = wuffs_flac__decoder__config_sample_rate(fs->decoder);
  fs->rate = stream_rate;
  fs->channels = wuffs_flac__decoder__config_channel_count(fs->decoder);
  uint64_t position = 0;
  bool skipped = false, held = false;
  mp4_sample sample, last = {0};
  uint64_t last_position = 0;
  int next;
  while ((next = mp4_cursor_next(cursor, &sample)) > 0) {
    if (keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    if (!sample.size || sample.discard) continue;  // A discarded sample presents nothing.
    if (sample.size > max_packet || !mp4_index_read(index, sample.offset, packet, sample.size)) {
      *detail = "Could not read an MP4 FLAC sample.";
      goto done;
    }
    uint32_t n, rate, block;
    unsigned channels;
    uint64_t coded;
    bool cold = (!emit || (skip_end != INT64_MIN && position)) && track->ticks &&
                flac_pcm_header_format(packet, sample.size, stream_rate, &rate, &channels, &block,
                                       &coded, NULL) &&
                sample.duration == (uint64_t)block * track->ticks;
    if (cold) {
      // Skipped unless it ends after the seek's preroll; decoded then.
      enum audio_decode_result step;
      if (!flac_pcm_follow(&follow, emit ? &out : NULL, rate, channels, position, &step,
                           detail)) {
        if (step != AUDIO_DECODE_COMPLETE) goto done;
        break;  // Play what came before the change, as for native FLAC.
      }
      int64_t end_ns;
      if (!flac_pcm_follower_time(&follow, position + block, &end_ns)) {
        *detail = "MP4 audio timestamp exceeds the playback clock range.";
        goto done;
      }
      if (!emit || end_ns <= skip_end) {
        out.active = false;
        skipped = held = true;
        last = sample;
        last_position = position;
        position += block;
        continue;
      }
    }
    // Each run of frames in one format in turn, as FFmpeg's decoder takes
    // the sample's frames.
    bool ended = false;
    uint64_t before = position;
    unsigned pieces = 0;
    held = false;
    for (size_t from = 0; from < sample.size;) {
      n = sound_flac_decode(fs, packet + from, sample.size - from, detail);
      if (n == UINT32_MAX) goto done;
      size_t resume = fs->resume;
      from = resume ? from + resume : sample.size;
      if (!n) continue;  // FFmpeg drops a frame that fails.
      ++pieces;
      enum audio_decode_result step;
      if (!flac_pcm_follow(&follow, emit ? &out : NULL, fs->rate, fs->channels, position, &step,
                           detail)) {
        if (step != AUDIO_DECODE_COMPLETE || !position) goto done;
        ended = true;
        break;
      }
      int64_t end_ns;
      if (!flac_pcm_follower_time(&follow, position + n, &end_ns)) {
        *detail = "MP4 audio timestamp exceeds the playback clock range.";
        goto done;
      }
      if (!emit || (position && end_ns <= skip_end)) {
        out.active = false;
        skipped = held = true;
        position += n;
        continue;
      }
      if (skipped) {
        skipped = false;
        out.active = false;
        out.restarted = true;
      }
      held = false;
      for (uint32_t done = 0; done < n;) {
        uint32_t k = n - done < SOUND_BLOCK ? n - done : SOUND_BLOCK;
        step = flac_pcm_present(&follow, &out, fs->pcm + (size_t)done * fs->channels, k,
                                position + done, detail);
        if (step != AUDIO_DECODE_COMPLETE) {
          result = step;
          goto done;
        }
        done += k;
      }
      position += n;
    }
    if (ended) break;
    // A final sample that a seek skips is presented again at the end, when
    // it holds one format.
    if (held) {
      held = pieces == 1;
      last = sample;
      last_position = before;
    }
  }
  if (next < 0) {
    *detail = "Malformed MP4 audio sample table.";
    goto done;
  }
  if (!emit) {
    if (!follow.open || !flac_pcm_follower_time(&follow, position, end)) {
      result = AUDIO_DECODE_NO_TRACK;
      goto done;
    }
    *first = follow.zero_ns;
    result = AUDIO_DECODE_COMPLETE;
    goto done;
  }
  if (held) {
    // A seek past the end still presents the final sample.
    if (!mp4_index_read(index, last.offset, packet, last.size)) {
      *detail = "Could not read an MP4 FLAC sample.";
      goto done;
    }
    uint32_t n = sound_flac_decode(fs, packet, last.size, detail);
    if (n == UINT32_MAX) goto done;
    enum audio_decode_result step;
    if (n && !flac_pcm_follow(&follow, &out, fs->rate, fs->channels, last_position, &step,
                              detail)) {
      goto done;
    }
    out.active = false;
    out.restarted = true;
    for (uint32_t done = 0; done < n;) {
      uint32_t k = n - done < SOUND_BLOCK ? n - done : SOUND_BLOCK;
      step = flac_pcm_present(&follow, &out, fs->pcm + (size_t)done * fs->channels, k,
                              last_position + done, detail);
      if (step != AUDIO_DECODE_COMPLETE) {
        result = step;
        goto done;
      }
      done += k;
    }
  }
  result = flac_pcm_finish(&follow, &out, detail);

done:
  mp4_cursor_free(cursor);
  aac_pcm_output_close(&out);
  return result;
}

typedef char sound_lookahead_budget[SOUND_MAX_PACKET_BYTES >= (int)MAX_PACKET_BYTES ? 1 : -1];

// The table pass does not know the length in advance. Grow only for
// observed spans, with the same cap and eligibility as fixed-frame tracks.
static bool append_sound_packet(struct mp4_audio_packet** own, size_t* capacity,
                                uint64_t ordinal, const mp4_sample* sample) {
  if (ordinal >= AAC_HISTORY_SHARED || sample->size > SOUND_MAX_PACKET_BYTES ||
      !dense_audio_packet(sample, ordinal)) return false;
  if (ordinal == *capacity) {
    size_t count = *capacity ? *capacity * 2 : 256;
    if (count > AAC_HISTORY_SHARED) count = AAC_HISTORY_SHARED;
    struct mp4_audio_packet* larger = realloc(*own, count * sizeof **own);
    if (!larger) return false;
    *capacity = count;
    *own = larger;
  }
  (*own)[ordinal] = (struct mp4_audio_packet){sample->offset, sample->size, sample->duration};
  return true;
}

static enum audio_decode_result run_sound(const struct mp4_audio_session* session,
                                          mp4_index* index, size_t number,
                                          struct mp4_audio_track* track, const mp4_sound* sound,
                                          int64_t skip_before_ns, audio_emit_pcm emit,
                                          audio_continue keep_going, void* context,
                                          int64_t* first, int64_t* end, const char** detail) {
  const mp4_track_info* info = &track->info;
  const bool opus = sound->format == MP4_SOUND_OPUS;
  MS_TRACE(AUDIO_MP4_SOUND, info->id, sound->format, skip_before_ns, index == NULL);
  const bool mp3 = sound->format == MP4_SOUND_MP3;
  const bool adpcm = pcm_s16_adpcm(sound->format);
  const bool flac = sound->format == MP4_SOUND_FLAC;
  const bool alac = sound->format == MP4_SOUND_ALAC;
  const bool amr = sound->format == MP4_SOUND_AMR_NB || sound->format == MP4_SOUND_AMR_WB;
  const bool decoded = opus || mp3 || adpcm || flac || alac || amr;
  struct amr_stream* speech = NULL;
  struct sound_adpcm adpcm_state = {0};
  wuffs_alac__decoder* alac_decoder = NULL;
  struct pcm_s16_alac_buffers alac_buffers = {0};
  struct sound_flac flac_state = {0};
  size_t max_packet = SOUND_MAX_PACKET_BYTES;
  wuffs_mp3__decoder* mp3_decoder = NULL;
  uint8_t* mp3_bytes = NULL;
  bool mp3_cold = false;  // A seek skipped decoding MP3 samples.
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct native_opus_stream* stream = NULL;
  struct sound_run r = {.track = track, .emit = emit, .context = context, .detail = detail,
                        .skip_end = INT64_MIN};
  struct sound_source src = {.index = index, .sound = sound};
  // Only an identical selection on a pinned handle can bypass the index.
  const struct mp4_cached_plan* direct = index ? NULL : session->cached;
  struct mp4_audio_window window = {.file = session->source};
  const struct mp4_audio_packet* packets = NULL;
  struct mp4_audio_packet* own = NULL;
  uint8_t dops[11 + 2 + 255];
  mp4_cursor* cursor = NULL;
  uint8_t* packet = NULL;
  int16_t* ordered = NULL;
  unsigned channels;
  uint32_t rate;
  uint64_t mask = 0;
  struct aac_downmix_matrix matrix;
  if (opus) {
    uint8_t head[19 + 2 + 255];
    size_t head_size = 0;
    if (direct) {
      if (info->config_size > sizeof direct->config || info->config_size > sizeof dops) {
        *detail = "Invalid cached MP4 Opus configuration.";
        goto done;
      }
      memcpy(dops, direct->config, info->config_size);
      window.file_size = (uint64_t)direct->file_size;
      packets = session->pool->packets;
    }
    if (info->config_size <= sizeof dops &&
        (direct || mp4_index_read(index, info->config_offset, dops, info->config_size))) {
      head_size = mp4_opus_head_from_dops(dops, info->config_size, head, sizeof head);
    }
    const char* error = "Invalid MP4 Opus configuration.";
    if (head_size) stream = native_opus_stream_open(head, head_size, &error);
    if (!stream) {
      *detail = error;
      goto done;
    }
    channels = native_opus_stream_channels(stream);
    unsigned family = native_opus_stream_family(stream);
    if (!((family == 0 && channels <= 2) || (family == 1 && channels <= OPUS_SPEAKER_CHANNELS)) ||
        !channels) {
      *detail = "MP4 Opus needs conventional mono, stereo or surround channels.";
      goto done;
    }
    rate = OPUS_PLAY_SAMPLE_RATE;
    mask = opus_speaker_layouts[channels].mask;
  } else if (mp3) {
    // The first frame's header gives the format.
    uint8_t head[4];
    mp4_sample first_sample;
    cursor = mp4_index_cursor(index, number);
    bool read = cursor && mp4_cursor_next(cursor, &first_sample) > 0 && first_sample.size >= 4 &&
                mp4_index_read(index, first_sample.offset, head, sizeof head);
    mp4_cursor_free(cursor);
    cursor = NULL;
    mp3_decoder = malloc(sizeof__wuffs_mp3__decoder());
    mp3_bytes = malloc(WUFFS_MP3__DECODER_DST_BYTES_MAX);
    if (!mp3_decoder || !mp3_bytes ||
        wuffs_mp3__decoder__initialize(mp3_decoder, sizeof__wuffs_mp3__decoder(), WUFFS_VERSION, 0)
            .repr) {
      *detail = "Could not allocate the MP3 decoder.";
      goto done;
    }
    wuffs_mp3__decoder__set_ffmpeg_rounding(mp3_decoder, mp3_audio_ffmpeg_rounding);
    uint32_t header = read ? wuffs_mp3__decoder__header_at(
                                 mp3_decoder, wuffs_base__make_slice_u8(head, 4), 0) : 0;
    rate = wuffs_mp3__decoder__header_sample_rate(mp3_decoder, header);
    channels = wuffs_mp3__decoder__header_channels(mp3_decoder, header);
    if (!rate) {
      *detail = "The MP4 MP3 track does not start with an MPEG audio frame.";
      goto done;
    }
    if (wuffs_mp3__decoder__header_layer(mp3_decoder, header) != 3) {
      *detail = "MPEG audio Layer I and II are not supported.";
      goto done;
    }
#ifdef WUFFS_VIEWER_CLASSIC
  } else if (amr) {
    // ISO base media audio sample entries may have placeholder
    // values. Both 'samr' and 'sawb' use 20 ms mono frames.
    const bool wide = sound->format == MP4_SOUND_AMR_WB;
    channels = 1;
    rate = wide ? 16000 : 8000;
    speech = amr_open(sound->amr_frames_per_sample, wide);
    if (!speech) {
      *detail = "Could not initialize the AMR decoder.";
      goto done;
    }
#endif
  } else if (adpcm) {
    channels = sound->channels;
    rate = sound->rate;
    // adpcm_decode_init: at most 6 channels of Microsoft ADPCM, 2 of IMA.
    unsigned most = sound->format == MP4_SOUND_ADPCM_MS ? 6 : 2;
    if (!pcm_s16_rate_supported(rate) || !channels || channels > most) {
      *detail = "MP4 ADPCM needs 1 or 2 channels (Microsoft ADPCM: up to 6) at 7.35 to 96, "
                "176.4, 192, 352.8 or 384 kHz.";
      goto done;
    }
    if (wuffs_adpcm__decoder__initialize(&adpcm_state.decoder, sizeof adpcm_state.decoder,
                                         WUFFS_VERSION, 0).repr) {
      *detail = "Could not initialize the ADPCM decoder.";
      goto done;
    }
  } else if (alac) {
    // The alac box payload: version and flags, then the ALACSpecificConfig.
    uint8_t cookie[4 + 24];
    alac_decoder = malloc(sizeof *alac_decoder);
    if (!alac_decoder ||
        wuffs_alac__decoder__initialize(alac_decoder, sizeof *alac_decoder, WUFFS_VERSION, 0)
            .repr) {
      *detail = "Could not allocate the ALAC decoder.";
      goto done;
    }
    if (info->config_size < sizeof cookie ||
        !mp4_index_read(index, info->config_offset, cookie, sizeof cookie) ||
        !wuffs_alac__decoder__set_config(alac_decoder, wuffs_base__make_slice_u8(cookie + 4, 24))) {
      *detail = "Invalid MP4 ALAC configuration.";
      goto done;
    }
    channels = wuffs_alac__decoder__num_channels(alac_decoder);
    rate = wuffs_alac__decoder__sample_rate(alac_decoder);
    mask = pcm_s16_alac_mask(channels);
    if (!pcm_s16_rate_supported(rate)) {
      *detail = "MP4 ALAC needs 7.35 to 96, 176.4, 192, 352.8 or 384 kHz.";
      goto done;
    }
    if (!pcm_s16_alac_alloc(&alac_buffers, alac_decoder)) {
      *detail = "Could not allocate MP4 ALAC buffers.";
      goto done;
    }
    // An uncompressed frame of 32-bit samples, and its headers.
    size_t bound = (size_t)wuffs_alac__decoder__max_frame_samples(alac_decoder) * channels * 4 +
                   64 * (size_t)channels + 64;
    if (bound > max_packet) max_packet = bound;
  } else if (flac) {
    // dfLa: version 0 and flags, then STREAMINFO's block header and body.
    uint8_t dfla[8 + 34];
    flac_state.decoder = malloc(sizeof__wuffs_flac__decoder());
    if (!flac_state.decoder ||
        wuffs_flac__decoder__initialize(flac_state.decoder, sizeof__wuffs_flac__decoder(),
                                        WUFFS_VERSION, 0).repr) {
      *detail = "Could not allocate the FLAC decoder.";
      goto done;
    }
    // Wuffs checks the FullBox, STREAMINFO and each metadata block extent.
    // Read only headers after STREAMINFO and bound seeks on large boxes.
    wuffs_flac__stream_parser dfla_parser;
    if (info->config_size < sizeof dfla ||
        !mp4_index_read(index, info->config_offset, dfla, sizeof dfla) ||
        wuffs_flac__stream_parser__initialize(&dfla_parser, sizeof dfla_parser, WUFFS_VERSION,
                                              0).repr ||
        wuffs_flac__stream_parser__mp4_block_header(
            &dfla_parser, wuffs_base__make_slice_u8(dfla, 8), info->config_size).repr ||
        wuffs_flac__decoder__configure(flac_state.decoder,
                                       wuffs_base__make_slice_u8(dfla + 8, 34)).repr) {
      *detail = "Invalid MP4 FLAC configuration.";
      goto done;
    }
    size_t pos = sizeof dfla;
    for (unsigned blocks = 1; pos < info->config_size; blocks++) {
      if (keep_going && !keep_going(context)) {
        result = AUDIO_DECODE_STOPPED;
        goto done;
      }
      uint8_t header[4];
      size_t remaining = info->config_size - pos;
      if (blocks >= 4096 || remaining < sizeof header || pos > UINT64_MAX - info->config_offset ||
          !mp4_index_read(index, info->config_offset + pos, header, sizeof header) ||
          wuffs_flac__stream_parser__mp4_block_header(
              &dfla_parser, wuffs_base__make_slice_u8(header, sizeof header), remaining).repr) {
        *detail = "Invalid or excessive MP4 FLAC metadata.";
        goto done;
      }
      pos += sizeof header + wuffs_flac__stream_parser__block_length(&dfla_parser);
    }
    // FFmpeg's decoder does not check the CRC-16 footer.
    wuffs_flac__decoder__set_options(flac_state.decoder, 1, 1);
    rate = flac_state.rate = wuffs_flac__decoder__config_sample_rate(flac_state.decoder);
    channels = flac_state.channels = wuffs_flac__decoder__config_channel_count(flac_state.decoder);
    flac_state.depth = wuffs_flac__decoder__config_bit_depth(flac_state.decoder);
    uint32_t max_block = wuffs_flac__decoder__config_max_block_size(flac_state.decoder);
    const char* unsupported = flac_pcm_format(rate, channels, flac_state.depth, &matrix);
    if (unsupported) {
      *detail = unsupported;
      goto done;
    }
    flac_state.cells_size = (size_t)max_block * FLAC_PCM_MAX_CHANNELS * 8;
    flac_state.cells = malloc(flac_state.cells_size);
    if (!flac_state.cells) {
      *detail = "Could not allocate MP4 FLAC buffers.";
      goto done;
    }
    // A verbatim frame of the largest block, and its header and footer.
    size_t bound = (size_t)max_block * channels * (flac_state.depth + 1) / 8 + 64 + 8 * channels;
    if (2 * bound > max_packet) max_packet = 2 * bound;
  } else {
    channels = sound->channels;
    rate = sound->rate;
    if (!pcm_s16_rate_supported(rate) || !channels || channels > AAC_PCM_MAX_CHANNELS ||
        sound->frame_bytes != channels * pcm_s16_bytes(sound->format)) {
      *detail = "MP4 PCM needs 1 to 64 channels at 7.35 to 96, 176.4, 192, 352.8 or 384 kHz.";
      goto done;
    }
  }
  if (channels > 1 && !flac && !aac_downmix_stereo_matrix(channels, mask, &matrix)) {
    *detail = "Moonshot cannot downmix this MP4 channel layout to stereo.";
    goto done;
  }
  if (edited_sound(info)) {
    struct sound_decoders decoders = {.opus = stream, .mp3 = mp3_decoder, .mp3_bytes = mp3_bytes,
                                      .adpcm = adpcm ? &adpcm_state : NULL, .alac = alac_decoder,
                                      .alac_buffers = &alac_buffers, .amr = speech,
                                      .flac = flac ? &flac_state : NULL, .max_packet = max_packet};
    r.channels = channels;
    result = sound_edited(index, number, &r, &src, &decoders, rate, channels > 1 ? &matrix : NULL,
                          skip_before_ns, keep_going, first, end);
    goto done;
  }

  // Pass 1: the frames in all, and whether FFmpeg reads whole chunks.
  bool edit = info->edit_start >= 0;
  const bool counted = info->fragmented && !edit;  // Frames counted from the samples.
  size_t frame_bytes = decoded ? 0 : sound->frame_bytes;
  size_t packet_bytes = decoded ? max_packet : SOUND_BLOCK * frame_bytes;
  packet = malloc(packet_bytes);
  if (!packet) {
    *detail = "Could not allocate MP4 audio buffers.";
    goto done;
  }
  if (!direct) cursor = decoded ? mp4_index_cursor(index, number)
                                : mp4_index_pcm_cursor(index, number);
  if (!direct && !cursor) {
    *detail = "Could not initialize the MP4 audio cursor.";
    goto done;
  }
  bool chunked = !decoded || adpcm;
  uint64_t samples = 0, total_ticks = 0, pcm_frames = 0;
  int64_t composition = 0, origin = 0;
  bool collect = opus && session->pool && !session->cached && !info->fragmented &&
                 info->descriptions == 1 && info->config_size <= MAX_CONFIG_BYTES;
  size_t capacity = 0;
  if (direct) {
    samples = direct->samples;
    total_ticks = direct->total_ticks;
    origin = direct->origin;
  }
  mp4_sample sample;
  int next = 0;
  bool flac_changes = false;  // A FLAC sample's header changes the format.
  while (cursor && (next = mp4_cursor_next(cursor, &sample)) > 0) {
    if (sample.chunk_unit || !(samples & 1023))
      MS_TRACE(AUDIO_MP4_SOUND_WALK, samples, sample.offset, sample.size, sample.duration);
    if ((sample.chunk_unit || !(samples & 1023)) && keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    // This planner counts samples from the first packet, so its zero
    // is the first PTS (including a fragment's initial decode time).
    // A changing offset cannot be represented by one continuous run.
    if (!samples) {
      composition = sample.pts - sample.dts;
      origin = sample.pts;
    } else if (sample.pts - sample.dts != composition) {
      *detail = "Changing composition offsets in an MP4 audio track.";
      goto done;
    }
    if (!sample.chunk_unit && sample.duration != 1) chunked = false;
    if (sample.chunk == UINT32_MAX) chunked = false;
    if (collect && !append_sound_packet(&own, &capacity, samples, &sample)) {
      free(own);
      own = NULL;
      collect = false;
    }
    total_ticks += sample.duration;
    samples += sample.chunk_unit ? sample.duration : 1;
    if (flac_changes || sample.discard || !sample.size) continue;
    if (flac) {
      uint8_t head[16];
      size_t k = sample.size < sizeof head ? (size_t)sample.size : sizeof head;
      uint32_t header_rate, block;
      unsigned header_channels;
      uint64_t coded;
      if (!mp4_index_read(index, sample.offset, head, k)) {
        *detail = "Could not read an MP4 audio sample.";
        goto done;
      }
      if (flac_pcm_header_format(head, k, rate, &header_rate, &header_channels, &block,
                                 &coded, NULL) &&
          (header_rate != rate || header_channels != channels)) {
        flac_changes = true;
        // Continue checking timing, even after a format change.
        continue;
      }
    }
    if (!decoded) {
      pcm_frames += sample.size / sound->frame_bytes;
    } else if (counted) {
      if (sample.size > max_packet ||
          !mp4_index_read(index, sample.offset, packet, sample.size)) {
        *detail = "Could not read an MP4 audio sample.";
        goto done;
      }
      if (flac) {
        uint32_t n = sound_flac_decode(&flac_state, packet, sample.size, detail);
        if (n == UINT32_MAX) goto done;
        pcm_frames += n;
#ifdef WUFFS_VIEWER_CLASSIC
      } else if (amr) {
        uint32_t n = amr_packet(speech, packet, sample.size, NULL);
        if (!n) {
          *detail = "Malformed or unsupported AMR sample.";
          goto done;
        }
        pcm_frames += n;
#endif
      } else if (alac) {
        pcm_frames += pcm_s16_alac_packet(alac_decoder, &alac_buffers, packet, sample.size);
      } else {
        // ADPCM counts its frames below.
        pcm_frames += adpcm ? 0
                    : mp3   ? sound_mp3_count(mp3_decoder, packet, sample.size, rate, channels)
                            : native_opus_stream_samples(stream, packet, sample.size);
      }
    }
  }
  mp4_cursor_free(cursor);
  cursor = NULL;
  if (next < 0) {
    *detail = "Malformed MP4 audio sample table.";
    goto done;
  }
  if (total_ticks > (uint64_t)INT64_MAX / 2 || pcm_frames > (uint64_t)INT64_MAX / 2) {
    *detail = "Unsupported MP4 audio timing.";
    goto done;
  }
  int64_t edit_start = 0, edit_ticks = INT64_MAX, edit_end = INT64_MAX;
  if (edit && !media_edit(track, origin, &edit_start, &edit_ticks, &edit_end)) goto timing;
  if (edit && origin && edit_end <= 0) {
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  if (adpcm) {
    // Count complete decoded packets. A packet may contain padding past
    // the edit's end, removed below on the native sample grid.
    pcm_frames = 0;
    cursor = mp4_index_cursor(index, number);
    if (!cursor) {
      *detail = "Could not initialize the MP4 audio cursor.";
      goto done;
    }
    bool chunk_open = false;
    uint64_t chunk_at = 0, chunk_left = 0, chunk_size = 0;
    uint32_t in_chunk = 0;
    for (;;) {
      next = mp4_cursor_next(cursor, &sample);
      if (next < 0) {
        *detail = "Malformed MP4 audio sample table.";
        goto done;
      }
      if (chunked && chunk_open && (!next || sample.chunk != in_chunk)) {
        uint64_t cut, bytes;
        while (mp4_adpcm_cut(sound, chunk_size, chunk_left, &cut, &bytes)) {
          uint32_t n = 0;
          if (bytes > SOUND_MAX_PACKET_BYTES || !mp4_index_read(index, chunk_at, packet, bytes) ||
              !sound_adpcm_decode(&adpcm_state, sound, channels, packet, bytes, &n)) {
            *detail = "Could not read an MP4 ADPCM packet.";
            goto done;
          }
          pcm_frames += n;
          chunk_at += bytes;
          chunk_left -= cut;
        }
        chunk_open = false;
      }
      if (!next) break;
      if (chunked) {
        if (!chunk_open) {
          chunk_open = true;
          in_chunk = sample.chunk;
          chunk_at = sample.offset;
          chunk_size = sample.size;
          chunk_left = 0;
        }
        ++chunk_left;
        continue;
      }
      uint32_t n = 0;
      if (!sample.discard && sample.size) {
        if (sample.size > SOUND_MAX_PACKET_BYTES ||
            !mp4_index_read(index, sample.offset, packet, sample.size) ||
            !sound_adpcm_decode(&adpcm_state, sound, channels, packet, sample.size, &n)) {
          *detail = "Could not read an MP4 ADPCM sample.";
          goto done;
        }
      }
      pcm_frames += n;
    }
    mp4_cursor_free(cursor);
    cursor = NULL;
    // The counting pass must not seed the first ima4 packet's predictor.
    wuffs_adpcm__decoder__flush(&adpcm_state.decoder);
    if (pcm_frames > (uint64_t)INT64_MAX / 2) {
      *detail = "Unsupported MP4 audio timing.";
      goto done;
    }
  }
  track->rate = rate;
  track->frame = SOUND_BLOCK;
  track->ticks = chunked ? 1
      : info->timescale && info->timescale % rate == 0 ? info->timescale / rate : 0;
  if (!info->timescale) {
    *detail = "Unsupported MP4 audio timing.";
    goto done;
  }
  if (flac_changes) {
    // The sample table times only the first format, so an edit's length,
    // FFmpeg's muxer's whole table, does not cut the decoded frames. An edit
    // that does not start at the first composition time is not followed.
    if (edit && info->edit_start != origin) {
      *detail = "An MP4 FLAC frame changes the sample rate or channel count in an edited track.";
      goto done;
    }
    track->low = origin;
    result = sound_flac_segmented(index, number, track, &flac_state, packet, max_packet,
                                  skip_before_ns, emit, keep_going, context, first, end, detail);
    goto done;
  }
  int64_t total = chunked ? (int64_t)samples : 0;
  if (decoded && !counted && !chunked &&
      !sound_frames(track, false, (int64_t)total_ticks, &total)) {
    goto timing;
  }
  if ((!decoded && !chunked) || (decoded && counted) || adpcm) total = (int64_t)pcm_frames;

  // The presented frames [m, end).
  int64_t m = 0, stop = total;
  if (edit) {
    if (!sound_frames(track, chunked, edit_start, &m)) goto timing;
    track->low = edit_start;
  } else if (opus) {
    m = native_opus_stream_pre_skip(stream);
    int64_t ticks;
    if (!sample_ticks(track, (uint64_t)m, &ticks)) goto timing;
    track->low = ticks;
  } else {
    track->low = 0;
  }
  if (!checked_add(track->low, origin, &track->low)) goto timing;
  if (opus || adpcm) {
    if (edit) {
      int64_t length;
      if (!sound_frames(track, chunked, edit_ticks, &length)) goto timing;
      if (length < stop - m) stop = m + length;
    }
  } else if (!counted) {
    // The least of the mdhd duration, the sample table total and the edit.
    int64_t stream_ticks = (int64_t)total_ticks;
    if (info->media_duration && info->media_duration < (uint64_t)stream_ticks) {
      stream_ticks = (int64_t)info->media_duration;
    }
    if (edit && edit_ticks < stream_ticks) stream_ticks = edit_ticks;
    int64_t length;
    if (!sound_frames(track, chunked, stream_ticks, &length)) goto timing;
    if (length < stop - m) stop = m + length;
  }
  r.frames = stop > m ? (uint64_t)(stop - m) : 0;
  MS_TRACE(AUDIO_MP4_SOUND_PLAN, samples, r.frames, rate, channels);
  r.blocks = (r.frames + SOUND_BLOCK - 1) / SOUND_BLOCK;
  r.channels = channels;
  if (!r.frames) {
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  if (own) {
    packets = own;
    struct mp4_cached_plan* copy = malloc(sizeof *copy);
    if (copy) {
      *copy = (struct mp4_cached_plan){.number = number, .track = *track, .sound = *sound,
                                     .samples = samples, .total_ticks = total_ticks, .origin = origin};
      memcpy(copy->config, dops, info->config_size);
      publish_audio_plan(session, copy, &own);
    }
  }
  if (!emit) {
    if (!timestamp(track, 0, first) || !timestamp(track, r.frames, end)) goto timing;
    result = AUDIO_DECODE_COMPLETE;
    goto done;
  }

  *detail = aac_pcm_output_open(&r.out, rate, channels, channels > 1 ? &matrix : NULL);
  if (*detail) goto done;
  r.out.keep_going = keep_going;
  r.out.keep_context = context;
  if (!timestamp(track, 0, &r.out.origin_ns)) goto timing;
  if (skip_before_ns != INT64_MIN) {
    int64_t preroll = (int64_t)AAC_PCM_SEEK_PREROLL_SAMPLES * INT64_C(1000000000) / rate;
    r.skip_end = skip_before_ns > INT64_MIN + preroll ? skip_before_ns - preroll : INT64_MIN;
  }
  r.pcm = malloc((size_t)SOUND_BLOCK * channels * sizeof *r.pcm);
  // PCM conversions, or the decoded frames of an MP3 sample.
  size_t converted = mp3 ? (size_t)SOUND_MP3_FRAMES * 1152 : SOUND_BLOCK;
  src.converted = malloc(converted * channels * sizeof *src.converted);
  if (opus && channels > 2) {
    ordered = malloc((size_t)OPUS_PLAY_MAX_PACKET_FRAMES * channels * sizeof *ordered);
  }
  src.bytes = packet;
  if (!r.pcm || !packet || !src.converted || (opus && channels > 2 && !ordered)) {
    *detail = "Could not allocate MP4 audio buffers.";
    goto done;
  }

  if (!packets) cursor = decoded ? mp4_index_cursor(index, number)
                                 : mp4_index_pcm_cursor(index, number);
  if (!packets && !cursor) {
    *detail = "Could not initialize the MP4 audio cursor.";
    goto done;
  }
  int64_t f = 0;  // Decoded media frames before the packet.
#ifdef WUFFS_VIEWER_MP4_AUDIO
  struct native_opus_history* history = opus ? aac_history_opus(session->source) : NULL;
#endif
  uint64_t ordinal = 0, resume = 0;
  bool pending = false;
  uint64_t chunk_offset = 0, chunk_frames = 0, chunk_sample_size = 0;
  uint32_t chunk = 0;
  for (;;) {
    if (keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    if (packets) {
      if (ordinal < resume) ordinal = resume;
      next = ordinal < samples;
      if (next) sample = audio_packet_sample(packets, ordinal);
    } else {
      next = mp4_cursor_next(cursor, &sample);
    }
    if (next < 0) {
      *detail = "Malformed MP4 audio sample table.";
      goto done;
    }
    // A chunk may have one sample table entry per PCM frame (including
    // chunked ADPCM). Trace packets, not every frame of a long prefix.
    if (next && ((decoded && !chunked) || sample.chunk_unit || !(sample.media_ordinal & 1023)))
      MS_TRACE(AUDIO_MP4_SOUND_PACKET, sample.media_ordinal, sample.offset, sample.size, sample.duration);
    if (opus && next) {
      ++ordinal;
      if (ordinal <= resume) continue;
    }
    if (f >= stop) break;
    if (next && !chunked && !sample.size) continue;
    enum audio_decode_result step = AUDIO_DECODE_COMPLETE;
    // A sample marked discard decodes and presents nothing.
    const bool drop = next && sample.discard;
    if (chunked) {
      // A chunk is one packet of frames at its first sample's offset.
      if (pending && (!next || sample.chunk != chunk) && adpcm) {
        MS_TRACE(AUDIO_MP4_SOUND_CHUNK, chunk, chunk_offset, chunk_frames, adpcm);
        // The chunk's packets as FFmpeg cuts them, each decoded in turn.
        uint64_t left = chunk_frames, at = chunk_offset, cut, bytes;
        while (step == AUDIO_DECODE_COMPLETE && f < stop &&
               mp4_adpcm_cut(sound, chunk_sample_size, left, &cut, &bytes)) {
          MS_TRACE(AUDIO_MP4_ADPCM_CUT, at, bytes, cut, left);
          uint32_t n = 0;
          if (bytes > SOUND_MAX_PACKET_BYTES || !mp4_index_read(index, at, packet, bytes)) {
            *detail = "Could not read an MP4 ADPCM packet.";
            goto done;
          }
          if (!sound_adpcm_decode(&adpcm_state, sound, channels, packet, bytes, &n)) {
            *detail = "Could not allocate MP4 audio buffers.";
            goto done;
          }
          step = sound_packet(&r, &src, m, f, n, adpcm_state.pcm, 0);
          f += n;
          at += bytes;
          left -= cut;
        }
        pending = false;
      } else if (pending && (!next || sample.chunk != chunk)) {
        MS_TRACE(AUDIO_MP4_SOUND_CHUNK, chunk, chunk_offset, chunk_frames, adpcm);
        step = sound_packet(&r, &src, m, f, chunk_frames, NULL, chunk_offset);
        f += (int64_t)chunk_frames;
        pending = false;
      }
      if (next && !pending) {
        pending = true;
        chunk = sample.chunk;
        chunk_offset = sample.offset;
        chunk_sample_size = sample.size;
        chunk_frames = 0;
      }
      if (next) chunk_frames += sample.chunk_unit ? sample.duration : 1;
    } else if (next && !decoded) {
      uint64_t n = sample.size / frame_bytes;
      if (!drop) {
        step = sound_packet(&r, &src, m, f, n, NULL, sample.offset);
        f += (int64_t)n;
      }
    } else if (next && adpcm) {
      uint32_t n = 0;
      if (sample.size > SOUND_MAX_PACKET_BYTES ||
          !mp4_index_read(index, sample.offset, packet, sample.size)) {
        *detail = "Could not read an MP4 ADPCM sample.";
        goto done;
      }
      if (!sound_adpcm_decode(&adpcm_state, sound, channels, packet, sample.size, &n)) {
        *detail = "Could not allocate MP4 audio buffers.";
        goto done;
      }
      if (!drop) {
        step = sound_packet(&r, &src, m, f, n, adpcm_state.pcm, 0);
        f += n;
      }
    } else if (next && mp3) {
      if (sample.size > SOUND_MAX_PACKET_BYTES ||
          !mp4_index_read(index, sample.offset, packet, sample.size)) {
        *detail = "Could not read an MP4 MP3 sample.";
        goto done;
      }
      // Seeks skip decoding the samples whose every block the seek skips,
      // up to SOUND_MP3_WARM_FRAMES frames before the first presented one.
      // The decoder then restarts from a flush, as for standalone MP3.
      uint32_t n = sound_mp3_count(mp3_decoder, packet, sample.size, rate, channels);
      int64_t p = f - m, warm = (int64_t)(SOUND_MP3_WARM_FRAMES * 1152 + SOUND_BLOCK);
      int64_t done_ns;
      bool cold = !drop && r.skip_end != INT64_MIN && p >= SOUND_BLOCK &&
                  p + (int64_t)n + warm < (int64_t)(r.blocks - 1) * SOUND_BLOCK &&
                  timestamp(track, (uint64_t)(p + (int64_t)n + warm), &done_ns) &&
                  done_ns <= r.skip_end;
      if (cold) {
        mp3_cold = true;
      } else {
        if (mp3_cold) wuffs_mp3__decoder__flush(mp3_decoder);
        mp3_cold = false;
        n = sound_mp3_decode(mp3_decoder, packet, sample.size, rate, channels, mp3_bytes,
                             src.converted);
      }
      if (!drop) {
        step = sound_packet(&r, &src, m, f, n, src.converted, 0);
        f += n;
      }
    } else if (next && flac) {
      if (sample.size > max_packet || !mp4_index_read(index, sample.offset, packet, sample.size)) {
        *detail = "Could not read an MP4 FLAC sample.";
        goto done;
      }
      // FLAC frames decode independently. A seek skips decoding a sample
      // whose every block it skips, when the sample's duration shows that
      // it holds the one frame its first header gives.
      uint32_t n = flac_pcm_header_block(packet, sample.size);
      int64_t p = f - m;
      int64_t done_ns;
      bool cold = n && !drop && track->ticks &&
                  sample.duration == (uint64_t)n * track->ticks && r.skip_end != INT64_MIN &&
                  p >= SOUND_BLOCK &&
                  p + (int64_t)n + SOUND_BLOCK < (int64_t)(r.blocks - 1) * SOUND_BLOCK &&
                  timestamp(track, (uint64_t)(p + (int64_t)n + SOUND_BLOCK), &done_ns) &&
                  done_ns <= r.skip_end;
      if (!cold) {
        n = sound_flac_decode(&flac_state, packet, sample.size, detail);
        if (n == UINT32_MAX) goto done;
      }
      if (!drop) {
        step = sound_packet(&r, &src, m, f, n, flac_state.pcm, 0);
        f += n;
      }
#ifdef WUFFS_VIEWER_CLASSIC
    } else if (next && amr) {
      if (sample.size > speech->max_bytes ||
          !mp4_index_read(index, sample.offset, packet, sample.size)) {
        *detail = "Could not read the AMR sample.";
        goto done;
      }
      // A seek still needs the entire predictor and postfilter history.
      const int16_t* pcm = NULL;
      uint32_t n = amr_packet(speech, packet, sample.size, &pcm);
      if (!n) {
        *detail = "Malformed or unsupported AMR sample.";
        goto done;
      }
      if (!drop) {
        step = sound_packet(&r, &src, m, f, n, pcm, 0);
        f += n;
      }
#endif
    } else if (next && alac) {
      if (sample.size > max_packet || !mp4_index_read(index, sample.offset, packet, sample.size)) {
        *detail = "Could not read an MP4 ALAC sample.";
        goto done;
      }
      // ALAC frames decode independently. A seek skips decoding a sample
      // whose every frame it skips, when its duration agrees with the frame
      // length that its header gives.
      uint32_t n = wuffs_alac__decoder__frame_samples(
          alac_decoder, wuffs_base__make_slice_u8(packet, sample.size));
      int64_t p = f - m;
      int64_t done_ns;
      bool cold = n && !drop && track->ticks &&
                  sample.duration == (uint64_t)n * track->ticks && r.skip_end != INT64_MIN &&
                  p >= SOUND_BLOCK &&
                  p + (int64_t)n + SOUND_BLOCK < (int64_t)(r.blocks - 1) * SOUND_BLOCK &&
                  timestamp(track, (uint64_t)(p + (int64_t)n + SOUND_BLOCK), &done_ns) &&
                  done_ns <= r.skip_end;
      if (!cold) n = pcm_s16_alac_packet(alac_decoder, &alac_buffers, packet, sample.size);
      if (!drop) {
        step = sound_packet(&r, &src, m, f, n, alac_buffers.pcm, 0);
        f += n;
      }
    } else if (next) {
      // Keep origin reads small before a possible jump. Subsequent
      // lookahead never crosses an intervening video or metadata span.
      uint64_t last = samples - 1;
      if (r.skip_end != INT64_MIN && f - m < SOUND_BLOCK) last = ordinal - 1;
      // Short reads around a restored position avoid speculative work
      // on a preview that may stop after only one block at its target.
      if (resume && last >= ordinal + 15) {
        int64_t at;
        if (timestamp(track, (uint64_t)(f - m), &at) && at < skip_before_ns) last = ordinal + 15;
      }
      uint8_t* bytes = sample.size <= SOUND_MAX_PACKET_BYTES
          ? read_audio_packet(index, packets, last, &sample, &window, packet) : NULL;
      if (!bytes) {
        *detail = "Could not read an MP4 Opus packet.";
        goto done;
      }
      const int16_t* pcm;
      uint32_t n;
      *detail = native_opus_stream_decode(stream, bytes, sample.size, &pcm, &n);
      if (*detail) goto done;
      if (ordered && n) {
        const uint8_t* order = opus_speaker_layouts[channels].wave_to_vorbis;
        for (size_t i = 0; i < (size_t)n * channels; i += channels) {
          for (unsigned c = 0; c < channels; ++c) ordered[i + c] = pcm[i + order[c]];
        }
        pcm = ordered;
      }
      if (!drop) {
        step = sound_packet(&r, &src, m, f, n, pcm, 0);
        f += n;
#ifdef WUFFS_VIEWER_MP4_AUDIO
        // The packet and presentation grids need not align. Keep the
        // origin and final blocks. A restored packet can end mid-block
        // only if the entire block lies inside the skipped interval.
        if (history && step == AUDIO_DECODE_COMPLETE && f - m >= SOUND_BLOCK &&
            (uint64_t)(f - m) <= (r.blocks - 1) * SOUND_BLOCK) {
          uint64_t after = ((uint64_t)(f - m) + SOUND_BLOCK - 1) / SOUND_BLOCK;
          struct native_opus_position point = {.next_packet = ordinal, .decoded = f};
          if (timestamp(track, after * SOUND_BLOCK, &point.ready_ns) &&
              native_opus_stream_checkpoint(stream, history, number, &point,
                                             r.filled ? INT64_MIN : r.skip_end)) {
            resume = point.next_packet;
            MS_TRACE(AUDIO_MP4_OPUS_JUMP, ordinal, resume, point.decoded, point.ready_ns);
            f = point.decoded;
            sound_skip(&r);
          }
        }
#endif
      }
    }
    if (step != AUDIO_DECODE_COMPLETE) {
      result = step;
      goto done;
    }
    if (!next) break;
  }
  if (r.filled) {
    enum audio_decode_result step = sound_present_block(&r);
    if (step != AUDIO_DECODE_COMPLETE) {
      result = step;
      goto done;
    }
  }
  {
    enum audio_decode_result step = aac_pcm_finish(&r.out, emit, context, detail);
    if (step != AUDIO_DECODE_COMPLETE) {
      result = step;
      goto done;
    }
  }
  result = AUDIO_DECODE_COMPLETE;
  goto done;

timing:
  *detail = "Unsupported MP4 audio timing.";
done:
  mp4_cursor_free(cursor);
  MS_TRACE(AUDIO_MP4_SOUND_END, number, sound->format, result, r.frames);
  free(own);
  free(packet);
  free(ordered);
  free(src.converted);
  free(r.pcm);
  aac_pcm_output_close(&r.out);
  native_opus_stream_close(stream);
  free(mp3_decoder);
  free(mp3_bytes);
  free(adpcm_state.pcm);
  free(flac_state.decoder);
  free(flac_state.cells);
  free(flac_state.pcm);
#ifdef WUFFS_VIEWER_CLASSIC
  amr_close(speech);
#endif
  free(alac_decoder);
  pcm_s16_alac_free(&alac_buffers);
  return result;
}
