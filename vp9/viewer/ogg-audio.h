#ifndef MOONSHOT_VIEWER_OGG_AUDIO_H
#define MOONSHOT_VIEWER_OGG_AUDIO_H

#include "audio-output.h"

// Recognize an Ogg file (RFC 3533) whose first pages begin a Vorbis I
// stream. Does not change the caller's position.
bool ogg_audio_detect(FILE* source);

// Decode the first Vorbis stream of an Ogg file, and the Vorbis streams
// chained after it at the same rate and channel count, into the viewer's
// 48 kHz S16 callback, resampled and mixed to stereo as mkv-audio.c presents
// Vorbis. Samples play back to back from the first one's granule time, with
// the stream's start and end trimmed as its granule positions say (Vorbis I
// appendix A.2). Callbacks carry at most 1,024 frames.
enum audio_decode_result ogg_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// Seek variant. May omit PCM that ends before start_ns; output from start_ns
// matches continuous decoding. Decoding resumes at a page found by
// bisecting the file on granule positions, its first packet only priming
// the decoder.
enum audio_decode_result ogg_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);

// Report the PCM interval without decoding the audio packets.
bool ogg_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
