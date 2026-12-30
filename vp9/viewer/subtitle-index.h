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
// Blocks are decoded privately, then published under the index lock. The
// paint thread reads under the same lock (held at above-normal priority
// by the indexer to avoid priority inversion). sub_index_close
// cancels the scan, joins the thread and frees everything, font bytes
// included: release borrowed fonts first.
#ifndef MOONSHOT_SUBTITLE_INDEX_H
#define MOONSHOT_SUBTITLE_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <wchar.h>
#include "../../ebml/matroska_resolver.h"

struct sub_track;
struct sub_event;
struct sub_index;
struct sub_survey;
struct matroska_observer;

// A count pass can lend embedded subtitle packets to the root index.
// The producer holds its own reference until finish, even on cancellation.
struct sub_survey* sub_survey_create(void);
struct sub_survey* sub_survey_retain(struct sub_survey* survey);
// Count worker only. Like retain, but commits to a matching finish call,
// including on decline or cancellation. The producer never waits for consumers.
struct sub_survey* sub_survey_claim(struct sub_survey* survey);
void sub_survey_release(struct sub_survey* survey);
bool sub_survey_start(struct sub_survey* survey, FILE* source, struct matroska_observer* observer);
void sub_survey_finish(struct sub_survey* survey, bool complete);

// Decoder thread only. Bind consumes a retained reference. Bind NULL
// after every provisional restart, including failed or cancelled ones.
void sub_local_bind(struct sub_survey* survey);
// Only for local (non-strict) provisional video requests.
void sub_local_target(int64_t pts, unsigned serial);
// On the first real picture, record acceptance before waking the window
// under the playback mutex. Queue the copied packets only after unlocking.
void sub_local_accept(void);
void sub_local_publish(void);
struct matroska_observer* sub_local_observer(FILE* input);

// window (optional) is invalidated when the scan finishes, so a paused
// picture gets the subtitles that arrived after its paint.
struct sub_index* sub_index_open(const wchar_t* path, void* window);
// A verified sibling. The background worker opens the pinned file through
// the retained roster and never probes for a path or a sidecar. Linked
// tracks and fonts are published together after a complete scan. A failed
// scan or exhausted storage share exposes an empty subtitle index.
struct sub_index* sub_index_open_linked(struct matroska_roster* roster, size_t source, void* window);
void sub_index_cancel(struct sub_index* index);
void sub_index_close(struct sub_index* index);

void sub_index_lock(struct sub_index* index);
bool sub_index_try_lock(struct sub_index* index);
// At an actual seek landing, a bitmap starting earlier may already
// have been cleared by a display set the indexer has not reached yet.
bool sub_index_pgs_pending(const struct sub_track* track, int64_t pts, int64_t landing);
void sub_index_unlock(struct sub_index* index);

// The functions below require the lock.
// While the picture is pending, return a private raster hint. Only an
// actual matching landing can commit its still-active text packet.
const struct sub_event* sub_index_seek_draft(struct sub_index* index, const struct sub_track* track,
                                             unsigned serial, bool pending, int64_t pts);
// A paused paint requests one new paint when metadata, a new font or
// another event affecting this source-local PTS arrives. Pass NULL if
// the track is not known yet. A playing paint disarms this request.
void sub_index_watch(struct sub_index* index, const struct sub_track* track, int64_t pts, bool paused);
uint32_t sub_index_track_count(const struct sub_index* index);
struct sub_track* sub_index_track(const struct sub_index* index, uint32_t i);
// True once every track is known (root blocks may still be arriving).
bool sub_index_tracks_known(const struct sub_index* index);
// Automatic subtitles follow the selected playable audio track. Returns
// -1 when there is no subtitle track.
int sub_index_default_track(const struct sub_index* index, bool japanese);
// Explicit S selection in a different segment: metadata match or off.
// The caller keeps the original index alive. Track labels are immutable.
int sub_index_match_track(const struct sub_index* index, const struct sub_track* original);
uint32_t sub_index_font_count(const struct sub_index* index);
const void* sub_index_font(const struct sub_index* index, uint32_t i, size_t* size);
// Subtitle tracks skipped as unsupported (zlib-compressed, encrypted, ...).
uint32_t sub_index_unsupported_tracks(const struct sub_index* index);

// Window thread only. Keep the indexes for repeats, seeks and reverse
// playback until the renderer has synchronously released borrowed fonts.
struct sub_sources {
  struct sub_index* indexes[MATROSKA_ROSTER_LIMIT];
  bool attempted[MATROSKA_ROSTER_LIMIT];
  void* window;
};
void sub_sources_open(struct sub_sources* sources, const wchar_t* path, void* window);
void sub_sources_open_survey(struct sub_sources* sources, const wchar_t* path, void* window,
                             struct sub_survey* survey);
void sub_sources_close(struct sub_sources* sources);
// Maps a presentation PTS to a source-local PTS. NULL means no usable
// index for this source. In particular it never substitutes root cues.
struct sub_index* sub_sources_at(struct sub_sources* sources, const struct matroska_program* program,
                                 struct matroska_roster* roster, int64_t* pts, bool reverse);

#endif
