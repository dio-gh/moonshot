#include "native_opus.h"
#include "opus_pcm_timeline.h"

#include <stdlib.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__OPUS
#include "wuffs-opus-native.c"

#include "native_multistream.h"

struct playback {
  wuffs_opus__decoder decoder;
  struct native_multistream* multistream;
  struct opus_pcm_timeline timeline;
  opus_play_continue keep_going;
  unsigned* mapping_family;
  enum opus_native_phase phase;
  int16_t samples[2 * OPUS_PLAY_MAX_PACKET_FRAMES];
};

static bool continue_decoding(void* context) {
  struct playback* play = context;
  return !play->keep_going || play->keep_going(play->timeline.context);
}

bool native_opus_head_prefix(const uint8_t* head, size_t head_len, unsigned* channels,
                             unsigned* family, uint32_t* pre_skip) {
  wuffs_opus__head reader;
  if (!head || wuffs_opus__head__initialize(&reader, sizeof reader, WUFFS_VERSION, 0).repr ||
      wuffs_opus__head__decode_prefix(&reader, wuffs_base__make_slice_u8((uint8_t*)head, head_len))
          .repr) {
    return false;
  }
  if (channels) *channels = wuffs_opus__head__channels(&reader);
  if (family) *family = wuffs_opus__head__mapping_family(&reader);
  if (pre_skip) *pre_skip = wuffs_opus__head__pre_skip(&reader);
  return true;
}

static const char* read_track(void* context,
                              const struct opus_webm_track* track) {
  struct playback* play = context;
  // The demuxer verifies at least the 19-byte OpusHead prefix.
  unsigned family;
  if (!native_opus_head_prefix(track->codec_private, track->codec_private_len, NULL, &family,
                               NULL)) {
    return "missing or invalid OpusHead CodecPrivate";
  }
  if (play->mapping_family) {
    *play->mapping_family = family;
  }
  if (family != 0) {
    play->multistream = calloc(1, sizeof *play->multistream);
    if (!play->multistream) {
      return "cannot allocate native multistream Opus layout";
    }
    const char* error = native_multistream_configure(
        play->multistream, track->codec_private, track->codec_private_len);
    if (error) {
      return error;
    }
    wuffs_opus__multistream* layout = &play->multistream->layout;
    if (play->phase != OPUS_NATIVE_PHASE_AUTO) {
      uint32_t streams = wuffs_opus__multistream__streams(layout);
      for (uint32_t i = 0; i < streams; ++i) {
        wuffs_base__status status = wuffs_opus__decoder__set_phase_inversion(
            play->multistream->streams[i], play->phase == OPUS_NATIVE_PHASE_ON);
        if (status.repr) {
          return wuffs_base__status__message(&status);
        }
      }
    }
    return opus_pcm_set_track(&play->timeline, track,
                              wuffs_opus__multistream__channels(layout),
                              wuffs_opus__multistream__pre_skip(layout));
  }
  wuffs_base__status status = wuffs_opus__decoder__configure(
      &play->decoder, wuffs_base__make_slice_u8((uint8_t*)track->codec_private,
                                                track->codec_private_len));
  if (!status.repr && play->phase != OPUS_NATIVE_PHASE_AUTO) {
    status = wuffs_opus__decoder__set_phase_inversion(
        &play->decoder, play->phase == OPUS_NATIVE_PHASE_ON);
  }
  if (status.repr) {
    return wuffs_base__status__message(&status);
  }
  return opus_pcm_set_track(&play->timeline, track,
                            wuffs_opus__decoder__channels(&play->decoder),
                            wuffs_opus__decoder__pre_skip(&play->decoder));
}

