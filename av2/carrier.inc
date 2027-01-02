// Include after the Wuffs AV2 implementation. A reader borrows an
// immutable directory, never a shared FILE cursor or mutable parser.
#include "carrier.h"
#ifdef WUFFS_VIEWER_IVF
#include "../ivf/ivf.h"
#endif
#include "video-file.h"
#include "mp4_time.h"
#include "matroska_content.h"
#include <stdlib.h>
#include <string.h>

enum {
  AC_CAP = 1u << 21,                // 19 h at 30 Hz.
  AC_PACKET = VP9_PLAY_PACKET_LIMIT,
  AC_WINDOW = 65536,
  AC_CONFIG = 1u << 20,
  AC_CONFIG_TOTAL = 8u << 20,
  AC_DESC = 256,
};

struct ac_desc {
  wuffs_av2__entry metadata;
  uint8_t* config;
  size_t len;
  uint32_t sar_num, sar_den;
  bool in_band;
};

struct ac_slot {
  uint32_t size;
  uint16_t desc;
  bool shifted;  // Composition time differs from decode time.
};

struct ac_index {
  struct av2_carrier pub;
  struct video_file_stamp stamp;
  struct av2_event* events;
  struct av2_event* pictures;       // Present only for a sparse selection.
  struct ac_slot* samples;
  uint32_t* display;
  uint32_t capacity;
  uint32_t descriptions;
  uint32_t timing_layers;           // CI inheritance for the opening sequence.
  uint32_t initial_ticks;           // Contiguous regular ticks at raw entry.
  size_t max_input;
  struct ac_desc* desc;
  struct matroska_codec_track mkv;
  uint8_t* brand;
  size_t brand_len;
  wuffs_av2__carrier_timing first;
  bool have_first;
  bool open_entry;                 // Raw input starts on an OLK or RAS.
  // Exact sequence for the optional parallel path, bounded as in b10.
  uint8_t group_sequence[1024];
  size_t group_length;
};

struct av2_carrier_reader {
  const struct ac_index* index;
  struct ac_index* opening;         // Only the private, unpublished index.
  wuffs_av2__decoder* points;       // Optional index-only OPS state.
  wuffs_av2__sequence_route route;
  wuffs_av2__sequence_header headers[16];
  uint64_t header_end[16];
  FILE* file;
  struct matroska_frame_decoder frame;
  wuffs_av2__transport transport;
  wuffs_av2__carrier_timing timing;
  uint8_t* input;
  uint8_t* packet;
  uint32_t next;
  uint64_t position;
  uint32_t max_width, max_height;
  bool failed;
  bool selected;
  bool restart;
  bool open_entry;
  bool discard_leading;
};

typedef enum vp9_video_result ac_status;
static bool ac_live(vp9_play_continue live, void* context) {
  return !live || live(context);
}
static ac_status ac_fail(const char** detail, const char* text) {
  *detail = text;
  return VP9_VIDEO_ERROR;
}
static ac_status ac_limit(const char** detail, const char* text) {
  *detail = text;
  return VP9_VIDEO_UNSUPPORTED;
}
static ac_status ac_syntax(const char** detail, wuffs_base__status st) {
  if (!st.repr) return VP9_VIDEO_COMPLETE;
  *detail = st.repr;
  if (st.repr == wuffs_av2__error__unsupported_av2_feature ||
      st.repr == wuffs_av2__error__unsupported_av2_sample_description ||
      st.repr == wuffs_av2__error__av2_limit_exceeded) return VP9_VIDEO_UNSUPPORTED;
  return VP9_VIDEO_ERROR;
}
#define AC_PARSE(expr) do { wuffs_base__status ac_st_ = (expr); \
  if (ac_st_.repr) return ac_syntax(detail, ac_st_); } while (0)
#define AC_INIT(tag, obj) AC_PARSE(wuffs_av2__##tag##__initialize((obj), sizeof *(obj), WUFFS_VERSION, 0))
#define AC_U8(ptr, n) wuffs_base__make_slice_u8((uint8_t*)(ptr), (size_t)(n))
#define AC_POLL() do { if (!ac_live(live, context)) return ac_fail(detail, "AV2 request superseded."); } while (0)

static bool ac_seek(FILE* fp, uint64_t pos) {
  if (pos > INT64_MAX) return false;
#ifdef _WIN32
  return !_fseeki64(fp, (int64_t)pos, SEEK_SET);
#else
  return !fseeko(fp, (off_t)pos, SEEK_SET);
#endif
}

bool av2_carrier_same_file(FILE* file, const struct av2_carrier* index) {
  return index && same_file(file, &((const struct ac_index*)index)->stamp);
}

void av2_carrier_free(struct av2_carrier* index) {
  struct ac_index* ix = (struct ac_index*)index;
  if (!ix) return;
  free(ix->events);
  free(ix->pictures);
  free(ix->samples);
  free(ix->display);
  for (uint32_t j = 0; j < ix->descriptions; j++) free(ix->desc[j].config);
  free(ix->desc);
  free(ix->brand);
  matroska_codec_track_free(&ix->mkv);
  free(ix);
}

static ac_status ac_add(struct ac_index* ix, uint64_t pos, uint64_t size,
                        int64_t pts, int64_t end, bool sync, uint16_t desc,
                        bool shifted, const char** detail) {
  uint32_t n = ix->pub.count;
  if (n >= AC_CAP) return ac_limit(detail, "AV2 sample directory limit.");
  if (!size || pos > ix->stamp.size || size > ix->stamp.size - pos)
    return ac_fail(detail, "AV2 sample outside file.");
  size_t extra = ix->pub.kind == AV2_ISO ? ix->desc[desc].len : 0;
  if (size > AC_PACKET || extra > AC_PACKET - size)
    return ac_limit(detail, "AV2 temporal unit exceeds the packet budget.");
  if (n == ix->capacity) {
    uint32_t cap = n ? n * 2 : 128;
    struct av2_event* rows = realloc(ix->events, cap * sizeof *rows);
    if (!rows) return ac_fail(detail, "Cannot allocate AV2 event directory.");
    ix->events = rows;
    struct ac_slot* slots = realloc(ix->samples, cap * sizeof *slots);
    if (!slots) return ac_fail(detail, "Cannot allocate AV2 packet directory.");
    ix->samples = slots;
    ix->capacity = cap;
  }
  if (n && ix->events[n-1].pts >= pts) ix->pub.reordered = true;
  if (size > ix->max_input) ix->max_input = (size_t)size;
  if (size + extra > ix->pub.packet_bytes) ix->pub.packet_bytes = (size_t)size + extra;
  ix->events[n] = (struct av2_event){.pos=pos,.pts=pts,.limit=end,.decode_ordinal=n,.sync=sync};
  ix->samples[n] = (struct ac_slot){(uint32_t)size,desc,shifted};
  ix->pub.count++;
  return VP9_VIDEO_COMPLETE;
}

// Keep the normal increasing-PTS path linear and allocation-free beyond
// the directories themselves. The cancellation checks also bound the
// work between liveness edges on deliberately shuffled inputs.
static ac_status ac_order(struct ac_index* ix, vp9_play_continue live, void* context,
                          const char** detail) {
  uint32_t n = ix->pub.count;
  if (!n) return ac_fail(detail, "No AV2 temporal units.");
  if (!ix->events[0].sync) return ac_limit(detail, "AV2 requires an initial access point.");
  uint32_t* display = malloc(n * sizeof *display);
  if (!display) return ac_fail(detail, "Cannot allocate AV2 times.");
  ix->display = display;
  if (ix->pub.reordered) {
    struct av2_event* tmp = malloc(n * sizeof *tmp);
    if (!tmp) return ac_fail(detail, "Cannot sort AV2 times.");
    for (uint32_t span = 1; span < n; span *= 2) {
      struct av2_event* rows = ix->events;
      for (uint32_t a = 0; a < n; a += 2 * span) {
        uint32_t middle = a + span < n ? a + span : n;
        uint32_t end = middle + span < n ? middle + span : n;
        uint32_t i = a, j = middle;
        for (uint32_t k = a; k < end; k++) {
          if (!(k & 1023) && !ac_live(live, context)) {
            free(tmp);
            return ac_fail(detail, "AV2 request superseded.");
          }
          tmp[k] = (i < middle && (j >= end || rows[i].pts <= rows[j].pts)) ?
                   rows[i++] : rows[j++];
        }
      }
      ix->events = tmp;
      tmp = rows;
    }
    free(tmp);
  }
  uint32_t anchor = 0, highest = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (!(i & 1023)) AC_POLL();
    struct av2_event* row = &ix->events[i];
    uint32_t d = row->decode_ordinal;
    if (row->sync) {
      if (i != d || (i && highest >= i)) return ac_limit(detail, "AV2 time crosses a reset.");
      anchor = i;
    }
    if (d < anchor) return ac_limit(detail, "AV2 leading pictures require earlier access.");
    if (d > highest) highest = d;
    row->anchor = anchor;
    display[d] = i;
    if (i + 1 < n) row->limit = ix->events[i + 1].pts;
    else if (row->limit <= row->pts && i) {
      int64_t prev = ix->events[i-1].pts;
      if (prev < 0 && row->pts > INT64_MAX + prev) return ac_fail(detail, "AV2 PTS overflow.");
      int64_t step = row->pts - prev;
      if (step > 0 && row->pts <= INT64_MAX - step) row->limit = row->pts + step;
    }
    if (row->limit <= row->pts ||
        (ix->events[0].pts < 0 && row->limit > INT64_MAX + ix->events[0].pts))
      return ac_limit(detail, "AV2 requires distinct, representable display times.");
  }
  ix->pub.rows = ix->events;
  ix->pub.display_ordinal = ix->display;
  return VP9_VIDEO_COMPLETE;
}

