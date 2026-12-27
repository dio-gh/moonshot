#ifndef MOONSHOT_VIEWER_MP3_AUDIO_H
#define MOONSHOT_VIEWER_MP3_AUDIO_H

#include "audio-output.h"

// MPEG Audio Layers II and III. By default each sample rounds to nearest.
// Tests select FFmpeg's fixed-point arithmetic with error feedback.
extern bool mp3_audio_ffmpeg_rounding;

// Recognize a standalone MPEG audio stream: after any ID3v2 tags, two
// consecutive frame headers of one stream within the first 64 KiB, as
// FFmpeg's mp3 demuxer resynchronizes. Does not change the position.
// The layer probe returns 2, 3 or 0 for an unsupported stream. The original
// Boolean probe also recognizes unsupported Layer I.
unsigned mpeg_audio_layer(FILE* source);
bool mp3_audio_detect(FILE* source);

// Decode a standalone MP2 or MP3 stream into the viewer's 48 kHz callback.
// Skip leading ID3v2 tags. For Layer III skip a Xing, Info or VBRI frame
// and trim LAME encoder delay and padding. The first sample plays at 0 ns.
enum audio_decode_result mp3_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// Seek variant. Still presents the first frame, then omits PCM that ends
// before the preroll. A header walk identifies the frames to warm up the
// synthesis bank and any Layer III reservoir before the preroll starts.
enum audio_decode_result mp3_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);

// Report the presented interval from the frame headers, without decoding.
bool mp3_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
