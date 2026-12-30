#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif
#include "matroska_avc_aac.h"
#include "matroska_content.h"
#include "matroska_classic.h"

#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#endif
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/types.h>
#endif

#ifdef _WIN32
#define file_tell _ftelli64
#define file_seek _fseeki64
typedef int64_t file_offset_t;
#else
#define file_tell ftello
#define file_seek fseeko
typedef off_t file_offset_t;
#endif

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#ifdef WUFFS_VP9_VIEWER
// The viewer's video units already link the base and EBML implementations.
#define WUFFS_NONMONOLITHIC
#else
#define WUFFS_CONFIG__MODULE__BASE__CORE
#define WUFFS_CONFIG__MODULE__EBML
#endif
#include "wuffs-ebml.c"
#define EBML_STREAM_TOOL_NAME "matroskaextract"
// On a slow joint HEVC and AC-3 survey the playback decoders can request
// the same bytes via independent handles, after the drive has already
// moved on. Share only full, synchronous 64 KiB reads while that survey
// is active. The handles, budgets and parser cursors stay independent.
// As with the indexes, the input must remain immutable.
#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
#include "../vp9/viewer/video-file.h"
#define EBML_INTERLEAVED
enum {
  INTERLEAVE_PAGE = 4096,
  INTERLEAVE_BYTES = 8 * 1024 * 1024,
  INTERLEAVE_READ = 65536,
  INTERLEAVE_PAGES = INTERLEAVE_BYTES / INTERLEAVE_PAGE
};

struct interleave_span {
  uint64_t page;
  uint16_t lo, hi;
};

// File IDs alone cannot distinguish alternate streams. Decline ambiguous
// or unavailable names and aliases. No file operation runs under the lock.
union interleave_path {
  FILE_NAME_INFO info;
  WCHAR units[2048];
};

struct interleave_cache {
  union interleave_path path;
  struct video_file_stamp stamp;
  struct interleave_span pages[INTERLEAVE_PAGES];
  uint8_t bytes[INTERLEAVE_BYTES];
};

// Stream tickets never retain pointers. Even a failed reopen and another
// survey of the same file require a fresh binding.
struct interleave_ticket {
  LONG64 epoch;
  bool allowed;
};

static SRWLOCK interleave_lock = SRWLOCK_INIT;
static volatile LONG64 interleave_epoch;
static struct interleave_cache* interleave_active;

static bool interleave_name(FILE* source, union interleave_path* path) {
  HANDLE h = (HANDLE)_get_osfhandle(_fileno(source));
  if (!GetFileInformationByHandleEx(h, FileNameInfo, path, sizeof(*path))) return false;
  ULONG length = path->info.FileNameLength;
  size_t base = offsetof(FILE_NAME_INFO, FileName);
  if (!length || length % sizeof(WCHAR) || length > sizeof(*path) - base) return false;
  for (size_t i = base / sizeof(WCHAR); i < (base + length) / sizeof(WCHAR); ++i) {
    if (!path->units[i] || path->units[i] == L':') return false;
  }
  return true;
}

static LONG64 interleave_begin(FILE* source) {
  struct video_file_stamp stamp;
  if (!file_stamp(source, &stamp) || !stamp.file || stamp.size < INTERLEAVE_BYTES ||
      stamp.size > INT64_MAX || (InterlockedCompareExchange64(&interleave_epoch, 0, 0) & 1))
    return 0;
  struct interleave_cache* p = calloc(1, sizeof(*p));
  if (!p) return 0;
  if (!interleave_name(source, &p->path)) {
    free(p);
    return 0;
  }
  p->stamp = stamp;
  LONG64 grant = 0;
  AcquireSRWLockExclusive(&interleave_lock);
  if (!interleave_active && interleave_epoch < INT64_MAX - 2) {
    interleave_active = p;
    grant = InterlockedIncrement64(&interleave_epoch);
  }
  ReleaseSRWLockExclusive(&interleave_lock);
  if (!grant) free(p);
  return grant;
}

static void interleave_end(LONG64 grant) {
  if (!grant) return;
  struct interleave_cache* p = NULL;
  AcquireSRWLockExclusive(&interleave_lock);
  if (grant == interleave_epoch) {
    p = interleave_active;
    interleave_active = NULL;
    InterlockedIncrement64(&interleave_epoch);
  }
  ReleaseSRWLockExclusive(&interleave_lock);
  free(p);
}

static bool interleave_eligible(FILE* source, struct interleave_ticket* t) {
  LONG64 epoch = InterlockedCompareExchange64(&interleave_epoch, 0, 0);
  if (!(epoch & 1)) return false;
  if (epoch == t->epoch) return t->allowed;
  if (!TryAcquireSRWLockShared(&interleave_lock)) return false;
  if (!interleave_active || epoch != interleave_epoch) {
    ReleaseSRWLockShared(&interleave_lock);
    return false;
  }
  struct video_file_stamp stamp = interleave_active->stamp;
  ReleaseSRWLockShared(&interleave_lock);
  t->epoch = epoch;
  t->allowed = false;
  union interleave_path path;
  if (!same_file(source, &stamp) || !interleave_name(source, &path)) return false;
  if (!TryAcquireSRWLockShared(&interleave_lock)) {
    t->epoch = 0;
    return false;
  }
  t->allowed = interleave_active && epoch == interleave_epoch &&
               path.info.FileNameLength == interleave_active->path.info.FileNameLength &&
               !memcmp(path.units, interleave_active->path.units,
                       offsetof(FILE_NAME_INFO, FileName) + path.info.FileNameLength);
  ReleaseSRWLockShared(&interleave_lock);
  return t->allowed;
}

// Each page describes one contiguous interval. A disjoint write replaces
// it instead of marking the intervening hole as present. Validate every
// page before copying anything out. Contention takes the normal read path.
static bool interleave_copy(const struct interleave_ticket* t, uint64_t offset,
                             uint8_t* b, size_t n, bool put) {
  if (!t->allowed || !b || !n || n > INTERLEAVE_READ) return false;
  if (!(put ? TryAcquireSRWLockExclusive(&interleave_lock)
            : TryAcquireSRWLockShared(&interleave_lock))) return false;
  struct interleave_cache* p = interleave_active;
  bool ok = p && t->epoch == interleave_epoch && offset <= p->stamp.size &&
            n <= p->stamp.size - offset;
  uint64_t end = ok ? offset + n : offset;
  for (uint64_t a = offset; ok && a < end;) {
    uint64_t key = a / INTERLEAVE_PAGE, base = key * INTERLEAVE_PAGE;
    struct interleave_span* page = &p->pages[key % INTERLEAVE_PAGES];
    uint16_t i = (uint16_t)(a - base);
    uint16_t j = (uint16_t)(end - base < INTERLEAVE_PAGE ? end - base : INTERLEAVE_PAGE);
    if (put) {
      if (page->page != key || !page->hi || i > page->hi || j < page->lo) {
        *page = (struct interleave_span){key, i, j};
      } else {
        if (page->lo > i) page->lo = i;
        if (page->hi < j) page->hi = j;
      }
    } else if (page->page != key || page->lo > i || page->hi < j) {
      ok = false;
    }
    a = base + j;
  }
  if (ok) {
    size_t i = (size_t)(offset % INTERLEAVE_BYTES);
    size_t first = n < INTERLEAVE_BYTES - i ? n : INTERLEAVE_BYTES - i;
    if (put) {
      memcpy(p->bytes + i, b, first);
      if (n > first) memcpy(p->bytes, b + first, n - first);
    } else {
      memcpy(b, p->bytes + i, first);
      if (n > first) memcpy(b + first, p->bytes, n - first);
    }
  }
  if (put) ReleaseSRWLockExclusive(&interleave_lock);
  else ReleaseSRWLockShared(&interleave_lock);
  return ok;
}
#endif

#include "ebml_stream.h"
#include "ebml_lacing.h"
#include "matroska_ticks.h"

enum {
  ID_EBML_READ_VERSION = 0x42F7,
  ID_EBML_MAX_ID_LENGTH = 0x42F2,
  ID_EBML_MAX_SIZE_LENGTH = 0x42F3,
  ID_DOC_TYPE_READ_VERSION = 0x4285,
  ID_SEEK_HEAD = 0x114D9B74,
  ID_SEEK = 0x4DBB,
  ID_SEEK_ID = 0x53AB,
  ID_SEEK_POSITION = 0x53AC,
  ID_CUES = 0x1C53BB6B,
  ID_CUE_POINT = 0xBB,
  ID_CUE_TIME = 0xB3,
  ID_CUE_TRACK_POSITIONS = 0xB7,
  ID_CUE_TRACK = 0xF7,
  ID_CUE_CLUSTER_POSITION = 0xF1,
  ID_CUE_DURATION = 0xB2,
  ID_CUE_CODEC_STATE = 0xEA,
  ID_INFO = 0x1549A966,
  ID_SEGMENT_UUID = 0x73A4,
  ID_CHAPTERS = 0x1043A770,
  ID_TIMESTAMP_SCALE = 0x2AD7B1,
  ID_TRACKS = 0x1654AE6B,
  ID_TRACK_ENTRY = 0xAE,
  ID_TRACK_NUMBER = 0xD7,
  ID_TRACK_TYPE = 0x83,
  ID_FLAG_ENABLED = 0xB9,
  ID_FLAG_DEFAULT = 0x88,
  ID_SEEK_PREROLL = 0x56BB,
  ID_AUDIO = 0xE1,
  ID_SAMPLING_FREQUENCY = 0xB5,
  ID_OUTPUT_SAMPLING_FREQUENCY = 0x78B5,
  ID_CHANNELS = 0x9F,
  ID_BIT_DEPTH = 0x6264,
  ID_PIXEL_WIDTH = 0xB0,
  ID_PIXEL_HEIGHT = 0xBA,
  ID_DISPLAY_WIDTH = 0x54B0,
  ID_DISPLAY_HEIGHT = 0x54BA,
  ID_DISPLAY_UNIT = 0x54B2,
  ID_FLAG_LACING = 0x9C,
  ID_CODEC_PRIVATE = 0x63A2,
  ID_CODEC_DELAY = 0x56AA,
  ID_TRACK_TIMESTAMP_SCALE = 0x23314F,
  ID_TRACK_OFFSET = 0x537F,
  ID_CONTENT_ENCODINGS = 0x6D80,
  ID_CONTENT_ENCODING = 0x6240,
  ID_CONTENT_ENCODING_ORDER = 0x5031,
  ID_CONTENT_ENCODING_SCOPE = 0x5032,
  ID_CONTENT_ENCODING_TYPE = 0x5033,
  ID_CONTENT_COMPRESSION = 0x5034,
  ID_CONTENT_ENCRYPTION = 0x5035,
  ID_CONTENT_COMP_ALGO = 0x4254,
  ID_CONTENT_COMP_SETTINGS = 0x4255,
  ID_DEFAULT_DURATION = 0x23E383,
  ID_TIMESTAMP = 0xE7,
  ID_SIMPLE_BLOCK = 0xA3,
  ID_BLOCK_GROUP = 0xA0,
  ID_BLOCK = 0xA1,
  ID_ENCRYPTED_BLOCK = 0xAF,
  ID_REFERENCE_BLOCK = 0xFB,
  ID_DISCARD_PADDING = 0x75A2,
  ID_BLOCK_ADDITIONS = 0x75A1,
  ID_CODEC_STATE = 0xA4,
  ID_BLOCK_DURATION = 0x9B,
  ID_NAME = 0x536E,
  ID_LANGUAGE = 0x22B59C,
  ID_LANGUAGE_BCP47 = 0x22B59D,
  ID_FLAG_FORCED = 0x55AA,
  ID_FLAG_HEARING_IMPAIRED = 0x55AB,
  ID_FLAG_VISUAL_IMPAIRED = 0x55AC,
  ID_FLAG_TEXT_DESCRIPTIONS = 0x55AD,
  ID_FLAG_ORIGINAL = 0x55AE,
  ID_FLAG_COMMENTARY = 0x55AF,
  ID_ATTACHMENTS = 0x1941A469,
  ID_ATTACHED_FILE = 0x61A7,
  ID_FILE_NAME = 0x466E,
  ID_FILE_MIME_TYPE = 0x4660,
  ID_FILE_DATA = 0x465C,
  TRACK_TYPE_SUBTITLE = 17,
  // FFmpeg reads any number of TrackEntries and, by default, up to 1000
  // streams (AVFormatContext.max_streams). The tables grow to this many.
  MAX_TRACKS = EBML_MAX_TRACKS,
  MAX_BLOCK = 16 * 1024 * 1024,
  MAX_CODEC_PRIVATE = 1024 * 1024,
  // ASS headers may carry fonts and graphics ([Fonts], [Graphics]).
  MAX_SUBTITLE_PRIVATE = 16 * 1024 * 1024,
  MAX_SEEK_METADATA = 16 * 1024 * 1024,
};

struct track_entry {
  struct matroska_codec_track track;
  uint64_t type;
  uint64_t duration;
  // TrackTimestampScale, 1.0 below 0.01 as in FFmpeg.
  double time_scale;
  bool enabled;
  bool mapped;
  bool has_codec_id;
  bool unsupported;
  bool has_output_frequency;
  uint32_t seen;
  // ContentEncodings, read only with allow_header_stripping or allow_zlib,
  // and then the stored CodecPrivate too, below MATROSKA_MAX_CONTENT bytes:
  // finish_track undoes the encodings of its scope (matroska_content_setup).
  struct matroska_content_encodings content;
  uint8_t* private_stored;
};

struct block_group {
  bool damaged;
  bool observed_video, observed_subtitle;
  bool has_block;
  bool has_reference;
  bool unsupported;
  bool has_codec_state;
  bool has_padding;
  int64_t padding;
  bool has_duration;
  uint64_t duration;
  struct matroska_codec_packet packets[EBML_MAX_LACES];
  size_t count;
  // A laced video Block: its time in track ticks, the tick and its frame
  // count, for time_laces.
  bool video_laces;
  int64_t lace_base;
  uint64_t lace_tick;
  uint64_t lace_count;
};

