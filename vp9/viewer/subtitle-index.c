#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "subtitle-index.h"
#include "../../ebml/matroska_avc_aac.h"
#include "../../ebml/matroska_content.h"
#include "../../ebml/viewer_language.h"
#include "../../subtitle/subtitle_track.h"

enum {
  MAX_SUB_TRACKS = 64,
  MAX_FONTS = 64,
  MAX_FONT_BYTES = 64 * 1024 * 1024,
  MAX_FONT_TOTAL = 256 * 1024 * 1024,
  MAX_SIDECAR_BYTES = 64 * 1024 * 1024,
  MAX_PRIVATE_BYTES = 16 * 1024 * 1024,  // ASS headers with [Fonts]
  SCAN_CHUNK = 65536,  // EBML_MAX_CHUNK_SIZE
  MAX_FRAME_BYTES = 16 * 1024 * 1024,  // a decoded (inflated) subtitle frame
};

struct pending_track {
  uint64_t number;
  char codec_id[32];
  uint64_t private_offset, private_size;
  char name[128];
  char language[36];
  bool flag_default, flag_forced, enabled;
  // For the frame decoder (encoding) and a decoded CodecPrivate: the index's
  // own copy, freed once the tracks are made.
  struct matroska_codec_track info;
};

struct sub_font {
  void* data;
  size_t size;
};

struct sub_index {
  CRITICAL_SECTION lock;
  HANDLE thread;
  volatile long cancel;
  HWND window;
  wchar_t* path;
  // Guarded by lock.
  struct sub_track* tracks[MAX_SUB_TRACKS];
  // Undo each Matroska track's ContentEncoding (header stripping or zlib).
  // Indexer thread only, beside the guarded tracks they belong to.
  struct matroska_frame_decoder decoders[MAX_SUB_TRACKS];
  bool has_decoder[MAX_SUB_TRACKS];
  uint32_t track_count;
  bool tracks_known;
  int default_track;
  struct sub_font fonts[MAX_FONTS];
  uint32_t font_count;
  size_t font_total;
  uint32_t unsupported;
  // Some Matroska subtitle track is enabled.
  bool enabled_subtitles;
  // Audio tracks, for the language rule (viewer_language.h): some audio
  // track is enabled; an enabled or a disabled one is Japanese.
  bool enabled_audio, japanese_enabled, japanese_disabled;
  // Indexer thread only.
  struct pending_track pending[MAX_SUB_TRACKS];
  uint32_t pending_count;
  FILE* side;  // second handle for attachment data
  uint8_t* block;
  size_t block_capacity;
};

// The indexer thread runs below normal priority, but the paint thread waits
// for this lock (draw_subtitles): hold it above normal, so decoder threads
// saturating the cores cannot preempt it while the paint waits (priority
// inversion). Critical sections are short (one block, one track).
static void indexer_lock(struct sub_index* index) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  EnterCriticalSection(&index->lock);
}

static void indexer_unlock(struct sub_index* index) {
  LeaveCriticalSection(&index->lock);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}

static FILE* open_read(const wchar_t* path) {
  FILE* file = NULL;
  if (_wfopen_s(&file, path, L"rb")) return NULL;
  // The indexer reads the whole file once: low I/O priority on this handle,
  // so playback's own reads of the same disk go first.
  FILE_IO_PRIORITY_HINT_INFO hint = {IoPriorityHintLow};
  HANDLE handle = (HANDLE)_get_osfhandle(_fileno(file));
  if (handle != INVALID_HANDLE_VALUE)
    SetFileInformationByHandle(handle, FileIoPriorityHintInfo, &hint, sizeof hint);
  return file;
}

static void append_track(struct sub_index* index, struct sub_track* track,
                         const struct matroska_codec_track* info) {
  indexer_lock(index);
  // Fonts embedded in the script ([Fonts]) join the attached ones.
  for (uint32_t i = 0; i < track->font_count; ++i) {
    struct sub_embedded_font* f = &track->fonts[i];
    if (!f->data || index->font_count >= MAX_FONTS || index->font_total + f->size > MAX_FONT_TOTAL) continue;
    index->fonts[index->font_count++] = (struct sub_font){f->data, f->size};
    index->font_total += f->size;
    f->data = NULL;  // owned by the index now
    f->size = 0;
  }
  if (index->track_count < MAX_SUB_TRACKS) {
    uint32_t i = index->track_count++;
    index->tracks[i] = track;
    if (info) {
      matroska_frame_decoder_init(&index->decoders[i], info, MAX_FRAME_BYTES);
      index->has_decoder[i] = true;
    }
    track = NULL;
  }
  indexer_unlock(index);
  if (track) sub_track_destroy(track);
}

