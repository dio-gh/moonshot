#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "subtitle-index.h"
#include "moon-trace.h"
#include "player-stage.h"
#include "media-prefix.h"
#include "video-file.h"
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

// A producer may outlive the window's subtitle index. It owns no track,
// renderer or window pointer, and never waits for the subtitle parser.
// If the private queue fills, detach and let that parser resume on its
// own handle. Charge the node as well as the payload for very small cues.
enum { SURVEY_BYTES = 4 << 20, SURVEY_PACKETS = 65536, SURVEY_START_MS = 250 };
struct sub_packet {
  struct sub_packet* next;
  struct matroska_codec_packet packet;
  LONG draft_ticket;
  unsigned draft_serial;
  bool local;
};

struct sub_survey {
  volatile LONG references;
  SRWLOCK lock;
  CONDITION_VARIABLE changed;
  struct video_file_stamp stamp;
  HANDLE pin;
  uint64_t numbers[MAX_SUB_TRACKS];
  enum sub_codec codecs[MAX_SUB_TRACKS];
  uint32_t count;
  // Only single ASS has its own speculative Cue reader. Other text
  // packets must be in the actual foreground restart's validated span.
  uint64_t track, last_offset;
  enum sub_codec codec;
  volatile LONG selected_slot, ticket, accepted_ticket;
  struct sub_packet *first, *last;
  size_t bytes;
  uint32_t packets, local_count;
  unsigned request_serial;
  int64_t request_pts;
  volatile LONG accepted_serial;
  bool claimed, stopped, done, complete;
};

struct sub_survey* sub_survey_create(void) {
  struct sub_survey* s = calloc(1, sizeof *s);
  if (s) s->references = 1;
  return s;
}

struct sub_survey* sub_survey_retain(struct sub_survey* s) {
  if (s) InterlockedIncrement(&s->references);
  return s;
}

static void free_packets(struct sub_packet* p) {
  while (p) {
    struct sub_packet* next = p->next;
    free(p);
    p = next;
  }
}

void sub_survey_release(struct sub_survey* s) {
  if (!s || InterlockedDecrement(&s->references)) return;
  if (s->pin) CloseHandle(s->pin);
  free_packets(s->first);
  free(s);
}

static void stop_survey(struct sub_survey* s) {
  if (!s) return;
  AcquireSRWLockExclusive(&s->lock);
  s->stopped = true;
  WakeConditionVariable(&s->changed);
  ReleaseSRWLockExclusive(&s->lock);
}

struct sub_survey* sub_survey_claim(struct sub_survey* s) {
  if (!s) return NULL;
  AcquireSRWLockExclusive(&s->lock);
  s->claimed = true;
  WakeConditionVariable(&s->changed);
  ReleaseSRWLockExclusive(&s->lock);
  return sub_survey_retain(s);
}

static bool lend_track(void* context, const struct matroska_codec_track* t) {
  struct sub_survey* s = context;
  enum sub_codec codec = sub_codec_from_matroska(t->codec_id);
  AcquireSRWLockExclusive(&s->lock);
  bool ok = !s->stopped && s->count < MAX_SUB_TRACKS && t->number && t->type == 17 && t->supported &&
            t->enabled && !t->encoding_count && !t->unsupported_encoding &&
            codec != SUB_CODEC_NONE;
  for (uint32_t i = 0; ok && i < s->count; ++i) ok = t->number != s->numbers[i];
  if (ok) {
    s->numbers[s->count] = t->number;
    s->codecs[s->count++] = codec;
  } else s->stopped = true;
  WakeConditionVariable(&s->changed);
  ReleaseSRWLockExclusive(&s->lock);
  return ok;
}

static struct sub_packet* copy_packet(const struct matroska_codec_packet* p, bool local) {
  size_t bytes = sizeof(struct sub_packet) + (size_t)p->size;
  struct sub_packet* q = malloc(bytes);
  if (q) {
    q->next = NULL;
    q->draft_ticket = q->draft_serial = 0;
    q->local = local;
    q->packet = *p;
    memcpy(q + 1, p->data, (size_t)p->size);
    q->packet.data = (const uint8_t*)(q + 1);
  }
  return q;
}

// The foreground AVC decoder already consumes small text packets while
// looking for the requested picture. Keep the first few private until a
// real picture is accepted. A failed Cue or cancelled restart never lends
// its tentative packets. No renderer or track pointer crosses threads.
enum { LOCAL_LIMIT = 64, LOCAL_BATCH = 16, LOCAL_PACKET = 4096 };
static __declspec(thread) struct {
  struct sub_survey* survey;
  struct matroska_observer observer;
  struct sub_packet *first, *last;
  unsigned count, tracks;
  uint64_t track;
  int64_t pts;
  LONG ticket;
  unsigned serial;
  bool published, verified_source, drafted;
} local_text;

void sub_local_bind(struct sub_survey* survey) {
  free_packets(local_text.first);
  sub_survey_release(local_text.survey);
  memset(&local_text, 0, sizeof local_text);
  local_text.survey = survey;
}

// Never wait for the subtitle reader. A newer target replaces the
// outstanding one, including during a speculative Cluster read.
void sub_local_target(int64_t pts, unsigned serial) {
  struct sub_survey* s = local_text.survey;
  if (!s || !serial || pts < 0) return;
  local_text.serial = serial;
  local_text.pts = pts;
  if (!TryAcquireSRWLockExclusive(&s->lock)) {
    MS_TRACE(SUB_TARGET_BUSY, serial, pts, 0, 0);
    return;
  }
  if (!s->stopped && !s->done && s->track && s->codec == SUB_CODEC_ASS &&
      s->local_count < LOCAL_LIMIT) {
    s->request_serial = serial;
    s->request_pts = pts;
    MS_TRACE(SUB_TARGET, serial, pts, s->local_count, s->track);
    WakeConditionVariable(&s->changed);
  } else MS_TRACE(SUB_TARGET_SKIPPED, serial, pts, s->local_count, s->done || s->stopped);
  ReleaseSRWLockExclusive(&s->lock);
}

