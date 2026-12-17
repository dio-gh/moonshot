#ifndef MOONSHOT_MP4_VIDEO_H
#define MOONSHOT_MP4_VIDEO_H

// AV1 and VP9 packets from MP4 sample tables for the players that also read
// WebM. Built with WUFFS_VIEWER_MP4_VIDEO, ebml/vp9extract.c routes its
// public extraction calls here for a file with a leading ftyp box and for an
// MP4 bookmark, so the players and their indexes stay container-neutral.
//
// Samples arrive in decode order, numbered by their track-local ordinal, each
// with its composition time mapped onto the movie timeline through the
// track's edit (mp4_time.h). AV1 samples are temporal units and VP9 samples
// are frames or superframes, the same bytes as the corresponding WebM blocks.
//
// The edit decides presentation as in the H.264 reader (mp4_avc.c): a sample
// is presented when its composition time lies inside the edit. Delivery stops
// after the last presented sample in decode order. Earlier samples outside the
// edit, such as the start of the GOP before a stream-copy cut, are delivered
// for decoding, timed before mp4_video_presentation_start. The players decode
// and index them like any picture; video-play.c hides them.

#include "vp9play.h"
#include "../../mp4/mp4_index.h"

// A track the players accept: video with an av01 or vp09 entry whose av1C or
// vpcC configuration the index read. Builds without WUFFS_VIEWER_AV1 accept
// vp09 only.
bool mp4_video_supported(const mp4_track_info* track, bool* is_av1);
// The first supported track in trak order, or SIZE_MAX.
size_t mp4_video_select(const mp4_index* index, bool* is_av1);

// Recognize ftyp or a QuickTime reference movie prefix without seeking away.
bool mp4_video_source(FILE* source);

// The time in viewer nanoseconds of the edit's start: every delivered picture
// timed before it is decoded but not presented. INT64_MIN when the track has
// no media-time edit, so every delivered picture is presented.
int64_t mp4_video_presentation_start(const mp4_track_info* track, uint32_t movie_scale);

// The ordinals, ascending, of the delivered samples marked discard: those of
// an overlapping track fragment, which FFmpeg decodes and does not present.
// Each is delivered at the previous sample's time. As AV1 temporal units and
// VP9 frames or superframes each show one picture, an ordinal is also the
// number of its decoded picture. *ordinals is NULL when there are none; the
// caller frees it. False when the sample table cannot be read.
bool mp4_video_discarded(mp4_index* index, size_t track, uint64_t** ordinals, size_t* count);

// The MP4 forms of viewer_detect_codec, the extract functions from the file
// start and the bookmark resumption, with the same results and callbacks.
// A selected track of the other codec yields VP9_VIDEO_NO_TRACK. Video
// without a supported track yields VP9_VIDEO_UNSUPPORTED.
enum vp9_video_result mp4_video_detect_codec(FILE* source, bool* is_av1,
    vp9_play_continue keep_going, void* context);
enum vp9_video_result mp4_video_extract(FILE* source, bool want_av1, vp9_play_packet packet,
    vp9_play_located_packet located, vp9_play_continue keep_going, void* context,
    struct vp9_track_metadata* metadata);
enum vp9_video_result mp4_video_extract_from(FILE* source, bool want_av1,
    const struct vp9_packet_location* location, uint64_t packet_number, vp9_play_packet packet,
    vp9_play_located_packet located, vp9_play_continue keep_going, void* context);

#endif
