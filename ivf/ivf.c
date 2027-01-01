// Seekable DKIF source. Keep a single record resident and leave picture
// boundaries, visibility and random access to the selected decoder.
#define WIN32_LEAN_AND_MEAN
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__IVF
#include "wuffs-ivf.c"
#include "ivf.h"
#include "../avi/avi.h"
#include "../vp9/viewer/video-file.h"
#include "../vp9/viewer/moon-trace.h"
#include <stdlib.h>

enum { FIXED_HEADER = 32, PREFIX = 12 };
typedef enum vp9_video_result result;

static bool ready(wuffs_ivf__reader* r, const char** detail) {
  if (!wuffs_ivf__reader__initialize(r, sizeof *r, WUFFS_VERSION, 0).repr) return true;
  *detail = "Could not initialize the IVF reader.";
  return false;
}

enum ivf_codec ivf_header_parse(const uint8_t* src, size_t length, struct ivf_header* h,
                                const char** detail) {
  wuffs_base__slice_u8 input = wuffs_base__make_slice_u8((uint8_t*)src, length);
  if (!wuffs_ivf__signature(input)) return IVF_NONE;
  wuffs_ivf__reader r;
  if (!ready(&r, detail)) return IVF_INVALID;
  wuffs_base__status st = wuffs_ivf__reader__start(&r, input);
  if (st.repr) {
    *detail = wuffs_base__status__message(&st);
    return IVF_INVALID;
  }
  *h = (struct ivf_header){r.private_impl.f_first, r.private_impl.f_tag,
      r.private_impl.f_width, r.private_impl.f_height, r.private_impl.f_rate,
      r.private_impl.f_scale, r.private_impl.f_count, CLASSIC_NONE, false};
  switch (wuffs_ivf__reader__codec(&r)) {
    case WUFFS_IVF__AV1: return IVF_AV1;
    case WUFFS_IVF__AV2: return IVF_AV2;
    case WUFFS_IVF__VP9: return IVF_VP9;
    case WUFFS_IVF__AVC: return IVF_H264;
    case WUFFS_IVF__HEVC: return IVF_HEVC;
    case WUFFS_IVF__RAW_420: h->classic = CLASSIC_I420; return IVF_CLASSIC;
#ifdef WUFFS_VIEWER_VP6
    case WUFFS_IVF__VP6:
      h->bottom_up = true;
      h->classic = CLASSIC_VP6;
      return IVF_CLASSIC;
    case WUFFS_IVF__VP6F: h->classic = CLASSIC_VP6; return IVF_CLASSIC;
#endif
  }
  // Restrict AVI aliases to codecs with all configuration in band.
  switch (avi_video_codec(h->tag)) {
    case CLASSIC_VP8: h->classic = CLASSIC_VP8; break;
    case CLASSIC_MPEG4: h->classic = CLASSIC_MPEG4; break;
    case CLASSIC_H263: h->classic = CLASSIC_H263; break;
    case CLASSIC_MJPEG: h->classic = CLASSIC_MJPEG; break;
    case CLASSIC_MPEG2: h->classic = CLASSIC_MPEG2; break;
    default:
      *detail = "Unsupported IVF video codec.";
      return IVF_UNKNOWN;
  }
  return IVF_CLASSIC;
}

bool ivf_record_parse(const uint8_t* src, size_t length, uint64_t remaining,
                      uint32_t* size, uint64_t* stamp, const char** detail) {
  wuffs_ivf__reader r;
  if (!ready(&r, detail)) return false;
  wuffs_base__status st = wuffs_ivf__reader__record(&r,
      wuffs_base__make_slice_u8((uint8_t*)src, length), remaining);
  if (st.repr) {
    *detail = wuffs_base__status__message(&st);
    return false;
  }
  *size = r.private_impl.f_size;
  *stamp = r.private_impl.f_timestamp;
  return true;
}

bool ivf_padding(const uint8_t* src, size_t n, uint64_t length, uint64_t records,
                 const struct ivf_header* h) {
  if (!wuffs_ivf__padding(wuffs_base__make_slice_u8((uint8_t*)src, n), length, records, h->count))
    return false;
  MS_TRACE(IVF_ALIGNMENT_PADDING, records, n, length, 0);
  return true;
}

static enum ivf_codec identify(FILE* file, struct ivf_header* h, const char** detail) {
  uint8_t prefix[FIXED_HEADER];
  size_t n = fread(prefix, 1, sizeof prefix, file);
  return ivf_header_parse(prefix, n, h, detail);
}

