#include "avi-audio.h"
#include "moon-trace.h"
#include "mp3-audio.h"
#include "../../classic/container.h"
#ifdef WUFFS_VIEWER_TS
#include "../../classic/transport-sound.h"
#include "aac-audio.h"
#endif
#ifdef WUFFS_VIEWER_WMA
#include "wma-audio.h"
#endif
#ifdef WUFFS_VIEWER_BINK
#include "../../bink/bink_audio.h"
#endif
#ifdef WUFFS_VIEWER_COOK
#include "../../cook/cook_audio.h"
#endif
#ifdef WUFFS_VIEWER_FLV
#include "../../classic/flv.h"
#endif

#include <stdlib.h>
#include <string.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_NONMONOLITHIC
#include "wuffs-mp3.c"
#include "wuffs-aac.c"
#include "wuffs-adpcm.c"
#include "wuffs-alac.c"
#include "aac-pcm.h"
#include "pcm-s16.h"

// AVI audio packets can split a Layer III frame anywhere, even in a header.
// WAVEFORMATEX and the chunk clock describe the byte stream. Decoder state
// must survive across chunks. In particular dwInitialFrames describes the
// physical interleave and does not delay a presentation by that many frames.
static const int64_t NS = INT64_C(1000000000);

static unsigned sample_format(const avi_track* t) {
  switch (t->wave_tag) {
    case 1:
      switch (t->bits) {
        case 8: return PCM_S16_U8;
        case 16: return PCM_S16_S16LE;
        case 24: return PCM_S16_S24LE;
        case 32: return PCM_S16_S32LE;
      }
      break;
    case 3:
      if (t->bits == 32) return PCM_S16_F32LE;
      if (t->bits == 64) return PCM_S16_F64LE;
      break;
    case 6: return PCM_S16_ALAW;
    case 7: return PCM_S16_ULAW;
  }
  return PCM_S16_NONE;
}

const wchar_t* classic_sound_label(uint16_t tag, uint16_t bits, uint16_t channels,
                                   uint16_t align, uint32_t rate) {
  if (!pcm_s16_rate_supported(rate) || !channels || channels > 2) return NULL;
#ifdef WUFFS_VIEWER_WMA
  if (tag == 0x160 && (rate == 32000 || rate == 44100 || rate == 48000)) return L"WMA";
  if (tag == 0x161 && (rate == 44100 || rate == 48000 ||
                      (rate == 16000 && channels == 1) ||
                      (rate == 32000 && channels == 2))) return L"WMA";
#ifdef WUFFS_VIEWER_WMA_PRO
  // The decoder checks depth and coding flags in the ASF codec data.
  if (tag == 0x162 && rate == 44100 && align >= 8 && align <= 8191) return L"WMA Pro";
#endif
#endif
  if (tag == 0x55) return L"MP3";
  if (tag == 0x50) return L"MP2";
  avi_track t = {.bits = bits, .wave_tag = tag};
  unsigned fmt = sample_format(&t);
  if (!fmt || channels * pcm_s16_bytes(fmt) != align) return NULL;
  return tag == 6 || tag == 7 ? L"G.711" : L"PCM";
}

static const wchar_t* supported(const avi_track* t) {
  if (!t->audio || !t->count || !t->scale || !t->rate) return NULL;
  // An AVI format tag cannot select a codec private to another container.
  if (t->wave_tag != 0x50 && t->wave_tag != 0x55 && !sample_format(t)) return NULL;
  return classic_sound_label(t->wave_tag, t->bits, t->channels, t->block_align, t->sample_rate);
}

static size_t select_audio(const avi_index* index, uint64_t id) {
  size_t first = SIZE_MAX;
  for (size_t i = 0; i < index->track_count; ++i) {
    const avi_track* t = &index->tracks[i];
    if ((id && id != i + 1) || !supported(t)) continue;
    if (!t->disabled) return i;
    if (first == SIZE_MAX) first = i;
  }
  return first;
}

