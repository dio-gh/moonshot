#ifndef MOONSHOT_OPUS_PCM_TIMELINE_H
#define MOONSHOT_OPUS_PCM_TIMELINE_H

#include "opus_pcm.h"
#include "opuswebm.h"

struct opus_pcm_start {
  bool initial;
  int64_t expected_ns, shift_ns;
};

struct opus_pcm_timeline {
  opus_play_pcm pcm;
  void* context;
  unsigned channels;
  uint32_t pre_skip;
  int64_t codec_delay_ns;
  struct opus_pcm_start start;
};

static const uint64_t ns_per_second = UINT64_C(1000000000);

static uint64_t opus_pcm_to_samples(uint64_t ns) {
  return ((ns / ns_per_second) * OPUS_PLAY_SAMPLE_RATE) +
         (((ns % ns_per_second) * OPUS_PLAY_SAMPLE_RATE + (ns_per_second / 2)) /
          ns_per_second);
}

static int64_t opus_pcm_to_nanoseconds(uint32_t samples) {
  return (int64_t)(((samples * ns_per_second) + (OPUS_PLAY_SAMPLE_RATE / 2)) /
                   OPUS_PLAY_SAMPLE_RATE);
}

static const char* opus_pcm_set_track(struct opus_pcm_timeline* timeline,
                                      const struct opus_webm_track* track,
                                      unsigned channels,
                                      uint32_t pre_skip) {
  if (track->has_codec_delay &&
      opus_pcm_to_samples(track->codec_delay_ns) != pre_skip) {
    return "Opus CodecDelay disagrees with OpusHead pre-skip";
  }
  timeline->channels = channels;
  timeline->pre_skip = pre_skip;
  timeline->codec_delay_ns = track->has_codec_delay
                                 ? (int64_t)track->codec_delay_ns
                                 : opus_pcm_to_nanoseconds(pre_skip);
  timeline->start = (struct opus_pcm_start){.initial = track->has_codec_delay && pre_skip &&
      track->codec_delay_ns * OPUS_PLAY_SAMPLE_RATE == pre_skip * ns_per_second};
  return NULL;
}

struct opus_pcm_slice {
  uint32_t first;
  uint32_t frames;
  int64_t timestamp_ns;
};

static const char* opus_pcm_select(struct opus_pcm_timeline* timeline,
                                   const struct opus_webm_packet* packet,
                                   struct opus_pcm_slice* slice) {
  uint32_t frames = packet->duration_samples;
  // Lavf can round PTS and delay separately. For a half-tick delay
  // and a whole-tick packet, the negative first PTS rounds down and
  // the positive next PTS rounds up. Their half-tick intervals touch
  // at the exact sample boundary iff the second PTS is one tick late.
  // Keep the original timestamps on every other start. A shift applies
  // once to the whole suffix, preserving all later gaps and overlaps.
  struct opus_pcm_start* start = &timeline->start;
  if (start->initial) {
    start->initial = false;
    uint64_t tick = packet->rounding_tick_ns;
    uint64_t duration = (uint64_t)opus_pcm_to_nanoseconds(frames);
    if (tick && tick < 2500000 && !packet->timestamp_ns && !packet->invisible &&
        !packet->discard_padding_ns && timeline->pre_skip < frames && !(duration % tick) &&
        2 * ((uint64_t)timeline->codec_delay_ns % tick) == tick)
      start->expected_ns = (int64_t)(duration + tick);
  } else if (start->expected_ns) {
    if (packet->timestamp_ns == start->expected_ns && !packet->invisible && !packet->discard_padding_ns)
      start->shift_ns = (int64_t)packet->rounding_tick_ns;
    start->expected_ns = 0;
  }
  int64_t delay = timeline->codec_delay_ns + start->shift_ns;
  uint32_t begin = timeline->pre_skip < frames ? timeline->pre_skip : frames;
  timeline->pre_skip -= begin;
  uint32_t end = frames;
  int64_t padding = packet->discard_padding_ns;
  uint64_t magnitude = padding < 0 ? 0 - (uint64_t)padding : (uint64_t)padding;
  uint64_t trim = opus_pcm_to_samples(magnitude);
  if (trim > frames) {
    return "Opus packet discard padding exceeds its duration";
  }
  if (padding < 0 && trim > begin) {
    begin = (uint32_t)trim;
  } else if (padding > 0) {
    end -= (uint32_t)trim;
  }
  if (begin >= end || packet->invisible) {
    return NULL;
  }
  if (packet->timestamp_ns < delay) {
    // RFC 9559 §11.2 requires decoding without presenting negative times.
    // Compare the unsigned deficit with the retained packet's duration
    // before converting it, including at the signed timestamp boundary.
    uint64_t before_zero =
        (uint64_t)delay - (uint64_t)packet->timestamp_ns;
    if (before_zero >= (uint64_t)opus_pcm_to_nanoseconds(end)) {
      return NULL;
    }
    // Invert the same nearest-nanosecond rounding used to timestamp a
    // retained sample. A two-sample CodecDelay rounds to 41,667 ns.
    uint64_t first = (before_zero * OPUS_PLAY_SAMPLE_RATE - OPUS_PLAY_SAMPLE_RATE / 2 +
                      ns_per_second - 1) / ns_per_second;
    if (first >= end) {
      return NULL;
    }
    if (first > begin) {
      begin = (uint32_t)first;
    }
  }
  int64_t timestamp = packet->timestamp_ns - delay;
  int64_t trim_ns = opus_pcm_to_nanoseconds(begin);
  if (timestamp > INT64_MAX - trim_ns) {
    return "Opus timestamp overflow";
  }
  *slice = (struct opus_pcm_slice){begin, end - begin, timestamp + trim_ns};
  return NULL;
}

static inline const char* opus_pcm_emit(struct opus_pcm_timeline* timeline,
                                        const struct opus_webm_packet* packet,
                                        const int16_t* samples) {
  struct opus_pcm_slice slice = {0};
  const char* error = opus_pcm_select(timeline, packet, &slice);
  if (error || !slice.frames) return error;
  if (!timeline->pcm(timeline->context,
                     samples + (size_t)slice.first * timeline->channels, slice.frames,
                     timeline->channels, slice.timestamp_ns)) {
    return opus_webm_stopped;
  }
  return NULL;
}

#endif
