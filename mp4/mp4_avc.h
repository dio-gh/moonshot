#ifndef MOONSHOT_MP4_AVC_H
#define MOONSHOT_MP4_AVC_H

#include "../avc/avc_nal.h"
#include "mp4_index.h"

typedef struct mp4_avc_reader mp4_avc_reader;

typedef struct {
  mp4_sample sample;  // Original byte span and timing in media ticks.
  int64_t dts_ns, pts_ns;
  // The composition timestamp belongs to the available movie edit interval,
  // and the sample is not marked discard. Keep feeding samples outside this
  // interval, and discarded ones, to preserve decoder state.
  bool in_edit;
} mp4_avc_packet;

// Borrow an AVC track from index. Keep the index and its FILE open until the
// reader is freed. Use a separate FILE/index on each concurrent thread.
// On error return a static diagnostic and leave *out NULL.
const char* mp4_avc_open(const mp4_index* index, size_t track, mp4_avc_reader** out);
void mp4_avc_free(mp4_avc_reader* reader);
unsigned mp4_avc_length_width(const mp4_avc_reader* reader);

// Visit saved out-of-band parameter sets. Pass the original NAL bytes to the
// consumer without a start code or length prefix. Parameters may also appear
// in the samples. No visitor can retain a borrowed NAL after returning.
const char* mp4_avc_config(mp4_avc_reader* reader, avc_nal_visitor visit, void* context);

// Advance one sample in decode order without reading any packet bytes.
// Return 1 for a sample, 0 at end of track, or -1 and a static diagnostic.
int mp4_avc_next(mp4_avc_reader* reader, mp4_avc_packet* packet, const char** error);

// Read timing and spans for one NAL-based track, advancing the cursor and
// skipping empty samples. The AVC reader and the combined AVC/HEVC
// player use this same timeline. No decoder configuration or payload I/O.
int mp4_nal_timing_next(mp4_cursor* cursor, const mp4_track_info* track, uint32_t movie_scale,
                        mp4_avc_packet* packet, const char** error);

// Read and validate all NAL lengths in the last sample selected by next.
// Only then visit each complete NAL. The per-reader packet budget is 16 MiB.
const char* mp4_avc_sample(mp4_avc_reader* reader, avc_nal_visitor visit, void* context);

#endif
