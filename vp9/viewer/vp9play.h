#ifndef MOONSHOT_VP9PLAY_H
#define MOONSHOT_VP9PLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../../hdr/hdr_container.h"

enum {
  VP9_PLAY_PACKET_LIMIT = 16 * 1024 * 1024,
  VP9_PLAY_DIMENSION_LIMIT = 8192,
  VP9_PLAY_PIXEL_LIMIT = 8192 * 4320,
  VP9_PLAY_LEGACY_PIXEL_LIMIT = 3840 * 2160,
  VP9_PLAY_BGRA_QUEUE_BYTES = 192 * 1024 * 1024,
  AV1_PLAY_PIXEL_LIMIT = 8192 * 4320,
};

static inline bool vp9_play_valid_dimensions(uint32_t width, uint32_t height) {
  return width && height &&
      width <= VP9_PLAY_DIMENSION_LIMIT && height <= VP9_PLAY_DIMENSION_LIMIT &&
      (uint64_t)width * height <= VP9_PLAY_PIXEL_LIMIT;
}

// VP8 has 14-bit dimensions and stores complete 16x16 macroblocks.
// Only its narrow or short pictures can cross the usual axis limit.
static inline bool vp8_play_valid_dimensions(uint32_t width, uint32_t height) {
  return width && height && width <= 0x3FFF && height <= 0x3FFF &&
      (uint64_t)width * height <= VP9_PLAY_PIXEL_LIMIT;
}

// The decoder's dimension limit guarantees that at least one BGRA slot fits.
static inline unsigned vp9_play_bgra_queue_limit(size_t pixels, unsigned requested) {
  if (pixels <= VP9_PLAY_LEGACY_PIXEL_LIMIT) return requested;
  size_t slots = (VP9_PLAY_BGRA_QUEUE_BYTES / sizeof(uint32_t)) / pixels;
  return slots < requested ? (unsigned)slots : requested;
}

// HDR mastering display and content light level metadata in the canonical
// units of hdr/metadata.wuffs: chromaticities in 0.00002 (x * 50000),
// primaries R, G, B; mastering luminance in 0.0001 cd/m^2; MaxCLL and
// MaxFALL in cd/m^2 (vp9/viewer/hdr.md section 2.2). Mastering primaries
// (with the white point) and luminances are present separately, as in
// FFmpeg's AVMasteringDisplayMetadata; only Matroska can carry one alone.
struct vp9_hdr_metadata {
  bool has_primaries;
  bool has_luminance;
  bool has_light;
  uint16_t primary_x[3], primary_y[3];
  uint16_t white_x, white_y;
  uint32_t max_luminance, min_luminance;
  uint16_t max_cll, max_fall;
};

struct vp9_play_frame {
  const uint8_t* i420;
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t storage_height;
  uint32_t render_width;
  uint32_t render_height;
  uint32_t color_space;
  uint32_t color_range;
  int64_t timestamp_ns;
  uint64_t index;
  // The VP9 callback supplies the existing padded 8-bit I420 layout and
  // leaves these zero. AV1, AVC and HEVC supply tightly packed planes.
  uint32_t depth;
  uint32_t layout;  // 0 = 420 or neutral mono, 1 = 422, 2 = 444
  size_t bytes;
  uint32_t codec;   // VP9_PLAY_CODEC_*. Zero lets the layout imply VP9 or AV1.
  // A picture whose decode was skipped (avc_play_skip_nonref): only index
  // and timestamp_ns are set.
  bool skipped;
  // The effective H.273 transfer characteristics, colour primaries and
  // matrix coefficients (bitstream, else container; hdr.md section 2.1),
  // and HDR metadata. Zero: an SDR picture from a decoder that does not
  // report them (VP9 today), shown as before.
  uint32_t transfer;
  uint32_t primaries;
  uint32_t matrix;
  struct vp9_hdr_metadata hdr;
  // H.264: the container's matrix or range changed the SDR conversion from
  // what the VUI alone gives (--colour reports it; hdr.md section 2.3).
  bool container_colour;
  // A transport marker for missing MP4 video. The tiny black surface
  // carries an explicit warning in the player and is never exportable.
  bool missing;
  uint8_t missing_reason;  // VP9_PLAY_GAP_* only when missing.
};

enum {
  VP9_PLAY_GAP_DEPENDENT = 0,  // No usable restart yet. Payload not validated.
  VP9_PLAY_GAP_ZERO = 1,       // The entire indexed sample was zero.
  VP9_PLAY_GAP_EDGE = 2,       // Illegal zero suffix just before a zero sample.
};