enum ivf_codec ivf_probe(FILE* file, const char** detail) {
  int64_t pos = file ? _ftelli64(file) : -1;
  if (pos < 0 || (pos && _fseeki64(file, 0, SEEK_SET))) return IVF_NONE;
  const char* ignored;
  struct ivf_header h;
  enum ivf_codec codec = identify(file, &h, detail ? detail : &ignored);
  if (_fseeki64(file, pos, SEEK_SET)) {
    if (detail) *detail = "Could not restore file position after reading the header.";
    return IVF_INVALID;
  }
  return codec;
}

// Floor once at an absolute timestamp. The product of a 64-bit tick
// count and the clock numerator need not fit even for a valid result.
bool ivf_nanoseconds(uint64_t ticks, uint32_t scale, uint32_t rate, int64_t* ns) {
  const uint64_t billion = 1000000000;
  if (!rate || !scale || ticks / rate > INT64_MAX / billion / scale) return false;
  uint64_t part = (ticks % rate) * scale;
  uint64_t seconds = (ticks / rate) * scale + part / rate;
  uint64_t fraction = (part % rate) * billion / rate;
  if (seconds > (INT64_MAX - fraction) / billion) return false;
  *ns = (int64_t)(seconds * billion + fraction);
  return true;
}

// The three hosts have different callback stop semantics. Keep the
// original context for both packet delivery and cancellation checks.
struct sink {
  ivf_visit visit;
  struct classic_track* track;
  classic_packet_fn classic;
  vp9_play_packet plain;
  vp9_play_located_packet located;
  struct vp9_track_metadata* metadata;
  const struct vp9_packet_location* resume;
  uint64_t ordinal;
  vp9_play_continue live;
  void* context;
  uint8_t* buffer;
  uint32_t capacity;
};

static result fail(const char** detail, const char* error) {
  *detail = error;
  return VP9_VIDEO_ERROR;
}

