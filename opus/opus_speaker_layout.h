#ifndef MOONSHOT_OPUS_SPEAKER_LAYOUT_H
#define MOONSHOT_OPUS_SPEAKER_LAYOUT_H

#include <stdint.h>

enum { OPUS_SPEAKER_CHANNELS = 8 };

// RFC 7845 family 1 uses Vorbis order. Windows PCM uses speaker-mask bit order.
static const struct opus_speaker_layout {
  uint32_t mask;
  uint8_t wave_to_vorbis[OPUS_SPEAKER_CHANNELS];
} opus_speaker_layouts[] = {
    {0, {0}},
    {0x004, {0}},
    {0x003, {0, 1}},
    {0x007, {0, 2, 1}},
    {0x033, {0, 1, 2, 3}},
    {0x037, {0, 2, 1, 3, 4}},
    {0x03f, {0, 2, 1, 5, 3, 4}},
    {0x70f, {0, 2, 1, 6, 5, 3, 4}},
    {0x63f, {0, 2, 1, 7, 5, 6, 3, 4}},
};

#endif
