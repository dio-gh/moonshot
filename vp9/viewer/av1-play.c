// Connect the ordered AV1 host to the viewer's borrowed-picture callback.
// The VP9 decoder has its own reference state, index and reverse cache.
#include "av1-play.h"
#include "moon-trace.h"
#include "video-orient.h"
#ifdef WUFFS_AV1_EXTRACT
// The standalone AV1-only extractor uses the original callback names.
#define av1_play_extract_from_located vp9_play_extract_from_located
#define av1_play_extract_located vp9_play_extract_located
#endif
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "video-file.h"
#include "picture-costs.h"
#include "hdr-video.h"

enum {
  MAX_DISPLAYS = 4 * 1024 * 1024,
  MAX_ANCHORS = 256 * 1024,
  WINDOW_BYTES = 128 * 1024 * 1024,
  WINDOW_PICTURES = 120
};

typedef struct {
  struct vp9_packet_location location;
  uint64_t packet;
  uint64_t display;
  bool inband;  // Its packet carries the sequence header (else CodecPrivate's is active).
  // A forward keyframe (AV1 7.6.2 delayed random access point): location and
  // packet are its hidden KEY_FRAME's, display is the picture its key frame
  // dependent recovery point (show_existing_frame) shows, and recovery is that
  // packet. Packets between are dropped. Zero for a shown KEY_FRAME.
  uint64_t recovery;
} anchor;

typedef struct {
  int64_t pts;
  uint32_t bytes;
  // Zero means restart at the beginning. Otherwise one-based.
  uint32_t anchor;
} point;

struct av1_play_index {
  LONG references;
  struct video_file_stamp stamp;
  struct vp9_track_metadata track;
  struct vp9_video_timing timing;
  point* points;
  anchor* anchors;
  uint32_t* keyframes;
  size_t keyframe_count;
  size_t keyframe_capacity;
  size_t capacity;
  size_t anchor_count;
  size_t anchor_capacity;
  bool annex_b;
};

struct av1_reverse_cache {
  struct av1_play_index* index;
  uint64_t first;
  uint64_t through;
  unsigned stored;
  // Mutually exclusive with a reverse window. This worker alone owns it.
  struct av1_pending_seek* pending;
  struct vp9_play_frame pictures[WINDOW_PICTURES];
};

struct av1_bridge {
  char cost_types[16];  // --costs: the frame types of this temporal unit.
  unsigned cost_count;
  struct vp9_track_metadata track;
  struct vp9_packet_location location;
  uint8_t* oriented;
  size_t oriented_capacity;
  struct av1_play_index* scan;
  const struct av1_play_index* seek;
  vp9_play_display display;
  vp9_play_continue keep_going;
  void* context;
  const char* error;
  uint64_t next;
  uint64_t first;
  bool stopped;
  bool configured;
  bool header_seen;
  struct av1_reverse_cache** checkpoint;
  bool canceled;
  bool boundary;
  bool replay;
  uint64_t packet;
  int64_t packet_pts;
  size_t packet_bytes;
  bool inband;
  bool shown;
  // Index scans: the latest forward keyframe not yet shown, and the slots
  // still holding it.
  bool pending;
  uint8_t pending_slots;
  uint64_t pending_packet;
  struct vp9_packet_location pending_location;
  // Playing from a forward keyframe: packets after drop_from and before
  // drop_until are dropped, and no picture is shown before drop_until.
  bool dropping;
  uint64_t drop_from;
  uint64_t drop_until;
  // A seek by time (av1_play_seek_time): a window scan from the Cluster at
  // start_cluster stops after the first picture shown after until; playing
  // from a window index shows pictures numbered number_offset higher and
  // goes on past the window's end.
  bool from_cluster;
  uint64_t start_cluster;
  bool cue_only;
  bool windowed;
  size_t* window_budget;
  int64_t until;
  bool window_stop;
  bool window_play;
  uint64_t number_offset;
  // Metadata OBUs seen so far, and each temporal unit's colour state
  // (hdr.md section 2.5).
  struct hdr_latch latch;
  struct hdr_snapshots snapshots;
};
// The temporal host also defines entry points for the standalone benchmark
// and frame waves. This viewer uses only the ordered host and tile pool.
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#endif
#ifdef WUFFS_AV1_LEGACY_HOST
#include "av1_host.inc"
#else
#if defined(_WIN64) && defined(WUFFS_VIEWER_AV1) && !defined(WUFFS_AV1_EXTRACT)
#define AV1_PIXEL_LOANS
#endif
#define WUFFS_AV1_PLAYER
#include "av1_temporal.c"
#endif
#ifdef __clang__
#pragma clang diagnostic pop
#endif

#if defined(_WIN64) && !defined(AV1_PIXEL_LOANS)
void av1_play_enable_loans(void) {}
bool av1_play_pin(const uint8_t* samples, void** owner, void (**release)(void*)) {
  (void)samples;
  (void)owner;
  (void)release;
  return false;
}
#endif

#ifdef WUFFS_AV1_EXTRACT
// Kept in C so the console checker can use this build's exact Wuffs SHA-256
// without a second generated implementation or C++ standard-library ABI.
bool av1_digest(const void* src, size_t n, char* dst) {
  wuffs_sha256__hasher* h = wuffs_sha256__hasher__alloc();
  if (!h) return false;
  wuffs_sha256__hasher__update(h, wuffs_base__make_slice_u8((uint8_t*)src, n));
  wuffs_base__bitvec256 sum = wuffs_sha256__hasher__checksum_bitvec256(h);
  free(h);
  for (int i = 0; i < 4; ++i)
    if (snprintf(dst + 16 * i, 17, "%016" PRIx64, sum.elements_u64[3-i]) != 16) return false;
  return true;
}

#endif

static bool alive(void* opaque) {
  struct av1_bridge* b = opaque;
  return !b->stopped && (!b->keep_going || b->keep_going(b->context));
}

// Index scans so far: hidden KEY_FRAMEs (forward keyframes, shown later by
// show_existing_frame) and show_existing_frame headers (--seek-test).
volatile long av1_play_hidden_keys, av1_play_shown_existing, av1_play_forward_anchors;

