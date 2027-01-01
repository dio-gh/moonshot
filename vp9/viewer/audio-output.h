#ifndef MOONSHOT_VIEWER_AUDIO_OUTPUT_H
#define MOONSHOT_VIEWER_AUDIO_OUTPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <wchar.h>
#include "video-track.h"

struct audio_output;
struct video_index;
#ifdef WUFFS_VIEWER_WAVE
struct wave_feed;
// UI thread only. A producer may lend one packet at a time to the
// selected source's analysis worker. Never touches the render thread.
bool audio_output_wave_ready(struct audio_output* audio);
void audio_output_wave_bind(struct audio_output* audio, struct wave_feed* feed, uint64_t id);
#endif

struct audio_route;
enum audio_route_state { AUDIO_ROUTE_PENDING, AUDIO_ROUTE_OPEN, AUDIO_ROUTE_MUTED, AUDIO_ROUTE_ABSENT };

// Observe the viewer's default multimedia render route away from the window
// and the real-time render worker.
struct audio_route* audio_route_watch(void);
enum audio_route_state audio_route_state(struct audio_route* route);
void audio_route_destroy(struct audio_route* route);

enum audio_state { AUDIO_WAITING, AUDIO_CLOCK, AUDIO_DRAINED, AUDIO_SILENT };

struct audio_clock {
  enum audio_state state;
  int64_t timestamp_ns;
  bool have_timestamp;
  // Frozen display position before PCM starts or during recovery. Diagnostic only.
  // It is neither a running clock nor permission to hand off to wall time.
  bool held_timestamp;
  const char* message;
  uint64_t sample_qpc_100ns;
  int64_t sample_media_ns;
};
struct audio_metrics {
  unsigned buffer_frames;
  unsigned min_period_frames;
  uint64_t stream_latency_100ns;
  unsigned underruns;
  unsigned device_starts;
  uint64_t completed_cycles;
};

// A native decoder supplies interleaved 48 kHz signed 16-bit PCM in Windows
// speaker-mask order, with up to eight conventional speaker channels.
// The channels argument names the layout: the count in its low byte and,
// above it, the Windows speaker mask (WAVEFORMATEXTENSIBLE dwChannelMask,
// whose first 18 bits FFmpeg's AVChannel masks share). A zero mask means the
// default for the count, RFC 7845 family 1's speakers in Windows order
// (opus/opus_speaker_layout.h).
#define AUDIO_PCM_LAYOUT(count, mask) ((unsigned)(count) | ((unsigned)(mask) << 8))
static inline unsigned audio_pcm_channels(unsigned layout) { return layout & 0xFF; }
static inline uint32_t audio_pcm_mask(unsigned layout) { return layout >> 8; }
// The PCM is borrowed for the callback and its PTS names the first sample.
// An error diagnostic, when present, must outlive the audio output.
typedef bool (*audio_emit_pcm)(void*, const int16_t*, size_t, unsigned, int64_t);
typedef bool (*audio_continue)(void*);
enum audio_decode_result {
  AUDIO_DECODE_COMPLETE, AUDIO_DECODE_NO_TRACK, AUDIO_DECODE_STOPPED,
  AUDIO_DECODE_ERROR,
};
typedef enum audio_decode_result (*audio_decode_pcm)(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// File-local track IDs, never pointers into a container scanner. Zero means
// automatic selection. Publish this snapshot only for the open file.
enum { AUDIO_CHOICE_LIMIT = 64 };
struct audio_choice {
  uint64_t id;
  const wchar_t* codec;
  char language[36];
  bool japanese;
  // Matroska linked editions map logical tracks by identity. Neither a
  // TrackNumber nor a position in the file is a cross-segment identifier.
  char matroska_codec[32], name[128];
  unsigned channels;
  uint64_t channel_mask;
  uint8_t role_flags;
  bool truncated_identity;
};
struct audio_choices {
  struct audio_choice tracks[AUDIO_CHOICE_LIMIT];
  unsigned count, selected;
  bool incomplete;  // Truncation prevents unique cross-segment matching.
  // From the same survey. Only attach text to an unambiguous video.
  bool video_present;
  char video_name[128];
  struct video_choices video;
};

struct audio_output* audio_output_start(const wchar_t* path, audio_decode_pcm decode);
struct audio_output* audio_output_start_at(const wchar_t* path, audio_decode_pcm decode,
                                          int64_t min_pts_ns);
enum { AUDIO_OUTPUT_FRACTIONAL_RATE = 48048 };
// The forward stream accepts 48000 or AUDIO_OUTPUT_FRACTIONAL_RATE. The
// latter plays native 48 kHz samples faster using Windows shared-mode SRC.
// The source timestamps and loop lengths retain their native 48 kHz grid.
struct audio_output* audio_output_start_at_rate(const wchar_t* path, audio_decode_pcm decode,
                                                int64_t min_pts_ns, unsigned stream_rate);
// The ID is immutable for the worker lifetime, including subsequent loops.
struct audio_output* audio_output_start_track(const wchar_t* path, audio_decode_pcm decode,
                                             int64_t min_pts_ns, unsigned stream_rate, uint64_t id);
// For an ordered presentation the audio workers retain the same immutable
// index as the video worker. A NULL index keeps ordinary linear playback.
struct audio_output* audio_output_start_program(const wchar_t* path, audio_decode_pcm decode,
    int64_t min_pts_ns, unsigned stream_rate, uint64_t id, struct video_index* index);
// Check a paused preparation again before reusing or releasing it for
// playback. A superseded or withdrawn local video plan requires replacement.
bool audio_output_seek_current(struct audio_output* audio);
// Zero until negotiation succeeds. The fractional request can fall back to 48000.
unsigned audio_output_stream_rate(struct audio_output* audio);
enum audio_decode_result vp9_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);
// As above, for a consumer that only needs PCM from start_ns onward. The
// first chunk still carries the track origin. A format with cheap access
// points may then omit PCM ending before start_ns; others decode it all.
// Outputs and previews opened with vp9_play_native_audio use this for the
// first pass after a seek and for preview restores.
typedef enum audio_decode_result (*audio_decode_pcm_from)(
    FILE*, int64_t, audio_emit_pcm, audio_continue, void*, const char**);