static bool local_track(void* context, const struct matroska_codec_track* t) {
  const struct sub_survey* s = context;
  // Snapshot length taken under the survey lock. The corresponding
  // array entries are immutable. Never accept another track's styles.
  for (uint32_t i = 0; i < local_text.tracks; ++i) {
    if (t->number != s->numbers[i]) continue;
    return t->type == 17 && t->enabled && t->supported && !t->encoding_count &&
           !t->unsupported_encoding && sub_codec_from_matroska(t->codec_id) == s->codecs[i];
  }
  return false;
}

// A paused window can paint exactly once after the decoder wakes it.
// Make a verified draft eligible before the wake. Keep the queue lock
// and all allocation or disposal outside the playback mutex.
void sub_local_accept(void) {
  if (local_text.serial && local_text.verified_source && !local_text.published) {
    MS_TRACE(SUB_ACCEPT, local_text.serial, local_text.count, 0, 0);
    InterlockedExchange(&local_text.survey->accepted_ticket, local_text.ticket);
    InterlockedExchange(&local_text.survey->accepted_serial, (LONG)local_text.serial);
  }
}

void sub_local_publish(void) {
  local_text.published = true;
  if (!local_text.first) return;
  struct sub_survey* s = local_text.survey;
  struct sub_packet* discarded = NULL;
  if (TryAcquireSRWLockExclusive(&s->lock)) {
    while (local_text.first) {
      struct sub_packet* q = local_text.first;
      local_text.first = q->next;
      if (!s->stopped && !s->done && q->packet.offset > s->last_offset &&
          s->local_count < LOCAL_LIMIT) {
        q->next = NULL;
        if (s->last) s->last->next = q;
        else s->first = q;
        s->last = q;
        ++s->local_count;
      } else {
        q->next = discarded;
        discarded = q;
      }
    }
    WakeConditionVariable(&s->changed);
    ReleaseSRWLockExclusive(&s->lock);
  } else discarded = local_text.first;
  MS_TRACE(SUB_PUBLISH, local_text.serial, local_text.count, discarded != NULL, 0);
  local_text.first = local_text.last = NULL;
  local_text.count = 0;
  free_packets(discarded);
}

// A seek can spend much longer decoding inter pictures than it takes
// to rasterize a line already read at the restart. Lend one raster hint
// early. It cannot become visible until this particular restart succeeds,
// even if a different plan for the same seek serial subsequently succeeds.
static void lend_draft(struct sub_survey* s, const struct matroska_codec_packet* p) {
  if (!local_text.serial || local_text.published || local_text.drafted ||
      p->pts_ns > local_text.pts || (uint64_t)local_text.pts - (uint64_t)p->pts_ns >=
                                    (uint64_t)p->duration_ns) return;
  struct sub_packet* q = copy_packet(p, true);
  if (!q) return;
  q->draft_ticket = local_text.ticket;
  q->draft_serial = local_text.serial;
  if (TryAcquireSRWLockExclusive(&s->lock)) {
    if (!s->stopped && !s->done && p->offset > s->last_offset && s->local_count < LOCAL_LIMIT) {
      if (s->last) s->last->next = q;
      else s->first = q;
      s->last = q;
      ++s->local_count;
      local_text.drafted = true;
      WakeConditionVariable(&s->changed);
      q = NULL;
    }
    ReleaseSRWLockExclusive(&s->lock);
  }
  free(q);
}

static bool local_packet(void* context, const struct matroska_codec_packet* p) {
  struct sub_survey* s = context;
  if (p->track != local_text.track) return true;
  if (!p->has_pts || !p->data || !p->size || p->lace_count != 1 || p->offset > INT64_MAX)
    return false;
  if (p->size > LOCAL_PACKET || p->duration_ns <= 0 || local_text.count >= LOCAL_BATCH)
    return true;
  if (!TryAcquireSRWLockShared(&s->lock)) return true;
  bool done = s->stopped || s->done || s->local_count == LOCAL_LIMIT;
  bool useful = p->offset > s->last_offset;
  ReleaseSRWLockShared(&s->lock);
  if (done || !useful) return !done;
  MS_TRACE(SUB_LOCAL, local_text.serial, p->offset, p->pts_ns, p->duration_ns);
  struct sub_packet* q = copy_packet(p, true);
  if (!q) return false;
  lend_draft(s, p);
  if (local_text.last) local_text.last->next = q;
  else local_text.first = q;
  local_text.last = q;
  ++local_text.count;
  if (local_text.published) sub_local_publish();
  return true;
}

struct matroska_observer* sub_local_observer(FILE* input) {
  struct sub_survey* s = local_text.survey;
  if (!s) return NULL;
  free_packets(local_text.first);
  local_text.first = local_text.last = NULL;
  local_text.count = 0;
  local_text.published = false;
  local_text.drafted = false;
  local_text.verified_source = false;
  if (!TryAcquireSRWLockShared(&s->lock)) return NULL;
  // Only copy the selected track. PGS needs earlier display sets. Text
  // uses physical order or ASS ReadOrder, independent of observer order.
  LONG selected = InterlockedCompareExchange(&s->selected_slot, 0, 0);
  if (!selected && s->count == 1) selected = 1;
  local_text.tracks = s->count;
  bool ok = !s->stopped && !s->done && selected > 0 && (uint32_t)selected <= s->count &&
            s->codecs[selected - 1] != SUB_CODEC_PGS && s->local_count < LOCAL_LIMIT;
  local_text.track = ok ? s->numbers[selected - 1] : 0;
  struct video_file_stamp stamp = s->stamp;
  ReleaseSRWLockShared(&s->lock);
  if (!ok || !same_file(input, &stamp)) return NULL;
  local_text.ticket = InterlockedIncrement(&s->ticket);
  if (!local_text.ticket) return NULL;
  local_text.verified_source = true;
  local_text.observer = (struct matroska_observer){.source = input, .context = s,
                                                  .on_track = local_track, .on_packet = local_packet};
  return &local_text.observer;
}

