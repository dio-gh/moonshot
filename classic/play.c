// The header pass and initial playback share the same presentation rules.
// The resulting index gives each coded picture its display number, if
// any, and each display the restart that supplies both of its references.
#include "play.h"
#include "../mpeg4/group.h"
#include "../vp9/viewer/moon-trace.h"
#include "../vp9/viewer/video-orient.h"
#ifdef WUFFS_VIEWER_BINK
#include "../bink/bink.h"
#endif
#define WIN32_LEAN_AND_MEAN
#include "../vp9/viewer/video-file.h"

enum {
  INDEX_LIMIT = 4 * 1024 * 1024,
  REVERSE_PICTURES = 120,
  REVERSE_BYTES = 128 * 1024 * 1024,
};

struct unit_position {
  uint64_t address;
  uint32_t size;     // Raw packet, possibly compressed by the container.
  uint32_t offset;   // Unit span in the expanded packet.
  uint32_t length;   // Zero for a packet carrying only headers.
  uint32_t display;  // UINT32_MAX for a non-presented unit.
  bool b_picture;
};

struct point {
  int64_t pts;
  uint32_t restart;
};

#ifdef WUFFS_VIEWER_BINK
// A Bink movie can contain a single key over thousands of frames.
// Store a bounded set of immutable reference pictures as indexed
// decoders pass them. Each decoder retains its own mutable state.
enum { BINK_REFS = 48, BINK_BYTES = 32 * 1024 * 1024 };
struct bink_history {
  size_t bytes;
  uint32_t step;
  void* volatile picture[BINK_REFS];
};
#endif

struct classic_index {
  LONG references;
  bool m4_has_b, m4_serial, m4_packed;
  uint32_t m4_input_limit;
  struct video_file_stamp stamp;
  classic_extract_fn* extract;
  struct classic_track track;
  struct vp9_video_timing timing;
  struct unit_position* units;
  struct point* points;
  uint32_t* keys;
  uint32_t count, capacity, point_capacity, key_count, key_capacity;
#ifdef WUFFS_VIEWER_BINK
  struct bink_history* history;
#endif
};

static void release_track(struct classic_track* t, classic_extract_fn* extract) {
  (void)extract;
#ifdef WUFFS_VIEWER_REAL
  if (extract == classic_real_extract) classic_real_release(t);
  else
#endif
#ifdef WUFFS_VIEWER_ASF
  if (extract == classic_asf_extract) classic_asf_release(t);
  else
#endif
#ifdef WUFFS_VIEWER_PS
  if (extract == classic_program_extract) classic_program_release(t);
  else
#endif
  if (t->container) classic_mkv_release(t);
  free(t->extra);
}

void classic_index_release(struct classic_index* idx) {
  if (idx && InterlockedDecrement(&idx->references) == 0) {
#ifdef WUFFS_VIEWER_BINK
    if (idx->history) {
      for (unsigned i = 0; i < BINK_REFS; ++i) free(idx->history->picture[i]);
      free(idx->history);
    }
#endif
    release_track(&idx->track, idx->extract);
    free(idx->units);
    free(idx->points);
    free(idx->keys);
    free(idx);
  }
}

bool classic_index_describe(const struct classic_index* idx, char* text, size_t capacity) {
  if (!idx || !text || !capacity) return false;
  const char* name;
  switch (idx->track.codec) {
    case CLASSIC_VP8: name = "VP8"; break;
    case CLASSIC_MPEG4: name = "MPEG-4 Part 2"; break;
    case CLASSIC_H263: name = "H.263"; break;
    case CLASSIC_MJPEG: name = "Motion JPEG"; break;
    case CLASSIC_MPEG2: name = "MPEG-1/2"; break;
    case CLASSIC_UTVIDEO: name = "Ut Video"; break;
    case CLASSIC_VP6: name = "VP6"; break;
#ifdef WUFFS_VIEWER_IVF
    case CLASSIC_I420:
      name = idx->track.fourcc == MP4_TAG('Y','V','1','2') ? "YV12" : "I420";
      break;
#endif
#ifdef WUFFS_VIEWER_BINK
    case CLASSIC_BINK: name = "Bink"; break;
#endif
#ifdef WUFFS_VIEWER_VC1
    case CLASSIC_VC1:
      switch (idx->track.fourcc) {
        case MP4_TAG('W','M','V','1'): name = "WMV1"; break;
        case MP4_TAG('W','M','V','2'): name = "WMV2"; break;
        case MP4_TAG('W','M','V','3'): name = "WMV3"; break;
        default: name = "VC-1"; break;
      }
      break;
#endif
#ifdef WUFFS_VIEWER_RV20
    case CLASSIC_RV20: name = "RealVideo 2"; break;
#endif
    default: return false;
  }
  size_t n = strlen(name);
  if (n >= capacity) return false;
  memcpy(text, name, n + 1);
  return true;
}

bool classic_index_timing(const struct classic_index* idx, struct vp9_video_timing* timing) {
  if (!idx || !timing) return false;
  *timing = idx->timing;
  return true;
}

bool classic_index_frame_interval(const struct classic_index* idx, uint64_t frame,
    int64_t* pts, int64_t* end) {
  if (!idx || !pts || !end || frame >= idx->timing.count) return false;
  *pts = idx->points[frame].pts;
  *end = ++frame < idx->timing.count ? idx->points[frame].pts : idx->timing.end_pts_ns;
  return true;
}

bool classic_index_frame_at_time(const struct classic_index* idx, int64_t pts, uint64_t* frame) {
  if (!idx || !frame || !idx->timing.count) return false;
  uint64_t left = 0, right = idx->timing.count;
  while (left < right) {
    uint64_t mid = left + (right - left) / 2;
    if (idx->points[mid].pts <= pts) left = mid + 1;
    else right = mid;
  }
  *frame = left ? left - 1 : 0;
  return true;
}

bool classic_index_adjacent_keyframe(const struct classic_index* idx, uint64_t frame,
    bool next, uint64_t* result) {
  if (!idx || !result || frame >= idx->timing.count) return false;
  uint32_t left = 0, right = idx->key_count;
  while (left < right) {
    uint32_t mid = left + (right - left) / 2;
    if (idx->keys[mid] < frame + next) left = mid + 1;
    else right = mid;
  }
  if (next ? left == idx->key_count : left == 0) return false;
  *result = idx->keys[next ? left : left - 1];
  return true;
}

bool classic_index_restart_offset(const struct classic_index* idx, int64_t pts, uint64_t* offset) {
  uint64_t frame;
  if (!offset || !classic_index_frame_at_time(idx, pts, &frame)) return false;
  if (idx->track.indirect) return false;
  *offset = idx->units[idx->points[frame].restart].address;
  return true;
}

struct buffer {
  uint8_t* bytes;
  size_t capacity;
};

static bool reserve(struct buffer* b, size_t n) {
  if (n <= b->capacity) return true;
  // Packet and in-band header lengths can increase one byte at a time.
  if (n <= VP9_PLAY_PACKET_LIMIT && b->capacity && n < b->capacity * 2) {
    n = b->capacity * 2;
    if (n > VP9_PLAY_PACKET_LIMIT) n = VP9_PLAY_PACKET_LIMIT;
  }
  uint8_t* bytes = realloc(b->bytes, n);
  if (!bytes) return false;
  b->bytes = bytes;
  b->capacity = n;
  return true;
}

// Motion JPEG and Ut Video have no inter-picture references. The caller retains the file,
// presentation and stop callbacks. Each in-flight job owns its input, decoder
// and output until it reaches the head of the queue.
struct intra_job {
  const struct classic_codec* codec;
  volatile LONG done;
  PTP_WORK work;
  void* decoder;
  struct buffer packet;
  size_t size;
  struct vp9_play_frame frame;
  const char* error;
  uint64_t ordinal;
  int64_t pts;
};

enum { INTRA_WORKERS = 12 };

struct intra_pipeline {
  struct intra_job jobs[INTRA_WORKERS];
  unsigned head, pending, slots;
  bool started;
};

struct player {
  const struct classic_track* track;
  classic_extract_fn* extract;
  const struct classic_codec* codec;
  uint32_t kind;
  unsigned threads;
  void* decoder;
  struct classic_mkv_reader* reader;
  struct buffer headers, saved, oriented;
  size_t prefix;
  vp9_play_display display;
  vp9_play_continue live;
  void* context;
  const char* error;
  struct intra_pipeline intra;
  bool forward_play;
  unsigned b_count;
  struct m4_group* forward;
  struct m4_wave* wave;
  bool wave_stopped;
#ifdef WUFFS_VIEWER_PS
  struct classic_program_buffer program;
#endif
};

static bool fail(struct player* p, const char* message) {
  if (!p->error) p->error = message;
  return false;
}

static bool playing(struct player* p) {
  if (p->error) return false;
  if (!p->live || p->live(p->context)) return true;
  p->wave_stopped = true;
  p->intra.pending = p->b_count = 0;
  return fail(p, "Video playback stopped.");
}

