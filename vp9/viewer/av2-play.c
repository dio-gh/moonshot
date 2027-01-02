// AV2 host. The immutable timeline owns no file cursor. Every playback,
// preview and seek owns its decoder state and its own forward-only reader.
// Output pointers are borrowed only for the synchronous display callback.
#define WIN32_LEAN_AND_MEAN
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__AV2
// The pinned Wuffs AVX2 test checks CPU features. Also require Windows
// support for AVX2 before installing AV2 function pointers.
#include "wuffs-base.c"
#if defined(_WIN32) && defined(WUFFS_PRIVATE_IMPL__CPU_ARCH__X86_64_V3)
#include <windows.h>
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE)
#define wuffs_base__cpu_arch__have_x86_avx2() \
  (IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) && (wuffs_base__cpu_arch__have_x86_avx2)())
#else
#define wuffs_base__cpu_arch__have_x86_avx2() false
#endif
#endif
#include "wuffs-av2.c"
#undef wuffs_base__cpu_arch__have_x86_avx2

#include "av2-play.h"
#include "hdr-video.h"
#include "moon-trace.h"
#include <stdlib.h>
#include <string.h>
#include "carrier.inc"
#define AV2_GROUP_PAYLOAD
#include "av2-independent.inc"
#undef AV2_GROUP_PAYLOAD
#ifdef WUFFS_VIEWER_AV2_PARALLEL
#define MOONSHOT_AV2_POST_TRACE(stage, count, capacity, active_mask) \
  MS_TRACE(AV2_POST, stage, count, capacity, active_mask)
#include "av2-parallel.h"
#endif

typedef enum vp9_video_result av2_result;
#define FAIL(result, why) do { *detail = (why); return (result); } while (0)
#define UNSUPPORTED(why) FAIL(VP9_VIDEO_UNSUPPORTED, why)
#define INVALID(why) FAIL(VP9_VIDEO_ERROR, why)
#define CHECK(status) do { wuffs_base__status st_ = (status); \
  if (st_.repr) return av2_status(st_, detail); } while (0)
#define INIT(name, ptr) CHECK(wuffs_av2__##name##__initialize((ptr), sizeof *(ptr), WUFFS_VERSION, 0))

static av2_result av2_status(wuffs_base__status st, const char** detail) {
  *detail = st.repr;
  if (st.repr == wuffs_av2__error__unsupported_av2_feature ||
      st.repr == wuffs_av2__error__unsupported_av2_sample_description ||
      st.repr == wuffs_av2__error__av2_limit_exceeded) return VP9_VIDEO_UNSUPPORTED;
  return VP9_VIDEO_ERROR;
}

static av2_result av2_init(wuffs_av2__decoder* d, const struct av2_carrier* ix, const char** detail) {
  memset(d, 0, sizeof *d);
  INIT(output_frame, &d->private_data.f_out);
  INIT(output_order, &d->private_data.f_order);
  INIT(inter_filter, &d->private_data.f_mc);
  INIT(filt_loop_filter, &d->private_data.f_loopf);
#ifdef WUFFS_VIEWER_AV2_PARALLEL
  INIT(lr_filter, &d->private_data.f_lr[0]);
#else
  INIT(lr_filter, &d->private_data.f_lr);
#endif
  wuffs_av2__decoder__set_strict_obu_order(d, true);
  wuffs_av2__decoder__ignore_obu_extensions(d);
  if (ix->layered) {
    // XLayers have independent reference state. MLayers within the
    // chosen context can share references, so filter only at output.
    CHECK(wuffs_av2__decoder__select_xlayer(d, ix->xlayer));
    CHECK(wuffs_av2__decoder__select_operating_point(d, ix->point.global_set,
          ix->point.global_index, ix->point.local_set, ix->point.local_index));
    CHECK(wuffs_av2__decoder__select_layer_output(d, 1u << ix->mlayer, false));
  }
  return VP9_VIDEO_COMPLETE;
}

static bool av2_allowed(vp9_play_continue live, void* context) {
  return !live || live(context);
}