static result records(FILE* file, enum ivf_codec codec, struct sink* s, const char** detail) {
  struct video_file_stamp stamp;
  if (!file || !file_stamp(file, &stamp) || stamp.size > INT64_MAX ||
      _fseeki64(file, 0, SEEK_SET)) return fail(detail, "IVF requires a seekable file.");
  struct ivf_header h;
  enum ivf_codec actual = identify(file, &h, detail);
  if (actual == IVF_INVALID) return VP9_VIDEO_ERROR;
  if (actual != codec) return VP9_VIDEO_NO_TRACK;
  if (h.first >= stamp.size) return fail(detail, "IVF file has no video records.");
  if (s->track) {
    s->track->codec = h.classic;
    s->track->width = h.width;
    s->track->height = h.height;
    s->track->fourcc = h.tag;
    if (h.bottom_up) {
      // VP60/61/62 store the bottom row first. Orient only the displayed
      // planes, leaving reference pictures in the decoder's row order.
      s->track->orient[0] = 1;
      s->track->orient[3] = -1;
    }
    if (!s->classic) return VP9_VIDEO_COMPLETE;
  }
  if (s->metadata) *s->metadata = (struct vp9_track_metadata){0};
  uint64_t pos = h.first;
  if (s->resume) {
    const struct vp9_packet_location* p = s->resume;
    if (p->mp4 || !p->ivf || p->track != 1 || p->is_av1 != (codec == IVF_AV1) ||
        p->sample != s->ordinal || p->offset < pos || p->offset >= stamp.size)
      return fail(detail, "Invalid IVF restart point.");
    pos = p->offset;
  }
  if (pos != FIXED_HEADER && _fseeki64(file, (int64_t)pos, SEEK_SET))
    return fail(detail, "Cannot seek to the IVF record.");
  uint64_t previous = 0;
  while (pos < stamp.size) {
    if (s->live && !s->live(s->context)) return fail(detail, "IVF read canceled.");
    uint8_t prefix[PREFIX];
    uint32_t size;
    uint64_t ticks;
    size_t n = fread(prefix, 1, sizeof prefix, file);
    if (n < PREFIX && n == stamp.size - pos && ivf_padding(prefix, n, stamp.size, s->ordinal, &h))
      break;
    if (!ivf_record_parse(prefix, n, stamp.size - pos, &size, &ticks, detail))
      return VP9_VIDEO_ERROR;
    if (size > VP9_PLAY_PACKET_LIMIT) return fail(detail, "IVF record exceeds the input limit.");
    int64_t pts, next;
    if (ticks == UINT64_MAX || !ivf_nanoseconds(ticks, h.scale, h.rate, &pts) ||
        !ivf_nanoseconds(ticks + 1, h.scale, h.rate, &next))
      return fail(detail, "IVF timestamp exceeds the supported range.");
    if (size > s->capacity) {
      uint32_t capacity = s->capacity ? s->capacity : 4096;
      while (capacity < size) capacity *= 2;
      uint8_t* bytes = realloc(s->buffer, capacity);
      if (!bytes) return fail(detail, "Cannot allocate the IVF packet buffer.");
      s->buffer = bytes;
      s->capacity = capacity;
    }
    for (uint32_t read = 0; read < size;) {
      if (s->live && !s->live(s->context)) return fail(detail, "IVF read canceled.");
      uint32_t part = size - read;
      if (part > 65536) part = 65536;
      if (fread(s->buffer + read, 1, part, file) != part)
        return fail(detail, "Cannot read the complete IVF packet.");
      read += part;
    }
    MS_TRACE(IVF_PACKET, s->ordinal, pos, size, pts);
    uint64_t tick = (uint64_t)(next - pts);
    uint64_t payload = pos + PREFIX;
    // At EOF there is no next PTS. Extend the last positive spacing
    // in clock ticks, retaining sub-nanosecond phase at fractional rates.
    // Reordered codecs instead use their sorted presentation timeline.
    bool terminal = stamp.size - payload - size < PREFIX;
    uint64_t duration = tick;
    if (s->ordinal && (ticks <= previous || ticks - previous != 1)) {
      duration = 0;
      if (terminal && ticks > previous && h.classic != CLASSIC_MPEG4 &&
          h.classic != CLASSIC_MPEG2 && !s->visit) {
        uint64_t delta = ticks - previous;
        if (ticks <= UINT64_MAX - delta &&
            ivf_nanoseconds(ticks + delta, h.scale, h.rate, &next))
          duration = (uint64_t)(next - pts);
      }
    }
    if (s->visit) {
      struct ivf_packet p = {s->buffer, size, payload, pts, tick};
      if (!s->visit(s->context, &p)) return VP9_VIDEO_COMPLETE;
    } else if (s->classic) {
      if (!s->ordinal && h.classic == CLASSIC_I420 &&
          wuffs_ivf__mislabeled_vp8(wuffs_base__make_slice_u8(s->buffer, size),
                                    h.tag, h.width, h.height)) {
        s->track->codec = CLASSIC_VP8;
        MS_TRACE(IVF_VP8_RECOVERY, size, h.width, h.height, 0);
      }
      struct classic_sample sample = {.data = s->buffer, .size = size, .offset = payload,
          .pts_ns = pts, .duration_ns = duration, .key = h.classic == CLASSIC_MJPEG};
      if (!s->classic(s->context, &sample)) return VP9_VIDEO_COMPLETE;
    } else {
      if (s->metadata && terminal) s->metadata->default_duration_ns = duration;
      struct vp9_packet_location point = {.ivf = true, .offset = pos, .track = 1,
          .is_av1 = codec == IVF_AV1, .sample = s->ordinal};
      bool more = s->located
          ? s->located(s->context, s->buffer, size, s->ordinal, pts, &point)
          : s->plain(s->context, s->buffer, size, s->ordinal, pts);
      if (!more) return VP9_VIDEO_ERROR;
    }
    previous = ticks;
    pos = payload + size;
    ++s->ordinal;
  }
  return same_file(file, &stamp) ? VP9_VIDEO_COMPLETE : fail(detail, "IVF file changed during playback.");
}

static result read_into(FILE* file, enum ivf_codec codec, struct sink sink, const char** detail) {
  result r = records(file, codec, &sink, detail);
  free(sink.buffer);
  return r;
}

result ivf_read(FILE* file, enum ivf_codec codec, ivf_visit visit, vp9_play_continue live,
                void* context, const char** detail) {
  if (!visit || (codec != IVF_H264 && codec != IVF_HEVC)) return VP9_VIDEO_ERROR;
  return read_into(file, codec, (struct sink){.visit = visit, .live = live, .context = context}, detail);
}

result ivf_classic(FILE* file, struct classic_track* track, classic_packet_fn packet,
                   vp9_play_continue live, void* context, const char** detail) {
  return read_into(file, IVF_CLASSIC, (struct sink){.track = track, .classic = packet,
      .live = live, .context = context}, detail);
}

result ivf_extract(FILE* file, bool av1, const struct vp9_packet_location* resume, uint64_t ordinal,
                   vp9_play_packet packet, vp9_play_located_packet located,
                   vp9_play_continue live, void* context, struct vp9_track_metadata* metadata) {
  if (!packet && !located) return VP9_VIDEO_ERROR;
  const char* detail = NULL;
  result r = read_into(file, av1 ? IVF_AV1 : IVF_VP9, (struct sink){.plain = packet,
      .located = located, .metadata = metadata, .resume = resume, .ordinal = ordinal,
      .live = live, .context = context}, &detail);
  if (metadata && r == VP9_VIDEO_ERROR) metadata->extraction_error = detail;
  return r;
}
