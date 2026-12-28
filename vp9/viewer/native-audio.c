#include "audio-output.h"
#include "moon-trace.h"
#ifdef WUFFS_VIEWER_CLASSIC
#include "avi-audio.h"
#include "../../classic/container.h"
#endif
#ifdef WUFFS_VIEWER_AVC
#include "media-prefix.h"
#endif
#include "../../opus/native_opus.h"
#include "../../opus/opus_pcm_timeline.h"
#include "../../opus/opus_speaker_layout.h"
#ifdef WUFFS_VIEWER_MP4_AUDIO
#include "mp4-audio.h"
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
#include "mkv-audio.h"
#endif
#include "standalone-audio.h"

#include <stdlib.h>
#ifdef WUFFS_VIEWER_MP4_AUDIO
// Declarations only: mp4-audio.c holds the Wuffs AAC implementation, whose
// downmixer presents surround Opus on stereo and mono endpoints.
#define WUFFS_NONMONOLITHIC
#include "wuffs-aac.c"
#include "aac-pcm.h"
#endif

struct native_audio {
  audio_emit_pcm emit;
  audio_continue keep_going;
  void* context;
  unsigned family;
  int16_t* ordered;
  const char* error;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  // Surround Opus: FFmpeg's stereo downmix, or passthrough to speakers the
  // endpoint has (aac-pcm.h). Windows never downmixes.
  struct aac_pcm_output out;
  unsigned out_channels;
#endif
};

static bool supported_speakers(unsigned family, unsigned channels) {
  return channels && ((family == 0 && channels <= 2) ||
                     (family == 1 && channels <= OPUS_SPEAKER_CHANNELS));
}

static bool emit_pcm(void* context, const int16_t* samples, size_t frames,
                     unsigned channels, int64_t timestamp_ns) {
  struct native_audio* audio = context;
  if (!supported_speakers(audio->family, channels) || frames > OPUS_PLAY_MAX_PACKET_FRAMES) {
    audio->error = "Windows playback requires conventional mono, stereo or surround Opus.";
    return false;
  }
  if (channels > 2) {
    if (!audio->ordered) {
      audio->ordered = malloc(OPUS_PLAY_MAX_PACKET_FRAMES * OPUS_SPEAKER_CHANNELS * sizeof *samples);
      if (!audio->ordered) {
        audio->error = "Allocating the Opus speaker-order buffer failed.";
        return false;
      }
    }
    const uint8_t* order = opus_speaker_layouts[channels].wave_to_vorbis;
    for (size_t i = 0; i < frames * channels; i += channels) {
      for (unsigned ch = 0; ch < channels; ++ch) audio->ordered[i + ch] = samples[i + order[ch]];
    }
    samples = audio->ordered;
#ifdef WUFFS_VIEWER_MP4_AUDIO
    if (audio->out_channels != channels) {
      struct aac_downmix_matrix matrix;
      const char* error = aac_downmix_stereo_matrix(channels, opus_speaker_layouts[channels].mask,
                                                    &matrix)
          ? aac_pcm_output_open(&audio->out, OPUS_PLAY_SAMPLE_RATE, channels, &matrix)
          : "Opus surround channels that FFmpeg cannot downmix are unsupported.";
      if (error) {
        audio->error = error;
        return false;
      }
      audio->out_channels = channels;
    }
    // The output's buffers hold AAC_PCM_CHUNK frames at a time.
    for (size_t done = 0; done < frames;) {
      size_t n = frames - done < AAC_PCM_CHUNK ? frames - done : AAC_PCM_CHUNK;
      const char* detail = NULL;
      int64_t at = timestamp_ns + (int64_t)(done * 1000000000u / OPUS_PLAY_SAMPLE_RATE);
      enum audio_decode_result step = aac_pcm_emit(&audio->out, samples + done * channels, n, at,
                                                   audio->emit, audio->context, &detail);
      if (detail) audio->error = detail;
      if (step != AUDIO_DECODE_COMPLETE) return false;
      done += n;
    }
    return true;
#endif
  }
  return audio->emit(audio->context, samples, frames, channels, timestamp_ns);
}

static bool keep_reading(void* context) {
  struct native_audio* audio = context;
  return !audio->keep_going || audio->keep_going(audio->context);
}

// Explicit IDs belong to a container. On auto-selection the Wuffs EBML
// prefix already rules out all standalone audio formats. In particular,
// avoid allocating and reading the Ogg and raw AAC windows on every seek.
static bool probe_standalone(FILE* source, uint64_t id) {
  if (id) return false;
#ifdef WUFFS_VIEWER_AVC
  if (source && !ftell(source)) {
    bool ebml = viewer_read_ebml_prefix(source);
    if (!fseek(source, 0, SEEK_SET) && ebml) return false;
  }
#else
  (void)source;
#endif
  return true;
}