#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
// At most one extra operation, only within a refill already requested.
// Reopen the original file, never its path. Only the worker reads other.
// Wait for completion before returning, even on cancellation or short read.
struct refill_pair {
  PTP_WORK work;
  FILE* other;
  uint64_t size;
  int64_t hz, serial, paired, start;
  uint32_t samples;
  bool qualified;
  uint8_t* dst;
  size_t need;
  size_t done;
};

static VOID CALLBACK refill_suffix(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  struct refill_pair* p = context;
  p->done = 0;
  MS_TRACE(MKV_BULK_SUFFIX, p->start, p->need, 0, 0);
  if (!file_seek(p->other, p->start, SEEK_SET)) {
    size_t n = fread(p->dst, 1, p->need, p->other);
    if (!ferror(p->other)) p->done = n;
  }
}

static void refill_close(struct refill_pair* p) {
  if (p->work) CloseThreadpoolWork(p->work);
  if (p->other) fclose(p->other);
  p->samples = UINT32_MAX;
  p->work = NULL;
  p->other = NULL;
}

static bool refill_open(struct refill_pair* p, FILE* f) {
  HANDLE file = (HANDLE)_get_osfhandle(_fileno(f));
  if (file == INVALID_HANDLE_VALUE || GetFileType(file) != FILE_TYPE_DISK) return false;
  HANDLE other = ReOpenFile(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0);
  if (other == INVALID_HANDLE_VALUE) return false;
  int fd = _open_osfhandle((intptr_t)other, _O_BINARY | _O_RDONLY | _O_NOINHERIT);
  if (fd < 0) {
    CloseHandle(other);
    return false;
  }
  p->other = _fdopen(fd, "rb");
  if (!p->other) {
    _close(fd);
    return false;
  }
  p->work = CreateThreadpoolWork(refill_suffix, p, NULL);
  if (p->work) return true;
  refill_close(p);
  return false;
}

// Read an ordinary prefix and a disjoint suffix on separate handles.
// Join before reading the result or returning control to the scanner.
static bool refill_both(struct refill_pair* p, int64_t start, FILE* f, uint8_t* dst,
                        size_t count, size_t* got) {
  size_t prefix = (count / 2) - (size_t)((start + count / 2) & 4095);
  p->dst = dst + prefix;
  p->start = start + prefix;
  p->need = count - prefix;
  p->done = SIZE_MAX;
  MS_TRACE(MKV_BULK_SUBMIT, start, count, prefix, p->need);
  SubmitThreadpoolWork(p->work);
  *got = fread(dst, 1, prefix, f);
  // If the pool is too busy to start in this interval, cancel the pending
  // suffix. An already running read must finish before the buffer is reused.
  MS_TRACE(MKV_BULK_WAIT, start, count, prefix, *got);
  WaitForThreadpoolWorkCallbacks(p->work, TRUE);
  MS_TRACE(MKV_BULK_JOIN, start, count, p->done, *got);
  if (*got != prefix || ferror(f)) return true;
  if (p->done == p->need) {
    if (!file_seek(f, start + count, SEEK_SET)) {
      *got = count;
      return true;
    }
    if (file_seek(f, start + prefix, SEEK_SET)) return false;
  }
  // Recover a failed suffix once from the original reader. Keep its
  // error visible if even this reader cannot complete the operation.
  if (p->done != SIZE_MAX) refill_close(p);
  *got += fread(dst + prefix, 1, count - prefix, f);
  return true;
}

// Calibrate once on actual refill time. Capping the trial protects
// cache hits, rotational media and busy drives from sustained overhead.
static bool refill_read(void* context, FILE* f, uint8_t* dst, size_t count, size_t* got) {
  enum { SAMPLE = 8 };
  struct refill_pair* p = context;
  if (p->samples == UINT32_MAX || count < 1000 * 1024) {
    *got = fread(dst, 1, count, f);
    return true;
  }
  LARGE_INTEGER a, b;
  bool timed = QueryPerformanceCounter(&a);
  if (p->work) {
    int64_t start = file_tell(f);
    if (start < 0 || (uint64_t)start > p->size || count > p->size - start) {
      *got = fread(dst, 1, count, f);
      return true;
    }
    if (!refill_both(p, start, f, dst, count, got)) return false;
    if (!p->work) return true;
  } else {
    *got = fread(dst, 1, count, f);
  }
  if (!timed || !QueryPerformanceCounter(&b) || *got != count || b.QuadPart < a.QuadPart ||
      b.QuadPart - a.QuadPart > p->hz) {
    refill_close(p);
    return true;
  }
  if (!p->work) {
    p->serial += b.QuadPart - a.QuadPart;
    if (++p->samples == SAMPLE && (p->serial < p->hz / 100 || !refill_open(p, f))) {
      refill_close(p);
    }
  } else {
    p->paired += b.QuadPart - a.QuadPart;
    // Once qualified, average over a longer interval so a single late
    // completion (e.g. a foreground seek) does not determine throughput.
    uint32_t windows = p->qualified ? 4 : 1;
    if (++p->samples == (windows + 1) * SAMPLE) {
      int64_t average = p->paired / windows;
      if (average >= p->serial - p->serial / 10 || average < p->hz / 200) {
        refill_close(p);
      } else {
        p->qualified = true;
        p->paired = 0;
        p->samples = SAMPLE;
      }
    }
  }
  return true;
}
#endif

struct scan {
  struct ebml_stream stream;
  wuffs_ebml__block_decoder block;
  void* context;
  matroska_track_callback on_track;
  matroska_packet_callback on_packet;
  struct matroska_observer* video;
  struct matroska_observer* subtitles;
  bool header;
  bool doc_type;
  bool segment;
  bool info;
  bool tracks;
  bool clusters;
  bool in_track;
  bool in_group;
  bool has_scale;
  uint64_t scale;
  uint64_t cluster_timestamp;
  uint64_t cluster_offset;
  uint64_t file_size;
  uint64_t last_skip_end;
#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
  LONG64 shared_input;
  bool selected_ac3;
  uint64_t sample_end;
  size_t sample_blocks;
  LARGE_INTEGER sample_begin;
  uint8_t* bulk;
  const bool* preroll;
  struct refill_pair pair;
#endif
  bool seekable;
  struct matroska_scan_options options;
  bool stopped;
  uint64_t segment_payload_offset;
  uint64_t lazy_info_offset;
  uint64_t lazy_tracks_offset;
  uint64_t cues_offset;
  // A SeekHead that the first SeekHead names, as mkvmerge writes one after
  // the Clusters for its Cues. Followed for on_cue and chapters.
  uint64_t chained_seek_head_offset;
  uint64_t chapters_offset;
  uint64_t read_chapters_offset;
  size_t chapters_bytes;
  struct matroska_chapter_data chapters;
  bool info_uuid_seen;
  bool (*probe_live)(void*);
  // Attachments named in the SeekHead, read before the first Cluster; the
  // element is then skipped when the scan reaches it.
  uint64_t attachments_offset;
  uint64_t read_attachments_offset;
  bool loaded_attachments;
  bool loaded_cues;
  bool loaded_lazy_info;
  bool loaded_lazy_tracks;
  uint64_t seek_id;
  uint64_t seek_position;
  bool seek_has_id;
  bool seek_has_position;
  struct track_entry current;
  struct track_entry* tracks_by_number;
  struct ebml_tracks numbers;
  size_t track_capacity;
  // A CuePoint's CueTrackPositions.
  struct matroska_cue* cue_positions;
  size_t cue_capacity;
  size_t mapped_count;
  struct block_group group;
  uint8_t* data;
  size_t capacity;
  // Recovery from damaged data, as FFmpeg's matroska_resync. damaged marks
  // the current failure as one of the input's bytes; ended, that recovery
  // reached the end of the input.
  bool damaged;
  bool ended;
  // Before the first Cluster, FFmpeg restarts each search one byte after the
  // ID that the previous search found (initially after the EBML header), and
  // after a recovery it finds each further Top-Level Element by searching,
  // until a Cluster: rescan, with rescan_end the end of the current one.
  uint64_t header_resync_pos;
  bool rescan;
  uint64_t rescan_end;
  // From the first Cluster on, the search starts one byte after the last
  // element that FFmpeg's syntax accepts at its level.
  uint64_t resync_pos;
};

static bool dispatch(struct scan*, const struct ebml_element*);
static bool reset_decoders(struct scan*);

static bool fail(const char* message) {
  fprintf(stderr, EBML_STREAM_TOOL_NAME ": %s\n", message);
  return false;
}

// A failure caused by damaged input, from which the scan recovers.
static bool damage(struct scan* scanner, const char* message) {
  scanner->damaged = true;
  scanner->video = scanner->subtitles = NULL;
  return fail(message);
}

// The Wuffs payload decoder reads integers and floats (ebml_stream.h). An
// invalid width or a truncated payload is damage.
static bool read_uint(struct scan* scanner, const struct ebml_element* e,
                       uint64_t* value) {
  return ebml_stream_read_number(&scanner->stream, e->size, EBML_UINT, value);
}

static bool read_float(struct scan* scanner, const struct ebml_element* e, double* value) {
  uint64_t bits;
  if (!ebml_stream_read_number(&scanner->stream, e->size, EBML_FLOAT, &bits)) return false;
  memcpy(value, &bits, sizeof *value);
  return true;
}

static bool seek_input(struct scan* scanner, uint64_t offset) {
  MS_TRACE(MKV_SEEK, offset, scanner->file_size, scanner->stream.chunk_size, scanner->seekable);
  if (!scanner->seekable || offset > scanner->file_size ||
      offset > INT64_MAX || file_seek(scanner->stream.file, (file_offset_t)offset, SEEK_SET)) {
    return fail("cannot seek to bounded Matroska offset");
  }
  scanner->stream.src.meta = wuffs_base__make_io_buffer_meta(0, 0, offset, false);
  MS_TRACE(MKV_SEEK_DONE, offset, 0, 0, 0);
  return true;
}

static bool skip_bytes(struct scan* scanner, uint64_t count) {
  // Keep large sequential reads for dense runs of small packets. After
  // a structural jump, the next refill usually only needs a few headers
  // before skipping another large packet. A full-size refill at every
  // jump can exhaust a seek probe's byte limit on video payload alone.
  // Subtitle scans also read their selected blocks in-line. The skips
  // here still concern only bytes the scanner has decided to ignore.
  bool sparse = scanner->options.sparse_blocks;
  size_t chunk = sparse ? scanner->options.chunk_size : EBML_MAX_CHUNK_SIZE;
  if (scanner->seekable && count > chunk) {
    if (count <= wuffs_base__io_buffer__reader_length(&scanner->stream.src))
      return ebml_stream_consume(&scanner->stream, count, NULL, NULL);
    uint64_t pos = wuffs_base__io_buffer__reader_position(&scanner->stream.src);
    if (pos > scanner->file_size || count > scanner->file_size - pos) {
      return damage(scanner, "truncated payload");
    }
    if (sparse) {
      // Interleaved audio can span several pages. Reserve twice the
      // previous gap, rounded up to 4 KiB, within the caller's chunk.
      size_t next = chunk;
      if (scanner->last_skip_end && pos >= scanner->last_skip_end) {
        uint64_t gap = pos - scanner->last_skip_end;
        if (gap < chunk / 2) next = 4096 + (((size_t)gap * 2) & ~(size_t)4095);
      }
      scanner->stream.chunk_size = next < chunk ? next : chunk;
      scanner->last_skip_end = pos + count;
    }
    return seek_input(scanner, pos + count);
  }
  if (sparse) scanner->stream.chunk_size = chunk;
  return ebml_stream_consume(&scanner->stream, count, NULL, NULL);
}

static bool skip(struct scan* scanner, const struct ebml_element* e);

// Video\Colour of the current TrackEntry (RFC 9559 5.1.4.1.28). Integers
// are read as such; MasteringMetadata floats keep their bits for the hdr
// package (hdr/hdr_container.h). Other Video children are skipped.
static bool colour_field(struct scan* scanner, const struct ebml_element* e,
                         uint32_t parent) {
  struct matroska_codec_track* t = &scanner->current.track;
  if (parent == HDR_MKV_ID_VIDEO && scanner->options.map_classic) {
    switch (e->id) {
      case ID_PIXEL_WIDTH: return read_uint(scanner, e, &t->pixel_width);
      case ID_PIXEL_HEIGHT: return read_uint(scanner, e, &t->pixel_height);
      case ID_DISPLAY_WIDTH: return read_uint(scanner, e, &t->display_width);
      case ID_DISPLAY_HEIGHT: return read_uint(scanner, e, &t->display_height);
      case ID_DISPLAY_UNIT: return read_uint(scanner, e, &t->display_unit);
    }
  }
  if (parent == HDR_MKV_ID_VIDEO || (parent == HDR_MKV_ID_COLOUR && e->id == HDR_MKV_ID_MASTERING)) {
    if (e->id != HDR_MKV_ID_COLOUR && e->id != HDR_MKV_ID_MASTERING) return skip(scanner, e);
    if (e->unknown) return fail("unknown-size Colour element");
    return ebml_stream_enter(&scanner->stream, e);
  }
  if (parent == HDR_MKV_ID_COLOUR) {
    switch (e->id) {
      case HDR_MKV_ID_MATRIX: return read_uint(scanner, e, &t->colour_matrix);
      case HDR_MKV_ID_RANGE: return read_uint(scanner, e, &t->colour_range);
      case HDR_MKV_ID_TRANSFER: return read_uint(scanner, e, &t->colour_transfer);
      case HDR_MKV_ID_PRIMARIES: return read_uint(scanner, e, &t->colour_primaries);
      case HDR_MKV_ID_MAX_CLL:
        t->hdr.has_max_cll = true;
        return read_uint(scanner, e, &t->hdr.max_cll);
      case HDR_MKV_ID_MAX_FALL:
        t->hdr.has_max_fall = true;
        return read_uint(scanner, e, &t->hdr.max_fall);
      default: return skip(scanner, e);
    }
  }
  if (e->id >= HDR_MKV_ID_MASTERING_FIRST && e->id <= HDR_MKV_ID_MASTERING_LAST &&
      (e->size == 4 || e->size == 8)) {
    unsigned i = (unsigned)(e->id - HDR_MKV_ID_MASTERING_FIRST);
    t->hdr.mastering_width[i] = (uint8_t)e->size;
    return read_uint(scanner, e, &t->hdr.mastering_bits[i]);
  }
  return skip(scanner, e);
}

