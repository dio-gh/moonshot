#ifndef MOONSHOT_VIEWER_FLAC_AUDIO_H
#define MOONSHOT_VIEWER_FLAC_AUDIO_H

#include "audio-output.h"

// Recognize a native FLAC stream (RFC 9639): the fLaC marker at the start of
// the file or after one ID3v2 tag. Does not change the caller's position.
bool flac_audio_detect(FILE* source);

// Decode a native FLAC stream into the viewer's 48 kHz S16 callback. Every
// frame's samples play back to back from 0 ns, as FFmpeg 9.0.1 presents
// them, converted, resampled and mixed to stereo as flac-pcm.h describes.
// Data after the last frame that decodes, such as an ID3v1 tag, is ignored.
// Callbacks carry at most 1,024 frames.
enum audio_decode_result flac_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// Seek variant. Still presents the first frame, which carries the track
// origin, then may omit PCM that ends before start_ns. Decoding resumes at a
// frame that starts at least 4,096 samples before start_ns. Check buffered
// headers, then use a matching SEEKTABLE entry or bisect on frame headers.
// A jump assumes continuous, constant-format audio across unread frames.
// Observed gaps and format changes require ordered decoding. Damage or a
// temporary format change hidden inside a gap in coverage can still shift
// the output relative to continuous decoding.
enum audio_decode_result flac_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);

// Report the same PCM interval, from the last frame's header, without
// decoding the stream.
bool flac_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

// Check the STREAMINFO MD5 signature (RFC 9639 section 8.2) by decoding
// every frame in Wuffs. Playback does not depend on it: FFmpeg ignores the
// signature, it covers the whole stream so it can only be checked after the
// last sample has played, and each frame's own CRC-16 is checked as it
// decodes.
enum {
  FLAC_MD5_UNCHECKED = -1,  // A frame fails, the sequence breaks or the format changes.
  FLAC_MD5_MISMATCH = 0,
  FLAC_MD5_MATCH = 1,
  FLAC_MD5_UNKNOWN = 2,  // The signature is all zero.
};
int flac_audio_md5(FILE*, audio_continue, void*);

#endif