#ifdef WUFFS_VIEWER_MKV_AUDIO
// A caller-selected track cannot fall back to the first Opus track when
// the file has changed or the requested track is no longer available.
static bool matroska_adapter(enum mkv_audio_codec codec, uint64_t id) {
  if (id && codec == MKV_AUDIO_NONE) return true;
  return codec == MKV_AUDIO_AAC || codec == MKV_AUDIO_FLAC || codec == MKV_AUDIO_PCM ||
         codec == MKV_AUDIO_MP3 || codec == MKV_AUDIO_AC3 || codec == MKV_AUDIO_TRUEHD ||
         codec == MKV_AUDIO_VORBIS ||
         codec == MKV_AUDIO_UNSUPPORTED;
}
#endif

static enum audio_decode_result play_opus_track(
    FILE* source, uint64_t opus_track, int64_t start_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  struct native_audio audio = {.emit = emit, .keep_going = keep_going, .context = context};
  MS_TRACE(AUDIO_OPUS, opus_track, start_ns, 0, 0);
#ifdef WUFFS_VIEWER_MP4_AUDIO
  enum opus_play_result result = native_opus_decode_webm_seek(
      source, opus_track, start_ns, aac_history_opus(source), emit_pcm, keep_reading,
      &audio, &audio.family, detail);
#else
  (void)start_ns;
  enum opus_play_result result = native_opus_decode_webm_track(
      source, opus_track, emit_pcm, keep_reading, &audio, &audio.family, detail);
#endif
  MS_TRACE(AUDIO_OPUS_END, opus_track, result, audio.family, audio.error != NULL);
  free(audio.ordered);
#ifdef WUFFS_VIEWER_MP4_AUDIO
  aac_pcm_output_close(&audio.out);
#endif
  if (audio.error) {
    *detail = audio.error;
    return AUDIO_DECODE_ERROR;
  }
  switch (result) {
    case OPUS_PLAY_COMPLETE: return AUDIO_DECODE_COMPLETE;
    case OPUS_PLAY_NO_TRACK: return AUDIO_DECODE_NO_TRACK;
    case OPUS_PLAY_STOPPED: return AUDIO_DECODE_STOPPED;
    case OPUS_PLAY_ERROR: return AUDIO_DECODE_ERROR;
  }
  return AUDIO_DECODE_ERROR;
}

enum audio_decode_result vp9_play_native_audio(
    FILE* source, audio_emit_pcm emit, audio_continue keep_going, void* context,
    const char** detail) {
  return vp9_play_native_track_from(source, 0, INT64_MIN, emit, keep_going, context, detail);
}

enum audio_decode_result vp9_play_native_audio_from(
    FILE* source, int64_t start_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  return vp9_play_native_track_from(source, 0, start_ns, emit, keep_going, context, detail);
}

enum audio_decode_result vp9_play_native_track_from(
    FILE* source, uint64_t id, int64_t start_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  if (!source || !emit || !detail) return AUDIO_DECODE_ERROR;
  MS_TRACE(AUDIO_PROBE, id, start_ns, 0, 0);
#ifdef WUFFS_VIEWER_CLASSIC
  if (avi_source(source)) {
    MS_TRACE(AUDIO_AVI, id, start_ns, 0, 0);
    return avi_play_native_track_from(source, id, start_ns, emit, keep_going, context, detail);
  }
#endif
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (mp4_audio_detect(source)) {
    return mp4_play_native_track_from(source, id, start_ns, emit, keep_going, context, detail);
  }
#endif
#ifdef WUFFS_VIEWER_CLASSIC
  sound_select_fn* select_audio = fragmented_audio_source(source);
  if (select_audio) {
    MS_TRACE(AUDIO_FRAGMENTED, id, start_ns, 0, 0);
    return fragmented_audio(source, select_audio, id, start_ns, emit, keep_going,
                            context, NULL, NULL, detail);
  }
#endif
#ifdef WUFFS_VIEWER_AVC
  // The recorder variant only has video.
  if (avc_play_program_source(source)) return AUDIO_DECODE_NO_TRACK;
#endif
  const struct standalone_audio* solo =
      probe_standalone(source, id) ? standalone_audio_probe(source) : NULL;
  if (solo) {
    MS_TRACE(AUDIO_STANDALONE, id, start_ns, solo->share_history, 0);
    return solo->play(source, start_ns, emit, keep_going, context, detail);
  }
  uint64_t opus_track = 0;
#ifdef WUFFS_VIEWER_MKV_AUDIO
  enum mkv_audio_codec codec;
  if (!mkv_audio_detect_track_live(source, id, &opus_track, &codec, keep_going, context)) {
    if (detail) *detail = NULL;
    return AUDIO_DECODE_STOPPED;
  }
  MS_TRACE(AUDIO_MKV_SELECT, id, start_ns, opus_track, codec);
  if (matroska_adapter(codec, id)) {
    return mkv_play_native_track_from(source, id, start_ns, emit, keep_going, context, detail);
  }
#endif
  // Restore exact prediction and PLC history or replay from the file start.
  if (id && !opus_track) return AUDIO_DECODE_NO_TRACK;
  return play_opus_track(source, opus_track, start_ns, emit, keep_going, context, detail);
}

