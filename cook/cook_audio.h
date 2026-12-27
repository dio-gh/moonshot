#ifndef MOONSHOT_COOK_AUDIO_H
#define MOONSHOT_COOK_AUDIO_H

#include "../classic/sound.h"

// Present the selected mono Cook stream, or return its decoded
// interval when emit is NULL. Spans contain deinterleaved blocks.
enum audio_decode_result cook_audio(FILE* file, const struct sound_stream* stream,
                                    int64_t start_ns, audio_emit_pcm emit, audio_continue live,
                                    void* context, int64_t* first, int64_t* end,
                                    const char** detail);

#endif
