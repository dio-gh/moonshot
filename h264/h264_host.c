#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#define WUFFS_IMPLEMENTATION
#ifdef H264_HOST_SHARED_WUFFS
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__H264
#else
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#endif
#include "wuffs-h264.c"

#include "h264_host.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef SRWLOCK host_lock;
typedef CONDITION_VARIABLE host_cond;
typedef HANDLE host_thread;
#define LOCK_INIT(l) InitializeSRWLock(l)
#define LOCK(l) AcquireSRWLockExclusive(l)
#define UNLOCK(l) ReleaseSRWLockExclusive(l)
#define COND_INIT(c) InitializeConditionVariable(c)
#define COND_WAIT(c, l) SleepConditionVariableSRW(c, l, INFINITE, 0)
#define COND_BROADCAST(c) WakeAllConditionVariable(c)
#else
#include <pthread.h>
typedef pthread_mutex_t host_lock;
typedef pthread_cond_t host_cond;
typedef pthread_t host_thread;
#define LOCK_INIT(l) pthread_mutex_init(l, NULL)
#define LOCK(l) pthread_mutex_lock(l)
#define UNLOCK(l) pthread_mutex_unlock(l)
#define COND_INIT(c) pthread_cond_init(c, NULL)
#define COND_WAIT(c, l) pthread_cond_wait(c, l)
#define COND_BROADCAST(c) pthread_cond_broadcast(c)
#endif

enum { SLOTS_MAX = 64, REFS_MAX = 32, NO_SLOT = -1, THREADS_MAX = 32, JOBS_MAX = THREADS_MAX + 2, RETIRED_MAX = 4,
       GROUPS_MAX = 8, PAIRS_MAX = 256, SLICERS_MAX = 32 };

typedef struct {
  uint8_t ref[2];       // Per field, top then bottom: 0 unused for reference,
                        // 1 short-term, 2 long-term. Frames mark both alike.
  uint8_t fields;       // Decoded fields: 1 top, 2 bottom, 3 both.
  bool coded_fields;    // Decoded as field pictures.
  bool bottom_first;    // The first decoded field is the bottom field.
  bool pairing;         // A first field whose second field may follow.
  bool unpaired;        // A field without its second field, for output.
  bool waiting;         // Needed for output.
  bool metadata_only;   // Discarded before a seek target.
  unsigned decoding;    // Jobs that write the slot.
  bool non_existing;
  unsigned held;        // Output pictures the caller has not released.
  unsigned readers;     // Jobs that read the slot as a reference.
  uint32_t frame_num;
  uint32_t long_idx;
  int32_t poc, top, bottom;
  int64_t pts;
  uint64_t tag;
  bool idr;
  int64_t decode_ns, submit_ns;
  uint64_t second_tag;  // The access unit of the second field (tag otherwise).
  bool interlaced;      // frame_mbs_only_flag 0 in its SPS.
  bool idr_mmco5;       // A first field with memory_management_control_operation 5.
  bool tainted;         // Strict mode: possibly unlike a decode from further back.
  // The VUI colour description of the SPS the picture was decoded with: an
  // IDR may activate an SPS with other colour before earlier pictures are
  // output (H.264 7.4.1.2.1; FFmpeg keeps each frame's own).
  bool full_range, range_present;
  unsigned matrix, primaries, transfer;
} slot_info;

typedef struct {
  uint8_t* data;
  size_t size;
} saved_nal;

#define NO_SCALE 0x7FFFFFFF

static int clip_poc_diff(int64_t diff) {
  return diff < -128 ? -128 : diff > 127 ? 127 : (int)diff;
}

// DistScaleFactor of clause 8.4.1.2.3 for the current picture between pic0
// and pic1, or NO_SCALE when DiffPicOrderCnt(pic1, pic0) is 0. Implicit
// weights (8.4.2.3.1) use the same factor.
static int dist_scale(int32_t cur, int32_t poc0, int32_t poc1) {
  int td = clip_poc_diff((int64_t)poc1 - poc0);
  if (!td) return NO_SCALE;
  int tb = clip_poc_diff((int64_t)cur - poc0);
  int tx = (16384 + abs(td) / 2) / td;
  int scale = (tb * tx + 32) >> 6;
  return scale < -1024 ? -1024 : scale > 1023 ? 1023 : scale;
}

// Everything a worker needs to decode one slice.
typedef struct {
  size_t offset, length;  // RBSP bytes in the job's data.
  uint8_t nal_type, nal_ref_idc, type;
  uint8_t count[2];
  int8_t list[2][REFS_MAX];
  int32_t poc[2][REFS_MAX];
  uint8_t long_term[2][REFS_MAX];
  bool implicit;
  bool temporal;  // Temporal direct prediction.
  int8_t col;     // RefPicList1[0]: a slot, plus 64 for a bottom field.
  bool col_short;
  // MBAFF: the field picture order counts of the references (top, bottom)
  // and of the current frame, for the field macroblocks.
  bool mbaff;
  int32_t fpoc[2][REFS_MAX][2];
  int32_t cur_fpoc[2];
  bool col_fields;  // The colocated slot was decoded as fields.
  uint8_t col_parity;
  unsigned x264_build;  // h264_host.x264_build when the slice came.
  uint8_t plane;  // colour_plane_id (separate colour planes), else 0.
  uint32_t first_mb;  // first_mb_in_slice.
} slice_job;

typedef enum { JOB_FREE, JOB_BUILDING, JOB_QUEUED, JOB_RUNNING, JOB_DONE } job_state;

typedef struct {
  job_state state;
  uint64_t sequence;  // Decode order.
  int slot;
  bool field;         // A field picture, of parity bottom.
  unsigned bottom;
  unsigned planes;    // 3 with separate colour planes, else 1.
  int32_t cur_poc;
  uint64_t refs;      // Slots read by the picture.
  bool metadata_ref;  // A list entry has no pixels or motion data.
  uint8_t* data;
  size_t size, capacity;
  slice_job* slices;
  unsigned nslices, slice_capacity;
  const char* error;
  int64_t queued_ns, start_ns;  // host_now_ns when queued and when started.
} picture_job;

typedef struct h264_host h264_host;

// A monotonic clock in nanoseconds.
static int64_t host_now_ns(void) {
#ifdef _WIN32
  // Playback, reverse prefetch and preview can create hosts concurrently.
  // Never publish a process-global conversion factor at host creation.
  LARGE_INTEGER c, f;
  if (!QueryPerformanceFrequency(&f) || !QueryPerformanceCounter(&c) || f.QuadPart <= 0) return 0;
  return (int64_t)((double)c.QuadPart * (1e9 / (double)f.QuadPart));
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
#endif
}

// A picture's deblocking on a second thread (split.wuffs): the worker's
// decoder exports each finished macroblock row into a ring of rows, and
// the deblocker's own decoder filters them in order, writes the final lines
// to the arena and publishes the picture's progress. Guarded by lock.
typedef struct {
  wuffs_h264__decoder* dec;
  uint64_t param_generation;
  host_thread thread;
  bool started;
  host_lock lock;
  host_cond cond;
  bool quit;
  bool active;  // A picture is being split.
  const picture_job* job;
  wuffs_base__slice_u8 arena;
  uint8_t* side;  // ring rows of row_bytes each.
  size_t side_capacity, row_bytes;
  unsigned ring;
  unsigned exported, deblocked;  // Rows of the current picture.
  const char* error;
  // MBAFF frames (pairs): side holds every pair row of the picture, and the
  // decoders of its slice groups fill in their pair columns (cols counts
  // them per pair row) in any order. A pair row is deblocked once complete.
  // producers_done: every slice group ended; stuck: then a pair row stayed
  // incomplete (slices leave a gap or overlap).
  bool pairs;
  unsigned npairs, wmbs;
  unsigned cols[PAIRS_MAX];
  bool producers_done, stuck;
} deblocker;

// A slice group of an MBAFF split picture on another thread (split.wuffs
// begin_slice_group!): its own decoder decodes a run of the picture's slices
// and exports the pair columns it decodes to the deblocker of the worker
// that took it from the host's pool. Guarded by lock.
struct worker;
typedef struct {
  struct worker* w;  // While taken.
  bool taken;  // Guarded by the host's lock.
  wuffs_h264__decoder* dec;
  uint64_t param_generation;
  host_thread thread;
  bool started;
  host_lock lock;
  host_cond cond;
  bool quit, posted, done;
  bool low_priority;
  const picture_job* job;
  unsigned first, end;  // Slice indices [first, end) of the job.
  wuffs_base__slice_u8 arena, motion;
  const char* error;
  bool gap;
  uint32_t mbs;  // Macroblocks it decoded.
} slicer;

// A picture's reconstruction on a third thread (split.wuffs): the worker's
// decoder only parses, into a ring of rows of macroblock records, and the
// reconstructor's own decoder reconstructs them in order and hands its rows
// to the deblocker. Guarded by lock.
typedef struct {
  wuffs_h264__decoder* dec;
  uint64_t param_generation;
  uint8_t* rbsp;
  size_t rbsp_capacity;
  host_thread thread;
  bool started;
  host_lock lock;
  host_cond cond;
  bool quit;
  bool active;
  const picture_job* job;
  wuffs_base__slice_u8 arena;
  uint8_t* rec;  // ring rows of row_bytes each.
  size_t rec_capacity, row_bytes;
  unsigned ring;
  unsigned parsed, built;  // Rows of the current picture.
  const char* error;
} reconstructor;

typedef struct worker {
  h264_host* host;
  wuffs_h264__decoder* dec;
  uint64_t param_generation;
  uint8_t* rbsp;
  size_t rbsp_capacity;
  host_thread thread;
  bool started;
  deblocker* db;  // NULL without split deblocking.
  reconstructor* rc;  // NULL without split reconstruction.
  slicer* sl[GROUPS_MAX - 1];  // Slicers taken for the current picture.
  unsigned nslicers;
  int64_t prof_refwait_ns;  // H264_HOST_PROF only.
  unsigned prof_refwaits;
} worker;

struct h264_host {
  wuffs_h264__decoder* dec;  // Parses headers on the calling thread.
  unsigned threads, extra_outputs;
  saved_nal sps[32], pps[256];
  uint64_t param_generation;

  // Geometry of the allocated arena.
  unsigned sps_id, wmbs, hmbs, mbs;
  unsigned bit_depth;  // Samples above 8 bits take two bytes.
  unsigned max_bit_depth;  // h264_host_set_max_bit_depth.
  bool allow_444;  // h264_host_set_allow_444.
  bool allow_422;  // h264_host_set_allow_422.
  bool low_priority;
  // The x264 build named by the stream's SEI version string, or 0. It stays
  // across resets: x264 writes it once, before the first picture.
  unsigned x264_build;
  h264_sei_hook sei_hook;  // h264_host_set_sei_hook.
  void* sei_context;
  unsigned chroma_format;
  // 3 with separate_colour_plane_flag (4:4:4 coded as three colour planes,
  // each with its own motion arena), else 1.
  unsigned planes;
  // Chroma samples per macroblock and plane in the arena: 64 for 4:2:0 and
  // monochrome, 128 for 4:2:2, 256 for 4:4:4.
  unsigned chroma_mb;
  unsigned crop[4];
  size_t frame_bytes, y_size, c_size;
  unsigned nslots, dpb_frames, reorder, max_refs;
  uint8_t* arena;
  size_t arena_size;
  uint8_t* motion;
  size_t motion_size;  // Per colour plane: planes follow each other.
  slot_info slot[SLOTS_MAX];
  bool full_range;
  bool range_present;
  unsigned matrix, primaries, transfer, sar_width, sar_height;

  // Picture order count and frame_num state.
  bool have_sequence;
  int32_t prev_poc_msb, prev_poc_lsb;
  uint32_t prev_frame_num_offset, prev_frame_num, prev_ref_frame_num;
  bool prev_mmco5;
  int32_t max_long_idx;  // -1 when there are no long-term frame indices.

  // The access unit and picture being parsed.
  bool unit_open;
  char unit_type;  // First parsed slice of this access unit, for diagnostics.
  int64_t unit_pts;
  uint64_t unit_tag;
  uint64_t preroll;
  bool preroll_b, preroll_conflict;
  uint32_t unit_recovery;  // The access unit's recovery point SEI (sei.wuffs), or 0.

  // Strict mode (h264_host_set_strict) after a start at a non-IDR I picture.
  // hidden bounds the earlier short-term reference frames a decode from
  // further back could still hold. With a recovery point SEI whose
  // exact_match_flag is set, pictures from the recovery point (frame_num
  // recovery_frame) on in output order are exact (H.264 D.2.8).
  bool strict, strict_active, strict_unsafe, strict_sei, strict_recovered;
  unsigned strict_hidden;
  uint32_t strict_recovery_frame;
  int32_t strict_recovery_poc;
  int cur;  // Slot or NO_SLOT.
  picture_job* job;
  unsigned cur_planes;  // Separate colour planes: bit k when plane k began.
  unsigned cur_zero;  // Bit k when a slice of plane k with first_mb_in_slice 0 came.
  bool cur_idr, cur_mmco5;
  unsigned cur_nal_ref_idc;
  uint32_t cur_frame_num, cur_frame_num_offset;
  int32_t cur_poc_msb, cur_poc_lsb;
  unsigned cur_mmco_count;
  uint8_t cur_mmco_op[72];
  uint32_t cur_mmco_v1[72], cur_mmco_v2[72];
  bool cur_long_term_reference;
  bool cur_adaptive;
  uint32_t max_frame_num;
  // Field pictures: the current picture is a field of parity cur_bottom,
  // and the second field of its slot when cur_second. pending is the slot
  // of a first field whose second field may come next.
  bool cur_field, cur_second;
  unsigned cur_bottom;
  int32_t cur_field_poc;
  int pending;
  bool pending_ref;
  unsigned workers_ready;  // Pool entries initialized by the parsing thread.
  bool workers_failed;

  // Output queue in output order.
  int queue[SLOTS_MAX];
  unsigned queue_head, queue_count;

  // Arenas of an earlier picture size stay allocated until the caller has
  // taken and released all their pictures. Their pictures still to be output
  // wait in rq, ahead of the output queue. A slot whose picture the caller
  // held at the size change stays held in the new slot table, and
  // slot_retired (an index into retired, plus 1) names its arena.
  struct {
    uint8_t* arena;
    unsigned refs;
  } retired[RETIRED_MAX];
  h264_picture rq[SLOTS_MAX];
  unsigned rq_head, rq_count;
  uint8_t slot_retired[SLOTS_MAX];

  uint8_t* rbsp;
  size_t rbsp_capacity;

  // Frame threads. Everything below is guarded by lock.
  host_lock lock;
  host_cond work_cond, done_cond, progress_cond;
  worker workers[THREADS_MAX];
  unsigned nworkers;
  bool split;  // Each worker has a deblocker.
  unsigned groups;  // Slice groups of an MBAFF split picture, at most.
  bool rsplit;  // And a reconstructor.
  // The slicers that MBAFF split pictures take their slice groups beyond
  // the first from. taken is guarded by lock.
  slicer* slicers[SLICERS_MAX];
  unsigned nslicers;
  // Workers running pictures, and how many may while pictures are split:
  // split_last is how many threads the last picture a worker started keeps
  // busy (1 unsplit, 2 with a deblocker, 3 with a reconstructor too, and an
  // MBAFF split picture 1 more per slice group beyond the first), and
  // threads / split_last pictures run. split_workers: a test build's fixed
  // count instead (0: none). Guarded by lock.
  unsigned running;
  unsigned split_workers;
  unsigned split_last;
  picture_job jobs[JOBS_MAX];
  uint64_t next_sequence, next_run;
  unsigned inflight;  // Queued and running jobs.
  unsigned max_inflight;
  // The output queue length that still leaves a slot for the next picture
  // once no job runs: see wait_output_room.
  unsigned queue_limit;
  unsigned progress[SLOTS_MAX][2];  // Finished lines of each field parity.
  unsigned progress_waiters;
  bool quit;
  const char* error;  // The first job error, reported once.
};

#if defined(H264_HOST_PROF) && defined(_WIN32)
#include "h264_prof.inc"
#define PROF(x) x
#else
#define PROF(x)
#endif

static inline int32_t s32(uint32_t v) { return (int32_t)v; }

static const char* status_text(wuffs_base__status status) {
  return status.repr ? status.repr : NULL;
}

#ifdef H264_HOST_TRACE
#include <stdio.h>
// Per-picture macroblock trace in the layout of FFmpeg's -debug mb_type+qp,
// printed when the picture is output. Single-threaded only.
static char* trace_text[SLOTS_MAX];
static size_t trace_length[SLOTS_MAX], trace_capacity[SLOTS_MAX];

static void trace_append(int slot, const char* text) {
  size_t n = strlen(text);
  if (trace_length[slot] + n + 1 > trace_capacity[slot]) {
    size_t c = (trace_length[slot] + n + 1) * 2;
    char* t = realloc(trace_text[slot], c);
    if (!t) return;
    trace_text[slot] = t;
    trace_capacity[slot] = c;
  }
  memcpy(trace_text[slot] + trace_length[slot], text, n + 1);
  trace_length[slot] += n;
}

static void trace_flush(int slot) {
  if (trace_length[slot]) fputs(trace_text[slot], stderr);
  trace_length[slot] = 0;
}

static void trace_row(wuffs_h264__decoder* d, int slot, unsigned wmbs, unsigned y, unsigned upto) {
  char line[8192];
  size_t n = (size_t)snprintf(line, sizeof(line), "T %3u", y * 16);
  for (unsigned x = 0; x < upto && x < wmbs && n + 8 < sizeof(line); ++x) {
    unsigned m = ((y & 1) << 9) | x;
    unsigned f = d->private_data.f_mi_flags[m];
    unsigned qp = d->private_data.f_mi_qp[m];
    char c;
    if (f & 4) {
      c = 'P';
    } else if (f & 16) {
      c = 'i';
    } else if (f & 8) {
      c = 'I';
    } else if ((f & 32) && (f & 2)) {
      c = 'd';
    } else if (f & 32) {
      c = 'D';
    } else if (f & 2) {
      c = 'S';
    } else {
      bool l0 = false, l1 = false;
      for (unsigned k = 0; k < 4; ++k) {
        l0 = l0 || d->private_data.f_mi_ref[m * 8 + k] < 254;
        l1 = l1 || d->private_data.f_mi_ref[m * 8 + 4 + k] < 254;
      }
      c = !l1 ? '>' : !l0 ? '<' : 'X';
    }
    n += (size_t)snprintf(line + n, sizeof(line) - n, " %2u%c", qp, c);
  }
  snprintf(line + n, sizeof(line) - n, "\n");
  trace_append(slot, line);
}
#endif