void avi_audio_choices(FILE* file, struct audio_choices* choices, audio_continue live, void* ctx) {
  *choices = (struct audio_choices){0};
  avi_index* index = avi_open(file, live, ctx);
  if (!index) return;
  size_t selected = select_audio(index, 0);
  for (size_t i = 0; i < index->track_count; ++i) {
    const avi_track* t = &index->tracks[i];
    if (t->video && !t->disabled && t->codec && t->count && t->scale && t->rate) {
      choices->video_present = true;
      video_choice_add(&choices->video, i + 1, NULL);
    }
    const wchar_t* codec = supported(t);
    if (!codec) continue;
    if (choices->count == AUDIO_CHOICE_LIMIT) {
      choices->incomplete = true;
      continue;
    }
    if (selected == i) choices->selected = choices->count;
    choices->tracks[choices->count++] = (struct audio_choice){
        .id = i + 1, .codec = codec, .channels = t->channels, .channel_mask = t->channel_mask};
  }
  avi_close(index);
}

// The logical input consists only of validated audio payloads. Leave the
// file cursor on a partially consumed chunk. Never allocate its claimed size.
struct input {
  FILE* file;
  const avi_index* index;
  const avi_track* track;
  const struct sound_stream* stream_data;
#ifdef WUFFS_VIEWER_TS
  struct transport_sound* ts;
#endif
  size_t stream, packet;
  uint32_t offset;
  audio_continue live;
  void* ctx;
  bool stopped, error;
};

static size_t read_bytes(struct input* in, uint8_t* dst, size_t count) {
#ifdef WUFFS_VIEWER_TS
  if (in->ts) {
    size_t n = transport_sound_take(in->ts, dst, count);
    in->stopped = in->ts->status == AUDIO_DECODE_STOPPED;
    in->error = in->ts->status == AUDIO_DECODE_ERROR;
    return n;
  }
#endif
  size_t n = 0;
  while (n < count && in->packet < in->track->count) {
    if (in->live && !in->live(in->ctx)) {
      in->stopped = true;
      return 0;
    }
    const struct sound_span* span = in->stream_data ? &in->stream_data->spans[in->packet] : NULL;
    uint32_t size = span ? span->size : in->track->packets[in->packet].size;
    if (size) {
      if (!in->offset) {
        MS_TRACE(AUDIO_RIFF_PACKET, in->packet, span ? span->offset : in->track->packets[in->packet].offset, size, span != NULL);
        bool ok = span ? span->offset <= INT64_MAX &&
                         !_fseeki64(in->file, (int64_t)span->offset, SEEK_SET)
                       : avi_seek_packet(in->file, in->index, in->stream, in->packet);
        if (!ok) {
          in->error = true;
          return 0;
        }
      }
      size_t take = size - in->offset;
      if (take > count - n) take = count - n;
      if (fread(dst + n, 1, take, in->file) != take) {
        in->error = true;
        return 0;
      }
      in->offset += (uint32_t)take;
      n += take;
    }
    if (in->offset == size) {
      ++in->packet;
      in->offset = 0;
    }
  }
  return n;
}

static bool clock_ns(uint64_t samples, uint32_t rate, int64_t origin, int64_t* ns) {
  uint64_t seconds = samples / rate;
  if (seconds >= (uint64_t)(INT64_MAX / NS)) return false;
  int64_t offset = (int64_t)seconds * NS + (int64_t)((samples % rate) * (uint64_t)NS / rate);
  if (origin > INT64_MAX - offset) return false;
  *ns = origin + offset;
  return true;
}

struct state {
  struct input in;
  struct aac_pcm_output out;
  wuffs_mp3__decoder* mp3;
  uint8_t compressed[AAC_PCM_CHUNK * 2 * 8];  // Two channels of 64-bit PCM.
  uint8_t pcm[WUFFS_MP3__DECODER_DST_BYTES_MAX];
  int16_t samples[AAC_PCM_CHUNK * 2];
  uint64_t position;
  unsigned format;
  size_t unit;
};

static uint32_t mp3_header(struct state* s, const uint8_t* p) {
  return wuffs_mp3__decoder__header_at(s->mp3, wuffs_base__make_slice_u8((uint8_t*)p, 4), 0);
}