static bool lend_packet(void* context, const struct matroska_codec_packet* p) {
  struct sub_survey* s = context;
  if (!p->has_pts || !p->data || !p->size || p->size > SCAN_CHUNK || p->lace_count != 1) {
    stop_survey(s);
    return false;
  }
  size_t bytes = sizeof(struct sub_packet) + (size_t)p->size;
  struct sub_packet* q = copy_packet(p, false);
  AcquireSRWLockExclusive(&s->lock);
  uint32_t i = 0;
  while (i < s->count && p->track != s->numbers[i]) ++i;
  bool ok = !s->stopped && q && i < s->count &&
            p->offset > s->last_offset && s->packets < SURVEY_PACKETS &&
            bytes <= SURVEY_BYTES - s->bytes;
  if (ok) {
    if (s->last) s->last->next = q;
    else s->first = q;
    s->last = q;
    s->bytes += bytes;
    s->last_offset = p->offset;
    ++s->packets;
  } else s->stopped = true;
  WakeConditionVariable(&s->changed);
  ReleaseSRWLockExclusive(&s->lock);
  if (!ok) free(q);
  MS_TRACE(SUB_LEND, p->offset, p->pts_ns, p->duration_ns, ok);
  return ok;
}

bool sub_survey_start(struct sub_survey* s, FILE* source, struct matroska_observer* observer) {
  struct video_file_stamp stamp;
  if (!s || !observer) return false;
  AcquireSRWLockShared(&s->lock);
  bool needed = !s->stopped && !s->done && !s->pin;
  ReleaseSRWLockShared(&s->lock);
  if (!needed || !file_stamp(source, &stamp) || !stamp.file) return false;
  HANDLE pin = ReOpenFile((HANDLE)_get_osfhandle(_fileno(source)), GENERIC_READ, FILE_SHARE_READ, 0);
  if (pin == INVALID_HANDLE_VALUE) return false;
  AcquireSRWLockExclusive(&s->lock);
  bool ok = !s->stopped && !s->done && !s->pin;
  if (ok) {
    s->stamp = stamp;
    s->pin = pin;
    *observer = (struct matroska_observer){.source = source, .context = s,
                                          .on_track = lend_track, .on_packet = lend_packet};
  }
  ReleaseSRWLockExclusive(&s->lock);
  if (!ok) CloseHandle(pin);
  return ok;
}

void sub_survey_finish(struct sub_survey* s, bool complete) {
  if (!s) return;
  MS_TRACE(SUB_SURVEY_END, complete, 0, 0, 0);
  AcquireSRWLockExclusive(&s->lock);
  s->done = true;
  s->complete = complete;
  WakeConditionVariable(&s->changed);
  ReleaseSRWLockExclusive(&s->lock);
  sub_survey_release(s);
}

// A pinned byte range identifies the text, but a different enclosing
// Cluster or BlockGroup can assign the same bytes a different interval.
// Retain the timing and physical identity, never the borrowed payload.
struct sub_packet_id {
  uint64_t track, offset, size, cluster, block;
  int64_t pts, duration;
};

static struct sub_packet_id packet_id(const struct matroska_codec_packet* p) {
  return (struct sub_packet_id){p->track, p->offset, p->size, p->cluster_offset, p->block_offset,
                                p->pts_ns, p->duration_ns};
}

static bool confirms_packet(const struct sub_packet_id* id, const struct matroska_codec_packet* p) {
  return p->has_pts && p->data && p->lace_count == 1 && !p->lace_index &&
         p->track == id->track && p->offset == id->offset && p->size == id->size &&
         p->cluster_offset == id->cluster && p->block_offset == id->block &&
         p->pts_ns == id->pts && p->duration_ns == id->duration;
}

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
  int64_t serial_order[MAX_SUB_TRACKS];
  uint32_t track_count;
  bool tracks_known;
  bool watch_tracks;
  const struct sub_track* watch_track;
  int64_t watch_pts;
  struct sub_event* draft;
  struct sub_packet_id draft_id, tentative[LOCAL_LIMIT];
  uint32_t tentative_count;
  unsigned draft_serial;
  LONG draft_ticket;
  bool draft_hinted;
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
  struct sub_survey* survey;
  bool survey_audio, survey_video;
  uint64_t attachment_offsets[MAX_FONTS];
  uint64_t* seen;
  size_t seen_count;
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

void sub_index_watch(struct sub_index* index, const struct sub_track* track, int64_t pts, bool paused) {
  if (index->survey && index->tracks_known) {
    LONG selected = -1;
    for (uint32_t i = 0; track && i < index->track_count; ++i) {
      if (index->tracks[i] == track) { selected = (LONG)i + 1; break; }
    }
    InterlockedExchange(&index->survey->selected_slot, selected);
  }
  index->watch_tracks = paused && !index->tracks_known;
  index->watch_track = paused ? track : NULL;
  index->watch_pts = pts;
}

