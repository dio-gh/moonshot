#ifndef MOONSHOT_VIEWER_WMA_AUDIO_H
#define MOONSHOT_VIEWER_WMA_AUDIO_H

#include "../../classic/sound.h"

// Decode one WMA Standard stream onto the viewer clock. A null emit
// callback requests only the first timestamp and exclusive end.
enum audio_decode_result wma_audio(FILE* file, const struct sound_stream* stream,
    int64_t start_ns, audio_emit_pcm emit, audio_continue live, void* context,
    int64_t* first, int64_t* end, const char** detail);

#endif