static bool matches(struct state* s, uint32_t header) {
  const avi_track* t = s->in.track;
  return wuffs_mp3__decoder__header_layer(s->mp3, header) == (t->wave_tag == 0x50 ? 2u : 3u) &&
         wuffs_mp3__decoder__header_sample_rate(s->mp3, header) == t->sample_rate &&
         wuffs_mp3__decoder__header_channels(s->mp3, header) == t->channels;
}

// An AVI audio chunk can hold a fraction of a frame, multiple frames
// or nothing. Even a valid MPEG header at a later chunk cannot establish
// its decoded sample number. Resume only from a prior frame walk on
// this pinned file. Otherwise the ordinary header path rebuilds it.
static void seek_packet(struct state* s, uint64_t target, struct audio_seek_history* history) {
  const avi_track* t = s->in.track;
  if (s->in.stream_data || target <= s->position) return;
  uint64_t position = target;
  size_t packet = 0;
  uint32_t skip = 0;
  if (s->mp3) {
    struct audio_seek_point point = {0};
    if (!history || !clock_ns(target, t->sample_rate, 0, &point.ready_ns) ||
        !audio_seek_resume(history, &point, NULL) || point.position <= s->position ||
        point.position > target || point.index >= t->count) return;
    const avi_packet* p = &t->packets[point.index];
    if (point.skip >= p->size || point.offset != p->offset + point.skip) return;
    position = point.position;
    packet = (size_t)point.index;
    skip = (uint32_t)point.skip;
  } else {
    // The logical PCM stream is the concatenation of payload bytes,
    // even when a chunk starts halfway through an interleaved sample.
    if (!s->unit || target > UINT64_MAX / s->unit) return;
    uint64_t left = target * s->unit;
    for (; packet < t->count; ++packet) {
      if (!(packet % 4096) && s->in.live && !s->in.live(s->in.ctx)) {
        s->in.stopped = true;
        return;
      }
      if (left < t->packets[packet].size) break;
      left -= t->packets[packet].size;
    }
    if (packet == t->count) return;
    skip = (uint32_t)left;
  }
  // With zero skip, read_bytes verifies and seeks the header itself.
  if (skip && (!avi_seek_packet(s->in.file, s->in.index, s->in.stream, packet) ||
               _fseeki64(s->in.file, skip, SEEK_CUR))) {
    s->in.error = true;
    return;
  }
  if (s->mp3) wuffs_mp3__decoder__flush(s->mp3);
  MS_TRACE(AUDIO_AVI_JUMP, target, position, packet, skip);
  s->in.packet = packet;
  s->in.offset = skip;
  s->position = position;
}

// Return 0 at EOF. Byte runs are bounded by the AVI index. An incomplete
// last chunk cannot carry a sample across the end of the stream.
static size_t next_audio(struct state* s, bool decode, const char** detail) {
  struct input* in = &s->in;
  if (!s->mp3) {
    size_t bytes = read_bytes(in, s->compressed, AAC_PCM_CHUNK * s->unit);
    size_t frames = bytes / s->unit;
    if (decode)
      pcm_s16_convert(s->format, s->compressed, frames * in->track->channels, s->samples);
    return frames;
  }
  if (read_bytes(in, s->compressed, 4) != 4) return 0;
  uint32_t h = mp3_header(s, s->compressed);
  uint32_t size = wuffs_mp3__decoder__header_frame_size(s->mp3, h);
  if (size < 4 || size > sizeof s->compressed || !matches(s, h)) {
    *detail = "Invalid or changing MPEG audio frame.";
    return 0;
  }
  size_t body = read_bytes(in, s->compressed + 4, size - 4);
  if (!body && size != 4) return 0;
  if (!decode) return wuffs_mp3__decoder__header_samples(s->mp3, h);
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8(s->compressed, 4 + body);
  wuffs_base__slice_u8 dst = wuffs_base__make_slice_u8(s->pcm, sizeof s->pcm);
  wuffs_base__status status = in->track->wave_tag == 0x50
      ? wuffs_mp3__decoder__decode_layer2(s->mp3, src, dst)
      : wuffs_mp3__decoder__decode(s->mp3, src, dst);
  if (status.repr) {
    *detail = status.repr;
    return 0;
  }
  return wuffs_mp3__decoder__samples(s->mp3);
}

