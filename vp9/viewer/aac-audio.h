#ifndef MOONSHOT_VIEWER_AAC_AUDIO_H
#define MOONSHOT_VIEWER_AAC_AUDIO_H

#include "audio-output.h"

#ifdef WUFFS_VIEWER_TS
struct transport_sound;
enum audio_decode_result aac_audio_transport(struct transport_sound* reader,
    int64_t start, audio_emit_pcm emit, audio_continue live, void* context,
    int64_t* first, int64_t* end, const char** detail);
#endif

// Raw AAC streams in the ADTS transport (ISO/IEC 14496-3 1.A.2), read as
// FFmpeg 9.0.1 reads a .aac file, and ADIF files, which FFmpeg cannot read,
// as their MP4 copies play; decoded by the Wuffs AAC decoder (aac-pcm.h
// presents the samples as for MP4).

// Recognize a raw ADTS stream as FFmpeg's probe does: after an ID3v2 tag,
// frames chained by their lengths (adts_aac_probe) with a score above 25.
// Or an ADIF header whose first program configuration names a listed
// sampling frequency. Does not change the position.
bool aac_audio_detect(FILE* source);

// Decode the stream into the viewer's 48 kHz callback as FFmpeg presents
// it: every frame that decodes, back to back from 0 ns.
enum audio_decode_result aac_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// Seek variant. Still presents the first and last frames. ADTS and LOAS
// may skip synthesis before the preroll on distant AAC-LC seeks, as in
// MP4. ADIF has to decode the prefix to identify its frame boundaries.
enum audio_decode_result aac_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);

// Report the presented interval from the frame headers, without decoding.
bool aac_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

// The same over a stream held in memory. start_ns is INT64_MIN to play from
// the start.
bool aac_audio_detect_bytes(const uint8_t* bytes, size_t size);
enum audio_decode_result aac_play_native_audio_bytes(
    const uint8_t* bytes, size_t size, int64_t start_ns, audio_emit_pcm, audio_continue, void*,
    const char**);
bool aac_scan_native_audio_bytes(const uint8_t* bytes, size_t size, audio_continue, void*,
                                 int64_t* first, int64_t* end);

#endif
