#include "native_opus.h"
#include "opus_pcm_timeline.h"

#include <stdlib.h>
#ifdef WUFFS_VIEWER_MP4_AUDIO
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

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
#ifdef WUFFS_VIEWER_MP4_AUDIO
  struct native_opus_history* history;
  uint64_t track;
  int64_t seek_ns, prefix_end;
  bool tried_restore, caught_up;
#endif
  int16_t samples[2 * OPUS_PLAY_MAX_PACKET_FRAMES];
};

#ifdef WUFFS_VIEWER_MP4_AUDIO
// Opus prediction and PLC can retain bits from the start of the stream.
// Never reset at a cue or assume a fixed preroll reproduces the same PCM.
// Save the complete Wuffs objects at finished Blocks, outside decode calls.
// No host pointers, scratch PCM, or demux buffers are copied.
enum { OPUS_HISTORY_SLOTS = 512, OPUS_HISTORY_BYTES = 48 * 1024 * 1024 };
struct opus_snapshot {
  struct opus_webm_boundary boundary;
  uint64_t next_packet;
  int64_t decoded;
  int64_t end;
  uint32_t pre_skip;
  struct opus_pcm_start start;
  wuffs_opus__decoder* decoders;
};

struct native_opus_history {
  SRWLOCK lock;
  uint64_t track;
  bool mp4;
  unsigned streams, count;
  int64_t high, spacing;
  struct opus_snapshot points[OPUS_HISTORY_SLOTS];
};

struct native_opus_history* native_opus_history_create(void) {
  struct native_opus_history* h = calloc(1, sizeof *h);
  if (h) h->spacing = INT64_C(1000000000);
  return h;
}

void native_opus_history_free(struct native_opus_history* h) {
  if (!h) return;
  for (unsigned i = 0; i < OPUS_HISTORY_SLOTS; ++i) free(h->points[i].decoders);
  free(h);
}

static void checkpoint_copy(wuffs_opus__decoder* decoder, struct native_multistream* multi,
                            unsigned streams, struct opus_snapshot* s, bool restore) {
  for (unsigned i = 0; i < streams; ++i) {
    wuffs_opus__decoder* d = multi ? multi->streams[i] : decoder;
    if (restore) memcpy(d, s->decoders + i, sizeof *d);
    else memcpy(s->decoders + i, d, sizeof *d);
  }
}

// Shared by the two packet readers. The caller holds the history lock
// through copying all substreams and the matching container position.
static struct opus_snapshot* checkpoint_append(struct native_opus_history* h, int64_t end) {
  if (h->count) {
    int64_t previous = h->points[h->count - 1].end;
    if (end <= previous || (uint64_t)end - (uint64_t)previous < (uint64_t)h->spacing) return NULL;
  }
  size_t bytes = sizeof(wuffs_opus__decoder) * h->streams;
  size_t limit = OPUS_HISTORY_BYTES / bytes;
  if (limit > OPUS_HISTORY_SLOTS) limit = OPUS_HISTORY_SLOTS;
  if (limit < 2) return NULL;
  if (h->count == limit) {
    // Recycle discarded storage without freeing decoder objects under the lock.
    unsigned kept = 0;
    for (unsigned i = 1; i < h->count; i += 2) {
      wuffs_opus__decoder* spare = h->points[kept].decoders;
      h->points[kept++] = h->points[i];
      h->points[i].decoders = spare;
    }
    h->count = kept;
    if (h->spacing <= INT64_MAX / 2) h->spacing *= 2;
  }
  struct opus_snapshot* s = &h->points[h->count];
  if (!s->decoders) s->decoders = malloc(bytes);
  if (!s->decoders) return NULL;
  s->end = end;
  ++h->count;
  return s;
}