bool av2_play_describe(const struct av2_carrier* ix, char* text, size_t capacity) {
  if (!ix || !text || !capacity) return false;
  const char* name = !ix->assumed_rate ? "AV2" :
                     (ix->kind == AV2_IVF ? "AV2 (IVF cadence inferred)" :
                                            "AV2 (30 fps assumed)");
  int n;
  if (ix->layered) {
    const char* type = ix->view_type == 1 ? " center" : ix->view_type == 2 ? " left" :
                       ix->view_type == 3 ? " right" : "";
    char id[16] = {0};
    if (ix->view_type == 4) snprintf(id, sizeof id, " ID %u", ix->view_id);
    n = snprintf(text, capacity, "%s %u/%u X%u M%u%s%s", name, ix->view, ix->views,
                 ix->xlayer, ix->mlayer, type, id);
  } else n = snprintf(text, capacity, "%s", name);
  return n > 0 && (size_t)n < capacity;
}

bool av2_play_at(const struct av2_carrier* ix, int64_t pts, uint64_t* frame) {
  if (!ix || !ix->count || !frame) return false;
  uint32_t first = 0, last = ix->count;
  while (first < last) {
    uint32_t mid = first + (last - first) / 2;
    if (ix->rows[mid].pts <= pts) first = mid + 1;
    else last = mid;
  }
  *frame = first ? first - 1 : 0;
  return true;
}

bool av2_play_interval(const struct av2_carrier* ix, uint64_t frame, int64_t* pts, int64_t* end) {
  if (!ix || frame >= ix->count || !pts || !end) return false;
  *pts = ix->rows[frame].pts;
  *end = ix->rows[frame].limit;
  return true;
}

bool av2_play_timing(const struct av2_carrier* ix, struct vp9_video_timing* timing) {
  if (!ix || !ix->count || !timing) return false;
  *timing = (struct vp9_video_timing){ix->count, ix->rows[0].pts, ix->rows[ix->count - 1].limit};
  return true;
}

bool av2_play_key(const struct av2_carrier* ix, uint64_t frame, bool next, uint64_t* key) {
  if (!ix || frame >= ix->count || !key) return false;
  if (!next) {
    if (!frame) return false;
    *key = ix->rows[frame - 1].anchor;
    return true;
  }
  // The anchors are monotone in presentation order. The first changed
  // anchor is exactly the next verified point even for very long GOPs.
  uint32_t first = (uint32_t)frame + 1, last = ix->count;
  while (first < last) {
    uint32_t mid = first + (last - first) / 2;
    if (ix->rows[mid].anchor <= frame) first = mid + 1;
    else last = mid;
  }
  if (first == ix->count) return false;
  *key = first;
  return true;
}

bool av2_play_restart(const struct av2_carrier* ix, int64_t pts, uint64_t* offset) {
  uint64_t frame;
  if (!offset || !av2_play_at(ix, pts, &frame)) return false;
  *offset = ix->rows[ix->rows[frame].anchor].pos;
  return true;
}

static av2_result av2_validate(const struct av2_carrier* ix, vp9_play_continue live,
                               void* context, const char** detail) {
  if (!ix || !ix->count || !ix->rows || !ix->display_ordinal || !ix->rows[0].sync)
    UNSUPPORTED("AV2 needs a complete timeline with an initial restart.");
  if ((ix->max_width && ix->max_height && !vp9_play_valid_dimensions(ix->max_width, ix->max_height)) ||
      (ix->width && ix->height && !vp9_play_valid_dimensions(ix->width, ix->height)))
    UNSUPPORTED("AV2 exceeds the viewer's picture limit.");
  uint32_t reset = 0;
  for (uint32_t i = 0; i < ix->count; i++) {
    if (!(i & 4095) && !av2_allowed(live, context)) INVALID("AV2 request superseded.");
    const struct av2_event* row = &ix->rows[i];
    if (row->sync) reset = i;
    if (row->decode_ordinal >= ix->units ||
        (ix->count == ix->units && ix->display_ordinal[row->decode_ordinal] != i) ||
        row->anchor != reset || row->decode_ordinal < ix->rows[reset].decode_ordinal ||
        row->pts >= row->limit || (i && ix->rows[i - 1].pts > row->pts))
      INVALID("Inconsistent AV2 sample timeline.");
    if (row->sync && ix->display_ordinal[row->decode_ordinal] != row->decode_ordinal)
      UNSUPPORTED("AV2 leading pictures at a restart are not yet supported.");
  }
  return VP9_VIDEO_COMPLETE;
}