// Only a shown, actual KEY_FRAME, or a forward keyframe once a later packet
// shows it, can be a new anchor. Do not infer this from
// SimpleBlock flags or the resolved type of a show_existing_frame command.
// Reopen a later block only if it installs a complete sequence header or the
// active sequence OBU is exactly the one we can reinstall from CodecPrivate.
static const char* on_header(sequence_host* host, uint64_t packet, int64_t pts, uint32_t type) {
  // on_display reads the active render dimensions and color metadata.
  // Enabling frame lookahead would require storing those with the surface.
  if (host->frames) return "AV1 viewer requires ordered presentation metadata.";
  struct av1_bridge* b = host->player;
  wuffs_av1__frame_prefix* r = host->reader;
  if (picture_costs_file && b->cost_count + 1 < sizeof b->cost_types) {
    char letter = type == FRAME_SHOW_EXISTING ? 'S' : type == FRAME_KEY ? 'K' :
                  type == FRAME_INTRA_ONLY ? 'I' : 'P';
    if (letter != 'S' && !wuffs_av1__frame_prefix__shown(r)) letter += 32;
    b->cost_types[b->cost_count++] = letter;
  }
  uint32_t w = wuffs_av1__frame_prefix__width(r);
  uint32_t h = wuffs_av1__frame_prefix__height(r);
  uint32_t depth = wuffs_av1__frame_prefix__bit_depth(r);
  MS_TRACE(AV1_HEADER, packet, pts, type, wuffs_av1__frame_prefix__shown(r));
  MS_TRACE(AV1_FORMAT, w, h, depth, b->scan != NULL);
#ifdef BRIDGE_LAYOUT
  uint32_t sx = wuffs_av1__frame_prefix__subsampling_x(r);
  uint32_t sy = wuffs_av1__frame_prefix__subsampling_y(r);
#else
  uint32_t sx = 1, sy = 1;
#endif
  if (!w || !h || w > 8192 || h > 8192 || (uint64_t)w * h > AV1_PLAY_PIXEL_LIMIT ||
      sx > 1 || sy > sx || (depth != 8 && depth != 10 && depth != 12)) {
    return "Viewer requires 8/10/12-bit AV1 up to 8192 x 4320 pixels.";
  }
  bool first = !b->header_seen;
  // One temporal unit can reconstruct a run of hidden references. Check
  // cancellation between them so a newer seek need only wait for the
  // current picture. process_packet already checked the first header.
  if (!first && !b->scan && !alive(b)) return "AV1 playback stopped.";
  b->header_seen = true;
#ifdef BRIDGE_PREROLL
  // Only an indexed seek has a known first presentation and per-picture
  // identity. Never consume a delayed random access preroll as a display.
  host->preroll = b->seek && !b->dropping && b->next < b->first;
#endif
  if (b->scan && type == FRAME_KEY && !wuffs_av1__frame_prefix__shown(r)) {
    InterlockedIncrement((volatile LONG*)&av1_play_hidden_keys);
  }
  if (b->scan && type == FRAME_SHOW_EXISTING) InterlockedIncrement((volatile LONG*)&av1_play_shown_existing);
  // Forward keyframes (AV1 7.6.2): a hidden, showable KEY_FRAME that is the
  // first frame of a packet carrying the sequence header, until the first
  // frame of a later packet shows it (show_existing_frame of a slot that
  // still holds it). Any shown KEY_FRAME refreshes every slot.
  bool recovery = false;
  if (b->scan) {
    bool shown_key = wuffs_av1__frame_prefix__resolved_frame_type(r) == FRAME_KEY &&
                     wuffs_av1__frame_prefix__shown(r);
    if (b->pending && type == FRAME_SHOW_EXISTING && first && shown_key &&
        wuffs_av1__frame_prefix__existing_slot(r) < 8 &&
        (b->pending_slots >> wuffs_av1__frame_prefix__existing_slot(r)) & 1) {
      recovery = true;
    }
    if (shown_key) {
      b->pending = recovery;  // Kept for the anchor below, then cleared.
    } else if (type != FRAME_SHOW_EXISTING && b->pending) {
      b->pending_slots &= (uint8_t)~wuffs_av1__frame_prefix__refresh_flags(r);
      b->pending = b->pending_slots != 0;
    }
    if (first && b->inband && type == FRAME_KEY && !wuffs_av1__frame_prefix__shown(r) &&
        wuffs_av1__frame_prefix__showable(r) && (wuffs_av1__frame_prefix__refresh_flags(r) & 255)) {
      b->pending = true;
      b->pending_slots = (uint8_t)wuffs_av1__frame_prefix__refresh_flags(r);
      b->pending_packet = packet;
      b->pending_location = b->location;
    }
  }
  if (!wuffs_av1__frame_prefix__shown(r)) return NULL;
  // AVIF 2.2.2. Compare the output extent, before any presentation
  // transform, not the sequence maximum or the render dimensions.
  if (b->track.item_width && (b->track.item_width != w || b->track.item_height != h)) {
    return "AVIF item dimensions disagree with the AV1 picture.";
  }
  if (b->shown) return "Multiple shown pictures in one AV1 packet are unsupported.";
  b->shown = true;
  struct av1_play_index* idx = b->scan;
#ifdef BRIDGE_PREROLL
  if (host->preroll) {
    // Keep the ordinary on_display checks, including presentations backed
    // by a prior slot. The frame reader has already resolved its layout.
    uint32_t bytes = (w * h + 2 * ((w + sx) >> sx) * ((h + sy) >> sy)) * (depth == 8 ? 1 : 2);
    uint64_t n = b->next;
    if (n >= b->seek->timing.count || b->seek->points[n].pts != pts ||
        b->seek->points[n].bytes != bytes) return "AV1 source changed since it was indexed.";
    b->next++;
    MS_TRACE(AV1_OUTPUT, n, pts, bytes, b->first);
    return NULL;
  }
#endif
  if (!idx) return NULL;
  uint64_t n = idx->timing.count;
  if (n && pts < idx->points[n - 1].pts) return "Cannot index decreasing AV1 display timestamps.";
  if (n == idx->capacity) {
    if (n >= MAX_DISPLAYS) return "AV1 seek index exceeds its picture limit.";
    size_t count = n ? n * 2 : 256;
    point* data = realloc(idx->points, count * sizeof(*data));
    if (!data) return "Cannot allocate AV1 display index.";
    idx->capacity = count;
    idx->points = data;
  }
  // A temporary time-seek window needs anchors, never the navigation list.
  if (type == FRAME_KEY && !b->windowed) {
    // A shown coded key can be a navigation target even if we must replay
    // earlier packets to restore the sequence header or packet state.
    if (idx->keyframe_count == idx->keyframe_capacity) {
      size_t count = idx->keyframe_capacity ? idx->keyframe_capacity * 2 : 32;
      uint32_t* data = realloc(idx->keyframes, count * sizeof(*data));
      if (!data) return "Cannot allocate AV1 keyframe index.";
      idx->keyframe_capacity = count;
      idx->keyframes = data;
    }
    idx->keyframes[idx->keyframe_count++] = (uint32_t)n;
  }
  bool private_sequence = first && type == FRAME_KEY && !b->inband && b->track.private_size > 4 &&
      host->sequence_size == b->track.private_size - 4 &&
      !memcmp(host->sequence.data, b->track.private_data + 4, host->sequence_size);
  if (first && (b->inband || private_sequence) && type == FRAME_KEY &&
      idx->anchor_count < MAX_ANCHORS) {
    if (idx->anchor_count == idx->anchor_capacity) {
      size_t count = idx->anchor_count ? idx->anchor_count * 2 : 32;
      anchor* data = realloc(idx->anchors, count * sizeof(*data));
      if (!data) return "Cannot allocate AV1 restart index.";
      idx->anchor_capacity = count;
      idx->anchors = data;
    }
    idx->anchors[idx->anchor_count++] = (anchor){b->location, packet, n, b->inband, 0};
  } else if (recovery && idx->anchor_count < MAX_ANCHORS) {
    if (idx->anchor_count == idx->anchor_capacity) {
      size_t count = idx->anchor_count ? idx->anchor_count * 2 : 32;
      anchor* data = realloc(idx->anchors, count * sizeof(*data));
      if (!data) return "Cannot allocate AV1 restart index.";
      idx->anchor_capacity = count;
      idx->anchors = data;
    }
    idx->anchors[idx->anchor_count++] = (anchor){b->pending_location, b->pending_packet, n, true,
                                                 packet};
    InterlockedIncrement((volatile LONG*)&av1_play_forward_anchors);
  }
  if (recovery) b->pending = false;
  uint32_t bytes = (w * h + 2 * ((w + sx) >> sx) * ((h + sy) >> sy)) * (depth == 8 ? 1 : 2);
  idx->points[n] = (point){pts, bytes, (uint32_t)idx->anchor_count};
  idx->timing.count = n + 1;
  if (b->windowed && pts > b->until) {
    b->window_stop = true;
    b->stopped = true;
  }
  return NULL;
}