static bool checkpoint_block(void* context, struct opus_webm_boundary* boundary) {
  struct playback* play = context;
  struct native_opus_history* h = play->history;
  if (!h || !play->prefix_end) return false;
  AcquireSRWLockExclusive(&h->lock);
  bool first = !play->tried_restore;
  if (first) {
    play->tried_restore = true;
    unsigned streams = play->multistream
        ? wuffs_opus__multistream__streams(&play->multistream->layout) : 1;
    if (!h->streams) {
      h->track = play->track;
      h->streams = streams;
    }
    if (h->mp4 || !streams || streams != h->streams || play->track != h->track) {
      play->history = NULL;
      ReleaseSRWLockExclusive(&h->lock);
      return false;
    }
  }
  // Another worker can publish a verified state during a long prefix
  // decode. Permit one more forward jump, saving at least a second of
  // timeline. Never wait for a producer or copy an in-progress Block.
  if (!play->caught_up && play->seek_ns > play->prefix_end && h->high > play->prefix_end &&
      h->count && h->points[h->count - 1].boundary.position > boundary->position) {
    // The origin was emitted normally. Even for a seek past EOF, keep
    // the final packet establishing the presentation extent. Use the
    // maximum end of the entire prefix, not just the last Block's PTS.
    // Two samples of guard cover both endpoints' grid rounding.
    int64_t limit = play->seek_ns < h->high ? play->seek_ns : h->high;
    unsigned lo = 0, hi = h->count;
    while (lo < hi) {
      unsigned mid = lo + (hi - lo) / 2;
      if (limit > h->points[mid].end && limit - h->points[mid].end >= 41667) lo = mid + 1;
      else hi = mid;
    }
    struct opus_snapshot* s = lo ? &h->points[lo - 1] : NULL;
    if (s && s->boundary.position > boundary->position &&
        (first || s->end - play->prefix_end >= INT64_C(1000000000))) {
      checkpoint_copy(&play->decoder, play->multistream, h->streams, s, true);
      play->caught_up = !first;
      play->timeline.pre_skip = s->pre_skip;
      play->timeline.start = s->start;
      play->prefix_end = s->end;
      *boundary = s->boundary;
      ReleaseSRWLockExclusive(&h->lock);
      return true;
    }
  }
  if (play->prefix_end > h->high) h->high = play->prefix_end;
  struct opus_snapshot* s = play->prefix_end >= h->spacing
                                ? checkpoint_append(h, play->prefix_end) : NULL;
  if (s) {
    s->boundary = *boundary;
    s->pre_skip = play->timeline.pre_skip;
    s->start = play->timeline.start;
    checkpoint_copy(&play->decoder, play->multistream, h->streams, s, false);
  }
  ReleaseSRWLockExclusive(&h->lock);
  return false;
}
#endif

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
#ifdef WUFFS_VIEWER_MP4_AUDIO
  play->track = track->number;
#endif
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
  // During an extent scan the demuxer already polls for every packet.
  // A second poll here could hide a stop as an optional decoder failure.
  if (play->timeline.pcm && !continue_decoding(play)) {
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
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (play->history) {
    struct opus_pcm_slice slice = {0};
    const char* error = opus_pcm_select(&play->timeline, packet, &slice);
    if (error || !slice.frames) return error;
    int64_t duration = opus_pcm_to_nanoseconds(slice.frames);
    int64_t end = slice.timestamp_ns > INT64_MAX - duration
        ? INT64_MAX : slice.timestamp_ns + duration;
    if (end > play->prefix_end) play->prefix_end = end;
    if (!play->timeline.pcm) return NULL;  // Background packet extent scan.
    return play->timeline.pcm(play->timeline.context,
        samples + (size_t)slice.first * play->timeline.channels, slice.frames,
        play->timeline.channels, slice.timestamp_ns) ? NULL : opus_webm_stopped;
  }
#endif
  return opus_pcm_emit(&play->timeline, packet, samples);
}

#ifdef WUFFS_VIEWER_MP4_AUDIO
struct history_scan {
  struct playback play;  // Also the context for continue_decoding and checkpoint_block.
  opus_webm_track_fn on_track;
  opus_webm_packet_fn on_packet;
  uint32_t remaining;
};

static const char* scan_track(void* context, const struct opus_webm_track* track) {
  struct history_scan* scan = context;
  struct playback* play = &scan->play;
  const char* error = scan->on_track(play->timeline.context, track);
  if (error) return error;
  // Leave multistream decoding to playback. A lack of decoder resources
  // or an unsupported stream must not change the packet extent result.
  unsigned family;
  if (!native_opus_head_prefix(track->codec_private, track->codec_private_len, NULL, &family, NULL) ||
      family || wuffs_opus__decoder__initialize(
          &play->decoder, sizeof play->decoder, WUFFS_VERSION, 0).repr || read_track(play, track)) {
    play->history = NULL;
  }
  return NULL;
}

static const char* scan_packet(void* context, const struct opus_webm_packet* packet) {
  struct history_scan* scan = context;
  struct playback* play = &scan->play;
  const char* error = scan->on_packet(play->timeline.context, packet);
  if (!error && play->history) {
    // Count decoded samples, including invisible packets and pre-skip.
    // A partial Block, stopped decode or decoder error is never published.
    if (packet->duration_samples > scan->remaining || read_packet(play, packet))
      play->history = NULL;
    else
      scan->remaining -= packet->duration_samples;
  }
  return error;
}