// The raw scanner uses one bounded lookahead and seeks across large
// payloads. Limit, header and length facts come from Wuffs.
struct ac_window {
  wuffs_av2__decoder* metadata;
  FILE* file;
  uint64_t start, size;
  size_t used;
  uint8_t bytes[AC_WINDOW];
};
static wuffs_base__slice_u8 ac_peek(struct ac_window* w, uint64_t pos, size_t n) {
  if (pos >= w->size) return AC_U8(NULL, 0);
  if (n > w->size - pos) n = (size_t)(w->size - pos);
  if (pos < w->start || pos - w->start > w->used || n > w->used - (pos - w->start)) {
    size_t take = w->size - pos > AC_WINDOW ? AC_WINDOW : (size_t)(w->size - pos);
    if (!ac_seek(w->file, pos) || fread(w->bytes, 1, take, w->file) != take)
      return AC_U8(NULL, 0);
    w->start = pos;
    w->used = take;
  }
  return AC_U8(w->bytes + (size_t)(pos - w->start), n);
}

// A closed key alone does not reproduce persistent header state. Keep
// the sequence only for the restricted single-layer group profile.
static wuffs_base__slice_u8 ac_group_header(wuffs_base__slice_u8 src) {
  wuffs_av2__transport t;
  if (wuffs_av2__transport__initialize(&t,sizeof t,WUFFS_VERSION,0).repr ||
      wuffs_av2__transport__next(&t,src,0).repr || t.private_impl.f_kind != 2 ||
      wuffs_av2__transport__next(&t,src,t.private_impl.f_end).repr ||
      t.private_impl.f_kind != 1 || t.private_impl.f_end > src.len ||
      t.private_impl.f_payload >= t.private_impl.f_end) return AC_U8(NULL,0);
  return AC_U8(src.ptr + t.private_impl.f_payload,t.private_impl.f_end - t.private_impl.f_payload);
}

static void ac_group_setup(struct ac_index* ix, wuffs_base__slice_u8 first) {
  wuffs_av2__transport t;
  wuffs_av2__sequence_header seq = {0};
  if (wuffs_av2__transport__initialize(&t,sizeof t,WUFFS_VERSION,0).repr ||
      !wuffs_av2__transport__group_unit(&t,first,true)) return;
  wuffs_base__slice_u8 header = ac_group_header(first);
  if (!header.len || header.len > sizeof ix->group_sequence ||
      wuffs_av2__sequence_header__parse(&seq,header).repr || !seq.private_impl.f_valid ||
      seq.private_impl.f_seq_max_mlayer_cnt != 1 || seq.private_impl.f_seq_lcr_id) return;
  memcpy(ix->group_sequence,header.ptr,header.len);
  ix->group_length = header.len;
}

static bool ac_raw_start(FILE* file, uint64_t base, wuffs_base__slice_u8 packet, uint64_t remaining) {
  wuffs_av2__transport t;
  if (remaining > AC_PACKET) remaining = AC_PACKET;
  if (packet.len > remaining) packet.len = (size_t)remaining;
  if (wuffs_av2__transport__initialize(&t,sizeof t,WUFFS_VERSION,0).repr ||
      wuffs_av2__transport__prefix(&t,packet,remaining).repr || t.private_impl.f_kind != 2)
    return false;
  uint64_t end = t.private_impl.f_end;
  if (end >= packet.len || wuffs_av2__transport__next(&t,packet,0).repr) return false;
  // Only extend the initial probe after a delimiter and a recognized prefix.
  // Skip by validated extent, never beyond the first record or TU budget.
  // Even dense chains of tiny padding OBUs get at most 4 KiB of extra reads.
  uint8_t more[256];
  unsigned refills = 16;
  uint32_t layer = 31;
  for (;;) {
    if (end >= remaining) return false;
    base += end;
    remaining -= end;
    if (end >= packet.len) packet.len = 0;
    else packet = AC_U8(packet.ptr + end,packet.len - end);
    if (packet.len < 11 && packet.len < remaining && t.private_impl.f_kind != 2) {
      size_t take = remaining < sizeof more ? (size_t)remaining : sizeof more;
      if (!refills || !ac_seek(file,base) || fread(more,1,take,file) != take) return false;
      refills--;
      packet = AC_U8(more,take);
    }
    if (wuffs_av2__transport__prefix(&t,packet,remaining).repr) return false;
    // Section 7.3.6. Local padding starts a coded extended layer unit.
    // Its following padding and configuration must name that same layer.
    if (layer != 31 && layer != t.private_impl.f_xlayer) return false;
    if (t.private_impl.f_kind == 1 || t.private_impl.f_kind == 16 ||
        t.private_impl.f_kind == 17 || t.private_impl.f_kind == 18 ||
        t.private_impl.f_kind == 20) return true;
    if (!wuffs_av2__transport__leading_prefix(&t,packet)) return false;
    layer = t.private_impl.f_xlayer;
    end = t.private_impl.f_end;
  }
}

// §7.3.6. A layer's coded non-output pictures must be followed by one
// output in the same TU. Enumerate coded textures, not layer capacity,
// auxiliary data or all possible combinations of layer identifiers.
static ac_status ac_views(struct ac_index* ix, wuffs_base__slice_u8 packet, uint32_t known,
                          vp9_play_continue live, void* context, const char** detail) {
  wuffs_av2__transport t;
  AC_INIT(transport,&t);
  if (!known && ix->pub.view == 1 && wuffs_av2__transport__group_unit(&t,packet,true)) {
    ix->pub.views = 1;
    ix->pub.primary = true;
    return VP9_VIDEO_COMPLETE;
  }
  wuffs_av2__decoder* d = calloc(1,sizeof *d);
  if (!d) return ac_fail(detail,"Cannot allocate AV2 layer inspector.");
  wuffs_av2__decoder__set_strict_obu_order(d,true);
  wuffs_av2__decoder__ignore_obu_extensions(d);
  uint32_t wanted = ix->pub.view > ix->pub.views ? ix->pub.view - ix->pub.views : 0;
  ac_status status = VP9_VIDEO_COMPLETE;
  for (;;) {
    if (!ac_live(live,context)) {
      status = ac_fail(detail,"AV2 request superseded.");
      break;
    }
    wuffs_base__status st = wuffs_av2__decoder__scan_view(d,packet,wanted,known,ix->open_entry && !known);
    if (st.repr == wuffs_av2__note__end_of_av2_obus) {
      const wuffs_av2__layer_selection* s = &d->private_data.f_obu.private_data.f_layers;
      ix->pub.views += s->private_impl.f_scan_count;
      if (known) ix->pub.layered = true;
      if (!wanted || ix->pub.view > ix->pub.views) {
        if (ix->pub.kind == AV2_ISO || ix->pub.kind == AV2_MKV)
          status = ac_limit(detail,"No such AV2 texture at the initial restart.");
        break;
      }
      ix->pub.xlayer = s->private_impl.f_scan_tag & 31;
      ix->pub.mlayer = s->private_impl.f_scan_tag >> 5;
      ix->pub.view_type = s->private_impl.f_scan_view & 255;
      ix->pub.view_id = s->private_impl.f_scan_view >> 8;
      ix->pub.primary = !known && s->private_impl.f_scan_primary;
      ix->timing_layers = s->private_impl.f_scan_presence;
      ix->pub.layered = ix->pub.layered || ix->pub.xlayer || ix->pub.mlayer || ix->pub.views > 1 ||
          wuffs_av2__decoder__observed_xlayers(d) != 1 ||
          s->private_impl.f_scan_alternates || s->private_impl.f_scan_multiple;
      break;
    }
    if (st.repr) {
      status = ac_syntax(detail,st);
      break;
    }
  }
  free(d);
  return status;
}

// Untimed Annex B needs to know which clock to inspect before indexing.
// The common delimiter plus X0 sequence prefix needs no extra packet read.
static ac_status ac_raw_views(struct ac_window* w, struct ac_index* ix,
                              uint64_t start, size_t size, uint32_t known,
                              vp9_play_continue live, void* context, const char** detail) {
  uint8_t* data = malloc(size);
  if (!data) return ac_fail(detail,"Cannot read the AV2 opening unit.");
  ac_status status = VP9_VIDEO_COMPLETE;
  for (size_t at = 0; at < size; ) {
    size_t take = size-at < AC_WINDOW ? size-at : AC_WINDOW;
    wuffs_base__slice_u8 chunk = ac_peek(w,start+at,take);
    if (chunk.len != take || !ac_live(live,context)) {
      status = ac_fail(detail,"AV2 opening unit interrupted or truncated.");
      break;
    }
    memcpy(data+at,chunk.ptr,take);
    at += take;
  }
  if (status == VP9_VIDEO_COMPLETE)
    status = ac_views(ix,AC_U8(data,size),known,live,context,detail);
  free(data);
  return status;
}