av2_result av2_play_index(FILE* file, struct av2_selection selected,
    struct av2_carrier** out, vp9_play_continue live, void* context, const char** detail) {
  return av2_play_index_point(file, selected, NULL, out, live, context, detail);
}

av2_result av2_play_index_point(FILE* file, struct av2_selection selected,
    const struct av2_point* point, struct av2_carrier** out, vp9_play_continue live,
    void* context, const char** detail) {
  *out = NULL;
  if (!av2_allowed(live, context)) INVALID("AV2 request superseded.");
  struct av2_carrier* ix = NULL;
  av2_result r = ac_open_view(file, selected.kind, selected.track, selected.view, point,
                              &ix, live, context, detail);
  if (r == VP9_VIDEO_COMPLETE) r = av2_validate(ix, live, context, detail);
  if (r == VP9_VIDEO_COMPLETE) {
    MS_TRACE(AV2_INDEX, selected.kind, ix->count, ix->packet_bytes, ix->reordered);
    *out = ix;
  } else {
    av2_carrier_free(ix);
  }
  return r;
}

// The decoder never lends reference storage to the queue. Its output
// workspace is independent and can grow without moving any reference.
// Cap one job even on a nominally small clip with a huge declared maximum.
enum {
  AV2_REVERSE_LIMIT = 64,
  AV2_REVERSE_BYTES = 96 * 1024 * 1024,
  AV2_OUTPUT_BYTES = 6 * AV1_PLAY_PIXEL_LIMIT,
};
#define AV2_JOB_BYTES (UINT64_C(3) << 30)

struct av2_saved {
  struct vp9_play_frame frame;
  uint8_t* copy;
};
struct av2_reverse {
  struct av2_saved slots[AV2_REVERSE_LIMIT];
  uint32_t first, n;
  size_t used;
  // A file stamp plus the selected track and byte position distinguish
  // changes even if the caller switches indexes without clearing its cache.
  struct video_file_stamp stamp;
  uint64_t track, offset;
  uint32_t view;
  struct av2_point point;
  enum av2_carrier_kind kind;
};

static void av2_pop_front(struct av2_reverse* g) {
  struct av2_saved* head = &g->slots[g->first];
  g->used -= head->frame.bytes;
  free(head->copy);
  head->copy = NULL;
  g->first = (g->first + 1) % AV2_REVERSE_LIMIT;
  g->n--;
}

void av2_play_clear(struct av2_reverse** cache) {
  if (!cache || !*cache) return;
  while ((*cache)->n) av2_pop_front(*cache);
  free(*cache);
  *cache = NULL;
}

static struct av2_saved* av2_back(struct av2_reverse* g) {
  return g->n ? &g->slots[(g->first + g->n - 1) % AV2_REVERSE_LIMIT] : NULL;
}

static bool av2_save(struct av2_reverse* g, const struct vp9_play_frame* f) {
  if (!f->bytes || f->bytes > AV2_OUTPUT_BYTES) return false;
  // Permit a single large frame when one native picture exceeds the cap.
  // Never retain an additional picture in that case.
  while (g->n && (g->n == AV2_REVERSE_LIMIT || g->used + f->bytes > AV2_REVERSE_BYTES))
    av2_pop_front(g);
  struct av2_saved* slot = &g->slots[(g->first + g->n) % AV2_REVERSE_LIMIT];
  slot->copy = malloc(f->bytes);
  if (!slot->copy) return false;
  memcpy(slot->copy, f->i420, f->bytes);
  slot->frame = *f;
  slot->frame.i420 = slot->copy;
  g->used += f->bytes;
  g->n++;
  return true;
}

struct av2_job {
  wuffs_av2__decoder d;
  wuffs_base__slice_u8 store, work, pixels;
  struct av2_carrier_reader* reader;
  const struct av2_carrier* ix;
  struct av2_reverse* saved;
  vp9_play_continue live;
  vp9_play_display display;
  void* context;
  uint32_t target;
  uint32_t group_end, group_budget;  // Zero for ordinary sequential decode.
  enum av2_direction direction;
#ifdef WUFFS_VIEWER_AV2_PARALLEL
  struct av2_parallel* pool;
#endif
};