// ---------------- Slots

static bool any_ref(const slot_info* s) {
  return s->ref[0] || s->ref[1];
}

static bool has_ref(const slot_info* s, unsigned kind) {
  return s->ref[0] == kind || s->ref[1] == kind;
}

// Frame marking: both fields decoded and marked alike.
static unsigned frame_ref(const slot_info* s) {
  return s->fields == 3 && s->ref[0] == s->ref[1] ? s->ref[0] : 0;
}

static void unmark(slot_info* s) {
  s->ref[0] = s->ref[1] = 0;
}

static bool slot_free(const slot_info* s) {
  return !any_ref(s) && !s->waiting && !s->decoding && !s->held && !s->readers && !s->pairing;
}

static int find_free_slot(h264_host* h) {
  for (unsigned i = 0; i < h->nslots; ++i) {
    if (slot_free(&h->slot[i])) return (int)i;
  }
  return NO_SLOT;
}

static uint8_t* slot_pixels(h264_host* h, int slot) {
  return h->arena + (size_t)slot * h->frame_bytes;
}

static uint8_t* slot_motion(h264_host* h, int slot) {
  return h->motion + (size_t)slot * h->mbs * WUFFS_H264__MOTION_BYTES_PER_MB;
}

// ---------------- Jobs (call with the lock held)

// Account for finished jobs.
static void reap_locked(h264_host* h) {
  for (unsigned i = 0; i < JOBS_MAX; ++i) {
    picture_job* j = &h->jobs[i];
    if (j->state != JOB_DONE) continue;
    h->slot[j->slot].decoding--;
    for (unsigned s = 0; s < SLOTS_MAX; ++s) {
      if ((j->refs >> s) & 1) h->slot[s].readers--;
    }
    if (j->error && !h->error) h->error = j->error;
    j->state = JOB_FREE;
    h->inflight--;
  }
}

static void wait_job_locked(h264_host* h) {
  COND_WAIT(&h->done_cond, &h->lock);
  reap_locked(h);
}

static void wait_all_jobs(h264_host* h) {
  LOCK(&h->lock);
  reap_locked(h);
  while (h->inflight) wait_job_locked(h);
  UNLOCK(&h->lock);
}

static const char* take_error(h264_host* h) {
  LOCK(&h->lock);
  const char* e = h->error;
  h->error = NULL;
  UNLOCK(&h->lock);
  return e;
}

// ---------------- Output

static void queue_output(h264_host* h, int s) {
#ifdef H264_HOST_TRACE
  if (h->threads == 1) trace_flush(s);
#endif
  h->slot[s].waiting = false;
  h->slot[s].held++;
  h->queue[(h->queue_head + h->queue_count) % SLOTS_MAX] = s;
  h->queue_count++;
}

// Output the waiting picture with the smallest picture order count.
static bool bump(h264_host* h) {
  int best = NO_SLOT;
  for (unsigned i = 0; i < h->nslots; ++i) {
    if (h->slot[i].waiting && (best == NO_SLOT || h->slot[i].poc < h->slot[best].poc)) best = (int)i;
  }
  if (best == NO_SLOT) return false;
  queue_output(h, best);
  return true;
}

static unsigned count_waiting(const h264_host* h) {
  unsigned n = 0;
  for (unsigned i = 0; i < h->nslots; ++i) n += h->slot[i].waiting;
  return n;
}

static unsigned count_stored(const h264_host* h) {
  unsigned n = 0;
  for (unsigned i = 0; i < h->nslots; ++i) n += h->slot[i].waiting || any_ref(&h->slot[i]) || h->slot[i].pairing;
  return n;
}

// The first field decoded last gets no second field: output it alone.
static void release_pending(h264_host* h) {
  if (h->pending == NO_SLOT) return;
  slot_info* s = &h->slot[h->pending];
  h->pending = NO_SLOT;
  s->pairing = false;
  s->unpaired = true;
  s->waiting = true;
}

static void flush_output(h264_host* h, bool output) {
  release_pending(h);
  if (output) {
    while (bump(h)) {
    }
  } else {
    for (unsigned i = 0; i < h->nslots; ++i) h->slot[i].waiting = false;
  }
}

static void describe(h264_host* h, int s, h264_picture* p);

static void unref_retired(h264_host* h, unsigned r) {
  if (r < RETIRED_MAX && h->retired[r].refs && !--h->retired[r].refs) {
    free(h->retired[r].arena);
    h->retired[r].arena = NULL;
  }
}

// Before a new picture size, with no job running: the pictures of the arena
// that are queued for output or held by the caller move to a retired arena.
static const char* retire_arena(h264_host* h) {
  unsigned refs = 0;
  for (unsigned i = 0; i < h->nslots; ++i) {
    if (!h->slot_retired[i]) refs += h->slot[i].held;
  }
  if (!refs) return NULL;
  int r = -1;
  for (int i = 0; i < RETIRED_MAX && r < 0; ++i) {
    if (!h->retired[i].arena) r = i;
  }
  if (r < 0 || h->rq_count + h->queue_count > SLOTS_MAX) {
    return "H.264 picture size changed while pictures are held.";
  }
  while (h->queue_count) {
    int s = h->queue[h->queue_head];
    h->queue_head = (h->queue_head + 1) % SLOTS_MAX;
    h->queue_count--;
    h264_picture* p = &h->rq[(h->rq_head + h->rq_count) % SLOTS_MAX];
    describe(h, s, p);
    p->handle = SLOTS_MAX + (unsigned)r;
    h->rq_count++;
    h->slot[s].held--;
    h->retired[r].refs++;
  }
  for (unsigned i = 0; i < h->nslots; ++i) {
    if (h->slot[i].held && !h->slot_retired[i]) {
      h->slot_retired[i] = (uint8_t)(r + 1);
      h->retired[r].refs += h->slot[i].held;
    }
  }
  h->retired[r].arena = h->arena;
  h->arena = NULL;
  return NULL;
}

// ---------------- Parameter sets and geometry

static unsigned level_max_dpb_mbs(unsigned level) {
  switch (level) {
    case 9: case 10: return 396;
    case 11: return 900;
    case 12: case 13: case 20: return 2376;
    case 21: return 4752;
    case 22: case 30: return 8100;
    case 31: return 18000;
    case 32: return 20480;
    case 40: case 41: return 32768;
    case 42: return 34816;
    case 50: return 110400;
    case 51: case 52: return 184320;
    default: return 696320;
  }
}

static void unmark_all(h264_host* h) {
  for (unsigned i = 0; i < h->nslots; ++i) unmark(&h->slot[i]);
  h->max_long_idx = -1;
}

// Activate the SPS of an IDR picture: (re)allocate the arena for its size.
static const char* activate_sps(h264_host* h, unsigned id) {
  wuffs_h264__decoder* d = h->dec;
  unsigned wmbs = wuffs_h264__decoder__sps_width_mbs(d, id);
  unsigned hmbs = wuffs_h264__decoder__sps_height_mbs(d, id);
  unsigned level = wuffs_h264__decoder__sps_level(d, id);
  unsigned max_refs = wuffs_h264__decoder__sps_max_num_ref_frames(d, id);
  unsigned max_dec = wuffs_h264__decoder__sps_max_dec_frame_buffering(d, id);
  unsigned max_reorder = wuffs_h264__decoder__sps_max_num_reorder_frames(d, id);
  unsigned bit_depth = wuffs_h264__decoder__sps_bit_depth(d, id);
  if (!wmbs || !hmbs || wmbs > 512 || hmbs > 512) return "Unsupported H.264 picture size.";
  if (bit_depth > h->max_bit_depth) return "#h264: unsupported h264 feature";
  if (wuffs_h264__decoder__sps_chroma_format(d, id) == 3 && !h->allow_444) return "#h264: unsupported h264 feature";
  if (wuffs_h264__decoder__sps_chroma_format(d, id) == 2 && !h->allow_422) return "#h264: unsupported h264 feature";
  unsigned mbs = wmbs * hmbs;
  unsigned dpb = level_max_dpb_mbs(level) / mbs;
  if (max_dec != 0xFF) dpb = max_dec;
  if (dpb < max_refs) dpb = max_refs;
  if (dpb < 1) dpb = 1;
  if (dpb > 16) dpb = 16;
  unsigned reorder = max_reorder != 0xFF && max_reorder <= dpb ? max_reorder : dpb;
  // Slots a new picture may find busy, with J pictures in flight:
  //  - stored pictures (references and pictures waiting for output): dpb;
  //  - the output queue, whose head may still be decoding: at most dpb + J,
  //    plus the pictures the caller holds;
  //  - dropped references that in-flight pictures still read: about J.
  unsigned fixed = 2 * dpb + h->extra_outputs + 2;
  unsigned jobs = h->nworkers > 1 ? h->nworkers + 1 : 1;
  if (fixed + 2 * jobs > SLOTS_MAX) jobs = fixed + 2 < SLOTS_MAX ? (SLOTS_MAX - fixed) / 2 : 1;
  if (jobs < 1) jobs = 1;
  unsigned nslots = fixed + 2 * jobs;
  if (nslots > SLOTS_MAX) nslots = SLOTS_MAX;
  h->max_inflight = jobs;
  // With no job running, a busy slot holds a stored picture (at most dpb),
  // a picture in the output queue or one the caller holds (extra_outputs).
  h->queue_limit = nslots > dpb + h->extra_outputs + 1 ? nslots - dpb - h->extra_outputs - 1 : 1;
  unsigned chroma_format = wuffs_h264__decoder__sps_chroma_format(d, id);
  unsigned chroma_mb = chroma_format == 3 ? 256 : chroma_format == 2 ? 128 : 64;
  unsigned planes = wuffs_h264__decoder__sps_separate_colour_planes(d, id) ? 3 : 1;
  bool same = h->arena && wmbs == h->wmbs && hmbs == h->hmbs && bit_depth == h->bit_depth &&
              nslots <= h->nslots && chroma_mb == h->chroma_mb && planes == h->planes;
  if (!same) {
    // A new size: pictures still to be output keep the old arena alive, and
    // they are described (with the old crop) before the new SPS applies.
    wait_all_jobs(h);
    const char* error = retire_arena(h);
    if (error) return error;
  }

  h->sps_id = id;
  h->crop[0] = wuffs_h264__decoder__sps_crop(d, id, 0);
  h->crop[1] = wuffs_h264__decoder__sps_crop(d, id, 1);
  h->crop[2] = wuffs_h264__decoder__sps_crop(d, id, 2);
  h->crop[3] = wuffs_h264__decoder__sps_crop(d, id, 3);
  h->full_range = wuffs_h264__decoder__sps_full_range(d, id) != 0;
  h->range_present = wuffs_h264__decoder__sps_range_present(d, id) != 0;
  h->matrix = wuffs_h264__decoder__sps_matrix_coefficients(d, id);
  h->primaries = wuffs_h264__decoder__sps_primaries(d, id);
  h->transfer = wuffs_h264__decoder__sps_transfer(d, id);
  h->sar_width = wuffs_h264__decoder__sps_sar_width(d, id);
  h->sar_height = wuffs_h264__decoder__sps_sar_height(d, id);
  h->dpb_frames = dpb;
  h->reorder = reorder;
  h->max_refs = max_refs ? max_refs : 1;
  // Monochrome pictures keep the 4:2:0 layout, with mid-grey chroma. 4:2:2
  // chroma planes have half the luma width and its height, and 4:4:4
  // pictures have three planes of the luma size.
  h->chroma_format = chroma_format;
  if (same) return NULL;

  free(h->arena);
  free(h->motion);
  h->arena = NULL;
  h->motion = NULL;
  // Slots whose pictures the caller still holds stay unavailable.
  unsigned held[SLOTS_MAX];
  for (unsigned i = 0; i < SLOTS_MAX; ++i) held[i] = h->slot_retired[i] ? h->slot[i].held : 0;
  memset(h->slot, 0, sizeof(h->slot));
  for (unsigned i = 0; i < SLOTS_MAX; ++i) h->slot[i].held = held[i];
  h->wmbs = wmbs;
  h->hmbs = hmbs;
  h->mbs = mbs;
  h->bit_depth = bit_depth;
  size_t bps = bit_depth > 8 ? 2 : 1;
  h->y_size = (size_t)256 * mbs * bps;
  h->chroma_mb = chroma_mb;
  h->c_size = (size_t)chroma_mb * mbs * bps;
  h->frame_bytes = h->y_size + 2 * h->c_size;
  h->nslots = nslots;
  h->arena_size = h->frame_bytes * nslots;
  h->planes = planes;
  h->motion_size = (size_t)mbs * WUFFS_H264__MOTION_BYTES_PER_MB * nslots;
  h->arena = malloc(h->arena_size);
  h->motion = calloc(planes, h->motion_size);
  if (!h->arena || !h->motion) return "Cannot allocate H.264 picture memory.";
  return NULL;
}

static const char* grow(uint8_t** buffer, size_t* capacity, size_t need) {
  if (*capacity >= need) return NULL;
  size_t c = need + need / 2 + 64;
  uint8_t* b = realloc(*buffer, c);
  if (!b) return "Cannot allocate H.264 memory.";
  *buffer = b;
  *capacity = c;
  return NULL;
}

static size_t unescape_to(wuffs_h264__decoder* d, uint8_t* dst, size_t capacity,
                          const uint8_t* nal, size_t size) {
  return (size_t)wuffs_h264__decoder__unescape(d, wuffs_base__make_slice_u8(dst, capacity),
                                               wuffs_base__make_slice_u8((uint8_t*)nal + 1, size - 1));
}

static const char* parameter_set(h264_host* h, const uint8_t* nal, size_t size, unsigned type) {
  if (size < 2) return "Truncated H.264 parameter set.";
  const char* error = grow(&h->rbsp, &h->rbsp_capacity, size);
  if (error) return error;
  size_t length = unescape_to(h->dec, h->rbsp, h->rbsp_capacity, nal, size);
  // seq_parameter_set_id follows the SPS's 3 profile and level bytes.
  uint64_t id = wuffs_h264__decoder__parameter_set_id(
      h->dec, wuffs_base__make_slice_u8(h->rbsp, length), type == 7 ? 24 : 0);
  if (id >= (type == 7 ? 32u : 256u)) {
    return "Invalid H.264 parameter set id.";
  }
  saved_nal* saved = type == 7 ? &h->sps[id] : &h->pps[id];
  if (saved->data && saved->size == size && !memcmp(saved->data, nal, size)) return NULL;
  // A changed parameter set: workers replay the sets between pictures only.
  wait_all_jobs(h);
  wuffs_base__slice_u8 rbsp = wuffs_base__make_slice_u8(h->rbsp, length);
  wuffs_base__status status = type == 7 ? wuffs_h264__decoder__parse_sps(h->dec, rbsp)
                                        : wuffs_h264__decoder__parse_pps(h->dec, rbsp);
  if (status.repr) return status_text(status);
  uint8_t* copy = malloc(size);
  if (!copy) return "Cannot allocate an H.264 parameter set.";
  memcpy(copy, nal, size);
  free(saved->data);
  saved->data = copy;
  saved->size = size;
  h->param_generation++;
  return NULL;
}

// ---------------- Reference marking (clause 8.2.5)

static int32_t frame_num_wrap(const h264_host* h, const slot_info* s, uint32_t cur_frame_num) {
  return s->frame_num > cur_frame_num ? (int32_t)s->frame_num - (int32_t)h->max_frame_num
                                      : (int32_t)s->frame_num;
}

// Unmark the short-term frame with the smallest FrameNumWrap until fewer
// than max_num_ref_frames frames (or field pairs and single fields) are
// marked. Frames with a long-term field stay.
static void sliding_window(h264_host* h, uint32_t cur_frame_num, int exclude) {
  unsigned short_count = 0, long_count = 0;
  for (unsigned i = 0; i < h->nslots; ++i) {
    if ((int)i == exclude) continue;
    short_count += has_ref(&h->slot[i], 1);
    long_count += has_ref(&h->slot[i], 2);
  }
  if (h->strict_active) {
    // A decode from further back holds these frames and hidden older ones,
    // which its sliding window removes first.
    unsigned held = short_count + long_count;
    unsigned room = held + 1 < h->max_refs ? h->max_refs - 1 - held : 0;
    if (h->strict_hidden > room) h->strict_hidden = room;
  }
  while (short_count && short_count + long_count >= h->max_refs) {
    int oldest = NO_SLOT;
    int32_t oldest_wrap = INT32_MAX;
    for (unsigned i = 0; i < h->nslots; ++i) {
      if ((int)i == exclude || !has_ref(&h->slot[i], 1) || has_ref(&h->slot[i], 2)) continue;
      int32_t wrap = frame_num_wrap(h, &h->slot[i], cur_frame_num);
      if (wrap < oldest_wrap) {
        oldest_wrap = wrap;
        oldest = (int)i;
      }
    }
    if (oldest == NO_SLOT) break;
    unmark(&h->slot[oldest]);
    short_count--;
  }
}

// Frame decoding: the short-term frame with PicNum pic_num.
static int find_short(h264_host* h, int32_t pic_num, uint32_t cur_frame_num, int exclude) {
  for (unsigned i = 0; i < h->nslots; ++i) {
    if ((int)i != exclude && frame_ref(&h->slot[i]) == 1 &&
        frame_num_wrap(h, &h->slot[i], cur_frame_num) == pic_num) return (int)i;
  }
  return NO_SLOT;
}

// Frame decoding: the long-term frame with LongTermPicNum long_idx.
static int find_long(h264_host* h, uint32_t long_idx, int exclude) {
  for (unsigned i = 0; i < h->nslots; ++i) {
    if ((int)i != exclude && frame_ref(&h->slot[i]) == 2 && h->slot[i].long_idx == long_idx) return (int)i;
  }
  return NO_SLOT;
}

