#ifndef MOONSHOT_AVI_AUDIO_H
#define MOONSHOT_AVI_AUDIO_H

#include "audio-output.h"
#include "../../avi/avi.h"
#include "../../classic/sound.h"

void avi_audio_choices(FILE*, struct audio_choices*, audio_continue, void*);
enum audio_decode_result avi_play_native_track_from(
    FILE*, uint64_t id, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);
bool avi_scan_native_track(FILE*, uint64_t id, audio_continue, void*, int64_t* first, int64_t* end);

sound_select_fn* fragmented_audio_source(FILE*);
enum audio_decode_result fragmented_audio(FILE*, sound_select_fn*, uint64_t id, int64_t start_ns,
    audio_emit_pcm, audio_continue, void*, int64_t* first, int64_t* end, const char** detail);

#endif