static bool av2_live(const struct av2_job* job) {
  return av2_allowed(job->live, job->context);
}

static bool av2_reserve(wuffs_base__slice_u8* dst, size_t bytes) {
  if (!bytes) return false;
  if (dst->len >= bytes) return true;
  uint8_t* data = realloc(dst->ptr, bytes);
  if (!data) return false;
  dst->ptr = data;
  dst->len = bytes;
  return true;
}

static av2_result av2_buffers(struct av2_job* job, uint64_t store, uint64_t work,
                               const char** detail) {
  if (!store || !work) UNSUPPORTED("AV2 restart lacks a usable sequence header.");
  if (store > AV2_JOB_BYTES || work > AV2_JOB_BYTES - store)
    UNSUPPORTED("AV2 decoder working set exceeds the viewer limit.");
  if (!av2_live(job)) INVALID("AV2 request superseded.");
  if (job->group_end && store + work > job->group_budget)
    UNSUPPORTED("AV2 group working set needs sequential decode.");
  if (!av2_reserve(&job->store, (size_t)store) || !av2_reserve(&job->work, (size_t)work))
    INVALID("Cannot allocate the AV2 frame store or work buffer.");
  MS_TRACE(AV2_LAYOUT, store, work, job->target, job->direction);
  return VP9_VIDEO_COMPLETE;
}