static enum av2_carrier_kind ac_probe(FILE* file, uint8_t* head, size_t n, uint64_t size) {
  wuffs_av2__transport t;
#ifdef WUFFS_VIEWER_IVF
  struct ivf_header h;
  const char* ignored;
  enum ivf_codec codec = ivf_header_parse(head,n,&h,&ignored);
  if (codec != IVF_NONE) return codec == IVF_AV2 ? AV2_IVF : AV2_NONE;
#else
  if (!wuffs_av2__transport__initialize(&t,sizeof t,WUFFS_VERSION,0).repr &&
      !wuffs_av2__transport__ivf(&t,AC_U8(head,n)).repr) return AV2_IVF;
#endif
  if (ac_raw_start(file,0,AC_U8(head,n),size)) return AV2_OBU;
  if (n > 4 && !wuffs_av2__transport__initialize(&t,sizeof t,WUFFS_VERSION,0).repr &&
      !wuffs_av2__transport__record(&t,AC_U8(head,4),size,false).repr &&
      ac_raw_start(file,4,AC_U8(head+4,n-4),t.private_impl.f_end-4)) return AV2_LE32;
  return AV2_NONE;
}

enum av2_carrier_kind av2_carrier_probe(FILE* file) {
  fpos_t old;
  struct video_file_stamp stamp;
  if (!file || fgetpos(file,&old) || !file_stamp(file,&stamp) || !ac_seek(file,0)) return AV2_NONE;
  uint8_t head[96];
  size_t n = stamp.size < sizeof head ? (size_t)stamp.size : sizeof head;
  enum av2_carrier_kind kind = fread(head,1,n,file) == n ? ac_probe(file,head,n,stamp.size) : AV2_NONE;
  return fsetpos(file,&old) ? AV2_NONE : kind;
}

static bool ac_timestamp(uint64_t index, uint32_t scale, uint32_t rate, int64_t* out) {
#ifdef WUFFS_VIEWER_IVF
  return ivf_nanoseconds(index,scale,rate,out);
#else
  if (!scale || index > (uint64_t)INT64_MAX / scale) return false;
  return mp4_time_ns((int64_t)(index * scale), rate, -1, 0, 1, out);
#endif
}

// Time a selected raw texture without interpreting compressed pictures.
// §6.4.12 and Annex E define DispCT and the constant-picture period.
// §6.16.11 offsets are relative to a random access point, not deltas.
// Keep the original display clock until converting an absolute span.
// This retains fractional ns, including for e.g. 24000/1001 fps.
struct ac_interpretation {
  uint32_t source;  // MLayer ID + 1. Zero means no established CI.
  uint32_t rate, tick;
  uint64_t period;
};

struct ac_clock {
  struct ac_interpretation active;
  uint32_t span_rate;
  uint64_t span_step;
  uint64_t elapsed, offset;
  int64_t base, rap, earlier;
  bool timed;
};

static ac_status ac_metadata(struct ac_window* w, uint64_t pos, uint64_t n, uint32_t kind,
                             struct ac_clock* clock, struct ac_interpretation* ci,
                             bool* point, const char** detail) {
  // A temporal point is a small metadata_short OBU. Large unrelated
  // payloads (e.g. ICC profiles) remain for normal decode validation.
  if (n > AC_WINDOW) {
    if (kind == 8) return VP9_VIDEO_COMPLETE;
    return ac_limit(detail,"AV2 content interpretation exceeds the scan window.");
  }
  wuffs_base__slice_u8 src = ac_peek(w,pos,(size_t)n);
  if (src.len != n) return ac_fail(detail,"Cannot read AV2 timing.");
  wuffs_av2__transport t;
  AC_INIT(transport,&t);
  AC_PARSE(wuffs_av2__transport__next(&t,src,0));
  if (t.private_impl.f_payload >= n || t.private_impl.f_end != n)
    return ac_fail(detail,"Invalid AV2 timing payload.");
  // Reuse the decoder's Wuffs syntax readers. Allocate their zero-state
  // context once per scan, only when raw metadata actually exists.
  if (!w->metadata) {
    w->metadata = calloc(1,sizeof *w->metadata);
    if (!w->metadata) return ac_fail(detail,"Cannot allocate AV2 timing parser.");
    wuffs_av2__decoder__set_strict_obu_order(w->metadata,true);
    wuffs_av2__decoder__ignore_obu_extensions(w->metadata);
  }
  wuffs_av2__decoder* d = w->metadata;
  size_t start = (size_t)t.private_impl.f_payload;
  wuffs_base__slice_u8 payload = AC_U8(src.ptr+start,n-start);
  if (kind == 8) {
    uint64_t previous = d->private_data.f_obu.private_data.f_md.private_impl.f_temporal_point_count;
    AC_PARSE(wuffs_av2__decoder__parse_metadata_short_obu(d,payload,start));
    if (previous != d->private_data.f_obu.private_data.f_md.private_impl.f_temporal_point_count) {
      if (*point) return ac_limit(detail,"Multiple AV2 presentation points in one temporal unit.");
      *point = true;
      clock->offset = d->private_data.f_obu.private_data.f_md.private_impl.f_frame_presentation_time;
    }
  } else {
    AC_PARSE(wuffs_av2__decoder__parse_ci_obu(d,payload));
#define AC_CI(field) d->private_data.f_obu.private_data.f_ci.private_impl.f_##field[0]
    uint32_t source = t.private_impl.f_mlayer + 1;
    if (source >= ci->source) {
      ci->source = source;
      ci->rate = AC_CI(time_scale);
      ci->tick = AC_CI(num_units_in_display_tick);
      ci->period = AC_CI(equal_picture_interval) ?
        (AC_CI(num_ticks_per_picture_minus_1) + UINT64_C(1)) * ci->tick : 0;
    }
#undef AC_CI
  }
  return VP9_VIDEO_COMPLETE;
}

static bool ac_schedule(struct ac_clock* c, struct ac_index* ix,
                        const struct ac_interpretation* ci, bool key,
                        bool rap, bool leading, bool point, int64_t* pts, int64_t* end) {
  const struct av2_event* prev = ix->pub.count ? &ix->events[ix->pub.count-1] : NULL;
  // §§6.14, 7.3.8.11. Among the selected layer and its eligible lower
  // layers, the highest established CI wins even if it has no timing.
  // A lower repeat cannot replace it. Only CLK/OLK reset all layers.
  // A random access switch also anchors later offsets (§7.4.1, E.5.7)
  // but keeps the active interpretation during sequential decoding.
  if (key || ci->source >= c->active.source) c->active = *ci;
  uint32_t rate = c->active.rate;
  uint64_t step = c->active.period;
  bool variable = rate && !step && point;
  if (!variable && (!rate || !step)) {
    rate = 30;
    step = 1;
    ix->pub.assumed_rate = true;
  }
  if (variable) {
    int64_t offset;
    if (!ac_timestamp(c->offset,c->active.tick,rate,&offset)) return false;
    int64_t origin = leading ? c->earlier : c->rap;
    if (offset > INT64_MAX-origin) return false;
    *pts = prev ? origin+offset : 0;
    if (prev && *pts <= prev->pts) return false;
    // The following timestamp determines the actual limit in ac_order.
    int64_t width = prev ? *pts-prev->pts : INT64_C(1000000000)/30;
    *end = width <= INT64_MAX-*pts ? *pts+width : *pts;
    c->timed = false;
  } else {
    *pts = prev ? prev->limit : 0;
    if (!c->timed || c->span_rate != rate || c->span_step != step) {
      c->base = *pts;
      c->span_rate = rate;
      c->span_step = step;
      c->elapsed = 0;
      c->timed = true;
    }
    int64_t span;
    if (step > (uint64_t)INT64_MAX-c->elapsed) return false;
    c->elapsed += step;
    if (!mp4_time_ns((int64_t)c->elapsed,rate,-1,0,1,&span) || span > INT64_MAX-c->base)
      return false;
    *end = c->base+span;
    if (*end <= *pts) return false;
  }
  if (rap) {
    c->earlier = c->rap;
    c->rap = *pts;
  }
  return true;
}