// The HDR metadata and colour code points in force for a temporal unit:
// metadata OBUs read so far (each payload once, when the reader's count
// moves) and the active sequence header's colour description.
static struct hdr_snapshot* unit_colour(struct av1_bridge* b, wuffs_av1__frame_prefix* reader,
                                        int64_t pts) {
  uint32_t mdcv_seen = wuffs_av1__frame_prefix__hdr_mdcv_count(reader);
  uint32_t cll_seen = wuffs_av1__frame_prefix__hdr_cll_count(reader);
  if (mdcv_seen != b->latch.av1_mdcv_seen || cll_seen != b->latch.av1_cll_seen) {
    uint8_t mdcv[24], cll[4];
    for (uint32_t i = 0; i < 24; ++i) mdcv[i] = wuffs_av1__frame_prefix__hdr_mdcv_byte(reader, i);
    for (uint32_t i = 0; i < 4; ++i) cll[i] = wuffs_av1__frame_prefix__hdr_cll_byte(reader, i);
    hdr_latch_av1(&b->latch, mdcv_seen != b->latch.av1_mdcv_seen ? mdcv : NULL,
                  cll_seen != b->latch.av1_cll_seen ? cll : NULL);
    b->latch.av1_mdcv_seen = mdcv_seen;
    b->latch.av1_cll_seen = cll_seen;
  }
  struct hdr_snapshot* s = hdr_snapshot_store(&b->snapshots, (uint64_t)pts, &b->latch);
  s->transfer = wuffs_av1__frame_prefix__viewer_transfer(reader);
  s->primaries = wuffs_av1__frame_prefix__viewer_primaries(reader);
  s->matrix = (uint32_t)wuffs_av1__frame_prefix__viewer_matrix(reader);
  s->range = wuffs_av1__frame_prefix__viewer_range(reader);
  return s;
}

static void on_unit_colour(sequence_host* host, int64_t pts) {
  // Index scans still parse metadata OBUs, but have no display callback.
  // Actual preroll must latch every update, including on hidden pictures.
  if (!host->scan) unit_colour(host->player, host->reader, pts);
}

