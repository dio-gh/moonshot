#ifndef MOONSHOT_CLASSIC_SOUND_H
#define MOONSHOT_CLASSIC_SOUND_H

#include "../vp9/viewer/audio-output.h"

// One track in elementary byte order. A span is a checked file extent
// within a packet. Fragments of one packet share the same timestamp and end
// only on the last span. A missing timestamp is INT64_MIN. Ownership of
// both arrays passes to the caller, which releases them with free().
struct sound_span {
  uint64_t offset;
  uint32_t size;
  bool end;
  int64_t pts_ns;
};

struct sound_stream {
  uint64_t id;
  uint16_t wave_tag, channels, bits, block_align;
  uint32_t sample_rate, avg_bytes_per_sec, channel_mask;
  uint8_t* extra;
  size_t extra_size;
  struct sound_span* spans;
  size_t count;
};

// Collect a selected track. id == 0 requests the default. choices, if
// supplied, receives the list of available tracks. A NULL stream requests
// only the list. Fill only validated, self-contained file extents.
typedef enum audio_decode_result sound_select_fn(FILE* file, uint64_t id,
    struct sound_stream* stream, struct audio_choices* choices, audio_continue live,
    void* context, const char** detail);

const wchar_t* classic_sound_label(uint16_t tag, uint16_t bits, uint16_t channels,
                                   uint16_t align, uint32_t rate);

#ifdef WUFFS_VIEWER_PS
sound_select_fn classic_program_audio;
#endif
#ifdef WUFFS_VIEWER_BINK
bool classic_bink_source(FILE* file);
sound_select_fn classic_bink_audio;
#endif
#ifdef WUFFS_VIEWER_ASF
bool classic_asf_source(FILE* file);
sound_select_fn classic_asf_audio;
#endif
#ifdef WUFFS_VIEWER_REAL
bool classic_real_source(FILE* file);
#ifdef WUFFS_VIEWER_COOK
sound_select_fn classic_real_audio;
#endif
#endif

#endif