static bool skip(struct scan* scanner, const struct ebml_element* e) {
  return skip_bytes(scanner, e->size);
}

// Reads a string element, truncated to capacity - 1 bytes and cut at its
// first NUL.
static bool read_string(struct scan* scanner, const struct ebml_element* e,
                        char* out, size_t capacity) {
  size_t keep = e->size < capacity - 1 ? (size_t)e->size : capacity - 1;
  if (!ebml_stream_consume(&scanner->stream, keep, (uint8_t*)out, NULL)) return false;
  out[keep] = 0;
  return skip_bytes(scanner, e->size - keep);
}

static bool is_subtitle_codec_id(const char* id) {
  static const char* const ids[] = {
      "S_TEXT/UTF8", "S_TEXT/ASS", "S_ASS", "S_TEXT/SSA", "S_SSA", "S_TEXT/WEBVTT", "S_HDMV/PGS",
      // FFmpeg's Matroska muxer writes WebVTT with these WebM codec IDs.
      "D_WEBVTT/SUBTITLES", "D_WEBVTT/CAPTIONS", "D_WEBVTT/DESCRIPTIONS",
  };
  for (size_t i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
    if (!strcmp(id, ids[i])) return true;
  }
  return false;
}

static bool track_field(struct scan* scanner, const struct ebml_element* e) {
  struct track_entry* t = &scanner->current;
  uint64_t value;
  // Associate one duplicate-detection bit with each field in this table.
  static const uint32_t fields[] = {
      ID_TRACK_NUMBER, ID_TRACK_TYPE, EBML_ID_CODEC_ID, ID_CODEC_PRIVATE,
      ID_FLAG_ENABLED, ID_FLAG_LACING, ID_DEFAULT_DURATION,
      ID_CODEC_DELAY, ID_TRACK_TIMESTAMP_SCALE, ID_CONTENT_ENCODINGS,
      ID_FLAG_DEFAULT, ID_SEEK_PREROLL, ID_AUDIO, ID_SAMPLING_FREQUENCY,
      ID_OUTPUT_SAMPLING_FREQUENCY, ID_CHANNELS, ID_BIT_DEPTH,
      ID_FLAG_HEARING_IMPAIRED, ID_FLAG_VISUAL_IMPAIRED, ID_FLAG_TEXT_DESCRIPTIONS,
      ID_FLAG_ORIGINAL, ID_FLAG_COMMENTARY,
  };
  for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
    if (fields[i] != e->id) continue;
    uint32_t bit = UINT32_C(1) << i;
    // A repeated field replaces the earlier one, as in FFmpeg's ebml_parse.
    if ((t->seen & bit) && scanner->options.strict) return fail("duplicate TrackEntry field");
    t->seen |= bit;
    break;
  }
  switch (e->id) {
    case ID_TRACK_NUMBER:
      return read_uint(scanner, e, &t->track.number);
    case ID_TRACK_TYPE:
      return read_uint(scanner, e, &t->type);
    case EBML_ID_CODEC_ID: {
      uint8_t id[sizeof t->track.codec_id];
      if (!e->size) return fail("empty CodecID");
      t->has_codec_id = true;
      // A repeated CodecID starts again.
      t->track.codec = MATROSKA_AVC;
      t->track.codec_id[0] = 0;
      t->mapped = false;
      if (e->size >= sizeof id) return skip(scanner, e);
      if (!ebml_stream_consume(&scanner->stream, e->size, id, NULL)) return false;
      size_t length = 0;
      while (length < e->size && id[length]) ++length;
      memcpy(t->track.codec_id, id, length);
      t->track.codec_id[length] = 0;
      if (e->size == 15 && !memcmp(id, "V_MPEG4/ISO/AVC", 15)) {
        t->track.codec = MATROSKA_AVC;
        t->mapped = true;
      } else if (e->size == 16 && !memcmp(id, "V_MPEGH/ISO/HEVC", 16)) {
        t->track.codec = MATROSKA_HEVC;
        t->mapped = true;
      } else if ((e->size == 5 && !memcmp(id, "A_AAC", 5)) ||
                 (e->size > 6 && !memcmp(id, "A_AAC/", 6))) {
        // Legacy IDs such as A_AAC/MPEG4/LC imply the configuration.
        t->track.codec = MATROSKA_AAC;
        t->mapped = true;
      } else if (e->size == 6 && !memcmp(id, "A_FLAC", 6)) {
        t->track.codec = MATROSKA_FLAC;
        t->mapped = true;
      } else if ((e->size == 13 && (!memcmp(id, "A_PCM/INT/LIT", 13) ||
                                    !memcmp(id, "A_PCM/INT/BIG", 13))) ||
                 (e->size == 16 && !memcmp(id, "A_PCM/FLOAT/IEEE", 16)) ||
                 (e->size == 8 && !memcmp(id, "A_MS/ACM", 8)) ||
                 (e->size == 6 && !memcmp(id, "A_ALAC", 6))) {
        // A_MS/ACM carries a WAVEFORMATEX, and A_ALAC an ALACSpecificConfig;
        // their user decides what they hold.
        t->track.codec = MATROSKA_PCM;
        t->mapped = scanner->options.map_pcm;
      } else if (e->size == 9 && !memcmp(id, "A_MPEG/L3", 9)) {
        t->track.codec = MATROSKA_MP3;
        t->mapped = scanner->options.map_mp3;
      } else if ((e->size == 5 && !memcmp(id, "A_AC3", 5)) ||
                 (e->size == 6 && !memcmp(id, "A_EAC3", 6)) ||
                 (e->size == 11 && !memcmp(id, "A_AC3/BSID9", 11)) ||
                 (e->size == 12 && !memcmp(id, "A_AC3/BSID10", 12))) {
        t->track.codec = MATROSKA_AC3;
        t->mapped = scanner->options.map_ac3;
      } else if ((e->size == 8 && !memcmp(id, "A_TRUEHD", 8)) ||
                 (e->size == 5 && !memcmp(id, "A_MLP", 5))) {
        t->track.codec = MATROSKA_TRUEHD;
        t->mapped = scanner->options.map_truehd;
      } else if (e->size == 8 && !memcmp(id, "A_VORBIS", 8)) {
        t->track.codec = MATROSKA_VORBIS;
        t->mapped = scanner->options.map_vorbis;
      } else if (scanner->options.map_classic && matroska_classic_id(t->track.codec_id)) {
        t->track.codec = MATROSKA_CLASSIC;
        t->mapped = true;
      } else if (scanner->options.subtitles && is_subtitle_codec_id(t->track.codec_id)) {
        t->track.codec = MATROSKA_SUBTITLE;
        t->mapped = true;
      }
      return true;
    }
    case ID_CODEC_PRIVATE:
      t->track.private_offset = e->payload_offset;
      t->track.private_size = e->size;
      free(t->private_stored);
      t->private_stored = NULL;
      if ((scanner->options.allow_header_stripping || scanner->options.allow_zlib) &&
          e->size < MATROSKA_MAX_CONTENT) {
        // A ContentEncoding may decode it (ContentEncodingScope 2).
        t->private_stored = malloc(e->size ? (size_t)e->size : 1);
        if (!t->private_stored) return fail("allocating CodecPrivate failed");
        return ebml_stream_consume(&scanner->stream, e->size, t->private_stored, NULL);
      }
      return skip(scanner, e);
    case ID_FLAG_ENABLED:
    case ID_FLAG_LACING:
    case ID_FLAG_DEFAULT:
      // FFmpeg takes any nonzero value as set.
      if (!read_uint(scanner, e, &value)) return false;
      if (value > 1 && scanner->options.strict) return fail("invalid track flag");
      if (e->id == ID_FLAG_ENABLED) t->enabled = e->size == 0 || value != 0;
      else if (e->id == ID_FLAG_DEFAULT) t->track.flag_default = e->size == 0 || value != 0;
      return true;
    case ID_SEEK_PREROLL:
      return read_uint(scanner, e, &t->track.seek_preroll_ns);
    case ID_NAME:
      t->track.truncated_identity |= e->size >= sizeof t->track.name;
      return read_string(scanner, e, t->track.name, sizeof t->track.name);
    case ID_LANGUAGE:
      t->track.truncated_identity |= e->size >= sizeof t->track.language;
      return read_string(scanner, e, t->track.language, sizeof t->track.language);
    case ID_LANGUAGE_BCP47:
      t->track.truncated_identity |= e->size >= sizeof t->track.language_bcp47;
      return read_string(scanner, e, t->track.language_bcp47, sizeof t->track.language_bcp47);
    case ID_FLAG_HEARING_IMPAIRED:
    case ID_FLAG_VISUAL_IMPAIRED:
    case ID_FLAG_TEXT_DESCRIPTIONS:
    case ID_FLAG_ORIGINAL:
    case ID_FLAG_COMMENTARY: {
      if (!read_uint(scanner, e, &value)) return false;
      if (value > 1 && scanner->options.strict) return fail("invalid role flag");
      uint8_t bit = (uint8_t)(1U << (e->id - ID_FLAG_HEARING_IMPAIRED));
      if (value) t->track.role_flags |= bit;
      else t->track.role_flags &= (uint8_t)~bit;
      return true;
    }
    case ID_FLAG_FORCED:
      if (!read_uint(scanner, e, &value)) return false;
      t->track.flag_forced = value != 0;
      return true;
    case ID_AUDIO:
      if (e->unknown) return fail("unknown-size Audio element");
      // As FFmpeg's ebml_parse_nest, a repeated Audio starts from the
      // defaults.
      t->track.channels = 1;
      t->track.sampling_frequency = 8000;
      t->has_output_frequency = false;
      t->track.bit_depth = 0;
      return ebml_stream_enter(&scanner->stream, e);
    case ID_SAMPLING_FREQUENCY:
      return read_float(scanner, e, &t->track.sampling_frequency);
    case ID_OUTPUT_SAMPLING_FREQUENCY:
      t->has_output_frequency = true;
      return read_float(scanner, e, &t->track.output_sampling_frequency);
    case ID_CHANNELS:
      return read_uint(scanner, e, &t->track.channels);
    case ID_BIT_DEPTH:
      return read_uint(scanner, e, &t->track.bit_depth);
    case ID_DEFAULT_DURATION:
      if (!read_uint(scanner, e, &t->duration)) return false;
      t->track.default_duration_ns = t->duration;
      return true;
    case ID_CODEC_DELAY:
      return read_uint(scanner, e, &t->track.codec_delay_ns);
    case ID_TRACK_OFFSET:
      // RFC 9559 gives TrackOffset maxver 0, in no Matroska version, and
      // FFmpeg ignores it: so does the scanner, whatever its value.
      return skip(scanner, e);
    case ID_TRACK_TIMESTAMP_SCALE:
      // FFmpeg takes a value below 0.01 (an empty element reads 0) as 1.0;
      // its time base needs a finite one.
      if (!read_float(scanner, e, &t->time_scale)) return false;
      if (t->time_scale < 0.01) t->time_scale = 1.0;
      t->track.rescaled_time = t->time_scale != 1.0;
      t->track.expanded_time = t->time_scale > 1.0;
      t->unsupported |= !isfinite(t->time_scale);
      return true;
    case ID_CONTENT_ENCODINGS:
      if (!scanner->options.allow_header_stripping && !scanner->options.allow_zlib) {
        t->unsupported = true;
        t->content.error = "unsupported ContentEncodings";
        return skip(scanner, e);
      }
      return ebml_stream_enter(&scanner->stream, e);
    default:
      return skip(scanner, e);
  }
}

static const struct track_entry* find_track(const struct scan* scanner, uint64_t n) {
  uint32_t ordinal = ebml_track_find(&scanner->numbers, n);
  return ordinal ? &scanner->tracks_by_number[ordinal - 1] : NULL;
}

static bool is_audio(enum matroska_avc_aac_codec codec) {
  return codec == MATROSKA_AAC || codec == MATROSKA_FLAC || codec == MATROSKA_PCM ||
         codec == MATROSKA_MP3 || codec == MATROSKA_AC3 || codec == MATROSKA_TRUEHD ||
         codec == MATROSKA_VORBIS;
}

// The heap data of the TrackEntry being read.
static void release_entry(struct track_entry* t) {
  matroska_content_encodings_free(&t->content);
  free(t->private_stored);
  t->private_stored = NULL;
  matroska_codec_track_free(&t->track);
}