static enum audio_decode_result run(struct state* s, int64_t start_ns, audio_emit_pcm emit,
                                    int64_t* first, int64_t* end, const char** detail) {
  const avi_track* t = s->in.track;
  uint32_t rate = t->sample_rate;
  int64_t origin;
  if (!clock_ns((uint64_t)t->start * t->scale, t->rate, 0, &origin)) {
    *detail = "AVI audio origin exceeds the playback clock.";
    return AUDIO_DECODE_ERROR;
  }
  if (s->in.stream_data && t->count && s->in.stream_data->spans[0].pts_ns >= 0)
    origin = s->in.stream_data->spans[0].pts_ns;
#ifdef WUFFS_VIEWER_TS
  if (s->in.ts) origin = s->in.ts->origin;
#endif
  if (t->wave_tag == 0x55 || t->wave_tag == 0x50) {
    s->mp3 = wuffs_mp3__decoder__alloc();
    if (!s->mp3) {
      *detail = "Could not allocate the MP3 decoder.";
      return AUDIO_DECODE_ERROR;
    }
    wuffs_mp3__decoder__set_ffmpeg_rounding(s->mp3, mp3_audio_ffmpeg_rounding);
  } else {
    s->unit = t->block_align;
    s->format = sample_format(t);
    if (!s->format || !t->channels || t->channels > 2 || !s->unit ||
        s->unit != t->channels * pcm_s16_bytes(s->format) ||
        s->unit > sizeof s->compressed / AAC_PCM_CHUNK) {
      *detail = "Unsupported PCM sample format or stride.";
      return AUDIO_DECODE_ERROR;
    }
  }
  uint64_t target = 0, warm = 0;
  if (emit) {
    *detail = aac_pcm_output_open(&s->out, rate, t->channels, NULL);
    if (*detail) return AUDIO_DECODE_ERROR;
    s->out.origin_ns = origin;
    if (start_ns > origin) {
      uint64_t diff = (uint64_t)(start_ns - origin);
      target = (diff / NS) * rate + (diff % NS) * rate / NS;
      uint64_t pad = AAC_PCM_SEEK_PREROLL_SAMPLES;
      target = target > pad ? target - pad : 0;
      // Allow for Layer III's reservoir, overlap and synthesis history.
      // A low-rate stereo MPEG-2 frame with CRC can add just one byte
      // to the 255-byte reservoir before the two synthesis frames.
      uint64_t history = t->wave_tag == 0x55 && rate <= 24000 ? 257 * 576 : 32 * 1152;
      warm = target > history ? target - history : 0;
      // The fixed-point diagnostic mode carries rounding feedback.
      if (s->mp3 && mp3_audio_ffmpeg_rounding) warm = 0;
    }
  }
  struct audio_seek_history* history = !s->in.stream_data && s->mp3
      ? audio_seek_history_open(s->in.file, AUDIO_POINT_AVI_MPEG, s->in.stream, 0) : NULL;
  bool started = false, skipped = false;
  MS_TRACE(AUDIO_RIFF_TRACK, t->wave_tag, t->channels, rate, t->count);
  MS_TRACE(AUDIO_RIFF_SEEK, start_ns, origin, target, warm);
  for (;;) {
    if (s->in.live && !s->in.live(s->in.ctx)) return AUDIO_DECODE_STOPPED;
    size_t n = next_audio(s, emit && (!started || s->position >= warm), detail);
    if (s->in.stopped) return AUDIO_DECODE_STOPPED;
    if (s->in.error) *detail = "Reading an audio packet failed.";
    if (*detail) return AUDIO_DECODE_ERROR;
    if (!n) break;
    if (emit && (!started || s->position + n > target)) {
      if (skipped) {
        s->out.active = false;
        s->out.restarted = true;
        skipped = false;
      }
      for (size_t k = 0; k < n;) {
        size_t count = n - k > AAC_PCM_CHUNK ? AAC_PCM_CHUNK : n - k;
        int64_t pts;
        if (!clock_ns(s->position + k, rate, origin, &pts)) {
          *detail = "AVI audio exceeds the playback clock.";
          return AUDIO_DECODE_ERROR;
        }
        if (s->mp3)
          pcm_s16_convert(PCM_S16_S16LE, s->pcm + 2 * t->channels * k,
                          count * t->channels, s->samples);
        enum audio_decode_result ret = aac_pcm_present_s16(
            &s->out, s->samples, (uint32_t)count, s->position + k, pts, emit, s->in.ctx, detail);
        if (ret != AUDIO_DECODE_COMPLETE) return ret;
        k += count;
      }
    } else {
      skipped = true;
    }
    s->position += n;
    if (history && s->in.packet < t->count) {
      const avi_packet* p = &t->packets[s->in.packet];
      struct audio_seek_point point = {.offset = p->offset + s->in.offset,
          .index = s->in.packet, .skip = s->in.offset, .position = s->position};
      if (s->in.offset < p->size && clock_ns(point.position, rate, 0, &point.ready_ns))
        audio_seek_save(history, point, NULL);
    }
    if (!started && warm > s->position) {
      uint64_t before = s->position;
      seek_packet(s, warm, history);
      if (s->in.stopped) return AUDIO_DECODE_STOPPED;
      if (s->in.error) {
        *detail = "Seeking an AVI audio packet failed.";
        return AUDIO_DECODE_ERROR;
      }
      skipped = s->position != before;
    }
    started = true;
  }
  if (!started) return AUDIO_DECODE_NO_TRACK;
  if (emit) return aac_pcm_finish(&s->out, emit, s->in.ctx, detail);
  *first = origin;
  return clock_ns(s->position, rate, origin, end) ? AUDIO_DECODE_COMPLETE : AUDIO_DECODE_ERROR;
}