// Coalesce arrivals until the next paint. Consume under the index lock,
// invalidate outside it. A paint may rearm for the very same PTS because
// a later packet can still overlap an already visible event.
static bool consume_watch(struct sub_index* index) {
  index->watch_tracks = false;
  index->watch_track = NULL;
  return index->window && !index->cancel;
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

static bool read_bytes(const struct sub_index* index, FILE* file, uint8_t* data, size_t size) {
  while (size && !index->cancel) {
    size_t n = size > (1u << 20) ? (1u << 20) : size;
    if (fread(data, 1, n, file) != n) return false;
    data += n;
    size -= n;
  }
  return !size && !index->cancel;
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
    MS_TRACE(SUB_TRACK, index->source, i, track->track_number, track->codec);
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
    MS_TRACE(SUB_SIDECAR_LOOKUP, k, 0, 0, 0);
    FILE* file = open_read(candidate);
    MS_TRACE(SUB_SIDECAR_OPEN, k, file != NULL, 0, 0);
    if (!file) continue;
    uint8_t* data = NULL;
    long long size = -1;
    if (!_fseeki64(file, 0, SEEK_END)) size = _ftelli64(file);
    if (size > 0 && size <= MAX_SIDECAR_BYTES && !_fseeki64(file, 0, SEEK_SET)) {
      data = malloc((size_t)size);
      if (data && !read_bytes(index, file, data, (size_t)size)) {
        free(data);
        data = NULL;
      }
    }
    fclose(file);
    if (!data) continue;
    struct sub_track* track = sub_track_parse_file_cancellable(kinds[k].codec, data, (size_t)size,
                                                               &index->cancel);
    MS_TRACE(SUB_SIDECAR_PARSE, k, size, track != NULL, track ? track->event_count : 0);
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
  if ((t->codec == MATROSKA_AAC || t->codec == MATROSKA_AC3) && t->supported)
    index->survey_audio = true;
  if ((t->codec == MATROSKA_AVC || t->codec == MATROSKA_HEVC) && t->supported &&
      !t->codec_delay_ns && !t->rescaled_time) index->survey_video = true;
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

// An unlaced Matroska text Block's byte offset is a strictly monotonic
// arrival number even when the foreground decoder lends it out of order.
// ASS has its own ReadOrder and only uses the offset to break ties.
static void text_identity(const struct sub_track* track, const struct matroska_codec_packet* packet,
                          struct sub_event* ev) {
  if (track->codec == SUB_CODEC_PGS) return;
  ev->source_offset = packet->offset;
  if (track->codec != SUB_CODEC_ASS && packet->offset && packet->offset <= INT64_MAX)
    ev->read_order = (int64_t)packet->offset;
}

static bool consume_block(void* context, const struct matroska_codec_packet* packet, bool local) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  if (!packet->data || !packet->has_pts) return true;
  MS_TRACE(SUB_PACKET, packet->track, packet->offset, packet->pts_ns, packet->duration_ns);
  if (MOONSHOT_STAGE_ENABLED() || ms_trace_enabled()) {
    ++index->scanned_packets;
    if (index->scanned_packets == 1 || !(index->scanned_packets % 256))
      MOONSHOT_STAGE(103, index->source, index->scanned_packets, packet->pts_ns,
                     packet->offset, SIZE_MAX - index->read_remaining);
  }
  // This thread owns the decoders and has finished appending tracks.
  // Readers only examine immutable labels and published events. Keep
  // inflation, text parsing and PGS pixel conversion off the paint lock.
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
  if (!track) return true;
  bool failed = false;
  if (index->has_decoder[slot]) {
    // Header stripping and zlib (Wuffs std/zlib) through the shared decoder.
    struct matroska_frame_decoder* decoder = &index->decoders[slot];
    if (index->roster) {
      // Borrow immutable configuration only. A large compressed frame
      // cannot leave scratch buffers resident in every sibling track.
      scratch = *decoder;
      decoder = &scratch;
    }
    failed = matroska_frame_decode(decoder, packet->data, (size_t)packet->size, &data, &size) != NULL;
  }
  struct sub_pending_block block = {0};
  if (!failed)
    sub_track_prepare_block(track, data, size, packet->pts_ns, packet->duration_ns, &block);
  text_identity(track, packet, &block.event);
  if (!local && !failed && (track->codec == SUB_CODEC_SRT || track->codec == SUB_CODEC_WEBVTT))
    block.event.read_order = ++index->serial_order[slot];
  if (index->roster) {
    scratch.strip = NULL;
    matroska_frame_decoder_free(&scratch);
    // Linked tracks stay private until the entire scan succeeds.
    if (!sub_track_commit_block(track, &block)) index->discard = true;
    return !index->discard;
  }
  indexer_lock(index);
  const struct sub_event* ev = &block.event;
  const int64_t pts = index->watch_pts;
  bool affects = ev->run_count && ev->start_ns <= pts && pts < ev->end_ns;
  sub_track_commit_block(track, &block);
  // PGS display sets are initially open-ended. Don't repeatedly repaint
  // old bitmaps en route to a late seek. Wake on a confirmed interval
  // containing the target, an explicit clear, or the final EOF paint.
  if (block.replace_pgs && block.previous_start_ns <= pts && pts != INT64_MAX)
    affects = ev->start_ns > pts || !ev->bitmap_count;
  bool repaint = affects && track == index->watch_track && consume_watch(index);
  indexer_unlock(index);
  MS_TRACE(SUB_PACKET_END, packet->offset, size, failed, repaint);
  if (repaint) InvalidateRect(index->window, NULL, FALSE);
  return !index->cancel;
}

static bool on_block(void* context, const struct matroska_codec_packet* packet) {
  return consume_block(context, packet, false);
}

static bool on_attachment(void* context, const struct matroska_attachment* a) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  if (!a->font || !a->data_size || a->data_size > MAX_FONT_BYTES || !index->side) return true;
  // A fallback after the early attachment survey can visit the same blob.
  for (uint32_t i = 0; i < index->font_count; ++i)
    if (a->data_offset && index->attachment_offsets[i] == a->data_offset) return true;
  indexer_lock(index);
  bool room = index->font_count < MAX_FONTS && a->data_size <= index->font_limit - index->font_total;
  indexer_unlock(index);
  if (!room) return true;
  void* data = malloc((size_t)a->data_size);
  if (!data) return true;
  LARGE_INTEGER began = {0};
  if (MOONSHOT_STAGE_ENABLED()) QueryPerformanceCounter(&began);
  if (a->data_offset > INT64_MAX || _fseeki64(index->side, (long long)a->data_offset, SEEK_SET) ||
      !read_bytes(index, index->side, data, (size_t)a->data_size)) {
    free(data);
    return true;
  }
  indexer_lock(index);
  index->attachment_offsets[index->font_count] = a->data_offset;
  index->fonts[index->font_count++] = (struct sub_font){data, (size_t)a->data_size};
  index->font_total += (size_t)a->data_size;
  bool repaint = index->watch_track && consume_watch(index);
  indexer_unlock(index);
  if (repaint) InvalidateRect(index->window, NULL, FALSE);
  if (MOONSHOT_STAGE_ENABLED()) {
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    MOONSHOT_STAGE(106, index->source, index->font_count, a->data_size,
                   index->font_total, end.QuadPart - began.QuadPart);
  }
  return true;
}

// The parser owns the draft until a matching video landing. These two
// operations share the index lock with the consumer of the serial queue.
static void discard_draft(struct sub_index* index) {
  sub_event_free(index->draft);
  index->draft = NULL;
}

static struct sub_track* text_track(const struct sub_index* index, uint64_t number) {
  for (uint32_t i = 0; i < index->track_count; ++i) {
    struct sub_track* t = index->tracks[i];
    if (t->track_number == number && t->codec != SUB_CODEC_PGS) return t;
  }
  return NULL;
}

