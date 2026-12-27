// MPEG-2 transport streams carrying Annex B AVC, MPEG-1/2 video or MPEG audio.
#ifndef MOONSHOT_CLASSIC_TRANSPORT_H
#define MOONSHOT_CLASSIC_TRANSPORT_H

#include "sound.h"
#include "../vp9/viewer/vp9play.h"

bool classic_transport_source(FILE* source);
bool classic_transport_mpeg_source(FILE* source);
struct ts_video;
struct ts_video* classic_mpeg_begin(FILE* file, vp9_play_continue live, void* context);
void classic_mpeg_end(struct ts_video* v);
// The payload belongs to v until the following request. Zero length means EOF.
const char* classic_mpeg_next(struct ts_video* v, uint64_t* pos, uint32_t* span, uint64_t* stamp,
    unsigned* pid, unsigned* stride, const uint8_t** bytes, uint32_t* length);
size_t classic_mpeg_sample(uint8_t* bytes, size_t span, unsigned pid, unsigned stride);
sound_select_fn classic_transport_audio;

// Owns the scan buffers, never the FILE. Begin rewinds the file. The
// bytes from next remain valid until next or end. Metadata carries id,
// wave_tag, sample_rate and channels only. INT64_MIN means no PES PTS.
// COMPLETE with zero bytes marks EOF after at least one audio packet.
struct ts_audio;
struct ts_audio* classic_transport_begin(FILE* file, uint64_t id, audio_continue live,
                                         void* context, const char** detail);
enum audio_decode_result classic_transport_next(struct ts_audio* audio, struct sound_stream* metadata,
    const uint8_t** data, size_t* length, int64_t* pts_ns, const char** detail);
void classic_transport_end(struct ts_audio* audio);

// A source position identifies a bounded span of complete TS packets.
// Indexed reads compact just the selected PID, validating all lengths.
typedef const char* (*transport_emit)(void* context, unsigned pid, unsigned stride,
    uint64_t offset, uint32_t span, int64_t pts, uint8_t* bytes, size_t size);
const char* classic_transport_video(FILE* file, transport_emit emit, void* context,
                                   vp9_play_continue live, void* opaque);
size_t classic_transport_sample(uint8_t* bytes, size_t span, unsigned pid, unsigned stride);

#endif