#ifdef WUFFS_VIEWER_FLV
// One raw access unit per FLV AAC tag. The AudioSpecificConfig is separate.
// The tag clock has millisecond precision. Keep sample positions on the AAC
// clock so rounding each tag's timestamp cannot insert or lose samples.
static enum audio_decode_result packet_aac(FILE* file, const struct sound_stream* stream,
    int64_t start, audio_emit_pcm emit, audio_continue live, void* context,
    int64_t* first, int64_t* end, const char** detail) {
  struct aac_pcm_format fmt;
  if (!stream->count || !stream->extra ||
      !aac_pcm_config(stream->extra, stream->extra_size, &fmt)) {
    *detail = "Missing or unsupported AAC configuration.";
    return AUDIO_DECODE_ERROR;
  }
  enum audio_decode_result ret = AUDIO_DECODE_ERROR;
  struct aac_pcm_decoder decoder = {0};
  struct aac_pcm_output out = {0};
  uint8_t bytes[AAC_PCM_MAX_PACKET_BYTES];
  int64_t origin = stream->spans[0].pts_ns;
  if (origin == INT64_MIN) origin = 0;
  uint64_t position = 0;
  uint64_t target = 0;
  bool skipped = false;
  for (size_t i = 0; i < stream->count; ++i) {
    const struct sound_span* span = &stream->spans[i];
    MS_TRACE(AUDIO_AAC_SPAN, i, span->offset, span->size, span->pts_ns);
    if (live && !live(context)) {
      ret = AUDIO_DECODE_STOPPED;
      goto done;
    }
    if (!span->end || !span->size || span->size > sizeof bytes || span->offset > INT64_MAX ||
        _fseeki64(file, (int64_t)span->offset, SEEK_SET) ||
        fread(bytes, 1, span->size, file) != span->size) {
      *detail = "Cannot read an AAC access unit.";
      goto done;
    }
    if (!i) {
      bool faac;
      if (!aac_pcm_probe_format(&fmt, stream->extra, stream->extra_size, bytes, span->size,
                                &faac) || !fmt.rate || !fmt.frame) {
        *detail = aac_pcm_unsupported_detail;
        goto done;
      }
      if (!emit) {
        *first = origin;
        if (stream->count <= UINT64_MAX / fmt.frame &&
            clock_ns(stream->count * fmt.frame, fmt.rate, origin, end)) {
          ret = AUDIO_DECODE_COMPLETE;
        }
        goto done;
      }
      *detail = aac_pcm_open(&decoder, &fmt, stream->extra, stream->extra_size).repr;
      if (*detail) goto done;
      *detail = aac_pcm_output_open(&out, fmt.rate, fmt.channels,
                                    fmt.channels > 1 ? &fmt.matrix : NULL);
      if (*detail) goto done;
      out.origin_ns = origin;
      if (start > origin) {
        uint64_t ns = (uint64_t)start - (uint64_t)origin;
        uint64_t at = ns / NS * fmt.rate + ns % NS * fmt.rate / NS;
        if (at > AAC_PCM_SEEK_PREROLL_SAMPLES) target = at - AAC_PCM_SEEK_PREROLL_SAMPLES;
      }
    }
    // Keep predictor and noise history exact across seeks, including SBR.
    *detail = aac_pcm_decode(&decoder, &fmt, bytes, span->size).repr;
    if (*detail) goto done;
    if (i && i + 1 < stream->count && position + fmt.frame <= target) {
      skipped = true;
    } else {
      if (skipped) {
        out.active = false;
        out.restarted = true;
        skipped = false;
      }
      for (uint32_t sent = 0; sent < fmt.frame;) {
        uint32_t n = fmt.frame - sent;
        if (n > AAC_PCM_CHUNK) n = AAC_PCM_CHUNK;
        int64_t at;
        if (!clock_ns(position + sent, fmt.rate, origin, &at)) {
          *detail = "AAC audio exceeds the playback clock range.";
          goto done;
        }
        enum audio_decode_result step = aac_pcm_present(
            &out, decoder.words, sent, n, position + sent, at, emit, context, detail);
        if (step != AUDIO_DECODE_COMPLETE) {
          ret = step;
          goto done;
        }
        sent += n;
      }
    }
    position += fmt.frame;
  }
  ret = aac_pcm_finish(&out, emit, context, detail);
done:
  aac_pcm_output_close(&out);
  aac_pcm_close(&decoder);
  return ret;
}
#endif