const struct sub_event* sub_index_seek_draft(struct sub_index* index, const struct sub_track* track,
                                             unsigned serial, bool pending, int64_t pts) {
  struct sub_event* e = index->draft;
  if (!e || !track || serial != index->draft_serial || track->track_number != index->draft_id.track)
    return NULL;
  struct sub_track* owner = text_track(index, index->draft_id.track);
  if (owner != track) return NULL;
  if (pending) {
    if (index->draft_hinted) return NULL;
    index->draft_hinted = true;
    MS_TRACE(SUB_DRAFT_HINT, serial, pts, e->start_ns, e->end_ns);
    return e;
  }
  if ((unsigned)InterlockedCompareExchange(&index->survey->accepted_serial, 0, 0) != serial)
    return NULL;
  if (index->draft_ticket &&
      InterlockedCompareExchange(&index->survey->accepted_ticket, 0, 0) != index->draft_ticket)
    return NULL;
  // An earlier seek can have published a later caption already. Permit
  // insertion into the bounded tail, with no allocation on the paint thread.
  // The last event outside that tail must sort before the draft even on
  // ReadOrder ties. The serial reader handles deeper disorder or a full array.
  uint32_t n = track->event_count;
  bool near_tail = n <= LOCAL_LIMIT || track->events[n - LOCAL_LIMIT - 1].start_ns < e->start_ns;
  if (e->start_ns <= pts && pts < e->end_ns && track->event_count < track->event_capacity &&
      near_tail && index->tentative_count < LOCAL_LIMIT) {
    struct sub_pending_block b = {.event = *e, .ok = true};
    if (sub_track_commit_block(owner, &b)) {
      index->tentative[index->tentative_count++] = index->draft_id;
      MS_TRACE(SUB_DRAFT_COMMIT, serial, pts, index->draft_id.offset, index->tentative_count);
    }
    free(e);
    index->draft = NULL;
  } else {
    MS_TRACE(SUB_DRAFT_DISCARD, serial, pts, e->start_ns, e->end_ns);
    discard_draft(index);
  }
  return NULL;
}

// Restore the exact ordinal from a serial parse. Among equal starts,
// earlier physical packets are already confirmed and have smaller
// ordinals. Later drafts still have offsets larger than this ordinal,
// so the replacement cannot change the event order or time summary.
static bool confirm_order(struct sub_index* index, const struct matroska_codec_packet* p) {
  for (uint32_t slot = 0; slot < index->track_count; ++slot) {
    struct sub_track* t = index->tracks[slot];
    if (t->track_number != p->track) continue;
    if (t->codec == SUB_CODEC_ASS) return true;
    uint32_t lo = 0, hi = t->event_count;
    while (lo < hi) {
      uint32_t i = lo + (hi - lo) / 2;
      struct sub_event* ev = &t->events[i];
      if (ev->start_ns == p->pts_ns && ev->source_offset == p->offset) {
        ev->read_order = ++index->serial_order[slot];
        return true;
      }
      if (ev->start_ns < p->pts_ns ||
          (ev->start_ns == p->pts_ns && ev->source_offset < p->offset)) lo = i + 1;
      else hi = i;
    }
    return false;
  }
  return false;
}

// At most LOCAL_LIMIT extra packets over the entire index lifetime.
// A duplicate local packet proves nothing. Only a matching serial
// packet can confirm an event. Retract a contradicted event before
// passing the serial packet to the normal parser, even on fallback.
static bool tentative_packet(struct sub_index* index, const struct matroska_codec_packet* p, bool local) {
  EnterCriticalSection(&index->lock);
  if (index->draft && index->draft->source_offset == p->offset) discard_draft(index);
  for (uint32_t i = 0; i < index->tentative_count; i++) {
    if (index->tentative[i].offset != p->offset) continue;
    bool keep = local || (confirms_packet(&index->tentative[i], p) && confirm_order(index, p));
    uint64_t owner = index->tentative[i].track;
    if (!local) index->tentative[i] = index->tentative[--index->tentative_count];
    if (!keep) sub_track_retract_text(text_track(index, owner), &p->offset, 1);
    LeaveCriticalSection(&index->lock);
    MS_TRACE(SUB_TENTATIVE, p->offset, p->pts_ns, local, keep);
    if (!keep && index->window && !index->cancel) InvalidateRect(index->window, NULL, FALSE);
    return keep;
  }
  if (local) index->tentative[index->tentative_count++] = packet_id(p);
  LeaveCriticalSection(&index->lock);
  return false;
}

// On the shared indexer's pinned handle, find an advertised subtitle
// interval spanning the target. Reparse from the actual Cluster header
// (never a raw byte search or a CueRelativePosition shortcut). Both passes
// use the Wuffs EBML reader with recovery disabled and one shared I/O cap.
enum { PROBE_BYTES = 2 << 20, PROBE_STEPS = 16384, PROBE_REQUESTS = 8 };
struct text_probe {
  struct sub_survey* survey;
  unsigned serial, steps;
  uint64_t pts;
  struct matroska_cue cue;
  struct sub_packet* match;
};

static bool probe_live(void* context) {
  struct text_probe* q = context;
  struct sub_survey* s = q->survey;
  // The reader checks both refills and element boundaries, including
  // nested metadata. Sample cancellation without contending per element.
  if (++q->steps > PROBE_STEPS) return false;
  if ((q->steps & 63) != 1) return true;
  AcquireSRWLockShared(&s->lock);
  bool live = !s->stopped && !s->done && s->request_serial == q->serial;
  ReleaseSRWLockShared(&s->lock);
  return live;
}

static bool probe_track(void* context, const struct matroska_codec_track* t) {
  const struct text_probe* q = context;
  return t->number == q->survey->track && t->type == 17 && t->enabled && t->supported &&
         !t->encoding_count && !t->unsupported_encoding && !t->codec_delay_ns &&
         !t->rescaled_time && sub_codec_from_matroska(t->codec_id) == SUB_CODEC_ASS;
}

