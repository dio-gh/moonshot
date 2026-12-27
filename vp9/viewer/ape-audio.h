#ifndef MOONSHOT_VIEWER_APE_AUDIO_H
#define MOONSHOT_VIEWER_APE_AUDIO_H

#include "audio-output.h"

bool ape_audio_detect(FILE* source);

enum audio_decode_result ape_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);
enum audio_decode_result ape_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);
bool ape_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
