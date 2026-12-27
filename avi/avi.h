#ifndef MOONSHOT_AVI_H
#define MOONSHOT_AVI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// Each packet is a single physical chunk. Tick is the decode time in units
// of scale/rate seconds, including the stream start. A zero-byte video
// chunk still takes one tick. Only the codec can confirm a random access
// point or separate multiple pictures packed into a single video chunk.
typedef struct {
  uint64_t offset, tick;
  uint32_t size;
  bool key;
} avi_packet;

typedef struct {
  uint32_t scale, rate, start, sample_size;
  uint16_t language;
  bool video, audio, disabled;
  uint32_t codec;  // classic_kind, zero for audio or unknown video.
  uint32_t fourcc;  // First character in most significant byte.
  uint32_t width, height;
  uint32_t aspect_x, aspect_y;  // Display aspect ratio when specified.
  uint16_t wave_tag, channels, bits, block_align;
  uint32_t sample_rate, avg_bytes_per_sec, channel_mask;
  uint8_t* extra;
  size_t extra_size;
  avi_packet* packets;
  size_t count;
} avi_track;

typedef struct {
  avi_track* tracks;
  size_t track_count;
} avi_index;

// A signature probe only. Leave the file position unchanged.
bool avi_source(FILE* file);

// Index all streams of a seekable input. Returns NULL on failure or
// cancellation. The caller retains the file. The index owns all arrays.
avi_index* avi_open(FILE* file, bool (*keep_going)(void*), void* context);
void avi_close(avi_index* index);

// Verify the physical chunk header against the claimed stream and byte
// length before positioning at an indexed payload or reading it in full.
bool avi_seek_packet(FILE* file, const avi_index* index, size_t stream, size_t ordinal);
bool avi_read_packet(FILE* file, const avi_index* index, size_t stream, size_t ordinal,
                     uint8_t* dst, size_t capacity);

// Also used for Matroska V_MS/VFW/FOURCC. Read a BITMAPINFOHEADER and
// set only width, height, fourcc, codec and extra_size. The configuration
// starts at byte 40 in src and is not copied.
uint32_t avi_video_codec(uint32_t fourcc);
bool avi_vfw_header(avi_track* track, const uint8_t* src, size_t length);

// As above for WAVEFORMATEX. Any extension begins at byte 18. PCM has
// no extension unless wrapped in WAVEFORMATEXTENSIBLE.
bool avi_wave_header(avi_track* track, const uint8_t* src, size_t length);

#endif