// Field decoding (clause 8.2.4.1): PicNum is 2 * FrameNumWrap + 1 for the
// current parity and 2 * FrameNumWrap for the other, LongTermPicNum alike.
// Returns slot + 64 * parity of the matching field.
static int find_short_field(h264_host* h, int32_t pic_num) {
  for (unsigned i = 0; i < h->nslots; ++i) {
    for (unsigned q = 0; q < 2; ++q) {
      if (h->slot[i].ref[q] == 1 &&
          2 * frame_num_wrap(h, &h->slot[i], h->cur_frame_num) + (q == h->cur_bottom) == pic_num) {
        return (int)(i + 64 * q);
      }
    }
  }
  return NO_SLOT;
}

static int find_long_field(h264_host* h, int32_t long_pic_num) {
  for (unsigned i = 0; i < h->nslots; ++i) {
    for (unsigned q = 0; q < 2; ++q) {
      if (h->slot[i].ref[q] == 2 && 2 * (int32_t)h->slot[i].long_idx + (q == h->cur_bottom) == long_pic_num) {
        return (int)(i + 64 * q);
      }
    }
  }
  return NO_SLOT;
}

// Unmark the frames and fields with LongTermFrameIdx idx, except the other
// field of frame "keep" when only that field holds the index (as JM's
// unmark_long_term_field_for_reference_by_frame_idx). parity is the field
// about to take the index, or -1 for a frame.
static void free_long_idx(h264_host* h, uint32_t idx, int parity, int keep, int exclude) {
  for (unsigned i = 0; i < h->nslots; ++i) {
    slot_info* s = &h->slot[i];
    if ((int)i == exclude || !has_ref(s, 2) || s->long_idx != idx) continue;
    if (parity >= 0 && (int)i == keep && s->ref[parity] != 2 && s->ref[!parity] == 2) continue;
    unmark(s);
  }
}

static void mark_current(h264_host* h) {
  int c = h->cur;
  slot_info* cur = &h->slot[c];
  bool field = h->cur_field;
  unsigned par = h->cur_bottom;
  if (!h->cur_nal_ref_idc) return;
  if (h->strict_active && h->cur_long_term_reference) h->strict_unsafe = true;
  uint8_t kind = 1;
  if (h->cur_idr) {
    unmark_all(h);
    if (h->cur_long_term_reference) {
      kind = 2;
      cur->long_idx = 0;
      h->max_long_idx = 0;
    } else {
      h->max_long_idx = -1;
    }
  } else if (h->cur_adaptive) {
    uint32_t fn = h->cur_frame_num;
    for (unsigned k = 0; k < h->cur_mmco_count && h->strict_active; ++k) {
      unsigned op = h->cur_mmco_op[k];
      if (op == 2 || op == 3 || op == 4 || op == 6) h->strict_unsafe = true;  // Long-term.
    }
    int32_t cur_pic_num = field ? 2 * (int32_t)fn + 1 : (int32_t)fn;
    for (unsigned k = 0; k < h->cur_mmco_count; ++k) {
      unsigned op = h->cur_mmco_op[k];
      uint32_t v1 = h->cur_mmco_v1[k], v2 = h->cur_mmco_v2[k];
      int32_t pic_num = cur_pic_num - (int32_t)(v1 + 1);
      int s;
      switch (op) {
        case 1:
          if (field) {
            s = find_short_field(h, pic_num);
            if (s != NO_SLOT) h->slot[s & 63].ref[s >> 6] = 0;
          } else {
            s = find_short(h, pic_num, fn, c);
            if (s != NO_SLOT) unmark(&h->slot[s]);
          }
          // A conforming stream unmarks only a short-term picture it holds
          // (H.264 7.4.3.3): one from before the start, held further back.
          if (s == NO_SLOT && h->strict_active && h->strict_hidden) --h->strict_hidden;
          break;
        case 2:
          if (field) {
            s = find_long_field(h, (int32_t)v1);
            if (s != NO_SLOT) h->slot[s & 63].ref[s >> 6] = 0;
          } else {
            s = find_long(h, v1, c);
            if (s != NO_SLOT) unmark(&h->slot[s]);
          }
          break;
        case 3:
          if (field) {
            s = find_short_field(h, pic_num);
            if (s != NO_SLOT) {
              free_long_idx(h, v2, s >> 6, s & 63, NO_SLOT);
              h->slot[s & 63].ref[s >> 6] = 2;
              h->slot[s & 63].long_idx = v2;
            }
          } else {
            free_long_idx(h, v2, -1, NO_SLOT, c);
            s = find_short(h, pic_num, fn, c);
            if (s != NO_SLOT) {
              h->slot[s].ref[0] = h->slot[s].ref[1] = 2;
              h->slot[s].long_idx = v2;
            }
          }
          break;
        case 4:
          h->max_long_idx = (int32_t)v2 - 1;
          for (unsigned i = 0; i < h->nslots; ++i) {
            if ((field || (int)i != c) && has_ref(&h->slot[i], 2) &&
                (int32_t)h->slot[i].long_idx > h->max_long_idx) {
              unmark(&h->slot[i]);
            }
          }
          break;
        case 5:
          for (unsigned i = 0; i < h->nslots; ++i) {
            if (field || (int)i != c) unmark(&h->slot[i]);
          }
          h->max_long_idx = -1;
          break;
        case 6:
          if (field) {
            free_long_idx(h, v2, (int)par, h->cur_second ? c : NO_SLOT, NO_SLOT);
          } else {
            free_long_idx(h, v2, -1, NO_SLOT, c);
          }
          kind = 2;
          cur->long_idx = v2;
          break;
        default:
          break;
      }
    }
  } else if (!(field && h->cur_second)) {
    // The second field of a reference field pair joins its first field.
    sliding_window(h, h->cur_frame_num, c);
  }
  if (field) {
    cur->ref[par] = kind;
  } else {
    cur->ref[0] = cur->ref[1] = kind;
  }
  // Robustness: never keep more reference frames than the SPS allows.
  unsigned total = 0;
  for (unsigned i = 0; i < h->nslots; ++i) total += any_ref(&h->slot[i]);
  if (total > h->max_refs) sliding_window(h, h->cur_frame_num, c);
}

// ---------------- Picture order count (clause 8.2.1)

// The POC of a frame or field pair is the smaller one of its fields.
static void update_poc(slot_info* s) {
  if (s->fields == 1) {
    s->poc = s->top;
  } else if (s->fields == 2) {
    s->poc = s->bottom;
  } else {
    s->poc = s->top < s->bottom ? s->top : s->bottom;
  }
}

static void compute_poc(h264_host* h, slot_info* cur) {
  wuffs_h264__decoder* d = h->dec;
  unsigned sps = h->sps_id;
  unsigned type = wuffs_h264__decoder__sps_poc_type(d, sps);
  uint32_t frame_num = h->cur_frame_num;
  int32_t top = 0, bottom = 0;
  if (type == 0) {
    int32_t max_lsb = 1 << wuffs_h264__decoder__sps_log2_max_poc_lsb(d, sps);
    int32_t lsb = (int32_t)wuffs_h264__decoder__slice_poc_lsb(d);
    int32_t prev_msb = h->cur_idr ? 0 : h->prev_poc_msb;
    int32_t prev_lsb = h->cur_idr ? 0 : h->prev_poc_lsb;
    int32_t msb = prev_msb;
    if (lsb < prev_lsb && prev_lsb - lsb >= max_lsb / 2) {
      msb = prev_msb + max_lsb;
    } else if (lsb > prev_lsb && lsb - prev_lsb > max_lsb / 2) {
      msb = prev_msb - max_lsb;
    }
    top = msb + lsb;
    bottom = h->cur_field ? top : top + s32(wuffs_h264__decoder__slice_delta_poc_bottom(d));
    h->cur_poc_msb = msb;
    h->cur_poc_lsb = lsb;
  } else {
    uint32_t prev_offset = h->prev_mmco5 ? 0 : h->prev_frame_num_offset;
    uint32_t offset = 0;
    if (!h->cur_idr) {
      offset = h->prev_frame_num > frame_num ? prev_offset + h->max_frame_num : prev_offset;
    }
    h->cur_frame_num_offset = offset;
    if (type == 1) {
      unsigned cycle = wuffs_h264__decoder__sps_poc_cycle_length(d, sps);
      int32_t abs_frame_num = cycle ? (int32_t)(offset + frame_num) : 0;
      if (!h->cur_nal_ref_idc && abs_frame_num > 0) abs_frame_num--;
      int32_t expected = 0;
      if (abs_frame_num > 0) {
        int32_t delta_cycle = 0;
        for (unsigned i = 0; i < cycle; ++i) delta_cycle += s32(wuffs_h264__decoder__sps_offset_for_ref_frame(d, sps, i));
        int32_t cycle_count = (abs_frame_num - 1) / (int32_t)cycle;
        int32_t in_cycle = (abs_frame_num - 1) % (int32_t)cycle;
        expected = cycle_count * delta_cycle;
        for (int32_t i = 0; i <= in_cycle; ++i) expected += s32(wuffs_h264__decoder__sps_offset_for_ref_frame(d, sps, (uint32_t)i));
      }
      if (!h->cur_nal_ref_idc) expected += s32(wuffs_h264__decoder__sps_offset_for_non_ref_pic(d, sps));
      int32_t t2b = s32(wuffs_h264__decoder__sps_offset_for_top_to_bottom_field(d, sps));
      top = expected + s32(wuffs_h264__decoder__slice_delta_poc(d, 0));
      if (!h->cur_field) {
        bottom = top + t2b + s32(wuffs_h264__decoder__slice_delta_poc(d, 1));
      } else {
        bottom = top + t2b;  // A bottom field: delta_pic_order_cnt[0] only.
      }
    } else {
      int32_t temp = 0;
      if (!h->cur_idr) {
        temp = 2 * (int32_t)(offset + frame_num);
        if (!h->cur_nal_ref_idc) temp--;
      }
      top = bottom = temp;
    }
  }
  if (!h->cur_field) {
    cur->top = top;
    cur->bottom = bottom;
    h->cur_field_poc = top < bottom ? top : bottom;
  } else if (h->cur_bottom) {
    cur->bottom = bottom;
    h->cur_field_poc = bottom;
  } else {
    cur->top = top;
    h->cur_field_poc = top;
  }
  update_poc(cur);
}

// ---------------- Gaps in frame_num (clause 8.2.5.2)

static const char* preroll_conflict(h264_host* h) {
  h->preroll_conflict = true;
  return "H.264 preroll needs an omitted reference picture.";
}

static const char* fill_frame_num_gap(h264_host* h) {
  uint32_t max = h->max_frame_num;
  uint32_t fn = h->cur_frame_num;
  if (fn == h->prev_ref_frame_num || fn == (h->prev_ref_frame_num + 1) % max) return NULL;
  // Missing frames copy decoded pixels: let every job finish.
  wait_all_jobs(h);
  uint32_t unused = (h->prev_ref_frame_num + 1) % max;
  unsigned guard = 0;
  while (unused != fn && guard++ < 64) {
    // Conceal a missing frame with the latest short-term reference picture.
    int source = NO_SLOT;
    int32_t best = INT32_MIN;
    for (unsigned i = 0; i < h->nslots; ++i) {
      if (has_ref(&h->slot[i], 1)) {
        int32_t wrap = frame_num_wrap(h, &h->slot[i], unused);
        if (wrap > best) {
          best = wrap;
          source = (int)i;
        }
      }
    }
    if (source != NO_SLOT && h->slot[source].metadata_only) return preroll_conflict(h);
    sliding_window(h, unused, NO_SLOT);
    int s = find_free_slot(h);
    if (s == NO_SLOT) return "No free H.264 picture slot.";
    slot_info* gap = &h->slot[s];
    memset(gap, 0, sizeof(*gap));
    gap->ref[0] = gap->ref[1] = 1;
    gap->fields = 3;
    gap->non_existing = true;
    gap->tainted = h->strict_active;
    gap->frame_num = unused;
    if (source != NO_SLOT) {
      memcpy(slot_pixels(h, s), slot_pixels(h, source), h->frame_bytes);
      gap->poc = h->slot[source].poc;
      gap->top = h->slot[source].top;
      gap->bottom = h->slot[source].bottom;
    } else {
      if (h->bit_depth > 8) {
        // Mid-grey, 1 << (BitDepth - 1), in little-endian 16-bit samples.
        uint8_t* q = slot_pixels(h, s);
        unsigned mid = 1u << (h->bit_depth - 1);
        for (size_t i = 0; i + 1 < h->frame_bytes; i += 2) {
          q[i] = (uint8_t)mid;
          q[i + 1] = (uint8_t)(mid >> 8);
        }
      } else {
        memset(slot_pixels(h, s), 128, h->frame_bytes);
      }
    }
    // Colocated motion of a missing frame: intra, so colZeroFlag is 0.
    for (unsigned p = 0; p < h->planes; ++p) {
      uint8_t* motion = slot_motion(h, s) + p * h->motion_size;
      memset(motion, 0, (size_t)h->mbs * WUFFS_H264__MOTION_BYTES_PER_MB);
      for (unsigned m = 0; m < h->mbs; ++m) motion[m * WUFFS_H264__MOTION_BYTES_PER_MB] = 1;
    }
    LOCK(&h->lock);
    h->progress[s][0] = h->progress[s][1] = 8 * h->hmbs;
    UNLOCK(&h->lock);
    uint32_t offset = h->prev_mmco5 ? 0 : h->prev_frame_num_offset;
    if (h->prev_frame_num > unused) offset += max;
    h->prev_ref_frame_num = unused;
    h->prev_frame_num = unused;
    h->prev_frame_num_offset = offset;
    h->prev_mmco5 = false;
    unused = (unused + 1) % max;
  }
  return NULL;
}

// ---------------- Reference lists (clause 8.2.4)

typedef struct {
  int slot;
  int32_t key;
} sort_entry;

static int compare_desc(const void* a, const void* b) {
  int32_t x = ((const sort_entry*)a)->key, y = ((const sort_entry*)b)->key;
  return (x < y) - (x > y);
}

static int compare_asc(const void* a, const void* b) {
  int32_t x = ((const sort_entry*)a)->key, y = ((const sort_entry*)b)->key;
  return (x > y) - (x < y);
}

// The POC that orders a slot in a B field's lists: that of its decoded
// fields, without the field being decoded now.
static int32_t list_poc(const h264_host* h, int i) {
  const slot_info* s = &h->slot[i];
  if (i == h->cur && h->cur_second) return h->cur_bottom ? s->top : s->bottom;
  return s->poc;
}

// Frames (or, for fields, frames with a field) marked kind 1 (short-term)
// or 2 (long-term). cmp: 0 any POC, -1 POC before the current picture (at
// or before for fields), +1 after.
static unsigned collect(h264_host* h, sort_entry* out, int kind, int32_t cur_poc, int cmp) {
  unsigned n = 0;
  for (unsigned i = 0; i < h->nslots; ++i) {
    const slot_info* s = &h->slot[i];
    if (h->cur_field ? !has_ref(s, (unsigned)kind) : (int)i == h->cur || frame_ref(s) != (unsigned)kind) continue;
    int32_t poc = h->cur_field ? list_poc(h, (int)i) : s->poc;
    bool before = h->cur_field ? poc <= cur_poc : poc < cur_poc;
    if (cmp < 0 && !before) continue;
    if (cmp > 0 && (before || poc == cur_poc)) continue;
    out[n].slot = (int)i;
    out[n].key = kind == 2 ? (int32_t)s->long_idx : poc;
    n++;
  }
  return n;
}

// Field lists (clause 8.2.4.2.5): fields alternate between the current
// parity and the other one, in the order of their frames, skipping fields
// not marked kind.
static unsigned alternate(h264_host* h, const sort_entry* fs, unsigned n, unsigned kind, int* out, unsigned total) {
  unsigned same = h->cur_bottom, other = !h->cur_bottom;
  unsigned i = 0, j = 0;
  while (i < n || j < n) {
    for (; i < n; ++i) {
      if (h->slot[fs[i].slot].ref[same] == kind) {
        out[total++] = fs[i++].slot + 64 * (int)same;
        break;
      }
    }
    for (; j < n; ++j) {
      if (h->slot[fs[j].slot].ref[other] == kind) {
        out[total++] = fs[j++].slot + 64 * (int)other;
        break;
      }
    }
  }
  return total;
}

static unsigned initial_list(h264_host* h, unsigned type, unsigned list, int* out) {
  sort_entry e[SLOTS_MAX], all[SLOTS_MAX];
  unsigned n = 0, total = 0, count = 0;
  int32_t cur_poc = h->cur_field_poc;
  if (type == 0) {
    n = collect(h, e, 1, 0, 0);
    for (unsigned i = 0; i < n; ++i) e[i].key = frame_num_wrap(h, &h->slot[e[i].slot], h->cur_frame_num);
    qsort(e, n, sizeof(e[0]), compare_desc);
    for (unsigned i = 0; i < n; ++i) all[count++] = e[i];
  } else {
    for (int part = 0; part < 2; ++part) {
      bool before = (list == 0) == (part == 0);
      n = collect(h, e, 1, cur_poc, before ? -1 : 1);
      qsort(e, n, sizeof(e[0]), before ? compare_desc : compare_asc);
      for (unsigned i = 0; i < n; ++i) all[count++] = e[i];
    }
  }
  if (h->cur_field) {
    total = alternate(h, all, count, 1, out, 0);
  } else {
    for (unsigned i = 0; i < count; ++i) out[total++] = all[i].slot;
  }
  n = collect(h, e, 2, 0, 0);
  qsort(e, n, sizeof(e[0]), compare_asc);
  if (h->cur_field) {
    total = alternate(h, e, n, 2, out, total);
  } else {
    for (unsigned i = 0; i < n; ++i) out[total++] = e[i].slot;
  }
  return total;
}