static bool finish_track(struct scan* scanner) {
  struct track_entry* t = &scanner->current;
  scanner->in_track = false;
  bool invalid = !t->type || !t->has_codec_id || !t->track.number ||
      t->track.number > UINT64_C(0x00FFFFFFFFFFFFFF) ||
      scanner->numbers.count == MAX_TRACKS || find_track(scanner, t->track.number);
  if (!invalid && !matroska_content_setup(&t->content, scanner->options.allow_header_stripping,
                                           scanner->options.allow_zlib, t->private_stored,
                                           &t->track)) {
    t->unsupported = true;
  }
  if (scanner->options.charge_track &&
      !scanner->options.charge_track(scanner->options.read_context, t->type,
                                     t->track.private_size, t->track.header_strip_size)) {
    scanner->stream.io_error = true;  // A budget stop never starts damaged-file recovery.
    release_entry(t);
    return false;
  }
  if (invalid) {
    scanner->video = scanner->subtitles = NULL;
    // FFmpeg's Blocks go to the first TrackEntry of a number; it makes no
    // stream of an entry without a CodecID or TrackNumber.
    release_entry(t);
    if (!scanner->options.strict) return true;
    return fail("invalid, duplicate or excessive TrackEntry");
  }
  matroska_content_encodings_free(&t->content);
  if (t->track.codec == MATROSKA_CLASSIC && t->track.number == scanner->options.only_track &&
      scanner->options.read_payloads && t->track.private_size && !t->track.private_data) {
    // Keep a selected track's bytes for the sequential consumer. It cannot
    // seek away from the scanner to retrieve them in its callback.
    t->track.private_data = t->private_stored;
    t->private_stored = NULL;
  }
  free(t->private_stored);
  t->private_stored = NULL;
  t->track.type = t->type;
  t->track.enabled = t->enabled;
  MS_TRACE(MKV_TRACK, t->track.number, t->type, t->track.codec, t->enabled);
  if (!t->has_output_frequency) t->track.output_sampling_frequency = t->track.sampling_frequency;
  if (!t->mapped) t->track.codec = MATROSKA_UNMAPPED;
  if (!scanner->options.map_disabled && !scanner->options.only_track && !scanner->options.survey) {
    t->mapped &= t->enabled;
  }
  if (scanner->options.map_all) t->mapped = true;
  if (scanner->options.only_track && t->track.number != scanner->options.only_track) {
    t->mapped = false;
  }
  if (t->mapped && scanner->options.codec_mask &&
      !(scanner->options.codec_mask & (UINT32_C(1) << t->track.codec))) {
    t->mapped = false;
  }
#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
  if (t->mapped && t->track.codec == MATROSKA_AC3) scanner->selected_ac3 = true;
#endif
  // A legacy A_AAC codec ID implies its configuration (mkv_parse_audio_codec
  // in FFmpeg's libavformat/matroskadec.c), so AAC may omit CodecPrivate.
  // PCM, MP3, AC-3 and TrueHD need none: their frames describe themselves.
  bool packaged = t->type == (is_audio(t->track.codec) ? 2u : 1u) &&
                  (t->track.private_size || t->track.codec == MATROSKA_AAC ||
                   t->track.codec == MATROSKA_CLASSIC ||
                   (scanner->options.allow_inband_avc && t->track.codec == MATROSKA_AVC) ||
                   t->track.codec == MATROSKA_PCM || t->track.codec == MATROSKA_MP3 ||
                   t->track.codec == MATROSKA_AC3 || t->track.codec == MATROSKA_TRUEHD) &&
                  t->track.private_size <= MAX_CODEC_PRIVATE && !t->unsupported;
  if (scanner->options.map_all) packaged = !t->unsupported;
  if (scanner->video && t->track.number == scanner->video->number) {
    struct matroska_observer* v = scanner->video;
    if (t->mapped || !packaged ||
        (t->track.codec != MATROSKA_AVC && t->track.codec != MATROSKA_HEVC) ||
        !v->on_track(v->context, &t->track)) scanner->video = NULL;
  }
  if (scanner->subtitles && t->type == TRACK_TYPE_SUBTITLE) {
    // The primary reader does not map subtitles. Report the same
    // declaration as a subtitle survey without changing track selection.
    struct matroska_observer* s = scanner->subtitles;
    struct matroska_codec_track info = t->track;
    if (is_subtitle_codec_id(info.codec_id)) info.codec = MATROSKA_SUBTITLE;
    info.supported = info.codec == MATROSKA_SUBTITLE && info.private_size <= MAX_SUBTITLE_PRIVATE &&
                     !t->unsupported;
    if (!s->on_track(s->context, &info) || !info.supported || t->mapped) scanner->subtitles = NULL;
  }
  if (t->track.codec == MATROSKA_SUBTITLE) {
    // Subtitle CodecPrivate is optional (none for S_TEXT/UTF8 and PGS).
    packaged = t->type == TRACK_TYPE_SUBTITLE && t->track.private_size <= MAX_SUBTITLE_PRIVATE &&
               !t->unsupported;
    if (t->mapped && !packaged && !scanner->options.survey) {
      // Report it as unsupported and skip its blocks; the scan goes on.
      t->track.supported = false;
      if (!scanner->on_track(scanner->context, &t->track)) return false;
      t->mapped = false;
    }
  }
  if (scanner->options.survey) {
    t->track.supported = t->mapped && packaged;
    if (!scanner->on_track(scanner->context, &t->track)) return false;
    t->mapped = false;
  } else if (t->mapped) {
    if (!packaged) {
      return fail(t->track.unsupported_encoding ? t->track.unsupported_encoding
                                                : "invalid or unsupported AVC/HEVC/AAC/FLAC track packaging");
    }
    if (t->track.codec == MATROSKA_SUBTITLE) t->track.supported = true;
    if (!scanner->on_track(scanner->context, &t->track)) return false;
    ++scanner->mapped_count;
  }
  if (scanner->numbers.count == scanner->track_capacity) {
    size_t capacity = scanner->track_capacity ? 2 * scanner->track_capacity : 16;
    struct track_entry* tracks = realloc(scanner->tracks_by_number, capacity * sizeof *tracks);
    if (!tracks) {
      release_entry(t);
      return fail("allocating TrackEntries failed");
    }
    scanner->tracks_by_number = tracks;
    scanner->track_capacity = capacity;
  }
  if (!ebml_track_append(&scanner->numbers, t->track.number)) {
    release_entry(t);
    return fail("allocating TrackEntry numbers failed");
  }
  // The scan's copy owns the heap data now.
  scanner->tracks_by_number[scanner->numbers.count - 1] = *t;
  t->track.header_strip = NULL;
  t->track.private_data = NULL;
  return true;
}

// FFmpeg's time base for a track (matroska_parse_tracks): ticks of
// TimestampScale x TrackTimestampScale ns, truncated to the unsigned int
// that avpriv_set_pts_info takes. FFmpeg refuses a file whose product
// exceeds 4294967295; RFC 9559 sets no limit, so with unit
// TrackTimestampScale the tick is TimestampScale as section 11.2 gives it.
static bool track_tick(const struct scan* scanner, const struct track_entry* t,
                       uint64_t* tick) {
  return matroska_track_tick(scanner->scale, t->time_scale, tick);
}

static bool mul_ticks(int64_t ticks, uint64_t tick, int64_t* ns) {
  int64_t factor = (int64_t)tick;
  if (ticks > INT64_MAX / factor || ticks < INT64_MIN / factor) return false;
  *ns = ticks * factor;
  return true;
}

// FFmpeg's matroska_parse_block timestamp in the track's ticks: the Cluster
// Timestamp divided by TrackTimestampScale as a double and truncated, plus
// the Block's delta, less CodecDelay rounded to the nearest tick, halves up,
// as av_rescale_q converts it; then times the tick. Where the Block lands
// before zero FFmpeg gives no timestamp, the scanner a negative one. An
// audio track keeps its CodecDelay exact in nanoseconds instead: its
// samples, not the rounded tick, time it (mkv-audio.c).
static bool block_pts(const struct scan* scanner, const struct track_entry* t, uint64_t tick,
                      int32_t delta, int64_t* result) {
  uint64_t cluster;
  if (!matroska_cluster_ticks(scanner->cluster_timestamp, t->time_scale, 9223372036854775808.0, &cluster)) {
    return false;
  }
  int64_t ticks = (int64_t)cluster;
  if (delta < 0 ? ticks < INT64_MIN - delta : ticks > INT64_MAX - delta) return false;
  ticks += delta;
  uint64_t delay = t->track.codec_delay_ns;
  if (delay > (uint64_t)INT64_MAX) return false;
  if (is_audio(t->track.codec)) {
    int64_t ns;
    if (!mul_ticks(ticks, tick, &ns) || ns < INT64_MIN + (int64_t)delay) return false;
    *result = ns - (int64_t)delay;
    return true;
  }
  uint64_t delay_ticks = matroska_delay_ticks(delay, tick);
  if (ticks < INT64_MIN + (int64_t)delay_ticks) return false;
  return mul_ticks(ticks - (int64_t)delay_ticks, tick, result);
}

// FFmpeg's matroska_parse_block times a laced video Block's frames in track
// ticks: the first at the Block's time, frame n duration * n / frames later,
// in uint64_t arithmetic, where the duration is the BlockGroup's nonzero
// BlockDuration or else DefaultDuration * frames / TimestampScale. After a
// frame of no ticks the frames have no timestamp. Laced audio frames follow
// one another by DefaultDuration in ns; the audio adapters time them by
// their samples.
static bool time_laces(const struct scan* scanner, const struct track_entry* t,
                       struct block_group* group, uint64_t duration) {
  uint64_t count = group->lace_count;
  if (duration > (uint64_t)INT64_MAX) duration = (uint64_t)INT64_MAX;
  if (!duration && t->duration) duration = t->duration * count / scanner->scale;
  for (size_t k = 0; k < group->count; ++k) {
    struct matroska_codec_packet* p = &group->packets[k];
    uint64_t n = p->lace_index;
    if (!n) continue;
    bool timed = true;
    for (uint64_t m = 0; m < n && timed; ++m) timed = duration * (m + 1) / count != duration * m / count;
    p->has_pts = timed;
    p->pts_ns = 0;
    if (timed && !mul_ticks((int64_t)((uint64_t)group->lace_base + duration * n / count),
                            group->lace_tick, &p->pts_ns)) {
      return fail("laced PTS overflow");
    }
  }
  return true;
}

static bool emit_packets(struct scan* scanner, struct block_group* group) {
  if (group->observed_video || group->observed_subtitle) {
    struct matroska_observer** slot = group->observed_video ? &scanner->video : &scanner->subtitles;
    if (*slot && group->count) MS_TRACE(MKV_LOAN, group->packets[0].track,
        group->packets[0].offset, group->packets[0].size, group->observed_video);
    if (*slot && group->count && !(*slot)->on_packet((*slot)->context, group->packets)) *slot = NULL;
    return true;
  }
  for (size_t i = 0; i < group->count; ++i) {
    MS_TRACE(MKV_PACKET, group->packets[i].track, group->packets[i].offset,
             group->packets[i].size, group->packets[i].has_pts ? group->packets[i].pts_ns : INT64_MIN);
    if (!scanner->on_packet(scanner->context, &group->packets[i])) return false;
    if (scanner->options.max_packets && !--scanner->options.max_packets) {
      scanner->stopped = true;
      break;
    }
  }
  return true;
}

#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
// Measure one interval only. In cache, skipping unmapped video payloads
// usually wins. With slow refills, one larger read can cover many small
// interleaved audio packets. The clock only chooses a buffer size.
static void consider_bulk(struct scan* s, uint64_t offset) {
  enum { SAMPLE = 8 * 1024 * 1024, WINDOW = 1024 * 1024 };
  if (!s->sample_end) {
    if (offset > s->file_size || s->file_size - offset < 2 * SAMPLE ||
        !QueryPerformanceCounter(&s->sample_begin)) {
      s->options.bulk_survey = false;
      return;
    }
    s->sample_end = offset + SAMPLE;
    return;
  }
  ++s->sample_blocks;
  if (offset < s->sample_end) return;
  s->options.bulk_survey = false;
  LARGE_INTEGER now, hz;
  if (s->sample_blocks < 64 || !QueryPerformanceCounter(&now) ||
      !QueryPerformanceFrequency(&hz) ||
      now.QuadPart - s->sample_begin.QuadPart < hz.QuadPart / (s->preroll ? 40 : 250)) return;

  // Upgrade between completed header calls. Keep the stream address,
  // logical position, unread bytes and all parser state unchanged.
  s->bulk = malloc(WINDOW);
  if (!s->bulk) return;
  memcpy(s->bulk, s->stream.src.data.ptr, s->stream.src.meta.wi);
  s->stream.src.data.ptr = s->bulk;
  s->stream.src.data.len = WINDOW;
  s->stream.chunk_size = WINDOW;
  MS_TRACE(MKV_BULK_BEGIN, offset, s->sample_blocks, s->preroll != NULL, WINDOW);
  if (!s->preroll && offset <= s->file_size &&
      now.QuadPart - s->sample_begin.QuadPart > hz.QuadPart / 40 &&
      s->file_size - offset >= 64 * 1024 * 1024) {
    if (s->video && s->video->directory && s->selected_ac3)
      s->shared_input = interleave_begin(s->stream.file);
    s->pair.hz = hz.QuadPart;
    s->pair.size = s->file_size;
    s->stream.read_large = refill_read;
    s->stream.large_context = &s->pair;
  }
}

// Switch back at an element boundary. Retain the unread suffix, never
// rewind the FILE. The first normal refill can already be small, even if
// it takes several audio packets to drain the current window.
static void finish_preroll(struct scan* s) {
  s->options.bulk_survey = false;
  s->stream.chunk_size = s->options.chunk_size;
  if (s->bulk) {
    wuffs_base__io_buffer* src = &s->stream.src;
    if (wuffs_base__io_buffer__reader_length(src) > sizeof s->stream.buffer) return;
    wuffs_base__io_buffer__compact(src);
    memcpy(s->stream.buffer, s->bulk, src->meta.wi);
    src->data.ptr = s->stream.buffer;
    src->data.len = sizeof s->stream.buffer;
    free(s->bulk);
    s->bulk = NULL;
    MS_TRACE(MKV_BULK_END, src->meta.pos, src->meta.wi, 1, s->stream.chunk_size);
  }
  s->preroll = NULL;
}
#endif

// The same Wuffs header and timestamp conversion as a dedicated scan.
// Only an ordinary, unlaced packet qualifies. The primary reader still
// decides how to skip each video payload and retains its bulk-read policy.
static void observe_block(struct scan* scanner, const struct track_entry* t,
                          const struct ebml_element* e, uint64_t offset, uint64_t size,
                          struct block_group* group, bool subtitle) {
  struct matroska_observer** slot = subtitle ? &scanner->subtitles : &scanner->video;
  uint32_t flags = wuffs_ebml__block_decoder__flags(&scanner->block);
  uint64_t tick;
  int64_t pts;
  // The subtitle reader drops malformed, empty and laced blocks.
  if (subtitle && (!size || size > MAX_BLOCK || (flags & 6))) return;
  if (!size || size > (subtitle ? EBML_MAX_CHUNK_SIZE : MAX_BLOCK) || (flags & 6) ||
      !track_tick(scanner, t, &tick) ||
      !block_pts(scanner, t, tick, wuffs_ebml__block_decoder__timestamp_delta(&scanner->block), &pts)) {
    *slot = NULL;
    return;
  }
  struct matroska_codec_packet p = {
      .track = t->track.number, .offset = offset, .size = size, .pts_ns = pts, .has_pts = true,
      .random_access = (flags & 0x80) != 0, .lace_count = 1, .duration_ns = -1,
      .cluster_offset = scanner->cluster_offset, .block_offset = e->header_offset};
  // The next Block already invalidates the previously lent payload.
  if (subtitle && size > scanner->capacity) {
    uint8_t* data = realloc(scanner->data, (size_t)size);
    if (!data) {
      *slot = NULL;
      return;
    }
    scanner->data = data;
    scanner->capacity = (size_t)size;
  }
  if (subtitle) p.data = scanner->data;
  group->packets[0] = p;
  group->count = 1;
  group->observed_subtitle = subtitle;
  group->observed_video = !subtitle;
}