static bool configure(struct player* p, void** inspector) {
  const struct classic_track* t = p->track;
  MS_TRACE(CLASSIC_CONFIG, t->codec, t->width, t->height, p->threads);
  switch (t->codec) {
    case CLASSIC_VP8: p->codec = &classic_vp8; p->kind = VP9_PLAY_CODEC_VP8; break;
    case CLASSIC_MPEG4: p->codec = &classic_mpeg4; p->kind = VP9_PLAY_CODEC_MPEG4; break;
    case CLASSIC_H263: p->codec = &classic_h263; p->kind = VP9_PLAY_CODEC_H263; break;
    case CLASSIC_MJPEG: p->codec = &classic_mjpeg; p->kind = VP9_PLAY_CODEC_MJPEG; break;
    case CLASSIC_MPEG2: p->codec = &classic_mpeg2; p->kind = VP9_PLAY_CODEC_MPEG2; break;
#ifdef WUFFS_VIEWER_BINK
    case CLASSIC_BINK: p->codec = &classic_bink; p->kind = VP9_PLAY_CODEC_BINK; break;
#endif
#ifdef WUFFS_VIEWER_UTVIDEO
    case CLASSIC_UTVIDEO: p->codec = &classic_utvideo; p->kind = VP9_PLAY_CODEC_UTVIDEO; break;
#endif
#ifdef WUFFS_VIEWER_VP6
    case CLASSIC_VP6: p->codec = &classic_vp6; p->kind = VP9_PLAY_CODEC_VP6; break;
#endif
#ifdef WUFFS_VIEWER_IVF
    case CLASSIC_I420: p->codec = &classic_i420; p->kind = VP9_PLAY_CODEC_I420; break;
#endif
#ifdef WUFFS_VIEWER_VC1
    case CLASSIC_VC1:
      p->codec = &classic_vc1;
      switch (t->fourcc) {
        case MP4_TAG('W','M','V','1'): p->kind = VP9_PLAY_CODEC_WMV1; break;
        case MP4_TAG('W','M','V','2'): p->kind = VP9_PLAY_CODEC_WMV2; break;
        case MP4_TAG('W','M','V','3'): p->kind = VP9_PLAY_CODEC_WMV3; break;
        default: p->kind = VP9_PLAY_CODEC_VC1; break;
      }
      break;
#endif
#ifdef WUFFS_VIEWER_RV20
    case CLASSIC_RV20: p->codec = &classic_rv20; p->kind = VP9_PLAY_CODEC_RV20; break;
#endif
    default: return fail(p, "Unsupported video format.");
  }
  struct classic_config c = {t->width, t->height, t->extra, t->extra_len, 1, t->fourcc};
  if (inspector) p->error = p->codec->open(inspector, &c);
  c.threads = p->threads;
  if (!p->error && p->display) p->error = p->codec->open(&p->decoder, &c);
  return !p->error;
}

static void release_intra(struct intra_pipeline* q) {
  for (unsigned i = 0; i < INTRA_WORKERS; ++i) {
    struct intra_job* j = &q->jobs[i];
    if (j->work) {
      WaitForThreadpoolWorkCallbacks(j->work, TRUE);
      CloseThreadpoolWork(j->work);
    }
    if (j->decoder) j->codec->close(j->decoder);
    free(j->packet.bytes);
  }
}

static void release_player(struct player* p) {
  m4_group_close(p->forward);
#ifdef WUFFS_VIEWER_PS
  free(p->program.bytes);
#endif
  release_intra(&p->intra);
  if (p->decoder) p->codec->close(p->decoder);
  if (p->reader) classic_mkv_reader_free(p->reader);
  free(p->headers.bytes);
  free(p->saved.bytes);
  free(p->oriented.bytes);
}

static bool append_prefix(struct player* p, const uint8_t* data, size_t n) {
  if (n > VP9_PLAY_PACKET_LIMIT - p->prefix) return fail(p, "Oversized inline video header.");
  if (p->display) {
    if (!reserve(&p->headers, p->prefix + n)) return fail(p, "Cannot retain inline video header.");
    memcpy(p->headers.bytes + p->prefix, data, n);
  }
  p->prefix += n;
  return true;
}

static bool decode(struct player* p, const uint8_t* data, size_t size, struct vp9_play_frame* f) {
  if (p->prefix) {
    if (!append_prefix(p, data, size)) return false;
    data = p->headers.bytes;
    size = p->prefix;
    p->prefix = 0;
  }
  MS_TRACE(CLASSIC_DECODE, p->kind, size, p->display != NULL, 0);
  if (p->display) p->error = p->codec->decode(p->decoder, data, size, f);
  MS_TRACE(CLASSIC_DECODE_END, p->kind, size, p->error != NULL, 0);
  return !p->error;
}

// Verify the tight native-plane contract before retaining or transforming
// any pixels. A decoder may omit stride and storage height for tight planes.
static bool valid(const struct player* p, struct vp9_play_frame* f) {
  f->codec = p->kind;
  if (!vp9_play_valid_frame_dimensions(f) || !f->i420 ||
      f->depth != 8 || f->layout > 2 || f->color_range > 1 ||
      (f->color_space == 7 && (f->layout != 2 || !f->color_range)) ||
      (f->stride && f->stride != f->width) ||
      (f->storage_height && f->storage_height != f->height)) return false;
  f->stride = f->width;
  f->storage_height = f->height;
  unsigned sx = f->layout != 2, sy = f->layout == 0;
  size_t uv = (size_t)((f->width + sx) >> sx) * ((f->height + sy) >> sy);
  return f->bytes == (size_t)f->width * f->height + 2 * uv;
}

static bool save_frame(struct player* p, struct vp9_play_frame* f) {
  if (!valid(p, f)) return fail(p, "Invalid decoded video surface.");
  if (!reserve(&p->saved, f->bytes)) return fail(p, "Cannot retain a reordered video picture.");
  memcpy(p->saved.bytes, f->i420, f->bytes);
  f->i420 = p->saved.bytes;
  return true;
}

static void apply_track(const struct classic_track* t, struct vp9_play_frame* f) {
  if (f->color_space != 7 && (!f->matrix || f->matrix == 2) &&
      t->color.matrix <= 255 && t->color.matrix) {
    f->matrix = (uint32_t)t->color.matrix;
    switch (f->matrix) {
      case 1: f->color_space = 2; break;
      case 5: case 6: f->color_space = 1; break;
      case 7: f->color_space = 4; break;
      case 9: f->color_space = 5; break;
    }
  }
  if (t->color.range == 2) f->color_range = 1;
  if ((!f->primaries || f->primaries == 2) && t->color.primaries <= 255 && t->color.primaries)
    f->primaries = (uint32_t)t->color.primaries;
  if ((!f->transfer || f->transfer == 2) && t->color.transfer <= 255 && t->color.transfer)
    f->transfer = (uint32_t)t->color.transfer;
  if (t->render_width && t->render_height) {
    f->render_width = t->render_width;
    f->render_height = t->render_height;
  } else if (t->sar_num && t->sar_den) {
    uint64_t w = ((uint64_t)f->width * t->sar_num + t->sar_den / 2) / t->sar_den;
    if (w && w <= 4 * VP9_PLAY_DIMENSION_LIMIT) {
      f->render_width = (uint32_t)w;
      f->render_height = f->height;
    }
  }
  if (!f->render_width || !f->render_height || f->render_width > 4 * VP9_PLAY_DIMENSION_LIMIT ||
      f->render_height > 4 * VP9_PLAY_DIMENSION_LIMIT) {
    f->render_width = f->width;
    f->render_height = f->height;
  }
}

static bool show_now(struct player* p, struct vp9_play_frame f, uint64_t ordinal, int64_t pts) {
  if (!playing(p)) return false;
  if (!valid(p, &f)) return fail(p, "Invalid decoded video surface.");
  apply_track(p->track, &f);
  const int8_t* o = p->track->orient;
  if (video_needs_orientation(o, f.layout)) {
    if (!reserve(&p->oriented, f.bytes)) return fail(p, "Cannot orient a video picture.");
    size_t pos = 0;
    unsigned w = f.width, h = f.height;
    for (unsigned plane = 0; plane < 3; ++plane) {
      video_orient_plane(p->oriented.bytes + pos, f.i420 + pos, w, w, h, 1, o, false);
      pos += (size_t)w * h;
      if (!plane && f.layout != 2) w = (w + 1) / 2;
      if (!plane && f.layout == 0) h = (h + 1) / 2;
    }
    if (o[1]) video_swap_display_axes(&f);
    f.i420 = p->oriented.bytes;
  }
  f.index = ordinal;
  f.timestamp_ns = pts;
  MS_TRACE(CLASSIC_DISPLAY, ordinal, pts, f.width, f.height);
  return p->display(p->context, &f) || fail(p, "Video playback stopped.");
}

static bool wave_present(struct player* p, bool drain) {
  struct m4_result r;
  while (m4_wave_take(p->wave, drain, &r)) {
    if (r.error || !show_now(p, r.frame, r.frame.index, r.frame.timestamp_ns)) {
      p->wave_stopped = true;
      return r.error ? fail(p, r.error) : false;
    }
  }
  return true;
}

