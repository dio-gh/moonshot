#ifndef MOONSHOT_VIEWER_MKV_AUDIO_H
#define MOONSHOT_VIEWER_MKV_AUDIO_H

#include "audio-output.h"

// Native TrackNumber (Matroska) or track_ID (MP4). Zero chooses the default.
void mkv_audio_choices(FILE* source, struct audio_choices* choices);
// Synchronous on the count worker only. Clear after the extent scan.
// Progress is a byte offset, never evidence of a valid video Cluster.
void mkv_audio_scan_progress(void (*progress)(void*, uint64_t), void* context);
struct matroska_observer;
void mkv_audio_scan_video(struct matroska_observer* observer);
void mkv_audio_scan_subtitles(struct matroska_observer* observer);
// Allow local AAC-LC seeking. The caller sets this policy before playback.
// An eligible video
// plan can supply its locally checked Cue before directory verification.
// Neither path proves prior trims, validity or noise state. No inferred
// state is cached.
void mkv_audio_set_local_aac_seek(bool enabled);
bool mkv_audio_local_aac_seek_enabled(void);
struct matroska_chapter_data;
// As above, optionally collecting early or SeekHead-indexed Chapters. A
// successful survey can have no audio. Pass a zeroed chapters result.
// A failed or canceled survey clears both outputs and restores the cursor.
bool mkv_audio_choices_with_chapters(FILE* source, struct audio_choices* choices,
                                    struct matroska_chapter_data* chapters,
                                    audio_continue live, void* context);
// Resolve every root choice to a unique TrackNumber in a linked source.
// On failure, return a static diagnostic and leave the caller's row intact.
const char* mkv_linked_audio_source(FILE* source, const struct audio_choices* root,
                                    uint64_t* mapping_row, audio_continue live, void* context);
enum audio_decode_result mkv_play_native_track_from(
    FILE*, uint64_t id, int64_t, audio_emit_pcm, audio_continue, void*, const char**);
bool mkv_scan_native_track(FILE*, uint64_t id, audio_continue, void*, int64_t* first, int64_t* end);

// The audio a Matroska file plays: its first enabled audio track, in
// TrackEntry order, that a native decoder accepts, as the WebM Opus reader
// takes the first enabled A_OPUS track. Tracks that the viewer cannot play
// are passed over. By the language rule of ebml/viewer_language.h, when the
// viewer lists an English or enm subtitle track, the first such Japanese
// track goes first.
enum mkv_audio_codec {
  MKV_AUDIO_NONE,         // Not Matroska, or no AAC, FLAC or Opus track.
  MKV_AUDIO_AAC,          // AAC-LC at 7.35 to 96 kHz, 1 to 64 channels.
  MKV_AUDIO_FLAC,         // FLAC up to 8 channels at a rate flac-pcm.h takes.
  MKV_AUDIO_OPUS,         // A_OPUS, which the WebM Opus reader plays.
  MKV_AUDIO_UNSUPPORTED,  // AAC, FLAC, PCM, AC-3 or TrueHD tracks, none playable.
  MKV_AUDIO_PCM,          // A_PCM/INT or FLOAT, or A_MS/ACM PCM; up to 8 channels.
  MKV_AUDIO_MP3,          // A_MPEG/L3 (mp3-audio.h).
  MKV_AUDIO_AC3,          // A_AC3 or A_EAC3 (ac3-pcm.h).
  MKV_AUDIO_TRUEHD,       // A_TRUEHD or A_MLP (truehd-pcm.h).
  MKV_AUDIO_VORBIS,       // A_VORBIS, up to 8 channels at a rate pcm-s16.h takes.
};

// Survey a Matroska file's tracks without changing the caller's position.
// The file must be positioned at its start.
enum mkv_audio_codec mkv_audio_detect(FILE* source);
// A selected Opus track always supplies its own TrackNumber to the reader.
enum mkv_audio_codec mkv_audio_detect_track(FILE* source, uint64_t id, uint64_t* opus_track);
// The first packet needed to choose a codec can be far from the header.
// False means the caller canceled the survey. Do not try another decoder.
bool mkv_audio_detect_track_live(FILE* source, uint64_t id, uint64_t* opus_track,
                                 enum mkv_audio_codec* codec, audio_continue live, void* context);

// Decode the selected AAC, FLAC or AC-3 track into the viewer's 48 kHz S16
// callback, presenting the samples FFmpeg 9.0.1 presents, except where it
// departs from RFC 9559 (mkv-audio.c). Every decoded frame's retained
// samples play back to back from the first presented sample, timed by the
// first Block's timestamp less CodecDelay and the samples decoded before
// it. AAC is resampled and downmixed as for MP4 (mp4-audio.h), and FLAC
// (flac-pcm.h) and AC-3 (ac3-pcm.h) likewise. Callbacks carry at most 1,024 frames.
enum audio_decode_result mkv_play_native_audio(
    FILE*, audio_emit_pcm, audio_continue, void*, const char**);

// Seek variant. Still presents the first frame with samples, which carries
// the track origin, then may omit PCM that ends before start_ns. In exact
// mode AAC-LC can omit synthesis but still advances the noise generator.
// mkv_audio_set_local_aac_seek allows a local approximation instead.
// No AAC Cue supplies that history. AC-3 advances its dither and overlap
// by decoding or restores a saved decoder. PCM resumes from a verified
// retained-sample position, including earlier trimming. TrueHD units
// after a Cue jump are placed by Block timestamps, or else replayed.
enum audio_decode_result mkv_play_native_audio_from(
    FILE*, int64_t start_ns, audio_emit_pcm, audio_continue, void*, const char**);

// Cue jumps taken by seeks so far, in this process (for tests).
uint64_t mkv_audio_cue_jumps(void);
// Vorbis or TrueHD Cue jumps whose packets could not be placed, and that
// replayed from the jump's origin instead (not counted above).
uint64_t mkv_audio_cue_replays(void);
// Of those, the TrueHD ones: Block timestamps did not place the units after
// the jump (for tests).
uint64_t mkv_audio_cue_fallbacks(void);

// Report the same PCM interval without decoding frames other than the first.
bool mkv_scan_native_audio(FILE*, audio_continue, void*, int64_t* first, int64_t* end);

#endif