// IVF packetization is independent of temporal units. Certain writers
// put several temporal delimiters in a single IVF record, using timestamps
// that do not identify the intervening display instants. For those files
// only, a record's timestamp identifies a shown instant. Earlier coded
// pictures still held in reference slots can appear without their own
// record, including at the end. Check every stamped prefix before using
// one tick per picture. Single-unit files keep their explicit timestamps.
static ac_status ac_raw(struct ac_window* window, struct ac_index* ix,
                        vp9_play_continue live, void* context, const char** detail) {
  wuffs_av2__transport tp;
  AC_INIT(transport,&tp);
  uint64_t cursor = 0, origin = 0, last = 0, step = 1;
  uint32_t scale = 1, rate = 30;
  bool ivf = ix->pub.kind == AV2_IVF;
  bool framed = ivf || ix->pub.kind == AV2_LE32;
  struct ac_clock clock = {0};
  bool aggregate = false, irregular = false, inspected = false;
  uint32_t known = 0;
#ifdef WUFFS_VIEWER_IVF
  struct ivf_header h = {0};
  uint32_t records = 0;
#endif
  if (ivf) {
#ifdef WUFFS_VIEWER_IVF
    wuffs_base__slice_u8 bytes = ac_peek(window,0,32);
    if (ivf_header_parse(bytes.ptr,bytes.len,&h,detail) != IVF_AV2)
      return ac_fail(detail,*detail ? *detail : "Expected an AV2 IVF file.");
    ix->pub.width = h.width;
    ix->pub.height = h.height;
    scale = h.scale;
    rate = h.rate;
    cursor = h.first;
#else
    AC_PARSE(wuffs_av2__transport__ivf(&tp,ac_peek(window,0,32)));
    ix->pub.width = tp.private_impl.f_width;
    ix->pub.height = tp.private_impl.f_height;
    scale = tp.private_impl.f_scale;
    rate = tp.private_impl.f_rate;
    if (!rate || !scale) return ac_limit(detail,"IVF has an invalid time base.");
    cursor = 32;
#endif
  }
  while (cursor < window->size) {
    AC_POLL();
    uint64_t record_end = window->size;
    uint64_t stamp = ix->pub.count;
    uint32_t before = ix->pub.count;
    if (framed) {
#ifdef WUFFS_VIEWER_IVF
      if (ivf) {
        uint32_t size;
        wuffs_base__slice_u8 bytes = ac_peek(window,cursor,12);
        if (bytes.len < 12 && bytes.len == window->size - cursor &&
            ivf_padding(bytes.ptr,bytes.len,window->size,records,&h)) break;
        if (!ivf_record_parse(bytes.ptr,bytes.len,window->size-cursor,&size,&stamp,detail))
          return VP9_VIDEO_ERROR;
        ++records;
        cursor += 12;
        record_end = cursor + size;
      } else
#endif
      {
        AC_PARSE(wuffs_av2__transport__record(&tp,ac_peek(window,cursor,ivf?12:4),
                                             window->size - cursor,ivf));
        record_end = cursor + tp.private_impl.f_end;
        cursor += tp.private_impl.f_payload;
        if (ivf) stamp = tp.private_impl.f_timestamp;
      }
      if (ivf) {
        if (!before) origin = stamp;
        else if (stamp <= last) irregular = true;
        else step = stamp - last;
        last = stamp;
      }
    }
    while (cursor < record_end) {
      uint64_t begin = cursor;
      uint32_t layers = 0, headers = 0, closed = 0, opened = 0;
      bool layered = false;
      bool timing = known && (!inspected || ix->pub.view <= ix->pub.views);
      struct ac_interpretation ci = {0};
      bool key = false, rap = false, leading = false, point = false;
      while (cursor < record_end) {
        AC_POLL();
        AC_PARSE(wuffs_av2__transport__prefix(&tp,ac_peek(window,cursor,10),record_end-cursor));
        if (tp.private_impl.f_kind == 2) {
          if (cursor != begin) break;
        } else if (cursor == begin) return ac_fail(detail,"Missing AV2 temporal delimiter.");
        uint32_t k = tp.private_impl.f_kind;
        uint32_t x = tp.private_impl.f_xlayer;
        uint32_t type = wuffs_av2__transport__coded_type(&tp);
        if (k != 2 && (x || tp.private_impl.f_mlayer || k == 16)) layered = true;
        if (x < 31) {
          uint32_t bit = 1u << x;
          if (k == 1) headers |= bit;
          if (type && !(layers & bit)) {
            if (type == 1) closed |= headers & bit;
            if (k == 5 || k == 21) opened |= headers & bit;
            layers |= bit;
          }
        }
        if (!ivf && timing && (x == ix->pub.xlayer || x == 31)) {
          key |= k == 4 || k == 5;
          rap |= key || k == 21;
          leading |= k == 6 || k == 11 || k == 13;
          if ((k == 24 && ((1u << tp.private_impl.f_mlayer) & ix->timing_layers)) ||
              (k == 8 && (tp.private_impl.f_mlayer == ix->pub.mlayer || tp.private_impl.f_xlayer == 31))) {
            ac_status m = ac_metadata(window,cursor,tp.private_impl.f_end,k,
                                      &clock,&ci,&point,detail);
            if (m != VP9_VIDEO_COMPLETE) return m;
          }
        }
        cursor += tp.private_impl.f_end;
        if (cursor - begin > AC_PACKET) return ac_limit(detail,"AV2 temporal unit too large.");
      }
      if (!layers) return ac_limit(detail,"No supported coded AV2 frame in temporal unit.");
      // §7.4.6. A layer can start on a TU in which other XLayers are
      // inter-coded. Inspect each new set once, preserving view numbers
      // already assigned. The common single-layer packet is inspected
      // by the opening reader below, unless another XLayer appears.
      if (layers & ~known) {
        if (!known) ix->open_entry = opened != 0;
        if (known && !inspected) {
          ac_status s = ac_raw_views(window,ix,ix->events[0].pos,ix->samples[0].size,0,
                                     live,context,detail);
          if (s != VP9_VIDEO_COMPLETE) return s;
        }
        if (known || layered || ix->pub.view > 1 || ix->open_entry) {
          ac_status s = ac_raw_views(window,ix,begin,(size_t)(cursor-begin),known,
                                     live,context,detail);
          if (s != VP9_VIDEO_COMPLETE) return s;
          inspected = true;
        }
        known |= layers;
        if (!ivf && !timing && (!inspected || ix->pub.view <= ix->pub.views)) {
          // Revisit metadata with the selected XLayer and CI inheritance.
          cursor = begin;
          continue;
        }
      }
      int64_t pts, end;
      if (!ivf) {
        if (!ac_schedule(&clock,ix,&ci,key,rap,leading,point,&pts,&end))
          return ac_limit(detail,"Ambiguous or out-of-range AV2 presentation time.");
        // The first uniform span can use either a declared CI period
        // or the fallback rate. A temporal point or a change of span
        // ends it. Later untimed units must not reclassify this prefix.
        if (clock.timed && !clock.base && ix->initial_ticks == ix->pub.count)
          ++ix->initial_ticks;
      } else if (stamp == UINT64_MAX || !ac_timestamp(stamp,scale,rate,&pts) ||
                 !ac_timestamp(stamp+1,scale,rate,&end))
        return ac_limit(detail,"AV2 timestamp overflow.");
      bool sync = ix->pub.count ? (closed & (1u << ix->pub.xlayer)) != 0 :
                                 (closed | opened) != 0;
      ac_status s = ac_add(ix,begin,cursor-begin,pts,end,sync,0,false,detail);
      if (s != VP9_VIDEO_COMPLETE) return s;
      ++stamp;
    }
    aggregate |= ix->pub.count - before > 1;
    if (ivf) {
      // The decoder has 16 reference slots (NUM_REF_FRAMES). No more
      // than that many already-coded pictures can still await display.
      uint64_t latest = ix->pub.count - 1;
      uint64_t displayed = last - origin;
      if (last < origin || displayed > latest || latest - displayed > 16) irregular = true;
    }
  }
  if (inspected && ix->pub.view > ix->pub.views)
    return ac_limit(detail,"No such AV2 texture at an access point.");
  if (!ivf && ix->pub.count == 1 && !clock.timed) {
    // A single variable-rate picture defines an instant, not its duration.
    ix->pub.assumed_rate = true;
  }
  if (ivf && !aggregate && !ix->pub.reordered && step > 1) {
    // At EOF extend the last interval in ticks before rounding. A
    // high-resolution timestamp clock need not tick at the frame rate.
    if (step > UINT64_MAX - last ||
        !ac_timestamp(last+step,scale,rate,&ix->events[ix->pub.count-1].limit))
      return ac_limit(detail,"AV2 timestamp overflow.");
  }
  if (ivf && aggregate) {
    if (irregular || origin > UINT64_MAX - ix->pub.count)
      return ac_limit(detail,"Ambiguous multi-unit IVF time base.");
    ix->pub.reordered = false;
    ix->pub.assumed_rate = true;
    ix->initial_ticks = ix->pub.count;
    for (uint32_t i = 0; i < ix->pub.count; ++i) {
      if (!(i & 1023)) AC_POLL();
      if (!ac_timestamp(origin+i,scale,rate,&ix->events[i].pts) ||
          !ac_timestamp(origin+i+1,scale,rate,&ix->events[i].limit))
        return ac_limit(detail,"AV2 timestamp overflow.");
    }
  }
  return VP9_VIDEO_COMPLETE;
}

struct ac_mkv {
  struct ac_index* ix;
  uint64_t requested, selected;
  uint64_t lace_block;
  int64_t lace_start;
  uint32_t lace_next, lace_count;
  bool found_video, enabled;
  unsigned rank;
  ac_status state;
  const char** detail;
  vp9_play_continue live;
  void* context;
};

