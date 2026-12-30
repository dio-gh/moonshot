#include "aac-audio.h"
#include "moon-trace.h"
#ifdef WUFFS_VIEWER_TS
#include "../../classic/transport-sound.h"
#endif

#include <stdlib.h>
#include <string.h>

// Declarations only. mp4-audio.c holds the Wuffs AAC and AAC transport
// implementations, which the MP4 and Matroska adapters share.
#define WUFFS_NONMONOLITHIC
#include "wuffs-aac.c"
#include "wuffs-sniff.c"
#include "aac-pcm.h"

// The Wuffs framer locates raw ADTS frames (ISO/IEC 13818-7 section 6.2).
// The host supplies a contiguous lookahead window and advances by the
// returned byte count. Header fields determine the boundary. The AAC decoder
// decides whether a payload can be played, including a short final frame.
// The output keeps the first decoded frame's sampling frequency and channel
// count, and decides implicit SBR there; frames whose ADTS header names
// another frequency or channel configuration fail (FFmpeg would reconfigure
// its output).
//
// LOAS streams (ISO/IEC 14496-3 1.7.2, AudioSyncStream with LATM) are read
// as FFmpeg reads them when its loas_probe outscores the ADTS probe:
//  - libavformat/loasdec.c passes the bytes on from the start (ID3v2 tags
//    included: they spoil the first frame's packet), and
//    libavcodec/latm_parser.c cuts them into packets that end where the
//    next LOAS frame ends: the frame whose 3-byte header (0x56, then 0xE0
//    in the top bits) starts at or after the previous packet's end. Bytes
//    before that header stay in the packet.
//  - libavcodec/aac/aacdec_latm.h then rejects any packet that does not
//    start with the sync word, and reads the AudioMuxElement:
//    aacframe/latm.wuffs follows it, and the AAC decoder decodes the
//    payload (the first subframe's) unframed, to the packet's end.
//    The payload is first moved to a byte boundary: a data_stream_element's
//    byte alignment is relative to the raw_data_block's start (ISO/IEC
//    14496-3 4.5.2.1.1), as the ISO 14496-26 LOAS streams and their MP4
//    copies show. FFmpeg aligns relative to the packet instead, and fails
//    to decode payloads whose aligned data_stream_element then shifts (the
//    al04 streams, for one).
//  - avformat_find_stream_info decodes the first packets to configure the
//    stream: the configuration found becomes extradata, with which the
//    decoder starts. Frames before the first StreamMuxConfig decode with it.
// The output keeps the configuration of the first payload that decodes;
// FFmpeg takes a later configuration only when its sampling frequency or
// channel configuration differs, and the frames after it fail here (FFmpeg
// would reconfigure its output).
//
// ADIF files (ISO/IEC 14496-3 1.A.2.1), which FFmpeg 9.0.1 cannot open,
// play as their MP4 copies would: the header's first program configuration
// becomes an AudioSpecificConfig with channelConfiguration 0
// (aacframe/adif.wuffs), and each raw_data_block, which has no frame header,
// is decoded unframed from its byte boundary; its decoded length and the
// byte alignment after it give the next block's start. The blocks play back
// to back from 0 until the stream ends or a block fails to decode, after
// which no block boundary is known. Without frame headers, a seek decodes
// the blocks before it to find their boundaries.

enum {
  ID3_HEADER = 10,
  RESYNC_SPAN = 5000000,         // LOAS configuration probe limit.
  PROBE_BYTES = 1 << 20,         // PROBE_BUF_MAX.
  WINDOW = 1 << 20,
  MAX_FRAME = 8192,              // aac_frame_length has 13 bits.
  // An ADIF raw_data_block holds at most 6144 bits per channel (ISO/IEC
  // 14496-3 4.5.3.1); the bytes offered for one cover 85 channels.
  MAX_BLOCK = 1 << 16,
  FIRST_UNITS = 64,              // Packets tried for the first decoded frame.
};

static const int64_t NS = INT64_C(1000000000);
static const uint32_t RATES[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                   22050, 16000, 12000, 11025, 8000, 7350};

static wuffs_base__slice_u8 slice(const void* p, size_t n) {
  return wuffs_base__make_slice_u8((uint8_t*)p, n);
}

// ---------------- Source bytes

struct stream {
  FILE* file;
#ifdef WUFFS_VIEWER_TS
  struct transport_sound* reader;
#endif
  const uint8_t* bytes;  // The whole stream, or NULL for file.
  uint64_t size;
  uint8_t* window;
  uint64_t window_base;
  size_t window_length;
  wuffs_aacframe__adts_header* header;  // Allocated: opaque outside mp4-audio.c.
  wuffs_aacframe__adts_framer* framer;
  wuffs_aacframe__adif_header* adif_header;
  // LOAS: the LATM parser and the configuration it last took.
  wuffs_aacframe__latm_mux* mux;
  bool loas;
  uint8_t loas_config[1024];
  size_t loas_config_size;
  uint8_t loas_payload[MAX_FRAME + 8];
  // The configuration that FFmpeg's stream probing leaves as extradata.
  uint8_t loas_preset[1024];
  size_t loas_preset_size;
  // ADIF: the configuration built from the header, and the first block.
  bool adif;
  uint8_t adif_config[512];
  size_t adif_config_size;
  uint64_t adif_blocks;
  // The demuxer.
  uint64_t audio;  // The first packet's offset.
  uint64_t pos;
};