static void load_sidecars(struct sub_index* index) {
  static const struct {
    const wchar_t* extension;
    enum sub_codec codec;
    const char* name;
  } kinds[] = {
      {L".srt", SUB_CODEC_SRT, "srt"},
      {L".ass", SUB_CODEC_ASS, "ass"},
      {L".ssa", SUB_CODEC_ASS, "ssa"},
  };
  size_t length = wcslen(index->path);
  size_t base = length;
  for (size_t i = length; i > 0; --i) {
    wchar_t c = index->path[i - 1];
    if (c == L'\\' || c == L'/') break;
    if (c == L'.') {
      base = i - 1;
      break;
    }
  }
  wchar_t* candidate = malloc((base + 8) * sizeof *candidate);
  if (!candidate) return;
  for (size_t k = 0; k < sizeof kinds / sizeof kinds[0] && !index->cancel; ++k) {
    wmemcpy(candidate, index->path, base);
    wmemcpy(candidate + base, kinds[k].extension, wcslen(kinds[k].extension) + 1);
    if (!_wcsicmp(candidate, index->path)) continue;
    FILE* file = open_read(candidate);
    if (!file) continue;
    uint8_t* data = NULL;
    long long size = -1;
    if (!_fseeki64(file, 0, SEEK_END)) size = _ftelli64(file);
    if (size > 0 && size <= MAX_SIDECAR_BYTES && !_fseeki64(file, 0, SEEK_SET)) {
      data = malloc((size_t)size);
      if (data && fread(data, 1, (size_t)size, file) != (size_t)size) {
        free(data);
        data = NULL;
      }
    }
    fclose(file);
    if (!data) continue;
    struct sub_track* track = sub_track_parse_file(kinds[k].codec, data, (size_t)size);
    free(data);
    if (!track) continue;
    snprintf(track->name, sizeof track->name, "%s", kinds[k].name);
    track->flag_enabled = true;
    track->complete = true;
    append_track(index, track, NULL);
  }
  free(candidate);
}

static bool survey_track(void* context, const struct matroska_codec_track* t) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  if (t->type == 2) {
    // As in mkv-audio.c: disabled audio plays only when no enabled one exists.
    index->enabled_audio |= t->enabled;
    if (viewer_language_japanese(t->language_bcp47[0] ? t->language_bcp47 : t->language)) {
      if (t->enabled) index->japanese_enabled = true;
      else index->japanese_disabled = true;
    }
    return true;
  }
  if (t->codec != MATROSKA_SUBTITLE || t->type != 17) return true;
  // FFmpeg ignores FlagEnabled: disabled tracks are listed only when no
  // enabled subtitle track exists (index_matroska).
  index->enabled_subtitles |= t->enabled;
  if (!t->supported || sub_codec_from_matroska(t->codec_id) == SUB_CODEC_NONE) {
    if (t->enabled) ++index->unsupported;  // encryption, bzlib, lzo or another packaging
    return true;
  }
  if (index->pending_count == MAX_SUB_TRACKS) return true;
  struct pending_track* p = &index->pending[index->pending_count++];
  memset(p, 0, sizeof *p);
  p->number = t->number;
  memcpy(p->codec_id, t->codec_id, sizeof p->codec_id);
  p->private_offset = t->private_offset;
  p->private_size = t->private_size;
  memcpy(p->name, t->name, sizeof p->name);
  // Prefer LanguageBCP47 when present (RFC 9559 5.1.4.1.20).
  snprintf(p->language, sizeof p->language, "%s", t->language_bcp47[0] ? t->language_bcp47 : t->language);
  p->flag_default = t->flag_default;
  p->flag_forced = t->flag_forced;
  p->enabled = t->enabled;
  if (!matroska_codec_track_copy(&p->info, t)) --index->pending_count;
  return true;
}

static bool ignore_track(void* context, const struct matroska_codec_track* t) {
  (void)t;
  return !((struct sub_index*)context)->cancel;
}