static bool ac_mkv_select(void* ctx, const struct matroska_codec_track* t) {
  struct ac_mkv* m = ctx;
  if (t->type != 1) return true;
  m->found_video = true;
  m->enabled |= t->enabled;
  if ((m->requested && m->requested != t->number) || strcmp(t->codec_id,"V_AV2") ||
      t->unsupported_encoding || !t->supported) return true;
  unsigned rank = 2u * !t->enabled + !t->flag_default;
  if (!m->selected || rank < m->rank) {
    m->selected = t->number;
    m->rank = rank;
  }
  return true;
}

static bool ac_mkv_bind(void* ctx, const struct matroska_codec_track* t) {
  struct ac_mkv* m = ctx;
  struct av2_carrier* result = &m->ix->pub;
  if (t->type != 1 || t->number != m->selected || strcmp(t->codec_id,"V_AV2") ||
      t->unsupported_encoding || result->track) return false;
  if (t->pixel_width > UINT32_MAX || t->pixel_height > UINT32_MAX ||
      t->display_width > UINT32_MAX || t->display_height > UINT32_MAX ||
      t->private_size > AC_CONFIG || t->codec_delay_ns || t->seek_preroll_ns) {
    m->state = ac_limit(m->detail,"Unsupported AV2 Matroska track metadata.");
    return false;
  }
  if (!matroska_codec_track_copy(&m->ix->mkv,t)) return false;
  result->track = t->number;
  result->width = (uint32_t)t->pixel_width;
  result->height = (uint32_t)t->pixel_height;
  if (t->display_width && t->display_height && t->pixel_width && t->pixel_height) {
    uint64_t num = t->display_width * t->pixel_height;
    uint64_t den = t->display_height * t->pixel_width;
    if (num > UINT32_MAX || den > UINT32_MAX) {
      m->state = ac_limit(m->detail,"AV2 display ratio exceeds limits.");
      return false;
    }
    result->sar_num = (uint32_t)num;
    result->sar_den = (uint32_t)den;
  }
  if (t->colour_matrix > UINT16_MAX || t->colour_transfer > UINT16_MAX ||
      t->colour_primaries > UINT16_MAX || t->colour_range > 2) {
    m->state = ac_limit(m->detail,"Unsupported AV2 Matroska colour metadata.");
    return false;
  }
  result->primaries = (uint32_t)t->colour_primaries;
  result->transfer = (uint32_t)t->colour_transfer;
  result->matrix = (uint32_t)t->colour_matrix;
  result->full_range = t->colour_range == 2;
  memcpy(result->name,t->name,sizeof result->name);
  return true;
}

static bool ac_mkv_packet(void* ctx, const struct matroska_codec_packet* p) {
  struct ac_mkv* m = ctx;
  struct ac_index* ix = m->ix;
  if (p->track != m->selected || !ac_live(m->live,m->context)) return false;
  if ((!p->has_pts && !p->lace_index) || p->discard_padding_ns || !p->lace_count ||
      p->lace_index >= p->lace_count || ix->mkv.default_duration_ns > INT64_MAX) {
    m->state = ac_limit(m->detail,"Unsupported AV2 Matroska time or padding.");
    return false;
  }
  int64_t start = p->pts_ns;
  int64_t ns = p->duration_ns > 0 ? p->duration_ns : (int64_t)ix->mkv.default_duration_ns;
  if (p->lace_index != m->lace_next || (m->lace_next &&
      (p->block_offset != m->lace_block || p->lace_count != m->lace_count))) {
    m->state = ac_fail(m->detail,"Incomplete AV2 lace.");
    return false;
  }
  if (p->lace_count > 1) {
    // RFC 9559 10.3.5. Intermediate times are underdetermined but
    // contiguous. Partition in ns to keep the exact final BlockDuration
    // without rounding through Track Ticks or multiplying the duration.
    int64_t i = p->lace_index, count = p->lace_count;
    if (!i) {
      m->lace_start = start;
      m->lace_block = p->block_offset;
      m->lace_count = p->lace_count;
    }
    if (count > 256 || ns <= 0 ||
        (p->duration_ns <= 0 && ns > INT64_MAX / count)) {
      m->state = ac_limit(m->detail,"AV2 lace requires representable durations.");
      return false;
    }
    if (p->duration_ns <= 0) ns *= count;
    if (ns < count || m->lace_start > INT64_MAX - ns) {
      m->state = ac_fail(m->detail,"AV2 lace timestamp overflow.");
      return false;
    }
    int64_t whole = ns / count, rem = ns % count;
    start = m->lace_start + i*whole + i*rem/count;
    ns = whole + (i+1)*rem/count - i*rem/count;
    m->lace_next = i+1 == count ? 0 : p->lace_index+1;
  }
  if (ns > 0 && start > INT64_MAX - ns) {
    m->state = ac_fail(m->detail,"AV2 Matroska timestamp overflow.");
    return false;
  }
  // Only the first frame in a lace can inherit the block's access flag.
  m->state = ac_add(ix,p->offset,p->size,start,start+ns,
                    p->random_access && !p->lace_index,0,false,m->detail);
  return m->state == VP9_VIDEO_COMPLETE;
}

static ac_status ac_ebml(FILE* file, struct ac_index* ix, uint64_t track,
                         vp9_play_continue live, void* context, const char** detail) {
  struct ac_mkv m = {.ix=ix,.requested=track,.live=live,.context=context,.detail=detail};
  struct matroska_scan_options o = {
    .chunk_size=AC_WINDOW,.read_live=live,.read_context=context,.map_all=true,
    .metadata_only=true,.survey=true,.map_classic=true,.strict=true,.sparse_blocks=true,
    .allow_header_stripping=true,.allow_zlib=true,
  };
  if (!matroska_scan_with_options(file,&o,&m,ac_mkv_select,NULL)) {
    AC_POLL();
    return ac_fail(detail,"Cannot read AV2 Matroska metadata.");
  }
  if (!m.found_video) {
    *detail = "No video track.";
    return VP9_VIDEO_NO_TRACK;
  }
  if (!m.selected || (m.rank >= 2 && m.enabled))
    return ac_limit(detail,"No playable AV2 Matroska track.");
  o.only_track = m.selected;
  o.survey = o.metadata_only = false;
  if (!ac_seek(file,0) || !matroska_scan_with_options(file,&o,&m,ac_mkv_bind,ac_mkv_packet)) {
    AC_POLL();
    if (m.state != VP9_VIDEO_COMPLETE) return m.state;
    return ac_fail(detail,"Invalid AV2 Matroska packet directory.");
  }
  if (m.lace_next) return ac_fail(detail,"Incomplete final AV2 lace.");
  if (ix->mkv.encoding_count) ix->pub.packet_bytes = AC_PACKET;
  return VP9_VIDEO_COMPLETE;
}

struct ac_visit {
  struct ac_desc* desc;
  bool spacing;
  wuffs_base__status status;
};

bool av2_carrier_colour(const struct av2_carrier* index, uint32_t presentation_rank,
                        uint32_t packed_colour, uint32_t layer_tag, uint32_t out[4]) {
  if (!index || !out || presentation_rank >= index->count) return false;
  if (index->kind != AV2_ISO) return true;
  // Direct ISO children apply only to the first embedded layer in
  // the first extended layer (§3.2.3). Other layers use their own CICP.
  if ((layer_tag & ~0x300u) != (index->xlayer | (index->mlayer << 5)) ||
      packed_colour > 0x01FFFFFFu) return false;
  const struct ac_index* ix = (const struct ac_index*)index;
  uint32_t rank = index->rows[presentation_rank].decode_ordinal;
  const wuffs_av2__entry* e = &ix->desc[ix->samples[rank].desc].metadata;
  uint32_t p = packed_colour & 255, t = (packed_colour>>8)&255;
  uint32_t m = (packed_colour>>16)&255, f = packed_colour>>24;
  if (index->primary && e->private_impl.f_has_nclx) {
    // Draft 3.2.3.1: unspecified (2) permits the container to supply
    // a value, while full range has no such unspecified exception.
    if (wuffs_av2__entry__check_colour(e,p,t,m,f).repr) return false;
    p = e->private_impl.f_primaries;
    t = e->private_impl.f_transfer;
    m = e->private_impl.f_matrix;
    f = e->private_impl.f_full_range;
  }
  out[0] = p;
  out[1] = t;
  out[2] = m;
  out[3] = f;
  return true;
}

bool av2_carrier_aspect(const struct av2_carrier* index, uint32_t presentation_rank,
                        uint32_t* num, uint32_t* den) {
  if (!index || !num || !den || presentation_rank >= index->count ||
      ((!*num) != (!*den))) return false;
  if (index->kind != AV2_ISO) {
    if (!*num) {
      *num = index->sar_num;
      *den = index->sar_den;
    }
    return true;
  }
  // The direct pasp applies only to this sample description. Never use
  // the primary description when the active one specifies no spacing.
  if (!index->primary) return true;
  const struct ac_index* ix = (const struct ac_index*)index;
  uint32_t rank = index->rows[presentation_rank].decode_ordinal;
  const struct ac_desc* d = &ix->desc[ix->samples[rank].desc];
  if (d->sar_num) {
    if (*num && ((uint64_t)*num * d->sar_den != (uint64_t)*den * d->sar_num)) return false;
    *num = d->sar_num;
    *den = d->sar_den;
  } else if (!*num) {
    *num = 1;
    *den = 1;
  }
  return true;
}