static bool read_at(struct stream* s, uint64_t offset, void* buffer, size_t size) {
  FILE* file = s->file;
  return offset <= (uint64_t)INT64_MAX && !_fseeki64(file, (int64_t)offset, SEEK_SET) &&
         fread(buffer, 1, size, file) == size;
}

// The bytes from pos on, at least want (at most WINDOW) unless the stream
// ends.
static const uint8_t* bytes_from(struct stream* s, uint64_t pos, size_t want_bytes,
                                 size_t* available) {
  *available = 0;
  if (pos >= s->size) return NULL;
  if (s->bytes) {
    uint64_t rest = s->size - pos;
    *available = rest < SIZE_MAX ? (size_t)rest : SIZE_MAX;
    return s->bytes + pos;
  }
  uint64_t rest = s->size - pos;
  uint64_t want = rest < want_bytes ? rest : want_bytes;
  if (pos < s->window_base || pos + want > s->window_base + s->window_length) {
    size_t n = rest < WINDOW ? (size_t)rest : WINDOW;
    s->window_length = 0;
#ifdef WUFFS_VIEWER_TS
    if (s->reader) {
      // Retain every unconsumed byte at a window boundary. The initial
      // probe can rewind once after trying the first decoder configuration.
      struct transport_sound* r = s->reader;
      size_t retained = 0;
      if (pos >= s->window_base && pos <= r->position &&
          r->position - s->window_base <= WINDOW) {
        retained = (size_t)(r->position - pos);
        memmove(s->window, s->window + (pos - s->window_base), retained);
      } else {
        if (pos < r->position && !transport_sound_rewind(r)) return NULL;
        uint64_t skip = pos - r->position;
        if (skip > SIZE_MAX || transport_sound_take(r, NULL, (size_t)skip) != skip) return NULL;
      }
      if (n > 16384) n = 16384;
      if (n > retained) {
        size_t got = retained + transport_sound_take(r, s->window + retained, n - retained);
        if (got < n) s->size = pos + got;
        n = got;
      }
      if (!n) return NULL;
    } else
#endif
    if (!read_at(s, pos, s->window, n)) return NULL;
    s->window_base = pos;
    s->window_length = n;
  }
  *available = (size_t)(s->window_base + s->window_length - pos);
  return s->window + (pos - s->window_base);
}

// The bytes from pos on, at least MAX_FRAME unless the stream ends.
static const uint8_t* bytes_at(struct stream* s, uint64_t pos, size_t* available) {
  return bytes_from(s, pos, MAX_FRAME, available);
}

static uint32_t parse_header(struct stream* s, const uint8_t* p, size_t n) {
  return wuffs_aacframe__adts_header__parse(s->header, slice(p, n));
}

static uint64_t id3v2_at(struct stream* s, uint64_t pos) {
  size_t available;
  const uint8_t* p = bytes_at(s, pos, &available);
  if (available < ID3_HEADER) return 0;
  return wuffs_aacframe__adts_header__id3v2_length(s->header, slice(p, ID3_HEADER));
}

static void stream_close(struct stream* s) {
  free(s->window);
  free(s->header);
  free(s->framer);
  free(s->adif_header);
  free(s->mux);
  memset(s, 0, sizeof *s);
}

static bool stream_init(struct stream* s, FILE* file, const uint8_t* bytes, uint64_t size) {
  memset(s, 0, sizeof *s);
  s->file = file;
  s->bytes = bytes;
  s->size = size;
  if (file) {
    if (_fseeki64(file, 0, SEEK_END)) return false;
    int64_t end = _ftelli64(file);
    if (end < 0) return false;
    s->size = (uint64_t)end;
    s->window = malloc(WINDOW);
    if (!s->window) return false;
  }
  s->header = wuffs_aacframe__adts_header__alloc();
  s->adif_header = wuffs_aacframe__adif_header__alloc();
  s->mux = wuffs_aacframe__latm_mux__alloc();
  return s->header && s->adif_header && s->mux;
}

static bool adif_open(struct stream* s) {
  size_t available;
  const uint8_t* p = bytes_from(s, 0, MAX_BLOCK, &available);
  s->adif = false;
  if (!p) return false;
  uint64_t length = wuffs_aacframe__adif_header__parse(s->adif_header, slice(p, available));
  if (!length) return false;
  uint64_t size = wuffs_aacframe__adif_header__config(
      s->adif_header, slice(s->adif_config, sizeof s->adif_config));
  if (!size) return false;
  s->adif_config_size = (size_t)size;
  s->adif_blocks = length;
  s->adif = true;
  return true;
}

enum transport { TRANSPORT_NONE, TRANSPORT_ADTS, TRANSPORT_LOAS, TRANSPORT_ADIF };