static av2_result av2_begin(struct av2_job* job, wuffs_base__slice_u8 src, const char** detail) {
  wuffs_av2__decoder* d = &job->d;
  av2_result result = av2_init(d, job->ix, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  const struct av2_carrier_reader* reader = job->reader;
  uint32_t id = reader->route.private_impl.f_active;
  if (id >= 16 || !reader->restart || !reader->header_end[id])
    UNSUPPORTED("AV2 restart requires earlier sequence metadata.");
  CHECK(wuffs_av2__decoder__inspect_layout(d, src, reader->header_end[id]));
  uint64_t store = d->private_data.f_drv.private_impl.f_peak_store;
  uint64_t work = d->private_data.f_drv.private_impl.f_peak_work;
  result = av2_buffers(job, store, work, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  result = av2_init(d, job->ix, detail);
  if (result != VP9_VIDEO_COMPLETE) return result;
  if (reader->open_entry) CHECK(wuffs_av2__decoder__start_random_access(d));
  return VP9_VIDEO_COMPLETE;
}

// Read metadata from the pending output. A later coded picture can change
// the active metadata before an earlier picture reaches the presentation queue.
static av2_result av2_metadata(struct av2_job* job, uint32_t ordinal,
                               struct vp9_play_frame* f, uint32_t* num, uint32_t* den,
                               const char** detail) {
  wuffs_av2__decoder* d = &job->d;
  const struct av2_carrier* ix = job->ix;
  uint32_t layer = wuffs_av2__decoder__next_layer_tag(d);
  uint32_t colour = wuffs_av2__decoder__next_layer_colour(d);
  if ((layer & ~0x300u) != (ix->xlayer | (ix->mlayer << 5)) || colour > 0x01FFFFFFu)
    UNSUPPORTED("AV2 output is not the selected texture.");
  if (ix->kind == AV2_ISO) {
    uint32_t ci[4];
    if (wuffs_av2__decoder__next_layer_colour_conflict(d) ||
        !av2_carrier_colour(ix, ordinal, colour, layer, ci))
      INVALID("AV2 output colour disagrees with the ISO sample description.");
    f->primaries = ci[0];
    f->transfer = ci[1];
    f->matrix = ci[2];
    f->color_range = ci[3];
    // The converter currently models BT.709 and BT.2020 primaries, SDR
    // video, PQ and HLG. Never label an unmodelled gamut or transfer as 709.
    if (f->primaries != 1 && f->primaries != 2 && f->primaries != 9)
      UNSUPPORTED("Unsupported AV2 colour primaries.");
    switch (f->transfer) {
      case 1: case 2: case 6: case 14: case 15: case 16: case 18: break;
      default: UNSUPPORTED("Unsupported AV2 transfer characteristics.");
    }
  } else {
    f->primaries = hdr_effective_code(HDR_CODE_PRIMARIES, colour & 255, ix->primaries);
    f->transfer = hdr_effective_code(HDR_CODE_TRANSFER, (colour >> 8) & 255, ix->transfer);
    f->matrix = hdr_effective_code(HDR_CODE_MATRIX, (colour >> 16) & 255, ix->matrix);
    f->color_range = wuffs_av2__decoder__next_layer_colour_present(d) ?
                         (colour >> 24) : ix->full_range;
  }
  if (f->color_range > 1) UNSUPPORTED("Unsupported AV2 sample range.");
  *num = wuffs_av2__decoder__next_layer_sar_width(d);
  *den = wuffs_av2__decoder__next_layer_sar_height(d);
  if (!av2_carrier_aspect(ix, ordinal, num, den))
    INVALID("AV2 output aspect disagrees with the sample description.");
  return VP9_VIDEO_COMPLETE;
}

// Resolve visible geometry and colour at output. A show-existing event
// can refer to an older cell. Its crop and bit depth belong to that cell.
static av2_result av2_frame(struct av2_job* job, uint32_t ordinal, uint32_t num, uint32_t den,
                            struct vp9_play_frame* f, const char** detail) {
  wuffs_av2__decoder* d = &job->d;
  const struct av2_carrier* ix = job->ix;
  const uint32_t slot = wuffs_av2__frame_store__next_picture_slot(&d->private_data.f_fs);
  if (slot > 16) INVALID("Invalid AV2 output slot.");
  const wuffs_av2__frame_header* fh = &d->private_data.f_fh;
  f->width = slot == 16 ? fh->private_impl.f_crop_width : fh->private_impl.f_ref_crop_width[slot];
  f->height = slot == 16 ? fh->private_impl.f_crop_height : fh->private_impl.f_ref_crop_height[slot];
  f->depth = slot == 16 ? d->private_data.f_seq.private_impl.f_bit_depth :
                           fh->private_impl.f_ref_bit_depth[slot];
  if (!vp9_play_valid_dimensions(f->width, f->height))
    UNSUPPORTED("AV2 picture exceeds the viewer's dimensions.");
  f->codec = VP9_PLAY_CODEC_AV2;
  f->index = ordinal;
  f->timestamp_ns = ix->rows[ordinal].pts;
  f->stride = f->width;
  f->storage_height = f->height;

  CHECK(wuffs_av2__decoder__prepare_output(d));
  const wuffs_av2__output_frame* out = &d->private_data.f_out;
  uint64_t need = wuffs_av2__output_frame__workspace_len(out);
  uint64_t bytes = wuffs_av2__output_frame__output_len(out);
  f->layout = wuffs_av2__output_frame__host_layout(out);
  if ((f->depth != 8 && f->depth != 10) || f->layout > 2 || !bytes || bytes > need ||
      need > AV2_OUTPUT_BYTES) UNSUPPORTED("AV2 picture exceeds the supported layout.");
  f->bytes = (size_t)bytes;

  if (num && den && num != den) {
    uint64_t width = ((uint64_t)f->width * num + den / 2) / den;
    if (!width || width > UINT32_MAX) UNSUPPORTED("Unsupported AV2 sample aspect ratio.");
    f->render_width = (uint32_t)width;
    f->render_height = f->height;
  }
  switch (f->matrix) {
    case 0:
      if (f->layout != 2 || !f->color_range) UNSUPPORTED("AV2 identity needs full-range 4:4:4.");
      f->color_space = 7;
      break;
    case 1: f->color_space = 2; break;
    case 2: f->color_space = f->height >= 720 ? 2 : 1; break;
    case 4: f->color_space = 8; break;
    case 5: case 6: f->color_space = 1; break;
    case 7: f->color_space = 4; break;
    case 8: f->color_space = 9; break;
    case 9: f->color_space = 5; break;
    case 12:
      if (f->primaries != 1 && f->primaries != 9) UNSUPPORTED("Unknown AV2 derived primaries.");
      f->color_space = 10;
      break;
    default: UNSUPPORTED("Unsupported AV2 display matrix.");
  }
  if (job->group_end && job->store.len + job->work.len + need > job->group_budget)
    UNSUPPORTED("AV2 group output needs sequential decode.");
  if (!av2_reserve(&job->pixels, (size_t)need)) INVALID("Cannot allocate the AV2 output workspace.");
  CHECK(wuffs_av2__decoder__write_output(d, job->store, job->pixels));
  f->i420 = job->pixels.ptr;
  return VP9_VIDEO_COMPLETE;
}

static av2_result av2_emit(struct av2_job* job, uint32_t ordinal, const char** detail) {
  // The decoder has already reconstructed, filtered and committed the
  // reference. Crop, display grain and CPU packing only affect the sink.
  // Preroll preceding a forward request has no sink. For reverse keep just
  // the bounded suffix nearest to the request.
  bool save = job->saved && ordinal <= job->target && job->target - ordinal < AV2_REVERSE_LIMIT;
  struct vp9_play_frame f = {0};
  uint32_t num, den;
  // Check descriptions encountered during preroll, even for discarded pictures.
  av2_result r = av2_metadata(job, ordinal, &f, &num, &den, detail);
  if (r != VP9_VIDEO_COMPLETE) return r;
  if (!save && ordinal < job->target) {
    CHECK(wuffs_av2__frame_store__consume_output(&job->d.private_data.f_fs));
    return VP9_VIDEO_COMPLETE;
  }
  r = av2_frame(job, ordinal, num, den, &f, detail);
  if (r != VP9_VIDEO_COMPLETE) return r;
  if (!av2_live(job)) INVALID("AV2 request superseded.");
  MS_TRACE(AV2_OUTPUT, ordinal, f.timestamp_ns, f.bytes, job->target);
  if (save && !av2_save(job->saved, &f)) INVALID("Cannot reserve AV2 reverse pictures.");
  if (job->direction != AV2_REVERSE && ordinal >= job->target && !job->display(job->context, &f))
    INVALID("AV2 presentation stopped.");
  return VP9_VIDEO_COMPLETE;
}

static wuffs_base__status av2_step(struct av2_job* job, wuffs_base__slice_u8 src, bool last) {
#ifdef WUFFS_VIEWER_AV2_PARALLEL
  return av2_parallel_step(job->pool, &job->d, src, job->store, job->work, last,
                           job->live, job->context);
#else
  return wuffs_av2__decoder__feed_step(&job->d, src, job->store, job->work, last);
#endif
}

// Packets are never concatenated. Keep the current packet immutable until
// the decoder has consumed all OBUs and drained the previous output batch.
// Each selected event owns one visible position. Arrival and presentation
// may differ. AV2 §6.17.2 explicitly permits non-linear order hints.
static av2_result av2_decode(FILE* file, struct av2_job* job, const char** detail) {
  const struct av2_carrier* ix = job->ix;
  uint32_t ordinal = ix->rows[job->target].anchor;
  const uint32_t first = ix->rows[ordinal].decode_ordinal;
  wuffs_av2__decoder* d = &job->d;
  if (!av2_live(job)) INVALID("AV2 request superseded.");
  av2_result r = av2_carrier_begin(file, ix, first, &job->reader, detail);
  if (r != VP9_VIDEO_COMPLETE) return r;
  MS_TRACE(AV2_RESTART, first, job->target, ix->rows[ordinal].pos, job->direction);
  for (uint32_t input = first; input < ix->units; input++) {
    if (!av2_live(job)) INVALID("AV2 request superseded.");
    const uint8_t* bytes = NULL;
    size_t size = 0;
    r = av2_carrier_read(job->reader, input, &bytes, &size, job->live, job->context, detail);
    if (!av2_live(job)) INVALID("AV2 request superseded.");
    if (r != VP9_VIDEO_COMPLETE) return r;
    if (!bytes || !size || size > ix->packet_bytes) INVALID("Invalid AV2 packet size.");
    MS_TRACE(AV2_PACKET, input, size, ordinal, ix->display_ordinal[input]);
    wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)bytes, size);
    if (job->group_end &&
        !video_av2_group_unit(ix, bytes, size, input == first))
      UNSUPPORTED("AV2 unit needs sequential decode.");
    if (input == first) {
      r = av2_begin(job, src, detail);
      if (r != VP9_VIDEO_COMPLETE) return r;
    }
    const bool last = input + 1 == ix->units;
    for (;;) {
      if (!av2_live(job)) INVALID("AV2 request superseded.");
      wuffs_base__status st = av2_step(job, src, last);
      if (!av2_live(job)) INVALID("AV2 request superseded.");
      if (!last && st.repr == wuffs_av2__note__end_of_av2_packet) {
        // Never tell the decoder that an intermediate group is EOF.
        // A picture still waiting for a later flush needs serial replay.
        if (job->group_end && input + 1 == job->group_end) {
          if (ordinal != job->group_end || !video_av2_group_drained(d) ||
              !av2_carrier_same_file(file, ix))
            INVALID("AV2 group left unverified state.");
          return VP9_VIDEO_COMPLETE;
        }
        break;
      }
      if (last && st.repr == wuffs_av2__note__end_of_av2_obus) {
        if (ordinal != ix->count || d->private_data.f_fs.private_impl.f_pending_output ||
            d->private_data.f_drv.private_impl.f_frame_open)
          INVALID("AV2 output count disagrees with the verified timeline.");
        if (!av2_carrier_same_file(file, ix)) INVALID("AV2 source changed while reading.");
        return VP9_VIDEO_COMPLETE;
      }
      if (st.repr) {
        if (st.repr != wuffs_av2__note__av2_expand_buffers) return av2_status(st, detail);
        uint64_t store = d->private_data.f_drv.private_impl.f_stream_store_len;
        uint64_t work = d->private_data.f_drv.private_impl.f_stream_work_len;
        if (store < job->store.len || work < job->work.len ||
            (store == job->store.len && work == job->work.len))
          INVALID("Invalid AV2 decoder growth request.");
        r = av2_buffers(job, store, work, detail);
        if (r != VP9_VIDEO_COMPLETE) return r;
        continue;
      }
      while (d->private_data.f_fs.private_impl.f_pending_output) {
        if (job->group_end && ordinal >= job->group_end)
          INVALID("Unexpected AV2 group output.");
        if (ordinal > input || ordinal >= ix->count || ix->rows[ordinal].decode_ordinal > input)
          INVALID("AV2 output precedes its packet.");
        if (!av2_live(job)) INVALID("AV2 request superseded.");
        r = av2_emit(job, ordinal++, detail);
        if (r != VP9_VIDEO_COMPLETE) return r;
        if (job->direction == AV2_REVERSE && ordinal > job->target) return VP9_VIDEO_COMPLETE;
      }
    }
  }
  INVALID("AV2 stream ended without a final status.");
}

