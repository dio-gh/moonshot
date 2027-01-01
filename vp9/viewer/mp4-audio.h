#ifndef MOONSHOT_VIEWER_MP4_AUDIO_H
#define MOONSHOT_VIEWER_MP4_AUDIO_H

#include "audio-output.h"
#include "../../mp4/mp4_index.h"

// Recognize ftyp or a QuickTime reference movie prefix without seeking away.
bool mp4_audio_detect(FILE* source);

// Viewer-only policy, set before starting workers. Decoders and probes
// default to strict handling. Reset the warning when changing media.
extern bool mp4_audio_recover_zeros;
void mp4_audio_reset_missing(void);
bool mp4_audio_has_missing(void);

// Native TrackNumber (Matroska) or track_ID (MP4). Zero chooses the default.
void mp4_audio_choices(FILE* source, struct audio_choices* choices);
// The open-time survey can also collect chapter markers, even on a
// silent movie. Both lists use the same validated movie index.
size_t mp4_audio_choices_with_chapters(FILE* source, struct audio_choices* choices,
                                       struct mp4_chapter_mark* marks, size_t capacity,
                                       audio_continue live, void* context);
// The combined player supplies its video router. Audio-only tools need
// neither a copy of the codec list nor a link to the video adapters.
bool video_iso_supported(const mp4_track_info* track);
size_t mp4_audio_survey(FILE* source, struct audio_choices* choices,
                        struct mp4_chapter_mark* marks, size_t capacity,
                        audio_continue live, void* context, bool (*video)(const mp4_track_info*));
enum audio_decode_result mp4_play_native_track_from(
    FILE*, uint64_t id, int64_t, audio_emit_pcm, audio_continue, void*, const char**);
bool mp4_scan_native_track(FILE*, uint64_t id, audio_continue, void*, int64_t* first, int64_t* end);
#ifdef WUFFS_VIEWER_WAVE
// Disposable amplitude estimate only. Noise and dither phase may be local.
// Never use for playback, seek checkpoints or final waveform bins.
enum audio_decode_result mp4_wave_probe(
    FILE*, uint64_t, int64_t, audio_emit_pcm, audio_continue, void*, const char**);
#endif

// Decode the first supported AAC-LC track into the viewer's 48 kHz S16
// callback. Accepted tracks use 1024-sample access units (or 960 with
// frameLengthFlag 1) at any AAC sampling frequency from 7.35 to 96 kHz,
// with 1 to 64 channels and a media timescale
// that is a multiple of the sample rate. SBR or PS, explicit or signalled
// only in the access units (HE-AAC), makes a track unsupported. The
// presented samples are those FFmpeg presents: decoding starts up to a
// second before the edit, the edit's start and the stream end trim the
// decoded PCM, and every access unit between them contributes all its
// samples back to back, whatever its sample table duration. The decoder's
// Q24 samples are rounded to nearest-even S16, saturating at the S16 limits.
// Other rates than 48 kHz then pass through the Wuffs AAC resampler, which
// reproduces FFmpeg's integer conversion to 48 kHz on a grid anchored at the
// first presented sample. Mono stays mono. Two or more channels are
// presented as the stereo that FFmpeg's `-ac 2` downmix gives (aac-pcm.h);
// layouts that FFmpeg cannot downmix are unsupported. Callbacks carry at
// most 1,024 frames.
enum audio_decode_result mp4_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// Seek variant. Still presents the first access unit with samples, which
// carries the track origin, then may omit PCM that ends before start_ns:
// AAC-LC can skip directly to two complete overlap units when the seek
// has a verified noise state or the landing is independent of it. A
// bounded lookahead restores the exact state before later noise use.
// Stateful tools such as SBR decode the prefix fully.
enum audio_decode_result mp4_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);

// The caption name of the codec that mp4_play_native_audio plays: L"PCM",
// L"Opus", L"MP3", L"AMR-NB", L"AMR-WB" or L"FLAC" for those tracks, L"AC-3", else L"AAC". Does
// not change the caller's position.
const wchar_t* mp4_audio_label(FILE* source);

// Report the same edited PCM interval without decoding access units.
bool mp4_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
