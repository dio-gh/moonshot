// Copy the same bounded snapshot that supplied the track index and codec.
// No file access, allocation, or retained pointers into a replaceable survey.
struct selected_names {
  wchar_t video[160], audio[160], subtitle[160];
};

#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) || defined(WUFFS_VIEWER_SUBTITLES)
static bool viewer_track_text(wchar_t* out, const char* text, size_t limit) {
  size_t n = 0;
  out[0] = 0;
  if (!text || !limit || limit > 128) return false;
  while (n < limit && text[n]) ++n;
  if (!n || n == limit) return false;
  wchar_t units[128];
  int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, (int)n, units, 128);
  // A full fixed-size field may end midway through a UTF-8 scalar.
  if (!count && n + 1 == limit) {
    for (size_t drop = 1; drop <= 3 && drop < n && !count; ++drop)
      count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, (int)(n-drop), units, 128);
  }
  size_t used = 0;
  bool space = false;
  for (int i = 0; i < count; ++i) {
    unsigned c = units[i];
    if (c <= 32 || (c >= 127 && c <= 160) || c == 0x061C || c == 0x1680 ||
        (c >= 0x2000 && c <= 0x200B) || c == 0x200E || c == 0x200F ||
        (c >= 0x2028 && c <= 0x202F) || (c >= 0x205F && c <= 0x206F) ||
        c == 0x3000 || c == 0xFEFF || c == '|') {
      space = used != 0;
      continue;
    }
    if (space) out[used++] = L' ';
    out[used++] = units[i];
    space = false;
  }
  out[used] = 0;
  return used != 0;
}

static void viewer_track_caption(wchar_t* out, const char name[128], const char language[36]) {
  if (viewer_track_text(out, name, 128)) return;
  if (!viewer_track_text(out, language, 36)) return;
  if (!_wcsicmp(out, L"und") || !_wcsicmp(out, L"zxx")) out[0] = 0;
}
#endif

#ifdef WUFFS_VP9_VIEWER_NATIVE_AUDIO
static void viewer_selected_names(const struct audio_choices* choices, struct selected_names* names) {
  names->audio[0] = names->video[0] = 0;
  if (choices->video_present) viewer_track_text(names->video, choices->video_name, 128);
  if (choices->selected < choices->count && choices->selected < AUDIO_CHOICE_LIMIT) {
    const struct audio_choice* a = &choices->tracks[choices->selected];
    viewer_track_caption(names->audio, a->name, a->language);
  }
}
#endif

#ifdef WUFFS_VIEWER_SUBTITLES
static void viewer_selected_subtitle(const struct sub_track* track, struct selected_names* names) {
  names->subtitle[0] = 0;
  if (track) viewer_track_caption(names->subtitle, track->name, track->language);
}
#endif