static bool show(struct player* p, struct vp9_play_frame f, uint64_t ordinal, int64_t pts) {
  if (!p->wave) return show_now(p, f, ordinal, pts);
  if (!m4_wave_order(p->wave, &f, ordinal, pts)) return fail(p, "Invalid MPEG-4 display order.");
  return wave_present(p, false);
}

static bool wave_end(struct player* p) {
  if (!p->wave) return true;
  const char* later = p->error;
  p->error = NULL;
  bool ok = !p->wave_stopped && wave_present(p, true);
  const char* err = m4_wave_close(p->wave, !ok);
  p->wave = NULL;
  if (err) return fail(p, err);
  if (!p->error) p->error = later;
  return ok && !p->error;
}

static bool wave_decode(struct player* p, const uint8_t* src, size_t length,
                        bool b, struct vp9_play_frame* f) {
  if (!wave_present(p, false) || !playing(p)) return false;
  p->error = m4_wave_decode(p->wave, src, length, b, f);
  MS_TRACE(CLASSIC_M4_SUBMIT, length, b, p->threads, p->error != NULL);
  return !p->error;
}

static VOID CALLBACK intra_decode(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  struct intra_job* j = context;
  j->frame = (struct vp9_play_frame){0};
  MS_TRACE(CLASSIC_INTRA_DECODE, j->ordinal, j->pts, j->size, 0);
  j->error = j->codec->decode(j->decoder, j->packet.bytes, j->size, &j->frame);
  InterlockedExchange(&j->done, 1);
}

static bool intra_retire(struct player* p) {
  struct intra_pipeline* q = &p->intra;
  struct intra_job* j = &q->jobs[q->head];
  MS_TRACE(CLASSIC_INTRA_WAIT, q->head, q->pending, q->slots, 0);
  WaitForThreadpoolWorkCallbacks(j->work, FALSE);
  MS_TRACE(CLASSIC_INTRA_JOIN, q->head, j->ordinal, j->pts, j->error != NULL);
  q->head = (q->head + 1) % q->slots;
  --q->pending;
  if (!j->error && show(p, j->frame, j->ordinal, j->pts)) return true;
  q->pending = 0;  // A bad frame or a stopped sink ends this pass.
  return j->error ? fail(p, j->error) : false;
}

static bool intra_drain(struct player* p) {
  while (p->intra.pending) {
    if (!intra_retire(p)) return false;
  }
  return true;
}

// A read or packet-inspection error can arrive ahead of the decoder.
// Present the earlier valid prefix first. The earliest failure wins.
// Cancelled or failed callbacks have already abandoned their pending jobs.
static void intra_finish_prefix(struct player* p) {
  if (!p->intra.pending) return;
  const char* later = p->error;
  p->error = NULL;
  if (intra_drain(p)) p->error = later;
}

static bool intra_pipeline_enabled(const struct player* p) {
  return p->track->codec == CLASSIC_MJPEG ||
         (p->track->codec == CLASSIC_UTVIDEO && p->forward_play && p->threads > 4);
}

static bool intra_play(struct player* p, const uint8_t* data, size_t size,
                       uint64_t ordinal, int64_t pts, struct buffer* owned) {
  struct intra_pipeline* q = &p->intra;
  const struct classic_track* t = p->track;
  // Do not look ahead for the initial picture, a one-picture seek or
  // an unbounded allocation. Both dimensions are checked by the decoder.
  if (!q->started) {
    q->started = true;
    if (p->threads > 1 && t->width && t->height &&
        (uint64_t)t->width * t->height <= 2560 * 1440) {
      unsigned cap = 4;
      if (t->codec == CLASSIC_UTVIDEO) {
        // Budget decoder tables, four full-size planes, and packets
        // grown geometrically from <= 4 MiB. Include the whole FIFO.
        size_t bytes = CLASSIC_UTVIDEO_STATE_BYTES +
            4 * (size_t)t->width * t->height + 8 * 1024 * 1024;
        cap = (unsigned)(((128 * 1024 * 1024) - sizeof(*q)) / bytes);
        if (cap > INTRA_WORKERS) cap = INTRA_WORKERS;
      }
      q->slots = p->threads < cap ? p->threads : cap;
    }
  } else if (q->slots && size <= 4 * 1024 * 1024 && !p->prefix) {
    struct intra_job* j = &q->jobs[(q->head + q->pending) % q->slots];
    if (!j->decoder) {
      struct classic_config c = {t->width, t->height, t->extra, t->extra_len, 1, t->fourcc};
      j->codec = p->codec;
      if (!j->codec->open(&j->decoder, &c))
        j->work = CreateThreadpoolWork(intra_decode, j, NULL);
    }
    if (j->work && (owned || reserve(&j->packet, size))) {
      if (owned) {
        struct buffer spare = j->packet;
        j->packet = *owned;
        *owned = spare;
      } else {
        memcpy(j->packet.bytes, data, size);
      }
      j->done = 0;
      j->size = size;
      j->ordinal = ordinal;
      j->pts = pts;
      MS_TRACE(CLASSIC_INTRA_SUBMIT, ordinal, pts, size, q->pending);
      SubmitThreadpoolWork(j->work);
      ++q->pending;
      if (q->pending == q->slots && !intra_retire(p)) return false;
      // Before another potentially blocking read, deliver every Ut Video
      // picture ready in order. The join still owns synchronization.
      while (t->codec == CLASSIC_UTVIDEO && q->pending &&
             InterlockedCompareExchange(&q->jobs[q->head].done, 0, 0)) {
        if (!intra_retire(p)) return false;
      }
      return true;
    }
    // A worker allocation is optional. Drain in order before falling back.
    if (!intra_drain(p)) return false;
    release_intra(q);
    *q = (struct intra_pipeline){.started = true};
  }
  struct vp9_play_frame frame = {0};
  return intra_drain(p) && decode(p, data, size, &frame) && show(p, frame, ordinal, pts);
}

static bool encoded_packet(const struct classic_track* t) {
  return t->container && !t->indirect;
}

static bool expand(struct player* p, const uint8_t** data, size_t* size) {
  if (encoded_packet(p->track) && !classic_mkv_expand(p->track, data, size, &p->reader))
    return fail(p, "Cannot expand Matroska video packet.");
  if (!*data || !*size || *size > VP9_PLAY_PACKET_LIMIT) return fail(p, "Invalid video packet size.");
  return true;
}

// Sequential playback and indexing

struct picture {
  struct vp9_play_frame frame;
  uint32_t unit;
  uint32_t restart;
  int64_t pts;
  uint64_t duration;
  uint64_t key_address;
  bool visible, key, delayed;
};

#ifdef WUFFS_VIEWER_AV1
// Before the complete index exists, a checked Cluster or movie sync
// sample can supply a restart. Keep one candidate until its right edge is
// known. In particular a B picture can still precede the current anchor.
struct provisional {
  FILE* file;
  const struct video_file_stamp* stamp;
  uint64_t track, cluster, next;
  uint64_t header, key, prior_key;
  int64_t target;
  size_t* budget;
  struct viewer_seek_info* info;
  void (*planned)(void*, int64_t);
  bool probe, sent;
  struct classic_movie_seek movie;
  struct picture candidate;
  struct buffer storage;
};

static bool seek_from_start(const struct provisional* q) {
  return !q->cluster && !q->movie.ordinal;
}
#endif

struct scan {
  struct player player;
  struct classic_index* index;
  void (*progress)(void*, uint64_t);
  void* observer;
  uint64_t watermark;
  void* inspector;
  uint32_t limit, restart, prior_restart, prefix_start;
  uint64_t shown;
  int64_t last, gap_end;
  bool pending, previous, saved, packed;
  struct classic_avi_slot slot;
  bool packed_clock;
  uint64_t padding_due, holds;
  struct picture anchor;
  bool group_allowed, try_avi, wave_tried;
  struct m4_group* group;
  struct picture retained[M4_B_SLOTS];
#ifdef WUFFS_VIEWER_AV1
  struct provisional* seek;
#endif
};

static int64_t end_time(int64_t start, uint64_t duration) {
  if (duration > INT64_MAX || start > INT64_MAX - (int64_t)duration) return INT64_MAX;
  return start + (int64_t)duration;
}

static void* grow(void* old, uint32_t* capacity, size_t bytes) {
  if (*capacity >= INDEX_LIMIT) return NULL;
  uint32_t n = *capacity ? *capacity * 2 : 256;
  void* data = realloc(old, n * bytes);
  if (data) *capacity = n;
  return data;
}