static const char* build_lists(h264_host* h, int lists[2][REFS_MAX + 1], unsigned count[2]) {
  wuffs_h264__decoder* d = h->dec;
  unsigned type = wuffs_h264__decoder__slice_type(d);
  unsigned nlists = type == 2 ? 0 : type == 1 ? 2 : 1;
  int init[2][2 * SLOTS_MAX];
  unsigned len[2] = {0, 0};
  for (unsigned l = 0; l < nlists; ++l) len[l] = initial_list(h, type, l, init[l]);
  if (nlists == 2 && len[1] > 1 && len[0] == len[1]) {
    bool same = true;
    for (unsigned i = 0; i < len[0]; ++i) same = same && init[0][i] == init[1][i];
    if (same) {
      int t = init[1][0];
      init[1][0] = init[1][1];
      init[1][1] = t;
    }
  }
  bool field = h->cur_field;
  bool taint = false;
  int32_t max_pic_num = (int32_t)h->max_frame_num * (field ? 2 : 1);
  int32_t cur_pic_num = field ? 2 * (int32_t)h->cur_frame_num + 1 : (int32_t)h->cur_frame_num;
  for (unsigned l = 0; l < 2; ++l) {
    count[l] = l < nlists ? wuffs_h264__decoder__slice_num_ref(d, l) : 0;
    if (count[l] > REFS_MAX) return "Too many H.264 reference pictures.";
    int* list = lists[l];
    for (unsigned i = 0; i <= REFS_MAX; ++i) list[i] = NO_SLOT;
    if (l >= nlists) continue;
    for (unsigned i = 0; i < len[l] && i < count[l]; ++i) list[i] = init[l][i];
    unsigned mods = wuffs_h264__decoder__slice_mod_count(d, l);
    int32_t pred = cur_pic_num;
    unsigned idx = 0;
    for (unsigned m = 0; m < mods; ++m) {
      unsigned idc = wuffs_h264__decoder__slice_mod_idc(d, l, m);
      uint32_t value = wuffs_h264__decoder__slice_mod_value(d, l, m);
      int target = NO_SLOT;
      bool is_long = false;
      int32_t pic_num = 0;
      if (idc == 0 || idc == 1) {
        int32_t no_wrap;
        int32_t diff = (int32_t)value + 1;
        if (idc == 0) {
          no_wrap = pred - diff;
          if (no_wrap < 0) no_wrap += max_pic_num;
        } else {
          no_wrap = pred + diff;
          if (no_wrap >= max_pic_num) no_wrap -= max_pic_num;
        }
        pred = no_wrap;
        pic_num = no_wrap > cur_pic_num ? no_wrap - max_pic_num : no_wrap;
        target = field ? find_short_field(h, pic_num) : find_short(h, pic_num, h->cur_frame_num, h->cur);
      } else if (idc == 2) {
        is_long = true;
        pic_num = (int32_t)value;
        target = field ? find_long_field(h, pic_num) : find_long(h, value, h->cur);
      } else {
        return "Unsupported H.264 reference list modification.";
      }
      if (idx >= count[l]) break;
      if (target == NO_SLOT) {
        list[idx++] = NO_SLOT;  // Missing picture, as FFmpeg conceals it.
        continue;
      }
      for (unsigned c = count[l]; c > idx; --c) list[c] = list[c - 1];
      list[idx++] = target;
      unsigned n = idx;
      for (unsigned c = idx; c <= count[l]; ++c) {
        int e = list[c];
        bool match = false;
        if (e != NO_SLOT) {
          const slot_info* s = &h->slot[e & 63];
          unsigned q = (unsigned)e >> 6;
          if (field) {
            int32_t num = is_long ? 2 * (int32_t)s->long_idx : 2 * frame_num_wrap(h, s, h->cur_frame_num);
            match = s->ref[q] == (is_long ? 2 : 1) && num + (q == h->cur_bottom) == pic_num;
          } else if (is_long) {
            match = frame_ref(s) == 2 && (int32_t)s->long_idx == pic_num;
          } else {
            match = frame_ref(s) == 1 && frame_num_wrap(h, s, h->cur_frame_num) == pic_num;
          }
        }
        if (!match) list[n++] = e;
      }
    }
    // Missing entries take the first entry of the initial list.
    int fallback = len[l] ? init[l][0] : NO_SLOT;
    for (unsigned i = 0; i < count[l]; ++i) {
      if (list[i] == NO_SLOT) {
        if (fallback == NO_SLOT) return "Missing H.264 reference picture.";
        list[i] = fallback;
        taint = true;  // A substitute.
      } else if (h->slot[list[i] & 63].tainted || frame_ref(&h->slot[list[i] & 63]) == 2) {
        taint = true;
      }
    }
  }
  // While hidden earlier frames may exist, they would sit inside B and
  // field lists (ordered by POC or by alternating parity), not only after
  // the entries this decode holds, as in frame P lists.
  if (h->strict_hidden && (nlists == 2 || field)) taint = true;
  if (taint && h->strict_active && !h->strict_sei && h->cur != NO_SLOT) h->slot[h->cur].tainted = true;
  return NULL;
}

// ---------------- Picture decoding on a worker

// Publish the finished rows of a job's picture as lines of each field.
static void publish_rows(h264_host* h, const picture_job* j, unsigned rows) {
  unsigned full = 8 * h->hmbs;  // Lines of a field.
  LOCK(&h->lock);
  if (j->field) {
    unsigned n = rows >= h->hmbs / 2 ? full : rows ? 16 * rows - 3 : 0;
    h->progress[j->slot][j->bottom] = n;
  } else {
    unsigned n = rows >= h->hmbs ? 2 * full : rows ? 16 * rows - 3 : 0;
    h->progress[j->slot][0] = (n + 1) / 2;
    h->progress[j->slot][1] = n / 2;
  }
  if (h->progress_waiters) COND_BROADCAST(&h->progress_cond);
  UNLOCK(&h->lock);
}

// Parses every saved parameter set into dec (a worker's or a deblocker's).
static const char* replay_into(worker* w, wuffs_h264__decoder* dec, uint64_t* generation) {
  h264_host* h = w->host;
  for (unsigned pass = 0; pass < 2; ++pass) {
    saved_nal* sets = pass ? h->pps : h->sps;
    unsigned n = pass ? 256 : 32;
    for (unsigned i = 0; i < n; ++i) {
      if (!sets[i].data) continue;
      const char* error = grow(&w->rbsp, &w->rbsp_capacity, sets[i].size);
      if (error) return error;
      size_t length = unescape_to(dec, w->rbsp, w->rbsp_capacity, sets[i].data, sets[i].size);
      wuffs_base__slice_u8 rbsp = wuffs_base__make_slice_u8(w->rbsp, length);
      wuffs_base__status status = pass ? wuffs_h264__decoder__parse_pps(dec, rbsp)
                                       : wuffs_h264__decoder__parse_sps(dec, rbsp);
      if (status.repr) return status_text(status);
    }
  }
  *generation = h->param_generation;
  return NULL;
}

static const char* replay_parameter_sets(worker* w) {
  return replay_into(w, w->dec, &w->param_generation);
}

// ---------------- Split deblocking (see deblocker)

static void refresh_progress(h264_host* h, wuffs_h264__decoder* d, uint64_t refs);
static void apply_slice(wuffs_h264__decoder* d, const picture_job* j, const slice_job* s);

// Windows starts child threads at normal priority. Keep helpers for a
// low-priority preview at the caller's level before taking any work.
static void helper_priority(bool low) {
#ifdef _WIN32
  if (low) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#else
  (void)low;
#endif
}

#ifdef _WIN32
static DWORD WINAPI deblocker_main(LPVOID argument)
#else
static void* deblocker_main(void* argument)
#endif
{
  worker* w = argument;
  deblocker* db = w->db;
  h264_host* h = w->host;
  helper_priority(h->low_priority);
  LOCK(&db->lock);
  for (;;) {
    bool ready = false;
    while (!db->quit) {
      if (db->active && !db->pairs) {
        ready = db->deblocked < db->exported;
      } else if (db->active && db->deblocked < db->npairs && !db->stuck) {
        ready = db->cols[db->deblocked] == db->wmbs;
        if (!ready && db->producers_done) {
          db->stuck = true;
          COND_BROADCAST(&db->cond);
        }
      }
      if (ready) break;
      COND_WAIT(&db->cond, &db->lock);
    }
    if (db->quit) break;
    unsigned r = db->deblocked;
    const picture_job* j = db->job;
    bool failed = db->error != NULL;
    UNLOCK(&db->lock);
    const char* error = NULL;
    if (!failed) {
      PROF(prof_stage(h, w, 1, (int64_t)j->sequence);)
      // MBAFF pair rows: the whole picture's side buffer and pair row r.
      wuffs_base__slice_u8 row = db->pairs ?
          wuffs_base__make_slice_u8(db->side, db->row_bytes * db->npairs) :
          wuffs_base__make_slice_u8(db->side + (size_t)(r % db->ring) * db->row_bytes, db->row_bytes);
      error = status_text(wuffs_h264__decoder__deblock_row(db->dec, db->arena, wuffs_base__make_slice_u8(row.ptr, row.len), r));
      PROF(prof_stage(h, w, 1, -1);)
      if (!error && h->nworkers > 1) publish_rows(h, j, wuffs_h264__decoder__decoded_rows(db->dec));
    }
    LOCK(&db->lock);
    if (error && !db->error) db->error = error;
    db->deblocked = r + 1;
    COND_BROADCAST(&db->cond);
  }
  UNLOCK(&db->lock);
#ifdef _WIN32
  return 0;
#else
  return NULL;
#endif
}

static const char* split_end(worker* w);

// Readies the worker's deblocker for the picture that the worker's decoder
// began, with its first slice s. Returns false when it cannot.
static bool deblocker_begin(worker* w, const picture_job* j, const slice_job* s, wuffs_base__slice_u8 rbsp,
                            wuffs_base__slice_u8 arena) {
  h264_host* h = w->host;
  deblocker* db = w->db;
  bool ok = true;
  if (db->param_generation != h->param_generation) ok = !replay_into(w, db->dec, &db->param_generation);
  ok = ok && !wuffs_h264__decoder__parse_slice_header(db->dec, rbsp, s->nal_type, s->nal_ref_idc).repr;
  ok = ok && !wuffs_h264__decoder__begin_picture(db->dec, (uint32_t)j->slot).repr;
  // An MBAFF frame goes by pair rows, all of the picture's in side.
  bool pairs = wuffs_h264__decoder__split_rows(w->dec) == 2;
  size_t row_bytes = (size_t)WUFFS_H264__SPLIT_BYTES_PER_MB * h->wmbs * (pairs ? 2 : 1);
  unsigned ring = pairs ? h->hmbs / 2 : 8;
  ok = ok && (!pairs || (ring >= 1 && ring <= PAIRS_MAX));
  ok = ok && !grow(&db->side, &db->side_capacity, row_bytes * ring);
  if (!ok) return false;
  LOCK(&db->lock);
  db->job = j;
  db->arena = arena;
  db->row_bytes = row_bytes;
  db->ring = ring;
  db->exported = db->deblocked = 0;
  db->error = NULL;
  db->pairs = pairs;
  db->npairs = pairs ? ring : 0;
  db->wmbs = h->wmbs;
  if (pairs) memset(db->cols, 0, sizeof(db->cols));
  db->producers_done = db->stuck = false;
  db->active = true;
  UNLOCK(&db->lock);
  return true;
}

// After the worker's decoder began a picture: hand its deblocking to the
// worker's deblocker when the picture allows it. Returns whether it did.
static bool split_begin(worker* w, const picture_job* j, const slice_job* s, wuffs_base__slice_u8 rbsp,
                        wuffs_base__slice_u8 arena) {
  if (!w->db || j->planes != 1) return false;
  wuffs_h264__decoder__set_deblock_split(w->dec, 1);
  if (!wuffs_h264__decoder__deblock_split(w->dec)) return false;
  if (deblocker_begin(w, j, s, rbsp, arena)) return true;
  wuffs_h264__decoder__set_deblock_split(w->dec, 0);
  return false;
}

// Exports the row that decoder d (the worker's, or its reconstructor's)
// just finished to the deblocker.
// Counts n more pair columns of pair row pr of an MBAFF split picture.
static void mark_pair_cols(deblocker* db, unsigned pr, unsigned n) {
  if (!n) return;
  LOCK(&db->lock);
  if (pr < db->npairs) {
    // Overlapping slices count past wmbs: the row never completes, and the
    // picture decodes again unsplit (split_end).
    db->cols[pr] += n;
  }
  COND_BROADCAST(&db->cond);
  UNLOCK(&db->lock);
}

// After the last slice of a slice group of an MBAFF split picture: exports
// the pair columns of its unfinished pair row.
static const char* split_tail(worker* w, wuffs_h264__decoder* d) {
  deblocker* db = w->db;
  const char* error = status_text(wuffs_h264__decoder__export_tail(
      d, wuffs_base__make_slice_u8(db->side, db->row_bytes * db->npairs)));
  if (!error) mark_pair_cols(db, wuffs_h264__decoder__last_export_pair(d), wuffs_h264__decoder__last_export_cols(d));
  return error;
}

static const char* split_row(worker* w, wuffs_h264__decoder* d) {
  deblocker* db = w->db;
  if (db->pairs) {
    const char* error = status_text(wuffs_h264__decoder__export_row(
        d, wuffs_base__make_slice_u8(db->side, db->row_bytes * db->npairs)));
    if (!error) mark_pair_cols(db, wuffs_h264__decoder__last_export_pair(d), wuffs_h264__decoder__last_export_cols(d));
    return error;
  }
  // Rows of MBAFF frames come in pairs: r counts exports (pair rows).
  unsigned pairs = wuffs_h264__decoder__split_rows(d);
  unsigned r = (wuffs_h264__decoder__decoded_rows(d) + pairs - 1) / pairs;
  LOCK(&db->lock);
  while (db->exported - db->deblocked >= db->ring) COND_WAIT(&db->cond, &db->lock);
  UNLOCK(&db->lock);
  if (r != db->exported + 1) return "H.264 split deblocking out of order.";
  uint8_t* row = db->side + (size_t)((r - 1) % db->ring) * db->row_bytes;
  const char* error = status_text(wuffs_h264__decoder__export_row(d, wuffs_base__make_slice_u8(row, db->row_bytes)));
  if (error) return error;
  LOCK(&db->lock);
  db->exported = r;
  COND_BROADCAST(&db->cond);
  UNLOCK(&db->lock);
  return NULL;
}

// Waits for reference rows that decoder d needs (after "@h264 reference
// wait") and refreshes its view of the progress of job j's references.
static void wait_reference(h264_host* h, wuffs_h264__decoder* d, const picture_job* j) {
  unsigned ws = wuffs_h264__decoder__waiting_slot(d) & 63;
  unsigned wp = wuffs_h264__decoder__waiting_parity(d) & 1;
  unsigned wl = wuffs_h264__decoder__waiting_lines(d);
  LOCK(&h->lock);
  while (h->progress[ws][wp] < wl) {
    h->progress_waiters++;
    COND_WAIT(&h->progress_cond, &h->lock);
    h->progress_waiters--;
  }
  refresh_progress(h, d, j->refs);
  UNLOCK(&h->lock);
}

// Reconstructs macroblock row r of the reconstructor's picture and hands
// it to the deblocker.
static const char* reconstruct_row(worker* w, unsigned r) {
  h264_host* h = w->host;
  reconstructor* rc = w->rc;
  wuffs_h264__decoder* d = rc->dec;
  const picture_job* j = rc->job;
  wuffs_base__slice_u8 rec = wuffs_base__make_slice_u8(rc->rec + (size_t)(r % rc->ring) * rc->row_bytes, rc->row_bytes);
  for (;;) {
    wuffs_base__status status = wuffs_h264__decoder__recon_row(d, rc->arena, rec);
    if (!status.repr) break;
    if (status.repr == wuffs_h264__note__h264_slice_change) {
      // slice_num n is the plane's n-th slice: the job's n-th slice, as
      // split pictures have one colour plane.
      unsigned n = wuffs_h264__decoder__recon_needed_slice(d);
      if (n < 1 || n > j->nslices) return "H.264 split reconstruction: bad slice.";
      const slice_job* s = &j->slices[n - 1];
      wuffs_base__slice_u8 rbsp = wuffs_base__make_slice_u8(j->data + s->offset, s->length);
      status = wuffs_h264__decoder__parse_slice_header(d, rbsp, s->nal_type, s->nal_ref_idc);
      if (status.repr) return status_text(status);
      apply_slice(d, j, s);
      if (h->nworkers > 1) {
        LOCK(&h->lock);
        refresh_progress(h, d, j->refs);
        UNLOCK(&h->lock);
      }
      wuffs_h264__decoder__recon_slice_begin(d, n);
      continue;
    }
    if (status.repr == wuffs_h264__note__h264_reference_wait && h->nworkers > 1) {
      wait_reference(h, d, j);
      continue;
    }
    return status_text(status);
  }
  return split_row(w, d);
}

#ifdef _WIN32
static DWORD WINAPI reconstructor_main(LPVOID argument)
#else
static void* reconstructor_main(void* argument)
#endif
{
  worker* w = argument;
  reconstructor* rc = w->rc;
  helper_priority(w->host->low_priority);
  LOCK(&rc->lock);
  for (;;) {
    while (!rc->quit && !(rc->active && rc->built < rc->parsed)) COND_WAIT(&rc->cond, &rc->lock);
    if (rc->quit) break;
    unsigned r = rc->built;
    bool failed = rc->error != NULL;
    UNLOCK(&rc->lock);
    const char* error = NULL;
    if (!failed) {
      PROF(prof_stage(w->host, w, 2, (int64_t)rc->job->sequence);)
      error = reconstruct_row(w, r);
      PROF(prof_stage(w->host, w, 2, -1);)
    }
    LOCK(&rc->lock);
    if (error && !rc->error) rc->error = error;
    rc->built = r + 1;
    COND_BROADCAST(&rc->cond);
  }
  UNLOCK(&rc->lock);
#ifdef _WIN32
  return 0;
#else
  return NULL;
#endif
}

// ---------------- Slice groups of MBAFF split pictures (see slicer)