enum audio_decode_result vp9_play_native_audio_from(
    FILE*, int64_t, audio_emit_pcm, audio_continue, void*, const char**);
enum audio_decode_result vp9_play_native_track_from(
    FILE*, uint64_t id, int64_t, audio_emit_pcm, audio_continue, void*, const char**);
bool vp9_scan_native_track(FILE*, uint64_t id, audio_continue, void*, int64_t* first, int64_t* end);
#ifdef WUFFS_VIEWER_MP4_AUDIO
// The UI reserves one reference for the extent worker under the media
// mutex. Pass a NULL path to discard an unclaimed reference.
struct audio_history;
#ifdef WUFFS_VIEWER_WAVE
// Match an existing pinned playback session on the UI thread. A successful
// worker open has its own cursor. Unbind before starting continuous analysis.
struct audio_history* audio_output_wave_session(const wchar_t* path, uint64_t id);
FILE* audio_output_wave_open(struct audio_history* history);
void audio_output_wave_release(struct audio_history* history);
#endif
void audio_output_prepare_scan(struct audio_history** slot, const wchar_t* path, uint64_t id);
// Takes ownership of that reference. A NULL history keeps the caller's FILE.
bool audio_output_scan_track(struct audio_history* history, FILE* file, uint64_t id,
    audio_continue live, void* context, int64_t* first, int64_t* end);