static bool ac_child(void* p, uint32_t type, const uint8_t* data, size_t size) {
  struct ac_visit* v = p;
  v->status = wuffs_av2__entry__child(&v->desc->metadata,type,AC_U8(data,size));
  if (v->status.repr) return false;
  if (type == MP4_TAG('p','a','s','p')) {
    if (v->spacing || size != 8) return false;
    v->spacing = true;
  }
  if (type == MP4_TAG('a','v','2','C') || type == MP4_TAG('a','u','2','C')) {
    if (v->desc->len != size || v->desc->config) return false;
    v->desc->config = malloc(size);
    if (!v->desc->config) return false;
    memcpy(v->desc->config,data,size);
  }
  return true;
}

static ac_status ac_iso_description(mp4_index* movie, size_t track, struct ac_index* ix,
                                    vp9_play_continue live, void* context, const char** detail) {
  wuffs_av2__transport tp;
  AC_INIT(transport,&tp);
  size_t total = 0;
  for (uint32_t j = 0; j < ix->descriptions; j++) {
    AC_POLL();
    mp4_description desc;
    if (!mp4_index_description(movie,track,j+1,&desc) || desc.config_size < 2)
      return ac_fail(detail,"Missing AV2 codec configuration.");
    if (desc.config_size > AC_CONFIG || desc.config_size > AC_CONFIG_TOTAL - total)
      return ac_limit(detail,"AV2 codec configuration exceeds budget.");
    total += desc.config_size;
    struct ac_desc* d = &ix->desc[j];
    d->len = desc.config_size;
    d->in_band = desc.codec == MP4_TAG('a','u','0','2');
    if (!d->in_band && desc.codec != MP4_TAG('a','v','0','2'))
      return ac_limit(detail,"Mixed video formats on an AV2 track.");
    AC_INIT(entry,&d->metadata);
    struct ac_visit visit = {.desc=d};
    if (!mp4_index_av2_boxes(movie,track,j+1,ac_child,&visit) || !d->config) {
      if (visit.status.repr) return ac_syntax(detail,visit.status);
      return ac_fail(detail,"Invalid AV2 visual sample entry.");
    }
    if (visit.spacing && !mp4_index_av2_spacing(movie,track,j+1,&d->sar_num,&d->sar_den))
      return ac_fail(detail,"Invalid AV2 pixel spacing.");
    AC_PARSE(wuffs_av2__entry__check(&d->metadata,d->in_band));
    AC_PARSE(wuffs_av2__transport__configuration(&tp,AC_U8(d->config,d->len),d->in_band));
    // Keep an initial summary only. Presentation must use the exact
    // description associated with each output via av2_carrier_colour.
    if (!j && d->metadata.private_impl.f_has_nclx) {
      ix->pub.primaries = d->metadata.private_impl.f_primaries;
      ix->pub.transfer = d->metadata.private_impl.f_transfer;
      ix->pub.matrix = d->metadata.private_impl.f_matrix;
      ix->pub.full_range = d->metadata.private_impl.f_full_range;
    }
  }
  return VP9_VIDEO_COMPLETE;
}

static ac_status ac_iso_packets(mp4_cursor* cur, const mp4_track_info* t, uint32_t scale,
                                struct ac_index* ix, vp9_play_continue live, void* context,
                                const char** detail) {
  if (!cur) return ac_fail(detail,"Missing AV2 sample cursor.");
  for (;;) {
    AC_POLL();
    mp4_sample sample;
    int step = mp4_cursor_next(cur,&sample);
    if (step < 0) return ac_fail(detail,"Invalid AV2 sample table.");
    if (!step) return VP9_VIDEO_COMPLETE;
    if (!sample.description || sample.description > ix->descriptions ||
        !sample.duration || sample.pts > INT64_MAX - sample.duration)
      return ac_fail(detail,"Invalid AV2 sample timing or description.");
    if (sample.discard || !mp4_inside_edit(t,scale,sample.pts))
      return ac_limit(detail,"AV2 edit needs hidden preroll.");
    int64_t pts, end;
    if (!mp4_time_ns(sample.pts,t->timescale,t->edit_start,t->edit_delay,scale,&pts) ||
        !mp4_time_ns(sample.pts+sample.duration,t->timescale,t->edit_start,t->edit_delay,scale,&end))
      return ac_fail(detail,"AV2 MP4 timestamp overflow.");
    ac_status status = ac_add(ix,sample.offset,sample.size,pts,end,sample.sync,
        (uint16_t)(sample.description-1),sample.dts!=sample.pts,detail);
    if (status != VP9_VIDEO_COMPLETE) return status;
  }
}

static ac_status ac_iso(mp4_index* movie, struct ac_index* ix, uint64_t id,
                        vp9_play_continue live, void* context, const char** detail) {
  mp4_track_info t = {0};
  bool video = false;
  size_t chosen = SIZE_MAX;
  for (size_t j = 0; j < mp4_index_track_count(movie); j++) {
    AC_POLL();
    if (!mp4_index_track(movie,j,&t)) return ac_fail(detail,"Invalid MP4 track.");
    if (t.handler != MP4_TAG('v','i','d','e')) continue;
    video = true;
    if (id && t.id != id) continue;
    if (t.codec == MP4_TAG('a','v','0','2') || t.codec == MP4_TAG('a','u','0','2')) {
      chosen = j;
      break;
    }
  }
  if (!video) {
    *detail = "No video track.";
    return VP9_VIDEO_NO_TRACK;
  }
  if (chosen == SIZE_MAX) return ac_limit(detail,"No supported AV2 MP4 track.");
  uint32_t scale = mp4_index_timescale(movie);
  if (!t.descriptions || !t.timescale || !scale) return ac_fail(detail,"Incomplete AV2 MP4 track.");
  if (t.descriptions > AC_DESC || (t.edit_count && !t.edits_simple))
    return ac_limit(detail,"Unsupported AV2 sample description count or edit list.");
  uint64_t off,len;
  if (!mp4_index_file_type(movie,&off,&len) || !len) return ac_fail(detail,"Missing AV2 file type.");
  if (len > AC_CONFIG) return ac_limit(detail,"AV2 file type too large.");
  ix->brand_len = (size_t)len;
  ix->brand = malloc((size_t)len);
  if (!ix->brand || !mp4_index_read(movie,off,ix->brand,len)) return ac_fail(detail,"Cannot read AV2 file type.");
  wuffs_av2__transport tp;
  AC_INIT(transport,&tp);
  if (!wuffs_av2__transport__has_brand(&tp,AC_U8(ix->brand,len)))
    return ac_limit(detail,"Missing av02 file brand.");
  ix->desc = calloc(t.descriptions,sizeof *ix->desc);
  if (!ix->desc) return ac_fail(detail,"Cannot allocate AV2 descriptions.");
  ix->descriptions = t.descriptions;
  ix->pub.track = t.id;
  ix->pub.width = t.width;
  ix->pub.height = t.height;
  ix->pub.sar_num = t.sar_num;
  ix->pub.sar_den = t.sar_den;
  memcpy(ix->pub.display,t.display,sizeof t.display);
  memcpy(ix->pub.name,t.name,sizeof t.name);
  ac_status status = ac_iso_description(movie,chosen,ix,live,context,detail);
  if (status != VP9_VIDEO_COMPLETE) return status;
  mp4_cursor* cur = mp4_index_media_cursor(movie,chosen);
  status = ac_iso_packets(cur,&t,scale,ix,live,context,detail);
  mp4_cursor_free(cur);
  return status;
}

static ac_status ac_sequence(struct av2_carrier_reader* r, const struct ac_slot* slot,
                             const wuffs_av2__sequence_header* seq, const char** detail) {
  const struct ac_index* ix = r->index;
#define AC_H(name) seq->private_impl.f_##name
  if (!AC_H(valid)) return ac_fail(detail,"Invalid AV2 sequence header.");
  r->max_width = 1u + AC_H(max_frame_width_minus_1);
  r->max_height = 1u + AC_H(max_frame_height_minus_1);
  if (ix->pub.kind == AV2_ISO) {
    const wuffs_av2__entry* e = &ix->desc[slot->desc].metadata;
    AC_PARSE(wuffs_av2__entry__check_layer_sequence(e,AC_H(seq_profile_idc),AC_H(seq_level_idx),
        AC_H(seq_tier),AC_H(num_planes),AC_H(bit_depth),ix->pub.primary));
    // Colour comes from the effective output, including any activated
    // LCR/OPS. It cannot be inferred from this sequence header alone.
    AC_PARSE(wuffs_av2__carrier_timing__sequence(&r->timing,slot->desc+1,AC_H(seq_profile_idc),
        AC_H(single_picture_header_flag),AC_H(seq_level_idx),AC_H(seq_tier),
        AC_H(chroma_format_idc),AC_H(bit_depth_idc),AC_H(seq_initial_display_delay_minus_1),
        AC_H(monotonic_output_order_flag)));
  }
#undef AC_H
  return VP9_VIDEO_COMPLETE;
}