// Decodes slices [first, end) of job j as one slice group with decoder d.
// Sets *gap when they are not in order without gaps, and *mbs to the
// macroblocks decoded.
static const char* run_slice_group(worker* w, wuffs_h264__decoder* d, const picture_job* j, unsigned first,
                                   unsigned end, wuffs_base__slice_u8 arena, wuffs_base__slice_u8 motion, bool* gap,
                                   uint32_t* mbs) {
  h264_host* h = w->host;
  uint32_t start = 0;
  for (unsigned i = first; i < end; ++i) {
    const slice_job* s = &j->slices[i];
    wuffs_base__slice_u8 rbsp = wuffs_base__make_slice_u8(j->data + s->offset, s->length);
    wuffs_base__status status = wuffs_h264__decoder__parse_slice_header(d, rbsp, s->nal_type, s->nal_ref_idc);
    if (status.repr) return status_text(status);
    if (i == first) {
      status = wuffs_h264__decoder__begin_picture(d, (uint32_t)j->slot);
      if (status.repr) return status_text(status);
      wuffs_h264__decoder__set_refs_complete(d, 0);
      wuffs_h264__decoder__set_deblock_split(d, 1);
      if (!wuffs_h264__decoder__deblock_split(d)) return "H.264 slice group without split deblocking.";
      status = wuffs_h264__decoder__begin_slice_group(d, i + 1);
      if (status.repr) return status_text(status);
      start = wuffs_h264__decoder__decoded_mbs(d);
    }
    apply_slice(d, j, s);
    LOCK(&h->lock);
    refresh_progress(h, d, j->refs);
    UNLOCK(&h->lock);
    for (;;) {
      status = wuffs_h264__decoder__decode_slice(d, arena, motion, rbsp);
      if (!status.repr) break;
      if (status.repr == wuffs_h264__note__h264_split_gap) {
        *gap = true;
        return NULL;
      }
      if (status.repr == wuffs_h264__note__h264_row_complete) {
        const char* error = split_row(w, d);
        if (error) return error;
        continue;
      }
      if (status.repr == wuffs_h264__note__h264_reference_wait) {
        wait_reference(h, d, j);
        continue;
      }
      return status_text(status);
    }
  }
  const char* error = split_tail(w, d);
  *mbs = wuffs_h264__decoder__decoded_mbs(d) - start;
  return error;
}

#ifdef _WIN32
static DWORD WINAPI slicer_main(LPVOID argument)
#else
static void* slicer_main(void* argument)
#endif
{
  slicer* g = argument;
  helper_priority(g->low_priority);
  LOCK(&g->lock);
  for (;;) {
    while (!g->quit && !g->posted) COND_WAIT(&g->cond, &g->lock);
    if (g->quit) break;
    g->posted = false;
    UNLOCK(&g->lock);
    bool gap = false;
    uint32_t mbs = 0;
    const char* error = run_slice_group(g->w, g->dec, g->job, g->first, g->end, g->arena, g->motion, &gap, &mbs);
    // The next picture begins it again; finish_picture! only ends this one.
    wuffs_h264__decoder__finish_picture(g->dec);
    LOCK(&g->lock);
    g->error = error;
    g->gap = gap;
    g->mbs = mbs;
    g->done = true;
    COND_BROADCAST(&g->cond);
  }
  UNLOCK(&g->lock);
#ifdef _WIN32
  return 0;
#else
  return NULL;
#endif
}

// For an MBAFF split picture whose first slice the worker's decoder began:
// splits slices [first, end) of plane 0 into slice groups of about equal
// macroblock counts (by first_mb_in_slice) and hands every group but the
// first to a slicer. Returns where the worker's own group ends (end when it
// keeps them all) and sets *posted to the slicers used.
static unsigned post_slice_groups(worker* w, const picture_job* j, unsigned first, unsigned end,
                                  wuffs_base__slice_u8 arena, wuffs_base__slice_u8 motion, unsigned* posted) {
  h264_host* h = w->host;
  *posted = 0;
  unsigned groups = h->groups;
  if (groups < 2 || end - first < 2) return end;
  uint32_t pairs = h->wmbs * (h->hmbs / 2);
  for (unsigned i = first; i < end; ++i) {
    // Planes, and slices in raster order without repeats.
    if (j->slices[i].plane != 0 || j->slices[i].first_mb >= pairs) return end;
    if (i > first && j->slices[i].first_mb <= j->slices[i - 1].first_mb) return end;
  }
  if (groups > end - first) groups = end - first;
  // Slicers from the pool: fewer groups when other pictures hold them.
  w->nslicers = 0;
  LOCK(&h->lock);
  for (unsigned i = 0; i < h->nslicers && w->nslicers + 1 < groups; ++i) {
    if (h->slicers[i]->taken) continue;
    h->slicers[i]->taken = true;
    h->slicers[i]->w = w;
    w->sl[w->nslicers++] = h->slicers[i];
  }
  UNLOCK(&h->lock);
  groups = w->nslicers + 1;
  // Group g starts at the first slice that starts at or past g / groups of
  // the picture, and at least one slice after group g - 1.
  unsigned starts[GROUPS_MAX + 1];
  starts[0] = first;
  unsigned n = 1;
  for (unsigned g = 1; g < groups; ++g) {
    uint32_t target = (uint32_t)(((uint64_t)pairs * g) / groups);
    unsigned i = starts[n - 1] + 1;
    while (i < end && j->slices[i].first_mb < target) i++;
    if (i >= end) break;
    starts[n++] = i;
  }
  starts[n] = end;
  for (unsigned g = 1; g < n; ++g) {
    slicer* s = w->sl[g - 1];
    if (s->param_generation != h->param_generation && replay_into(w, s->dec, &s->param_generation)) {
      n = g;  // This slicer cannot take it: the earlier groups take the rest.
      break;
    }
  }
  // The slicers left over go back.
  LOCK(&h->lock);
  while (w->nslicers + 1 > n) w->sl[--w->nslicers]->taken = false;
  UNLOCK(&h->lock);
  for (unsigned g = 1; g < n; ++g) {
    slicer* s = w->sl[g - 1];
    LOCK(&s->lock);
    s->job = j;
    s->first = starts[g];
    s->end = g + 1 < n ? starts[g + 1] : end;
    s->arena = arena;
    s->motion = motion;
    s->error = NULL;
    s->gap = false;
    s->mbs = 0;
    s->done = false;
    s->posted = true;
    COND_BROADCAST(&s->cond);
    UNLOCK(&s->lock);
  }
  *posted = n - 1;
  return n > 1 ? starts[1] : end;
}

// Waits for the slice groups that post_slice_groups handed out; adds their
// macroblocks to the worker's decoder.
static const char* wait_slice_groups(worker* w, unsigned posted, bool* gap) {
  const char* error = NULL;
  uint32_t mbs = 0;
  for (unsigned g = 0; g < posted; ++g) {
    slicer* s = w->sl[g];
    LOCK(&s->lock);
    while (!s->done) COND_WAIT(&s->cond, &s->lock);
    if (s->error && !error) error = s->error;
    if (s->gap) *gap = true;
    mbs += s->mbs;
    UNLOCK(&s->lock);
  }
  wuffs_h264__decoder__add_decoded_mbs(w->dec, mbs);
  LOCK(&w->host->lock);
  while (w->nslicers) w->sl[--w->nslicers]->taken = false;
  UNLOCK(&w->host->lock);
  return error;
}

// After the worker's decoder began a picture: split its reconstruction and
// deblocking off to the worker's reconstructor and deblocker when the
// picture allows it. Returns whether it did.
static bool rsplit_begin(worker* w, const picture_job* j, const slice_job* s, wuffs_base__slice_u8 rbsp,
                         wuffs_base__slice_u8 arena) {
  h264_host* h = w->host;
  reconstructor* rc = w->rc;
  if (!rc || !w->db || j->planes != 1) return false;
  if (!wuffs_h264__decoder__record_split_ok(w->dec)) return false;
  wuffs_h264__decoder* d = rc->dec;
  bool ok = true;
  if (rc->param_generation != h->param_generation) ok = !replay_into(w, d, &rc->param_generation);
  ok = ok && !wuffs_h264__decoder__parse_slice_header(d, rbsp, s->nal_type, s->nal_ref_idc).repr;
  ok = ok && !wuffs_h264__decoder__begin_picture(d, (uint32_t)j->slot).repr;
  if (ok) {
    wuffs_h264__decoder__set_refs_complete(d, h->nworkers > 1 ? 0 : 1);
    wuffs_h264__decoder__set_deblock_split(d, 1);
    ok = wuffs_h264__decoder__deblock_split(d) != 0;
    wuffs_h264__decoder__recon_begin(d);
  }
  size_t row_bytes = (size_t)WUFFS_H264__RECORD_BYTES * h->wmbs;
  unsigned ring = 3;
  ok = ok && !grow(&rc->rec, &rc->rec_capacity, row_bytes * ring);
  ok = ok && deblocker_begin(w, j, s, rbsp, arena);
  if (!ok) return false;
  wuffs_h264__decoder__set_record_split(w->dec, 1);
  if (!wuffs_h264__decoder__record_split(w->dec)) {
    split_end(w);
    return false;
  }
  LOCK(&rc->lock);
  rc->job = j;
  rc->arena = arena;
  rc->row_bytes = row_bytes;
  rc->ring = ring;
  rc->parsed = rc->built = 0;
  rc->error = NULL;
  rc->active = true;
  UNLOCK(&rc->lock);
  return true;
}

// The record row for the worker's decoder's current macroblock row, once
// the reconstructor has freed it.
static wuffs_base__slice_u8 rsplit_row(worker* w) {
  reconstructor* rc = w->rc;
  unsigned r = wuffs_h264__decoder__decoded_rows(w->dec);
  LOCK(&rc->lock);
  while (r - rc->built >= rc->ring) COND_WAIT(&rc->cond, &rc->lock);
  UNLOCK(&rc->lock);
  return wuffs_base__make_slice_u8(rc->rec + (size_t)(r % rc->ring) * rc->row_bytes, rc->row_bytes);
}

// The worker's decoder parsed another row.
static void rsplit_parsed(worker* w) {
  reconstructor* rc = w->rc;
  LOCK(&rc->lock);
  rc->parsed = wuffs_h264__decoder__decoded_rows(w->dec);
  COND_BROADCAST(&rc->cond);
  UNLOCK(&rc->lock);
}

// Waits for the reconstructor to finish the parsed rows.
static const char* rsplit_end(worker* w) {
  reconstructor* rc = w->rc;
  LOCK(&rc->lock);
  while (rc->built < rc->parsed) COND_WAIT(&rc->cond, &rc->lock);
  rc->active = false;
  const char* error = rc->error;
  UNLOCK(&rc->lock);
  return error;
}

// Waits for the deblocker to finish the exported rows.
static const char* split_end(worker* w) {
  deblocker* db = w->db;
  LOCK(&db->lock);
  if (db->pairs) {
    db->producers_done = true;
    COND_BROADCAST(&db->cond);
    while (db->deblocked < db->npairs && !db->stuck) COND_WAIT(&db->cond, &db->lock);
  }
  while (db->deblocked < db->exported) COND_WAIT(&db->cond, &db->lock);
  db->active = false;
  const char* error = db->error;
  UNLOCK(&db->lock);
  return error;
}

static void refresh_progress(h264_host* h, wuffs_h264__decoder* d, uint64_t refs) {
  for (unsigned s = 0; s < SLOTS_MAX; ++s) {
    if ((refs >> s) & 1) wuffs_h264__decoder__set_progress(d, s, h->progress[s][0], h->progress[s][1]);
  }
}

// Sets the references, weights and colocated picture of slice s of job j.
static void apply_slice(wuffs_h264__decoder* d, const picture_job* j, const slice_job* s) {
  for (unsigned l = 0; l < 2; ++l) {
    for (unsigned r = 0; r < s->count[l]; ++r) {
      wuffs_h264__decoder__set_ref_slot(d, l, r, (uint32_t)s->list[l][r]);
    }
  }
  if (s->implicit) {
    for (unsigned i0 = 0; i0 < s->count[0]; ++i0) {
      for (unsigned i1 = 0; i1 < s->count[1]; ++i1) {
        int wt = 32;
        if (!s->long_term[0][i0] && !s->long_term[1][i1]) {
          int scale = dist_scale(j->cur_poc, s->poc[0][i0], s->poc[1][i1]);
          if (scale != NO_SCALE && (scale >> 2) >= -64 && (scale >> 2) <= 128) wt = 64 - (scale >> 2);
        }
        wuffs_h264__decoder__set_implicit_weight(d, i0, i1, (uint32_t)(wt + 64));
      }
    }
  }
  if (s->temporal && s->count[1]) {
    for (unsigned i0 = 0; i0 < s->count[0]; ++i0) {
      int scale = s->long_term[0][i0] ? NO_SCALE : dist_scale(j->cur_poc, s->poc[0][i0], s->poc[1][0]);
      if (scale == NO_SCALE) scale = 256;
      wuffs_h264__decoder__set_direct_scale(d, i0, (uint32_t)(scale + 1024));
    }
  }
  if (s->mbaff && (s->implicit || (s->temporal && s->count[1]))) {
    // MBAFF field macroblocks of parity p: field ref_idx r is the field
    // of frame r / 2 with parity (r & 1) ^ p, and the current picture
    // order count is that of field p (as FFmpeg's implicit_weight_table
    // and dist_scale_factor_field).
    for (unsigned p = 0; p < 2; ++p) {
      int32_t cur = s->cur_fpoc[p];
      for (unsigned r0 = 0; r0 < 2u * s->count[0]; ++r0) {
        int32_t poc0 = s->fpoc[0][r0 >> 1][(r0 & 1) ^ p];
        bool long0 = s->long_term[0][r0 >> 1];
        if (s->implicit) {
          for (unsigned r1 = 0; r1 < 2u * s->count[1]; ++r1) {
            int wt = 32;
            if (!long0 && !s->long_term[1][r1 >> 1]) {
              int scale = dist_scale(cur, poc0, s->fpoc[1][r1 >> 1][(r1 & 1) ^ p]);
              if (scale != NO_SCALE && (scale >> 2) >= -64 && (scale >> 2) <= 128) wt = 64 - (scale >> 2);
            }
            wuffs_h264__decoder__set_implicit_weight_field(d, p, r0, r1, (uint32_t)(wt + 64));
          }
        }
        if (s->temporal && s->count[1]) {
          int scale = long0 ? NO_SCALE : dist_scale(cur, poc0, s->fpoc[1][0][p]);
          if (scale == NO_SCALE) scale = 256;
          wuffs_h264__decoder__set_direct_scale_field(d, p, r0, (uint32_t)(scale + 1024));
        }
      }
    }
  }
  wuffs_h264__decoder__set_x264_build(d, s->x264_build);
  if (s->type == 1) {
    wuffs_h264__decoder__set_colocated(d, (uint32_t)s->col & 63, s->col_short ? 1 : 0, s->col_fields ? 1 : 0,
                                       s->col_parity);
  }
}

// Decodes the slices of colour plane "plane" of a job: all of them without
// separate colour planes. With separate colour planes, each plane decodes
// like a monochrome picture into its plane of the 4:4:4 slot, with its own
// motion arena (direct prediction reads the same plane's colocated motion),
// and other pictures wait for rows of the last plane only, which follow every
// row of the first two.
static const char* run_plane_once(worker* w, picture_job* j, unsigned plane, bool allow_split, bool* gap) {
  h264_host* h = w->host;
  wuffs_h264__decoder* d = w->dec;
  bool threaded = h->nworkers > 1;
  bool publish = threaded && plane + 1 == j->planes;
  const char* error = NULL;
  size_t offset = plane * h->y_size;
  wuffs_base__slice_u8 arena = wuffs_base__make_slice_u8(h->arena + offset, h->arena_size - offset);
  wuffs_base__slice_u8 motion = wuffs_base__make_slice_u8(h->motion + plane * h->motion_size, h->motion_size);
  bool started = false;
  bool split = false;
  bool rsplit = false;  // Also split reconstruction (then split).
  unsigned groups_posted = 0;  // Slice groups on slicers (MBAFF split).
  unsigned own_end = j->nslices;  // The end of the worker's own slices.
  for (unsigned i = 0; i < own_end && !error && !*gap; ++i) {
    const slice_job* s = &j->slices[i];
    if (s->plane != plane) continue;
    wuffs_base__slice_u8 rbsp = wuffs_base__make_slice_u8(j->data + s->offset, s->length);
    wuffs_base__status status = wuffs_h264__decoder__parse_slice_header(d, rbsp, s->nal_type, s->nal_ref_idc);
    if (status.repr) {
      error = status_text(status);
      break;
    }
    if (!started) {
      status = wuffs_h264__decoder__begin_picture(d, (uint32_t)j->slot);
      if (status.repr) {
        error = status_text(status);
        break;
      }
      wuffs_h264__decoder__set_refs_complete(d, threaded ? 0 : 1);
      // Arbitrary slice order: slices of the plane out of raster order
      // decode in whole-picture mode (as pictures with slice groups do).
      bool aso = false;
      uint32_t last = 0;
      bool any = false;
      for (unsigned k = i; k < j->nslices; ++k) {
        if (j->slices[k].plane != plane) continue;
        if (any && j->slices[k].first_mb <= last) aso = true;
        last = j->slices[k].first_mb;
        any = true;
      }
      if (aso) wuffs_h264__decoder__set_whole_picture(d, 1);
      started = true;
      rsplit = allow_split && rsplit_begin(w, j, s, rbsp, arena);
      split = rsplit || (allow_split && split_begin(w, j, s, rbsp, arena));
      if (split && !rsplit && w->db->pairs) {
        status = wuffs_h264__decoder__begin_slice_group(d, i + 1);
        if (status.repr) {
          error = status_text(status);
          break;
        }
        own_end = post_slice_groups(w, j, i, j->nslices, arena, motion, &groups_posted);
      }
      if (threaded && h->split) {
        unsigned busy = !split ? 1 : rsplit ? 3 : 2 + groups_posted;
        LOCK(&h->lock);
        if (h->split_last != busy) {
          h->split_last = busy;
          COND_BROADCAST(&h->work_cond);
        }
        UNLOCK(&h->lock);
      }
    }
    apply_slice(d, j, s);
    if (threaded) {
      LOCK(&h->lock);
      refresh_progress(h, d, j->refs);
      UNLOCK(&h->lock);
    }
    for (;;) {
      if (rsplit) {
        status = wuffs_h264__decoder__decode_slice_records(d, arena, motion, rsplit_row(w), rbsp);
      } else {
        status = wuffs_h264__decoder__decode_slice(d, arena, motion, rbsp);
      }
      if (!status.repr) break;
      if (status.repr == wuffs_h264__note__h264_split_gap) {
        *gap = true;
        break;
      }
      if (status.repr == wuffs_h264__note__h264_row_complete) {
#ifdef H264_HOST_TRACE
        if (!threaded) trace_row(d, j->slot, h->wmbs, wuffs_h264__decoder__decoded_rows(d) - 1, h->wmbs);
#endif
        if (rsplit) {
          rsplit_parsed(w);
        } else if (split) {
          error = split_row(w, d);
          if (error) break;
        } else if (publish) {
          publish_rows(h, j, wuffs_h264__decoder__decoded_rows(d));
        }
        continue;
      }
      if (status.repr == wuffs_h264__note__h264_reference_wait && threaded) {
        unsigned ws = wuffs_h264__decoder__waiting_slot(d) & 63;
        unsigned wp = wuffs_h264__decoder__waiting_parity(d) & 1;
        unsigned wl = wuffs_h264__decoder__waiting_lines(d);
        PROF(int64_t wait_start = host_now_ns(); prof_wait(h, w, true);)
        LOCK(&h->lock);
        while (h->progress[ws][wp] < wl) {
          h->progress_waiters++;
          COND_WAIT(&h->progress_cond, &h->lock);
          h->progress_waiters--;
        }
        refresh_progress(h, d, j->refs);
        UNLOCK(&h->lock);
        PROF(prof_wait(h, w, false); w->prof_refwait_ns += host_now_ns() - wait_start; w->prof_refwaits++;)
        continue;
      }
      error = status_text(status);
#ifdef H264_HOST_TRACE
      if (!threaded) {
        trace_row(d, j->slot, h->wmbs, d->private_impl.f_mb_y, d->private_impl.f_mb_x + 1);
        trace_flush(j->slot);
      }
#endif
      break;
    }
  }
  if (split && w->db->pairs) {
    // The worker's own slice group ends like the others.
    if (!error && !*gap) error = split_tail(w, d);
    const char* group_error = wait_slice_groups(w, groups_posted, gap);
    if (!error) error = group_error;
  }
  if (rsplit) {
    const char* split_error = rsplit_end(w);
    if (!error) error = split_error;
  }
  if (split) {
    const char* split_error = split_end(w);
    if (!error) error = split_error;
    // An MBAFF split picture whose slices leave a gap decodes again unsplit.
    // After an error, the pair rows above it are deblocked as the unsplit
    // path leaves them, and the picture is not decoded again (a damaged
    // picture may predict from its own slot).
    if (w->db->pairs && w->db->stuck && !error) *gap = true;
  }
  if (*gap) {
    wuffs_h264__decoder__finish_picture(d);
    return NULL;
  }
  if (started) {
    if (!error) {
      // Pictures in whole-picture mode are deblocked and written out here.
      wuffs_base__status status = wuffs_h264__decoder__finish_whole(d, arena);
      error = status_text(status);
    }
    wuffs_base__status status = wuffs_h264__decoder__finish_picture(d);
    if (!error) error = status_text(status);
  } else if (!error && j->planes > 1) {
    error = "H.264 picture without all of its colour planes.";
  }
  return error;
}