static bool record_unit(struct scan* s, const struct classic_sample* sample,
                        const struct classic_unit* unit) {
  struct classic_index* idx = s->index;
  if (!idx) return true;
  if (idx->count == idx->capacity) {
    void* a = grow(idx->units, &idx->capacity, sizeof(*idx->units));
    if (!a) return fail(&s->player, "Cannot grow the video packet index.");
    idx->units = a;
  }
  uint64_t address = sample->offset;
  if (idx->track.indirect) address = sample->bookmark;
  else if (address > idx->stamp.size || sample->size > idx->stamp.size - address)
    return fail(&s->player, "Video packet exceeds the file.");
  idx->units[idx->count++] = (struct unit_position){
    address, (uint32_t)sample->size, unit ? (uint32_t)unit->offset : 0,
    unit ? (uint32_t)unit->length : 0, UINT32_MAX, unit && unit->b_picture};
  return true;
}

#ifdef WUFFS_VIEWER_AV1
static bool seek_present(struct scan* s, const struct picture* pic) {
  struct provisional* q = s->seek;
  struct player* p = &s->player;
  if (q->probe) {
    q->target = pic->pts;
    q->sent = true;
    return false;
  }
  if (!q->sent) {
    if (pic && pic->pts <= q->target) {
      q->candidate = *pic;
      struct vp9_play_frame* f = &q->candidate.frame;
      if (!valid(p, f) || !reserve(&q->storage, f->bytes))
        return fail(p, "Cannot hold the provisional seek picture.");
      memcpy(q->storage.bytes, f->i420, f->bytes);
      f->i420 = q->storage.bytes;
      return true;
    }
    const struct picture* first = q->candidate.visible ? &q->candidate : pic;
    if (!first || (!seek_from_start(q) && first->pts > q->target) ||
        !playing(p) || !same_file(q->file, q->stamp))
      return fail(p, "The selected restart does not cover this seek.");
    if (q->info) {
      q->info->restart_offset = first->key_address;
      q->info->proven = seek_from_start(q);
    }
    if (q->planned) q->planned(p->context, first->pts);
    // The limit applies to planning, never to the ensuing playback.
    *q->budget = SIZE_MAX;
    q->sent = true;
    if (!show(p, first->frame, q->next++, first->pts)) return false;
    if (first == pic) return true;
    free(q->storage.bytes);
    q->storage = (struct buffer){0};
  }
  if (!pic) return true;
  if (!q->next) return fail(p, "Provisional frame number overflow.");
  return show(p, pic->frame, q->next++, pic->pts);
}
#endif

static bool present(struct scan* s, struct picture* pic) {
  if (!pic->visible) return true;
  struct player* p = &s->player;
  struct classic_index* idx = s->index;
  if (s->packed_clock) {
    // One AVI tick per *displayed* picture. A packed pair produces two
    // pictures even if the encoder omits its final padding packet.
    struct classic_avi_slot* c = &s->slot;
    uint64_t start = c->time_ns(c->tick, c->scale, c->rate);
    uint64_t holds = pic == &s->anchor ? s->holds : 0;
    if (holds >= UINT64_MAX - c->tick)
      return fail(p, "Packed AVI slot overflow.");
    c->tick += 1 + holds;
    uint64_t end = c->time_ns(c->tick, c->scale, c->rate);
    if (start >= end || end > INT64_MAX)
      return fail(p, "Invalid packed AVI presentation clock.");
    pic->pts = (int64_t)start;
    pic->duration = end - start;
    s->holds -= holds;
  }
  if (pic->pts == INT64_MIN || (s->shown && pic->pts < s->last))
    return fail(p, "Invalid or decreasing video presentation time.");
  s->last = pic->pts;
#ifdef WUFFS_VIEWER_AV1
  if (s->seek) {
    ++s->shown;
    return seek_present(s, pic);
  }
#endif
  if (!idx) return show(p, pic->frame, s->shown++, pic->pts);
  if (s->shown >= s->limit) return fail(p, "Video presentation index limit exceeded.");
  uint32_t ordinal = (uint32_t)s->shown;
  if (ordinal == idx->point_capacity) {
    void* a = grow(idx->points, &idx->point_capacity, sizeof(*idx->points));
    if (!a) return fail(p, "Cannot grow the video presentation index.");
    idx->points = a;
  }
  if (pic->key) {
    if (idx->key_count == idx->key_capacity) {
      void* a = grow(idx->keys, &idx->key_capacity, sizeof(*idx->keys));
      if (!a) return fail(p, "Cannot grow the video keyframe index.");
      idx->keys = a;
    }
    idx->keys[idx->key_count++] = ordinal;
  }
  idx->units[pic->unit].display = ordinal;
  idx->points[ordinal] = (struct point){pic->pts, pic->restart};
  uint64_t duration = pic->duration;
  if (!duration && ordinal) duration = (uint64_t)pic->pts - (uint64_t)idx->points[ordinal - 1].pts;
  if (!duration || duration > INT64_MAX) duration = 33333333;
  idx->timing.end_pts_ns = end_time(pic->pts, duration);
  idx->timing.count = ++s->shown;
  return true;
}

// MPEG-1/2, MPEG-4 Part 2, VC-1 and RV20 decode the future reference before
// intervening B pictures. Keep a single anchor, borrowing it until a B
// actually requires the decoder again. Other codecs present immediately.
static bool flush_anchor(struct scan* s, bool terminal) {
  if (!s->pending) return true;
  // Only an ambiguous, unpadded interior pair has to fit before a
  // following timestamp. At EOF there is room for the full anchor.
  if (!terminal && !s->packed_clock && s->padding_due && s->shown &&
      s->anchor.duration >= 2 && s->anchor.visible) {
    uint64_t half = s->anchor.duration / 2;
    s->anchor.pts = end_time(s->last, half);
    s->anchor.duration -= half;
  }
  // An omitted pad cannot consume a real hold after a later reference.
  s->padding_due = 0;
  s->pending = s->saved = false;
  return present(s, &s->anchor);
}

static void empty_slot(struct scan* s, const struct classic_sample* sample, uint64_t duration) {
  if (s->padding_due && s->pending) {
    s->anchor.pts = end_time(sample->pts_ns, duration);
    --s->padding_due;
  } else if (s->packed_clock) {
    ++s->holds;
  }
  if (!s->packed_clock && !sample->discard) s->gap_end = end_time(sample->pts_ns, duration);
}

// Some AVI muxers write empty decode slots between the initial I-VOP
// and the first packed reference/B pair. Recognize this only at startup,
// with an explicit packed flag and two independently matching clocks.
// The B follows the I by one AVI tick. The reference distance must match
// the physical span exactly. Preserve dwStart and any empty slots before
// the first I. Neither Matroska VfW nor unpacked AVI takes this path.
static void packed_opening(struct scan* s, const struct classic_sample* sample,
                           const struct classic_packet* packet) {
  if (s->shown || s->packed_clock || s->player.track->codec != CLASSIC_MPEG4 ||
      !s->player.track->decode_times || !sample->avi) return;
  const struct classic_unit* u = packet->unit;
  if (!s->pending) {
    if (packet->count == 1 && u->key && u->packed && u->reorder && !sample->discard) {
      s->slot = *sample->avi;
      s->group_allowed = s->try_avi;
    }
    return;
  }
  struct classic_avi_slot* c = &s->slot;
  if (!c->time_ns) return;
  uint32_t step = packet->m4_b_delta;
  uint32_t span = packet->m4_anchor_delta;
  if (packet->count != 2 || !u[0].packed || u[0].repeat || u[0].b_picture ||
      !u[1].packed || !u[1].b_picture || u[1].repeat || sample->discard ||
      !step || span <= step || span % step || sample->avi->tick <= c->tick ||
      sample->avi->tick - c->tick != span / step ||
      (uint64_t)step * c->rate != (uint64_t)c->scale * packet->m4_resolution) {
    c->time_ns = NULL;
    return;
  }
  s->packed_clock = true;
  if (s->index) s->index->m4_packed = true;
  s->gap_end = INT64_MIN;
}

// During sequential ISO or verified packed AVI, retain at most two Bs
// after saving the delayed anchor. Decode them and optionally the next
// anchor together. All callbacks, timestamps and errors remain ordered.
static bool finish_b(struct scan* s, const uint8_t* src, size_t size,
                     struct m4_result* anchor) {
  struct player* p = &s->player;
  unsigned n = p->b_count;
  p->b_count = 0;
  if (!n) return true;
  if (!playing(p)) return false;
  struct m4_result out[M4_B_SLOTS] = {0};
  m4_group_run(s->group, n, out, src, size, anchor);
  for (unsigned i = 0; i < n; ++i) {
    if (out[i].error) return fail(p, out[i].error);
    s->retained[i].frame = out[i].frame;
    if (!present(s, &s->retained[i])) return false;
  }
  return true;
}

static bool serial_only(struct scan* s) {
  if (!wave_end(&s->player)) return false;
  s->group_allowed = false;
  if (!finish_b(s, NULL, 0, NULL)) return false;
  m4_group_close(s->group);
  s->group = NULL;
  return true;
}

static void follow_anchor(struct scan* s, const uint8_t* data, size_t size) {
  const struct classic_track* t = s->player.track;
  if (!s->group) {
    struct classic_config c = {t->width, t->height, t->extra, t->extra_len, 1, t->fourcc};
    s->group = m4_group_open(s->player.decoder, &c, M4_INPUT_LIMIT);
  }
  if (!s->group || !m4_group_follow(s->group, data, size)) serial_only(s);
}