static bool read_block(struct scan* scanner, const struct ebml_element* e,
                        struct block_group* group) {
  // FFmpeg keeps a BlockGroup's last Block (ebml_parse_elem replaces a
  // repeated binary element), whatever its track.
  group->has_block = true;
  group->observed_video = group->observed_subtitle = false;
  group->count = 0;
  group->video_laces = false;
  wuffs_base__io_buffer* src = &scanner->stream.src;
  uint64_t end = e->payload_offset + e->size;
  wuffs_base__status status;
  do {
    status = wuffs_ebml__block_decoder__read_header(&scanner->block, src, end);
    if (status.repr != wuffs_base__suspension__short_read) break;
    if (!ebml_stream_refill(&scanner->stream)) return false;
  } while (true);
  // FFmpeg's matroska_parse_block treats these as damage: an invalid
  // TrackNumber, a Block shorter than its header, an unknown track.
  if (status.repr) return damage(scanner, wuffs_base__status__message(&status));
  uint64_t offset = wuffs_base__io_buffer__reader_position(src);
  uint64_t size = end - offset;
  uint64_t number = wuffs_ebml__block_decoder__track_number(&scanner->block);
  const struct track_entry* t = find_track(scanner, number);
  if (!t) return damage(scanner, "Block references unknown TrackNumber");
  if (!t->mapped) {
    if (scanner->video && scanner->video->number == number)
      observe_block(scanner, t, e, offset, size, group, false);
    if (scanner->subtitles && t->type == TRACK_TYPE_SUBTITLE) {
      observe_block(scanner, t, e, offset, size, group, true);
      if (group->observed_subtitle)
        return ebml_stream_consume(&scanner->stream, size, scanner->data, NULL);
    }
#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
    if (t->type == 1) {
      if (scanner->options.bulk_survey) consider_bulk(scanner, offset);
      if (scanner->bulk && size > EBML_MAX_CHUNK_SIZE && size <= scanner->stream.chunk_size) {
        if (offset > scanner->file_size || size > scanner->file_size - offset)
          return damage(scanner, "truncated payload");
        return ebml_stream_consume(&scanner->stream, size, NULL, NULL);
      }
    }
#endif
    return skip_bytes(scanner, size);
  }
  uint32_t flags = wuffs_ebml__block_decoder__flags(&scanner->block);
  uint32_t lacing = (flags >> 1) & 3;
  if (t->track.codec == MATROSKA_SUBTITLE && (lacing || !size || size > MAX_BLOCK)) {
    // Subtitle blocks are never laced (RFC 9559 5.1.4.1.28.21): drop this
    // block alone.
    return skip_bytes(scanner, size);
  }
  // A zero-size frame gives FFmpeg no packet (matroska_parse_frame), unless
  // header stripping puts the stripped bytes back (matroska_decode_buffer).
  // A zlib stream of no bytes does not inflate, so callers would drop it.
  bool keep_empty = t->track.encoding_count &&
                    t->track.encodings[0] == MATROSKA_COMPRESSION_HEADER_STRIP &&
                    t->track.strip_sizes[0];
  if (size > MAX_BLOCK) return fail("Block exceeds 16 MiB");

  // FFmpeg reads a laced Block whatever the track's FlagLacing, and laced
  // video too (time_laces).
  uint64_t tick;
  if (!track_tick(scanner, t, &tick)) {
    return fail("TimestampScale times TrackTimestampScale is below 1 or exceeds 4294967295");
  }
  int64_t pts;
  if (!block_pts(scanner, t, tick, wuffs_ebml__block_decoder__timestamp_delta(&scanner->block),
                 &pts)) {
    return fail("Block PTS exceeds signed nanoseconds");
  }
  // The Wuffs Block decoder reads the lace sizes as FFmpeg does.
  do {
    status = wuffs_ebml__block_decoder__read_frames(&scanner->block, src, end, lacing);
    if (status.repr != wuffs_base__suspension__short_read) break;
    if (!ebml_stream_refill(&scanner->stream)) return false;
  } while (true);
  if (status.repr) return damage(scanner, wuffs_base__status__message(&status));
  offset = wuffs_base__io_buffer__reader_position(src);
  size = end - offset;
  size_t count = wuffs_ebml__block_decoder__frame_count(&scanner->block);
  if (scanner->options.read_payloads && size > scanner->capacity) {
    uint8_t* data = realloc(scanner->data, (size_t)size);
    if (!data) return fail("allocating Block buffer failed");
    scanner->data = data;
    scanner->capacity = (size_t)size;
  }
  if (scanner->options.read_payloads) {
    // A selected payload (e.g. PGS) can span many reduced header reads.
    // Restore full refills for it, keeping the already buffered prefix.
    if (scanner->options.sparse_blocks && size > scanner->stream.chunk_size)
      scanner->stream.chunk_size = scanner->options.chunk_size;
    if (!ebml_stream_consume(&scanner->stream, size, scanner->data, NULL)) return false;
  } else if (!skip_bytes(scanner, size)) {
    return false;
  }
  MS_TRACE(MKV_BLOCK, number, e->header_offset, flags, count);
  const uint64_t loaded_offset = offset;
  size_t kept = 0;
  bool audio = is_audio(t->track.codec);
  group->video_laces = count > 1 && !audio;
  group->lace_base = pts / (int64_t)tick;
  group->lace_tick = tick;
  group->lace_count = count;
  for (size_t i = 0; i < count; ++i) {
    if (i && t->duration && audio) {
      if (t->duration > (uint64_t)INT64_MAX ||
          pts > INT64_MAX - (int64_t)t->duration) return fail("laced PTS overflow");
      pts += (int64_t)t->duration;
    }
    uint64_t length = wuffs_ebml__block_decoder__frame_size(&scanner->block, (uint32_t)i);
    if (!length && !keep_empty) {
      continue;
    }
    group->packets[kept++] = (struct matroska_codec_packet){
        .track = number,
        .offset = offset,
        .size = length,
        .pts_ns = pts,
        .has_pts = !i || t->duration != 0,
        // FFmpeg's H.264 parser marks a key frame by its NAL units; in a
        // laced Block, only the first frame keeps the Block's flag here.
        .random_access = (flags & 0x80) != 0 && (!i || (t->track.codec != MATROSKA_AVC &&
            t->track.codec != MATROSKA_HEVC && t->track.codec != MATROSKA_CLASSIC)),
        .lace_index = (uint32_t)i,
        .lace_count = (uint32_t)count,
        .cluster_offset = scanner->cluster_offset,
        .block_offset = e->header_offset,
        .data = scanner->options.read_payloads && scanner->data ?
                    scanner->data + (offset - loaded_offset) : NULL,
        .duration_ns = -1,
    };
    offset += length;
  }
  group->count = kept;
  return !group->video_laces || time_laces(scanner, t, group, 0);
}

static bool finish_group(struct scan* scanner) {
  scanner->in_group = false;
  struct block_group* group = &scanner->group;
  // FFmpeg parses the whole BlockGroup before its Block, so a damaged Block
  // recovers from the group's last element.
  if (group->damaged) return damage(scanner, "damaged Block in BlockGroup");
  // FFmpeg ignores a BlockGroup without a Block.
  if (!group->has_block) return true;
  const struct track_entry* t = group->count ? find_track(scanner, group->packets[0].track) : NULL;
  bool subtitle = group->observed_subtitle || (t && t->track.codec == MATROSKA_SUBTITLE);
  if (group->has_codec_state && group->count) {
    // A sequence header at the start of the packet supersedes any
    // initialization in CodecState. Other changes remain unsupported.
    const struct matroska_codec_packet* p = group->packets;
    if (!t || t->track.codec != MATROSKA_CLASSIC || t->track.encoding_count ||
        matroska_classic_id(t->track.codec_id) != MKV_MPEG12 || !p->data ||
        !wuffs_ebml__block_decoder__mpeg_sequence(
            &scanner->block, wuffs_base__make_slice_u8((uint8_t*)p->data, (size_t)p->size))) {
      group->unsupported = true;
    }
  }
  // WebVTT stores cue settings and comments in BlockAdditions: ignored.
  if (group->count && group->unsupported && !subtitle) {
    if (group->observed_video) {
      scanner->video = NULL;
      return true;
    }
    return fail("unsupported selected BlockGroup fields");
  }
  // BlockDuration counts the track's ticks, as FFmpeg times it.
  int64_t duration_ns = -1;
  uint64_t tick;
  if (group->has_duration && t && track_tick(scanner, t, &tick) &&
      group->duration <= (uint64_t)INT64_MAX / tick) {
    duration_ns = (int64_t)(group->duration * tick);
  }
  for (size_t i = 0; i < group->count; ++i) {
    group->packets[i].discard_padding_ns = group->padding;
    group->packets[i].random_access = !group->has_reference &&
        (!group->packets[i].lace_index ||
         (t->track.codec != MATROSKA_AVC && t->track.codec != MATROSKA_HEVC &&
          t->track.codec != MATROSKA_CLASSIC));
    group->packets[i].duration_ns = duration_ns;
  }
  // A nonzero BlockDuration, wherever it is in the BlockGroup, times the
  // laced frames.
  if (group->count && group->video_laces && group->has_duration && group->duration &&
      !time_laces(scanner, t, group, group->duration)) {
    return false;
  }
  return emit_packets(scanner, group);
}

static bool read_seek_entry(struct scan* scanner, const struct ebml_element* e) {
  if (e->id == ID_SEEK_ID) {
    if (scanner->seek_has_id || !e->size || e->size > 4 ||
        !read_uint(scanner, e, &scanner->seek_id)) return damage(scanner, "invalid SeekID");
    scanner->seek_has_id = true;
  } else if (e->id == ID_SEEK_POSITION) {
    if (scanner->seek_has_position || !e->size ||
        !read_uint(scanner, e, &scanner->seek_position)) return damage(scanner, "invalid SeekPosition");
    scanner->seek_has_position = true;
  } else {
    return skip(scanner, e);
  }
  if (scanner->seek_has_id && scanner->seek_has_position) {
    uint64_t relative = scanner->seek_position;
    if (relative <= UINT64_MAX - scanner->segment_payload_offset) {
      uint64_t absolute = scanner->segment_payload_offset + relative;
      // As in FFmpeg, the first entry of each: later ones find it read.
      if (scanner->seek_id == ID_INFO && !scanner->lazy_info_offset) scanner->lazy_info_offset = absolute;
      if (scanner->seek_id == ID_TRACKS && !scanner->lazy_tracks_offset) scanner->lazy_tracks_offset = absolute;
      if (scanner->seek_id == ID_CUES) scanner->cues_offset = absolute;
      if (scanner->seek_id == ID_CHAPTERS && !scanner->chapters_offset) scanner->chapters_offset = absolute;
      if (scanner->seek_id == ID_SEEK_HEAD && !scanner->chained_seek_head_offset) {
        scanner->chained_seek_head_offset = absolute;
      }
      if (scanner->seek_id == ID_ATTACHMENTS && !scanner->attachments_offset) scanner->attachments_offset = absolute;
    }
  }
  return true;
}

static bool load_metadata(struct scan* scanner, uint32_t expected_id, uint64_t offset) {
  struct ebml_stream* stream = &scanner->stream;
  if (!offset || offset >= stream->parents[0].end || !seek_input(scanner, offset)) {
    return fail("cannot locate late Info or Tracks through SeekHead");
  }
  stream->depth = 1;
  struct ebml_element e;
  if (ebml_stream_next(stream, &e) != 1 || e.id != expected_id || e.depth != 1 ||
      e.unknown || e.size > MAX_SEEK_METADATA) return fail("invalid SeekHead metadata target");
  uint64_t end = e.payload_offset + e.size;
  if (!dispatch(scanner, &e)) return false;
  while (wuffs_base__io_buffer__reader_position(&stream->src) < end) {
    if (scanner->probe_live && !scanner->probe_live(scanner->context)) return false;
    if (ebml_stream_next(stream, &e) != 1) return fail("incomplete SeekHead metadata target");
    if (scanner->in_track && e.depth < 3 && !finish_track(scanner)) return false;
    if (!dispatch(scanner, &e)) return false;
  }
  if (scanner->in_track && !finish_track(scanner)) return false;
  stream->depth = 1;
  return true;
}

static bool read_cue_position(struct scan* scanner, const struct ebml_element* element,
                               struct matroska_cue* cue) {
  struct ebml_stream* stream = &scanner->stream;
  uint64_t end = element->payload_offset + element->size;
  bool has_cluster = false;
  bool has_duration = false;
  bool has_state = false;
  uint64_t state = 0;
  if (!ebml_stream_enter(stream, element)) return false;
  while (wuffs_base__io_buffer__reader_position(&stream->src) < end) {
    struct ebml_element e;
    if (ebml_stream_next(stream, &e) != 1) return damage(scanner, "incomplete CueTrackPositions");
    switch (e.id) {
      case ID_CUE_TRACK:
        if (cue->track || !read_uint(scanner, &e, &cue->track) || !cue->track) {
          return damage(scanner, "invalid CueTrack");
        }
        break;
      case ID_CUE_CLUSTER_POSITION:
        if (has_cluster || !read_uint(scanner, &e, &cue->cluster_offset)) {
          return damage(scanner, "invalid CueClusterPosition");
        }
        has_cluster = true;
        break;
      case ID_CUE_DURATION: {
        // An unusable optional duration must not invalidate video Cues.
        uint64_t ticks = 0;
        if (has_duration || e.size > 8) {
          if (!skip(scanner, &e)) return false;
          cue->duration_ns = 0;
        } else {
          if (!read_uint(scanner, &e, &ticks)) return false;
          if (ticks <= INT64_MAX / scanner->scale) cue->duration_ns = ticks * scanner->scale;
        }
        has_duration = true;
        break;
      }
      case ID_CUE_CODEC_STATE:
        if (has_state || !read_uint(scanner, &e, &state)) return damage(scanner, "invalid CueCodecState");
        has_state = true;
        break;
      default:
        if (!skip(scanner, &e)) return false;
    }
  }
  if (!cue->track || !has_cluster) return damage(scanner, "CueTrackPositions lacks track or Cluster");
  if (state) cue->track = 0;
  return true;
}