static ac_status ac_unit(struct av2_carrier_reader* r, const struct av2_event* row,
                         const struct ac_slot* slot, const uint8_t* body, size_t n,
                         vp9_play_continue live, void* context, const char** detail) {
  wuffs_av2__transport* t = &r->transport;
  const struct av2_carrier* ix = &r->index->pub;
  uint32_t first = 0;
  wuffs_av2__sequence_route__begin_unit(&r->route);
  bool coded = false;
  uint32_t first_kept = 0;
  r->selected = false;
  r->restart = false;
  r->open_entry = false;
  if (r->opening && (ix->point.global_set < 16 || ix->point.local_set < 16)) {
    r->points = calloc(1,sizeof *r->points);
    if (!r->points) return ac_fail(detail,"Cannot allocate AV2 operating point inspector.");
    wuffs_av2__decoder__set_strict_obu_order(r->points,true);
    wuffs_av2__decoder__ignore_obu_extensions(r->points);
    AC_PARSE(wuffs_av2__decoder__select_xlayer(r->points,ix->xlayer));
    AC_PARSE(wuffs_av2__decoder__select_operating_point(r->points,
        ix->point.global_set,ix->point.global_index,ix->point.local_set,ix->point.local_index));
  }
  for (size_t pos = 0; pos < n; ) {
    AC_POLL();
    AC_PARSE(wuffs_av2__transport__next(t,AC_U8(body,n),pos));
    uint64_t end = t->private_impl.f_end;
    uint64_t start = t->private_impl.f_payload;
    unsigned k = t->private_impl.f_kind;
    if (end <= pos || end > n || start > end) return ac_fail(detail,"Invalid AV2 OBU extent.");
    if ((!pos) != (k == 2)) return ac_limit(detail,"Expected a single delimited AV2 unit.");
    uint32_t type = wuffs_av2__transport__coded_type(t);
    if (r->points) {
      uint64_t header_start = t->private_impl.f_header;
      if (header_start >= end) return ac_fail(detail,"Invalid AV2 OBU header.");
      AC_PARSE(wuffs_av2__decoder__scan_operating_point(r->points,
          AC_U8(body+header_start,end-header_start)));
    }
    coded |= type != 0;
    if (t->private_impl.f_xlayer != ix->xlayer) {
      pos = (size_t)end;
      continue;
    }
    // §7.4.4-5. A raw entry may use its first OLK or RAS only with
    // local HLS. The decoder still checks every required long-term ID.
    // Subsequent OLKs are decoded sequentially, including their leading
    // pictures. An ISO sync declaration still requires a closed key.
    if (!first && type) {
      r->open_entry = !r->next && r->index->open_entry && (k == 5 || k == 21);
      if (r->open_entry) r->discard_leading = k == 5;
      else if (k != 6 && k != 11 && k != 13) r->discard_leading = false;
    }
    if (k == 1) {
      if (first) return ac_fail(detail,"Misplaced AV2 sequence header.");
      wuffs_av2__sequence_header seq = {0};
      AC_PARSE(wuffs_av2__sequence_header__parse(&seq,AC_U8(body+start,end-start)));
      uint32_t id = seq.private_impl.f_seq_header_id;
      if (id >= 16 || !seq.private_impl.f_valid) return ac_fail(detail,"Invalid AV2 sequence header.");
      r->headers[id] = seq;
      r->header_end[id] = end;
      wuffs_av2__sequence_route__receive(&r->route,id);
    } else if (k == 3 || (!first && (type == 1 || r->open_entry))) {
      AC_PARSE(wuffs_av2__sequence_route__resolve(&r->route,AC_U8(body+start,end-start),k==3));
    }
    // A non-key cannot activate another sequence. A repeated copy of
    // the current one can still accompany a new ISO sample description.
    if (!first && type && (type == 1 || r->open_entry || (ix->kind == AV2_ISO && r->max_width &&
        r->timing.private_impl.f_description != slot->desc+1))) {
      uint32_t id = r->route.private_impl.f_active;
      if (id >= 16) return ac_fail(detail,"Invalid active AV2 sequence header.");
      if (ix->kind == AV2_ISO && !(r->route.private_impl.f_received & (1u << id)) &&
          (row->sync || r->timing.private_impl.f_description != slot->desc+1))
        return ac_fail(detail,"AV2 restart requires earlier sequence metadata.");
      ac_status s = ac_sequence(r,slot,&r->headers[id],detail);
      if (s != VP9_VIDEO_COMPLETE) return s;
    }
    if (!first) first = type;
    if (type && (!r->points || wuffs_av2__decoder__point_includes_frame(r->points))) {
      if (!first_kept) first_kept = type;
      if (t->private_impl.f_mlayer == ix->mlayer) r->selected = true;
    }
    pos = (size_t)end;
  }
  if (!coded) return ac_limit(detail,"No supported coded AV2 frame in temporal unit.");
  if (!ix->layered && !r->selected) return ac_limit(detail,"Missing selected AV2 layer.");
  if (row->sync && first != 1 && !r->open_entry && (!ix->layered || ix->kind == AV2_ISO) && first)
    return ac_fail(detail,"AV2 restart does not start with a closed key.");
  if (row->sync && first && !r->max_width)
    return ac_limit(detail,"AV2 restart requires earlier sequence metadata.");
  r->restart = row->sync && r->route.private_impl.f_restart &&
               (first == 1 || r->open_entry) && first_kept == first;
  if (r->index->pub.kind == AV2_ISO) {
    // ISO §3.3.5 covers the coded X layers present in this sample.
    // An absent X needs no local header and cannot be a view restart.
    // Still validate description continuity and the sample clock.
    bool local_sync = row->sync && first != 0;
    AC_PARSE(wuffs_av2__carrier_timing__accept(&r->timing,slot->desc+1,local_sync,!slot->shifted));
  }
  return VP9_VIDEO_COMPLETE;
}

void av2_carrier_end(struct av2_carrier_reader* r) {
  if (!r) return;
  matroska_frame_decoder_free(&r->frame);
  free(r->points);
  free(r->packet);
  free(r->input);
  free(r);
}

static ac_status ac_reader_init(struct av2_carrier_reader* r, const struct ac_index* ix,
                                FILE* file, uint32_t first, const char** detail) {
  r->index = ix;
  r->file = file;
  r->next = first;
  r->position = UINT64_MAX;
  r->input = malloc(ix->max_input);
  if (!r->input) return ac_fail(detail,"Cannot allocate AV2 input.");
  AC_INIT(transport,&r->transport);
  if (ix->pub.kind == AV2_ISO) {
    r->packet = malloc(ix->pub.packet_bytes);
    if (!r->packet) return ac_fail(detail,"Cannot allocate AV2 packet.");
    if (ix->have_first) r->timing = ix->first;
    else {
      AC_INIT(carrier_timing,&r->timing);
      AC_PARSE(wuffs_av2__carrier_timing__start(&r->timing,AC_U8(ix->brand,ix->brand_len),ix->descriptions));
    }
  } else if (ix->pub.kind == AV2_MKV) {
    matroska_frame_decoder_init(&r->frame,&ix->mkv,AC_PACKET);
    if (r->frame.error) return ac_fail(detail,r->frame.error);
  }
  return VP9_VIDEO_COMPLETE;
}

ac_status av2_carrier_begin(FILE* file, const struct av2_carrier* index,
                             uint32_t first_decode, struct av2_carrier_reader** out,
                             const char** detail) {
  if (!detail || !out) return VP9_VIDEO_ERROR;
  *out = NULL;
  *detail = NULL;
  if (!index || first_decode >= index->units ||
      !((const struct ac_index*)index)->events[index->display_ordinal[first_decode]].sync)
    return ac_fail(detail,"Invalid AV2 restart position.");
  if (!av2_carrier_same_file(file,index)) return ac_fail(detail,"AV2 source changed.");
  struct av2_carrier_reader* r = calloc(1,sizeof *r);
  if (!r) return ac_fail(detail,"Cannot allocate AV2 reader.");
  ac_status s = ac_reader_init(r,(const struct ac_index*)index,file,first_decode,detail);
  if (s != VP9_VIDEO_COMPLETE) av2_carrier_end(r);
  else *out = r;
  return s;
}

