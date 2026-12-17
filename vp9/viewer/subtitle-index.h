// Subtitle indexer for the Moonshot viewer.
//
// sub_index_open starts a below-normal-priority thread that collects the
// subtitle tracks of one media file:
//   1. Sidecars next to the file: <base>.srt, <base>.ass, <base>.ssa, parsed
//      whole by sub_track_parse_file.
//   2. For Matroska: a metadata survey for the subtitle TrackEntries (with
//      their CodecPrivate), then one sequential scan of every block that
//      feeds the subtitle blocks to sub_track_add_block, and the font
//      attachments (bytes kept for the renderer).
// Tracks are appended under the index lock; the paint thread reads them
// under the same lock (the indexer holds it at above-normal priority, so the
// paint never waits on a preempted below-normal thread). sub_index_close
// cancels the scan, joins the thread and frees everything, font bytes
// included: release borrowed fonts first.
#ifndef MOONSHOT_SUBTITLE_INDEX_H
#define MOONSHOT_SUBTITLE_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

struct sub_track;
struct sub_index;

// window (optional) is invalidated when the scan finishes, so a paused
// picture gets the subtitles that arrived after its paint.
struct sub_index* sub_index_open(const wchar_t* path, void* window);
void sub_index_close(struct sub_index* index);

void sub_index_lock(struct sub_index* index);
void sub_index_unlock(struct sub_index* index);

// The functions below require the lock.
uint32_t sub_index_track_count(const struct sub_index* index);
struct sub_track* sub_index_track(const struct sub_index* index, uint32_t i);
// True once every track is known (blocks may still be arriving).
bool sub_index_tracks_known(const struct sub_index* index);
// Automatic subtitles follow the selected playable audio track. Returns
// -1 when there is no subtitle track.
int sub_index_default_track(const struct sub_index* index, bool japanese);
uint32_t sub_index_font_count(const struct sub_index* index);
const void* sub_index_font(const struct sub_index* index, uint32_t i, size_t* size);
// Subtitle tracks skipped as unsupported (zlib-compressed, encrypted, ...).
uint32_t sub_index_unsupported_tracks(const struct sub_index* index);

#endif