static bool process_unit(struct scan* s, const struct classic_sample* sample,
    const struct classic_unit* u, const uint8_t* data, uint64_t duration) {
  struct player* p = &s->player;
  const struct classic_track* t = p->track;
  struct m4_result next = {0};
  bool prefetched = false;
  bool reordered = t->codec == CLASSIC_MPEG4 || t->codec == CLASSIC_MPEG2;
#ifdef WUFFS_VIEWER_VC1
  reordered |= t->codec == CLASSIC_VC1;
#endif
#ifdef WUFFS_VIEWER_RV20
  reordered |= t->codec == CLASSIC_RV20;
#endif
  if (!playing(p)) return false;
  if (u->repeat) {
    // An uncoded VOP holds the previous picture. Packed streams use it
    // to pay back the extra coded picture in an earlier packet.
    if (!s->padding_due && p->b_count && !finish_b(s, NULL, 0, NULL)) return false;
    empty_slot(s, sample, duration);
    return true;
  }
  if (u->b_picture) {
    if (!reordered || u->key) return fail(p, "Invalid B picture.");
    // At a cut into an open GOP the leading B pictures can require
    // the absent previous GOP. The MPEG inspector marks just those
    // hidden. A closed GOP can have valid backward-only B pictures.
    if (!s->previous && u->hidden) {
      if (s->pending && t->decode_times) s->anchor.pts = end_time(sample->pts_ns, duration);
      return true;
    }
    if (!s->pending) return fail(p, "B picture without a future reference.");
    if (!s->wave_tried && p->display && s->anchor.visible && !s->saved && s->shown &&
        s->group_allowed && !t->decode_times && !u->packed && p->threads >= 8 &&
        u->length <= M4_INPUT_LIMIT && !p->b_count) {
      // The reorder flag alone does not guarantee a single B picture.
      // Wait until one actually arrives and adopt the two live references.
      s->wave_tried = true;
      p->wave = m4_wave_open(p->decoder, &s->anchor.frame, M4_INPUT_LIMIT);
      if (p->wave) {
        m4_group_close(s->group);
        s->group = NULL;
      }
    }
    if (!p->wave && p->display && s->anchor.visible && !s->saved) {
      if (!save_frame(p, &s->anchor.frame)) return false;
      s->saved = true;
    }
  } else {
    if (p->b_count) {
      if (!finish_b(s, data + u->offset, u->length, &next)) return false;
      prefetched = true;
    }
    // AVI timestamps the decode slot. With reordering the anchor
    // appears on the next anchor's clock tick, even across empty chunks.
    if (s->pending && s->anchor.delayed && !s->padding_due)
      s->anchor.pts = sample->pts_ns;
    s->previous = s->pending;
    if (!flush_anchor(s, false)) return false;
    s->prior_restart = s->restart;
    if (u->key) s->restart = s->prefix_start;
  }
  struct picture pic = {.unit = s->index ? s->index->count : 0,
      .restart = u->b_picture ? s->prior_restart : s->restart,
      .pts = sample->pts_ns, .duration = duration, .key = u->key,
      .visible = !u->hidden && !sample->discard};
#ifdef WUFFS_VIEWER_AV1
  if (s->seek) {
    struct provisional* q = s->seek;
    // VfW stores decode slots. A prior packed packet or a missing
    // reference at this cut can change the opening clock alignment.
    // Seek these streams from the origin or use the completed index.
    if (q->cluster && reordered && t->decode_times)
      return fail(p, "This video needs the decode clock from its first packet.");
    if (!q->key && !seek_from_start(q) && (!u->key || sample->pts_ns > q->target))
      return fail(p, "The selected restart does not start with a usable video keyframe.");
    if (!u->b_picture) {
      q->prior_key = q->key;
      if (u->key || !q->key) q->key = q->header ? q->header : sample->offset;
    }
    pic.key_address = u->b_picture && q->prior_key ? q->prior_key : q->key;
    q->header = 0;
  }
#endif
  if (intra_pipeline_enabled(p) && p->display && !s->index && pic.visible
#ifdef WUFFS_VIEWER_AV1
      && !s->seek
#endif
  ) {
    if (pic.pts == INT64_MIN || (s->shown && pic.pts < s->last))
      return fail(p, "Invalid or decreasing video presentation time.");
    s->last = pic.pts;
    return intra_play(p, data + u->offset, u->length, s->shown++, pic.pts, NULL);
  }
  if (p->wave && u->length > M4_INPUT_LIMIT && !serial_only(s)) return false;
  if (!p->wave && s->group_allowed && u->b_picture) {
    if (p->b_count == M4_B_SLOTS && !finish_b(s, NULL, 0, NULL)) return false;
    if (s->group && s->shown &&
        m4_group_retain(s->group, p->b_count, data + u->offset, u->length)) {
      s->retained[p->b_count++] = pic;
      return true;
    }
    if (!serial_only(s)) return false;
  }
  if (!record_unit(s, sample, u)) return false;
  if (p->wave) {
    if (!wave_decode(p, data + u->offset, u->length, u->b_picture, &pic.frame)) return false;
  } else if (prefetched) {
    if (next.error) return fail(p, next.error);
    pic.frame = next.frame;
  } else if (!decode(p, data + u->offset, u->length, &pic.frame)) {
    return false;
  }
  if (!p->wave && s->group_allowed) follow_anchor(s, data + u->offset, u->length);
  s->prefix_start = pic.unit + 1;
  if (!reordered) return present(s, &pic);
  if (u->b_picture) {
    // In a packed AVI the first B shares a packet with the future
    // anchor. Each B consequently belongs on the following clock tick.
    if (s->padding_due) pic.pts = end_time(pic.pts, duration);
    if (t->decode_times) s->anchor.pts = end_time(pic.pts, duration);
    return present(s, &pic);
  }
  // The MPEG-1 AVI mapping preserves the stream start time of its
  // opening I picture. Subsequent references use the delayed clock.
  bool opening = !s->previous && t->codec == CLASSIC_MPEG2 &&
      (t->fourcc == MP4_TAG('m','p','g','1') || t->fourcc == MP4_TAG('M','P','G','1'));
  pic.delayed = t->decode_times && u->reorder && !opening;
  if (pic.delayed) pic.pts = end_time(pic.pts, duration);
  s->pending = true;
  s->anchor = pic;
  return true;
}

static bool process_packet(struct scan* s, const struct classic_sample* sample,
    const uint8_t* data, size_t size, uint64_t duration) {
  struct player* p = &s->player;
  if (!p->codec && !configure(p, &s->inspector)) return false;
  struct classic_packet packet = {0};
  p->error = p->codec->inspect(s->inspector, data, size, &packet);
  if (p->error) return false;
  if (packet.count > CLASSIC_MAX_UNITS) return fail(p, "Too many pictures in one video packet.");
  packed_opening(s, sample, &packet);
#ifdef WUFFS_VIEWER_BINK
  if (p->track->codec == CLASSIC_BINK) {
    // The restart flag is stored in the container's frame offset.
    if (packet.count != 1) return fail(p, "Invalid Bink picture count.");
    packet.unit[0].key = sample->key;
  }
#endif
  if (s->group_allowed || (s->index && p->track->codec == CLASSIC_MPEG4)) {
    const struct classic_unit* u = &packet.unit[0];
    // Keep the first packed I in the worker histories. Only after
    // packed_opening validates the first pair may it dispatch a B.
    bool avi = sample->avi && s->slot.time_ns && !p->prefix && !sample->discard &&
        u->packed && !u->hidden && !u->offset &&
        ((packet.count == 1 && u->length == size) ||
         (s->packed_clock && packet.count == 2 && !u->b_picture && !u->repeat &&
          u[1].b_picture && !u[1].hidden && !u[1].repeat && u[1].packed));
    bool eligible = p->track->codec == CLASSIC_MPEG4 && !p->track->decode_times &&
        !p->prefix && !sample->discard && packet.count == 1 && !u->offset &&
        u->length == size && !u->repeat && !u->hidden && !u->packed;
    if (s->index) {
      if (!eligible && !avi) s->index->m4_serial = true;
      if (u->b_picture || (avi && packet.count == 2)) s->index->m4_has_b = true;
    } else if (((!eligible && !avi) || !u->reorder) && !serial_only(s)) {
      return false;
    }
  }
  if (!packet.count) {
#ifdef WUFFS_VIEWER_AV1
    if (s->seek && !s->seek->header) s->seek->header = sample->offset;
#endif
    return record_unit(s, sample, NULL) && append_prefix(p, data, size);
  }
  size_t end = 0;
  for (unsigned i = 0; i < packet.count; ++i) {
    const struct classic_unit* u = &packet.unit[i];
    if (u->offset < end || u->offset >= size || !u->length || u->length > size - u->offset)
      return fail(p, "Invalid video picture span.");
    // Size each indexed lane for the largest eligible compressed unit.
    // Larger spans always fall back to serial, even if the source changes.
    if (s->index && p->track->codec == CLASSIC_MPEG4 &&
        u->length > s->index->m4_input_limit && u->length <= M4_INPUT_LIMIT)
      s->index->m4_input_limit = (uint32_t)u->length;
    end = u->offset + u->length;
    MS_TRACE(CLASSIC_UNIT, u->offset, u->length, u->key, u->b_picture);
    if (u->packed || (p->track->codec == CLASSIC_MPEG4 && i && u->b_picture)) s->packed = true;
  }
  for (unsigned i = 0; i < packet.count; ++i) {
    if (i && packet.unit[i].b_picture && !packet.unit[i].repeat &&
        s->packed && p->track->decode_times) {
      ++s->padding_due;
    }
    if (!process_unit(s, sample, &packet.unit[i], data, duration)) return false;
  }
  return true;
}

