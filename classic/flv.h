// Adobe Flash video file format, version 1.
#ifndef MOONSHOT_CLASSIC_FLV_H
#define MOONSHOT_CLASSIC_FLV_H

#include "container.h"
#include "sound.h"

bool classic_flv_source(FILE* file);
bool classic_flv_avc(FILE* file);
classic_extract_fn classic_flv_extract;
sound_select_fn classic_flv_audio;

// AVC sequence headers carry an AVCDecoderConfigurationRecord. For
// coded pictures, the offset points directly to length-prefixed NALs.
typedef const char* (*flv_emit)(void* context, bool configuration, bool key,
    uint64_t offset, int64_t pts, uint8_t* bytes, size_t size);
const char* classic_flv_video(FILE* file, flv_emit emit, void* context,
                              vp9_play_continue live, void* opaque);

#endif
