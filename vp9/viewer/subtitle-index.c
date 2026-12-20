#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "subtitle-index.h"
#include "player-stage.h"
#include "media-prefix.h"
#include "../../ebml/matroska_avc_aac.h"
#include "../../ebml/matroska_content.h"
#include "../../ebml/viewer_language.h"
#include "../../subtitle/subtitle_track.h"

enum {
  MAX_SUB_TRACKS = 64,
  MAX_FONTS = 64,
  MAX_FONT_BYTES = 64 * 1024 * 1024,
  MAX_FONT_TOTAL = 256 * 1024 * 1024,
  MAX_LINKED_STORAGE = 512 * 1024 * 1024,  // All automatic siblings, all tracks together.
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
  struct matroska_roster* roster;
  size_t source;
  struct sub_storage_budget storage;  // Shared by every track of this sibling.
  bool discard;  // Indexer only. Never publish a partial linked index.
  // Guarded by lock.
  struct sub_track* tracks[MAX_SUB_TRACKS];
  // Undo each Matroska track's ContentEncoding (header stripping or zlib).
  // Indexer thread only, beside the guarded tracks they belong to.
  struct matroska_frame_decoder decoders[MAX_SUB_TRACKS];
  bool has_decoder[MAX_SUB_TRACKS];
  uint32_t track_count;
  bool tracks_known;
  int default_track, japanese_track;
  struct sub_font fonts[MAX_FONTS];
  uint32_t font_count;
  size_t font_total, font_limit;
  uint32_t unsupported;
  // Some Matroska subtitle track is enabled.
  bool enabled_subtitles;
  // Indexer thread only.
  struct pending_track pending[MAX_SUB_TRACKS];
  uint32_t pending_count;
  FILE* side;  // second handle for attachment data
  uint8_t* block;
  size_t block_capacity;
  // Optional numeric trace, owned exclusively by the index thread.
  uint64_t scanned_packets;
  size_t read_remaining;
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

static FILE* open_segment(const struct sub_index* index) {
  return index->roster ? matroska_roster_open(index->roster, index->source) : open_read(index->path);
}

static void append_track(struct sub_index* index, struct sub_track* track,
                         const struct matroska_codec_track* info) {
  if (index->roster && !sub_track_bind_storage(track, &index->storage)) {
    index->discard = true;
    sub_track_destroy(track);
    return;
  }
  indexer_lock(index);
  // Fonts embedded in the script ([Fonts]) join the attached ones. Discard
  // rejected blobs now, or each retained track can bypass the index budget.
  for (uint32_t i = 0; i < track->font_count; ++i) {
    struct sub_embedded_font* f = &track->fonts[i];
    if (!f->data || !f->size || f->size > MAX_FONT_BYTES || index->track_count >= MAX_SUB_TRACKS ||
        index->font_count >= MAX_FONTS || f->size > index->font_limit - index->font_total) {
      free(f->data);
    } else {
      index->fonts[index->font_count++] = (struct sub_font){f->data, f->size};
      index->font_total += f->size;
    }
  }
  free(track->fonts);
  track->fonts = NULL;
  track->font_count = 0;
  if (index->track_count < MAX_SUB_TRACKS) {
    uint32_t i = index->track_count++;
    index->tracks[i] = track;
    if (info) {
      matroska_frame_decoder_init(&index->decoders[i], info, MAX_FRAME_BYTES);
      index->has_decoder[i] = true;
      if (index->roster && index->decoders[i].error) index->discard = true;
    }
    track = NULL;
  }
  indexer_unlock(index);
  if (track) sub_track_destroy(track);
}

static void load_sidecars(struct sub_index* index) {
  // Only the file the user explicitly opened grants sidecar permission.
  if (!index->path || index->roster) return;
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
  if (t->codec != MATROSKA_SUBTITLE || t->type != 17) return true;
  // FFmpeg ignores FlagEnabled: disabled tracks are listed only when no
  // enabled subtitle track exists (index_matroska).
  index->enabled_subtitles |= t->enabled;
  if (!t->supported || sub_codec_from_matroska(t->codec_id) == SUB_CODEC_NONE) {
    if (t->enabled) {
      indexer_lock(index);
      ++index->unsupported;
      indexer_unlock(index);
    }
    return true;
  }
  if (index->pending_count == MAX_SUB_TRACKS) {
    if (index->roster) index->discard = true;
    return !index->discard;
  }
  if (index->roster) {
    // Include pending private headers and both survey and frame-decoder
    // copies of the stripped prefix. Reserve before the deep copy.
    const uint64_t bytes = t->private_data ? t->private_size : 0;
    if (bytes > index->storage.remaining ||
        t->header_strip_size > (index->storage.remaining - bytes) / 2) {
      index->discard = index->storage.exhausted = true;
      return false;
    }
    index->storage.remaining -= (size_t)bytes + 2 * t->header_strip_size;
  }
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
  if (!matroska_codec_track_copy(&p->info, t)) {
    --index->pending_count;
    if (index->roster) index->discard = true;
  }
  return !index->discard;
}

static bool ignore_track(void* context, const struct matroska_codec_track* t) {
  (void)t;
  return !((struct sub_index*)context)->cancel;
}

static bool on_block(void* context, const struct matroska_codec_packet* packet) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  if (!packet->data || !packet->has_pts) return true;
  if (MOONSHOT_STAGE_ENABLED()) {
    ++index->scanned_packets;
    if (index->scanned_packets == 1 || !(index->scanned_packets % 256))
      MOONSHOT_STAGE(103, index->source, index->scanned_packets, packet->pts_ns,
                     packet->offset, SIZE_MAX - index->read_remaining);
  }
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
  struct matroska_frame_decoder scratch = {0};
  if (track && index->has_decoder[slot]) {
    // Header stripping and zlib (Wuffs std/zlib) through the shared decoder.
    struct matroska_frame_decoder* decoder = &index->decoders[slot];
    if (index->roster) {
      // Borrow immutable configuration only. A large compressed frame
      // cannot leave scratch buffers resident in every sibling track.
      scratch = *decoder;
      decoder = &scratch;
    }
    if (matroska_frame_decode(decoder, packet->data, (size_t)packet->size, &data, &size)) {
      track->parse_failures++;
      if (index->roster) index->discard = true;
      track = NULL;
    }
  }
  if (track && !sub_track_add_block(track, data, size, packet->pts_ns, packet->duration_ns) &&
      index->roster) index->discard = true;
  if (index->roster) {
    scratch.strip = NULL;
    matroska_frame_decoder_free(&scratch);
  }
  indexer_unlock(index);
  return !index->discard;
}