static bool on_packet(void* opaque, const struct classic_sample* sample) {
  struct scan* s = opaque;
  struct player* p = &s->player;
  if (!playing(p)) return false;
  MS_TRACE(CLASSIC_PACKET, p->track->codec, sample->offset, sample->size, sample->pts_ns);
  // The MKV reader has already reached this payload. Give the independent
  // directory walker a chance once per input chunk, even for long GOPs.
  if (s->progress && sample->offset > s->watermark &&
      sample->offset - s->watermark >= 65536) {
    s->watermark = sample->offset;
    s->progress(s->observer, s->watermark);
  }
  uint64_t duration = sample->duration_ns ? sample->duration_ns : p->track->default_duration_ns;
  if (!sample->size && !encoded_packet(p->track)) {
    if (!sample->avi || !s->slot.time_ns) {
      if (s->index && p->track->codec == CLASSIC_MPEG4) s->index->m4_serial = true;
      if (s->group_allowed && !serial_only(s)) return false;
    } else if (!s->padding_due && p->b_count && !finish_b(s, NULL, 0, NULL)) {
      return false;
    }
    empty_slot(s, sample, duration);
    return true;
  }
  if ((!sample->data && sample->size) || sample->size > VP9_PLAY_PACKET_LIMIT)
    return fail(p, "Invalid or oversized video sample.");
  const uint8_t* data = sample->data;
  size_t size = sample->size;
  return expand(p, &data, &size) && process_packet(s, sample, data, size, duration);
}

static bool scan_live(void* opaque) {
  return playing(&((struct scan*)opaque)->player);
}

#ifdef WUFFS_VIEWER_BINK
static void plan_history(struct classic_index* idx, void* inspector) {
  if (idx->track.codec != CLASSIC_BINK || idx->count <= 30 ||
      idx->count != idx->timing.count) return;
  size_t bytes = classic_bink_checkpoint_size(inspector);
  if (!bytes || bytes > BINK_BYTES) return;
  uint32_t limit = (uint32_t)(BINK_BYTES / bytes);
  if (limit > BINK_REFS) limit = BINK_REFS;
  uint32_t step = (idx->count + limit) / (limit + 1);
  if (step < 30) step = 30;
  idx->history = calloc(1, sizeof(*idx->history));
  if (idx->history) {
    idx->history->bytes = bytes;
    idx->history->step = step;
  }
}

static void remember_bink(struct bink_history* h, void* decoder, uint32_t next) {
  if (next % h->step) return;
  uint32_t slot = next / h->step - 1;
  if (slot >= BINK_REFS || InterlockedCompareExchangePointer(&h->picture[slot], NULL, NULL))
    return;
  uint8_t* src = malloc(h->bytes);
  if (src && (!classic_bink_save(decoder, src, h->bytes) ||
      InterlockedCompareExchangePointer(&h->picture[slot], src, NULL))) free(src);
}

static bool restore_bink(struct bink_history* h, void* decoder, uint32_t next, uint32_t* start) {
  // Only fully written references become visible. Their lifetime is the
  // immutable index's, so a worker can copy without a lock or pinning.
  for (uint32_t n = next / h->step; n && n * h->step > *start; --n) {
    const uint8_t* saved = InterlockedCompareExchangePointer(&h->picture[n-1], NULL, NULL);
    if (!saved) continue;
    if (!classic_bink_restore(decoder, saved, h->bytes)) return false;
    *start = n * h->step;
    break;
  }
  return true;
}
#endif

static enum vp9_video_result walk(FILE* file, classic_extract_fn* extract, struct scan* s,
    const char** detail) {
  struct classic_track track = {0};
  struct classic_track* t = s->index ? &s->index->track : &track;
  struct player* p = &s->player;
  p->track = t;
  s->gap_end = INT64_MIN;
  *detail = "Could not read the video track.";
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  if (playing(p) && !_fseeki64(file, 0, SEEK_SET)) {
#ifdef WUFFS_VIEWER_AV1
    struct provisional* q = s->seek;
    if (q) {
      if (q->track) {
        result = classic_mkv_extract_from(file, t, on_packet, scan_live, s, detail,
                                          q->track, q->cluster, q->budget);
      } else {
        q->movie.target = q->target;
        q->movie.budget = q->budget;
        result = classic_iso_extract_from(file, t, on_packet, scan_live, s, detail, &q->movie);
      }
      if (q->probe && q->sent) s->pending = false;
    } else
#endif
    {
      result = extract(file, t, on_packet, scan_live, s, detail);
    }
  }
  intra_finish_prefix(p);
  if (p->b_count) {
    // A later inspection or read error cannot eclipse an earlier
    // retained B. A cancellation already abandoned pending outputs.
    const char* later = p->error;
    p->error = NULL;
    if (finish_b(s, NULL, 0, NULL)) p->error = later;
  }
  m4_group_close(s->group);
  if (result == VP9_VIDEO_COMPLETE && playing(p) && flush_anchor(s, true)) {
    if (!s->shown) fail(p, "No displayable picture in the video track.");
#ifdef WUFFS_VIEWER_AV1
    else if (s->seek && !s->seek->sent) seek_present(s, NULL);
#endif
    else if (s->index) {
      s->index->timing.first_pts_ns = s->index->points[0].pts;
      if (s->index->timing.end_pts_ns < s->gap_end) s->index->timing.end_pts_ns = s->gap_end;
#ifdef WUFFS_VIEWER_BINK
      plan_history(s->index, s->inspector);
#endif
    }
  }
  wave_end(p);
  if (p->error) {
    *detail = p->error;
    result = VP9_VIDEO_ERROR;
  }
  if (s->inspector) p->codec->close(s->inspector);
  release_player(p);
  if (!s->index) release_track(t, extract);
  return result;
}

#ifdef WUFFS_VIEWER_AV1
bool classic_seek_probe(FILE* file, uint64_t number, int64_t* first, int64_t* end,
                        vp9_play_continue live, void* context) {
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  struct provisional q = {.track = number, .probe = true, .budget = &budget};
  q.movie.origin = true;
  struct scan s = {.seek = &q, .player = {.threads = 1, .live = live, .context = context}};
  const char* detail = NULL;
  classic_extract_fn* extract = number ? classic_mkv_extract : classic_iso_extract;
  if (walk(file, extract, &s, &detail) != VP9_VIDEO_COMPLETE || !q.sent) return false;
  *first = q.target;
  if (!number && end) *end = q.movie.end;
  return true;
}

enum vp9_video_result classic_seek_time(FILE* file, unsigned threads, uint64_t number,
    const struct viewer_cue* starts, size_t count, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, void (*planned)(void*, int64_t),
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  size_t budget = VIEWER_SEEK_PLAN_BYTES;
  struct video_file_stamp stamp;
  if (!file || !display || !threads || !file_stamp(file, &stamp)) return VP9_VIDEO_ERROR;
  classic_extract_fn* extract = number ? classic_mkv_extract : classic_iso_extract;
  if (!number) count = 2;  // The sync sample, then the origin if necessary.
  while (count && budget && (!live || live(context))) {
    --count;
    uint64_t cluster = number ? starts[count].cluster : 0;
    struct provisional q = {.file = file, .stamp = &stamp, .track = number, .cluster = cluster,
        .next = number_base, .target = time_ns, .budget = &budget, .info = info, .planned = planned};
    q.movie.origin = !count;
    struct scan s = {.seek = &q, .player = {.threads = threads, .display = display,
                                             .live = live, .context = context}};
    MS_TRACE(CLASSIC_SEEK, time_ns, number, cluster, budget);
    enum vp9_video_result result = walk(file, extract, &s, detail);
    MS_TRACE(CLASSIC_SEEK_END, result, q.sent, time_ns, budget);
    free(q.storage.bytes);
    if (q.sent || !same_file(file, &stamp)) return result;
    if (seek_from_start(&q)) break;
  }
  *detail = "This seek needs the video index.";
  return VP9_VIDEO_ERROR;
}
#endif