// The transport as FFmpeg's probe picks it: ADTS or LOAS by the higher
// score above 25 (FFmpeg would try other formats for lower scores), and
// ADIF by its magic (no FFmpeg demuxer reads it).
static enum transport transport(struct stream* s) {
#ifdef WUFFS_VIEWER_TS
  if (s->reader) return TRANSPORT_ADTS;
#endif
  size_t available;
  const uint8_t* p = bytes_at(s, 0, &available);
  uint32_t flags = wuffs_sniff__prefix(slice(p, available));
  if (flags & WUFFS_SNIFF__ADIF) return adif_open(s) ? TRANSPORT_ADIF : TRANSPORT_NONE;
  if (flags & WUFFS_SNIFF__SKIP_MP3_AAC) return TRANSPORT_NONE;
  // av_probe_input_format3 skips one ID3v2 tag in the probe buffer.
  uint64_t at = id3v2_at(s, 0);
  if (at >= s->size) return TRANSPORT_NONE;
  uint64_t rest = s->size - at;
  size_t n = rest < PROBE_BYTES ? (size_t)rest : PROBE_BYTES;
  uint8_t* probe = NULL;
  if (!s->bytes) {
    probe = malloc(n ? n : 1);
    if (!probe || !read_at(s, at, probe, n)) {
      free(probe);
      return TRANSPORT_NONE;
    }
    p = probe;
  } else {
    p = s->bytes + at;
  }
  uint32_t score = wuffs_aacframe__adts_header__probe_score(s->header, slice(p, n));
  uint32_t loas = wuffs_aacframe__latm_mux__probe_score(s->mux, slice(p, n));
  free(probe);
  if (loas > 25 && loas > score) return TRANSPORT_LOAS;
  return score > 25 ? TRANSPORT_ADTS : TRANSPORT_NONE;
}

static bool detect(struct stream* s) {
  return transport(s) != TRANSPORT_NONE;
}

static void loas_reset(struct stream* s);
static bool loas_probe(struct stream* s);

// The returned view remains valid until the next read. An ID3v2 skip can
// span more than one file window. An audio frame must fit in this window.
static bool adts_next(struct stream* s, const uint8_t** unit, size_t* size) {
  while (s->pos < s->size) {
    size_t available;
    const uint8_t* src = bytes_at(s, s->pos, &available);
    if (!src) return false;
    uint64_t remaining = s->size - s->pos;
    uint64_t advance = wuffs_aacframe__adts_framer__next(
        s->framer, slice(src, available), available == remaining);
    if (!advance || advance > remaining) return false;
    s->pos += advance;
    uint32_t length = wuffs_aacframe__adts_framer__frame_size(s->framer);
    if (!length) continue;
    if (advance > available || length > advance) return false;
    *unit = src + (size_t)(advance - length);
    *size = length;
    return true;
  }
  return false;
}

static bool demux_open(struct stream* s) {
  if (s->loas) {
    // A leading ID3v2 tag joins the first LOAS packet, as before.
    s->audio = s->pos = 0;
    return s->size > 0 && loas_probe(s);
  }
  s->framer = wuffs_aacframe__adts_framer__alloc();
  const uint8_t* first;
  size_t size;
  if (!s->framer || !adts_next(s, &first, &size)) return false;
  s->audio = s->pos - size;
  return true;
}

static void rewind_stream(struct stream* s) {
  s->pos = s->audio;
  if (s->loas) {
    loas_reset(s);
  } else {
    wuffs_aacframe__adts_framer__restart(s->framer);
  }
}

// ---------------- LOAS

// A packet as FFmpeg's decoder receives it: for LOAS, the LATM parser's
// result, and the payload's first bit within the packet.
struct unit {
  const uint8_t* data;
  size_t size;
  uint32_t latm;
  // The payload, moved to a byte boundary, and its length in bits.
  const uint8_t* payload;
  uint64_t payload_bits;
};

// latm_find_frame_end: the next packet, from the end of the last one to
// the end of the next LOAS frame. Only a packet that starts with the sync
// word reaches the AudioMuxElement; data is valid until the next read.
static bool loas_next(struct stream* s, struct unit* u) {
  uint64_t begin = s->pos, p = begin;
  for (;;) {
    size_t available;
    const uint8_t* b = bytes_at(s, p, &available);
    if (!b || available < 3) {
      s->pos = s->size;
      return false;
    }
    size_t i = (size_t)wuffs_aacframe__latm_mux__loas_sync_position(s->mux, slice(b, available));
    if (i > available - 3) {
      p += available - 2;
      continue;
    }
    uint64_t sync = p + i;
    uint64_t length = wuffs_aacframe__latm_mux__loas_frame_length(s->mux, slice(b + i, available - i));
    uint64_t end = length < s->size - sync ? sync + length : s->size;
    s->pos = end;
    memset(u, 0, sizeof *u);
    u->latm = WUFFS_AACFRAME__RESULT_INVALID;
    if (sync != begin) return true;
    u->size = (size_t)(end - sync);
    u->data = bytes_from(s, sync, u->size, &available);
    if (!u->data || available < u->size) {
      s->pos = s->size;
      return false;
    }
    u->latm = wuffs_aacframe__latm_mux__parse(s->mux, slice(u->data, u->size));
    if (u->latm != WUFFS_AACFRAME__RESULT_PAYLOAD) return true;
    if (wuffs_aacframe__latm_mux__config_is_new(s->mux)) {
      s->loas_config_size = (size_t)wuffs_aacframe__latm_mux__config(
          s->mux, slice(s->loas_config, sizeof s->loas_config));
    }
    // The payload runs to the packet's end, at most MAX_FRAME + 3 bytes.
    uint64_t bit = wuffs_aacframe__latm_mux__payload_bit(s->mux);
    uint64_t bits = (uint64_t)u->size * 8 - bit;
    size_t bytes = (size_t)((bits + 7) / 8), shift = (size_t)(bit & 7);
    const uint8_t* from = u->data + bit / 8;
    for (size_t i = 0; i < bytes && i < sizeof s->loas_payload; ++i) {
      unsigned hi = from[i], lo = i + 1 < u->size - bit / 8 ? from[i + 1] : 0;
      s->loas_payload[i] = (uint8_t)(shift ? (hi << shift | lo >> (8 - shift)) : hi);
    }
    u->payload = s->loas_payload;
    u->payload_bits = bits;
    return true;
  }
}