enum {
  VP9_PLAY_CODEC_IMPLIED = 0,
  VP9_PLAY_CODEC_H264 = 1,
  VP9_PLAY_CODEC_HEVC = 2,
  VP9_PLAY_CODEC_VP8 = 3,
  VP9_PLAY_CODEC_MPEG4 = 4,
  VP9_PLAY_CODEC_H263 = 5,
  VP9_PLAY_CODEC_MJPEG = 6,
  VP9_PLAY_CODEC_MPEG2 = 7,
  VP9_PLAY_CODEC_UTVIDEO = 8,
  VP9_PLAY_CODEC_VP6 = 9,
  VP9_PLAY_CODEC_VC1 = 10,
  VP9_PLAY_CODEC_BINK = 11,
  VP9_PLAY_CODEC_RV20 = 12,
  VP9_PLAY_CODEC_WMV1 = 13,
  VP9_PLAY_CODEC_WMV2 = 14,
  VP9_PLAY_CODEC_WMV3 = 15,
  VP9_PLAY_CODEC_AV2 = 16,
  VP9_PLAY_CODEC_I420 = 17,
};

static inline bool vp9_play_valid_frame_dimensions(const struct vp9_play_frame* f) {
  if (f->codec == VP9_PLAY_CODEC_VP8 && f->depth == 8 && !f->layout)
    return vp8_play_valid_dimensions(f->width, f->height);
  return vp9_play_valid_dimensions(f->width, f->height);
}

// The frame and its pixels are borrowed only for this call. Returning false
// stops playback. A displayed show-existing frame borrows its original pixels
// and metadata with the current packet timestamp.
typedef bool (*vp9_play_display)(void*, const struct vp9_play_frame*);
typedef bool (*vp9_play_continue)(void*);
typedef bool (*vp9_play_packet)(void*, uint8_t*, size_t, uint64_t, int64_t);

enum vp9_video_result {
  VP9_VIDEO_COMPLETE,
  VP9_VIDEO_NO_TRACK,
  VP9_VIDEO_ERROR,
  VP9_VIDEO_UNSUPPORTED,  // Enabled video exists, but no supported video codec.
};

struct vp9_container_color {
  uint64_t matrix;
  uint64_t range;
  uint64_t transfer;
  uint64_t primaries;
};

struct vp9_track_metadata {
  struct vp9_container_color color;
  struct hdr_container hdr;
  uint64_t default_duration_ns;
  size_t private_size;
  uint8_t private_data[4096];
  // MP4 display axes (a, b, c, d). All zero means no transform.
  int8_t orient[4];
  // Nonzero only for an AVIF primary item with known spatial extents.
  uint32_t item_width, item_height;
  // Optional static message on failure during extraction.
  const char* extraction_error;
};

struct vp9_video_timing {
  uint64_t count;
  int64_t first_pts_ns;
  int64_t end_pts_ns;
};

// The caller opens and closes the source. Detail refers to static text.
bool vp9_play_webm(FILE* source, unsigned threads, vp9_play_display display,
                   vp9_play_continue keep_going, void* context,
                   const char** detail);
enum vp9_video_result vp9_play_webm_video(
    FILE* source, unsigned threads, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);

// Count declared Profile 0 presentations, without reconstructing the pixels.
// A show-existing command counts as one presentation. Hidden frames do not.
// count is written after a successful scan of the complete selected track.
enum vp9_video_result vp9_play_count_video(FILE* source, uint64_t* count,
    vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result vp9_play_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue keep_going, void* context, const char** detail);

// Build from a regular WebM file at its beginning. Successfully built indexes
// are immutable and can be shared across threads while retained. A reopen must
// refer to the same unmodified file. Ordinary playback still accepts streams.
struct vp9_play_index;
enum vp9_video_result vp9_play_build_index(FILE* source, struct vp9_play_index** index,
    vp9_play_continue keep_going, void* context, const char** detail);
void vp9_play_index_retain(struct vp9_play_index* index);
void vp9_play_index_release(struct vp9_play_index* index);
bool vp9_play_index_timing(const struct vp9_play_index* index, struct vp9_video_timing* timing);
// Select the latest indexed presentation at the greatest PTS <= timestamp_ns.
// Before the first timestamp, clamp to a presentation at the minimum PTS.
bool vp9_play_index_adjacent_keyframe(const struct vp9_play_index* index,
    uint64_t current_frame, bool next, uint64_t* frame);