static bool on_display(sequence_host* host, int current, int64_t pts) {
  struct av1_bridge* b = host->player;
  if (b->dropping) return true;  // Before a forward keyframe's recovery point.
  uint64_t index = b->next++;
  const sequence_picture* picture = &host->pictures[current];
#ifdef BRIDGE_GRAIN
  wuffs_base__slice_u8 pixels = host->visible;
#else
  wuffs_base__slice_u8 pixels = picture_bytes(&host->pixels, current);
#endif
  bool beyond = b->window_play && index >= b->seek->timing.count;
  if (b->seek && !beyond && (index >= b->seek->timing.count || b->seek->points[index].pts != pts ||
                             b->seek->points[index].bytes != pixels.len)) {
    b->error = "AV1 source changed since it was indexed.";
    return false;
  }
  MS_TRACE(AV1_OUTPUT, index, pts, pixels.len, b->first);
  if (index < b->first) return true;
  wuffs_av1__frame_prefix* reader = host->reader;
#ifdef BRIDGE_LAYOUT
  unsigned layout = picture->layout;
#else
  unsigned layout = 0;
#endif
  const struct vp9_container_color* metadata = &b->track.color;
  // The state of the temporal unit that shows this picture (recorded before
  // its first frame OBU), or the newest for a host that records none.
  const struct hdr_snapshot* unit = hdr_snapshot_find(&b->snapshots, (uint64_t)pts);
  if (!unit) unit = unit_colour(b, reader, pts);
  uint32_t transfer = hdr_effective_code(HDR_CODE_TRANSFER, unit->transfer, metadata->transfer);
  uint32_t primaries = hdr_effective_code(HDR_CODE_PRIMARIES, unit->primaries, metadata->primaries);
  struct vp9_hdr_metadata container_hdr, hdr;
  hdr_container_metadata(&b->track.hdr, &container_hdr);
  hdr_effective_metadata(&unit->latch.metadata, &container_hdr, &hdr);
  unsigned full = unit->range;
  uint64_t matrix = hdr_effective_code(HDR_CODE_MATRIX, unit->matrix, metadata->matrix);
  unsigned space;
  switch (matrix) {
    case 0:
      if (layout != 2 || !full) {
        b->error = "AV1 identity display requires full-range 4:4:4.";
        return false;
      }
      space = 7;  // Coded G, B, R plane order.
      break;
    case 1: space = 2; break;  // BT.709
    case 2: space = picture->height >= 720 ? 2 : 1; break;
    case 5: case 6: space = 1; break;
    case 7: space = 4; break;
    case 9: space = 5; break;  // BT.2020 non-constant luminance
    // FCC and YCgCo: the exact conversion of hdr.md (spaces 8 and 9).
    case 4: space = 8; break;
    case 8: space = 9; break;
    case 12:
      if (primaries != 1 && primaries != 9) {
        b->error = "AV1 chromaticity-derived conversion needs BT.709 or BT.2020 primaries.";
        return false;
      }
      space = 10;
      break;
    default: b->error = "Unsupported AV1 display matrix."; return false;
  }
  struct vp9_play_frame frame = {
    .i420 = pixels.ptr, .width = picture->width, .height = picture->height,
    .stride = picture->width, .storage_height = picture->height,
    .render_width = wuffs_av1__frame_prefix__render_width(reader),
    .render_height = wuffs_av1__frame_prefix__render_height(reader),
    .color_space = space, .color_range = full, .layout = layout,
    .timestamp_ns = pts, .index = index + b->number_offset, .depth = picture->depth, .bytes = pixels.len,
    .transfer = transfer, .primaries = primaries, .matrix = (uint32_t)matrix, .hdr = hdr,
  };
  // Do not transform the reference surfaces, including shown-again frames.
  // Retain a single packed scratch picture only for non-identity tracks.
  const int8_t* orient = b->track.orient;
  if (video_needs_orientation(orient, layout)) {
    unsigned cell = frame.depth == 8 ? 1 : 2;
    unsigned w = frame.width, h = frame.height;
    unsigned cw = layout == 2 ? w : (w + 1) / 2;
    unsigned ch = layout == 0 ? (h + 1) / 2 : h;
    size_t luma = (size_t)w * h * cell, chroma = (size_t)cw * ch * cell;
    if (frame.bytes != luma + 2 * chroma) {
      b->error = "Unexpected AV1 display plane lengths.";
      return false;
    }
    if (frame.bytes > b->oriented_capacity) {
      uint8_t* data = realloc(b->oriented, frame.bytes);
      if (!data) {
        b->error = "Cannot allocate an oriented AV1 picture.";
        return false;
      }
      b->oriented = data;
      b->oriented_capacity = frame.bytes;
    }
    video_orient_plane(b->oriented, frame.i420, (size_t)w * cell, w, h, cell, orient, false);
    for (unsigned plane = 0; plane < 2; ++plane) {
      size_t at = luma + plane * chroma;
      video_orient_plane(b->oriented + at, frame.i420 + at, (size_t)cw * cell, cw, ch,
                         cell, orient, false);
    }
    frame.i420 = b->oriented;
    if (orient[1]) video_swap_display_axes(&frame);
  }
#ifdef AV1_PIXEL_LOANS
  if (host->pixels.loans && !host->grain[current][0] && !hdr_frame_converts(&frame)) {
    struct av1_pixel_cell* cell = &host->pixels.loans->cells[host->pixels.physical[current]];
    if (frame.i420 == cell->samples) av1_offered = cell;
  }
#endif
  MS_TRACE(AV1_DISPLAY, frame.index, pts, frame.width, frame.height);
  bool displayed = b->display(b->context, &frame);
#ifdef AV1_PIXEL_LOANS
  av1_offered = NULL;
#endif
  if (displayed) return true;
  b->stopped = true;
  return false;
}

// A superseding seek can consume a *completed* prefix of the same
// decode interval. No parallel readers, borrowed packet or frame leases.
// Park only before publication, and only between successive packets.
struct av1_pending_seek {
  sequence_host host;
  struct hdr_latch latch;
  struct hdr_snapshots snapshots;
  struct vp9_packet_location location;
  uint64_t packet;
  int64_t pts;
  size_t bytes;
  uint64_t next;
  uint32_t anchor;
};

static void discard_av1_host(sequence_host* host) {
  free(host->reader);
  free(host->sequence.data);
  free(host->key_input.data);
#ifdef WUFFS_VIEWER_IVF
  free(host->annex_packet.data);
#endif
  free(host->work.data);
#ifdef BRIDGE_GRAIN
  free(host->display.data);
  free(host->synth);
#endif
  release_picture_bank(&host->pixels);
  release_picture_bank(&host->motion);
}

static bool park_pending_seek(sequence_host* h, struct av1_bridge* b) {
  if (!b->checkpoint || *b->checkpoint || !b->seek || !b->canceled || !b->boundary ||
      b->stopped || b->error || h->error || !b->configured ||
      h->frames || h->recovery_slots || h->delayed_start || b->dropping || b->next > b->first) {
    return false;
  }
  const struct av1_play_index* idx = b->seek;
  uint32_t anchor_number = idx->points[b->first].anchor;
  if (!anchor_number) return false;
  const anchor* a = &idx->anchors[anchor_number - 1];
  if (a->recovery || b->next <= a->display || b->packet < a->packet) return false;
  struct av1_reverse_cache* cache = calloc(1, sizeof(*cache));
  if (!cache) return false;
  struct av1_pending_seek* save = malloc(sizeof(*save));
  if (!save) {
    free(cache);
    return false;
  }
  save->host = *h;
  save->host.player = NULL;
  save->snapshots = b->snapshots;
  save->latch = b->latch;
  save->location = b->location;
  save->packet = b->packet;
  save->pts = b->packet_pts;
  save->bytes = b->packet_bytes;
  save->next = b->next;
  save->anchor = anchor_number;
  av1_play_index_retain((struct av1_play_index*)idx);
  cache->index = (struct av1_play_index*)idx;
  cache->pending = save;
  *b->checkpoint = cache;
  return true;
}

static bool take_pending_seek(sequence_host* h, struct av1_bridge* b) {
  if (!b->checkpoint || !*b->checkpoint) return false;
  struct av1_reverse_cache* cache = *b->checkpoint;
  struct av1_pending_seek* p = cache->pending;
  bool use = p && b->seek == cache->index && p->next <= b->first &&
      b->seek->points[b->first].anchor == p->anchor && p->host.threads == h->threads;
  if (use) {
    // run checked the file identity and ordinal before this transfer.
    *h = p->host;
    h->player = b;
    b->configured = true;
    b->replay = true;
    b->boundary = true;
    b->next = p->next;
    b->location = p->location;
    b->packet = p->packet;
    b->packet_pts = p->pts;
    b->packet_bytes = p->bytes;
    b->track = b->seek->track;
    b->snapshots = p->snapshots;
    b->latch = p->latch;
    cache->pending = NULL;
    free(p);
  }
  av1_reverse_cache_clear(b->checkpoint);
  return use;
}