sound_select_fn* fragmented_audio_source(FILE* file) {
#if defined(WUFFS_VIEWER_REAL) && defined(WUFFS_VIEWER_COOK)
  if (classic_real_source(file)) return classic_real_audio;
#endif
#ifdef WUFFS_VIEWER_FLV
  if (classic_flv_source(file)) return classic_flv_audio;
#endif
#ifdef WUFFS_VIEWER_BINK
  if (classic_bink_source(file)) return classic_bink_audio;
#endif
#ifdef WUFFS_VIEWER_PS
  if (classic_program_source(file)) return classic_program_audio;
#endif
#ifdef WUFFS_VIEWER_ASF
  if (classic_asf_source(file)) return classic_asf_audio;
#endif
#ifdef WUFFS_VIEWER_TS
  if (classic_transport_source(file)) return classic_transport_audio;
#endif
  (void)file;
  return NULL;
}

enum audio_decode_result fragmented_audio(FILE* file, sound_select_fn* select, uint64_t id,
    int64_t start, audio_emit_pcm emit, audio_continue live, void* context,
    int64_t* first, int64_t* end, const char** detail) {
  if (!file || !select || !detail || (!emit && (!first || !end))) return AUDIO_DECODE_ERROR;
  struct sound_stream stream = {0};
  *detail = NULL;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
#ifdef WUFFS_VIEWER_TS
  struct transport_sound reader = {0};
  if (select == classic_transport_audio) {
    if (!transport_sound_start(&reader, file, id, live, context)) {
      *detail = reader.message;
      classic_transport_end(reader.cursor);
      return reader.status;
    }
    stream = reader.track;
  } else
#endif
  {
    result = select(file, id, &stream, NULL, live, context, detail);
    if (result != AUDIO_DECODE_COMPLETE) return result;
  }
  avi_track t = {.channels = stream.channels, .wave_tag = stream.wave_tag,
                 .bits = stream.bits, .block_align = stream.block_align,
                 .sample_rate = stream.sample_rate, .scale = 1, .rate = 1, .count = stream.count};
  MS_TRACE(AUDIO_FRAGMENT_TRACK, t.wave_tag, t.channels, t.sample_rate, t.count);
#ifdef WUFFS_VIEWER_TS
  if (reader.cursor && t.wave_tag == 0x1600) {
    result = aac_audio_transport(&reader, start, emit, live, context, first, end, detail);
  } else
#endif
#if defined(WUFFS_VIEWER_WMA) && defined(WUFFS_VIEWER_ASF)
  if (select == classic_asf_audio && t.wave_tag >= 0x160 && t.wave_tag <= 0x162 &&
      classic_sound_label(t.wave_tag, t.bits, t.channels, t.block_align, t.sample_rate)) {
    result = wma_audio(file, &stream, start, emit, live, context, first, end, detail);
  } else
#endif
#ifdef WUFFS_VIEWER_BINK
  if (select == classic_bink_audio && t.wave_tag == 0xB1D0) {
    result = bink_audio(file, &stream, start, emit, live, context, first, end, detail);
  } else
#endif
#if defined(WUFFS_VIEWER_REAL) && defined(WUFFS_VIEWER_COOK)
  if (select == classic_real_audio && t.wave_tag == 0xC00C) {
    result = cook_audio(file, &stream, start, emit, live, context, first, end, detail);
  } else
#endif
#ifdef WUFFS_VIEWER_FLV
  if (select == classic_flv_audio && t.wave_tag == 0xFF) {
    result = packet_aac(file, &stream, start, emit, live, context, first, end, detail);
  } else
#endif
  if (!classic_sound_label(t.wave_tag, t.bits, t.channels, t.block_align, t.sample_rate)) {
    result = AUDIO_DECODE_NO_TRACK;
  } else {
    struct state* s = calloc(1, sizeof *s);
    if (s) {
      s->in = (struct input){.file = file, .track = &t, .stream_data = &stream,
                             .live = live, .ctx = context};
#ifdef WUFFS_VIEWER_TS
      if (reader.cursor) s->in.ts = &reader;
#endif
      result = run(s, start, emit, first, end, detail);
      aac_pcm_output_close(&s->out);
      free(s->mp3);
      free(s);
    } else {
      *detail = "Could not allocate the MPEG audio state.";
      result = AUDIO_DECODE_ERROR;
    }
  }
  free(stream.extra);
  free(stream.spans);
#ifdef WUFFS_VIEWER_TS
  if (reader.cursor) classic_transport_end(reader.cursor);
#endif
  MS_TRACE(AUDIO_FRAGMENT_END, id, result, start, 0);
  return result;
}

