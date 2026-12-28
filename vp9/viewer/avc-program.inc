// H.222.0 program streams carrying AVC. This route accepts explicit
// program maps and a PTS at the beginning of each Annex B access unit.
// A unit can span many consecutive PES packets. Ignore private streams,
// audio and other video streams. The IMKH variant wraps the program in
// a recorder prefix and rounds the file out with up to 4095 zero bytes.
//
// Only the Wuffs framer interprets packet lengths, fields and timestamps.
// The same scanner feeds initial playback and the background index. Each
// restart point must supply fresh parameter sets and its own IDR.
#include "wuffs-mp4.c"
#ifdef WUFFS_VIEWER_TS
#include "../../classic/transport.h"
#endif

static bool avc_system_source(FILE* source) {
#ifdef WUFFS_VIEWER_TS
  if (classic_transport_source(source)) return true;
#endif
  return avc_play_program_source(source);
}

struct program_picture {
  unsigned track;
  unsigned stride;   // Physical packet size for TS, zero for PS.
  uint64_t offset;   // First PES start.
  uint32_t span;     // Includes the PES headers.
  int64_t pts;
  uint8_t* bytes;    // Contiguous Annex B sample, borrowed.
  size_t size;
};

typedef const char* (*program_emit)(void*, const struct program_picture*);

struct program_reader {
  uint8_t* buffer;
  wuffs_mp4__program_packet* packet;
  struct program_picture picture;
};

static const char* program_read(struct program_reader* scan, FILE* source, program_emit emit,
    void* opaque, vp9_play_continue live, void* context) {
  enum { CHUNK = 256 * 1024, MAX_PACKET = 6 + 65535 };
  wuffs_mp4__program_packet* packet = scan->packet;
  struct program_picture* pic = &scan->picture;
  if (fseek(source, 0, SEEK_SET)) return "Cannot rewind the program stream.";
  uint8_t* buf = scan->buffer = malloc(CHUNK);
  if (!packet || !buf) return "Cannot allocate the program stream scanner.";
  MS_TRACE(NAL_PS_READ, 0, CHUNK, 0, 0);
  size_t end = fread(buf, 1, CHUNK, source);
  size_t pos = wuffs_mp4__program_packet__first_pack(packet, wuffs_base__make_slice_u8(buf, end));
  if (pos >= 65536 || pos >= end) return "Missing program stream pack.";
  bool recorder = pos != 0;
  bool have_stamp = false;
  uint64_t base = 0, ticks = 0;
  size_t capacity = 0;
  for (;;) {
    if (end - pos < MAX_PACKET && !feof(source)) {
      if (live && !live(context)) return "Program scan cancelled.";
      if (ferror(source)) return "Cannot read the program stream.";
      base += pos;
      end -= pos;
      memmove(buf, buf + pos, end);
      pos = 0;
      MS_TRACE(NAL_PS_READ, base + end, CHUNK - end, 0, 0);
      end += fread(buf + end, 1, CHUNK - end, source);
    }
    if (ferror(source)) return "Cannot read the program stream.";
    size_t left = end - pos;
    if (!left || (recorder && left < 4096 && mp4_zero_sample(buf + pos, left))) break;
    if (!wuffs_mp4__program_packet__read(packet, wuffs_base__make_slice_u8(buf + pos, left),
                                         recorder)) {
      return "Invalid or unsupported program stream packet.";
    }
    unsigned id = wuffs_mp4__program_packet__stream_id(packet);
    uint32_t n = wuffs_mp4__program_packet__size(packet);
    uint32_t payload = wuffs_mp4__program_packet__payload(packet);
    uint64_t stamp = wuffs_mp4__program_packet__pts_plus_one(packet);
    if (!n || n > left) return "Invalid program stream length.";
    MS_TRACE(NAL_PS_PACKET, id, n, base + pos, stamp);
    if (pic->size && (id != pic->track || stamp)) {
      const char* error = emit(opaque, pic);
      if (error) return error;
      pic->size = pic->span = 0;
    }
    if (id == 0xB9) {
      if (n != left) return "Data after program stream end.";
      break;
    }
    if (id == 0xBC) {
      unsigned track = wuffs_mp4__program_packet__avc_track(packet);
      if (pic->track && track != pic->track) return "Program stream changed its AVC track.";
      pic->track = track;
    } else if (payload && !pic->track) {
      return "Missing AVC program stream map.";
    } else if (id == pic->track) {
      if (!payload || payload >= n || n > SAMPLE_LIMIT - pic->span) {
        return "Invalid or oversized AVC program stream sample.";
      }
      if (stamp) {
        // Unwrap a 33-bit, 90 kHz clock about the previous timestamp.
        // Leave the first PTS intact, as for other containers.
        const uint64_t wrap = UINT64_C(1) << 33;
        uint64_t value = stamp - 1;
        if (!have_stamp) {
          ticks = value;
          have_stamp = true;
        } else {
          uint64_t delta = (value - ticks) & (wrap - 1);
          if (delta < wrap / 2) {
            ticks += delta;  // ticks_ns below bounds the previous value.
          } else {
            if (wrap - delta > ticks) return "Negative program stream timestamp.";
            ticks -= wrap - delta;
          }
        }
        pic->pts = ticks_ns(ticks, 90000);
        if (pic->pts == INT64_MAX) return "Program stream timestamp overflow.";
        pic->offset = base + pos;
      } else if (!pic->size) {
        return "Missing AVC program stream presentation timestamp.";
      }
      pic->span += n;
      if (pic->span > capacity) {
        size_t next = capacity ? capacity : 65536;
        while (next < pic->span) next *= 2;
        uint8_t* bytes = realloc(pic->bytes, next);
        if (!bytes) return "Cannot allocate a program stream picture.";
        pic->bytes = bytes;
        capacity = next;
      }
      memcpy(pic->bytes + pic->size, buf + pos + payload, n - payload);
      pic->size += n - payload;
    }
    pos += n;
  }
  if (!have_stamp) return "No AVC access units in this program stream.";
  return pic->size ? emit(opaque, pic) : NULL;
}

