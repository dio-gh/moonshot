#ifndef MOONSHOT_VIEWER_AMR_AUDIO_H
#define MOONSHOT_VIEWER_AMR_AUDIO_H

#include "audio-output.h"

// Probe RFC 4867 storage signatures. Preserve the file position.
unsigned amr_audio_kind(FILE* source);  // 1 AMR-NB, 2 AMR-WB, 0 unknown.
bool amr_audio_detect(FILE* source);

enum audio_decode_result amr_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);
enum audio_decode_result amr_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);
bool amr_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