static enum audio_decode_result with_track(FILE* file, uint64_t id, int64_t start,
    audio_emit_pcm emit, audio_continue live, void* context, int64_t* first, int64_t* end,
    const char** detail) {
  *detail = NULL;
  avi_index* index = avi_open(file, live, context);
  if (!index) {
    if (live && !live(context)) return AUDIO_DECODE_STOPPED;
    *detail = "Cannot index AVI audio.";
    return AUDIO_DECODE_ERROR;
  }
  size_t stream = select_audio(index, id);
  MS_TRACE(AUDIO_AVI_INDEX, id, stream, start, emit != NULL);
  enum audio_decode_result ret = AUDIO_DECODE_NO_TRACK;
  if (stream != SIZE_MAX) {
    struct state* s = calloc(1, sizeof *s);
    if (s) {
      s->in = (struct input){.file = file, .index = index, .track = &index->tracks[stream],
                            .stream = stream, .live = live, .ctx = context};
      ret = run(s, start, emit, first, end, detail);
      aac_pcm_output_close(&s->out);
      free(s->mp3);
      free(s);
    } else {
      *detail = "Could not allocate the AVI audio state.";
      ret = AUDIO_DECODE_ERROR;
    }
  }
  avi_close(index);
  MS_TRACE(AUDIO_AVI_END, id, stream, ret, 0);
  return ret;
}

enum audio_decode_result avi_play_native_track_from(
    FILE* file, uint64_t id, int64_t start, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail) {
  if (!emit || !detail) return AUDIO_DECODE_ERROR;
  return with_track(file, id, start, emit, live, context, NULL, NULL, detail);
}

bool avi_scan_native_track(FILE* file, uint64_t id, audio_continue live, void* context,
                           int64_t* first, int64_t* end) {
  const char* detail;
  return with_track(file, id, INT64_MIN, NULL, live, context, first, end, &detail) ==
      AUDIO_DECODE_COMPLETE;
}