static bool read_cue_point(struct scan* scanner, const struct ebml_element* element) {
  struct ebml_stream* stream = &scanner->stream;
  uint64_t end = element->payload_offset + element->size;
  size_t count = 0;
  uint64_t time = 0;
  bool has_time = false;
  if (!ebml_stream_enter(stream, element)) return false;
  while (wuffs_base__io_buffer__reader_position(&stream->src) < end) {
    struct ebml_element e;
    if (ebml_stream_next(stream, &e) != 1) return damage(scanner, "incomplete CuePoint");
    if (e.id == ID_CUE_TIME) {
      if (has_time || !read_uint(scanner, &e, &time)) return damage(scanner, "invalid CueTime");
      has_time = true;
    } else if (e.id == ID_CUE_TRACK_POSITIONS) {
      if (count == MAX_TRACKS) return damage(scanner, "too many CueTrackPositions");
      if (count == scanner->cue_capacity) {
        size_t capacity = count ? 2 * count : 16;
        struct matroska_cue* grown = realloc(scanner->cue_positions, capacity * sizeof *grown);
        if (!grown) return fail("allocating CueTrackPositions failed");
        scanner->cue_positions = grown;
        scanner->cue_capacity = capacity;
      }
      scanner->cue_positions[count] = (struct matroska_cue){0};
      if (!read_cue_position(scanner, &e, &scanner->cue_positions[count++])) return false;
    } else if (!skip(scanner, &e)) {
      return false;
    }
  }
  if (!has_time || !count || time > UINT64_MAX / scanner->scale) return damage(scanner, "invalid CuePoint");
  for (size_t i = 0; i < count; ++i) {
    struct matroska_cue* cue = &scanner->cue_positions[i];
    const struct track_entry* track = find_track(scanner, cue->track);
    if (!track || (!track->mapped && !scanner->options.any_track_cues)) continue;
    uint64_t limit = stream->parents[0].end;
    if (scanner->seekable && scanner->file_size < limit) limit = scanner->file_size;
    if (cue->cluster_offset >= limit - scanner->segment_payload_offset) {
      return damage(scanner, "CueClusterPosition outside Segment");
    }
    cue->cluster_offset += scanner->segment_payload_offset;
    cue->time_ns = time * scanner->scale;
    MS_TRACE(MKV_CUE, cue->track, cue->time_ns, cue->cluster_offset, scanner->scale);
    if (!scanner->options.on_cue(scanner->context, cue)) return false;
  }
  return true;
}

static bool read_cues(struct scan* scanner, const struct ebml_element* element) {
  struct ebml_stream* stream = &scanner->stream;
  uint64_t end = element->payload_offset + element->size;
  if (element->size > MAX_SEEK_METADATA) return fail("Cues exceeds index budget");
  if (!ebml_stream_enter(stream, element)) return false;
  while (wuffs_base__io_buffer__reader_position(&stream->src) < end) {
    struct ebml_element e;
    if (ebml_stream_next(stream, &e) != 1) return damage(scanner, "incomplete Cues");
    if (e.id == ID_CUE_POINT) {
      if (!read_cue_point(scanner, &e)) return false;
    } else if (!skip(scanner, &e)) {
      return false;
    }
  }
  scanner->loaded_cues = true;
  return true;
}

static bool ends_with(const char* s, const char* suffix) {
  size_t n = strlen(s), m = strlen(suffix);
  if (n < m) return false;
  for (size_t i = 0; i < m; ++i) {
    char c = s[n - m + i];
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (c != suffix[i]) return false;
  }
  return true;
}

static bool is_font_attachment(const struct matroska_attachment* a) {
  static const char* const mimes[] = {
      "application/x-truetype-font", "application/vnd.ms-opentype", "application/x-font-ttf",
      "application/x-font-otf", "application/x-font", "application/font-sfnt",
  };
  if (!strncmp(a->mime, "font/", 5)) return true;
  for (size_t i = 0; i < sizeof mimes / sizeof mimes[0]; ++i) {
    if (!strcmp(a->mime, mimes[i])) return true;
  }
  return ends_with(a->name, ".ttf") || ends_with(a->name, ".otf") || ends_with(a->name, ".ttc");
}

static bool read_attached_file(struct scan* scanner, const struct ebml_element* element) {
  struct ebml_stream* stream = &scanner->stream;
  uint64_t end = element->payload_offset + element->size;
  struct matroska_attachment a = {0};
  bool has_data = false;
  if (!ebml_stream_enter(stream, element)) return false;
  while (wuffs_base__io_buffer__reader_position(&stream->src) < end) {
    struct ebml_element e;
    if (ebml_stream_next(stream, &e) != 1 || e.unknown) return fail("incomplete AttachedFile");
    if (e.id == ID_FILE_NAME) {
      if (!read_string(scanner, &e, a.name, sizeof a.name)) return false;
    } else if (e.id == ID_FILE_MIME_TYPE) {
      if (!read_string(scanner, &e, a.mime, sizeof a.mime)) return false;
    } else if (e.id == ID_FILE_DATA) {
      a.data_offset = e.payload_offset;
      a.data_size = e.size;
      has_data = true;
      if (!skip(scanner, &e)) return false;
    } else if (!skip(scanner, &e)) {
      return false;
    }
  }
  if (!has_data) return true;
  a.font = is_font_attachment(&a);
  return scanner->options.on_attachment(scanner->context, &a);
}

static bool read_attachments(struct scan* scanner, const struct ebml_element* element) {
  struct ebml_stream* stream = &scanner->stream;
  uint64_t end = element->payload_offset + element->size;
  if (!ebml_stream_enter(stream, element)) return false;
  while (wuffs_base__io_buffer__reader_position(&stream->src) < end) {
    struct ebml_element e;
    if (ebml_stream_next(stream, &e) != 1 || e.unknown) return fail("incomplete Attachments");
    if (e.id == ID_ATTACHED_FILE) {
      if (!read_attached_file(scanner, &e)) return false;
    } else if (!skip(scanner, &e)) {
      return false;
    }
  }
  return true;
}

// A recurring Chapters element is a copy of the same top-level element.
// Never merge independent payloads or let repeated copies exhaust memory.
static bool read_chapters(struct scan* scanner, const struct ebml_element* e) {
  if (e->header_offset == scanner->read_chapters_offset) return skip(scanner, e);
  if (e->unknown || !e->size || e->size > MAX_SEEK_METADATA - scanner->chapters_bytes) {
    return fail("invalid or oversized Chapters");
  }
  size_t size = (size_t)e->size;
  scanner->chapters_bytes += size;
  if (scanner->stream.read_budget && size > *scanner->stream.read_budget +
      (scanner->stream.src.meta.wi - scanner->stream.src.meta.ri))
    return fail("Chapters exceeds read budget");
  uint8_t* data = malloc(size);
  if (!data) return fail("allocating Chapters failed");
  for (size_t pos = 0; pos < size;) {
    size_t n = size - pos;
    if (n > EBML_MAX_CHUNK_SIZE) n = EBML_MAX_CHUNK_SIZE;
    if ((scanner->options.cancel && *scanner->options.cancel) ||
        (scanner->probe_live && !scanner->probe_live(scanner->context)) ||
        !ebml_stream_consume(&scanner->stream, n, data + pos, NULL)) {
      free(data);
      return false;
    }
    pos += n;
  }
  if (scanner->chapters.bytes) {
    bool same = size == scanner->chapters.size && !memcmp(data, scanner->chapters.bytes, size);
    free(data);
    return same || fail("conflicting Chapters");
  }
  scanner->chapters.bytes = data;
  scanner->chapters.size = size;
  scanner->read_chapters_offset = e->header_offset;
  return true;
}

static bool start_clusters(struct scan* scanner, const struct ebml_element* first) {
  struct ebml_stream* stream = &scanner->stream;
  // Without any Info, FFmpeg uses the default TimestampScale.
  bool need_info = !scanner->info && (scanner->lazy_info_offset || scanner->options.strict);
  bool need_tracks = !scanner->tracks;
  if (need_info && !load_metadata(scanner, ID_INFO, scanner->lazy_info_offset)) return false;
  if (need_tracks && !load_metadata(scanner, ID_TRACKS, scanner->lazy_tracks_offset)) return false;
  scanner->loaded_lazy_info = need_info;
  scanner->loaded_lazy_tracks = need_tracks;
  if (!scanner->mapped_count && !scanner->options.survey) {
    return fail("missing AVC/HEVC/AAC/FLAC tracks");
  }
  bool seek_cues = scanner->options.on_cue && !scanner->cues_offset && !scanner->loaded_cues;
  bool seek_chapters = scanner->options.chapters && !scanner->chapters_offset && !scanner->chapters.bytes;
  bool need_chain = (seek_cues || seek_chapters) && scanner->chained_seek_head_offset > first->header_offset;
  if (need_chain) {
    // FFmpeg reads such a SeekHead too (matroska_parse_seekhead_entry). One
    // that does not read leaves the Cues unknown, as before.
    uint64_t chained = scanner->chained_seek_head_offset;
    scanner->chained_seek_head_offset = 0;
    if (!load_metadata(scanner, ID_SEEK_HEAD, chained)) {
      if (seek_cues) scanner->cues_offset = 0;
      if (seek_chapters || stream->io_error) return false;
    }
    stream->depth = 1;
  }
  bool need_chapters = scanner->options.chapters && !scanner->chapters.bytes && scanner->chapters_offset;
  if (need_chapters && !load_metadata(scanner, ID_CHAPTERS, scanner->chapters_offset)) return false;
  bool need_cues = scanner->options.on_cue && scanner->cues_offset && !scanner->loaded_cues;
  if (need_cues) {
    if (scanner->cues_offset >= stream->parents[0].end ||
        !seek_input(scanner, scanner->cues_offset)) return fail("invalid Cues position");
    stream->depth = 1;
    struct ebml_element cues;
    if (ebml_stream_next(stream, &cues) != 1 || cues.depth != 1 ||
        cues.id != ID_CUES || !read_cues(scanner, &cues)) {
      // FFmpeg ignores Cues it cannot parse through the SeekHead.
      if (!(scanner->damaged || stream->damaged) || stream->io_error ||
          scanner->options.strict) return fail("cannot read advertised Cues");
      if (!reset_decoders(scanner)) return false;
      scanner->loaded_cues = true;
    }
    stream->depth = 1;
  }
  // Fonts before subtitles: Attachments after the Clusters (as muxers such
  // as FFmpeg write them) are read now when the SeekHead points at them.
  bool need_attachments = scanner->options.on_attachment &&
                          !scanner->loaded_attachments && scanner->attachments_offset > first->header_offset;
  if (need_attachments) {
    struct ebml_element attachments;
    if (scanner->attachments_offset >= stream->parents[0].end ||
        !seek_input(scanner, scanner->attachments_offset)) return fail("invalid Attachments position");
    stream->depth = 1;
    if (ebml_stream_next(stream, &attachments) != 1 || attachments.depth != 1 ||
        attachments.id != ID_ATTACHMENTS || attachments.unknown) return fail("cannot read advertised Attachments");
    if (!read_attachments(scanner, &attachments)) return false;
    scanner->loaded_attachments = true;
    scanner->read_attachments_offset = scanner->attachments_offset;
    stream->depth = 1;
  }
  if (scanner->options.metadata_only) {
    scanner->stopped = true;
    return true;
  }
  uint64_t target = scanner->options.start_cluster_offset;
  if (target && target != first->header_offset) {
    if (target < first->header_offset || target >= stream->parents[0].end ||
        !seek_input(scanner, target)) return fail("invalid restart Cluster position");
    stream->depth = 1;
    struct ebml_element cluster;
    if (ebml_stream_next(stream, &cluster) != 1 || cluster.depth != 1 ||
        cluster.id != EBML_ID_CLUSTER) return fail("restart position is not a Cluster");
    scanner->clusters = true;
    scanner->cluster_offset = target;
    scanner->resync_pos = target;
    scanner->cluster_timestamp = 0;
    return ebml_stream_enter(stream, &cluster);
  }
  if ((need_info || need_tracks || need_chain || need_cues || need_attachments || need_chapters) &&
      !seek_input(scanner, first->payload_offset)) return false;
  scanner->clusters = true;
  scanner->rescan = false;
  scanner->cluster_offset = first->header_offset;
  scanner->resync_pos = first->header_offset;
  return ebml_stream_enter(stream, first);
}