static bool on_block(void* context, const struct matroska_codec_packet* packet) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  if (!packet->data || !packet->has_pts) return true;
  indexer_lock(index);
  struct sub_track* track = NULL;
  uint32_t slot = 0;
  for (uint32_t i = 0; i < index->track_count; ++i) {
    // Sidecars have track number 0, which no Matroska track uses.
    if (index->tracks[i]->track_number == packet->track) {
      track = index->tracks[i];
      slot = i;
      break;
    }
  }
  const uint8_t* data = packet->data;
  size_t size = (size_t)packet->size;
  if (track && index->has_decoder[slot]) {
    // Header stripping and zlib (Wuffs std/zlib) through the shared decoder.
    if (matroska_frame_decode(&index->decoders[slot], packet->data, (size_t)packet->size, &data, &size)) {
      track->parse_failures++;
      track = NULL;
    }
  }
  if (track) sub_track_add_block(track, data, size, packet->pts_ns, packet->duration_ns);
  indexer_unlock(index);
  return true;
}

static bool on_attachment(void* context, const struct matroska_attachment* a) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  if (!a->font || !a->data_size || a->data_size > MAX_FONT_BYTES || !index->side) return true;
  indexer_lock(index);
  bool room = index->font_count < MAX_FONTS && index->font_total + a->data_size <= MAX_FONT_TOTAL;
  indexer_unlock(index);
  if (!room) return true;
  void* data = malloc((size_t)a->data_size);
  if (!data) return true;
  if (a->data_offset > INT64_MAX || _fseeki64(index->side, (long long)a->data_offset, SEEK_SET) ||
      fread(data, 1, (size_t)a->data_size, index->side) != a->data_size) {
    free(data);
    return true;
  }
  indexer_lock(index);
  index->fonts[index->font_count++] = (struct sub_font){data, (size_t)a->data_size};
  index->font_total += (size_t)a->data_size;
  indexer_unlock(index);
  return true;
}

static void choose_default(struct sub_index* index) {
  // The language rule (viewer_language.h) takes the Japanese audio tracks
  // that may play: the enabled ones, else the disabled ones.
  bool japanese = index->enabled_audio ? index->japanese_enabled : index->japanese_disabled;
  struct viewer_sub_candidate candidates[MAX_SUB_TRACKS];
  for (uint32_t i = 0; i < index->track_count; ++i) {
    const struct sub_track* t = index->tracks[i];
    candidates[i] = (struct viewer_sub_candidate){t->language, t->name, t->flag_default, t->flag_forced};
  }
  index->default_track = viewer_default_subtitle(candidates, index->track_count, japanese);
}

static void index_matroska(struct sub_index* index) {
  FILE* file = open_read(index->path);
  if (!file) return;
  uint8_t magic[4];
  if (fread(magic, 1, 4, file) != 4 || memcmp(magic, "\x1A\x45\xDF\xA3", 4) || fseek(file, 0, SEEK_SET)) {
    fclose(file);
    return;
  }
  const struct matroska_scan_options survey = {
      .chunk_size = SCAN_CHUNK, .metadata_only = true, .survey = true, .subtitles = true,
      .allow_header_stripping = true, .allow_zlib = true, .cancel = &index->cancel};
  matroska_scan_with_options(file, &survey, index, survey_track, NULL);
  uint32_t created = 0;
  for (uint32_t i = 0; i < index->pending_count && !index->cancel; ++i) {
    const struct pending_track* p = &index->pending[i];
    if (index->enabled_subtitles && !p->enabled) continue;
    uint8_t* private_data = NULL;
    size_t private_size = 0;
    if (p->private_size && p->private_size <= MAX_PRIVATE_BYTES && p->private_offset <= INT64_MAX) {
      private_data = malloc((size_t)p->private_size);
      // A CodecPrivate that ContentEncodings cover comes decoded.
      if (private_data && p->info.private_data) {
        memcpy(private_data, p->info.private_data, (size_t)p->private_size);
      } else if (private_data &&
                 (_fseeki64(file, (long long)p->private_offset, SEEK_SET) ||
                  fread(private_data, 1, (size_t)p->private_size, file) != p->private_size)) {
        free(private_data);
        private_data = NULL;
      }
      if (private_data) private_size = (size_t)p->private_size;
    }
    struct sub_track* track =
        sub_track_create(sub_codec_from_matroska(p->codec_id), private_data, private_size);
    free(private_data);
    if (!track) continue;
    track->track_number = p->number;
    snprintf(track->name, sizeof track->name, "%s", p->name);
    snprintf(track->language, sizeof track->language, "%s", p->language);
    track->flag_default = p->flag_default;
    track->flag_forced = p->flag_forced;
    track->flag_enabled = p->enabled;
    append_track(index, track, &p->info);
    ++created;
  }
  for (uint32_t i = 0; i < index->pending_count; ++i) {
    matroska_codec_track_free(&index->pending[i].info);
  }
  // Sidecars follow the embedded tracks; the default choice sees them all.
  load_sidecars(index);
  indexer_lock(index);
  choose_default(index);
  index->tracks_known = true;
  indexer_unlock(index);
  if (created && !index->cancel && !fseek(file, 0, SEEK_SET)) {
    // The whole file is read sequentially once; video blocks are skipped.
    index->side = open_read(index->path);
    const struct matroska_scan_options blocks = {
        .chunk_size = SCAN_CHUNK, .codec_mask = UINT32_C(1) << MATROSKA_SUBTITLE,
        .read_payloads = true, .subtitles = true, .allow_header_stripping = true, .allow_zlib = true,
        .on_attachment = on_attachment, .cancel = &index->cancel};
    matroska_scan_with_options(file, &blocks, index, ignore_track, on_block);
    if (index->side) fclose(index->side);
    index->side = NULL;
  }
  fclose(file);
}