enum vp9_video_result classic_build_index(FILE* file, classic_extract_fn* extract,
    struct classic_index** out, uint32_t limit, vp9_play_continue live, void* context,
    const char** detail) {
  return classic_index_observe(file, extract, out, limit, live, context, detail, NULL, NULL);
}

enum vp9_video_result classic_index_observe(FILE* file, classic_extract_fn* extract,
    struct classic_index** out, uint32_t limit, vp9_play_continue live, void* context,
    const char** detail, void (*progress)(void*, uint64_t), void* observer) {
  *out = NULL;
  struct video_file_stamp stamp;
  if (!file || !extract || !limit || !file_stamp(file, &stamp)) {
    *detail = "A regular video file is required for indexing.";
    return VP9_VIDEO_ERROR;
  }
  struct classic_index* idx = calloc(1, sizeof(*idx));
  if (!idx) {
    *detail = "Cannot allocate a video index.";
    return VP9_VIDEO_ERROR;
  }
  idx->references = 1;
  idx->stamp = stamp;
  idx->extract = extract;
  struct scan s = {.index = idx, .limit = limit < INDEX_LIMIT ? limit : INDEX_LIMIT,
                   .progress = progress, .observer = observer,
                   .player = {.threads = 1, .live = live, .context = context}};
  enum vp9_video_result result = walk(file, extract, &s, detail);
  if (result == VP9_VIDEO_COMPLETE && !same_file(file, &idx->stamp)) {
    *detail = "The video changed during indexing.";
    result = VP9_VIDEO_ERROR;
  }
  if (result == VP9_VIDEO_COMPLETE) *out = idx;
  else classic_index_release(idx);
  return result;
}

// Indexed decoding

struct indexed_packet {
  struct buffer raw;
  uint64_t address;
  size_t size, expanded_size;
  const uint8_t* data;
};

static bool read_packet(struct player* p, FILE* file, const struct unit_position* u,
                         struct indexed_packet* packet) {
  if (packet->data && packet->size == u->size && packet->address == u->address) return true;
  if (!reserve(&packet->raw, u->size ? u->size : 1)) return fail(p, "Cannot allocate a video packet.");
  bool ok = false;
  MS_TRACE(CLASSIC_READ, p->track->indirect, u->address, u->size, u->display);
  if (p->track->indirect) {
#ifdef WUFFS_VIEWER_REAL
    if (p->extract == classic_real_extract)
      ok = classic_real_read(file, p->track, u->address, packet->raw.bytes, u->size);
#endif
#ifdef WUFFS_VIEWER_ASF
    if (p->extract == classic_asf_extract)
      ok = classic_asf_read(file, p->track, u->address, packet->raw.bytes, u->size);
#endif
#ifdef WUFFS_VIEWER_PS
    if (p->extract == classic_program_extract)
      ok = classic_program_read(file, p->track, u->address, packet->raw.bytes, u->size, &p->program);
#endif
  } else {
    ok = u->address <= INT64_MAX && !_fseeki64(file, (int64_t)u->address, SEEK_SET) &&
         fread(packet->raw.bytes, 1, u->size, file) == u->size;
  }
  MS_TRACE(CLASSIC_READ_DONE, ok, u->address, u->size, u->display);
  if (!ok) return fail(p, "Cannot read an indexed video packet.");
  packet->address = u->address;
  packet->size = packet->expanded_size = u->size;
  packet->data = packet->raw.bytes;
  return expand(p, &packet->data, &packet->expanded_size);
}

// The forward index already supplies display ordinals. Keep a small
// consecutive range of decoded results and consume them in the existing
// presentation loop, including any earlier valid prefix before an error.
struct m4_range {
  struct m4_result result[M4_B_SLOTS + 1];
  uint32_t first, end;
};

static bool m4_span(const struct classic_index* idx, const struct unit_position* u) {
  if (!u->length || u->display == UINT32_MAX) return false;
  if (!idx->m4_packed) return !u->offset && u->length == u->size;
  return u->offset <= u->size && u->length <= u->size - u->offset;
}

static bool m4_read_ahead(struct player* p, FILE* file, const struct classic_index* idx,
    uint32_t i, struct indexed_packet* packet, struct m4_range* r) {
  r->first = i;
  r->end = i + 1;
  unsigned count = 1;
  struct m4_result* anchor = NULL;
  const uint8_t* src = NULL;
  size_t size = 0;
  while (r->end < idx->count) {
    const struct unit_position* u = &idx->units[r->end];
    if (!m4_span(idx, u) || u->length > M4_INPUT_LIMIT ||
        (u->b_picture && count == M4_B_SLOTS)) break;
    if (!playing(p)) return false;
    if (!read_packet(p, file, u, packet)) {
      r->result[count].error = p->error;
      p->error = NULL;
      ++r->end;
      break;
    }
    if (u->offset > packet->expanded_size || u->length > packet->expanded_size - u->offset) {
      r->result[count].error = "Changed picture span in an indexed video packet.";
      ++r->end;
      break;
    }
    if (!u->b_picture) {
      anchor = &r->result[count];
      src = packet->data + u->offset;
      size = u->length;
      ++r->end;
      break;
    }
    if (!m4_group_retain(p->forward, count, packet->data + u->offset, u->length)) break;
    ++r->end;
    ++count;
  }
  if (!playing(p)) return false;
  MS_TRACE(CLASSIC_M4_BATCH, i, count, r->end, anchor != NULL);
  m4_group_run(p->forward, count, r->result, src, size, anchor);
  return true;
}

static void stop_forward(struct player* p) {
  m4_group_close(p->forward);
  p->forward = NULL;
}

static bool play_index(struct player* p, FILE* file, const struct classic_index* idx,
    uint64_t next, struct indexed_packet* packet, bool forward) {
  struct m4_range r = {0};
  if (!same_file(file, &idx->stamp)) return fail(p, "The video changed since indexing.");
  p->track = &idx->track;
  p->extract = idx->extract;
  if (!playing(p) || !configure(p, NULL)) return false;
  struct vp9_play_frame anchor = {0};
  uint32_t saved = UINT32_MAX;
  uint32_t start = idx->points[next].restart;
  const uint64_t requested = next;
  bool prefetch = forward && p->threads >= 3 && idx->track.codec == CLASSIC_MPEG4 &&
      (idx->extract == classic_iso_extract || idx->m4_packed) &&
      idx->m4_has_b && !idx->m4_serial;
#ifdef WUFFS_VIEWER_BINK
  if (idx->history && !restore_bink(idx->history, p->decoder, (uint32_t)next, &start))
    return fail(p, "Cannot restore the preceding Bink picture.");
#endif
  MS_TRACE(CLASSIC_RESTART, next, start, idx->count, forward);
  for (uint32_t i = start; i < idx->count; ++i) {
    if (!playing(p)) return false;
    const struct unit_position* u = &idx->units[i];
    // At an open GOP, B pictures decoded just after its I picture
    // precede it in presentation order. They require the earlier GOP,
    // and are never references for the requested interval.
    bool visible = u->display != UINT32_MAX && u->display >= next;
    if (p->wave && (!visible || !m4_span(idx, u) || u->length > M4_INPUT_LIMIT) &&
        !wave_end(p)) return false;
    if (p->forward && i >= r.end && (!visible || !m4_span(idx, u))) stop_forward(p);
    if (u->b_picture && !visible && !p->prefix) continue;
    if (i >= r.end && !read_packet(p, file, u, packet)) return false;
    if (!u->length) {
      if (!append_prefix(p, packet->data, packet->expanded_size)) return false;
      continue;
    }
    if (i >= r.end && (u->offset > packet->expanded_size ||
        u->length > packet->expanded_size - u->offset))
      return fail(p, "Changed picture span in an indexed video packet.");
    if (intra_pipeline_enabled(p) && visible) {
      if (u->display != next) return fail(p, "Invalid intra-frame display order.");
      const uint8_t* data = packet->data + u->offset;
      struct buffer* owned = NULL;
      // Only a whole, unexpanded Ut Video packet can move into a job.
      // Clear the raw cache so the reader cannot reuse the worker's input.
      if (p->track->codec == CLASSIC_UTVIDEO && !u->offset && u->length == packet->size &&
          data == packet->raw.bytes && packet->raw.capacity <= 8 * 1024 * 1024) {
        owned = &packet->raw;
        packet->data = NULL;
      }
      if (!intra_play(p, data, u->length, next, idx->points[next].pts, owned)) return false;
      if (++next == idx->timing.count) return intra_drain(p);
      continue;
    }
    struct vp9_play_frame frame = {0};
    // Let the caller accept its requested picture first, including on a
    // nonzero seek. Finish any delayed serial anchor and skip open-GOP
    // leading Bs before moving the live references to a parallel decoder.
    // Only try once, and never during reverse, preview or single-frame work.
    if (prefetch && next > requested && saved == UINT32_MAX && visible &&
        !u->b_picture && i + 1 < idx->count && m4_span(idx, u) &&
        u->length <= M4_INPUT_LIMIT) {
      prefetch = false;
      if (!idx->m4_packed && p->threads >= 8)
        p->wave = m4_wave_open(p->decoder, NULL, idx->m4_input_limit);
      if (!p->wave) p->forward = m4_group_open(p->decoder, NULL, idx->m4_input_limit);
      MS_TRACE(CLASSIC_M4_START, i, next, p->wave != NULL, p->forward != NULL);
    }
    if (p->forward && i >= r.end && u->b_picture) {
      if (m4_group_retain(p->forward, 0, packet->data + u->offset, u->length)) {
        if (!m4_read_ahead(p, file, idx, i, packet, &r)) return false;
      } else {
        stop_forward(p);
      }
    }
    if (p->wave) {
      if (!wave_decode(p, packet->data, u->length, u->b_picture, &frame)) return false;
    } else if (i < r.end) {
      struct m4_result* done = &r.result[i - r.first];
      if (done->error) return fail(p, done->error);
      frame = done->frame;
    } else if (!decode(p, packet->data + u->offset, u->length, &frame)) {
      return false;
    }
    if (p->forward && !u->b_picture &&
        !m4_group_follow(p->forward, packet->data + u->offset, u->length)) stop_forward(p);
#ifdef WUFFS_VIEWER_BINK
    if (idx->history && i+1 < idx->count && idx->points[i+1].restart <= i)
      remember_bink(idx->history, p->decoder, i+1);
#endif
    if (!visible) continue;
    if (u->display > next) {
      if (saved != UINT32_MAX) return fail(p, "Invalid indexed video picture order.");
      if (!p->wave && !save_frame(p, &frame)) return false;
      saved = u->display;
      anchor = frame;
      continue;
    }
    if (!show(p, frame, next, idx->points[next].pts)) return false;
    if (++next == saved) {
      if (!show(p, anchor, next, idx->points[next].pts)) return false;
      ++next;
      saved = UINT32_MAX;
    }
    if (next == idx->timing.count) return true;
  }
  return fail(p, "Video ended before its indexed presentation count.");
}