bool vp9_play_index_frame_at_time(const struct vp9_play_index* index,
    int64_t timestamp_ns, uint64_t* frame);
// Intervals in original display order. Duplicate or decreasing PTS can yield
// an empty interval. The final display ends at the scanned track endpoint.
bool vp9_play_index_frame_interval(const struct vp9_play_index* index,
    uint64_t frame, int64_t* timestamp_ns, int64_t* end_ns);

// Both start at first_index inclusively. Forward runs to EOF; reverse stops
// after index zero. Source is a seekable handle of the original indexed file.
// Reverse may prefetch on a worker. The caller retains the file and index
// until return and leaves the file position to playback during the call.
enum vp9_video_result vp9_play_webm_from(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result vp9_play_webm_reverse(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);
// Reverse continuously. After zero, the next display is the final index of
// the same file. The callback or keep_going ends the loop.
enum vp9_video_result vp9_play_webm_reverse_loop(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);

// Reuse a paused seek's exact reverse window or sparse checkpoints from
// forward playback. The cache belongs to one decode worker. A missing cache
// or storage failure allows the usual indexed seek and reverse paths to run.
struct vp9_reverse_cache;
void vp9_reverse_cache_clear(struct vp9_reverse_cache** cache);
// Capture sparse seek checkpoints during ordinary forward playback. Pass an
// index when starting from a nonzero presentation. The cache is optional and
// does not change forward decode or output when an allocation fails.
#ifdef _WIN32
// A single speculative reader can offer checkpoints to later indexed seeks.
enum vp9_video_result vp9_play_webm_preview(FILE* source, unsigned threads, const struct vp9_play_index* index,
    uint64_t first_index, vp9_play_display display, vp9_play_continue keep_going,
    void* context, const char** detail);
#endif
enum vp9_video_result vp9_play_webm_remember(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, struct vp9_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);
enum vp9_video_result vp9_play_webm_seek_for_reverse(FILE* source, unsigned threads,
    struct vp9_play_index* index, uint64_t first_index, struct vp9_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail);
// Consumes the caller's cache even on cancellation or failure.
enum vp9_video_result vp9_play_webm_reverse_cached(FILE* source, unsigned threads,
    const struct vp9_play_index* index, uint64_t first_index, bool loop,
    struct vp9_reverse_cache** cache, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail);

// Used by the decoder host. Packet bytes are borrowed for the callback.
bool vp9_play_extract(FILE* source, vp9_play_packet packet,
                      vp9_play_continue keep_going, void* context);
enum vp9_video_result vp9_play_extract_video(
    FILE* source, vp9_play_packet packet, vp9_play_continue keep_going,
    void* context);
// Metadata is written for the selected track before its first packet.
enum vp9_video_result vp9_play_extract_video_metadata(
    FILE* source, vp9_play_packet packet, vp9_play_continue keep_going,
    void* context, struct vp9_track_metadata* metadata);

// Internal demux bookmark. This carries the validated state immediately before
// a selected SimpleBlock header in a Segment/Cluster at absolute offsets.
// An MP4 bookmark (mp4 set, see mp4-video.h) instead names the track ID in
// track, the sample's absolute file offset in offset and its track-local
// decode ordinal in sample. The other WebM fields are then zero.
struct vp9_packet_location {
  uint64_t offset;
  uint64_t segment_end;
  uint64_t cluster_end;
  uint64_t cluster_timestamp;
  uint64_t track;
  uint64_t timestamp_scale;
  bool segment_unknown;
  bool cluster_unknown;
#ifdef WUFFS_VIEWER_AV1
  bool is_av1;
#endif
  // The track has ContentEncodings: resuming reads its TrackEntry again.
  bool encoded;
  // The frame of a laced Block, and the DefaultDuration that times it.
  uint32_t lace;
  uint64_t default_duration;
  // The track's time base, as FFmpeg's: TrackTimestampScale, ticks of
  // TimestampScale * TrackTimestampScale ns, and CodecDelay in ticks.
  double track_timestamp_scale;
  uint64_t tick_ns;
  uint64_t delay_ticks;
  // Keep these last: the WebM demuxer initializes the fields above in order.
  bool mp4;
  // IVF uses the record prefix position in offset, the zero-based record
  // ordinal in sample and track 1. Its time base comes from the file header.
  bool ivf;
  uint64_t sample;
};
typedef bool (*vp9_play_located_packet)(void*, uint8_t*, size_t, uint64_t, int64_t,
    const struct vp9_packet_location*);
enum vp9_video_result vp9_play_extract_located(FILE* source, vp9_play_located_packet packet,
    vp9_play_continue keep_going, void* context, struct vp9_track_metadata* metadata);
enum vp9_video_result vp9_play_extract_from(FILE* source, const struct vp9_packet_location* location,
    uint64_t packet_number, vp9_play_packet packet, vp9_play_continue keep_going, void* context);
enum vp9_video_result vp9_play_extract_from_located(FILE* source, const struct vp9_packet_location* location,
    uint64_t packet_number, vp9_play_located_packet packet, vp9_play_continue keep_going, void* context);

#ifdef WUFFS_VIEWER_AV1
// Shared refill limits. Opening probes and all retries of one provisional
// seek are bounded independently. Indexed playback is uncapped.
enum {
  VIEWER_SEEK_PROBE_BYTES = 16u << 20,
  VIEWER_SEEK_PLAN_BYTES = 128u << 20,
  VIEWER_SEEK_WINDOWS = 10,  // Nine geometric attempts, one sparse fallback.
};
// Authored Cue times for navigation or verified windows for decoding.
struct viewer_cue {
  int64_t time_ns;
  uint64_t cluster;
};
// How a seek by time restarted: the restart block's file offset (the index
// tells where it would restart: video_index_restart_offset), and whether
// the restart is proven to be the index's before the index exists (an H.264
// IDR, which outputs every picture decoded before it first, or a planning
// window that reaches back to the first Cluster; every VP9 restart; or an
// H.264 non-IDR restart whose strict check pass found it exact, after
// steps_back failed checks of later sync samples).
struct viewer_seek_info {
  volatile uint64_t restart_offset;  // Zero until the seek is planned.
  volatile bool proven;
  volatile unsigned steps_back;
  // H.264: how the restart that played was found exact (VIEWER_RESTART_*),
  // and the recovery point SEI of its access unit (h264_host_unit_recovery).
  volatile unsigned restart_kind;
  volatile unsigned recovery_sei;
};
enum { VIEWER_RESTART_UNCHECKED, VIEWER_RESTART_IDR, VIEWER_RESTART_RECOVERY_SEI,
       VIEWER_RESTART_STRICT, VIEWER_RESTART_FIRST_BLOCK, VIEWER_RESTART_IRAP };
// The selected VP9 track and its first picture's time.
bool vp9_play_seek_probe(FILE* source, uint64_t* track, int64_t* first_pts,
                         vp9_play_continue keep_going, void* context);
// Local evidence only. A matching shown key in this Cluster does not
// establish Segment ancestry. The caller pins and checks the source.
bool vp9_play_validate_cue(FILE* source, uint64_t track, const struct viewer_cue* cue,
                           vp9_play_continue keep_going, void* context);
// Shows the pictures an indexed run shows from the picture at time_ns,
// numbered from number_base.
enum vp9_video_result vp9_play_seek_time(FILE* source, unsigned threads,
    const struct viewer_cue* cues, size_t cue_count, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue keep_going,
    void* context, const char** detail);
struct vp9_play_index;
bool vp9_play_index_restart_offset(const struct vp9_play_index* index, int64_t time_ns,
                                   uint64_t* offset);
#endif

#ifdef WUFFS_VIEWER_AV1
// Select a supported WebM track without consuming the caller's file position.
enum vp9_video_result viewer_detect_codec(FILE* source, bool* is_av1,
    vp9_play_continue keep_going, void* context);
enum vp9_video_result av1_play_extract_located(FILE* source, vp9_play_located_packet packet,
    vp9_play_continue keep_going, void* context, struct vp9_track_metadata* metadata);
enum vp9_video_result viewer_extract_located_from_cluster(FILE* source, bool want_av1,
    uint64_t cluster, vp9_play_located_packet packet, vp9_play_continue keep_going,
    void* context, struct vp9_track_metadata* metadata, size_t* read_budget);
// Bounded local Cue check. Stop at this Cluster's boundary and require
// its own Timestamp. The packet callback stops at the nominated picture.
enum vp9_video_result viewer_extract_located_in_cluster(FILE* source, bool want_av1,
    uint64_t cluster, vp9_play_located_packet packet, vp9_play_continue keep_going,
    void* context, struct vp9_track_metadata* metadata, size_t* read_budget);
enum vp9_video_result av1_play_extract_from_located(FILE* source, const struct vp9_packet_location* location,
    uint64_t packet_number, vp9_play_located_packet packet, vp9_play_continue keep_going, void* context);
#endif

#endif