static bool probe_cue(void* context, const struct matroska_cue* cue) {
  struct text_probe* q = context;
  if (cue->track == q->survey->track && cue->time_ns <= q->pts &&
      q->pts - cue->time_ns < cue->duration_ns && cue->time_ns >= q->cue.time_ns)
    q->cue = *cue;
  return true;
}

static bool probe_packet(void* context, const struct matroska_codec_packet* p) {
  struct text_probe* q = context;
  if (p->cluster_offset != q->cue.cluster_offset || p->track != q->cue.track) return false;
  if (!p->has_pts || p->pts_ns != (int64_t)q->cue.time_ns ||
      p->duration_ns != (int64_t)q->cue.duration_ns) return true;
  if (p->data && p->size && p->size <= LOCAL_PACKET && p->lace_count == 1)
    q->match = copy_packet(p, true);
  return false;  // stop immediately after the complete, matching BlockGroup
}

static void stage_text(struct sub_index* index, const struct matroska_codec_packet* p,
                       unsigned serial, LONG ticket, size_t bytes, unsigned steps) {
  struct sub_track* track = text_track(index, p->track);
  if (!track || index->cancel) return;
  struct sub_event* draft = malloc(sizeof *draft);
  if (!draft) return;
  struct sub_pending_block block;
  sub_track_prepare_block(track, p->data, (size_t)p->size, p->pts_ns, p->duration_ns, &block);
  *draft = block.event;
  text_identity(track, p, draft);
  if (!block.ok || !draft->run_count) { sub_event_free(draft); return; }
  indexer_lock(index);
  for (uint32_t i = 0; i < index->tentative_count; i++) {
    if (index->tentative[i].offset != p->offset) continue;
    indexer_unlock(index);
    sub_event_free(draft);
    return;
  }
  discard_draft(index);
  index->draft = draft;
  index->draft_id = packet_id(p);
  index->draft_serial = serial;
  index->draft_ticket = ticket;
  index->draft_hinted = false;
  indexer_unlock(index);
  MOONSHOT_STAGE(117, serial, p->pts_ns, p->duration_ns, bytes, steps);
  MS_TRACE(SUB_DRAFT, serial, p->offset, p->pts_ns, p->duration_ns);
  if (index->window && !index->cancel) InvalidateRect(index->window, NULL, FALSE);
}

static void probe_text(struct sub_index* index, FILE* file, unsigned serial, int64_t pts) {
  struct sub_survey* s = index->survey;
  struct text_probe q = {.survey = s, .serial = serial, .pts = (uint64_t)pts};
  size_t remaining = PROBE_BYTES;
  struct matroska_scan_options scan = {
      .chunk_size = SCAN_CHUNK, .only_track = s->track, .subtitles = true,
      .strict = true, .metadata_only = true, .on_cue = probe_cue,
      .cancel = &index->cancel, .read_budget = &remaining, .read_live = probe_live, .read_context = &q};
  if (fseek(file, 0, SEEK_SET) ||
      !matroska_scan_with_options(file, &scan, &q, probe_track, NULL) ||
      !q.cue.cluster_offset || fseek(file, 0, SEEK_SET)) return;
  scan.metadata_only = false;
  scan.on_cue = NULL;
  scan.start_cluster_offset = q.cue.cluster_offset;
  MS_TRACE(SUB_PROBE_CLUSTER, serial, pts, q.cue.cluster_offset, remaining);
  scan.sparse_blocks = scan.read_payloads = true;
  scan.max_packets = LOCAL_BATCH;
  matroska_scan_with_options(file, &scan, &q, probe_track, probe_packet);
  if (!q.match) return;
  const struct matroska_codec_packet* p = &q.match->packet;
  AcquireSRWLockExclusive(&s->lock);
  bool active = !s->stopped && !s->done && s->request_serial == serial &&
                p->offset > s->last_offset && s->local_count < LOCAL_LIMIT;
  if (active) ++s->local_count;  // Reserve before publication, including discarded drafts.
  ReleaseSRWLockExclusive(&s->lock);
  if (active && same_file(file, &s->stamp))
    stage_text(index, p, serial, 0, PROBE_BYTES - remaining, q.steps);
  free(q.match);
}

// On a partial transfer the ordinary parser rechecks the structure. Skip
// only packets actually delivered, never a timestamp range or a Cluster.
static bool resume_block(void* context, const struct matroska_codec_packet* p) {
  struct sub_index* index = context;
  if (index->cancel) return false;
  size_t lo = 0, hi = index->seen_count;
  while (lo < hi) {
    size_t i = lo + (hi - lo) / 2;
    if (index->seen[i] == p->offset) return true;
    if (index->seen[i] < p->offset) lo = i + 1;
    else hi = i;
  }
  return tentative_packet(index, p, false) || on_block(context, p);
}