static bool dispatch(struct scan* scanner, const struct ebml_element* e) {
  uint32_t id = e->id;
  size_t depth = e->depth;
  uint32_t parent = depth ? scanner->stream.parents[depth - 1].id : 0;
  if (depth == 0 && scanner->segment) {
    // FFmpeg resynchronizes when a file extends beyond its Segment.
    return damage(scanner, "data after the Matroska Segment");
  }
  if (depth == 0 && id == EBML_ID_HEADER) {
    if (scanner->header || scanner->segment) return fail("expected one EBML header");
    scanner->header = true;
    scanner->header_resync_pos = e->payload_offset + e->size;
    return ebml_stream_enter(&scanner->stream, e);
  }
  if (depth == 1 && parent == EBML_ID_HEADER) {
    if (id == EBML_ID_DOC_TYPE) {
      // The WebM survey can select both Vorbis and WebVTT. Admit the
      // corresponding subtitle-only block scan as well.
      uint8_t doc_type[8];
      bool webm = e->size == 4 && (scanner->options.survey || scanner->options.map_vorbis ||
          scanner->options.map_classic ||
          (scanner->options.subtitles && scanner->options.codec_mask == (UINT32_C(1) << MATROSKA_SUBTITLE)));
      if (scanner->doc_type || (e->size != sizeof doc_type && !webm) ||
          !ebml_stream_consume(&scanner->stream, e->size, doc_type, NULL) ||
          memcmp(doc_type, webm ? "webm" : "matroska", (size_t)e->size)) {
        return fail("expected Matroska DocType");
      }
      scanner->doc_type = true;
      return true;
    }
    if (id == ID_EBML_READ_VERSION || id == ID_DOC_TYPE_READ_VERSION ||
        id == ID_EBML_MAX_ID_LENGTH || id == ID_EBML_MAX_SIZE_LENGTH) {
      uint64_t value;
      uint64_t max = id == ID_EBML_READ_VERSION ? 1 :
                     id == ID_EBML_MAX_SIZE_LENGTH ? 8 : 4;
      if (!read_uint(scanner, e, &value) || (e->size && (!value || value > max))) {
        return fail("unsupported EBML header read version or VINT width");
      }
      return true;
    }
  }
  if (depth == 0 && id == EBML_ID_SEGMENT) {
    if (!scanner->doc_type || scanner->segment) return fail("expected one Matroska Segment");
    scanner->segment = true;
    scanner->segment_payload_offset = e->payload_offset;
    return ebml_stream_enter(&scanner->stream, e);
  }
  if (depth == 1 && parent == EBML_ID_SEGMENT) {
    switch (id) {
      case ID_SEEK_HEAD:
        if (scanner->clusters || !scanner->seekable ||
            e->size > MAX_SEEK_METADATA) return skip(scanner, e);
        return ebml_stream_enter(&scanner->stream, e);
      case ID_INFO:
        if (scanner->loaded_lazy_info && e->header_offset == scanner->lazy_info_offset) return skip(scanner, e);
        // After the first Cluster FFmpeg skips Info and Tracks. Before it, it
        // reads a second one too (as when a recovery finds them again).
        if (scanner->clusters) return skip(scanner, e);
        if (scanner->info && scanner->options.strict) return fail("duplicate Info");
        scanner->info = true;
        scanner->info_uuid_seen = false;
        // FFmpeg starts each Info from the defaults.
        scanner->scale = 1000000;
        return ebml_stream_enter(&scanner->stream, e);
      case ID_TRACKS:
        if (scanner->loaded_lazy_tracks && e->header_offset == scanner->lazy_tracks_offset) return skip(scanner, e);
        if (scanner->clusters) return skip(scanner, e);
        if (scanner->tracks && scanner->options.strict) return fail("duplicate Tracks");
        scanner->tracks = true;
        return ebml_stream_enter(&scanner->stream, e);
      case ID_CUES:
        if (!scanner->options.on_cue || scanner->loaded_cues) return skip(scanner, e);
        if (scanner->info && scanner->tracks) return read_cues(scanner, e);
        if (scanner->seekable) scanner->cues_offset = e->header_offset;
        return skip(scanner, e);
      case ID_CHAPTERS:
        if (!scanner->options.chapters) return skip(scanner, e);
        return read_chapters(scanner, e);
      case ID_ATTACHMENTS:
        if (scanner->clusters && e->header_offset != scanner->attachments_offset)
          scanner->subtitles = NULL;  // Missed by a metadata-only font survey.
        if (!scanner->options.on_attachment || e->unknown) break;
        if (scanner->loaded_attachments && e->header_offset == scanner->read_attachments_offset) return skip(scanner, e);
        if (!scanner->clusters) {
          scanner->loaded_attachments = true;
          scanner->read_attachments_offset = e->header_offset;
        }
        return read_attachments(scanner, e);
      case EBML_ID_CLUSTER:
        if (!scanner->clusters) return start_clusters(scanner, e);
        if (scanner->video && scanner->video->on_cluster_bytes) {
          const wuffs_base__io_buffer* src = &scanner->stream.src;
          if (e->header_offset >= src->meta.pos && e->header_offset - src->meta.pos < src->meta.wi) {
            size_t i = (size_t)(e->header_offset - src->meta.pos);
            scanner->video->on_cluster_bytes(scanner->video->directory, scanner->stream.file,
                e->header_offset, src->data.ptr + i, src->meta.wi - i);
          }
        }
        scanner->cluster_offset = e->header_offset;
        // RFC 9559 makes the Timestamp mandatory. FFmpeg's ebml_parse_nest
        // starts each Cluster from its default, 0, so Blocks before the
        // Timestamp, or in a Cluster without one, are timed from 0.
        scanner->cluster_timestamp = 0;
        return ebml_stream_enter(&scanner->stream, e);
    }
  }
  if (depth == 2 && parent == ID_SEEK_HEAD && id == ID_SEEK) {
    scanner->seek_has_id = false;
    scanner->seek_has_position = false;
    return ebml_stream_enter(&scanner->stream, e);
  }
  if (depth == 3 && parent == ID_SEEK) return read_seek_entry(scanner, e);
  if (depth == 2 && parent == ID_INFO && id == ID_SEGMENT_UUID && scanner->options.chapters) {
    static const uint8_t empty[16] = {0};
    uint8_t uuid[16];
    if (scanner->info_uuid_seen || e->size != sizeof uuid ||
        !ebml_stream_consume(&scanner->stream, sizeof uuid, uuid, NULL)) return fail("invalid SegmentUUID");
    wuffs_ebml__segment_uuid_decoder id_decoder;
    wuffs_base__io_buffer id_src = wuffs_base__ptr_u8__reader(uuid, sizeof uuid, true);
    if (wuffs_ebml__segment_uuid_decoder__initialize(&id_decoder, sizeof id_decoder,
                                                    WUFFS_VERSION, 0).repr ||
        wuffs_ebml__segment_uuid_decoder__decode(&id_decoder, &id_src).repr ||
        !wuffs_ebml__segment_uuid_decoder__valid(&id_decoder)) return fail("invalid SegmentUUID");
    scanner->info_uuid_seen = true;
    if (memcmp(scanner->chapters.uuid, empty, sizeof uuid) &&
        memcmp(scanner->chapters.uuid, uuid, sizeof uuid)) return fail("conflicting SegmentUUID");
    memcpy(scanner->chapters.uuid, uuid, sizeof uuid);
    return true;
  }
  if (depth == 2 && parent == ID_INFO && id == 0x4489 && scanner->options.info_duration) {
    double duration;
    if (!read_float(scanner, e, &duration)) return fail("invalid Duration");
    *scanner->options.info_duration = duration;
    return true;
  }
  if (depth == 2 && parent == ID_INFO && id == ID_TIMESTAMP_SCALE) {
    // As in FFmpeg, a later TimestampScale replaces an earlier one.
    if ((scanner->has_scale && scanner->options.strict) || !read_uint(scanner, e, &scanner->scale)) {
      return fail("duplicate or invalid TimestampScale");
    }
    if (!scanner->scale && scanner->options.strict) return fail("zero TimestampScale");
    // An empty or zero one means the default, as in FFmpeg.
    if (!e->size || !scanner->scale) scanner->scale = 1000000;
    scanner->has_scale = true;
    if (scanner->options.timestamp_scale) *scanner->options.timestamp_scale = scanner->scale;
    return true;
  }
  if (depth == 2 && parent == ID_TRACKS && id == ID_TRACK_ENTRY) {
    scanner->in_track = true;
    release_entry(&scanner->current);
    scanner->current = (struct track_entry){
        .enabled = true, .time_scale = 1.0,
        .track = {.channels = 1, .sampling_frequency = 8000, .flag_default = true,
                  .language = "eng", .colour_matrix = 2, .colour_transfer = 2,
                  .colour_primaries = 2}};
    return ebml_stream_enter(&scanner->stream, e);
  }
  if (scanner->in_track && depth == 3 && parent == ID_TRACK_ENTRY && id == HDR_MKV_ID_VIDEO) {
    if (e->unknown) return fail("unknown-size Video element");
    return ebml_stream_enter(&scanner->stream, e);
  }
  if (scanner->in_track && ((depth == 4 && parent == HDR_MKV_ID_VIDEO) ||
                            (depth == 5 && parent == HDR_MKV_ID_COLOUR) ||
                            (depth == 6 && parent == HDR_MKV_ID_MASTERING))) {
    return colour_field(scanner, e, parent);
  }
  if ((depth == 3 && parent == ID_TRACK_ENTRY && scanner->in_track) ||
      (depth == 4 && parent == ID_AUDIO && scanner->in_track)) {
    return track_field(scanner, e);
  }
  if (depth >= 4 && scanner->in_track &&
      (scanner->options.allow_header_stripping || scanner->options.allow_zlib)) {
    struct track_entry* t = &scanner->current;
    struct matroska_content_encodings* content = &t->content;
    if (depth == 4 && parent == ID_CONTENT_ENCODINGS && id == ID_CONTENT_ENCODING) {
      if (content->count == MATROSKA_MAX_ENCODINGS) {
        t->unsupported = true;
        content->error = "more than four ContentEncodings";
        return skip(scanner, e);
      }
      content->encoding[content->count++] = (struct matroska_content_encoding){.scope = 1};
      return ebml_stream_enter(&scanner->stream, e);
    }
    if (!content->count) return skip(scanner, e);
    struct matroska_content_encoding* encoding = &content->encoding[content->count - 1];
    if (depth == 5 && parent == ID_CONTENT_ENCODING) {
      switch (id) {
        case ID_CONTENT_ENCODING_ORDER: return read_uint(scanner, e, &encoding->order);
        case ID_CONTENT_ENCODING_SCOPE: return read_uint(scanner, e, &encoding->scope);
        case ID_CONTENT_ENCODING_TYPE: return read_uint(scanner, e, &encoding->type);
        case ID_CONTENT_COMPRESSION: return ebml_stream_enter(&scanner->stream, e);
      }
      // ContentEncryption is told by ContentEncodingType 1.
      return skip(scanner, e);
    }
    if (depth == 6 && parent == ID_CONTENT_COMPRESSION) {
      if (id == ID_CONTENT_COMP_ALGO) return read_uint(scanner, e, &encoding->algo);
      if (id == ID_CONTENT_COMP_SETTINGS) {
        uint8_t* settings = matroska_content_settings(content, e->size);
        if (!settings) {
          t->unsupported = true;
          return skip(scanner, e);
        }
        return ebml_stream_consume(&scanner->stream, e->size, settings, NULL);
      }
    }
    return skip(scanner, e);
  }
  if (depth == 2 && parent == EBML_ID_CLUSTER) {
    switch (id) {
      case ID_TIMESTAMP:
        // As in FFmpeg, a repeated Timestamp replaces the first.
        if (!read_uint(scanner, e, &scanner->cluster_timestamp)) return false;
        MS_TRACE(MKV_TIMESTAMP, scanner->cluster_offset, scanner->cluster_timestamp, scanner->scale, 0);
        return true;
      case ID_SIMPLE_BLOCK:
        scanner->group.has_block = false;
        scanner->group.count = 0;
        scanner->group.video_laces = false;
        return read_block(scanner, e, &scanner->group) &&
               emit_packets(scanner, &scanner->group);
      case ID_BLOCK_GROUP:
        scanner->in_group = true;
        scanner->group.damaged = false;
        scanner->group.has_block = false;
        scanner->group.count = 0;
        scanner->group.video_laces = false;
        scanner->group.has_reference = false;
        scanner->group.unsupported = false;
        scanner->group.has_codec_state = false;
        scanner->group.has_padding = false;
        scanner->group.padding = 0;
        scanner->group.has_duration = false;
        scanner->group.duration = 0;
        return ebml_stream_enter(&scanner->stream, e);
      case ID_ENCRYPTED_BLOCK:
        // FFmpeg's syntax does not know this deprecated element, so it skips
        // it; its frames, encrypted, could not be decoded anyway.
        return skip(scanner, e);
    }
  }
  if (depth == 3 && parent == ID_BLOCK_GROUP && scanner->in_group) {
    if (id == ID_BLOCK) {
      if (read_block(scanner, e, &scanner->group)) return true;
      if (!scanner->damaged || scanner->options.strict) return false;
      // Finish the group, then recover from its last element.
      scanner->damaged = false;
      scanner->group.damaged = true;
      scanner->group.count = 0;
      uint64_t position = wuffs_base__io_buffer__reader_position(&scanner->stream.src);
      uint64_t end = e->payload_offset + e->size;
      return position <= end && skip_bytes(scanner, end - position);
    }
    if (id == ID_REFERENCE_BLOCK) scanner->group.has_reference = true;
    if (id == ID_DISCARD_PADDING) {
      uint64_t bits;
      // FFmpeg keeps the last DiscardPadding.
      if ((scanner->group.has_padding && scanner->options.strict) ||
          !ebml_stream_read_number(&scanner->stream, e->size, EBML_INT, &bits)) {
        return fail("duplicate or invalid DiscardPadding");
      }
      memcpy(&scanner->group.padding, &bits, sizeof bits);
      scanner->group.has_padding = true;
      return true;
    }
    if (id == ID_BLOCK_ADDITIONS) {
      scanner->group.unsupported = true;
    }
    if (id == ID_CODEC_STATE) scanner->group.has_codec_state = true;
    if (id == ID_BLOCK_DURATION) {
      // FFmpeg keeps the last BlockDuration.
      if ((scanner->group.has_duration && scanner->options.strict) ||
          !read_uint(scanner, e, &scanner->group.duration)) {
        return fail("duplicate or invalid BlockDuration");
      }
      scanner->group.has_duration = true;
      return true;
    }
  }
  if (e->unknown) return damage(scanner, "unknown-size element outside its Matroska path");
  return skip(scanner, e);
}

// After damage: a Wuffs error status disables its decoder.
static bool reset_decoders(struct scan* scanner) {
  struct ebml_stream* stream = &scanner->stream;
  scanner->damaged = false;
  stream->damaged = false;
  if (wuffs_ebml__decoder__initialize(&stream->decoder, sizeof stream->decoder,
                                      WUFFS_VERSION, 0).repr ||
      wuffs_ebml__block_decoder__initialize(&scanner->block, sizeof scanner->block,
                                            WUFFS_VERSION, 0).repr) {
    return fail("cannot reinitialize the EBML decoders");
  }
  wuffs_ebml__decoder__set_lenient_element_ids(&stream->decoder, true);
  return true;
}