// Decodes the slices of colour plane "plane" of a job, split over threads
// when it can be. A split picture whose slices leave a gap (or overlap)
// decodes again unsplit, as the rows already written are the same.
static const char* run_plane(worker* w, picture_job* j, unsigned plane) {
  bool gap = false;
  const char* error = run_plane_once(w, j, plane, true, &gap);
  if (gap) {
    gap = false;
    error = run_plane_once(w, j, plane, false, &gap);
  }
  return error;
}

// The planes are independent, so the slices of different colour planes may
// interleave in the stream: decode plane 0, then planes 1 and 2.
static const char* run_job(worker* w, picture_job* j) {
  j->start_ns = host_now_ns();
  PROF(prof_job_begin(w->host, w, j); w->prof_refwait_ns = 0; w->prof_refwaits = 0;)
  if (w->param_generation != w->host->param_generation) {
    const char* error = replay_parameter_sets(w);
    if (error) return error;
  }
  const char* error = NULL;
  for (unsigned plane = 0; plane < j->planes && !error; ++plane) error = run_plane(w, j, plane);
  PROF(prof_job_end(w->host, w, j, w->prof_refwait_ns, w->prof_refwaits);)
  return error;
}

// Called with the host lock held. The parser can add workers up to this
// limit and the workers observe the same limit when taking jobs.
static unsigned worker_limit(const h264_host* h) {
  if (h->split_last <= 1) return h->nworkers;
  unsigned n = h->split_workers ? h->split_workers : h->threads / h->split_last;
  return n > h->nworkers ? h->nworkers : n ? n : 1;
}

static void finish_job(h264_host* h, picture_job* j, const char* error) {
  int64_t now = host_now_ns();
  LOCK(&h->lock);
  h->slot[j->slot].decode_ns = now - j->start_ns;
  h->slot[j->slot].submit_ns = now - j->queued_ns;
  j->error = error;
  j->state = JOB_DONE;
  // Even a failed picture counts as complete so that no worker waits forever.
  if (!j->field || !j->bottom) h->progress[j->slot][0] = 8 * h->hmbs;
  if (!j->field || j->bottom) h->progress[j->slot][1] = 8 * h->hmbs;
  COND_BROADCAST(&h->progress_cond);
  COND_BROADCAST(&h->done_cond);
  if (h->nworkers > 1) {
    h->running--;
    COND_BROADCAST(&h->work_cond);
  }
  UNLOCK(&h->lock);
}

#ifdef _WIN32
static DWORD WINAPI worker_main(LPVOID argument)
#else
static void* worker_main(void* argument)
#endif
{
  worker* w = argument;
  h264_host* h = w->host;
  helper_priority(h->low_priority);
  for (;;) {
    LOCK(&h->lock);
    picture_job* j = NULL;
    while (!h->quit) {
      if (h->running < worker_limit(h)) {
        for (unsigned i = 0; i < JOBS_MAX; ++i) {
          if (h->jobs[i].state == JOB_QUEUED && h->jobs[i].sequence == h->next_run) {
            j = &h->jobs[i];
            break;
          }
        }
      }
      if (j) break;
      COND_WAIT(&h->work_cond, &h->lock);
    }
    if (!j) {
      UNLOCK(&h->lock);
      break;
    }
    j->state = JOB_RUNNING;
    h->running++;
    h->next_run++;
    COND_BROADCAST(&h->work_cond);
    UNLOCK(&h->lock);
    finish_job(h, j, run_job(w, j));
  }
#ifdef _WIN32
  return 0;
#else
  return NULL;
#endif
}

// ---------------- Pictures on the parsing thread

static picture_job* new_job(h264_host* h) {
  LOCK(&h->lock);
  reap_locked(h);
  // Keep at most one queued job beyond the workers.
  while (h->inflight >= h->max_inflight) wait_job_locked(h);
  picture_job* j = NULL;
  for (unsigned i = 0; i < JOBS_MAX; ++i) {
    if (h->jobs[i].state == JOB_FREE) {
      j = &h->jobs[i];
      break;
    }
  }
  if (j) {
    j->state = JOB_BUILDING;
    j->size = 0;
    j->nslices = 0;
    j->refs = 0;
    j->metadata_ref = false;
    j->error = NULL;
  }
  UNLOCK(&h->lock);
  return j;
}

static int allocate_slot(h264_host* h) {
  LOCK(&h->lock);
  reap_locked(h);
  int s = find_free_slot(h);
  while (s == NO_SLOT && h->inflight) {
    wait_job_locked(h);
    s = find_free_slot(h);
  }
  if (s != NO_SLOT) h->progress[s][0] = h->progress[s][1] = 0;
  UNLOCK(&h->lock);
  return s;
}

static bool start_workers(h264_host* h, bool mbaff);

static const char* start_picture(h264_host* h, unsigned nal_type, unsigned nal_ref_idc) {
  wuffs_h264__decoder* d = h->dec;
  unsigned sps = wuffs_h264__decoder__slice_sps_id(d);
  bool idr = nal_type == 5;
  bool field = wuffs_h264__decoder__slice_field_pic(d) != 0;
  unsigned bottom = field ? wuffs_h264__decoder__slice_bottom_field(d) & 1 : 0;
  uint32_t frame_num = wuffs_h264__decoder__slice_frame_num(d);
  // The second field of a frame: opposite parity, same frame_num, both
  // reference fields or both not, and not an IDR picture.
  bool second = false;
  if (h->pending != NO_SLOT) {
    const slot_info* p = &h->slot[h->pending];
    second = field && !idr && bottom != (p->fields >> 1) && frame_num == p->frame_num &&
             (nal_ref_idc != 0) == h->pending_ref && !p->idr_mmco5;
    if (!second) {
      release_pending(h);
      while (count_waiting(h) > h->reorder || count_stored(h) > h->dpb_frames) {
        if (!bump(h)) break;
      }
    }
  }
  // Decoding may also begin at an I picture, such as an open-GOP sync sample.
  // Pictures that refer to earlier pictures then use substitutes.
  bool recovery = !idr && !h->have_sequence;
  if (recovery && wuffs_h264__decoder__slice_type(d) != 2) {
    return "H.264 decoding must start at an IDR or I picture.";
  }
  // An IDR or exact recovery-point check stops before its first coded
  // picture. Only a host doing reconstruction needs the worker pool.
  bool mbaff = h->groups > 1 && h->nworkers > 1 && wuffs_h264__decoder__slice_mbaff(d);
  bool grow_pool = h->workers_ready < h->nworkers || (mbaff && !h->nslicers);
  if (h->workers_failed || (grow_pool && !start_workers(h, mbaff))) {
    h->workers_failed = true;
    return "Cannot start H.264 decoder workers.";
  }
  if (idr || recovery) {
    if (!wuffs_h264__decoder__slice_no_output_of_prior_pics(d)) {
      flush_output(h, true);
    } else {
      flush_output(h, false);
    }
    unmark_all(h);
    const char* error = activate_sps(h, sps);
    if (error) return error;
    h->have_sequence = true;
    h->prev_ref_frame_num = 0;
    h->strict_active = false;
    if (recovery && h->strict) {
      uint32_t rp = h->unit_recovery;
      h->strict_active = true;
      h->strict_unsafe = false;
      h->strict_hidden = h->max_refs;
      h->strict_sei = (rp >> 31) && ((rp >> 24) & 1) && (rp & 0xFFFFFF) != 0xFFFFFF;
      h->strict_recovered = false;
      uint32_t max = 1u << wuffs_h264__decoder__sps_log2_max_frame_num(d, sps);
      h->strict_recovery_frame = (uint32_t)((frame_num + (uint64_t)(rp & 0xFFFFFF)) % max);
    }
    if (recovery) {
      h->prev_poc_msb = h->prev_poc_lsb = 0;
      h->prev_frame_num_offset = 0;
      h->prev_frame_num = frame_num;
      h->prev_mmco5 = false;
      // No frame_num gap before the first picture.
      uint32_t max = 1u << wuffs_h264__decoder__sps_log2_max_frame_num(d, sps);
      h->prev_ref_frame_num = (frame_num + max - 1) % max;
    }
  } else if (sps != h->sps_id) {
    return "H.264 SPS changed outside an IDR picture.";
  }
  h->max_frame_num = 1u << wuffs_h264__decoder__sps_log2_max_frame_num(d, sps);
  h->cur_idr = idr;
  h->cur_nal_ref_idc = nal_ref_idc;
  h->cur_frame_num = frame_num;
  h->cur_field = field;
  h->cur_bottom = bottom;
  h->cur_second = second;
  h->cur_long_term_reference = wuffs_h264__decoder__slice_long_term_reference(d) != 0;
  h->cur_adaptive = wuffs_h264__decoder__slice_adaptive_marking(d) != 0;
  h->cur_mmco_count = wuffs_h264__decoder__slice_mmco_count(d);
  h->cur_mmco5 = false;
  for (unsigned k = 0; k < h->cur_mmco_count && k < 72; ++k) {
    h->cur_mmco_op[k] = (uint8_t)wuffs_h264__decoder__slice_mmco_op(d, k);
    h->cur_mmco_v1[k] = wuffs_h264__decoder__slice_mmco_value1(d, k);
    h->cur_mmco_v2[k] = wuffs_h264__decoder__slice_mmco_value2(d, k);
    if (h->cur_mmco_op[k] == 5) h->cur_mmco5 = true;
  }
  h->cur_frame_num_offset = 0;
  if (!idr && !second) {
    const char* error = fill_frame_num_gap(h);
    if (error) return error;
  }
  if (h->cur_mmco5) {
    // Every earlier picture precedes this one in output order.
    flush_output(h, true);
    h->strict_active = false;  // No earlier reference remains.
  }
  int s;
  if (second) {
    s = h->pending;
    h->pending = NO_SLOT;
  } else {
    s = allocate_slot(h);
    if (s == NO_SLOT) return "No free H.264 picture slot: release output pictures.";
  }
  h->job = new_job(h);
  if (!h->job) return "No free H.264 picture job.";
  h->cur = s;
  slot_info* cur = &h->slot[s];
  if (second) {
    cur->pairing = false;
    cur->fields |= (uint8_t)(1u << bottom);
    cur->second_tag = h->unit_tag;
  } else {
    memset(cur, 0, sizeof(*cur));
    cur->frame_num = frame_num;
    cur->pts = h->unit_pts;
    cur->tag = h->unit_tag;
    cur->second_tag = h->unit_tag;
    cur->idr = idr;
    cur->interlaced = !wuffs_h264__decoder__sps_frame_mbs_only(d, sps);
    cur->full_range = h->full_range;
    cur->range_present = h->range_present;
    cur->matrix = h->matrix;
    cur->primaries = h->primaries;
    cur->transfer = h->transfer;
    cur->coded_fields = field;
    cur->bottom_first = bottom != 0;
    cur->fields = field ? (uint8_t)(1u << bottom) : 3;
  }
  LOCK(&h->lock);
  cur->decoding++;
  UNLOCK(&h->lock);
  compute_poc(h, cur);
#ifdef H264_HOST_TRACE
  if (h->threads == 1) {
    char head[64];
    snprintf(head, sizeof(head), "N %c poc %d\n", "PBI"[wuffs_h264__decoder__slice_type(d) % 3], (int)h->cur_field_poc);
    trace_append(s, head);
  }
#endif
  h->job->slot = s;
  h->job->field = field;
  h->job->bottom = bottom;
  h->job->planes = h->planes;
  h->job->cur_poc = h->cur_field_poc;
  h->cur_planes = 0;
  h->cur_zero = 0;
  return NULL;
}

// Hand the picture to a worker, or decode it here without workers.
static const char* dispatch(h264_host* h) {
  picture_job* j = h->job;
  // The lists also cover the colocated picture for direct prediction.
  // Never start a job that might touch omitted pixels or motion data.
  if (j->metadata_ref) return preroll_conflict(h);
  h->job = NULL;
  LOCK(&h->lock);
  for (unsigned s = 0; s < SLOTS_MAX; ++s) {
    if ((j->refs >> s) & 1) h->slot[s].readers++;
  }
  h->inflight++;
  j->sequence = h->next_sequence++;
  j->state = JOB_QUEUED;
  j->queued_ns = host_now_ns();
  if (h->nworkers > 1) COND_BROADCAST(&h->work_cond);
  UNLOCK(&h->lock);
  if (h->nworkers == 1) {
    LOCK(&h->lock);
    j->state = JOB_RUNNING;
    h->next_run++;
    UNLOCK(&h->lock);
    finish_job(h, j, run_job(&h->workers[0], j));
    LOCK(&h->lock);
    reap_locked(h);
    UNLOCK(&h->lock);
  }
  return NULL;
}

static const char* finish_picture(h264_host* h) {
  if (h->cur == NO_SLOT) return NULL;
  int c = h->cur;
  slot_info* cur = &h->slot[c];
  if (h->cur_mmco5) {
    // tempPicOrderCnt of clause 8.2.1.
    if (!h->cur_field) {
      int32_t temp = cur->top < cur->bottom ? cur->top : cur->bottom;
      cur->top -= temp;
      cur->bottom -= temp;
    } else if (h->cur_bottom) {
      cur->bottom = 0;
    } else {
      cur->top = 0;
    }
    update_poc(cur);
    cur->idr_mmco5 = true;
  }
  if (h->strict_active && h->strict_sei) {
    if (!h->strict_recovered && cur->frame_num == h->strict_recovery_frame) {
      h->strict_recovered = true;
      h->strict_recovery_poc = cur->poc;
      for (unsigned i = 0; i < h->nslots; ++i) {
        if (h->slot[i].waiting && h->slot[i].poc >= cur->poc) h->slot[i].tainted = false;
      }
    }
    cur->tainted = !h->strict_recovered || cur->poc < h->strict_recovery_poc;
  }
  mark_current(h);
  if (h->strict_active) {
    // A conforming stream never holds more than max_num_ref_frames reference
    // frames (H.264 7.4.3.3), so a decode from further back holds at most
    // that many beyond this decode's, also after adaptive marking.
    unsigned held = 0;
    for (unsigned i = 0; i < h->nslots; ++i) held += any_ref(&h->slot[i]);
    unsigned room = held < h->max_refs ? h->max_refs - held : 0;
    if (h->strict_hidden > room) h->strict_hidden = room;
  }
  if (h->cur_nal_ref_idc) {
    if (h->cur_mmco5) {
      h->prev_poc_msb = 0;
      h->prev_poc_lsb = h->cur_field && h->cur_bottom ? 0 : cur->top;
      h->prev_ref_frame_num = 0;
    } else {
      h->prev_poc_msb = h->cur_poc_msb;
      h->prev_poc_lsb = h->cur_poc_lsb;
      h->prev_ref_frame_num = h->cur_frame_num;
    }
  }
  h->prev_mmco5 = h->cur_mmco5;
  h->prev_frame_num_offset = h->cur_frame_num_offset;
  h->prev_frame_num = h->cur_mmco5 ? 0 : h->cur_frame_num;
  if (h->cur_mmco5) cur->frame_num = 0;
  bool first_field = h->cur_field && !h->cur_second;
  if (first_field) {
    // Output waits for the second field.
    cur->pairing = true;
    h->pending = c;
    h->pending_ref = h->cur_nal_ref_idc != 0;
  } else {
    cur->waiting = true;
  }
  h->cur = NO_SLOT;
  // Some B pictures are marked solely for disposable B pictures. Retain
  // all marking and list construction. Every job requiring pixels must
  // pass dispatch, and all omitted references must expire before display.
  bool trial = h->preroll_b && h->preroll == UINT64_MAX && h->cur_nal_ref_idc &&
               h->unit_type == 'B' && h->bit_depth == 8 && h->chroma_format == 1;
  bool candidate = h->preroll && !h->strict && (!h->cur_nal_ref_idc || trial) && !h->cur_idr &&
                   !cur->interlaced && h->planes == 1;
  const char* error = candidate ? NULL : dispatch(h);
  while (!first_field && (count_waiting(h) > h->reorder || count_stored(h) > h->dpb_frames)) {
    if (!bump(h)) break;
  }
  // H.264 7.4.1 and 8.2.5. Preserve every slice header, parameter
  // change, POC update and bump. A finite output bound requires an
  // immediate bump. UINT64_MAX discards this unit wherever it emerges.
  if (!candidate) return error;
  if (h->preroll == UINT64_MAX || (cur->held && h->queue_count + h->rq_count <= h->preroll)) {
    for (unsigned i = 0; i < h->job->nslices; ++i) {
      const slice_job* s = &h->job->slices[i];
      if (trial ? (!s->nal_ref_idc || s->type != 1) : s->nal_ref_idc != 0) return dispatch(h);
    }
    cur->metadata_only = true;
    LOCK(&h->lock);
    --cur->decoding;
    h->job->state = JOB_FREE;
    h->job = NULL;
    UNLOCK(&h->lock);
    return NULL;
  }
  return dispatch(h);
}