static bool shared_blocks(struct sub_index* index, FILE* file,
                          const struct matroska_scan_options* blocks) {
  struct sub_survey* s = index->survey;
  if (!s || !index->survey_audio || !index->side || !index->pending_count ||
      !index->enabled_subtitles || index->unsupported || index->track_count < index->pending_count)
    return false;
  const struct sub_track* track = index->tracks[0];
  // Both independent declarations must match in full. The 250 ms budget
  // covers worker startup only. Once the count pass takes responsibility
  // it will signal tracks or decline the loan, even on cancellation. It
  // never waits for this thread. Don't race its metadata I/O on slow media.
  AcquireSRWLockExclusive(&s->lock);
  if (index->survey_video && !s->stopped && !s->done && s->count < index->pending_count) {
    MS_TRACE(SUB_RENDEZVOUS, index->source, SURVEY_START_MS, track->track_number, index->pending_count);
    ULONGLONG until = GetTickCount64() + SURVEY_START_MS;
    while (!s->stopped && !s->done && s->count < index->pending_count) {
      ULONGLONG now = GetTickCount64();
      if (!s->claimed && now >= until) break;
      DWORD remaining = s->claimed ? INFINITE : (DWORD)(until - now);
      if (!SleepConditionVariableSRW(&s->changed, &s->lock, remaining, 0) &&
          GetLastError() != ERROR_TIMEOUT) break;
    }
  }
  bool joined = !s->stopped && s->count == index->pending_count;
  for (uint32_t i = 0; joined && i < s->count; ++i) {
    joined = s->numbers[i] == index->tracks[i]->track_number && s->codecs[i] == index->tracks[i]->codec;
  }
  if (joined && s->count == 1 && track->codec == SUB_CODEC_ASS) {
    s->track = track->track_number;
    s->codec = track->codec;
  }
  if (joined && index->default_track >= 0)
    InterlockedCompareExchange(&s->selected_slot, index->default_track + 1, 0);
  struct video_file_stamp stamp = s->stamp;
  ReleaseSRWLockExclusive(&s->lock);
  MS_TRACE(SUB_RENDEZVOUS_END, index->source, joined, track->track_number, 0);
  if (!joined || !same_file(file, &stamp) || !same_file(index->side, &stamp)) return false;

  // The shared scan lends only selected Blocks. Keep font delivery on
  // this thread and use the exact same attachment rules as a full scan.
  struct matroska_scan_options headers = *blocks;
  headers.metadata_only = true;
  if (!matroska_scan_with_options(file, &headers, index, ignore_track, NULL)) return false;
  size_t capacity = 0;
  unsigned serial = 0, probes = 0;
  for (;;) {
    AcquireSRWLockExclusive(&s->lock);
    while (!s->first && !s->done && !s->stopped && serial == s->request_serial) {
      MS_TRACE(SUB_WAIT, serial, s->packets, s->local_count, 0);
      SleepConditionVariableSRW(&s->changed, &s->lock, INFINITE, 0);
      MS_TRACE(SUB_WAKE, serial, s->request_serial, s->done, s->stopped);
    }
    if (!s->stopped && !s->done && serial != s->request_serial) {
      serial = s->request_serial;
      int64_t pts = s->request_pts;
      ReleaseSRWLockExclusive(&s->lock);
      indexer_lock(index);
      discard_draft(index);
      indexer_unlock(index);
      MS_TRACE(SUB_PROBE, serial, pts, probes, PROBE_REQUESTS);
      if (probes++ < PROBE_REQUESTS) probe_text(index, file, serial, pts);
      MS_TRACE(SUB_PROBE_END, serial, pts, probes, 0);
      continue;
    }
    struct sub_packet* q = s->first;
    if (q) {
      s->first = q->next;
      if (!s->first) s->last = NULL;
      if (!q->local) s->bytes -= sizeof *q + (size_t)q->packet.size;
    }
    bool complete = s->done && s->complete && !s->stopped;
    ReleaseSRWLockExclusive(&s->lock);
    if (!q) return complete;
    if (q->draft_ticket) {
      stage_text(index, &q->packet, q->draft_serial, q->draft_ticket, 0, 0);
      free(q);
      continue;
    }
    if (q->local) {
      bool ok = true;
      if (!tentative_packet(index, &q->packet, true)) {
        ok = consume_block(index, &q->packet, true);
        MOONSHOT_STAGE(115, index->source, q->packet.track, q->packet.pts_ns,
                       q->packet.offset, q->packet.duration_ns);
      }
      free(q);
      if (!ok) return false;
      continue;
    }
    if (index->seen_count == capacity) {
      capacity = capacity ? 2 * capacity : 256;
      uint64_t* seen = realloc(index->seen, capacity * sizeof *seen);
      if (!seen) { free(q); return false; }
      index->seen = seen;
    }
    bool ok = tentative_packet(index, &q->packet, false) || on_block(index, &q->packet);
    index->seen[index->seen_count++] = q->packet.offset;
    free(q);
    if (!ok) return false;
  }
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
  MS_TRACE(SUB_MKV, index->source, index->roster != NULL, 0, 0);
  const struct matroska_scan_options survey = {
      .read_budget = count,
      .chunk_size = SCAN_CHUNK, .metadata_only = true, .survey = true, .subtitles = true,
      .map_ac3 = true,
      .allow_header_stripping = true, .allow_zlib = true, .cancel = &index->cancel};
  if (!matroska_scan_with_options(file, &survey, index, survey_track, NULL) && index->roster)
    index->discard = true;
  MOONSHOT_STAGE(101, index->source, index->pending_count, SIZE_MAX - index->read_remaining,
                 index->unsupported, index->cancel);
  MS_TRACE(SUB_METADATA, index->source, index->pending_count, index->unsupported, index->cancel);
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
                  !read_bytes(index, file, private_data, (size_t)p->private_size))) {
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
    bool repaint = index->watch_tracks && created && consume_watch(index);
    indexer_unlock(index);
    if (repaint) InvalidateRect(index->window, NULL, FALSE);
  }
  if (created && !index->cancel && !index->discard && !fseek(file, 0, SEEK_SET)) {
    // Scan the blocks once. Large unmapped payloads can be skipped by seeking.
    index->read_remaining = SIZE_MAX;
    MOONSHOT_STAGE(102, index->source, created, index->track_count, index->font_count, index->font_total);
    MS_TRACE(SUB_SCAN, index->source, created, index->track_count, index->font_count);
    index->side = open_segment(index);
    const struct matroska_scan_options blocks = {
        .read_budget = count, .chunk_size = SCAN_CHUNK, .codec_mask = UINT32_C(1) << MATROSKA_SUBTITLE,
        // Match the survey's fallback when every subtitle track is disabled.
        .map_disabled = !index->enabled_subtitles,
        // Keep the 64 KiB skip threshold. Shrink refills only when the
        // gaps between large ignored blocks have proved small.
        .sparse_blocks = true, .read_payloads = true, .subtitles = true,
        .allow_header_stripping = true, .allow_zlib = true,
        .on_attachment = on_attachment, .cancel = &index->cancel};
    bool ok = shared_blocks(index, file, &blocks);
    if (index->survey) {
      stop_survey(index->survey);
      indexer_lock(index);
      discard_draft(index);
      indexer_unlock(index);
      MOONSHOT_STAGE(114, index->source, index->tracks[0]->track_number,
                     index->seen_count, ok, index->cancel);
    }
    MS_TRACE(SUB_SHARED_END, index->source, ok, index->seen_count, index->tentative_count);
    if (!ok && !index->cancel && !fseek(file, 0, SEEK_SET))
      ok = matroska_scan_with_options(file, &blocks, index, ignore_track,
                                      (index->seen_count || index->tentative_count) ? resume_block : on_block);
    if (index->tentative_count && !index->cancel) {
      uint64_t offsets[LOCAL_LIMIT];
      for (uint32_t i = 0; i < index->tentative_count; ++i) offsets[i] = index->tentative[i].offset;
      indexer_lock(index);
      for (uint32_t i = 0; i < index->pending_count; ++i)
        sub_track_retract_text(index->tracks[i], offsets, index->tentative_count);
      indexer_unlock(index);
      MOONSHOT_STAGE(116, index->source, index->tentative_count, ok, 0, 0);
    }
    free(index->seen);
    index->seen = NULL;
    index->seen_count = 0;
    MOONSHOT_STAGE(104, index->source, index->scanned_packets, SIZE_MAX - index->read_remaining,
                   ok, index->cancel);
    MS_TRACE(SUB_SCAN_END, index->source, index->scanned_packets, ok, index->cancel);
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
  MS_TRACE(SUB_OPEN, index->source, index->survey != NULL, index->roster != NULL, 0);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  index_matroska(index);
  if (index->survey) {
    struct sub_survey* s = index->survey;
    AcquireSRWLockExclusive(&s->lock);
    s->stopped = true;
    struct sub_packet* packets = s->first;
    HANDLE pin = s->pin;
    s->first = s->last = NULL;
    s->pin = NULL;
    ReleaseSRWLockExclusive(&s->lock);
    // Release on this worker even if the viewer stays open for hours.
    free_packets(packets);
    if (pin) CloseHandle(pin);
  }
  // Sibling tracks and font bytes remain private until the complete scan
  // succeeds. No renderer job can hold a pointer to a discarded index.
  if (index->roster) {
    for (uint32_t i = 0; i < index->track_count && !index->discard && !index->cancel; ++i)
      sub_track_finish(index->tracks[i]);
    if (index->discard || index->cancel) release_contents(index);
  }
  indexer_lock(index);
  if (!index->tracks_known) {
    indexer_unlock(index);
    load_sidecars(index);  // not Matroska (or unreadable): sidecars alone
    indexer_lock(index);
    choose_default(index);
    index->tracks_known = true;
  }
  for (uint32_t i = 0; i < index->track_count; ++i) {
    if (!index->tracks[i]->complete) sub_track_finish(index->tracks[i]);
  }
  bool any = index->track_count != 0;
  indexer_unlock(index);
  if (MOONSHOT_STAGE_ENABLED() || ms_trace_enabled()) {
    uint64_t events = 0;
    for (uint32_t i = 0; i < index->track_count; ++i) events += index->tracks[i]->event_count;
    MOONSHOT_STAGE(105, index->source, index->track_count, events, index->font_count, index->font_total);
    MS_TRACE(SUB_END, index->source, index->track_count, events, index->cancel);
  }
  if (any && index->window && !index->cancel) InvalidateRect(index->window, NULL, FALSE);
  return 0;
}