// Fresh LATM state, as FFmpeg's decoder starts: configured with the
// probe's extradata, if any.
static void loas_reset(struct stream* s) {
  s->loas_config_size = 0;
  if (wuffs_aacframe__latm_mux__initialize(s->mux, sizeof__wuffs_aacframe__latm_mux(),
                                           WUFFS_VERSION, 0).repr ||
      (s->loas_preset_size &&
       !wuffs_aacframe__latm_mux__preset(s->mux, slice(s->loas_preset, s->loas_preset_size)))) {
    s->pos = s->size;
  }
}

// avformat_find_stream_info decodes the first packets until the decoder is
// configured; the configuration it took becomes the stream's extradata,
// which configures the decoder that then decodes from the first packet.
// So packets before the first StreamMuxConfig, or whose own one is lost,
// decode with it.
static bool loas_probe(struct stream* s) {
  s->loas_preset_size = 0;
  loas_reset(s);
  struct unit u;
  while (s->pos < RESYNC_SPAN && loas_next(s, &u)) {
    if (u.latm == WUFFS_AACFRAME__RESULT_PAYLOAD) {
      memcpy(s->loas_preset, s->loas_config, s->loas_config_size);
      s->loas_preset_size = s->loas_config_size;
      break;
    }
  }
  s->pos = s->audio;
  return s->loas_preset_size > 0;
}

// ---------------- The stream's format

struct track {
  uint8_t config[1024];
  size_t config_size;
  struct aac_pcm_format format;
};

static bool unit_next(struct stream* s, struct unit* u) {
  if (s->loas) return loas_next(s, u);
  memset(u, 0, sizeof *u);
  return adts_next(s, &u->data, &u->size);
}

// Whether a LOAS packet's payload is decoded with the track's
// configuration: FFmpeg's decoder has taken no other since.
static bool loas_payload(const struct stream* s, const struct track* t, const struct unit* u) {
  return u->latm == WUFFS_AACFRAME__RESULT_PAYLOAD && s->loas_config_size == t->config_size &&
         !memcmp(s->loas_config, t->config, t->config_size);
}

// Decode a packet as FFmpeg's decoder does.
static wuffs_base__status unit_decode(struct stream* s, const struct track* t,
                                      struct aac_pcm_decoder* d, const struct unit* u) {
  if (!s->loas) return aac_pcm_decode(d, &t->format, u->data, u->size);
  if (u->latm != WUFFS_AACFRAME__RESULT_PAYLOAD) {
    return wuffs_base__make_status("#LOAS frame without a payload");
  }
  if (!loas_payload(s, t, u)) return wuffs_base__make_status(aac_pcm_changed_detail);
  uint64_t bits;
  return aac_pcm_decode_unframed(d, &t->format, u->payload, (size_t)((u->payload_bits + 7) / 8),
                                 0, u->payload_bits, &bits);
}

// The ADTS header that starts unit, if any.
static bool unit_header(struct stream* s, const uint8_t* unit, size_t size) {
  return parse_header(s, unit, size) != 0;
}

// Whether a unit is one of the stream's frames by its header: FFmpeg's
// decoder accepts it as the first decoded frame's configuration.
static bool unit_counts(struct stream* s, const struct track* t, const struct unit* u) {
  if (s->loas) {
    // The payloads that hold an audio element.
    return loas_payload(s, t, u) &&
           wuffs_aacframe__adif_header__audio_in_block(
               s->adif_header, slice(u->payload, (size_t)((u->payload_bits + 7) / 8)), 0);
  }
  const uint8_t* unit = u->data;
  size_t size = u->size;
  if (!unit_header(s, unit, size)) return false;
  unsigned layout = wuffs_aacframe__adts_header__channel_configuration(s->header);
  static const unsigned channels[8] = {0, 1, 2, 3, 4, 5, 6, 8};
  return wuffs_aacframe__adts_header__object_type(s->header) == 2 &&
         RATES[wuffs_aacframe__adts_header__rate_index(s->header) % 13] ==
             t->format.core_rate &&
         (!layout || channels[layout] == t->format.core_channels);
}

// The first unit that decodes configures the output, as FFmpeg's decoder
// locks its configuration with the first decoded frame. Returns NULL or an
// error.
static const char* loas_track(struct stream* s, const struct unit* u, struct track* t,
                              bool* configured);

static const char* track_open(struct stream* s, struct track* t) {
  memset(t, 0, sizeof *t);
  rewind_stream(s);
  struct unit u;
  bool configured = false;
  for (unsigned tries = 0; tries < FIRST_UNITS && unit_next(s, &u);) {
    if (s->loas) {
      if (u.latm != WUFFS_AACFRAME__RESULT_PAYLOAD) continue;
      ++tries;
      const char* error = loas_track(s, &u, t, &configured);
      if (error) return error;
      if (configured) break;
      continue;
    }
    const uint8_t* unit = u.data;
    size_t size = u.size;
    if (!unit_header(s, unit, size)) continue;
    ++tries;
    if (wuffs_aacframe__adts_header__object_type(s->header) != 2) {
      return "Only AAC-LC and HE-AAC ADTS streams are supported.";
    }
    if (!wuffs_aacframe__adts_header__channel_configuration(s->header)) {
      return "ADTS streams whose program configuration is in the stream are not supported.";
    }
    uint8_t config[2];
    if (wuffs_aacframe__adts_header__config(s->header, slice(config, sizeof config)) != 2) {
      continue;
    }
    struct aac_pcm_format format;
    if (!aac_pcm_config(config, sizeof config, &format)) continue;
    bool libfaac;
    struct aac_pcm_format probed = format;
    if (!aac_pcm_probe_format(&probed, config, sizeof config, unit, size, &libfaac)) {
      return aac_pcm_unsupported_detail;
    }
    // The decision needs a unit that decodes.
    struct aac_pcm_decoder d = {0};
    wuffs_base__status status = aac_pcm_open(&d, &probed, config, sizeof config);
    if (!status.repr) status = aac_pcm_decode(&d, &probed, unit, size);
    aac_pcm_close(&d);
    if (status.repr) continue;
    memcpy(t->config, config, sizeof config);
    t->config_size = sizeof config;
    t->format = probed;
    configured = true;
    break;
  }
  rewind_stream(s);
  if (configured) return NULL;
  return s->loas ? "No LOAS frame decodes." : "No ADTS frame decodes.";
}