static const char* add_slice(h264_host* h, const uint8_t* nal, size_t size) {
  wuffs_h264__decoder* d = h->dec;
  unsigned nal_type = nal[0] & 31;
  unsigned nal_ref_idc = (nal[0] >> 5) & 3;
  if (size < 2) return "Truncated H.264 slice.";
  const char* error = grow(&h->rbsp, &h->rbsp_capacity, size);
  if (error) return error;
  size_t length = unescape_to(d, h->rbsp, h->rbsp_capacity, nal, size);
  wuffs_base__slice_u8 rbsp = wuffs_base__make_slice_u8(h->rbsp, length);
  wuffs_base__status status = wuffs_h264__decoder__parse_slice_header(d, rbsp, nal_type, nal_ref_idc);
  if (status.repr) return status_text(status);
  // Use the same Wuffs header that drives decoding, including the SP to P
  // normalization. Latch in decode order before any picture can be reordered.
  if (!h->unit_type) {
    unsigned type = wuffs_h264__decoder__slice_type(d);
    char letter = nal_type == 5 ? 'K' : type == 2 ? 'I' : type == 1 ? 'B' : 'P';
    h->unit_type = nal_ref_idc ? letter : (char)(letter + ('a' - 'A'));
  }
  if (wuffs_h264__decoder__slice_redundant_pic_cnt(d)) return NULL;
  unsigned plane = wuffs_h264__decoder__slice_colour_plane(d) & 3;
  uint32_t first_mb = wuffs_h264__decoder__slice_first_mb(d);
  if (h->cur != NO_SLOT && first_mb == 0 && ((h->cur_zero >> plane) & 1)) {
    // A second primary picture in one access unit (or, with separate colour
    // planes, a colour plane that began already). With arbitrary slice order
    // the first slice of a picture need not have first_mb_in_slice 0.
    error = finish_picture(h);
    if (error) return error;
  }
  if (h->cur == NO_SLOT) {
    error = start_picture(h, nal_type, nal_ref_idc);
    if (error) return error;
  }
  picture_job* j = h->job;
  if (!first_mb) h->cur_zero |= 1u << plane;
  if (j->planes > 1) {
    h->cur_planes |= 1u << plane;
  } else if (plane) {
    return "#h264: bad h264 slice header";
  }
  if (j->nslices == j->slice_capacity) {
    unsigned c = j->slice_capacity ? 2 * j->slice_capacity : 4;
    slice_job* s = realloc(j->slices, c * sizeof(*s));
    if (!s) return "Cannot allocate H.264 slice state.";
    j->slices = s;
    j->slice_capacity = c;
  }
  slice_job* s = &j->slices[j->nslices];
  memset(s, 0, sizeof(*s));
  s->nal_type = (uint8_t)nal_type;
  s->nal_ref_idc = (uint8_t)nal_ref_idc;
  s->type = (uint8_t)wuffs_h264__decoder__slice_type(d);
  s->col = NO_SLOT;
  s->x264_build = h->x264_build;
  s->plane = (uint8_t)plane;
  s->first_mb = first_mb;
  if (s->type != 2) {
    int lists[2][REFS_MAX + 1];
    unsigned count[2] = {0, 0};
    error = build_lists(h, lists, count);
    if (error) return error;
    for (unsigned l = 0; l < 2; ++l) {
      s->count[l] = (uint8_t)count[l];
      for (unsigned i = 0; i < count[l]; ++i) {
        int r = lists[l][i];
        const slot_info* ri = &h->slot[r & 63];
        s->list[l][i] = (int8_t)r;
        if (h->cur_field) {
          s->poc[l][i] = r >> 6 ? ri->bottom : ri->top;
          s->long_term[l][i] = ri->ref[r >> 6] == 2;
        } else {
          s->poc[l][i] = ri->poc;
          s->long_term[l][i] = frame_ref(ri) == 2;
        }
        s->fpoc[l][i][0] = ri->top;
        s->fpoc[l][i][1] = ri->bottom;
        j->refs |= (uint64_t)1 << (r & 63);
        if (ri->metadata_only) j->metadata_ref = true;
      }
    }
    s->mbaff = wuffs_h264__decoder__slice_mbaff(d) != 0;
    s->cur_fpoc[0] = h->slot[h->cur].top;
    s->cur_fpoc[1] = h->slot[h->cur].bottom;
    if (s->type == 1) {
      int r = lists[1][0];
      const slot_info* col = &h->slot[r & 63];
      s->implicit = wuffs_h264__decoder__slice_weighted_bipred_idc(d) == 2;
      s->temporal = !wuffs_h264__decoder__slice_direct_spatial(d);
      s->col = (int8_t)r;
      s->col_short = !s->long_term[1][0];
      s->col_fields = col->coded_fields;
      if (h->cur_field) {
        s->col_parity = (uint8_t)(r >> 6);
      } else {
        // The field of a field pair closer to the current frame in output
        // order, the bottom one on a tie.
        int64_t dt = (int64_t)col->top - h->cur_field_poc, db = (int64_t)col->bottom - h->cur_field_poc;
        s->col_parity = (dt < 0 ? -dt : dt) < (db < 0 ? -db : db) ? 0 : 1;
      }
    }
  }
  error = grow(&j->data, &j->capacity, j->size + length);
  if (error) return error;
  memcpy(j->data + j->size, h->rbsp, length);
  s->offset = j->size;
  s->length = length;
  j->size += length;
  j->nslices++;
  return NULL;
}

// ---------------- API

void h264_host_set_max_bit_depth(h264_host* h, unsigned bits) {
  h->max_bit_depth = bits < 8 ? 8 : bits > 14 ? 14 : bits;
}

void h264_host_set_sei_hook(h264_host* h, h264_sei_hook hook, void* context) {
  h->sei_hook = hook;
  h->sei_context = context;
}

void h264_host_set_allow_444(h264_host* h, bool allow) {
  h->allow_444 = allow;
}

void h264_host_set_allow_422(h264_host* h, bool allow) {
  h->allow_422 = allow;
}

h264_host* h264_host_create(unsigned threads, unsigned extra_outputs) {
  h264_host* h = calloc(1, sizeof(*h));
  if (!h) return NULL;
#ifdef _WIN32
  // THREAD_MODE_BACKGROUND_BEGIN can lower a preview thread below LOWEST.
  h->low_priority = GetThreadPriority(GetCurrentThread()) <= THREAD_PRIORITY_LOWEST;
#endif
  if (threads < 1) threads = 1;
  if (threads > THREADS_MAX) threads = THREADS_MAX;
  h->threads = threads;
  h->nworkers = threads;
  h->max_bit_depth = 8;
  h->extra_outputs = extra_outputs;
  h->cur = NO_SLOT;
  h->pending = NO_SLOT;
  h->max_long_idx = -1;
  // Split deblocking gives each picture worker a second thread, split
  // reconstruction a third.
  h->split = threads >= 2;
  h->rsplit = threads >= 3;
#ifdef H264_HOST_TUNING
  // Test builds only: thread layouts to compare.
  {
    const char* e = getenv("H264_HOST_SPLIT");
    if (e) h->split = atoi(e) != 0;
    e = getenv("H264_HOST_RSPLIT");
    if (e) h->rsplit = atoi(e) != 0;
    e = getenv("H264_HOST_WORKERS");
    if (e && atoi(e) >= 1) h->nworkers = (unsigned)atoi(e) > THREADS_MAX ? THREADS_MAX : (unsigned)atoi(e);
  }
#endif
  h->rsplit = h->rsplit && h->split;
  // MBAFF frames do not split their reconstruction: their slices decode in
  // up to four slice groups instead (one fewer than the threads, below
  // five), each picture then keeping five threads busy. With 12 threads,
  // two such pictures run at once: fewer than with three groups, but the
  // first pictures, which wait for each other, take less time.
  h->groups = !h->rsplit ? 1 : threads >= 5 ? 4 : threads - 1;
#ifdef H264_HOST_TUNING
  {
    const char* e = getenv("H264_HOST_GROUPS");
    if (e && atoi(e) >= 1 && h->split) h->groups = (unsigned)atoi(e) > GROUPS_MAX ? GROUPS_MAX : (unsigned)atoi(e);
  }
#endif
  // While pictures are split, about "threads" threads stay busy.
  h->split_workers = 0;
  // Start with just the workers a split picture can use. If Wuffs does
  // not split (e.g. high bit depth), the next submissions grow the pool.
  h->split_last = h->rsplit ? 3 : h->split ? 2 : 1;
#ifdef H264_HOST_TUNING
  {
    const char* e = getenv("H264_HOST_SPLIT_WORKERS");
    if (e && atoi(e) >= 1) h->split_workers = (unsigned)atoi(e);
  }
#endif
  h->max_inflight = h->nworkers > 1 ? h->nworkers + 1 : 1;
  LOCK_INIT(&h->lock);
  COND_INIT(&h->work_cond);
  COND_INIT(&h->done_cond);
  COND_INIT(&h->progress_cond);
  size_t bytes = sizeof__wuffs_h264__decoder();
  h->dec = calloc(1, bytes);
  if (!h->dec || wuffs_h264__decoder__initialize(h->dec, bytes, WUFFS_VERSION,
                                                 WUFFS_INITIALIZE__ALREADY_ZEROED).repr) {
    h264_host_free(h);
    return NULL;
  }
  return h;
}

static bool start_workers(h264_host* h, bool mbaff) {
  LOCK(&h->lock);
  unsigned limit = worker_limit(h);
  UNLOCK(&h->lock);
  // The test profiler samples a fixed array of thread handles.
  PROF(limit = h->nworkers;)
  if (limit < h->workers_ready) limit = h->workers_ready;
  if (limit == h->workers_ready && (!mbaff || h->nslicers)) return true;
  size_t bytes = sizeof__wuffs_h264__decoder();
  for (unsigned i = h->workers_ready; i < limit; ++i) {
    worker* w = &h->workers[i];
    w->host = h;
    w->dec = calloc(1, bytes);
    if (!w->dec || wuffs_h264__decoder__initialize(w->dec, bytes, WUFFS_VERSION,
                                                   WUFFS_INITIALIZE__ALREADY_ZEROED).repr) {
      return false;
    }
    if (h->split) {
      deblocker* db = calloc(1, sizeof(*db));
      w->db = db;
      if (db) {
        LOCK_INIT(&db->lock);
        COND_INIT(&db->cond);
        db->dec = calloc(1, bytes);
      }
      if (!db || !db->dec ||
          wuffs_h264__decoder__initialize(db->dec, bytes, WUFFS_VERSION, WUFFS_INITIALIZE__ALREADY_ZEROED).repr) {
        return false;
      }
#ifdef _WIN32
      db->thread = CreateThread(NULL, 0, deblocker_main, w, 0, NULL);
      db->started = db->thread != NULL;
#else
      db->started = pthread_create(&db->thread, NULL, deblocker_main, w) == 0;
#endif
      if (!db->started) {
        return false;
      }
    }
    if (h->rsplit) {
      reconstructor* rc = calloc(1, sizeof(*rc));
      w->rc = rc;
      if (rc) {
        LOCK_INIT(&rc->lock);
        COND_INIT(&rc->cond);
        rc->dec = calloc(1, bytes);
      }
      if (!rc || !rc->dec ||
          wuffs_h264__decoder__initialize(rc->dec, bytes, WUFFS_VERSION, WUFFS_INITIALIZE__ALREADY_ZEROED).repr) {
        return false;
      }
#ifdef _WIN32
      rc->thread = CreateThread(NULL, 0, reconstructor_main, w, 0, NULL);
      rc->started = rc->thread != NULL;
#else
      rc->started = pthread_create(&rc->thread, NULL, reconstructor_main, w) == 0;
#endif
      if (!rc->started) {
        return false;
      }
    }
    if (h->nworkers > 1) {
#ifdef _WIN32
      w->thread = CreateThread(NULL, 0, worker_main, w, 0, NULL);
      w->started = w->thread != NULL;
#else
      w->started = pthread_create(&w->thread, NULL, worker_main, w) == 0;
#endif
      if (!w->started) {
        return false;
      }
    }
  }
  // Only an MBAFF picture uses the extra slicers. Publish each one
  // under the same lock post_slice_groups uses to take it.
  if (mbaff && !h->nslicers) {
    unsigned count = (h->groups - 1) * (h->threads / (h->groups + 1) ? h->threads / (h->groups + 1) : 1);
    if (count > SLICERS_MAX) count = SLICERS_MAX;
    for (unsigned g = 0; g < count; ++g) {
      slicer* s = calloc(1, sizeof(*s));
      if (!s) {
        return false;
      }
      s->low_priority = h->low_priority;
      LOCK_INIT(&s->lock);
      COND_INIT(&s->cond);
      s->dec = calloc(1, bytes);
      if (!s->dec ||
          wuffs_h264__decoder__initialize(s->dec, bytes, WUFFS_VERSION, WUFFS_INITIALIZE__ALREADY_ZEROED).repr) {
        free(s->dec);
        free(s);
        return false;
      }
#ifdef _WIN32
      s->thread = CreateThread(NULL, 0, slicer_main, s, 0, NULL);
      s->started = s->thread != NULL;
#else
      s->started = pthread_create(&s->thread, NULL, slicer_main, s) == 0;
#endif
      if (!s->started) {
        free(s->dec);
        free(s);
        return false;
      }
      LOCK(&h->lock);
      h->slicers[h->nslicers++] = s;
      UNLOCK(&h->lock);
    }
  }
  PROF(if (!h->workers_ready) prof_create(h);)
  h->workers_ready = limit;
  return true;
}

void h264_host_free(h264_host* h) {
  if (!h) return;
  PROF(if (h->workers_ready) prof_free(h);)
  LOCK(&h->lock);
  h->quit = true;
  COND_BROADCAST(&h->work_cond);
  UNLOCK(&h->lock);
  for (unsigned i = 0; i < h->nworkers; ++i) {
    worker* w = &h->workers[i];
    if (w->started) {
#ifdef _WIN32
      WaitForSingleObject(w->thread, INFINITE);
      CloseHandle(w->thread);
#else
      pthread_join(w->thread, NULL);
#endif
    }
    reconstructor* rc = w->rc;
    if (rc) {
      if (rc->started) {
        LOCK(&rc->lock);
        rc->quit = true;
        COND_BROADCAST(&rc->cond);
        UNLOCK(&rc->lock);
#ifdef _WIN32
        WaitForSingleObject(rc->thread, INFINITE);
        CloseHandle(rc->thread);
#else
        pthread_join(rc->thread, NULL);
#endif
      }
      free(rc->dec);
      free(rc->rec);
      free(rc->rbsp);
      free(rc);
    }
    deblocker* db = w->db;
    if (db) {
      if (db->started) {
        LOCK(&db->lock);
        db->quit = true;
        COND_BROADCAST(&db->cond);
        UNLOCK(&db->lock);
#ifdef _WIN32
        WaitForSingleObject(db->thread, INFINITE);
        CloseHandle(db->thread);
#else
        pthread_join(db->thread, NULL);
#endif
      }
      free(db->dec);
      free(db->side);
      free(db);
    }
    free(w->dec);
    free(w->rbsp);
  }
  for (unsigned g = 0; g < h->nslicers; ++g) {
    slicer* s = h->slicers[g];
    if (s->started) {
      LOCK(&s->lock);
      s->quit = true;
      COND_BROADCAST(&s->cond);
      UNLOCK(&s->lock);
#ifdef _WIN32
      WaitForSingleObject(s->thread, INFINITE);
      CloseHandle(s->thread);
#else
      pthread_join(s->thread, NULL);
#endif
    }
    free(s->dec);
    free(s);
  }
  for (unsigned i = 0; i < JOBS_MAX; ++i) {
    free(h->jobs[i].data);
    free(h->jobs[i].slices);
  }
  for (unsigned i = 0; i < 32; ++i) free(h->sps[i].data);
  for (unsigned i = 0; i < 256; ++i) free(h->pps[i].data);
  free(h->dec);
  free(h->arena);
  for (unsigned i = 0; i < RETIRED_MAX; ++i) free(h->retired[i].arena);
  free(h->motion);
  free(h->rbsp);
  free(h);
}