#ifdef WUFFS_VIEWER_IVF
// Some writers wrap an entire Annex B temporal unit in a record. Give
// ordinary AV1 priority. Only change framing at the very first record,
// after its low-overhead OBU prefix fails and a full nested Annex B
// parse succeeds. Indexed seeks reuse this decision, even for small
// records that would be ambiguous in isolation.
static bool av1_ivf_packet(sequence_host* host, wuffs_base__slice_u8* input, uint64_t packet) {
  struct av1_bridge* b = host->player;
  if (!packet && !b->seek) {
    wuffs_av1__obu_framer framer;
    init_framer(&framer);
    if (!wuffs_av1__obu_framer__next(&framer, *input, 0).repr) return true;
  } else if (b->seek ? !b->seek->annex_b : !host->annex_packet.data) {
    return true;
  }
  if (!reserve_bytes(&host->annex_packet, input->len)) {
    b->error = "Cannot allocate the AV1 Annex B packet buffer.";
    return false;
  }
  wuffs_base__slice_u8 dst = wuffs_base__make_slice_u8(host->annex_packet.data, input->len);
  wuffs_av1__annex_b_reader adapter;
  if (wuffs_av1__annex_b_reader__initialize(&adapter, sizeof adapter, WUFFS_VERSION, 0).repr ||
      wuffs_av1__annex_b_reader__record(&adapter, *input, dst, !packet).repr) {
    b->error = "Invalid AV1 temporal unit in IVF.";
    return false;
  }
  if (b->scan) b->scan->annex_b = true;
  *input = wuffs_base__make_slice_u8(dst.ptr,
      (size_t)wuffs_av1__annex_b_reader__packet_size(&adapter));
  return true;
}
#endif

static bool process_packet(void* opaque, uint8_t* data, size_t size, uint64_t packet,
                           int64_t pts, const struct vp9_packet_location* location) {
  sequence_host* host = opaque;
  struct av1_bridge* b = host->player;
  if (!alive(b)) {
    b->canceled = true;
    return false;
  }
  if (b->replay) {
    // The restart point is the fully consumed packet. Reopen through
    // the same checked demuxer and continue at its successor.
    if (packet != b->packet || pts != b->packet_pts || size != b->packet_bytes ||
        location->offset != b->location.offset || location->sample != b->location.sample ||
        location->track != b->location.track || location->lace != b->location.lace) {
      b->error = "AV1 source changed since it was indexed.";
      return false;
    }
    b->replay = false;
    return true;
  }
  b->boundary = false;
  if (b->windowed && (packet >= 16384 || b->scan->timing.count >= 16384)) return false;
  if (!b->configured) {
    size_t n = b->track.private_size;
    // The av1C record is checked by Wuffs, as the MP4 path checks it.
    if (n && (n > sizeof(b->track.private_data) ||
              !wuffs_av1__frame_prefix__av1c_ok(
                  host->reader, wuffs_base__make_slice_u8(b->track.private_data, n)))) {
      b->error = "Invalid AV1 CodecPrivate configuration.";
      return false;
    }
    if (n > 4 && !sequence_packet(host, wuffs_base__make_slice_u8(
            b->track.private_data + 4, n - 4), 0, 0, true)) return false;
    b->configured = true;
  }
  MS_TRACE(AV1_PACKET, packet, pts, size, b->dropping);
  if (b->dropping) {
    if (packet > b->drop_from && packet < b->drop_until) return true;
    if (packet >= b->drop_until) b->dropping = false;
  }
  b->location = *location;
  b->header_seen = b->shown = b->inband = false;
  b->cost_count = 0;
  double begin = picture_costs_file ? picture_costs_now() : 0;
  wuffs_base__slice_u8 input = wuffs_base__make_slice_u8(data, size);
#ifdef WUFFS_VIEWER_IVF
  if (location->ivf && !av1_ivf_packet(host, &input, packet)) return false;
#endif
  bool okay = sequence_packet(host, input, packet, pts, false);
  if (picture_costs_file) {
    b->cost_types[b->cost_count] = 0;
    picture_costs_note('a', b->cost_count ? b->cost_types : "-", size, picture_costs_now() - begin);
  }
  if (okay && b->checkpoint && b->seek && b->next <= b->first) {
    b->packet = packet;
    b->packet_pts = pts;
    b->packet_bytes = size;
    b->boundary = true;
  }
  return okay;
}

static bool active_host(void* opaque) {
  struct av1_bridge* b = ((sequence_host*)opaque)->player;
  if (alive(b)) return true;
  b->canceled = true;
  return false;
}

static bool capture_picture(void* opaque, const struct vp9_play_frame* f);

static enum vp9_video_result run(FILE* source, unsigned threads, struct av1_bridge* b,
                                 const char** detail) {
  *detail = "Could not read the AV1 WebM track.";
  if (!source || (!b->scan && !b->display) || !threads || threads > AV1_MAX_TILE_THREADS ||
      (b->seek && b->first >= b->seek->timing.count) || (!b->seek && b->first)) {
    *detail = "Invalid AV1 playback range.";
    return VP9_VIDEO_ERROR;
  }
  if (b->seek && !same_file(source, &b->seek->stamp)) {
    *detail = "WebM changed since the AV1 presentation index was built.";
    return VP9_VIDEO_ERROR;
  }
  sequence_host host = {.threads = threads, .player = b, .scan = b->scan != NULL};
  if (!take_pending_seek(&host, b)) {
    host.reader = wuffs_av1__frame_prefix__alloc();
    for (uint32_t i = 0; i < SEQUENCE_SLOTS; i++) host.slots[i] = -1;
  }
#ifdef BRIDGE_LAYOUT
  host.layout_output = true;
#endif
  if (!host.reader) {
    *detail = "Could not allocate the AV1 reader.";
    return VP9_VIDEO_ERROR;
  }
#ifdef AV1_PIXEL_LOANS
  // Hide any outer display callback during nested reads. A reverse
  // capture owns its own copies and never offers a clean reference.
  struct av1_pixel_cell* outer = av1_offered;
  bool enabled = av1_loans_enabled;
  av1_offered = NULL;
  if (b->display == capture_picture) av1_loans_enabled = false;
#endif
  uint32_t start = b->seek ? b->seek->points[b->first].anchor : 0;
  MS_TRACE(AV1_BEGIN, b->first, threads, start, b->scan != NULL);
  enum vp9_video_result result = VP9_VIDEO_ERROR;
  if (b->replay) {
    MS_TRACE(AV1_RESTART, b->next, b->packet, b->location.offset, 0);
    struct vp9_packet_location resume = b->location;
    result = av1_play_extract_from_located(source, &resume, b->packet, process_packet,
                                           active_host, &host);
  } else if (start) {
    const anchor* a = &b->seek->anchors[start - 1];
    MS_TRACE(AV1_RESTART, a->display, a->packet, a->location.offset, a->recovery);
    b->next = a->display;
    b->track = b->seek->track;
    if (a->recovery) {
      host.delayed_start = true;
      b->dropping = true;
      b->drop_from = a->packet;
      b->drop_until = a->recovery;
    }
    result = av1_play_extract_from_located(source, &a->location, a->packet, process_packet,
                                           active_host, &host);
  } else if (b->from_cluster && !b->seek) {
    MS_TRACE(AV1_CLUSTER, b->start_cluster, b->cue_only, b->first, 0);
    result = (b->cue_only ? viewer_extract_located_in_cluster
                          : viewer_extract_located_from_cluster)(
        source, true, b->start_cluster, process_packet, active_host, &host, &b->track, b->window_budget);
  } else if (!b->seek || !_fseeki64(source, 0, SEEK_SET)) {
    result = av1_play_extract_located(source, process_packet, active_host, &host, &b->track);
  }
  if (b->error) *detail = b->error;
  else if (host.error) *detail = host.error;
  else if (b->track.extraction_error) *detail = b->track.extraction_error;
  else if (result == VP9_VIDEO_NO_TRACK) *detail = "No AV1 video track.";
#ifdef BRIDGE_RECOVERY
  if (result == VP9_VIDEO_COMPLETE && host.recovery_slots) {
    result = VP9_VIDEO_ERROR;
    *detail = "Missing delayed AV1 key recovery frame at EOF.";
  }
#endif
  if (result == VP9_VIDEO_COMPLETE && b->seek && !b->window_play && b->next != b->seek->timing.count) {
    result = VP9_VIDEO_ERROR;
    *detail = "AV1 source ended before the indexed display count.";
  }
  MS_TRACE(AV1_END, result, b->next, b->stopped, b->error != NULL);
  av1_tile_pool_destroy(host.tile_pool);
  free(b->oriented);
  b->oriented = NULL;
  b->oriented_capacity = 0;
  host.tile_pool = NULL;
  if (result != VP9_VIDEO_ERROR || !park_pending_seek(&host, b)) discard_av1_host(&host);
#ifdef AV1_PIXEL_LOANS
  av1_offered = outer;
  av1_loans_enabled = enabled;
#endif
  return result;
}