static struct sub_index* open_index(const wchar_t* path, struct matroska_roster* roster,
                                    size_t source, void* window, size_t linked_storage,
                                    struct sub_survey* survey) {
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
  index->survey = sub_survey_retain(survey);
  index->thread = (HANDLE)_beginthreadex(NULL, 0, index_thread, index, 0, NULL);
  if (!index->thread) {
    sub_survey_release(index->survey);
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
  return open_index(path, NULL, 0, window, 0, NULL);
}

struct sub_index* sub_index_open_linked(struct matroska_roster* roster, size_t source, void* window) {
  if (!source || source >= matroska_roster_count(roster)) return NULL;
  return open_index(NULL, roster, source, window, MAX_LINKED_STORAGE, NULL);
}

void sub_index_cancel(struct sub_index* index) {
  if (index) {
    InterlockedExchange(&index->cancel, 1);
    stop_survey(index->survey);
  }
}

void sub_index_close(struct sub_index* index) {
  if (!index) return;
  sub_index_cancel(index);
  MS_TRACE(SUB_JOIN, index->source, 0, 0, 0);
  WaitForSingleObject(index->thread, INFINITE);
  MS_TRACE(SUB_JOIN_END, index->source, 0, 0, 0);
  CloseHandle(index->thread);
  sub_survey_release(index->survey);
  release_contents(index);
  DeleteCriticalSection(&index->lock);
  matroska_roster_release(index->roster);
  free(index->block);
  free(index->path);
  free(index);
}

void sub_index_lock(struct sub_index* index) {
  MS_TRACE(SUB_LOCK, index->source, 0, 0, 0);
  EnterCriticalSection(&index->lock);
  MS_TRACE(SUB_LOCKED, index->source, 0, 0, 0);
}
bool sub_index_try_lock(struct sub_index* index) {
  bool ok = TryEnterCriticalSection(&index->lock) != 0;
  if (!ok) MS_TRACE(SUB_LOCK_BUSY, index->source, 0, 0, 0);
  return ok;
}
bool sub_index_pgs_pending(const struct sub_track* track, int64_t pts, int64_t landing) {
  if (!track || track->codec != SUB_CODEC_PGS || track->complete || landing == INT64_MIN) return false;
  uint32_t active = sub_track_previous_active(track, pts, sub_track_after(track, pts));
  if (!active) return false;
  const struct sub_event* e = &track->events[active - 1];
  // An exact onset, ordinary playback and later onsets stay immediate.
  // A following set (even a clear) or EOF confirms the entire interval.
  return e->end_ns == INT64_MAX && e->start_ns < landing && e->start_ns < pts;
}
void sub_index_unlock(struct sub_index* index) {
  MS_TRACE(SUB_UNLOCK, index->source, 0, 0, 0);
  LeaveCriticalSection(&index->lock);
}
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
  sub_sources_open_survey(sources, path, window, NULL);
}

void sub_sources_open_survey(struct sub_sources* sources, const wchar_t* path, void* window,
                             struct sub_survey* survey) {
  memset(sources, 0, sizeof *sources);
  sources->window = window;
  if (path && *path) sources->indexes[0] = open_index(path, NULL, 0, window, 0, survey);
  if (!sources->indexes[0]) stop_survey(survey);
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