static const char* read_packet(void* context,
                               const struct opus_webm_packet* packet) {
  struct playback* play = context;
  if (!continue_decoding(play)) {
    return opus_webm_stopped;
  }
  uint32_t frames;
  int16_t* samples = play->samples;
  if (play->multistream) {
    const char* error =
        native_multistream_decode(play->multistream, packet->data, packet->len);
    if (error) {
      return error;
    }
    frames = play->multistream->samples;
    samples = play->multistream->pcm;
  } else {
    wuffs_base__status status = wuffs_opus__decoder__decode(
        &play->decoder,
        wuffs_base__make_slice_u8((uint8_t*)packet->data, packet->len),
        wuffs_base__make_slice_u8((uint8_t*)samples, sizeof play->samples));
    if (status.repr) {
      return wuffs_base__status__message(&status);
    }
    frames = wuffs_opus__decoder__decoded_samples(&play->decoder);
  }
  if (frames != packet->duration_samples) {
    return "native decoder and container packet durations disagree";
  }
  const uint16_t endian = 1;
  if (*(const uint8_t*)&endian != 1) {
    uint8_t* bytes = (uint8_t*)samples;
    size_t count = (size_t)frames * play->timeline.channels;
    for (size_t i = 0; i < count; ++i) {
      uint16_t word = wuffs_base__peek_u16le__no_bounds_check(bytes + 2 * i);
      samples[i] =
          word > INT16_MAX ? (int16_t)((int32_t)word - 65536) : (int16_t)word;
    }
  }
  return opus_pcm_emit(&play->timeline, packet, samples);
}

static enum opus_play_result decode_webm(
    FILE* source,
    uint64_t track,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    enum opus_native_phase phase,
    const char** detail) {
  if (detail) {
    *detail = NULL;
  }
  if (!source || !pcm) {
    if (detail) {
      *detail = "Opus decode requires an input and a PCM callback";
    }
    return OPUS_PLAY_ERROR;
  }
  if (phase != OPUS_NATIVE_PHASE_AUTO && phase != OPUS_NATIVE_PHASE_OFF &&
      phase != OPUS_NATIVE_PHASE_ON) {
    if (detail) {
      *detail = "invalid Opus phase policy";
    }
    return OPUS_PLAY_ERROR;
  }
  struct playback* play = calloc(1, sizeof *play);
  if (!play) {
    if (detail) {
      *detail = "cannot allocate native Opus decoder";
    }
    return OPUS_PLAY_ERROR;
  }
  play->timeline.pcm = pcm;
  play->timeline.context = context;
  play->keep_going = keep_going;
  play->mapping_family = mapping_family;
  play->phase = phase;
  wuffs_base__status status = wuffs_opus__decoder__initialize(
      &play->decoder, sizeof play->decoder, WUFFS_VERSION, 0);
  const char* error = status.repr
                          ? wuffs_base__status__message(&status)
                          : opus_webm_read_track(source, 0, track, play, read_track,
                                                 read_packet, continue_decoding);
  bool have_track = play->timeline.channels != 0;
  if (play->multistream) {
    native_multistream_free(play->multistream);
    free(play->multistream);
  }
  free(play);
  if (error == opus_webm_stopped) {
    return OPUS_PLAY_STOPPED;
  }
  if (error == opus_webm_no_track || (!error && !have_track)) {
    return OPUS_PLAY_NO_TRACK;
  }
  if (error) {
    if (detail) {
      *detail = error;
    }
    return OPUS_PLAY_ERROR;
  }
  return OPUS_PLAY_COMPLETE;
}

enum opus_play_result native_opus_decode_webm_with_phase(
    FILE* source,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    enum opus_native_phase phase,
    const char** detail) {
  return decode_webm(source, 0, pcm, keep_going, context, mapping_family, phase, detail);
}

enum opus_play_result native_opus_decode_webm_track(
    FILE* source,
    uint64_t track,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    const char** detail) {
  return decode_webm(source, track, pcm, keep_going, context, mapping_family,
                     OPUS_NATIVE_PHASE_AUTO, detail);
}

enum opus_play_result native_opus_decode_webm_with_family(
    FILE* source,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    const char** detail) {
  return native_opus_decode_webm_with_phase(
      source, pcm, keep_going, context, mapping_family, OPUS_NATIVE_PHASE_AUTO,
      detail);
}

enum opus_play_result native_opus_decode_webm(FILE* source,
                                              opus_play_pcm pcm,
                                              opus_play_continue keep_going,
                                              void* context,
                                              const char** detail) {
  return native_opus_decode_webm_with_family(source, pcm, keep_going, context,
                                             NULL, detail);
}

struct native_opus_stream {
  wuffs_opus__decoder decoder;
  struct native_multistream* multistream;
  unsigned channels, family;
  uint32_t pre_skip;
  int16_t samples[2 * OPUS_PLAY_MAX_PACKET_FRAMES];
};