// The first LOAS payload that decodes, with the configuration that FFmpeg's
// decoder took, configures the track.
static const char* loas_track(struct stream* s, const struct unit* u, struct track* t,
                              bool* configured) {
  struct aac_pcm_format format;
  const uint8_t* config = s->loas_config;
  size_t config_size = s->loas_config_size;
  if (!aac_pcm_config(config, config_size, &format)) {
    return wuffs_aacframe__latm_mux__object_type(s->mux) != 2
        ? "Only AAC-LC and HE-AAC LOAS streams are supported."
        : "This LOAS stream's configuration is not supported.";
  }
  const uint8_t* src = u->payload;
  size_t size = (size_t)((u->payload_bits + 7) / 8);
  uint64_t start = 0, end = u->payload_bits;
  struct aac_pcm_format probed = format;
  wuffs_base__status status =
      aac_pcm_probe_unframed(&probed, config, config_size, src, size, start, end);
  if (aac_pcm_unsupported(status)) return aac_pcm_unsupported_detail;
  if (status.repr) return NULL;  // No audio element, or no decode: no decision.
  struct aac_pcm_decoder d = {0};
  status = aac_pcm_open(&d, &probed, config, config_size);
  uint64_t bits;
  if (!status.repr) status = aac_pcm_decode_unframed(&d, &probed, src, size, start, end, &bits);
  aac_pcm_close(&d);
  if (status.repr) return NULL;
  memcpy(t->config, config, config_size);
  t->config_size = config_size;
  t->format = probed;
  *configured = true;
  return NULL;
}

// ---------------- Presentation

static bool time_at(uint64_t position, uint32_t rate, int64_t* ns) {
  uint64_t whole = position / rate;
  if (whole > (uint64_t)(INT64_MAX / NS) - 1) return false;
  *ns = (int64_t)whole * NS + (int64_t)((position % rate) * (uint64_t)NS / rate);
  return true;
}

static enum audio_decode_result run_adif(struct stream* s,
                                         audio_emit_pcm emit, audio_continue keep_going,
                                         void* context, const char** detail);

// A seek must keep the last access unit and its synthesis history. On
// interleaved transports, counting all units first also reads the entire
// video. Instead keep just enough ADTS units to prove the current one is
// outside the protected tail. A non-counting header in this window only
// causes extra synthesis. Each buffered packet keeps its own history key.
enum { LOOKAHEAD = AAC_PCM_SEEK_WARMUP_UNITS + 2 };
struct adts_buffer {
  struct {
    uint8_t bytes[MAX_FRAME];
    size_t size;
    uint64_t key;
    bool counts;
  } queue[LOOKAHEAD];
  unsigned head, held, frames;
  bool eof;
};