static bool on_attachment(void* context, const struct matroska_attachment* a) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  if (!a->font || !a->data_size || a->data_size > MAX_FONT_BYTES || !index->side) return true;
  indexer_lock(index);
  bool room = index->font_count < MAX_FONTS && a->data_size <= index->font_limit - index->font_total;
  indexer_unlock(index);
  if (!room) return true;
  void* data = malloc((size_t)a->data_size);
  if (!data) return true;
  LARGE_INTEGER began = {0};
  if (MOONSHOT_STAGE_ENABLED()) QueryPerformanceCounter(&began);
  if (a->data_offset > INT64_MAX || _fseeki64(index->side, (long long)a->data_offset, SEEK_SET) ||
      fread(data, 1, (size_t)a->data_size, index->side) != a->data_size) {
    free(data);
    return true;
  }
  indexer_lock(index);
  index->fonts[index->font_count++] = (struct sub_font){data, (size_t)a->data_size};
  index->font_total += (size_t)a->data_size;
  indexer_unlock(index);
  if (MOONSHOT_STAGE_ENABLED()) {
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    MOONSHOT_STAGE(106, index->source, index->font_count, a->data_size,
                   index->font_total, end.QuadPart - began.QuadPart);
  }
  return true;
}

static void choose_default(struct sub_index* index) {
  // The decoder survey determines which audio will play, independently of this index.
  struct viewer_sub_candidate candidates[MAX_SUB_TRACKS];
  for (uint32_t i = 0; i < index->track_count; ++i) {
    const struct sub_track* t = index->tracks[i];
    candidates[i] = (struct viewer_sub_candidate){t->language, t->name, t->flag_default, t->flag_forced};
  }
  index->default_track = viewer_default_subtitle(candidates, index->track_count, false);
  index->japanese_track = viewer_default_subtitle(candidates, index->track_count, true);
}