#ifdef WUFFS_VIEWER_TS
struct ts_receiver {
  program_emit emit;
  void* opaque;
};

static const char* transport_picture(void* context, unsigned pid, unsigned stride,
    uint64_t offset, uint32_t span, int64_t pts, uint8_t* bytes, size_t size) {
  struct ts_receiver* r = context;
  struct program_picture pic = {
      .track = pid, .stride = stride, .offset = offset, .span = span,
      .pts = pts, .bytes = bytes, .size = size};
  MS_TRACE(NAL_TS_PACKET, pid, span, offset, pts);
  return r->emit(r->opaque, &pic);
}
#endif

static const char* program_scan(FILE* source, program_emit emit, void* opaque,
                                vp9_play_continue live, void* context) {
#ifdef WUFFS_VIEWER_TS
  if (classic_transport_source(source)) {
    struct ts_receiver r = {emit, opaque};
    return classic_transport_video(source, transport_picture, &r, live, context);
  }
#endif
  struct program_reader scan = {.packet = wuffs_mp4__program_packet__alloc()};
  const char* error = program_read(&scan, source, emit, opaque, live, context);
  free(scan.buffer);
  free(scan.packet);
  free(scan.picture.bytes);
  return error;
}

// Indexed reads have only the span of this picture. Revalidate each
// header and compact the payloads in place. Never scan into the next AU.
static const char* sample_payload(const struct avc_play_index* idx,
    struct matroska_frame_decoder* content, uint8_t* sample, size_t span,
    const uint8_t** frame, size_t* total) {
  if (idx->container != AVC_PROGRAM) {
    return matroska_frame_decode(content, sample, span, frame, total);
  }
#ifdef WUFFS_VIEWER_TS
  if (idx->transport_stride) {
    *total = classic_transport_sample(sample, span, (unsigned)idx->track, idx->transport_stride);
    *frame = sample;
    return *total ? NULL : "Invalid transport stream AVC access unit.";
  }
#endif
  wuffs_mp4__program_packet* p = wuffs_mp4__program_packet__alloc();
  if (!p) return "Cannot allocate a program packet reader.";
  size_t pos = 0, bytes = 0;
  while (pos < span) {
    if (!wuffs_mp4__program_packet__read(p, wuffs_base__make_slice_u8(sample + pos, span - pos),
                                         false) ||
        wuffs_mp4__program_packet__stream_id(p) != idx->track ||
        !!wuffs_mp4__program_packet__pts_plus_one(p) != (pos == 0)) break;
    size_t n = wuffs_mp4__program_packet__size(p);
    size_t skip = wuffs_mp4__program_packet__payload(p);
    if (!skip || skip >= n || n > span - pos) break;
    memmove(sample + bytes, sample + pos + skip, n - skip);
    bytes += n - skip;
    pos += n;
  }
  free(p);
  if (pos != span || !bytes) return "Invalid program stream AVC access unit.";
  *frame = sample;
  *total = bytes;
  return NULL;
}

static const char* program_index_picture(void* context, const struct program_picture* pic) {
  struct packet_build* b = context;
  b->idx->track = pic->track;
  b->idx->transport_stride = pic->stride;
  // A non-IDR picture is never a random-access point. Skip its payload
  // scan while indexing. The decoder still validates every NAL on use.
  bool sync = false;
  if (!wuffs_mp4__program_inter_slice(wuffs_base__make_slice_u8(pic->bytes, pic->size))) {
    h264_sps_info info;
    struct sps_probe probe = {.info = &info, .inband = true};
    sync = !avc_annex_b(pic->bytes, pic->size, probe_nal, &probe) && probe.phase == 4;
  }
  if (!b->idx->sample_count && !sync) return "Missing in-band AVC SPS, PPS or IDR.";
  return append_packet(b, pic->offset, pic->pts, pic->span, sync) ? NULL : b->error;
}

static enum vp9_video_result build_program_index(FILE* source, struct avc_play_index* idx,
    uint32_t limit, vp9_play_continue live, void* context, const char** detail) {
  idx->container = AVC_PROGRAM;
  // Guard aggregate allocation even for very small, repeated PES packets.
  struct packet_build b = {.idx = idx, .sample_limit = limit < (1u << 22) ? limit : (1u << 22)};
  const char* error = program_scan(source, program_index_picture, &b, live, context);
  if (!error) error = finish_packet_index(&b, source);
  free(b.syncs);
  if (error) *detail = error;
  return error ? VP9_VIDEO_ERROR : VP9_VIDEO_COMPLETE;
}