ac_status av2_carrier_read(struct av2_carrier_reader* r, uint32_t decode, const uint8_t** bytes,
                            size_t* size, vp9_play_continue live, void* context,
                            const char** detail) {
  if (!detail || !bytes || !size) return VP9_VIDEO_ERROR;
  *bytes = NULL;
  *size = 0;
  *detail = NULL;
  if (!r || r->failed || decode != r->next || decode >= r->index->pub.units)
    return ac_fail(detail,"Invalid AV2 decode cursor.");
  r->failed = true;
  AC_POLL();
  const struct ac_index* ix = r->index;
  const struct ac_slot* slot = &ix->samples[decode];
  const struct av2_event* row = &ix->events[ix->display[decode]];
  if (r->position != row->pos && !ac_seek(r->file,row->pos))
    return ac_fail(detail,"Cannot seek to AV2 packet.");
  for (size_t at = 0; at < slot->size; ) {
    size_t take = slot->size - at;
    if (take > 262144) take = 262144;
    AC_POLL();
    if (fread(r->input+at,1,take,r->file) != take) return ac_fail(detail,"Truncated AV2 packet.");
    at += take;
  }
  r->position = row->pos + slot->size;
  const uint8_t* body = r->input;
  size_t len = slot->size;
  if (ix->pub.kind == AV2_ISO) {
    const struct ac_desc* d = &ix->desc[slot->desc];
    AC_PARSE(wuffs_av2__transport__sample(&r->transport,AC_U8(r->packet,ix->pub.packet_bytes),
        AC_U8(d->config,d->len),AC_U8(r->input,len),d->in_band));
    if (!wuffs_av2__transport__sync_flags_ok(&r->transport,row->sync))
      return ac_fail(detail,"AV2 sample contradicts its sync declaration.");
    body = r->packet;
    len = (size_t)r->transport.private_impl.f_written;
  } else if (ix->pub.kind == AV2_MKV && ix->mkv.encoding_count) {
    const char* err = matroska_frame_decode(&r->frame,r->input,len,&body,&len);
    if (err) return ac_fail(detail,err);
  }
  if (!body || !len || len > ix->pub.packet_bytes) return ac_fail(detail,"Invalid AV2 packet size.");
  if (r->opening && !ix->pub.views) {
    ac_status choose = ac_views(r->opening,AC_U8(body,len),0,live,context,detail);
    if (choose != VP9_VIDEO_COMPLETE) return choose;
    if (ix->pub.views < ix->pub.view) return ac_limit(detail,"No such AV2 texture at the initial restart.");
  }
  ac_status status = ac_unit(r,row,slot,body,len,live,context,detail);
  if (status != VP9_VIDEO_COMPLETE) return status;
  AC_POLL();
  *bytes = body;
  *size = len;
  r->next++;
  r->failed = false;
  return VP9_VIDEO_COMPLETE;
}

// Retain the complete coded directory. Even an unselected layer may
// refresh a reference used later. Only compact presentation events.
static ac_status ac_pictures(struct ac_index* ix, struct av2_carrier_reader* r,
                             vp9_play_continue live, void* context, const char** detail) {
  const uint32_t units = ix->pub.units;
  struct av2_event* pictures = calloc(units,sizeof *pictures);
  if (!pictures) return ac_fail(detail,"Cannot allocate AV2 layer timeline.");
  ix->pictures = pictures;
  // §6.17.2. With monotonic output the access TU displays first, so
  // discarding leading pictures leaves a real gap. Read the opening
  // sequence before later units can replace the active header.
  const uint32_t id = r->route.private_impl.f_active;
  const bool reordered_entry = r->open_entry && id < 16 &&
      !r->headers[id].private_impl.f_monotonic_output_order_flag;
  uint32_t last_leading = 0;
  for (uint32_t d = 0; d < units; d++) {
    if (d) {
      const uint8_t* packet = NULL;
      size_t size = 0;
      ac_status s = av2_carrier_read(r,d,&packet,&size,live,context,detail);
      if (s != VP9_VIDEO_COMPLETE) return s;
    }
    if (r->selected && r->discard_leading && !r->open_entry) {
      // §7.4.4. Keep feeding the decoder each leading TU for syntax
      // processing, but omit its display event.
      last_leading = d;
    } else if (r->selected) {
      if (!ix->pub.max_width) {
        ix->pub.max_width = r->max_width;
        ix->pub.max_height = r->max_height;
        if (!ix->pub.width) ix->pub.width = r->max_width;
        if (!ix->pub.height) ix->pub.height = r->max_height;
      }
      uint32_t p = ix->display[d];
      pictures[p] = ix->events[p];
      pictures[p].sync = r->restart;
    }
  }
  // On a reordered uniform clock the OLK output follows discarded leading
  // pictures. Keep its original decode anchor. Never move an explicit
  // IVF stamp or retime across a variable-rate point.
  if (reordered_entry && last_leading && last_leading < ix->initial_ticks && pictures[0].sync) {
    const struct av2_event* tick = &ix->events[ix->display[last_leading]];
    pictures[0].pts = tick->pts;
    pictures[0].limit = tick->limit;
  }
  uint32_t count = 0, anchor = 0;
  for (uint32_t i = 0; i < units; i++) {
    if (!(i & 1023)) AC_POLL();
    if (pictures[i].limit <= pictures[i].pts) continue;
    if (!count && !pictures[i].sync) return ac_limit(detail,"AV2 view has no initial reset.");
    if (pictures[i].sync) anchor = count;
    if (count) pictures[count-1].limit = pictures[i].pts;
    pictures[count] = pictures[i];
    pictures[count++].anchor = anchor;
  }
  if (!count) return ac_limit(detail,"AV2 view has no initial reset.");
  pictures[count-1].limit = ix->events[units-1].limit;
  ix->pub.count = count;
  ix->pub.rows = pictures;
  return VP9_VIDEO_COMPLETE;
}

static ac_status ac_open_view(FILE* file, enum av2_carrier_kind kind, uint64_t track, uint32_t view,
                              const struct av2_point* point, struct av2_carrier** out,
                              vp9_play_continue live, void* context, const char** detail) {
  if (!out || !detail) return VP9_VIDEO_ERROR;
  *out = NULL;
  *detail = NULL;
  AC_POLL();
  if (kind < AV2_ISO || kind > AV2_LE32 || (kind >= AV2_IVF && track))
    return ac_limit(detail,"Unsupported AV2 carrier or track.");
  if (point && (point->global_set > 16 || point->local_set > 16 ||
                point->global_index > 6 || point->local_index > 6))
    return ac_limit(detail,"Invalid AV2 operating point selection.");
  struct ac_index* ix = calloc(1,sizeof *ix);
  if (!ix) return ac_fail(detail,"Cannot allocate AV2 index.");
  ix->pub.kind = kind;
  ix->pub.view = view ? view : 1;
  ix->pub.point = point ? *point : (struct av2_point){16,0,16,0};
  ix->pub.layered = ix->pub.point.global_set < 16 || ix->pub.point.local_set < 16;
  ix->timing_layers = 1;
  ix->pub.primaries = ix->pub.transfer = ix->pub.matrix = 2;
  ix->pub.sar_num = ix->pub.sar_den = 1;
  ix->pub.display[0] = ix->pub.display[4] = 65536;
  ix->pub.display[8] = 1073741824;
  ac_status status = VP9_VIDEO_ERROR;
  if (!file_stamp(file,&ix->stamp) || ix->stamp.size > INT64_MAX || !ac_seek(file,0)) {
    *detail = "AV2 requires a stable seekable source.";
  } else if (kind == AV2_ISO) {
    bool stopped = false;
    const char* reason = NULL;
    mp4_index* mp = mp4_index_open_live(file,&reason,live,context,&stopped);
    if (mp) status = ac_iso(mp,ix,track,live,context,detail);
    else if (stopped) *detail = "AV2 request superseded.";
    else if (reason) status = ac_limit(detail,reason);
    else *detail = "Invalid AV2 MP4.";
    mp4_index_free(mp);
  } else if (kind == AV2_MKV) {
    status = ac_ebml(file,ix,track,live,context,detail);
  } else {
    struct ac_window* window = calloc(1,sizeof *window);
    if (!window) *detail = "Cannot allocate AV2 scan buffer.";
    else {
      window->file = file;
      window->size = ix->stamp.size;
      status = ac_raw(window,ix,live,context,detail);
      free(window->metadata);
      free(window);
    }
  }
  ix->pub.units = ix->pub.count;
  if (status == VP9_VIDEO_COMPLETE) status = ac_order(ix,live,context,detail);
  if (status == VP9_VIDEO_COMPLETE) {
    struct av2_carrier_reader* r = NULL;
    status = av2_carrier_begin(file,&ix->pub,0,&r,detail);
    if (status == VP9_VIDEO_COMPLETE) {
      const uint8_t* packet = NULL;
      size_t size = 0;
      r->opening = ix;
      status = av2_carrier_read(r,0,&packet,&size,live,context,detail);
      r->opening = NULL;
      if (status == VP9_VIDEO_COMPLETE) {
        if (!ix->pub.layered) ac_group_setup(ix,AC_U8(packet,size));
        ix->pub.max_width = r->max_width;
        ix->pub.max_height = r->max_height;
        if (!ix->pub.width) ix->pub.width = r->max_width;
        if (!ix->pub.height) ix->pub.height = r->max_height;
        if (kind == AV2_ISO) {
          ix->first = r->timing;
          ix->have_first = true;
        }
        if (ix->pub.layered || ix->open_entry) status = ac_pictures(ix,r,live,context,detail);
      }
    }
    av2_carrier_end(r);
  }
  if (status == VP9_VIDEO_COMPLETE && (!same_file(file,&ix->stamp) || !ac_live(live,context)))
    status = ac_fail(detail,"AV2 request superseded or source changed.");
  if (status == VP9_VIDEO_COMPLETE) *out = &ix->pub;
  else av2_carrier_free(&ix->pub);
  return status;
}

ac_status av2_carrier_open(FILE* file, enum av2_carrier_kind kind, uint64_t track,
                            struct av2_carrier** out, vp9_play_continue live, void* context,
                            const char** detail) {
  return ac_open_view(file,kind,track,0,NULL,out,live,context,detail);
}
#undef AC_PARSE
#undef AC_INIT
#undef AC_U8
#undef AC_POLL