static void index_matroska(struct sub_index* index) {
  FILE* file = open_segment(index);
  if (!file) return;
  if (!viewer_read_ebml_prefix(file) || fseek(file, 0, SEEK_SET)) {
    fclose(file);
    return;
  }
  // Count scanner refill bytes on diagnostic x64 builds only. This
  // excludes CodecPrivate and the separate font attachment reads.
  size_t* count = MOONSHOT_STAGE_ENABLED() && sizeof(size_t) == 8 ? &index->read_remaining : NULL;
  index->read_remaining = SIZE_MAX;
  MOONSHOT_STAGE(100, index->source, index->roster != NULL, 0, 0, 0);
  const struct matroska_scan_options survey = {
      .read_budget = count,
      .chunk_size = SCAN_CHUNK, .metadata_only = true, .survey = true, .subtitles = true,
      .allow_header_stripping = true, .allow_zlib = true, .cancel = &index->cancel};
  if (!matroska_scan_with_options(file, &survey, index, survey_track, NULL) && index->roster)
    index->discard = true;
  MOONSHOT_STAGE(101, index->source, index->pending_count, SIZE_MAX - index->read_remaining,
                 index->unsupported, index->cancel);
  uint32_t created = 0;
  for (uint32_t i = 0; i < index->pending_count && !index->cancel && !index->discard; ++i) {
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
    if (index->roster && private_size != p->private_size) {
      free(private_data);
      index->discard = true;
      break;
    }
    struct sub_track* track =
        sub_track_create(sub_codec_from_matroska(p->codec_id), private_data, private_size);
    free(private_data);
    if (!track) {
      if (index->roster) index->discard = true;
      continue;
    }
    track->track_number = p->number;
    snprintf(track->name, sizeof track->name, "%s", p->name);
    snprintf(track->language, sizeof track->language, "%s", p->language);
    track->flag_default = p->flag_default;
    track->flag_forced = p->flag_forced;
    track->flag_enabled = p->enabled;
    track->role_flags = p->info.role_flags;
    track->truncated_identity = p->info.truncated_identity;
    append_track(index, track, &p->info);
    ++created;
  }
  for (uint32_t i = 0; i < index->pending_count; ++i) {
    matroska_codec_track_free(&index->pending[i].info);
  }
  // Sidecars follow the embedded tracks; the default choice sees them all.
  load_sidecars(index);
  if (!index->roster) {
    indexer_lock(index);
    choose_default(index);
    index->tracks_known = true;
    indexer_unlock(index);
  }
  if (created && !index->cancel && !index->discard && !fseek(file, 0, SEEK_SET)) {
    // Scan the blocks once. Large unmapped payloads can be skipped by seeking.
    index->read_remaining = SIZE_MAX;
    MOONSHOT_STAGE(102, index->source, created, index->track_count, index->font_count, index->font_total);
    index->side = open_segment(index);
    const struct matroska_scan_options blocks = {
        .read_budget = count, .chunk_size = SCAN_CHUNK, .codec_mask = UINT32_C(1) << MATROSKA_SUBTITLE,
        .read_payloads = true, .subtitles = true, .allow_header_stripping = true, .allow_zlib = true,
        .on_attachment = on_attachment, .cancel = &index->cancel};
    bool ok = matroska_scan_with_options(file, &blocks, index, ignore_track, on_block);
    MOONSHOT_STAGE(104, index->source, index->scanned_packets, SIZE_MAX - index->read_remaining,
                   ok, index->cancel);
    if (!ok && index->roster) index->discard = true;
    if (index->side) fclose(index->side);
    index->side = NULL;
  } else if (created && index->roster) index->discard = true;
  fclose(file);
}