// The elements that FFmpeg's matroskadec syntax accepts at their level
// once the Clusters begin: a recovery searches from one byte after the last
// of them (MatroskaDemuxContext.resync_pos).
static void note_element(struct scan* scanner, const struct ebml_element* e) {
  if (!scanner->clusters) return;
  uint32_t parent = e->depth ? scanner->stream.parents[e->depth - 1].id : 0;
  bool known = e->id == 0xEC || e->id == 0xBF;  // Void, CRC-32.
  if (e->depth == 1 && parent == EBML_ID_SEGMENT) {
    known |= e->id == ID_SEEK_HEAD || e->id == ID_INFO || e->id == ID_TRACKS ||
             e->id == ID_CUES || e->id == 0x1254C367 || e->id == ID_ATTACHMENTS ||
             e->id == ID_CHAPTERS || e->id == EBML_ID_CLUSTER;
  } else if (e->depth == 2 && parent == EBML_ID_CLUSTER) {
    // SimpleBlock, BlockGroup, Timestamp, Position, PrevSize.
    known |= e->id == ID_SIMPLE_BLOCK || e->id == ID_BLOCK_GROUP || e->id == ID_TIMESTAMP ||
             e->id == 0xA7 || e->id == 0xAB;
  } else if (e->depth == 3 && parent == ID_BLOCK_GROUP) {
    known |= e->id == ID_BLOCK || e->id == ID_BLOCK_ADDITIONS || e->id == ID_BLOCK_DURATION ||
             e->id == ID_DISCARD_PADDING || e->id == ID_REFERENCE_BLOCK || e->id == ID_CODEC_STATE;
  } else {
    known = false;
  }
  if (known) scanner->resync_pos = e->header_offset;
}

// FFmpeg's matroska_resync: search the input from one byte after the
// recovery point for a Top-Level Element ID and continue there inside a
// Segment of unknown size. The end of the input ends the scan cleanly.
static bool recover(struct scan* scanner) {
  scanner->video = scanner->subtitles = NULL;
  struct ebml_stream* stream = &scanner->stream;
  uint64_t from = (scanner->clusters ? scanner->resync_pos : scanner->header_resync_pos) + 1;
  uint64_t position = wuffs_base__io_buffer__reader_position(&stream->src);
  if (!reset_decoders(scanner)) return false;
  if (scanner->seekable) {
    if (from > scanner->file_size) from = scanner->file_size;
    if (!seek_input(scanner, from)) return false;
  } else if (from > position && !ebml_stream_consume(stream, from - position, NULL, NULL)) {
    // A pipe cannot go back: search from where the reader is.
    scanner->ended = !stream->io_error;
    return !stream->io_error;
  }
  uint64_t found;
  int result = ebml_stream_resync(stream, true, &found);
  if (result < 0) return fail("cannot read the input to resynchronize");
  if (scanner->options.resyncs) ++*scanner->options.resyncs;
  scanner->in_group = false;
  // FFmpeg keeps a TrackEntry cut short by damage, with what it has read.
  if (scanner->in_track && !finish_track(scanner)) return false;
  if (!result) {
    scanner->ended = true;
    return true;
  }
  fprintf(stderr, EBML_STREAM_TOOL_NAME ": resynchronized at offset %" PRIu64 "\n", found);
  if (scanner->clusters) {
    scanner->resync_pos = found;
  } else {
    scanner->header_resync_pos = found + 4;
    scanner->rescan = true;
    scanner->rescan_end = 0;
  }
  return true;
}

static bool init_file_size(struct scan* scanner, FILE* input) {
  if (file_tell(input) < 0 || file_seek(input, 0, SEEK_END)) return true;
  file_offset_t end = file_tell(input);
  if (file_seek(input, 0, SEEK_SET)) return fail("cannot return to start of Matroska file");
  if (end < 0) return true;
  scanner->file_size = (uint64_t)end;
  scanner->seekable = true;
  return true;
}

// The optional playback probe cannot infer absence from a SeekHead. Walk
// all Segment children, including late and recurring Chapters. Ignore
// directory offsets and skip packet contents, even in unsized Clusters.
static bool probe_skip(struct scan* scanner, const struct ebml_element* e) {
  struct ebml_stream* stream = &scanner->stream;
  if (e->unknown || e->payload_offset > scanner->file_size ||
      e->size > scanner->file_size - e->payload_offset) return false;
  if (e->size <= stream->src.meta.wi - stream->src.meta.ri) return skip(scanner, e);
  return seek_input(scanner, e->payload_offset + e->size);
}

bool matroska_probe_chapters(FILE* input, struct matroska_chapter_data* result,
                             bool (*live)(void*), void* context) {
  return matroska_probe_limited(input, result, live, context, NULL, false);
}

bool matroska_probe_limited(FILE* input, struct matroska_chapter_data* result,
                            bool (*live)(void*), void* context,
                            size_t* read_budget, bool identity_only) {
  if (!input || !result || result->bytes) return false;
  struct scan* scanner = calloc(1, sizeof *scanner);
  if (!scanner) return false;
  scanner->options.survey = true;  // Matroska or WebM.
  scanner->options.chapters = result;
  scanner->probe_live = live;
  scanner->context = context;
  struct ebml_stream* stream = &scanner->stream;
  // Keep speculative read-ahead small when skipping large Clusters. Bound
  // header work even on hostile runs of tiny Void or unknown-size children.
  bool ok = ebml_stream_init(stream, input, 256) && init_file_size(scanner, input) &&
            scanner->seekable;
  wuffs_ebml__decoder__set_lenient_element_ids(&stream->decoder, true);
  stream->read_budget = read_budget;
  // Each header consumes at least two bytes. The 64 KiB identity budget
  // therefore always wins before this bound. A tighter first-pass element
  // cap could silently miss an ambiguous UUID after a long run of tiny Void.
  unsigned remaining = read_budget ? (1U << 19) : (1U << 24);
  while (ok) {
    if ((live && !live(context)) || !remaining--) {
      ok = false;
      break;
    }
    struct ebml_element e;
    int next = ebml_stream_next(stream, &e);
    if (next != 1) {
      ok = next == 0 && scanner->segment;
      break;
    }
    if (identity_only && scanner->info && e.depth < 2) break;
    if (e.depth == 1 && stream->parents[0].id == EBML_ID_SEGMENT) {
      if (e.id == EBML_ID_CLUSTER && e.unknown) {
        ok = ebml_stream_enter(stream, &e);
        continue;
      }
      if (e.id != ID_INFO && (identity_only || e.id != ID_CHAPTERS)) {
        ok = probe_skip(scanner, &e);
        continue;
      }
    }
    if (e.depth == 2 && stream->parents[1].id == EBML_ID_CLUSTER) {
      ok = probe_skip(scanner, &e);
      continue;
    }
    ok = dispatch(scanner, &e);
  }
  if (ok) *result = scanner->chapters;
  else free(scanner->chapters.bytes);
  free(scanner);
  return ok;
}

bool matroska_scan_with_options(FILE* input, const struct matroska_scan_options* options,
                                void* context, matroska_track_callback on_track,
                                matroska_packet_callback on_packet) {
  return matroska_scan_with_observers(input, options, context, on_track, on_packet, NULL, NULL);
}

static bool scan_with_policy(FILE* input, const struct matroska_scan_options* options,
    void* context, matroska_track_callback on_track, matroska_packet_callback on_packet,
    struct matroska_observer* video, struct matroska_observer* subtitles, const bool* preroll) {
  if (video) video->complete = false;
  if (subtitles) subtitles->complete = false;
  if (!options || !on_track || (!on_packet && !options->metadata_only) ||
      (options->survey && !options->metadata_only) ||
      (options->chapters && options->chapters->bytes)) {
    return fail("missing scan options or required callbacks");
  }
  struct scan* scanner = calloc(1, sizeof *scanner);
  if (!scanner) return fail("allocating scanner failed");
  scanner->context = context;
  scanner->on_track = on_track;
  scanner->on_packet = on_packet;
  scanner->scale = 1000000;
  scanner->options = *options;
  MS_TRACE(MKV_SCAN, options->only_track, options->start_cluster_offset,
           options->chunk_size, options->read_payloads);
  MS_TRACE(MKV_SCAN_FLAGS, options->metadata_only, options->survey, options->strict, options->sparse_blocks);
  bool ok = ebml_stream_init(&scanner->stream, input, options->chunk_size) &&
            init_file_size(scanner, input);
  if (ok) {
    scanner->options.bulk_survey = options->bulk_survey && options->read_payloads &&
        scanner->seekable && options->only_track && !options->sparse_blocks &&
        !options->read_budget && !options->start_cluster_offset &&
        options->chunk_size == EBML_MAX_CHUNK_SIZE;
    if (scanner->options.bulk_survey && !options->max_packets && !options->metadata_only &&
        options->allow_header_stripping && options->allow_zlib) {
      if (video && video->number && video->on_track && video->on_packet) scanner->video = video;
      if (subtitles && subtitles->on_track && subtitles->on_packet) scanner->subtitles = subtitles;
    }
    // A selected video restart may lend packets in the range it already
    // consumes. skip_bytes reads every such payload in full (up to
    // EBML_MAX_CHUNK_SIZE). An observer cannot induce extra I/O.
    if (!video && subtitles && subtitles->source == input &&
        subtitles->on_track && subtitles->on_packet && options->start_cluster_offset &&
        options->only_track && options->read_payloads && options->allow_inband_avc &&
        !options->metadata_only && !options->sparse_blocks && scanner->seekable)
      scanner->subtitles = subtitles;
#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
    if (preroll && *preroll && options->read_payloads && scanner->seekable && options->only_track &&
        !options->sparse_blocks && !options->read_budget && !options->max_packets &&
        !options->metadata_only && options->chunk_size == EBML_MAX_CHUNK_SIZE) {
      scanner->preroll = preroll;
      scanner->options.bulk_survey = true;
    }
#else
    (void)preroll;
#endif
    scanner->stream.read_budget = options->read_budget;
    scanner->stream.read_live = options->read_live;
    scanner->stream.read_context = options->read_context;
    struct ebml_element e;
    ok = !wuffs_ebml__block_decoder__initialize(
        &scanner->block, sizeof scanner->block, WUFFS_VERSION, 0).repr;
    wuffs_ebml__decoder__set_lenient_element_ids(&scanner->stream.decoder, !options->strict);
    int next = -1;
    while (ok && !scanner->stopped && !(options->cancel && *options->cancel)) {
#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
      if (scanner->preroll && !*scanner->preroll) finish_preroll(scanner);
#endif
      struct ebml_stream* stream = &scanner->stream;
      uint64_t position = wuffs_base__io_buffer__reader_position(&stream->src);
      if (scanner->rescan && scanner->rescan_end && position >= scanner->rescan_end) {
        // After a recovery before the first Cluster, FFmpeg finds the next
        // Top-Level Element by searching again.
        if (scanner->in_track) ok = finish_track(scanner);
        if (ok) ok = recover(scanner);
        if (!ok || scanner->ended) break;
      }
      next = ebml_stream_next(stream, &e);
      if (next == 0) break;
      ok = next == 1;
      if (ok && scanner->rescan && !scanner->rescan_end && e.depth == 1) {
        scanner->rescan_end = e.unknown ? UINT64_MAX : e.payload_offset + e.size;
      }
      if (ok && scanner->in_track && e.depth < 3) ok = finish_track(scanner);
      if (ok && scanner->in_group && e.depth < 3) ok = finish_group(scanner);
      if (ok) note_element(scanner, &e);
      if (ok && !scanner->stopped) ok = dispatch(scanner, &e);
      // Only inside a Matroska document: other files fail at once.
      if (!ok && (scanner->damaged || stream->damaged) && !stream->io_error && !options->strict &&
          scanner->doc_type) {
        ok = recover(scanner);
        if (scanner->ended) break;
      }
    }
    if (scanner->ended) next = 0;
    if (ok && next == 0 && !scanner->stopped) {
      if (scanner->in_track) ok = finish_track(scanner);
      if (ok && scanner->in_group) {
        ok = finish_group(scanner);
        // A damaged last BlockGroup is dropped: nothing follows it.
        if (!ok && scanner->damaged && !options->strict) ok = true;
      }
      if (ok && (!scanner->segment || (!scanner->mapped_count && !options->survey))) {
        ok = fail("missing Matroska Segment or AVC/HEVC/AAC/FLAC tracks");
      }
      if (ok && options->start_cluster_offset && !scanner->clusters) {
        ok = fail("file has no Cluster for the requested restart");
      }
    } else if (!scanner->stopped) {
      ok = false;
    }
  }
  if (ok && !scanner->stopped && !scanner->ended && scanner->clusters &&
      !scanner->damaged && !scanner->stream.damaged && !scanner->stream.io_error) {
    if (scanner->video) scanner->video->complete = true;
    if (scanner->subtitles && !options->start_cluster_offset) scanner->subtitles->complete = true;
  }
  MS_TRACE(MKV_SCAN_END, ok, scanner->stopped, scanner->damaged, scanner->stream.io_error);
  release_entry(&scanner->current);
  for (size_t i = 0; i < scanner->numbers.count; ++i) {
    matroska_codec_track_free(&scanner->tracks_by_number[i].track);
  }
  free(scanner->numbers.data);
  free(scanner->tracks_by_number);
  free(scanner->cue_positions);
  if (ok && options->chapters) {
    *options->chapters = scanner->chapters;
  } else {
    free(scanner->chapters.bytes);
  }
  free(scanner->data);
#if defined(_WIN32) && defined(WUFFS_VP9_VIEWER)
  interleave_end(scanner->shared_input);
  refill_close(&scanner->pair);
  free(scanner->bulk);
#endif
  free(scanner);
  return ok;
}

bool matroska_scan_with_observers(FILE* input, const struct matroska_scan_options* options,
    void* context, matroska_track_callback on_track, matroska_packet_callback on_packet,
    struct matroska_observer* video, struct matroska_observer* subtitles) {
  return scan_with_policy(input, options, context, on_track, on_packet, video, subtitles, NULL);
}

bool matroska_scan_preroll(FILE* input, const struct matroska_scan_options* options,
    void* context, matroska_track_callback on_track, matroska_packet_callback on_packet,
    const bool* active) {
  return scan_with_policy(input, options, context, on_track, on_packet, NULL, NULL, active);
}

bool matroska_scan(FILE* input, size_t chunk_size, void* context,
                   matroska_track_callback on_track,
                   matroska_packet_callback on_packet) {
  const struct matroska_scan_options options = {.chunk_size = chunk_size};
  return matroska_scan_with_options(input, &options, context, on_track, on_packet);
}

bool matroska_avc_aac_scan(FILE* input, size_t chunk_size, void* context,
                           matroska_track_callback on_track,
                           matroska_packet_callback on_packet) {
  return matroska_scan(input, chunk_size, context, on_track, on_packet);
}

#ifdef WUFFS_VP9_VIEWER
#include "matroska_cluster_seek.inc"
#endif
