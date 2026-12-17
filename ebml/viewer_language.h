#ifndef MOONSHOT_VIEWER_LANGUAGE_H
#define MOONSHOT_VIEWER_LANGUAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// Default audio and subtitle tracks by language.
//
// The user's rule: when a file has a Japanese audio track and an English
// subtitle track, play the Japanese audio with the English subtitles; when
// it also has an "enm" subtitle track, play the Japanese audio with that one.
// Release groups tag English subtitles that keep Japanese honorifics with
// ISO 639-2 "enm" (formally Middle English). Every other file keeps the
// container-driven defaults.
//
// mkv-audio.c tries the Japanese audio tracks first when
// viewer_preferred_subtitle finds a track. The viewer takes that track
// as the default if the selected audio is Japanese. Both see the same
// Matroska TrackEntries. These helpers only compare the bounded,
// NUL-terminated strings the Matroska scanner already extracted.

// Case-insensitive ASCII equality of a language tag's primary subtag (up to
// the first '-' or '_', as in "en-US" or "jpn") with code.
static inline bool viewer_language_primary_is(const char* tag, const char* code) {
  if (!tag) return false;
  size_t i = 0;
  for (; tag[i] && tag[i] != '-' && tag[i] != '_'; ++i) {
    char a = tag[i], b = code[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (!b || a != b) return false;
  }
  return i && !code[i];
}

// language: LanguageBCP47 when present, else Language.
static inline bool viewer_language_japanese(const char* language) {
  return viewer_language_primary_is(language, "jpn") || viewer_language_primary_is(language, "ja");
}

// Linked tracks compare complete language tags. Do not equate distinct
// scripts or regions just because their primary subtags match.
static inline bool viewer_language_same(const char* a, const char* b) {
  if (!a || !b) return false;
  size_t i = 0;
  while (a[i] && b[i]) {
    char ca = a[i], cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) break;
    ++i;
  }
  if (!a[i] && !b[i]) return true;
  if (strpbrk(a, "-_") || strpbrk(b, "-_")) return false;
  return (viewer_language_japanese(a) && viewer_language_japanese(b)) ||
         (viewer_language_primary_is(a, "eng") && viewer_language_primary_is(b, "en")) ||
         (viewer_language_primary_is(a, "en") && viewer_language_primary_is(b, "eng"));
}

enum viewer_sub_language {
  VIEWER_SUB_OTHER,
  VIEWER_SUB_ENGLISH,
  VIEWER_SUB_HONORIFIC,  // "enm": English with Japanese honorifics.
};

static inline enum viewer_sub_language viewer_subtitle_language(const char* language) {
  if (viewer_language_primary_is(language, "enm")) return VIEWER_SUB_HONORIFIC;
  if (viewer_language_primary_is(language, "eng") || viewer_language_primary_is(language, "en")) {
    return VIEWER_SUB_ENGLISH;
  }
  return VIEWER_SUB_OTHER;
}

// Case-insensitive ASCII substring search; needle is lowercase.
static inline bool viewer_name_contains(const char* name, const char* needle) {
  if (!name) return false;
  for (; *name; ++name) {
    size_t i = 0;
    for (; needle[i]; ++i) {
      char c = name[i];
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
      if (c != needle[i]) break;
    }
    if (!needle[i]) return true;
  }
  return false;
}

// A "Signs & Songs" track by its name: it names signs or songs and not full
// subtitles or dialogue.
static inline bool viewer_subtitle_signs_only(const char* name) {
  return (viewer_name_contains(name, "sign") || viewer_name_contains(name, "song")) &&
         !viewer_name_contains(name, "full") && !viewer_name_contains(name, "dialog");
}

struct viewer_sub_candidate {
  const char* language;  // LanguageBCP47 when present, else Language
  const char* name;      // may be NULL or empty
  bool flag_default, flag_forced;
};

// The subtitle track the rule picks among the tracks the viewer lists, or -1
// when there is no English or enm track. An enm track beats an English one.
// Within a language: not forced first, then not a signs-only track, then
// FlagDefault, then the earliest.
static inline int viewer_preferred_subtitle(const struct viewer_sub_candidate* tracks, size_t count) {
  int best = -1, best_score = -1;
  for (size_t i = 0; i < count && i < 0x7FFFFFFF; ++i) {
    enum viewer_sub_language language = viewer_subtitle_language(tracks[i].language);
    if (language == VIEWER_SUB_OTHER) continue;
    int score = (language == VIEWER_SUB_HONORIFIC ? 8 : 0) + (tracks[i].flag_forced ? 0 : 4) +
                (viewer_subtitle_signs_only(tracks[i].name) ? 0 : 2) + (tracks[i].flag_default ? 1 : 0);
    if (score > best_score) {
      best = (int)i;
      best_score = score;
    }
  }
  return best;
}


// The default subtitle track, or -1 when there is none. japanese_audio: an
// audio track that may play is Japanese. The rule's track then, else the
// container's choice: FlagForced and FlagDefault, else FlagDefault, else
// the first.
static inline int viewer_default_subtitle(const struct viewer_sub_candidate* tracks, size_t count,
                                          bool japanese_audio) {
  int preferred = japanese_audio ? viewer_preferred_subtitle(tracks, count) : -1;
  if (preferred >= 0) return preferred;
  int forced = -1, flagged = -1;
  for (size_t i = 0; i < count && i < 0x7FFFFFFF; ++i) {
    if (tracks[i].flag_default && tracks[i].flag_forced && forced < 0) forced = (int)i;
    if (tracks[i].flag_default && flagged < 0) flagged = (int)i;
  }
  return forced >= 0 ? forced : flagged >= 0 ? flagged : count ? 0 : -1;
}

#endif