void av1_play_index_retain(struct av1_play_index* idx) {
  if (idx) InterlockedIncrement(&idx->references);
}

void av1_play_index_release(struct av1_play_index* idx) {
  if (idx && InterlockedDecrement(&idx->references) == 0) {
    free(idx->anchors);
    free(idx->keyframes);
    free(idx->points);
    free(idx);
  }
}

enum vp9_video_result av1_play_build_index(FILE* source, struct av1_play_index** out,
    vp9_play_continue keep_going, void* context, const char** detail) {
  *out = NULL;
  struct video_file_stamp stamp;
  if (!file_stamp(source, &stamp) || _ftelli64(source) != 0) {
    *detail = "AV1 indexed playback requires a regular file at its beginning.";
    return VP9_VIDEO_ERROR;
  }
  struct av1_play_index* idx = calloc(1, sizeof(*idx));
  if (!idx) {
    *detail = "Cannot allocate AV1 index.";
    return VP9_VIDEO_ERROR;
  }
  idx->references = 1;
  idx->stamp = stamp;
  struct av1_bridge b = {.scan = idx, .keep_going = keep_going, .context = context};
  enum vp9_video_result result = run(source, 1, &b, detail);
  if (result == VP9_VIDEO_COMPLETE && !same_file(source, &idx->stamp)) {
    *detail = "WebM changed while building the AV1 presentation index.";
    result = VP9_VIDEO_ERROR;
  }
  if (result != VP9_VIDEO_COMPLETE || !alive(&b)) {
    av1_play_index_release(idx);
    return result == VP9_VIDEO_COMPLETE ? VP9_VIDEO_ERROR : result;
  }
  idx->track = b.track;
  uint64_t n = idx->timing.count;
  if (n) {
    int64_t last = idx->points[n - 1].pts;
    uint64_t duration = idx->track.default_duration_ns;
    if (!duration && n > 1) duration = (uint64_t)last - (uint64_t)idx->points[n - 2].pts;
    if (!duration || duration > INT64_MAX) duration = 33333333;
    idx->timing.first_pts_ns = idx->points[0].pts;
    idx->timing.end_pts_ns = last > INT64_MAX - (int64_t)duration ? INT64_MAX : last + (int64_t)duration;
  }
  *out = idx;
  return VP9_VIDEO_COMPLETE;
}

enum vp9_video_result av1_play_scan_video(FILE* source, struct vp9_video_timing* timing,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct av1_play_index* idx = NULL;
  enum vp9_video_result result = av1_play_build_index(source, &idx, keep_going, context, detail);
  if (idx) *timing = idx->timing;
  av1_play_index_release(idx);
  return result;
}

enum vp9_video_result av1_play_count_video(FILE* source, uint64_t* count,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct vp9_video_timing timing = {0};
  enum vp9_video_result result = av1_play_scan_video(source, &timing, keep_going, context, detail);
  if (result == VP9_VIDEO_COMPLETE) *count = timing.count;
  return result;
}

bool av1_play_index_timing(const struct av1_play_index* idx, struct vp9_video_timing* timing) {
  if (!idx || !timing) return false;
  *timing = idx->timing;
  return true;
}

bool av1_play_index_adjacent_keyframe(const struct av1_play_index* index,
    uint64_t current_frame, bool next, uint64_t* frame) {
  if (!index || current_frame >= index->timing.count || !frame) return false;
  const uint64_t boundary = current_frame + next;
  size_t lo = 0, hi = index->keyframe_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (index->keyframes[mid] < boundary) lo = mid + 1;
    else hi = mid;
  }
  if (next ? lo == index->keyframe_count : lo == 0) return false;
  *frame = index->keyframes[next ? lo : lo - 1];
  return true;
}

bool av1_play_index_frame_at_time(const struct av1_play_index* idx, int64_t pts, uint64_t* frame) {
  if (!idx || !idx->timing.count || !frame) return false;
  uint64_t lo = 0, hi = idx->timing.count;
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    if (idx->points[mid].pts <= pts) lo = mid + 1;
    else hi = mid;
  }
  *frame = lo ? lo - 1 : 0;
  return true;
}

bool av1_play_index_frame_interval(const struct av1_play_index* idx, uint64_t frame,
                                   int64_t* pts, int64_t* end_ns) {
  if (!idx || frame >= idx->timing.count || !pts || !end_ns) return false;
  *pts = idx->points[frame].pts;
  *end_ns = frame + 1 < idx->timing.count ? idx->points[frame + 1].pts : idx->timing.end_pts_ns;
  return true;
}

// ---------------- Seeking by time without an index

static void window_free(struct av1_play_index* idx) {
  free(idx->points);
  free(idx->anchors);
  free(idx->keyframes);
  memset(idx, 0, sizeof *idx);
}