struct audio_extent {
  struct opus_pcm_timeline timeline;
  audio_continue keep_going;
  void* context;
  bool have_samples;
  int64_t first;
  int64_t end;
};

static const char* extent_track(void* context, const struct opus_webm_track* track) {
  struct audio_extent* scan = context;
  // The OpusHead fields, read by opus/head.wuffs.
  unsigned channels, family;
  uint32_t pre_skip;
  if (!native_opus_head_prefix(track->codec_private, track->codec_private_len, &channels, &family,
                               &pre_skip) ||
      !supported_speakers(family, channels)) {
    return "Windows playback requires conventional mono, stereo or surround Opus.";
  }
  return opus_pcm_set_track(&scan->timeline, track, channels, pre_skip);
}

static const char* extent_packet(void* context, const struct opus_webm_packet* packet) {
  struct audio_extent* scan = context;
  struct opus_pcm_slice slice = {0};
  const char* error = opus_pcm_select(&scan->timeline, packet, &slice);
  if (error || !slice.frames) return error;
  MS_TRACE(AUDIO_OPUS_EXTENT, slice.timestamp_ns, slice.frames, 0, 0);
  int64_t duration = opus_pcm_to_nanoseconds(slice.frames);
  if (slice.timestamp_ns > INT64_MAX - duration) return "Opus audio extent overflows.";
  int64_t end = slice.timestamp_ns + duration;
  if (!scan->have_samples) scan->first = slice.timestamp_ns;
  if (!scan->have_samples || end > scan->end) scan->end = end;
  scan->have_samples = true;
  return NULL;
}

static bool extent_continue(void* context) {
  struct audio_extent* scan = context;
  return !scan->keep_going || scan->keep_going(scan->context);
}

bool vp9_scan_native_audio(FILE* source, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  return vp9_scan_native_track(source, 0, keep_going, context, first, end);
}

bool vp9_scan_native_track(FILE* source, uint64_t id, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  if (!source || !first || !end) return false;
  MS_TRACE(AUDIO_PROBE_EXTENT, id, 0, 0, 0);
#ifdef WUFFS_VIEWER_CLASSIC
  if (avi_source(source)) return avi_scan_native_track(source, id, keep_going, context, first, end);
#endif
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (mp4_audio_detect(source)) {
    return mp4_scan_native_track(source, id, keep_going, context, first, end);
  }
#endif
#ifdef WUFFS_VIEWER_CLASSIC
  sound_select_fn* select_audio = fragmented_audio_source(source);
  if (select_audio) {
    const char* detail;
    return fragmented_audio(source, select_audio, id, INT64_MIN, NULL, keep_going,
                            context, first, end, &detail) == AUDIO_DECODE_COMPLETE;
  }
#endif
#ifdef WUFFS_VIEWER_AVC
  if (avc_play_program_source(source)) return false;
#endif
  const struct standalone_audio* solo =
      probe_standalone(source, id) ? standalone_audio_probe(source) : NULL;
  if (solo) return solo->scan(source, keep_going, context, first, end);
  uint64_t opus_track = 0;
#ifdef WUFFS_VIEWER_MKV_AUDIO
  enum mkv_audio_codec codec;
  if (!mkv_audio_detect_track_live(source, id, &opus_track, &codec, keep_going, context))
    return false;
  if (matroska_adapter(codec, id)) {
    return mkv_scan_native_track(source, id, keep_going, context, first, end);
  }
#endif
  if (id && !opus_track) return false;
  struct audio_extent scan = {.keep_going = keep_going, .context = context};
#ifdef WUFFS_VIEWER_MP4_AUDIO
  const char* error = native_opus_history_scan(source, opus_track, aac_history_opus(source),
                                               &scan, extent_track, extent_packet, extent_continue);
#else
  const char* error = opus_webm_read_track(source, 0, opus_track, &scan, extent_track,
                                           extent_packet, extent_continue);
#endif
  if (error || !scan.have_samples) return false;
  *first = scan.first;
  *end = scan.end;
  return true;
}
