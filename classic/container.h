// Packet sources for the classic video players.
#ifndef MOONSHOT_CLASSIC_CONTAINER_H
#define MOONSHOT_CLASSIC_CONTAINER_H

#include "codec.h"
#include "../mp4/mp4_index.h"

struct classic_track {
  enum classic_kind codec;
  uint32_t width, height;                // Coded size hints.
  uint32_t render_width, render_height;  // Optional display dimensions.
  uint32_t sar_num, sar_den;
  int8_t orient[4];                      // video-orient.h
  struct vp9_container_color color;
  uint64_t default_duration_ns;
  uint8_t* extra;                        // Owned by caller, freed with free().
  size_t extra_len;
  bool decode_times;                     // AVI slots, no composition times.
  void* container;                       // Matroska expansion state.
  uint32_t fourcc;                       // First character in most significant byte.
  bool indirect;                         // Packet needs fragment reassembly.
};

// Physical AVI slot, including dwStart. The same checked conversion gives
// the boundaries of reconstructed display slots without rounding drift.
struct classic_avi_slot {
  uint64_t tick;
  uint32_t scale, rate;
  uint64_t (*time_ns)(uint64_t, uint32_t, uint32_t);
};

struct classic_sample {
  const uint8_t* data;  // Borrowed raw bytes at offset. NULL for a gap.
  size_t size;
  uint64_t offset;      // Absolute file position of raw bytes.
  int64_t pts_ns;
  uint64_t duration_ns; // Zero if unknown.
  bool key;             // Container hint.
  bool discard;         // Decode only (edit or overlapping fragment).
  uint64_t bookmark;    // For the container reader when track.indirect.
  const struct classic_avi_slot* avi;  // Borrowed for this callback only.
};

// Set track before the first callback. Deliver samples in decoding order,
// including zero-sized AVI gaps. Stop on false or !live(context). For a
// callback stop return COMPLETE, for cancellation return ERROR. Passing a
// NULL callback selects the track without walking packets. Track starts
// zeroed and the caller releases it even on failure. Detail is static text.
typedef bool (*classic_packet_fn)(void* context, const struct classic_sample* sample);
typedef enum vp9_video_result classic_extract_fn(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail);

classic_extract_fn classic_avi_extract;
classic_extract_fn classic_iso_extract;
struct classic_movie_seek {
  int64_t target, end;
  uint64_t ordinal;
  size_t* budget;
  bool origin;
};
enum vp9_video_result classic_iso_extract_from(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail,
    struct classic_movie_seek* request);
classic_extract_fn classic_mkv_extract;
enum vp9_video_result classic_mkv_extract_from(FILE* file, struct classic_track* track,
    classic_packet_fn packet, vp9_play_continue live, void* context, const char** detail,
    uint64_t number, uint64_t cluster, size_t* budget);
enum classic_kind classic_iso_codec(const mp4_track_info* track);

#ifdef WUFFS_VIEWER_BINK
bool classic_bink_source(FILE* file);
classic_extract_fn classic_bink_extract;
#endif

#ifdef WUFFS_VIEWER_PS
bool classic_program_source(FILE* file);
classic_extract_fn classic_program_extract;
struct classic_program_buffer {
  uint8_t* bytes;
  size_t capacity, last;
};
bool classic_program_read(FILE* file, const struct classic_track* track,
                          uint64_t bookmark, uint8_t* data, size_t size,
                          struct classic_program_buffer* buffer);
void classic_program_release(struct classic_track* track);
#endif

#ifdef WUFFS_VIEWER_ASF
bool classic_asf_source(FILE* file);
classic_extract_fn classic_asf_extract;
bool classic_asf_read(FILE* file, const struct classic_track* track,
                      uint64_t bookmark, uint8_t* data, size_t size);
void classic_asf_release(struct classic_track* track);
#endif

#ifdef WUFFS_VIEWER_REAL
bool classic_real_source(FILE* file);
classic_extract_fn classic_real_extract;
bool classic_real_read(FILE* file, const struct classic_track* track,
                       uint64_t bookmark, uint8_t* data, size_t size);
void classic_real_release(struct classic_track* track);
#endif

// A Matroska track can carry immutable, thread-safe ContentEncodings.
// Each worker has a reader initially set to NULL. Expanded bytes are
// borrowed through the next expansion on that reader or its release.
struct classic_mkv_reader;
void classic_mkv_reader_free(struct classic_mkv_reader* reader);
void classic_mkv_release(struct classic_track* track);
bool classic_mkv_expand(const struct classic_track* track, const uint8_t** bytes,
                        size_t* size, struct classic_mkv_reader** reader);

#endif