// The index's view of the pictures from the Cluster at cluster (zero: the
// first) through the first shown after until: on_header's own anchor rules
// (a packet whose first frame header is a shown KEY_FRAME with a usable
// sequence header, or a forward keyframe), so keys that are not the first
// frame of their packet and INTRA_ONLY frames never become restarts here
// either.
static bool window(FILE* source, uint64_t cluster, int64_t until, struct av1_play_index* idx,
                   uint64_t* track, vp9_play_continue keep_going, void* context, size_t* budget,
                   bool cue_only) {
  window_free(idx);
  idx->references = 1;
  if (_fseeki64(source, 0, SEEK_SET) || !file_stamp(source, &idx->stamp)) return false;
  struct av1_bridge b = {.scan = idx, .keep_going = keep_going, .context = context,
                         .from_cluster = true, .start_cluster = cluster, .windowed = true,
                         .until = until, .window_budget = budget, .cue_only = cue_only};
  const char* detail;
  enum vp9_video_result result = run(source, 1, &b, &detail);
  idx->track = b.track;
  if (track) *track = b.location.track;
  return (result == VP9_VIDEO_COMPLETE || (b.window_stop && !b.error)) && idx->timing.count;
}

bool av1_play_seek_probe(FILE* source, uint64_t* track, int64_t* first_pts,
                         vp9_play_continue keep_going, void* context) {
  struct av1_play_index idx = {0};
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  bool okay = window(source, 0, INT64_MIN, &idx, track, keep_going, context, &budget, false);
  if (okay) *first_pts = idx.points[0].pts;
  window_free(&idx);
  return okay && *track;
}

bool av1_play_validate_cue(FILE* source, uint64_t track, const struct viewer_cue* cue,
                           vp9_play_continue keep_going, void* context) {
  if (!source || !track || !cue || !cue->cluster || cue->time_ns < 0 ||
      (keep_going && !keep_going(context))) return false;
  struct av1_play_index idx = {0};
  size_t budget = VIEWER_SEEK_PROBE_BYTES;
  bool okay = window(source, cue->cluster, cue->time_ns - 1, &idx, NULL,
                     keep_going, context, &budget, true);
  if (okay) {
    uint64_t n = idx.timing.count - 1;
    const anchor* a = idx.anchor_count ? &idx.anchors[idx.anchor_count - 1] : NULL;
    // The restart must be the nominated display itself. A CodecPrivate
    // sequence can have changed since the beginning, and a forward key
    // requires an independently established recovery interval.
    okay = idx.points[n].pts == cue->time_ns && a && a->display == n &&
           a->inband && !a->recovery && a->location.track == track;
  }
  window_free(&idx);
  return okay && (!keep_going || keep_going(context));
}

bool av1_play_index_restart_offset(const struct av1_play_index* idx, int64_t time_ns,
                                   uint64_t* offset) {
  uint64_t frame;
  if (!av1_play_index_frame_at_time(idx, time_ns, &frame)) return false;
  uint32_t a = idx->points[frame].anchor;
  *offset = a ? idx->anchors[a - 1].location.offset : 0;
  return true;
}

enum vp9_video_result av1_play_seek_time(FILE* source, unsigned threads,
    const struct viewer_cue* cues, size_t cue_count, int64_t time_ns, uint64_t number_base,
    struct viewer_seek_info* info, vp9_play_display display, vp9_play_continue keep_going,
    void* context, const char** detail) {
  if (!cues || !cue_count || !display) {
    *detail = "Invalid AV1 seek request.";
    return VP9_VIDEO_ERROR;
  }
  size_t lo = 0, hi = cue_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (cues[mid].time_ns <= time_ns) lo = mid + 1;
    else hi = mid;
  }
  // The AV1 index restarts at the latest anchor at or before the picture.
  // Pictures are timed in decoding order (the index refuses decreasing
  // times), so a window from a Cluster holds every anchor between it and the
  // picture: the latest there is the index's once one exists. An anchor
  // whose packet lacks the sequence header relies on CodecPrivate's being
  // active, which only a window from the first Cluster knows for sure.
  struct av1_play_index idx = {0};
  uint64_t target = 0;
  bool found = false, proven = false;
  size_t budget = VIEWER_SEEK_PLAN_BYTES;
  for (size_t back = 1; !found && back <= VIEWER_SEEK_WINDOWS; ++back) {
    if (!budget || lo < back || (keep_going && !keep_going(context))) break;
    MS_TRACE(AV1_WINDOW, time_ns, cues[lo - back].cluster, budget, back);
    bool from_start = !cues[lo - back].cluster;
    if (!window(source, from_start ? 0 : cues[lo - back].cluster, time_ns, &idx, NULL,
                keep_going, context, &budget, false)) {
      if (from_start) break;
      continue;
    }
    if (!av1_play_index_frame_at_time(&idx, time_ns, &target)) break;
    if (idx.points[target].pts > time_ns && !from_start) continue;  // Before the window.
    uint32_t a = idx.points[target].anchor;
    if (a || from_start) {
      found = true;
      proven = from_start || idx.anchors[a - 1].inband;
    }
    if (from_start) break;
  }
  MS_TRACE(AV1_WINDOW_RESULT, time_ns, target, found, proven);
  if (info) {
    uint32_t a = found ? idx.points[target].anchor : 0;
    info->restart_offset = a ? idx.anchors[a - 1].location.offset : 0;
    info->proven = proven;
  }
  if (!found) {
    window_free(&idx);
    *detail = "Cannot plan an AV1 seek from the Cues.";
    return VP9_VIDEO_ERROR;
  }
  if (_fseeki64(source, 0, SEEK_SET)) {
    window_free(&idx);
    *detail = "Cannot read the Matroska file.";
    return VP9_VIDEO_ERROR;
  }
  // A window from the first Cluster without an anchor restarts at the
  // beginning, as the index does.
  struct av1_bridge b = {.seek = &idx, .first = target, .display = display,
                         .keep_going = keep_going, .context = context, .window_play = true,
                         .number_offset = number_base - target};
  enum vp9_video_result result = run(source, threads, &b, detail);
  window_free(&idx);
  return result;
}

enum vp9_video_result av1_play_webm_from(FILE* source, unsigned threads,
    const struct av1_play_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct av1_bridge b = {.seek = idx, .first = first, .display = display,
                         .keep_going = keep_going, .context = context};
  return run(source, threads, &b, detail);
}

enum vp9_video_result av1_play_webm_video(FILE* source, unsigned threads, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return av1_play_webm_from(source, threads, NULL, 0, display, keep_going, context, detail);
}

