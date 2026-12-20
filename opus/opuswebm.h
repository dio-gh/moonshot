#ifndef MOONSHOT_OPUS_WEBM_H
#define MOONSHOT_OPUS_WEBM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct opus_webm_track {
  uint64_t number;
  uint64_t codec_delay_ns;
  uint64_t seek_preroll_ns;
  const uint8_t* codec_private;
  size_t codec_private_len;
  bool has_codec_delay;  // Distinguishes an explicit zero from omission.
};

struct opus_webm_packet {
  const uint8_t* data;
  size_t len;
  // Signed Matroska timestamp before subtracting CodecDelay. Subsequent
  // laces advance by the complete durations of the earlier Opus packets.
  int64_t timestamp_ns;
  // Negative trims the start and positive trims the end. A BlockGroup's
  // padding is distributed over its leading or trailing laced packets.
  // The demuxer reports the trim in nanoseconds without applying it.
  int64_t discard_padding_ns;
  uint32_t duration_samples;  // 48 kHz, before trimming.
  bool invisible;  // Decode for history and suppress presentation.
  // Quantization grid for a possible double-rounded start. Zero for
  // other muxers. The original Block timestamp above stays intact.
  uint64_t rounding_tick_ns;
};

typedef const char* (*opus_webm_track_fn)(void*, const struct opus_webm_track*);
typedef const char* (*opus_webm_packet_fn)(void*,
                                           const struct opus_webm_packet*);

extern const char opus_webm_no_track[];
extern const char opus_webm_stopped[];

// Select the first enabled A_OPUS audio track, else, with no enabled audio
// track, the first disabled one. The FILE stays caller-owned and is read from
// its current position. Zero chunk_size selects the default.
// Streaming input may place Info and Tracks after a Cluster when both are
// indexed by a preceding SeekHead. Blocks awaiting track or scale are staged
// in a temporary file until their timestamps are known. As in FFmpeg, Blocks
// before their Cluster's Timestamp are timed from 0.
// SeekPreRoll is metadata only.
// Track and packet pointers, including their bytes, are valid for the call
// only. A callback may return a stable error string to stop. NULL on_track
// skips the metadata callback. on_packet is required. NULL keep_going reads
// through the end. Returns NULL on success or a stable error string.
const char* opus_webm_read(FILE* input,
                           size_t chunk_size,
                           void* context,
                           opus_webm_track_fn on_track,
                           opus_webm_packet_fn on_packet,
                           bool (*keep_going)(void*));

// As opus_webm_read, but a nonzero track admits only the A_OPUS audio
// track of that TrackNumber (the viewer's language rule, mkv-audio.h). Zero
// selects as opus_webm_read does.
const char* opus_webm_read_track(FILE* input,
                                 size_t chunk_size,
                                 uint64_t track,
                                 void* context,
                                 opus_webm_track_fn on_track,
                                 opus_webm_packet_fn on_packet,
                                 bool (*keep_going)(void*));

#ifdef WUFFS_VIEWER_MP4_AUDIO
// Decoder and demux checkpoints are paired only at complete Block boundaries.
// The caller owns an immutable, seekable file positioned at byte zero. A
// restore must return a boundary observed on that very file and track.
struct opus_webm_boundary {
  uint64_t position, cluster_end, timestamp;
  bool unknown;
};
typedef bool (*opus_webm_checkpoint_fn)(void*, struct opus_webm_boundary*);
const char* opus_webm_read_indexed(FILE* input, uint64_t track, void* context,
                                 opus_webm_track_fn on_track, opus_webm_packet_fn on_packet,
                                 bool (*keep_going)(void*), opus_webm_checkpoint_fn checkpoint);
#endif

#ifdef __cplusplus
}
#endif

#endif
