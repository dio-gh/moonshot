#ifndef MOONSHOT_VIEWER_MP3_AUDIO_H
#define MOONSHOT_VIEWER_MP3_AUDIO_H

#include "audio-output.h"

// MPEG-1, MPEG-2 and MPEG-2.5 Audio Layer III, decoded by the Wuffs mp3
// package (mp3/*.wuffs) in FFmpeg's fixed-point arithmetic. By default each
// output sample rounds to nearest: FFmpeg's mp3 decoder truncates with error
// feedback, which misses ISO/IEC 11172-4's full-accuracy RMS limit (see
// mp3/README.md). Tests set this to reproduce FFmpeg's mp3 decoder exactly.
extern bool mp3_audio_ffmpeg_rounding;

// Recognize a standalone MPEG audio stream: after any ID3v2 tags, two
// consecutive frame headers of one stream within the first 64 KiB, as
// FFmpeg's mp3 demuxer resynchronizes. Does not change the position.
bool mp3_audio_detect(FILE* source);

// Decode a standalone MP3 stream into the viewer's 48 kHz callback, as
// FFmpeg 9.0.1 presents it: ID3v2 tags skipped, a Xing, Info or VBRI frame
// skipped, the LAME encoder delay and padding trimmed, and frames that
// FFmpeg's parser and decoder drop dropped. The first presented sample
// plays at 0 ns.
enum audio_decode_result mp3_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// Seek variant. Still presents the first frame, then omits PCM that ends
// before start_ns. Decoding restarts eight frames before the frame that
// holds start_ns less the preroll, found by walking the frame headers;
// output from start_ns then matches continuous decoding.
enum audio_decode_result mp3_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);

// Report the presented interval from the frame headers, without decoding.
bool mp3_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