bool av1_play_webm(FILE* source, unsigned threads, vp9_play_display display,
                   vp9_play_continue keep_going, void* context, const char** detail) {
  return av1_play_webm_video(source, threads, display, keep_going, context, detail) == VP9_VIDEO_COMPLETE;
}

void av1_reverse_cache_clear(struct av1_reverse_cache** cache) {
  if (!cache || !*cache) return;
  if ((*cache)->pending) {
    discard_av1_host(&(*cache)->pending->host);
    free((*cache)->pending);
  }
  for (unsigned i = 0; i < (*cache)->stored; ++i) free((void*)(*cache)->pictures[i].i420);
  av1_play_index_release((*cache)->index);
  free(*cache);
  *cache = NULL;
}

enum vp9_video_result av1_play_webm_remember(FILE* source, unsigned threads,
    const struct av1_play_index* idx, uint64_t first, struct av1_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  struct av1_bridge b = {.seek = idx, .first = first, .display = display,
                         .keep_going = keep_going, .context = context, .checkpoint = cache};
  enum vp9_video_result result = run(source, threads, &b, detail);
  if (!b.canceled) av1_reverse_cache_clear(cache);
  return result;
}

// A reverse window never tries to decode inter pictures backwards. Decode
// from a verified restart in coding order and retain only the requested tail.
static struct av1_reverse_cache* window_for(struct av1_play_index* idx, uint64_t through) {
  if (!idx || through >= idx->timing.count) return NULL;
  struct av1_reverse_cache* c = calloc(1, sizeof(*c));
  if (!c) return NULL;
  c->index = idx;
  av1_play_index_retain(idx);
  c->through = through;
  c->first = through;
  uint32_t restart = idx->points[through].anchor;
  uint64_t low = restart ? idx->anchors[restart - 1].display : 0;
  size_t bytes = idx->points[through].bytes;
  while (c->first > low && through - c->first + 1 < WINDOW_PICTURES) {
    size_t next = idx->points[c->first - 1].bytes;
    if (bytes >= WINDOW_BYTES || next > WINDOW_BYTES - bytes) break;
    bytes += next;
    --c->first;
  }
  return c;
}

struct capture {
  struct av1_reverse_cache* cache;
  vp9_play_display display;
  vp9_play_continue keep_going;
  void* context;
  bool ready;
  bool failed;
};

static bool capture_alive(void* opaque) {
  struct capture* cp = opaque;
  return !cp->keep_going || cp->keep_going(cp->context);
}

static bool capture_picture(void* opaque, const struct vp9_play_frame* f) {
  struct capture* cp = opaque;
  struct av1_reverse_cache* c = cp->cache;
  if (f->index <= c->through && !cp->failed) {
    uint8_t* p = malloc(f->bytes);
    if (!p || f->index != c->first + c->stored || c->stored == WINDOW_PICTURES) {
      free(p);
      cp->failed = true;
    } else {
      memcpy(p, f->i420, f->bytes);
      struct vp9_play_frame* dst = &c->pictures[c->stored++];
      *dst = *f;
      dst->i420 = p;
      cp->ready = f->index == c->through;
    }
  }
  if (cp->display) return f->index < c->through || cp->display(cp->context, f);
  return f->index < c->through && !cp->failed;
}

enum vp9_video_result av1_play_webm_seek_for_reverse(FILE* source, unsigned threads,
    struct av1_play_index* idx, uint64_t first, struct av1_reverse_cache** cache,
    vp9_play_display display, vp9_play_continue keep_going, void* context, const char** detail) {
  av1_reverse_cache_clear(cache);
  if (!cache || !(*cache = window_for(idx, first)))
    return av1_play_webm_from(source, threads, idx, first, display, keep_going, context, detail);
  struct capture cp = {*cache, display, keep_going, context, false, false};
  enum vp9_video_result result = av1_play_webm_from(source, threads, idx, (*cache)->first,
      capture_picture, capture_alive, &cp, detail);
  if (!cp.ready) av1_reverse_cache_clear(cache);
  return result;
}

enum vp9_video_result av1_play_webm_reverse_cached(FILE* source, unsigned threads,
    const struct av1_play_index* idx, uint64_t first, bool loop,
    struct av1_reverse_cache** cache, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  struct av1_reverse_cache* c = cache ? *cache : NULL;
  if (cache) *cache = NULL;
  if (!idx || first >= idx->timing.count || !display || !threads || threads > AV1_MAX_TILE_THREADS) {
    av1_reverse_cache_clear(&c);
    *detail = "Invalid AV1 reverse range.";
    return VP9_VIDEO_ERROR;
  }
  // A prepared reverse window can satisfy the request without running the
  // decoder again. Check the reopened source before releasing cached pixels.
  if (!same_file(source, &idx->stamp)) {
    av1_reverse_cache_clear(&c);
    *detail = "WebM changed since the AV1 presentation index was built.";
    return VP9_VIDEO_ERROR;
  }
  if (c && (c->pending || idx != c->index || first < c->first || first > c->through)) av1_reverse_cache_clear(&c);
  for (;;) {
    if (!c) {
      c = window_for((struct av1_play_index*)idx, first);
      if (!c) {
        *detail = "Cannot allocate AV1 reverse window.";
        return VP9_VIDEO_ERROR;
      }
      struct capture cp = {c, NULL, keep_going, context, false, false};
      av1_play_webm_from(source, threads, idx, c->first, capture_picture, capture_alive, &cp, detail);
      if (!cp.ready) {
        if (cp.failed) *detail = "Cannot retain AV1 reverse frame.";
        av1_reverse_cache_clear(&c);
        return VP9_VIDEO_ERROR;
      }
    }
    uint64_t low = c->first;
    for (uint64_t pos = first;; --pos) {
      if ((keep_going && !keep_going(context)) || !display(context, &c->pictures[pos - low])) {
        av1_reverse_cache_clear(&c);
        *detail = "AV1 reverse stopped.";
        return VP9_VIDEO_ERROR;
      }
      if (pos == low) break;
    }
    av1_reverse_cache_clear(&c);
    if (!low && !loop) return VP9_VIDEO_COMPLETE;
    first = (low ? low : idx->timing.count) - 1;
  }
}

enum vp9_video_result av1_play_webm_reverse(FILE* source, unsigned threads,
    const struct av1_play_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return av1_play_webm_reverse_cached(source, threads, idx, first, false, NULL,
                                      display, keep_going, context, detail);
}

enum vp9_video_result av1_play_webm_reverse_loop(FILE* source, unsigned threads,
    const struct av1_play_index* idx, uint64_t first, vp9_play_display display,
    vp9_play_continue keep_going, void* context, const char** detail) {
  return av1_play_webm_reverse_cached(source, threads, idx, first, true, NULL,
                                      display, keep_going, context, detail);
}