static unsigned __stdcall index_thread(void* context) {
  struct sub_index* index = context;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  index_matroska(index);
  indexer_lock(index);
  if (!index->tracks_known) {
    indexer_unlock(index);
    load_sidecars(index);  // not Matroska (or unreadable): sidecars alone
    indexer_lock(index);
    choose_default(index);
    index->tracks_known = true;
  }
  for (uint32_t i = 0; i < index->track_count; ++i) {
    if (!index->tracks[i]->complete) {
      sub_track_finish(index->tracks[i]);
      index->tracks[i]->complete = true;
    }
  }
  bool any = index->track_count != 0;
  indexer_unlock(index);
  if (any && index->window && !index->cancel) InvalidateRect(index->window, NULL, FALSE);
  return 0;
}

struct sub_index* sub_index_open(const wchar_t* path, void* window) {
  if (!path || !*path) return NULL;
  struct sub_index* index = calloc(1, sizeof *index);
  if (!index) return NULL;
  index->path = _wcsdup(path);
  index->window = window;
  index->default_track = -1;
  if (!index->path || !InitializeCriticalSectionEx(&index->lock, 0, 0)) {
    free(index->path);
    free(index);
    return NULL;
  }
  index->thread = (HANDLE)_beginthreadex(NULL, 0, index_thread, index, 0, NULL);
  if (!index->thread) {
    DeleteCriticalSection(&index->lock);
    free(index->path);
    free(index);
    return NULL;
  }
  return index;
}

void sub_index_close(struct sub_index* index) {
  if (!index) return;
  InterlockedExchange(&index->cancel, 1);
  WaitForSingleObject(index->thread, INFINITE);
  CloseHandle(index->thread);
  for (uint32_t i = 0; i < index->track_count; ++i) {
    sub_track_destroy(index->tracks[i]);
    if (index->has_decoder[i]) matroska_frame_decoder_free(&index->decoders[i]);
  }
  for (uint32_t i = 0; i < index->font_count; ++i) free(index->fonts[i].data);
  DeleteCriticalSection(&index->lock);
  free(index->block);
  free(index->path);
  free(index);
}

void sub_index_lock(struct sub_index* index) { EnterCriticalSection(&index->lock); }
void sub_index_unlock(struct sub_index* index) { LeaveCriticalSection(&index->lock); }
uint32_t sub_index_track_count(const struct sub_index* index) { return index->track_count; }
struct sub_track* sub_index_track(const struct sub_index* index, uint32_t i) {
  return i < index->track_count ? index->tracks[i] : NULL;
}
bool sub_index_tracks_known(const struct sub_index* index) { return index->tracks_known; }
int sub_index_default_track(const struct sub_index* index) { return index->default_track; }
uint32_t sub_index_font_count(const struct sub_index* index) { return index->font_count; }
const void* sub_index_font(const struct sub_index* index, uint32_t i, size_t* size) {
  if (i >= index->font_count) return NULL;
  if (size) *size = index->fonts[i].size;
  return index->fonts[i].data;
}
uint32_t sub_index_unsupported_tracks(const struct sub_index* index) { return index->unsupported; }