static av2_result av2_decode_from(FILE* file, struct av2_job* job, const char** detail) {
  av2_result r = av2_decode(file, job, detail);
  if (job->reader) av2_carrier_end(job->reader);
  job->reader = NULL;
  return r;
}

// The cache belongs to one worker. Match both the file and its selected
// track. Consumers can switch sources while processing ordered chapters.
static av2_result av2_fill(FILE* file, struct av2_job* job, struct av2_reverse** cache,
                           const char** detail) {
  av2_play_clear(cache);
  struct av2_reverse* g = calloc(1, sizeof *g);
  if (!g || !file_stamp(file, &g->stamp)) {
    free(g);
    INVALID("Cannot prepare the AV2 reverse cache.");
  }
  *cache = job->saved = g;
  g->kind = job->ix->kind;
  g->track = job->ix->track;
  g->view = job->ix->view;
  g->point = job->ix->point;
  g->offset = job->ix->rows[job->target].pos;
  return av2_decode_from(file, job, detail);
}

static av2_result av2_backwards(FILE* file, struct av2_job* job, struct av2_reverse** cache,
                                bool loop, const char** detail) {
  const struct av2_carrier* ix = job->ix;
  struct av2_reverse* g = *cache;
  if (g && (ix->track != g->track || ix->view != g->view ||
            ix->point.global_set != g->point.global_set ||
            ix->point.global_index != g->point.global_index ||
            ix->point.local_set != g->point.local_set ||
            ix->point.local_index != g->point.local_index ||
            ix->kind != g->kind || !same_file(file, &g->stamp)))
    av2_play_clear(cache);
  for (;;) {
    if (!av2_live(job)) INVALID("AV2 request superseded.");
    g = *cache;
    struct av2_saved* slot = g ? av2_back(g) : NULL;
    if (slot && slot->frame.index == (uint64_t)job->target + 1) {
      g->used -= slot->frame.bytes;
      free(slot->copy);
      slot->copy = NULL;
      g->n--;
      slot = av2_back(g);
    }
    if (!slot || slot->frame.index != job->target ||
        slot->frame.timestamp_ns != ix->rows[job->target].pts) {
      av2_result r = av2_fill(file, job, cache, detail);
      if (r != VP9_VIDEO_COMPLETE) return r;
      g = *cache;
      slot = av2_back(g);
      if (!slot || slot->frame.index != job->target) INVALID("Missing AV2 reverse target.");
    }
    if (!av2_live(job)) INVALID("AV2 request superseded.");
    if (!job->display(job->context, &slot->frame)) INVALID("AV2 presentation stopped.");
    g->used -= slot->frame.bytes;
    free(slot->copy);
    slot->copy = NULL;
    g->n--;
    if (!job->target && !loop) {
      av2_play_clear(cache);
      return VP9_VIDEO_COMPLETE;
    }
    job->target = job->target ? job->target - 1 : ix->count - 1;
  }
}

