#ifndef MOONSHOT_BINK_AUDIO_H
#define MOONSHOT_BINK_AUDIO_H

#include "../classic/sound.h"

// Present the selected BIKi DCT track, or report its decoded time
// interval when emit is NULL. Spans include the decoded byte count.
enum audio_decode_result bink_audio(FILE* file, const struct sound_stream* stream,
                                    int64_t start_ns, audio_emit_pcm emit, audio_continue live,
                                    void* context, int64_t* first, int64_t* end,
                                    const char** detail);

#endif