#endif
// Scan native audio packet presentation intervals. No PCM is emitted.
bool vp9_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);
void audio_output_video_start(struct audio_output* audio, int64_t timestamp_ns);
// Optional, once from the UI thread before releasing a paused video start.
void audio_output_start_grid(struct audio_output* audio, double sync_100ns, double period_100ns);
// Publish full file extents, including the final video frame's hold. Use
// video_done for audio-only files or when full video timing is unavailable.
void audio_output_video_timing(struct audio_output* audio, int64_t first_pts_ns, int64_t end_pts_ns);
void audio_output_video_done(struct audio_output* audio);
void audio_output_set_loop(struct audio_output* audio, bool enabled);
// The common repetition period in 48 kHz frames. Zero until the first audio
// pass and the video timing are complete. The playback clock remains absolute.
uint64_t audio_output_loop_frames(struct audio_output* audio);
// One-based last cycle committed to playback when looping is disabled.
// Zero means the session is looping.
uint64_t audio_output_stop_cycle(struct audio_output* audio);
void audio_output_pause(struct audio_output* audio, bool paused);
// A confirmed missing track is distinct from a seek with no remaining PCM.
bool audio_output_no_track(struct audio_output* audio);
// Whether a paused stream that never started holds enough PCM, on an open
// endpoint, to start at once when unpaused.
bool audio_output_primed(struct audio_output* audio);
// Called by the viewer's window thread.
struct audio_clock audio_output_clock(struct audio_output* audio);
bool audio_output_metrics(struct audio_output* audio, struct audio_metrics* metrics);
// Refresh matching. With speed operations registered (audio-speed.h), the
// fractional rate resamples in the viewer onto a 48 kHz endpoint instead of
// using Windows SRC, and accepts a fine trim in ppm of speed, clamped to
// +/- AUDIO_SPEED_MAX_TRIM_PPM. The trim is zero and ignored otherwise.
struct audio_speed_ops;
void audio_output_set_speed_ops(const struct audio_speed_ops* ops);
bool audio_output_speed_stage(struct audio_output* audio);
void audio_output_set_trim(struct audio_output* audio, int ppm);
int audio_output_trim(struct audio_output* audio);
// Diagnostics: stream frames the shared engine has accepted, and the QPC of that reading.
uint64_t audio_output_consumed(struct audio_output* audio, uint64_t* qpc);
void audio_output_stop(struct audio_output* audio);
void audio_output_release(struct audio_output* audio);
void audio_output_destroy(struct audio_output* audio);

struct audio_preview;
// The window calls this on media replacement and shutdown. Prior workers
// retain their old per-open history until their asynchronous release ends.
void audio_output_reset_history(void);
#if defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_MP4_AUDIO) && defined(WUFFS_VIEWER_MKV_AUDIO)
struct video_seek_table;
void audio_output_share_directory(const wchar_t* path, uint64_t id, struct video_seek_table* table);
#endif
void audio_output_set_volume(struct audio_output* audio, struct audio_preview* preview,
                             unsigned percent);
// On an available route, follow changes of the default multimedia endpoint
// even if Windows kept the old stream valid. Called by the window thread.
void audio_route_follow(struct audio_route* route, struct audio_output* audio, struct audio_preview* preview);
struct audio_preview_clock {
  enum audio_state state;
  uint64_t elapsed_ns;
  int64_t timestamp_ns;
  const char* message;
  unsigned stream_rate;
  uint64_t start_qpc_100ns;  // Scheduled first sample, only while waiting.
};

// All positions are file-local native presentation timestamps. A slice is
// [lo, hi). A negative run starts immediately before its exclusive cursor.
// Commands return immediately; a newer command supersedes any pending one.
struct audio_preview* audio_preview_open_track(const wchar_t* path, audio_decode_pcm decode,
                                              unsigned stream_rate, uint64_t id);
struct audio_preview* audio_preview_open_program(const wchar_t* path, audio_decode_pcm decode,
    unsigned stream_rate, uint64_t id, struct video_index* index);
struct audio_preview* audio_preview_open(const wchar_t* path, audio_decode_pcm decode);
struct audio_preview* audio_preview_open_at_rate(const wchar_t* path, audio_decode_pcm decode,
                                                unsigned stream_rate);
void audio_preview_slice(struct audio_preview* preview, int64_t lo, int64_t hi, int direction);
// Warm the same directional PCM window as run, leaving the transport at
// rest. A subsequent run can use the completed pages and ongoing restore.
void audio_preview_prime(struct audio_preview* preview, int64_t cursor, int direction,
                         int64_t first, int64_t end, bool loop);
void audio_preview_run(struct audio_preview* preview, int64_t cursor, int direction,
                       int64_t first, int64_t end, bool loop);
void audio_preview_stop(struct audio_preview* preview);
struct audio_preview_clock audio_preview_clock(struct audio_preview* preview);
void audio_preview_release(struct audio_preview* preview);
// Whether the preview plays through the Wuffs speed stage (the fractional rate).
bool audio_preview_speed_stage(struct audio_preview* preview);

#endif