void native_opus_stream_close(struct native_opus_stream* stream) {
  if (!stream) return;
  if (stream->multistream) {
    native_multistream_free(stream->multistream);
    free(stream->multistream);
  }
  free(stream);
}

struct native_opus_stream* native_opus_stream_open(const uint8_t* head, size_t head_len,
                                                   const char** error) {
  *error = NULL;
  unsigned family;
  if (!native_opus_head_prefix(head, head_len, NULL, &family, NULL)) {
    *error = "missing or invalid OpusHead";
    return NULL;
  }
  struct native_opus_stream* stream = calloc(1, sizeof *stream);
  if (!stream) {
    *error = "cannot allocate native Opus decoder";
    return NULL;
  }
  stream->family = family;
  if (stream->family != 0) {
    stream->multistream = calloc(1, sizeof *stream->multistream);
    *error = stream->multistream
                 ? native_multistream_configure(stream->multistream, head, head_len)
                 : "cannot allocate native multistream Opus layout";
    if (!*error) {
      stream->channels = wuffs_opus__multistream__channels(&stream->multistream->layout);
      stream->pre_skip = wuffs_opus__multistream__pre_skip(&stream->multistream->layout);
    }
  } else {
    wuffs_base__status status = wuffs_opus__decoder__initialize(
        &stream->decoder, sizeof stream->decoder, WUFFS_VERSION, 0);
    if (!status.repr) {
      status = wuffs_opus__decoder__configure(
          &stream->decoder, wuffs_base__make_slice_u8((uint8_t*)head, head_len));
    }
    if (status.repr) {
      *error = wuffs_base__status__message(&status);
    } else {
      stream->channels = wuffs_opus__decoder__channels(&stream->decoder);
      stream->pre_skip = wuffs_opus__decoder__pre_skip(&stream->decoder);
    }
  }
  if (*error) {
    native_opus_stream_close(stream);
    return NULL;
  }
  return stream;
}

unsigned native_opus_stream_channels(const struct native_opus_stream* stream) {
  return stream->channels;
}

unsigned native_opus_stream_family(const struct native_opus_stream* stream) {
  return stream->family;
}

uint32_t native_opus_stream_pre_skip(const struct native_opus_stream* stream) {
  return stream->pre_skip;
}

uint32_t native_opus_stream_samples(const struct native_opus_stream* stream, const uint8_t* data,
                                    size_t len) {
  wuffs_opus__packet packet;
  if (wuffs_opus__packet__initialize(&packet, sizeof packet, WUFFS_VERSION, 0).repr) return 0;
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)data, len);
  bool delimited = stream->multistream &&
                   wuffs_opus__multistream__streams(&stream->multistream->layout) > 1;
  wuffs_base__status status = delimited ? wuffs_opus__packet__decode_self_delimited(&packet, src)
                                        : wuffs_opus__packet__decode(&packet, src);
  return status.repr ? 0 : wuffs_opus__packet__samples_per_packet(&packet);
}

const char* native_opus_stream_decode(struct native_opus_stream* stream, const uint8_t* data,
                                      size_t len, const int16_t** pcm, uint32_t* frames) {
  int16_t* samples = stream->samples;
  if (stream->multistream) {
    const char* error = native_multistream_decode(stream->multistream, data, len);
    if (error) return error;
    *frames = stream->multistream->samples;
    samples = stream->multistream->pcm;
  } else {
    wuffs_base__status status = wuffs_opus__decoder__decode(
        &stream->decoder, wuffs_base__make_slice_u8((uint8_t*)data, len),
        wuffs_base__make_slice_u8((uint8_t*)samples, sizeof stream->samples));
    if (status.repr) return wuffs_base__status__message(&status);
    *frames = wuffs_opus__decoder__decoded_samples(&stream->decoder);
  }
  const uint16_t endian = 1;
  if (*(const uint8_t*)&endian != 1) {
    uint8_t* bytes = (uint8_t*)samples;
    size_t count = (size_t)*frames * stream->channels;
    for (size_t i = 0; i < count; ++i) {
      uint16_t word = wuffs_base__peek_u16le__no_bounds_check(bytes + 2 * i);
      samples[i] = word > INT16_MAX ? (int16_t)((int32_t)word - 65536) : (int16_t)word;
    }
  }
  *pcm = samples;
  return NULL;
}