static enum audio_decode_result run_audio(struct stream* s, int64_t skip_before_ns,
                                          audio_emit_pcm emit, audio_continue keep_going,
                                          void* context, const char** detail) {
  if (keep_going && !keep_going(context)) return AUDIO_DECODE_STOPPED;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct track t;
  struct aac_pcm_decoder decoder = {0};
  struct aac_pcm_output out = {0};
  struct adts_buffer* look = NULL;
  enum transport kind = transport(s);
  if (kind == TRANSPORT_ADIF) {
    return run_adif(s, emit, keep_going, context, detail);
  }
  s->loas = kind == TRANSPORT_LOAS;
  if (!demux_open(s)) {
    *detail = s->loas ? "This is not a LOAS stream." : "This is not an ADTS stream.";
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  *detail = track_open(s, &t);
  if (*detail) goto done;
  const struct aac_pcm_format* format = &t.format;
  wuffs_base__status status = aac_pcm_open(&decoder, format, t.config, t.config_size);
  if (status.repr) {
    *detail = status.repr;
    goto done;
  }
  *detail = aac_pcm_output_open(&out, format->rate, format->channels,
                                format->channels > 1 ? &format->matrix : NULL);
  if (*detail) goto done;
  out.keep_going = keep_going;
  out.keep_context = context;
  out.origin_ns = 0;

  // The skip threshold, in samples.
  uint64_t skip_end = 0;
  if (skip_before_ns != INT64_MIN && skip_before_ns > 0) {
    uint64_t sample = (uint64_t)(skip_before_ns / NS) * format->rate +
                      (uint64_t)(skip_before_ns % NS) * format->rate / (uint64_t)NS;
    uint64_t preroll = AAC_PCM_SEEK_PREROLL_SAMPLES;
    skip_end = sample > preroll ? sample - preroll : 0;
  }
  const uint32_t frame = format->frame;
  if (!format->sbr_mode && wuffs_aac__decoder__can_scan_lc(decoder.decoder)) {
    decoder.token = aac_history_track(s->file, s->loas ? AAC_HISTORY_LOAS : AAC_HISTORY_ADTS, 0);
  } else {
    skip_end = 0;  // SBR, PS, LTP and coupling require continuous synthesis.
  }
  if (skip_end <= AAC_PCM_SEEK_PREFIX_UNITS * frame) skip_end = 0;
  MS_TRACE(AUDIO_AAC_RAW, kind, format->rate, format->channels, frame);
  MS_TRACE(AUDIO_AAC_SEEK, skip_before_ns, skip_end, format->sbr_mode, decoder.token != 0);
  // LATM may update its configuration between units. Preserve the existing
  // two-pass scan there. ADTS uses the bounded lookahead during preroll.
  uint64_t frames = 0, counted = 0;
  struct unit u;
  if (skip_end && !s->loas) {
    if (!(look = calloc(1, sizeof *look))) {
      *detail = aac_pcm_memory_detail;
      goto done;
    }
  } else if (skip_end) {
    while (unit_next(s, &u)) {
      if (keep_going && !keep_going(context)) {
        result = AUDIO_DECODE_STOPPED;
        goto done;
      }
      frames += unit_counts(s, &t, &u);
    }
    rewind_stream(s);
  }
  bool first = true, skipped = false;
  unsigned warmup = 0;
  uint64_t position = 0;
  for (;;) {
    if (keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    bool last, near_end;
    if (look && (look->held || position < skip_end || warmup)) {
      while (look->held < LOOKAHEAD && !look->eof && (position < skip_end || warmup)) {
        if (!unit_next(s, &u)) {
          look->eof = true;
          break;
        }
        unsigned slot = (look->head + look->held) % LOOKAHEAD;
        if (u.size > sizeof look->queue[slot].bytes) {
          *detail = "Oversized ADTS access unit.";
          goto done;
        }
        memcpy(look->queue[slot].bytes, u.data, u.size);
        look->queue[slot].size = u.size;
        look->queue[slot].key = s->pos;
        look->queue[slot].counts = unit_counts(s, &t, &u);
        look->frames += look->queue[slot].counts;
        ++look->held;
      }
      if (!look->held) break;
      unsigned slot = look->head;
      look->head = (slot + 1) % LOOKAHEAD;
      --look->held;
      look->frames -= look->queue[slot].counts;
      last = look->eof && !look->frames && look->queue[slot].counts;
      near_end = look->frames <= AAC_PCM_SEEK_WARMUP_UNITS;
      decoder.key = look->queue[slot].key;
      u = (struct unit){.data = look->queue[slot].bytes, .size = look->queue[slot].size};
    } else {
      if (!unit_next(s, &u)) break;
      bool counts = !look && skip_end && unit_counts(s, &t, &u);
      last = counts && counted + 1 == frames;
      near_end = counts && counted + 1 + AAC_PCM_SEEK_WARMUP_UNITS >= frames;
      counted += counts;
      decoder.key = s->pos;
    }
    decoder.scan = !first && !near_end && position + frame <= skip_end;
    MS_TRACE(AUDIO_AAC_PACKET, position, u.size, decoder.scan, near_end);
    status = unit_decode(s, &t, &decoder, &u);
    if (status.repr) {
      if (aac_pcm_unsupported(status)) {
        *detail = aac_pcm_unsupported_detail;
        goto done;
      }
      continue;  // FFmpeg loses the frame, or it has none.
    }
    if (decoder.scan) {
      out.active = false;
      skipped = true;
      position += frame;
      continue;
    }
    if (skipped) {
      skipped = false;
      warmup = AAC_PCM_SEEK_WARMUP_UNITS;
      out.restarted = true;
    }
    // A warm-up frame is presented only when it is the last one; the last
    // warm-up frame is the resampler's history for the first presented one.
    bool present = true, history = false;
    if (warmup) {
      --warmup;
      history = !warmup && aac_pcm_resampling(&out);
      present = last;
    }
    for (uint32_t sent = 0; (present || history) && sent < frame;) {
      uint32_t n = frame - sent < AAC_PCM_CHUNK ? frame - sent : AAC_PCM_CHUNK;
      int64_t at;
      if (!time_at(position + sent, format->rate, &at)) {
        *detail = "AAC audio exceeds the playback clock range.";
        goto done;
      }
      enum audio_decode_result step = aac_pcm_present(&out, decoder.words, sent, n,
                                                      position + sent, at, emit, context, detail);
      if (step != AUDIO_DECODE_COMPLETE) {
        result = step;
        goto done;
      }
      sent += n;
    }
    first = false;
    position += frame;
  }
  if (first) {
    *detail = s->loas ? "No LOAS frame decodes." : "No ADTS frame decodes.";
    goto done;
  }
  result = aac_pcm_finish(&out, emit, context, detail);

done:
  MS_TRACE(AUDIO_AAC_END, result, kind, skip_before_ns, 0);
  free(look);
  aac_pcm_output_close(&out);
  aac_pcm_close(&decoder);
  return result;
}

// ---------------- ADIF

// Decode the block at pos, which gives its length in bytes: through its END
// element and the byte alignment after it. A block without an audio
// element gives aac_pcm_no_audio_detail and its length; FFmpeg's decoder
// gives no frame for one in MP4.
static wuffs_base__status adif_block(struct stream* s, struct aac_pcm_decoder* d,
                                     const struct aac_pcm_format* format, uint64_t pos,
                                     size_t* used) {
  size_t available;
  const uint8_t* p = bytes_from(s, pos, MAX_BLOCK, &available);
  if (!p) return wuffs_base__make_status("#truncated AAC spectral frame");
  uint64_t bits = 0;
  wuffs_base__status status = aac_pcm_decode_unframed(d, format, p, available, 0, 0, &bits);
  *used = (size_t)((bits + 7) / 8);
  if ((!status.repr || aac_pcm_no_audio(status)) && !*used) {
    status = wuffs_base__make_status("#invalid AAC spectral frame");
  }
  return status;
}

// The stream's format, from its configuration and its first block with an
// audio element, as an MP4 copy's first access unit decides it.
static const char* adif_format(struct stream* s, struct aac_pcm_format* format) {
  if (!aac_pcm_config(s->adif_config, s->adif_config_size, format)) {
    return wuffs_aacframe__adif_header__object_type(s->adif_header) != 2
        ? "Only AAC-LC and HE-AAC ADIF streams are supported."
        : "This ADIF program configuration is not supported.";
  }
  uint64_t pos = s->adif_blocks;
  for (unsigned tries = 0; tries < 64; ++tries) {
    size_t available;
    const uint8_t* p = bytes_from(s, pos, MAX_BLOCK, &available);
    if (!p) break;
    wuffs_base__slice_u8 block = wuffs_base__make_slice_u8((uint8_t*)p, available);
    if (!wuffs_aacframe__adif_header__audio_in_block(s->adif_header, block, 0)) {
      uint64_t end = wuffs_aacframe__adif_header__block_end(s->adif_header);
      if (!end || end > (uint64_t)available * 8) break;
      pos += (end + 7) / 8;
      continue;
    }
    wuffs_base__status status = aac_pcm_probe_unframed(format, s->adif_config,
                                                       s->adif_config_size, p, available, 0, 0);
    return aac_pcm_unsupported(status) ? aac_pcm_unsupported_detail : NULL;
  }
  return "The ADIF stream has no raw data block with audio.";
}

static enum audio_decode_result run_adif(struct stream* s,
                                         audio_emit_pcm emit, audio_continue keep_going,
                                         void* context, const char** detail) {
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct aac_pcm_format format;
  struct aac_pcm_decoder decoder = {0};
  struct aac_pcm_output out = {0};
  *detail = adif_format(s, &format);
  if (*detail) goto done;
  wuffs_base__status status =
      aac_pcm_open(&decoder, &format, s->adif_config, s->adif_config_size);
  if (status.repr) {
    *detail = status.repr;
    goto done;
  }
  *detail = aac_pcm_output_open(&out, format.rate, format.channels,
                                format.channels > 1 ? &format.matrix : NULL);
  if (*detail) goto done;
  out.keep_going = keep_going;
  out.keep_context = context;
  out.origin_ns = 0;
  // ADIF has no cheap restart points. The old seek decoded the entire
  // stream to build a temporary block index and decoded the suffix again.
  // Decode once, including for seeks. The consumer trims the prefix,
  // preserving PNS, overlap and resampler history exactly.
  const uint32_t frame = format.frame;
  bool first = true;
  uint64_t position = 0, pos = s->adif_blocks;
  while (pos < s->size) {
    if (keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      break;
    }
    size_t used;
    status = adif_block(s, &decoder, &format, pos, &used);
    if (aac_pcm_no_audio(status)) {
      pos += used;
      continue;
    }
    if (status.repr) {
      if (aac_pcm_unsupported(status)) {
        *detail = aac_pcm_unsupported_detail;
      } else if (first) {
        *detail = status.repr;
      }
      break;  // No later block boundary is known.
    }
    pos += used;
    for (uint32_t sent = 0; sent < frame;) {
      uint32_t n = frame - sent < AAC_PCM_CHUNK ? frame - sent : AAC_PCM_CHUNK;
      int64_t at;
      if (!time_at(position + sent, format.rate, &at)) {
        *detail = "AAC audio exceeds the playback clock range.";
        goto done;
      }
      enum audio_decode_result step = aac_pcm_present(&out, decoder.words, sent, n,
                                                      position + sent, at, emit, context, detail);
      if (step != AUDIO_DECODE_COMPLETE) {
        result = step;
        goto done;
      }
      sent += n;
    }
    first = false;
    position += frame;
  }
  if (!*detail && result != AUDIO_DECODE_STOPPED) {
    result = aac_pcm_finish(&out, emit, context, detail);
  }

done:
  aac_pcm_output_close(&out);
  aac_pcm_close(&decoder);
  return result;
}

// The presented interval needs every block's length, which decoding gives.
static bool scan_adif(struct stream* s, audio_continue keep_going, void* context, int64_t* first,
                      int64_t* end) {
  struct aac_pcm_format format;
  struct aac_pcm_decoder decoder = {0};
  bool found = false;
  if (!adif_format(s, &format) &&
      !aac_pcm_open(&decoder, &format, s->adif_config, s->adif_config_size).repr) {
    uint64_t frames = 0, pos = s->adif_blocks;
    bool going = true;
    while (going && pos < s->size) {
      size_t used;
      wuffs_base__status block = adif_block(s, &decoder, &format, pos, &used);
      if (block.repr && !aac_pcm_no_audio(block)) break;
      pos += used;
      frames += block.repr ? 0 : format.frame;
      going = !keep_going || keep_going(context);
    }
    found = going && frames && time_at(frames, format.rate, end);
    if (found) *first = 0;
  }
  aac_pcm_close(&decoder);
  return found;
}

static bool scan(struct stream* s, audio_continue keep_going, void* context, int64_t* first,
                 int64_t* end) {
  enum transport kind = transport(s);
  if (kind == TRANSPORT_ADIF) return scan_adif(s, keep_going, context, first, end);
  s->loas = kind == TRANSPORT_LOAS;
  struct track t;
  bool found = false;
  if (demux_open(s) && !track_open(s, &t)) {
    uint64_t frames = 0;
    struct unit u;
    bool going = true;
    while (going && unit_next(s, &u)) {
      going = !keep_going || keep_going(context);
      if (unit_counts(s, &t, &u)) frames += t.format.frame;
    }
    found = going && frames && time_at(frames, t.format.rate, end);
    if (found) *first = 0;
  }
  return found;
}

// ---------------- Entry points

#ifdef WUFFS_VIEWER_TS
struct transport_audio {
  audio_emit_pcm emit;
  audio_continue live;
  void* context;
  int64_t origin;
  bool overflow;
};

static bool transport_emit_pcm(void* opaque, const int16_t* pcm, size_t frames, unsigned layout,
                               int64_t pts) {
  struct transport_audio* a = opaque;
  if (pts > INT64_MAX - a->origin) {
    a->overflow = true;
    return false;
  }
  return a->emit(a->context, pcm, frames, layout, a->origin + pts);
}

static bool transport_live(void* opaque) {
  struct transport_audio* a = opaque;
  return !a->live || a->live(a->context);
}

enum audio_decode_result aac_audio_transport(struct transport_sound* reader,
    int64_t start, audio_emit_pcm emit, audio_continue live, void* context,
    int64_t* first, int64_t* end, const char** detail) {
  struct transport_audio a = {.emit = emit, .live = live, .context = context};
  a.origin = reader->origin;
  struct stream s;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  *detail = NULL;
  // Leave the standalone file identity unset. Different PIDs must never
  // share an AAC decoder checkpoint simply because they use the same file.
  if (stream_init(&s, NULL, NULL, 0) && (s.window = malloc(WINDOW))) {
    s.reader = reader;
    s.size = INT64_MAX;  // A short refill discovers the actual end.
    if (emit) {
      int64_t from = start > a.origin ? start - a.origin : INT64_MIN;
      result = run_audio(&s, from, transport_emit_pcm, transport_live, &a, detail);
    } else if (scan(&s, live, context, first, end) && *end <= INT64_MAX - a.origin) {
      *first += a.origin;
      *end += a.origin;
      result = AUDIO_DECODE_COMPLETE;
    }
    if (a.overflow || reader->status == AUDIO_DECODE_ERROR) result = AUDIO_DECODE_ERROR;
  }
  if (live && !live(context)) result = AUDIO_DECODE_STOPPED;
  if (result == AUDIO_DECODE_ERROR && !*detail) *detail = "Could not read the transport audio.";
  stream_close(&s);
  return result;
}
#endif

static enum audio_decode_result play(FILE* file, const uint8_t* bytes, size_t size,
                                     int64_t start_ns, audio_emit_pcm emit,
                                     audio_continue keep_going, void* context,
                                     const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) return AUDIO_DECODE_ERROR;
  struct stream s;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  if (!stream_init(&s, file, bytes, size)) {
    *detail = "Could not read the AAC stream.";
  } else {
    result = run_audio(&s, start_ns, emit, keep_going, context, detail);
  }
  stream_close(&s);
  return result;
}

bool aac_audio_detect(FILE* source) {
  int64_t here = _ftelli64(source);
  if (here < 0) return false;
  struct stream s;
  bool found = stream_init(&s, source, NULL, 0) && detect(&s);
  stream_close(&s);
  if (_fseeki64(source, here, SEEK_SET)) return false;
  return found;
}

bool aac_audio_detect_bytes(const uint8_t* bytes, size_t size) {
  struct stream s;
  bool found = stream_init(&s, NULL, bytes, size) && detect(&s);
  stream_close(&s);
  return found;
}

enum audio_decode_result aac_play_native_audio(FILE* source, audio_emit_pcm emit,
                                               audio_continue keep_going, void* context,
                                               const char** detail) {
  return play(source, NULL, 0, INT64_MIN, emit, keep_going, context, detail);
}

enum audio_decode_result aac_play_native_audio_from(FILE* source, int64_t start_ns,
                                                    audio_emit_pcm emit,
                                                    audio_continue keep_going, void* context,
                                                    const char** detail) {
  return play(source, NULL, 0, start_ns, emit, keep_going, context, detail);
}

enum audio_decode_result aac_play_native_audio_bytes(const uint8_t* bytes, size_t size,
                                                     int64_t start_ns, audio_emit_pcm emit,
                                                     audio_continue keep_going, void* context,
                                                     const char** detail) {
  return play(NULL, bytes, size, start_ns, emit, keep_going, context, detail);
}

bool aac_scan_native_audio(FILE* source, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  struct stream s;
  bool found = stream_init(&s, source, NULL, 0) && scan(&s, keep_going, context, first, end);
  stream_close(&s);
  return found;
}

bool aac_scan_native_audio_bytes(const uint8_t* bytes, size_t size, audio_continue keep_going,
                                 void* context, int64_t* first, int64_t* end) {
  struct stream s;
  bool found = stream_init(&s, NULL, bytes, size) && scan(&s, keep_going, context, first, end);
  stream_close(&s);
  return found;
}