static enum vp9_video_result classic_run(bool forward, FILE* file, unsigned threads, classic_extract_fn* extract,
    const struct classic_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail) {
  if (!file || !threads || !display || (idx ? first >= idx->timing.count : !extract || first)) {
    *detail = "Invalid video playback range.";
    return VP9_VIDEO_ERROR;
  }
  struct player p = {.threads = threads, .forward_play = forward, .display = display, .live = live, .context = context};
  if (!idx) {
    struct scan s = {.player = p, .try_avi = forward && threads >= 3,
        .group_allowed = forward && threads >= 3 && extract == classic_iso_extract};
    return walk(file, extract, &s, detail);
  }
  struct indexed_packet packet = {0};
  bool ok = play_index(&p, file, idx, first, &packet, forward);
  intra_finish_prefix(&p);
  if (!wave_end(&p)) ok = false;
  if (!ok) *detail = p.error;
  free(packet.raw.bytes);
  release_player(&p);
  return ok ? VP9_VIDEO_COMPLETE : VP9_VIDEO_ERROR;
}

enum vp9_video_result classic_play(FILE* file, unsigned threads, classic_extract_fn* extract,
    const struct classic_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail) {
  return classic_run(false, file, threads, extract, idx, first, display, live, context, detail);
}

enum vp9_video_result classic_play_forward(FILE* file, unsigned threads, classic_extract_fn* extract,
    const struct classic_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail) {
  return classic_run(true, file, threads, extract, idx, first, display, live, context, detail);
}

// A reverse window owns the most recent pictures through the requested
// one. Evict by actual size to bound storage even across resolution changes.
struct classic_reverse {
  struct classic_index* index;
  uint64_t first;
  unsigned head, count;
  size_t bytes;
  struct vp9_play_frame frames[REVERSE_PICTURES];
};

static void evict(struct classic_reverse* c) {
  const struct vp9_play_frame* f = &c->frames[c->head];
  free((void*)f->i420);
  c->bytes -= f->bytes;
  c->head = (c->head + 1) % REVERSE_PICTURES;
  --c->count;
  ++c->first;
}

void classic_reverse_clear(struct classic_reverse** cache) {
  if (!cache || !*cache) return;
  struct classic_reverse* c = *cache;
  *cache = NULL;
  while (c->count) evict(c);
  classic_index_release(c->index);
  free(c);
}

struct capture {
  struct classic_reverse* cache;
  uint64_t through;
  vp9_play_display display;
  vp9_play_continue live;
  void* context;
  bool ready, failed;
};

static bool capture_live(void* opaque) {
  struct capture* cp = opaque;
  return !cp->live || cp->live(cp->context);
}

static bool capture_picture(void* opaque, const struct vp9_play_frame* f) {
  struct capture* cp = opaque;
  struct classic_reverse* c = cp->cache;
  if (f->index <= cp->through && !cp->failed) {
    while (c->count && (c->count == REVERSE_PICTURES || c->bytes + f->bytes > REVERSE_BYTES))
      evict(c);
    uint8_t* bytes = malloc(f->bytes);
    if (!bytes) {
      cp->failed = true;
    } else {
      memcpy(bytes, f->i420, f->bytes);
      unsigned slot = (c->head + c->count) % REVERSE_PICTURES;
      c->frames[slot] = *f;
      c->frames[slot].i420 = bytes;
      c->bytes += f->bytes;
      ++c->count;
      cp->ready = f->index == cp->through;
    }
  }
  if (cp->display) return f->index < cp->through || cp->display(cp->context, f);
  return !cp->failed && !cp->ready;
}

static enum vp9_video_result fill(FILE* file, unsigned threads, const struct classic_index* idx,
    uint64_t first, struct classic_reverse** cache, vp9_play_display display,
    vp9_play_continue live, void* context, const char** detail) {
  struct classic_reverse* c = calloc(1, sizeof(*c));
  if (!c) {
    if (display) return classic_play(file, threads, NULL, idx, first, display, live, context, detail);
    *detail = "Cannot allocate a reverse video window.";
    return VP9_VIDEO_ERROR;
  }
  *cache = c;
  c->index = (struct classic_index*)idx;
  InterlockedIncrement(&c->index->references);
  uint64_t pixels = (uint64_t)idx->track.width * idx->track.height;
  uint64_t window = REVERSE_PICTURES;
  if (pixels && pixels <= VP9_PLAY_PIXEL_LIMIT && pixels * 3 * window > REVERSE_BYTES)
    window = REVERSE_BYTES / (pixels * 3);
  c->first = first + 1 > window ? first + 1 - window : 0;
  // Priming is interactive. Only capture what an ordinary seek from this
  // restart already has to decode. A later reverse run can read more.
  uint32_t key = idx->units[idx->points[first].restart].display;
  if (display && key <= first && key > c->first) c->first = key;
  struct capture cp = {.cache = c, .through = first, .display = display,
                       .live = live, .context = context};
  enum vp9_video_result result = classic_play(file, threads, NULL, idx, c->first,
      capture_picture, capture_live, &cp, detail);
  if (!cp.ready) {
    classic_reverse_clear(cache);
    if (!display && cp.failed) *detail = "Cannot retain a reverse video picture.";
  }
  if (display) return result;
  return cp.ready ? VP9_VIDEO_COMPLETE : VP9_VIDEO_ERROR;
}

enum vp9_video_result classic_prime_reverse(FILE* file, unsigned threads,
    struct classic_index* idx, uint64_t first, struct classic_reverse** cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  classic_reverse_clear(cache);
  if (!cache || !idx || !display || first >= idx->timing.count)
    return classic_play(file, threads, NULL, idx, first, display, live, context, detail);
  return fill(file, threads, idx, first, cache, display, live, context, detail);
}

enum vp9_video_result classic_play_reverse(FILE* file, unsigned threads,
    const struct classic_index* idx, uint64_t first, bool loop, struct classic_reverse** cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  struct classic_reverse* c = cache ? *cache : NULL;
  if (cache) *cache = NULL;
  if (!file || !idx || !threads || !display || first >= idx->timing.count ||
      !same_file(file, &idx->stamp)) {
    classic_reverse_clear(&c);
    *detail = "Invalid reverse playback range or changed video file.";
    return VP9_VIDEO_ERROR;
  }
  if (c && (c->index != idx || first < c->first || first >= c->first + c->count))
    classic_reverse_clear(&c);
  for (;;) {
    if (!c && fill(file, threads, idx, first, &c, NULL, live, context, detail) != VP9_VIDEO_COMPLETE)
      return VP9_VIDEO_ERROR;
    uint64_t low = c->first;
    for (uint64_t at = first;; --at) {
      size_t slot = (c->head + at - low) % REVERSE_PICTURES;
      if ((live && !live(context)) || !display(context, &c->frames[slot])) {
        classic_reverse_clear(&c);
        *detail = "Reverse playback stopped.";
        return VP9_VIDEO_ERROR;
      }
      if (at == low) break;
    }
    classic_reverse_clear(&c);
    if (!low && !loop) return VP9_VIDEO_COMPLETE;
    first = (low ? low : idx->timing.count) - 1;
  }
}