static void release_contents(struct sub_index* index) {
  for (uint32_t i = 0; i < index->track_count; ++i) {
    sub_track_destroy(index->tracks[i]);
    if (index->has_decoder[i]) matroska_frame_decoder_free(&index->decoders[i]);
  }
  for (uint32_t i = 0; i < index->font_count; ++i) free(index->fonts[i].data);
  index->track_count = index->font_count = 0;
  index->font_total = 0;
}

static unsigned __stdcall index_thread(void* context) {
  struct sub_index* index = context;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  index_matroska(index);
  // Sibling tracks and font bytes remain private until the complete scan
  // succeeds. No renderer job can hold a pointer to a discarded index.
  if (index->roster && (index->discard || index->cancel)) release_contents(index);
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
  if (MOONSHOT_STAGE_ENABLED()) {
    uint64_t events = 0;
    for (uint32_t i = 0; i < index->track_count; ++i) events += index->tracks[i]->event_count;
    MOONSHOT_STAGE(105, index->source, index->track_count, events, index->font_count, index->font_total);
  }
  if (any && index->window && !index->cancel) InvalidateRect(index->window, NULL, FALSE);
  return 0;
}

static struct sub_index* open_index(const wchar_t* path, struct matroska_roster* roster,
                                    size_t source, void* window, size_t linked_storage) {
  struct sub_index* index = calloc(1, sizeof *index);
  if (!index) return NULL;
  if (path) index->path = _wcsdup(path);
  index->roster = matroska_roster_retain(roster);
  index->source = source;
  // Preserve the root's independent limit. Split one further budget among
  // all siblings deterministically, irrespective of seek or scan order.
  const size_t count = matroska_roster_count(roster);
  index->font_limit = count > 1 ? MAX_FONT_TOTAL / (count - 1) : MAX_FONT_TOTAL;
  index->storage.remaining = count > 1 ? linked_storage / (count - 1) : 0;
  index->window = window;
  index->default_track = index->japanese_track = -1;
  if ((!index->path && !index->roster) || !InitializeCriticalSectionEx(&index->lock, 0, 0)) {
    matroska_roster_release(index->roster);
    free(index->path);
    free(index);
    return NULL;
  }
  index->thread = (HANDLE)_beginthreadex(NULL, 0, index_thread, index, 0, NULL);
  if (!index->thread) {
    DeleteCriticalSection(&index->lock);
    matroska_roster_release(index->roster);
    free(index->path);
    free(index);
    return NULL;
  }
  return index;
}

struct sub_index* sub_index_open(const wchar_t* path, void* window) {
  if (!path || !*path) return NULL;
  return open_index(path, NULL, 0, window, 0);
}

struct sub_index* sub_index_open_linked(struct matroska_roster* roster, size_t source, void* window) {
  if (!source || source >= matroska_roster_count(roster)) return NULL;
  return open_index(NULL, roster, source, window, MAX_LINKED_STORAGE);
}

void sub_index_cancel(struct sub_index* index) {
  if (index) InterlockedExchange(&index->cancel, 1);
}

void sub_index_close(struct sub_index* index) {
  if (!index) return;
  sub_index_cancel(index);
  WaitForSingleObject(index->thread, INFINITE);
  CloseHandle(index->thread);
  release_contents(index);
  DeleteCriticalSection(&index->lock);
  matroska_roster_release(index->roster);
  free(index->block);
  free(index->path);
  free(index);
}

