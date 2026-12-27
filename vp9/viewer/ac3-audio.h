#ifndef MOONSHOT_VIEWER_AC3_AUDIO_H
#define MOONSHOT_VIEWER_AC3_AUDIO_H

#include "audio-output.h"

// Probe an independent AC-3 or E-AC-3 syncframe at the start without
// changing the file position. Playback checks the complete sequence.
unsigned ac3_audio_kind(FILE* source);  // 1 AC-3, 2 E-AC-3, 0 unknown.
bool ac3_audio_detect(FILE* source);
enum audio_decode_result ac3_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);
enum audio_decode_result ac3_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);
bool ac3_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