const char* native_opus_history_scan(FILE* source, uint64_t track,
    struct native_opus_history* history, void* context, opus_webm_track_fn on_track,
    opus_webm_packet_fn on_packet, opus_play_continue keep_going) {
  struct history_scan* scan = history && on_track && on_packet ? calloc(1, sizeof *scan) : NULL;
  if (!scan) return opus_webm_read_track(source, 0, track, context, on_track, on_packet, keep_going);
  scan->play.history = history;
  scan->play.keep_going = keep_going;
  scan->play.timeline.context = context;
  scan->play.seek_ns = INT64_MIN;  // Never jump over packets during an extent scan.
  scan->remaining = 120 * OPUS_PLAY_SAMPLE_RATE;
  scan->on_track = on_track;
  scan->on_packet = on_packet;
  const char* error = opus_webm_read_indexed(source, track, scan, scan_track, scan_packet,
                                              continue_decoding, checkpoint_block);
  free(scan);
  return error;
}
#endif

static enum opus_play_result decode_webm(
    FILE* source,
    uint64_t track,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    enum opus_native_phase phase,
#ifdef WUFFS_VIEWER_MP4_AUDIO
    int64_t start_ns, struct native_opus_history* history,
#endif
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
#ifdef WUFFS_VIEWER_MP4_AUDIO
  play->history = history;
  play->seek_ns = start_ns;
#endif
  wuffs_base__status status = wuffs_opus__decoder__initialize(
      &play->decoder, sizeof play->decoder, WUFFS_VERSION, 0);
  const char* error;
  if (status.repr) error = wuffs_base__status__message(&status);
#ifdef WUFFS_VIEWER_MP4_AUDIO
  else if (history)
    error = opus_webm_read_indexed(source, track, play, read_track, read_packet,
                                    continue_decoding, checkpoint_block);
#endif
  else
    error = opus_webm_read_track(source, 0, track, play, read_track, read_packet, continue_decoding);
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
  return decode_webm(source, 0, pcm, keep_going, context, mapping_family, phase,
#ifdef WUFFS_VIEWER_MP4_AUDIO
                     INT64_MIN, NULL,
#endif
                     detail);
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
                     OPUS_NATIVE_PHASE_AUTO,
#ifdef WUFFS_VIEWER_MP4_AUDIO
                     INT64_MIN, NULL,
#endif
                     detail);
}

#ifdef WUFFS_VIEWER_MP4_AUDIO
enum opus_play_result native_opus_decode_webm_seek(
    FILE* source, uint64_t track, int64_t start_ns, struct native_opus_history* history,
    opus_play_pcm pcm, opus_play_continue keep_going, void* context,
    unsigned* mapping_family, const char** detail) {
  return decode_webm(source, track, pcm, keep_going, context, mapping_family,
                     OPUS_NATIVE_PHASE_AUTO, start_ns, history, detail);
}
#endif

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

#ifdef WUFFS_VIEWER_MP4_AUDIO
bool native_opus_stream_checkpoint(struct native_opus_stream* stream,
    struct native_opus_history* h, uint64_t track,
    struct native_opus_position* point, int64_t skip_end) {
  unsigned streams = stream->multistream
      ? wuffs_opus__multistream__streams(&stream->multistream->layout) : 1;
  if (!h || !streams) return false;
  AcquireSRWLockExclusive(&h->lock);
  if (!h->streams) {
    h->mp4 = true;
    h->track = track;
    h->streams = streams;
  }
  if (!h->mp4 || h->track != track || h->streams != streams) {
    ReleaseSRWLockExclusive(&h->lock);
    return false;
  }
  unsigned lo = 0, hi = h->count;
  if (skip_end > point->ready_ns) {
    while (lo < hi) {
      unsigned mid = lo + (hi - lo) / 2;
      if (h->points[mid].end <= skip_end) lo = mid + 1;
      else hi = mid;
    }
  }
  struct opus_snapshot* s = lo ? &h->points[lo - 1] : NULL;
  bool restore = s && s->next_packet > point->next_packet;
  if (restore) {
    *point = (struct native_opus_position){s->next_packet, s->decoded, s->end};
  } else {
    s = checkpoint_append(h, point->ready_ns);
    if (s) {
      s->next_packet = point->next_packet;
      s->decoded = point->decoded;
    }
  }
  if (s) checkpoint_copy(&stream->decoder, stream->multistream, streams, s, restore);
  ReleaseSRWLockExclusive(&h->lock);
  return restore;
}
#endif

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