void sub_index_lock(struct sub_index* index) { EnterCriticalSection(&index->lock); }
void sub_index_unlock(struct sub_index* index) { LeaveCriticalSection(&index->lock); }
static bool published(const struct sub_index* index) { return !index->roster || index->tracks_known; }
uint32_t sub_index_track_count(const struct sub_index* index) {
  return published(index) ? index->track_count : 0;
}
struct sub_track* sub_index_track(const struct sub_index* index, uint32_t i) {
  return i < sub_index_track_count(index) ? index->tracks[i] : NULL;
}
bool sub_index_tracks_known(const struct sub_index* index) { return index->tracks_known; }
int sub_index_default_track(const struct sub_index* index, bool japanese) {
  return japanese ? index->japanese_track : index->default_track;
}

int sub_index_match_track(const struct sub_index* index, const struct sub_track* original) {
  if (!original || !published(index)) return -1;
  int match = -1;
  bool ambiguous = false;
  for (uint32_t i = 0; i < index->track_count; ++i) {
    const struct sub_track* t = index->tracks[i];
    if (t == original) return (int)i;
    // TrackNumber and ordinal are local to a segment. Sidecars belong only
    // to the root. Stay silent rather than guessing between similar tracks.
    if (!original->track_number || !t->track_number || !index->tracks_known ||
        t->codec != original->codec || t->flag_forced != original->flag_forced ||
        t->truncated_identity || original->truncated_identity || t->role_flags != original->role_flags ||
        !viewer_language_same(t->language, original->language) || strcmp(t->name, original->name)) continue;
    if (match >= 0) ambiguous = true;
    match = (int)i;
  }
  return ambiguous ? -1 : match;
}
uint32_t sub_index_font_count(const struct sub_index* index) {
  return published(index) ? index->font_count : 0;
}
const void* sub_index_font(const struct sub_index* index, uint32_t i, size_t* size) {
  if (i >= sub_index_font_count(index)) return NULL;
  if (size) *size = index->fonts[i].size;
  return index->fonts[i].data;
}
uint32_t sub_index_unsupported_tracks(const struct sub_index* index) { return index->unsupported; }

void sub_sources_open(struct sub_sources* sources, const wchar_t* path, void* window) {
  memset(sources, 0, sizeof *sources);
  sources->window = window;
  sources->indexes[0] = sub_index_open(path, window);
  sources->attempted[0] = true;
}

void sub_sources_close(struct sub_sources* sources) {
  for (size_t i = 0; i < MATROSKA_ROSTER_LIMIT; ++i) sub_index_cancel(sources->indexes[i]);
  for (size_t i = 0; i < MATROSKA_ROSTER_LIMIT; ++i) sub_index_close(sources->indexes[i]);
  memset(sources, 0, sizeof *sources);
}

static struct sub_index* prepare_source(struct sub_sources* sources, struct matroska_roster* roster,
                                        size_t source) {
  if (source >= MATROSKA_ROSTER_LIMIT) return NULL;
  if (!sources->attempted[source]) {
    sources->attempted[source] = true;
    sources->indexes[source] = sub_index_open_linked(roster, source, sources->window);
  }
  return sources->indexes[source];
}

struct sub_index* sub_sources_at(struct sub_sources* sources, const struct matroska_program* program,
                                 struct matroska_roster* roster, int64_t* pts, bool reverse) {
  if (!program) return sources->indexes[0];
  const struct matroska_span* span = matroska_lookup_time(program, *pts, pts);
  if (!span) return NULL;
  struct sub_index* current = prepare_source(sources, roster, span->source);
  // Prefetch one adjacent source, without opening files or waiting on the
  // window thread. Repeated occurrences reuse each scan.
  if (roster) {
    if (reverse && span != program->spans) prepare_source(sources, roster, span[-1].source);
    if (!reverse && span + 1 < program->spans + program->count)
      prepare_source(sources, roster, span[1].source);
  }
  return current;
}
