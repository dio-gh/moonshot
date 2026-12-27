#ifndef MOONSHOT_STANDALONE_AUDIO_H
#define MOONSHOT_STANDALONE_AUDIO_H

#include "audio-output.h"
#ifdef WUFFS_VIEWER_AMR_AUDIO
#include "amr-audio.h"
#endif
#ifdef WUFFS_VIEWER_APE_AUDIO
#include "ape-audio.h"
#endif
#ifdef WUFFS_VIEWER_AC3_AUDIO
#include "ac3-audio.h"
#endif

#ifdef WUFFS_VIEWER_WAVE_AUDIO
#include "wave-audio.h"
#endif
#ifdef WUFFS_VIEWER_FLAC_AUDIO
#include "flac-audio.h"
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
#include "mp3-audio.h"
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
#include "ogg-audio.h"
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
#include "aac-audio.h"
#endif

// Keep detection priority, player labels, playback and extent scans together.
// A probe preserves the caller's file position. Results point to static data,
// so the window need not re-probe the format to render its status bar.
struct standalone_audio {
  const wchar_t* name;
  bool (*detect)(FILE*);
  enum audio_decode_result (*play)(FILE*, int64_t, audio_emit_pcm, audio_continue, void*,
                                   const char**);
  bool (*scan)(FILE*, audio_continue, void*, int64_t*, int64_t*);
  bool share_history;
};

static inline const struct standalone_audio* standalone_audio_probe(FILE* file) {
  static const struct standalone_audio formats[] = {
#ifdef WUFFS_VIEWER_AMR_AUDIO
    {L"AMR-NB", amr_audio_detect, amr_play_native_audio_from, amr_scan_native_audio, false},
#endif
#ifdef WUFFS_VIEWER_APE_AUDIO
    {L"APE", ape_audio_detect, ape_play_native_audio_from, ape_scan_native_audio, false},
#endif
#ifdef WUFFS_VIEWER_WAVE_AUDIO
    {L"WAVE", wave_audio_detect, wave_play_native_audio_from, wave_scan_native_audio, false},
#endif
#ifdef WUFFS_VIEWER_FLAC_AUDIO
    {L"FLAC", flac_audio_detect, flac_play_native_audio_from, flac_scan_native_audio, false},
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
    {L"MP3", mp3_audio_detect, mp3_play_native_audio_from, mp3_scan_native_audio, true},
#endif
#ifdef WUFFS_VIEWER_AC3_AUDIO
    {L"AC-3", ac3_audio_detect, ac3_play_native_audio_from, ac3_scan_native_audio, true},
#endif
#ifdef WUFFS_VIEWER_OGG_AUDIO
    {L"Vorbis", ogg_audio_detect, ogg_play_native_audio_from, ogg_scan_native_audio, false},
#endif
#ifdef WUFFS_VIEWER_AAC_AUDIO
    {L"AAC", aac_audio_detect, aac_play_native_audio_from, aac_scan_native_audio, false},
#endif
    {0},
  };
  if (file) {
    for (const struct standalone_audio* f = formats; f->detect; ++f) {
#if defined(WUFFS_VIEWER_AMR_AUDIO) && defined(WUFFS_VIEWER_AMR_WB)
      if (f->detect == amr_audio_detect) {
        static const struct standalone_audio wideband =
            {L"AMR-WB", amr_audio_detect, amr_play_native_audio_from, amr_scan_native_audio, false};
        unsigned kind = amr_audio_kind(file);
        if (kind == 2) return &wideband;
        if (kind == 1) return f;
        continue;
      }
#endif
#ifdef WUFFS_VIEWER_WAVE_AUDIO
      if (f->detect == wave_audio_detect) {
        static const struct standalone_audio au =
            {L"AU", wave_audio_detect, wave_play_native_audio_from, wave_scan_native_audio, false};
        unsigned kind = wave_audio_kind(file);
        if (kind == 1) return f;
        if (kind == 2) return &au;
        continue;
      }
#endif
#ifdef WUFFS_VIEWER_AC3_AUDIO
      if (f->detect == ac3_audio_detect) {
        static const struct standalone_audio eac3 =
            {L"E-AC-3", ac3_audio_detect, ac3_play_native_audio_from, ac3_scan_native_audio, true};
        unsigned kind = ac3_audio_kind(file);
        if (kind == 1) return f;
        if (kind == 2) return &eac3;
        continue;
      }
#endif
#ifdef WUFFS_VIEWER_MP3_AUDIO
      if (f->detect == mp3_audio_detect) {
        static const struct standalone_audio layer2 =
            {L"MP2", mp3_audio_detect, mp3_play_native_audio_from, mp3_scan_native_audio, true};
        unsigned layer = mpeg_audio_layer(file);
        if (layer == 2) return &layer2;
        if (layer == 3) return f;
        continue;
      }
#endif
      if (f->detect(file)) return f;
    }
  }
  return NULL;
}

#endif