static av2_result av2_run(FILE* file, unsigned threads, struct av2_selection selected,
    const struct av2_carrier* index, uint64_t first, enum av2_direction direction, bool loop,
    struct av2_reverse** cache, vp9_play_display display, vp9_play_continue live, void* context,
    const char** detail, uint32_t end, uint32_t budget) {
  if (!display || !file || (direction != AV2_FORWARD && (!cache || !index)))
    INVALID("AV2 playback needs a display sink and a valid request.");
  if (!av2_allowed(live, context)) INVALID("AV2 request superseded.");
  struct av2_carrier* local = NULL;
  if (!index) {
    av2_result r = av2_play_index(file, selected, &local, live, context, detail);
    if (r != VP9_VIDEO_COMPLETE) return r;
    index = local;
  }
  av2_result result = VP9_VIDEO_ERROR;
  struct av2_job* job = NULL;
  if (first >= index->count) *detail = "AV2 position is beyond the timeline.";
  else if (!av2_carrier_same_file(file, index)) *detail = "AV2 source changed since it was indexed.";
  else if (!(job = calloc(1, sizeof *job))) *detail = "Cannot allocate the AV2 decoder.";
  else {
    job->ix = index;
    job->target = (uint32_t)first;
    job->group_end = end;
    job->group_budget = budget;
    job->direction = direction;
    job->display = display;
    job->live = live;
    job->context = context;
#ifdef WUFFS_VIEWER_AV2_PARALLEL
    job->pool = av2_parallel_create(threads);
#else
    (void)threads;
#endif
    if (direction == AV2_FORWARD) result = av2_decode_from(file, job, detail);
    else if (direction == AV2_PRIME) result = av2_fill(file, job, cache, detail);
    else result = av2_backwards(file, job, cache, loop, detail);
#ifdef WUFFS_VIEWER_AV2_PARALLEL
    av2_parallel_destroy(job->pool);
#endif
    free(job->store.ptr);
    free(job->work.ptr);
    free(job->pixels.ptr);
    free(job);
  }
  av2_carrier_free(local);
  return result;
}

av2_result av2_play_run(FILE* file, unsigned threads, struct av2_selection selected,
    const struct av2_carrier* index, uint64_t first, enum av2_direction direction, bool loop,
    struct av2_reverse** cache, vp9_play_display display, vp9_play_continue live, void* context,
    const char** detail) {
  return av2_run(file, threads, selected, index, first, direction, loop, cache,
                 display, live, context, detail, 0, 0);
}

enum vp9_video_result av2_play_group(FILE* file, unsigned threads, const struct av2_carrier* index,
    uint32_t first, uint32_t end, uint32_t budget, vp9_play_display display, vp9_play_continue live,
    void* context, const char** detail) {
  if (!index || first >= end || end > index->count || !budget)
    INVALID("Invalid AV2 group request.");
  return av2_run(file, threads, (struct av2_selection){0}, index, first, AV2_FORWARD, false,
                 NULL, display, live, context, detail, end, budget);
}
