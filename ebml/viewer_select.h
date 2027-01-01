#ifndef MOONSHOT_VIEWER_SELECT_H
#define MOONSHOT_VIEWER_SELECT_H

// The combined viewer's Matroska video track selection, including AVC and HEVC.
// Implemented by vp9extract.c when built with WUFFS_VP9_VIEWER,
// WUFFS_VIEWER_AV1 and WUFFS_VIEWER_AVC.
#include "../vp9/viewer/vp9play.h"
#include "../vp9/viewer/video-track.h"

enum viewer_video_codec {
  VIEWER_VIDEO_VP9,
  VIEWER_VIDEO_AV1,
  VIEWER_VIDEO_AVC,
  VIEWER_VIDEO_HEVC,
  VIEWER_VIDEO_CLASSIC,
  VIEWER_VIDEO_AV2,
};

struct viewer_video_choice {
  enum viewer_video_codec codec;
  uint64_t track;  // Matroska TrackNumber.
};

// viewer_detect_codec with AVC and HEVC among the candidates: enabled
// video tracks with a supported codec and clear packaging, where the first
// default track wins, else the first. Reads only the preamble through the
// first Cluster header and restores the file position. Matroska input only:
// MP4 files take mp4_video_detect_codec. A late Info or Tracks element,
// found only through the SeekHead, is a VP9_VIDEO_ERROR here.
enum vp9_video_result viewer_detect_video(FILE* source, struct viewer_video_choice* choice,
    vp9_play_continue keep_going, void* context);

// Filter a multi-track survey with the packet reader's exact packaging
// checks, retaining names and the initial default in TrackEntry order.
void viewer_video_catalog(FILE* source, struct video_choices* tracks,
                          vp9_play_continue keep_going, void* context);

// The default audio and subtitle tracks by language (mkv-audio.c and
// subtitle-index.c include it alone).
#include "viewer_language.h"

#endif
