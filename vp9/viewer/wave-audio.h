#ifndef MOONSHOT_VIEWER_WAVE_AUDIO_H
#define MOONSHOT_VIEWER_WAVE_AUDIO_H

#include "audio-output.h"

// Probe RIFF/RF64 WAVE and Sun/NeXT AU signatures. Preserve file position.
unsigned wave_audio_kind(FILE* source);  // 1 WAVE, 2 AU, 0 unknown.
bool wave_audio_detect(FILE* source);

enum audio_decode_result wave_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);
enum audio_decode_result wave_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);
bool wave_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