const char* h264_host_begin_unit(h264_host* h, int64_t pts, uint64_t tag) {
  if (h->unit_open) return "H.264 access unit already open.";
  h->unit_open = true;
  h->unit_type = 0;
  h->unit_pts = pts;
  h->unit_tag = tag;
  h->preroll = 0;
  h->preroll_b = false;
  h->unit_recovery = 0;
  return NULL;
}

void h264_host_preroll(h264_host* h, uint64_t n) { h->preroll = n; }
void h264_host_preroll_b(h264_host* h) { h->preroll_b = true; }
bool h264_host_preroll_conflict(const h264_host* h) { return h->preroll_conflict; }

bool h264_host_preroll_pending(const h264_host* h) {
  for (unsigned i = 0; i < h->nslots; ++i) {
    if (h->slot[i].metadata_only && (h->slot[i].waiting || any_ref(&h->slot[i]))) return true;
  }
  for (unsigned i = 0; i < h->queue_count; ++i) {
    if (h->slot[h->queue[(h->queue_head + i) % SLOTS_MAX]].metadata_only) return true;
  }
  for (unsigned i = 0; i < h->rq_count; ++i) {
    if (!h->rq[(h->rq_head + i) % SLOTS_MAX].plane[0]) return true;
  }
  return false;
}

void h264_host_set_strict(h264_host* h, bool strict) { h->strict = strict; }

// ---------------- Long-term marking scan (h264_marking_scan_nal)

struct h264_marking_scan {
  wuffs_h264__decoder* dec;
  uint8_t* rbsp;
  size_t capacity;
};

h264_marking_scan* h264_marking_scan_create(void) {
  h264_marking_scan* m = calloc(1, sizeof(*m));
  size_t bytes = sizeof__wuffs_h264__decoder();
  if (m) m->dec = calloc(1, bytes);
  if (!m || !m->dec || wuffs_h264__decoder__initialize(m->dec, bytes, WUFFS_VERSION,
                                                       WUFFS_INITIALIZE__ALREADY_ZEROED).repr) {
    h264_marking_scan_free(m);
    return NULL;
  }
  return m;
}

void h264_marking_scan_free(h264_marking_scan* m) {
  if (!m) return;
  free(m->dec);
  free(m->rbsp);
  free(m);
}

// Parameter sets and slice headers go through the Wuffs decoder's own
// parsers (parse_sps, parse_pps, parse_slice_header); slice data is never
// read. A slice header is parsed from at most SCAN_HEADER_BYTES of its NAL.
enum { SCAN_HEADER_BYTES = 4096 };

const char* h264_marking_scan_nal(h264_marking_scan* m, const uint8_t* nal, size_t size,
                                  unsigned* flags) {
  *flags = 0;
  if (!size || (nal[0] & 0x80)) return "Invalid H.264 NAL unit.";
  unsigned type = nal[0] & 31;
  if (type != 1 && type != 5 && type != 7 && type != 8) return NULL;
  if (size < 2) return "Truncated H.264 NAL unit.";
  size_t take = type == 1 || type == 5 ? (size < SCAN_HEADER_BYTES ? size : SCAN_HEADER_BYTES) : size;
  const char* error = grow(&m->rbsp, &m->capacity, take);
  if (error) return error;
  size_t length = unescape_to(m->dec, m->rbsp, m->capacity, nal, take);
  wuffs_base__slice_u8 rbsp = wuffs_base__make_slice_u8(m->rbsp, length);
  wuffs_base__status status;
  if (type == 7) status = wuffs_h264__decoder__parse_sps(m->dec, rbsp);
  else if (type == 8) status = wuffs_h264__decoder__parse_pps(m->dec, rbsp);
  else status = wuffs_h264__decoder__parse_slice_header(m->dec, rbsp, type, (nal[0] >> 5) & 3);
  if (status.repr) return status_text(status);
  if (type == 7 || type == 8) return NULL;
  *flags |= H264_MARK_SLICE;
  if (type == 5) *flags |= H264_MARK_IDR;
  if (!((nal[0] >> 5) & 3)) return NULL;
  wuffs_h264__decoder* d = m->dec;
  if (type == 5 && wuffs_h264__decoder__slice_long_term_reference(d)) *flags |= H264_MARK_LONG_TERM;
  if (type == 1 && wuffs_h264__decoder__slice_adaptive_marking(d)) {
    unsigned count = wuffs_h264__decoder__slice_mmco_count(d);
    for (unsigned k = 0; k < count; ++k) {
      unsigned op = wuffs_h264__decoder__slice_mmco_op(d, k);
      if (op == 3 || op == 6) *flags |= H264_MARK_LONG_TERM;
      if (op == 5) *flags |= H264_MARK_RESET;
    }
  }
  return NULL;
}

uint32_t h264_host_unit_recovery(const h264_host* h) { return h->unit_recovery; }
char h264_host_unit_type(const h264_host* h) { return h->unit_type; }
bool h264_host_unit_closed_idr(const h264_host* h) {
  return !h->unit_open && h->unit_type == 'K' && h->cur == NO_SLOT && h->pending == NO_SLOT;
}

int h264_host_strict_state(const h264_host* h) {
  if (h->strict_unsafe) return H264_STRICT_UNSAFE;
  if (!h->strict_active) return H264_STRICT_SETTLED;
  if (h->strict_sei && !h->strict_recovered) return H264_STRICT_PENDING;
  for (unsigned i = 0; i < h->nslots; ++i) {
    const slot_info* s = &h->slot[i];
    if (h->strict_sei) {
      // Settled once output has passed the recovery point picture.
      if (!h->strict_recovered || (s->waiting && s->poc <= h->strict_recovery_poc)) return H264_STRICT_PENDING;
    } else if (s->tainted && (s->waiting || any_ref(s))) {
      return H264_STRICT_PENDING;
    }
  }
  if (!h->strict_sei && h->strict_hidden) return H264_STRICT_PENDING;
  if (h->pending != NO_SLOT && h->slot[h->pending].tainted) return H264_STRICT_PENDING;
  return H264_STRICT_SETTLED;
}

// Reads the x264 build from a user_data_unregistered SEI message whose
// payload, after its 16-byte UUID, starts with "x264 - core N", as FFmpeg
// does (h2645_sei.c), with the Wuffs SEI reader (sei.wuffs), and hands the
// unescaped RBSP to the SEI hook (the HDR metadata of hdr.md 2.5).
static void parse_sei(h264_host* h, const uint8_t* nal, size_t size) {
  uint8_t* b = malloc(size);
  wuffs_h264__sei_reader reader;
  if (b && !wuffs_h264__sei_reader__initialize(&reader, sizeof reader, WUFFS_VERSION, 0).repr) {
    uint64_t n = wuffs_h264__sei_reader__unescape(&reader, wuffs_base__make_slice_u8(b, size),
                                                  wuffs_base__make_slice_u8((uint8_t*)nal, size));
    if (h->sei_hook) h->sei_hook(h->sei_context, b, (size_t)n);  // HDR metadata (hdr.md 2.5)
    uint32_t build = wuffs_h264__sei_reader__x264_build(&reader, wuffs_base__make_slice_u8(b, (size_t)n));
    if (build) h->x264_build = build;
    uint32_t recovery = wuffs_h264__sei_reader__recovery_point(&reader, wuffs_base__make_slice_u8(b, (size_t)n));
    if (recovery) h->unit_recovery = recovery;
  }
  free(b);
}

const char* h264_host_nal(h264_host* h, const uint8_t* nal, size_t size) {
  if (!size || (nal[0] & 0x80)) return "Invalid H.264 NAL unit.";
  unsigned type = nal[0] & 31;
  switch (type) {
    case 1:
    case 5:
      if (!h->unit_open) return "H.264 slice outside an access unit.";
      return add_slice(h, nal, size);
    case 7:
    case 8:
      if (h->cur != NO_SLOT) {
        const char* error = finish_picture(h);
        if (error) return error;
      }
      return parameter_set(h, nal, size, type);
    case 2: case 3: case 4:
      return "Unsupported H.264 data partitioning.";
    case 6:
      parse_sei(h, nal, size);
      return NULL;
    default:
      return NULL;  // Delimiters and extensions do not change the output.
  }
}

// The caller takes pictures from the head of the output queue once they are
// decoded, between access units. When the worker decoding the head is slow
// (a busy machine), later pictures finish and pile up behind it, and the
// queue could hold every slot when the next picture needs one. So at the end
// of an access unit, wait until enough pictures at the head are decoded for
// the caller to bring the queue down to queue_limit.
static void wait_output_room(h264_host* h) {
  LOCK(&h->lock);
  reap_locked(h);
  while (h->inflight && h->queue_count > h->queue_limit) {
    unsigned over = h->queue_count - h->queue_limit;
    bool ready = true;
    for (unsigned k = 0; k < over && ready; ++k) {
      ready = !h->slot[h->queue[(h->queue_head + k) % SLOTS_MAX]].decoding;
    }
    if (ready) break;
    wait_job_locked(h);
  }
  UNLOCK(&h->lock);
}

const char* h264_host_end_unit(h264_host* h) {
  if (!h->unit_open) return "No open H.264 access unit.";
  h->unit_open = false;
  // A picture with separate colour planes may span access units when the
  // caller splits units at every slice with first_mb_in_slice 0, as Annex B
  // splitters do: it stays open until all three planes have begun (or a
  // plane begins again, a parameter set comes or the stream ends).
  if (h->cur != NO_SLOT && h->job->planes > 1 && h->cur_planes != 7) return take_error(h);
  const char* error = finish_picture(h);
  if (!error) wait_output_room(h);
  return error ? error : take_error(h);
}

const char* h264_host_drain(h264_host* h) {
  const char* error = NULL;
  if (h->cur != NO_SLOT) error = finish_picture(h);
  release_pending(h);
  wait_all_jobs(h);
  flush_output(h, true);
  const char* job_error = take_error(h);
  return error ? error : job_error;
}

bool h264_host_output(h264_host* h, h264_picture* p) {
  if (h->rq_count) {
    *p = h->rq[h->rq_head];
    h->rq_head = (h->rq_head + 1) % SLOTS_MAX;
    h->rq_count--;
    return true;
  }
  if (!h->queue_count) return false;
  int s = h->queue[h->queue_head];
  LOCK(&h->lock);
  reap_locked(h);
  bool ready = !h->slot[s].decoding;
  UNLOCK(&h->lock);
  if (!ready) return false;
  h->queue_head = (h->queue_head + 1) % SLOTS_MAX;
  h->queue_count--;
  describe(h, s, p);
  return true;
}

static void describe(h264_host* h, int s, h264_picture* p) {
  slot_info* info = &h->slot[s];
  uint8_t* base = slot_pixels(h, s);
  size_t bps = h->bit_depth > 8 ? 2 : 1;
  // 4:4:4 chroma planes have the luma size; 4:2:0 (and monochrome) ones half
  // the width and height, and 4:2:2 ones half the width.
  unsigned sub = h->chroma_mb == 256 ? 0 : 1, sub_y = h->chroma_mb == 64 ? 1 : 0;
  size_t ys = (size_t)16 * h->wmbs * bps, cs = ys >> sub;
  if (info->unpaired) {
    // A single field: its lines also fill the missing field's lines (before
    // the picture is output or retired).
    info->unpaired = false;
    unsigned have = info->fields == 2 ? 1 : 0;
    for (unsigned y = 0; y + 1 < 16 * h->hmbs; y += 2) {
      memcpy(base + (y + !have) * ys, base + (y + have) * ys, ys);
    }
    if (h->chroma_format) {
      unsigned crows = (16 * h->hmbs) >> sub_y;
      for (unsigned c = 0; c < 2; ++c) {
        uint8_t* plane = base + h->y_size + c * h->c_size;
        for (unsigned y = 0; y + 1 < crows; y += 2) {
          memcpy(plane + (y + !have) * cs, plane + (y + have) * cs, cs);
        }
      }
    }
  }
  unsigned left = h->crop[0], right = h->crop[1], top = h->crop[2], bottom = h->crop[3];
  memset(p, 0, sizeof(*p));
  p->stride[0] = ys;
  p->stride[1] = p->stride[2] = cs;
  // Crop offsets are in luma samples and even where chroma is subsampled.
  if (!info->metadata_only) {
    p->plane[0] = base + (size_t)top * ys + left * bps;
    p->plane[1] = base + h->y_size + (size_t)(top >> sub_y) * cs + (left >> sub) * bps;
    p->plane[2] = base + h->y_size + h->c_size + (size_t)(top >> sub_y) * cs + (left >> sub) * bps;
  }
  p->bit_depth = h->bit_depth;
  p->chroma_format = h->chroma_format;
  p->width = 16 * h->wmbs - (left + right);
  p->height = 16 * h->hmbs - (top + bottom);
  p->pts = info->pts;
  p->tag = info->tag;
  p->idr = info->idr;
  p->tainted = info->tainted;
  p->full_range = info->full_range;
  p->range_present = info->range_present;
  p->matrix = info->matrix;
  p->primaries = info->primaries;
  p->transfer = info->transfer;
  p->sar_width = h->sar_width;
  p->sar_height = h->sar_height;
  p->handle = (unsigned)s;
  p->decode_ns = info->decode_ns;
  p->submit_ns = info->submit_ns;
  p->interlaced = info->interlaced;
  p->top_field_first = info->coded_fields ? !info->bottom_first : info->top <= info->bottom;
  p->second_tag = info->second_tag;
}

bool h264_host_output_pending(h264_host* h) {
  return h->queue_count != 0 || h->rq_count != 0;
}

void h264_host_release(h264_host* h, const h264_picture* p) {
  if (p->handle >= SLOTS_MAX) {
    unref_retired(h, p->handle - SLOTS_MAX);
  } else if (h->slot[p->handle].held) {
    h->slot[p->handle].held--;
    if (h->slot_retired[p->handle]) {
      unref_retired(h, h->slot_retired[p->handle] - 1u);
      if (!h->slot[p->handle].held) h->slot_retired[p->handle] = 0;
    }
  }
}

void h264_host_reset(h264_host* h) {
  wait_all_jobs(h);
  take_error(h);
  h->preroll_b = h->preroll_conflict = false;
  for (unsigned i = 0; i < h->nslots; ++i) {
    unsigned held = h->slot[i].held;
    memset(&h->slot[i], 0, sizeof(h->slot[i]));
    h->slot[i].held = held;
  }
  // Pictures still queued for output are dropped.
  while (h->rq_count) {
    unref_retired(h, h->rq[h->rq_head].handle - SLOTS_MAX);
    h->rq_head = (h->rq_head + 1) % SLOTS_MAX;
    h->rq_count--;
  }
  while (h->queue_count) {
    int s = h->queue[h->queue_head];
    h->queue_head = (h->queue_head + 1) % SLOTS_MAX;
    h->queue_count--;
    if (h->slot[s].held) h->slot[s].held--;
  }
  if (h->job) {
    LOCK(&h->lock);
    h->job->state = JOB_FREE;
    UNLOCK(&h->lock);
    h->job = NULL;
  }
  h->cur = NO_SLOT;
  h->pending = NO_SLOT;
  h->unit_open = false;
  h->unit_type = 0;
  h->have_sequence = false;
  h->prev_poc_msb = h->prev_poc_lsb = 0;
  h->prev_frame_num_offset = h->prev_frame_num = h->prev_ref_frame_num = 0;
  h->prev_mmco5 = false;
  h->max_long_idx = -1;
}

const char* h264_probe_sps(const uint8_t* nal, size_t size, h264_sps_info* info) {
  memset(info, 0, sizeof(*info));
  if (size < 4 || (nal[0] & 0x9F) != 7) return "Not an H.264 SPS.";
  size_t bytes = sizeof__wuffs_h264__decoder();
  wuffs_h264__decoder* d = calloc(1, bytes);
  uint8_t* rbsp = malloc(size);
  const char* error = NULL;
  if (!d || !rbsp || wuffs_h264__decoder__initialize(d, bytes, WUFFS_VERSION,
                                                     WUFFS_INITIALIZE__ALREADY_ZEROED).repr) {
    error = "Cannot allocate an H.264 parameter parser.";
  } else {
    size_t length = unescape_to(d, rbsp, size, nal, size);
    uint64_t parameter_id = wuffs_h264__decoder__parameter_set_id(d, wuffs_base__make_slice_u8(rbsp, length), 24);
    if (parameter_id >= 32) {
      error = "Invalid H.264 SPS id.";
    } else {
      uint32_t id = (uint32_t)parameter_id;
      wuffs_base__status status = wuffs_h264__decoder__parse_sps(d, wuffs_base__make_slice_u8(rbsp, length));
      if (status.repr) {
        error = status_text(status);
      } else {
        unsigned w = 16 * wuffs_h264__decoder__sps_width_mbs(d, id);
        unsigned h = 16 * wuffs_h264__decoder__sps_height_mbs(d, id);
        unsigned cx = wuffs_h264__decoder__sps_crop(d, id, 0) + wuffs_h264__decoder__sps_crop(d, id, 1);
        unsigned cy = wuffs_h264__decoder__sps_crop(d, id, 2) + wuffs_h264__decoder__sps_crop(d, id, 3);
        if (cx >= w || cy >= h) {
          error = "Invalid H.264 cropping.";
        } else {
          info->width = w - cx;
          info->height = h - cy;
          info->profile = wuffs_h264__decoder__sps_profile(d, id);
          info->level = wuffs_h264__decoder__sps_level(d, id);
          info->full_range = wuffs_h264__decoder__sps_full_range(d, id) != 0;
          info->matrix = wuffs_h264__decoder__sps_matrix_coefficients(d, id);
          info->primaries = wuffs_h264__decoder__sps_primaries(d, id);
          info->transfer = wuffs_h264__decoder__sps_transfer(d, id);
          info->sar_width = wuffs_h264__decoder__sps_sar_width(d, id);
          info->sar_height = wuffs_h264__decoder__sps_sar_height(d, id);
          info->bit_depth = wuffs_h264__decoder__sps_bit_depth(d, id);
          info->chroma_format = wuffs_h264__decoder__sps_chroma_format(d, id);
        }
      }
    }
  }
  free(rbsp);
  free(d);
  return error;
}
