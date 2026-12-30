#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif
#define WUFFS_IMPLEMENTATION
// The viewer, and hosts that build the Wuffs base in another file
// (MP4_INDEX_SHARED_WUFFS), take only the MP4 module from here.
#if defined(WUFFS_VIEWER_MP4_AUDIO) || defined(MP4_INDEX_SHARED_WUFFS)
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__MP4
#else
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#define WUFFS_CONFIG__MODULE__BASE__CORE
#endif
#include "wuffs-mp4.c"

#include "mp4_index.h"
#include "../vp9/viewer/moon-trace.h"
#include "mp4_time.h"
#include "../avc/avc_nal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define file_seek _fseeki64
#define file_tell _ftelli64
#else
#define file_seek fseeko
#define file_tell ftello
#endif

#define TAG MP4_TAG

typedef struct {
  size_t start, end;
} span;

typedef struct {
  uint32_t type;
  span payload;
} box;

// A sample description: its entry type, decoder configuration and colour.
typedef struct {
  uint32_t type, data_reference;
  uint32_t width, height, sar_num, sar_den, object_type;
  span config;
#if defined(MP4_INDEX_AV2)
  span av2_children;
#endif
  bool colour, full_range;
  uint16_t primaries, transfer, matrix;
  mp4_sound sound;
  mp4_hdr_boxes hdr;
} entry_info;

typedef struct {
  uint32_t id, scale, codec, handler;
  char name[128], language[4];
  uint32_t width, height, sar_num, sar_den, object_type;
  span config, stts, ctts, stsc, stsz, offsets, stss, stps, elst;
  uint32_t offset_width;
  bool compact_sizes;
  int64_t edit_start;
  uint64_t edit_duration, edit_delay, duration;
  uint32_t edit_count;
  bool edits_simple, edit_to_end;
  bool colour, full_range;
  uint16_t primaries, transfer, matrix;
  uint32_t gapless_priming, gapless_remainder;
  int32_t gapless_samples;
  mp4_sound sound;
  mp4_hdr_boxes hdr;
  // The sample descriptions. As FFmpeg's pseudo_stream_id, selected is -1
  // when every description's samples are kept, else the zero-based
  // description whose samples alone are kept.
  entry_info* entries;
  uint32_t num_entries;
  int32_t selected;
  int32_t roll;
  // The track header's matrix times the movie header's, as FFmpeg composes
  // them.
  int32_t display[9];
  // Decode times after the sample table and after the last fragment run,
  // the largest presentation end, and the number of fragment samples.
  int64_t table_end, track_end, fragment_end;
  uint64_t fragment_samples;
} track;

#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
// The AV2 binding uses ISO composition offsets and sync signalling.
// Retain the compatibility rules for existing tracks and callers.
static bool
iso_av2(const track* t) {
  return t && (t->codec == TAG('a','v','0','2') || t->codec == TAG('a','u','0','2'));
}
#endif

typedef struct {
  uint64_t start, end;
} file_span;

// A moof box: its start and its payload.
typedef struct {
  uint64_t offset;
  file_span payload;
} moof_span;

// A track run (trun) of an indexed track. Its payload is kept in the
// movie's run bytes. The cursor reads its samples with the Wuffs run reader.
typedef struct {
  size_t slot;
  size_t start, end;
  uint64_t data;
  int64_t dts;
  uint32_t count;
  uint32_t duration, size, flags, description;
} frag_run;

struct mp4_index {
  FILE* file;
  track tracks[32];
  size_t num_tracks;
  uint32_t timescale;
  int32_t movie_display[9];
  uint8_t* data;
  uint64_t file_size, metadata_start;
  file_span file_type;
  bool duplicate_file_type;
  size_t metadata_size;
  file_span* mdats;
  size_t num_mdats, mdats_capacity;
  // found_tfhd: whether the last movie fragment had a track fragment
  // header of a track with track extends, which FFmpeg keeps as its state.
  bool fragmented, fragmented_hint, found_tfhd;
  // Whether the last media data overruns the file, which is cut.
  bool cut;
  // A still image's primary item, indexed as a one-sample track over a
  // movie built in data (item_movie): its configuration lies in the file at
  // item_config.
  bool item;
  uint64_t item_config;
  uint32_t item_width, item_height;
  // Why the file is refused (mp4_index_open_checked), or NULL.
  const char* refusal;
  struct open_progress* opening;
  moof_span* moofs;
  size_t num_moofs, moofs_capacity;
  uint8_t* run_bytes;
  size_t run_bytes_size, run_bytes_capacity;
  frag_run* runs;
  size_t num_runs, runs_capacity;
  wuffs_mp4__decoder decoder;
  wuffs_mp4__fragment_header fragment;
};
typedef struct mp4_index movie;

// An optional callback borrowed only during construction. A canceled
// probe stays canceled even in optional metadata or an ignored track.
struct open_progress {
  bool (*live)(void*);
  void* context;
  unsigned boxes;
  bool stopped;
};

static bool
opening_live(const movie* m) {
  struct open_progress* p = m->opening;
  if (!p) return true;
  if (!p->stopped && !p->live(p->context)) p->stopped = true;
  return !p->stopped;
}

static bool
read_data(const movie* m, uint8_t* dst, size_t size) {
  if (!m->opening) return fread(dst, 1, size, m->file) == size;
  while (size) {
    size_t n = size > 262144 ? 262144 : size;
    if (!opening_live(m) || fread(dst, 1, n, m->file) != n) return false;
    dst += n;
    size -= n;
  }
  return true;
}

// Bounds on retained fragment metadata: one moof, and the track runs kept.
enum {
  MOOF_LIMIT = 64 * 1024 * 1024,
  RUN_BYTES_LIMIT = 256 * 1024 * 1024,
};

static int64_t
signed32(uint32_t value) {
  return (value <= INT32_MAX) ? value : (int64_t)value - INT64_C(4294967296);
}

static size_t
length(span s) {
  return s.end - s.start;
}

static wuffs_base__slice_u8
payload_slice(const uint8_t* data, span s) {
  return wuffs_base__make_slice_u8((uint8_t*)data + s.start, length(s));
}

// Grow an array to hold one more element.
static bool
reserve(void** items, size_t* capacity, size_t count, size_t size) {
  if (count < *capacity) {
    return true;
  }
  size_t next = *capacity ? *capacity * 2 : 16;
  if (next > SIZE_MAX / size) {
    return false;
  }
  void* grown = realloc(*items, next * size);
  if (!grown) {
    return false;
  }
  *items = grown;
  *capacity = next;
  return true;
}

// Like FFmpeg, a list of child boxes ends when fewer than 8 bytes remain,
// such as QuickTime's 4-byte zero terminator.
static bool
more_boxes(span children) {
  return length(children) >= 8;
}

// Read the next child box of a payload held at data, whose first byte lies at
// file offset base. A failure leaves the decoder usable, for callers that
// tolerate an irregular box.
static bool
next_box_in(movie* m, const uint8_t* data, uint64_t base, span* children, box* b) {
  if (m->opening && (m->opening->stopped ||
                     (!(++m->opening->boxes % 256) && !opening_live(m)))) return false;
  wuffs_base__io_buffer io = wuffs_base__ptr_u8__reader(
      (uint8_t*)data + children->start, length(*children), true);
  io.meta.pos = children->start;
  wuffs_base__status status = wuffs_mp4__decoder__read_header(
      &m->decoder, &io, children->end, false);
  if (!wuffs_base__status__is_ok(&status)) {
    fprintf(stderr, "box at %" PRIu64 ": %s\n", base + children->start, status.repr);
    // The error disabled the decoder. Should resetting it fail, it stays
    // disabled and later reads fail, as before.
    wuffs_base__status reset = wuffs_mp4__decoder__initialize(
        &m->decoder, sizeof(m->decoder), WUFFS_VERSION, 0);
    (void)reset;
    return false;
  }
  b->type = wuffs_mp4__decoder__box_type(&m->decoder);
  b->payload.start = (size_t)wuffs_mp4__decoder__payload_offset(&m->decoder);
  b->payload.end = (size_t)wuffs_mp4__decoder__box_end(&m->decoder);
  children->start = b->payload.end;
  return true;
}

static bool
next_box(movie* m, span* children, box* b) {
  return next_box_in(m, m->data, m->metadata_start, children, b);
}

static bool
find_box(movie* m, span children, uint32_t type, span* result) {
  *result = (span){0};
  while (more_boxes(children)) {
    box b;
    if (!next_box(m, &children, &b)) {
      return false;
    }
    if (b.type == type) {
      if (result->start) {
        return false;
      }
      *result = b.payload;
    }
  }
  return true;
}

// The Wuffs entry field reader, for the payloads of sample entries and their
// codec boxes (index.wuffs).
static bool
entry_fields(wuffs_mp4__entry_fields* reader) {
  return !wuffs_mp4__entry_fields__initialize(reader, sizeof(*reader), WUFFS_VERSION, 0).repr;
}

bool
mp4_zero_sample(uint8_t* src, size_t size) {
  wuffs_mp4__entry_fields reader;
  return src && entry_fields(&reader) &&
         wuffs_mp4__entry_fields__zero_sample(&reader, wuffs_base__make_slice_u8(src, size));
}

// The AudioSpecificConfig of an esds, read by the Wuffs esds reader.
static bool
audio_config(movie* m, span esds, span* result) {
  wuffs_mp4__entry_fields reader;
  if (!esds.start || !entry_fields(&reader) ||
      wuffs_mp4__entry_fields__esds_config(&reader, payload_slice(m->data, esds)).repr) {
    return false;
  }
  size_t start = esds.start + (size_t)wuffs_mp4__entry_fields__start(&reader);
  *result = (span){start, start + (size_t)wuffs_mp4__entry_fields__length(&reader)};
  return true;
}

// Find the AAC configuration in the children of an mp4a sound description.
// QuickTime version 1 and 2 descriptions add 16 and 36 bytes of fields
// before the child boxes, and usually put the descriptor in a wave box.
static bool
aac_entry(movie* m, span children, span* config) {
  wuffs_mp4__entry_fields reader;
  size_t fields = entry_fields(&reader) ? (size_t)wuffs_mp4__entry_fields__sound_children(
                                              &reader, payload_slice(m->data, children))
                                        : 0;
  if (!fields) {
    return false;
  }
  children.start += fields;
  span esds, wave;
  if (!find_box(m, children, TAG('e','s','d','s'), &esds) ||
      !find_box(m, children, TAG('w','a','v','e'), &wave)) {
    return false;
  }
  if (!esds.start && wave.start && !find_box(m, wave, TAG('e','s','d','s'), &esds)) {
    return false;
  }
  return audio_config(m, esds, config);
}

// The colour description and HDR boxes among the children of a visual
// sample entry, after its 78 bytes of fields: the first nclx or nclc colr box
// (unless the entry has one already), the first mastering box (mdcv or
// SmDm) and the first light level box (clli or CoLL) in box order, as
// FFmpeg's mov demuxer ignores later duplicates of either kind. Irregular boxes end the walk; the entry keeps
// what was found before them. The colr payload is read by index.wuffs.
static void
visual_extras(movie* m, span children, entry_info* e) {
  wuffs_mp4__entry_fields colour;
  if (!entry_fields(&colour)) {
    return;
  }
  while (more_boxes(children)) {
    box b;
    if (!next_box(m, &children, &b)) {
      return;
    }
    const uint8_t* p = m->data + b.payload.start;
    uint64_t n = length(b.payload);
    mp4_hdr_boxes* h = &e->hdr;
    if (b.type == TAG('p','a','s','p') && !e->sar_num) {
      uint64_t spacing = wuffs_mp4__entry_fields__pixel_spacing(&colour, payload_slice(m->data, b.payload));
      if ((spacing >> 32) && (uint32_t)spacing) {
        e->sar_num = (uint32_t)(spacing >> 32);
        e->sar_den = (uint32_t)spacing;
      }
    } else if (b.type == TAG('c','o','l','r') && !e->colour &&
        !wuffs_mp4__entry_fields__colour(&colour, payload_slice(m->data, b.payload)).repr) {
      e->colour = true;
      e->primaries = (uint16_t)wuffs_mp4__entry_fields__primaries(&colour);
      e->transfer = (uint16_t)wuffs_mp4__entry_fields__transfer(&colour);
      e->matrix = (uint16_t)wuffs_mp4__entry_fields__matrix(&colour);
      e->full_range = wuffs_mp4__entry_fields__full_range(&colour) != 0;
    } else if (b.type == TAG('m','d','c','v') && !h->has_mdcv && !h->has_smdm && n >= sizeof h->mdcv) {
      h->has_mdcv = true;
      memcpy(h->mdcv, p, sizeof h->mdcv);
    } else if (b.type == TAG('c','l','l','i') && !h->has_clli && !h->has_coll && n >= sizeof h->clli) {
      h->has_clli = true;
      memcpy(h->clli, p, sizeof h->clli);
    } else if (b.type == TAG('S','m','D','m') && !h->has_smdm && !h->has_mdcv && n >= sizeof h->smdm && !p[0]) {
      h->has_smdm = true;
      memcpy(h->smdm, p, sizeof h->smdm);
    } else if (b.type == TAG('C','o','L','L') && !h->has_coll && !h->has_clli && n >= sizeof h->coll && !p[0]) {
      h->has_coll = true;
      memcpy(h->coll, p, sizeof h->coll);
    }
  }
}

// Read the direct configuration child and the optional colour description.
// The av1C payload is the AV1CodecConfigurationRecord,
// byte for byte the Matroska CodecPrivate. The vpcC payload keeps its version 1
// FullBox header. Any irregularity leaves the configuration empty, so the
// track stays indexed but is not decodable, as for an unknown entry.
static void
visual_config_entry(movie* m, span children, uint32_t child, entry_info* e) {
  wuffs_mp4__entry_fields reader, colour;
  if (!entry_fields(&reader) || !entry_fields(&colour)) {
    return;
  }
  span config = {0};
  bool coloured = false;
  while (more_boxes(children)) {
    box b;
    if (!next_box(m, &children, &b)) {
      return;
    }
    if (b.type == child) {
      if (config.start) {
        return;
      }
      config = b.payload;
    } else if ((child == TAG('a','v','2','C') || child == TAG('a','u','2','C')) &&
               (b.type == TAG('a','v','2','C') || b.type == TAG('a','u','2','C'))) {
      return;
    } else if (b.type == TAG('c','o','l','r') && !coloured) {
      // The first ISO nclx or QuickTime nclc description (index.wuffs).
      coloured = !wuffs_mp4__entry_fields__colour(&colour, payload_slice(m->data, b.payload)).repr;
    }
  }
  if (!config.start) {
    return;
  }
  wuffs_base__slice_u8 record = payload_slice(m->data, config);
  // An empty av1C, which FFmpeg writes to a fragmented movie whose encoder
  // gave no sequence header in advance, leaves it to the samples, as FFmpeg
  // reads it: the entry stays decodable with a configuration of 0 bytes.
  // For draft av02 and au02 this is just a location. The AV2 transport
  // validates the brand and configuration before accepting any samples.
  if ((child == TAG('a','v','1','C') && length(config) &&
       !wuffs_mp4__entry_fields__av1c_ok(&reader, record)) ||
      (child == TAG('v','p','c','C') && !wuffs_mp4__entry_fields__vpcc_ok(&reader, record))) {
    return;
  }
  e->config = config;
  if (coloured) {
    e->colour = true;
    e->primaries = (uint16_t)wuffs_mp4__entry_fields__primaries(&colour);
    e->transfer = (uint16_t)wuffs_mp4__entry_fields__transfer(&colour);
    e->matrix = (uint16_t)wuffs_mp4__entry_fields__matrix(&colour);
    e->full_range = wuffs_mp4__entry_fields__full_range(&colour) != 0;
  }
}

_Static_assert(MP4_SOUND_PCM_U8 == WUFFS_MP4__SOUND_PCM_U8 &&
               MP4_SOUND_PCM_S32BE == WUFFS_MP4__SOUND_PCM_S32BE &&
               MP4_SOUND_OPUS == WUFFS_MP4__SOUND_OPUS && MP4_SOUND_MP3 == WUFFS_MP4__SOUND_MP3 &&
               MP4_SOUND_FLAC == WUFFS_MP4__SOUND_FLAC && MP4_SOUND_AMR_NB == WUFFS_MP4__SOUND_AMR_NB &&
               MP4_SOUND_TRUEHD == WUFFS_MP4__SOUND_TRUEHD &&
               MP4_SOUND_PCM_F32LE == WUFFS_MP4__SOUND_PCM_F32LE &&
               MP4_SOUND_PCM_F64BE == WUFFS_MP4__SOUND_PCM_F64BE &&
               MP4_SOUND_ULAW == WUFFS_MP4__SOUND_ULAW && MP4_SOUND_ALAW == WUFFS_MP4__SOUND_ALAW &&
               MP4_SOUND_PCM_S64BE == WUFFS_MP4__SOUND_PCM_S64BE &&
               MP4_SOUND_ADPCM_MS == WUFFS_MP4__SOUND_ADPCM_MS &&
               MP4_SOUND_ADPCM_IMA_QT == WUFFS_MP4__SOUND_ADPCM_IMA_QT &&
               MP4_SOUND_ALAC == WUFFS_MP4__SOUND_ALAC && MP4_SOUND_AMR_WB == WUFFS_MP4__SOUND_AMR_WB,
               "The sound formats are the Wuffs reader's.");

// The sound description of a PCM, Opus, MP3, FLAC, AMR-NB/WB, TrueHD or ALAC
// entry, read by the Wuffs sound_entry reader. Opus, FLAC, AMR-NB/WB, TrueHD
// and ALAC entries take their codec box payload as configuration.
static void
sound_entry(movie* m, box b, entry_info* e) {
  wuffs_mp4__sound_entry reader;
  if (wuffs_mp4__sound_entry__initialize(&reader, sizeof reader, WUFFS_VERSION, 0).repr) {
    return;
  }
  wuffs_base__slice_u8 payload = wuffs_base__make_slice_u8(
      m->data + b.payload.start, length(b.payload));
  if (wuffs_mp4__sound_entry__parse(&reader, payload, b.type).repr) {
    return;
  }
  uint32_t format = wuffs_mp4__sound_entry__format(&reader);
  if (format == MP4_SOUND_OPUS || format == MP4_SOUND_FLAC || format == MP4_SOUND_AMR_NB ||
      format == MP4_SOUND_AMR_WB || format == MP4_SOUND_TRUEHD || format == MP4_SOUND_ALAC) {
    uint64_t at = wuffs_mp4__sound_entry__dops_offset(&reader);
    uint64_t size = wuffs_mp4__sound_entry__dops_length(&reader);
    if (!at || at > length(b.payload) || size > length(b.payload) - at) {
      return;
    }
    e->config = (span){b.payload.start + (size_t)at, b.payload.start + (size_t)(at + size)};
  }
  e->sound = (mp4_sound){
      .format = format,
      .channels = wuffs_mp4__sound_entry__channels(&reader),
      .bits = wuffs_mp4__sound_entry__bits(&reader),
      .rate = wuffs_mp4__sound_entry__rate(&reader),
      .frame_bytes = wuffs_mp4__sound_entry__frame_bytes(&reader),
      .frame_samples = wuffs_mp4__sound_entry__frame_samples(&reader),
      .block_bytes = wuffs_mp4__sound_entry__block_bytes(&reader),
      .amr_frames_per_sample = wuffs_mp4__sound_entry__amr_frames_per_sample(&reader),
  };
}

// Fail for a malformed sample entry. Unrecognized entries keep an empty
// configuration, as do an mp4a entry without an AAC decoder
// descriptor, an AVC or HEVC entry whose avcC or hvcC is not a version 1
// record of at least 7 or 23 bytes (or an hev1 byte-stream VPS prefix),
// and an av01 or vp09 entry without a valid
// av1C or vpcC: the track stays indexed but is not decodable.
static bool
sample_entry(movie* m, box b, entry_info* e, bool video) {
  span children = b.payload;
  *e = (entry_info){.type = b.type};
  wuffs_mp4__entry_fields reader;
  if (!entry_fields(&reader)) {
    return false;
  }
  e->data_reference =
      wuffs_mp4__entry_fields__data_reference_index(&reader, payload_slice(m->data, children));
  if (!e->data_reference) {
    return false;
  }
  if (video) {
    uint32_t size = wuffs_mp4__entry_fields__visual_size(&reader, payload_slice(m->data, children));
    e->width = size >> 16;
    e->height = size & 0xFFFF;
  }
  bool avc = b.type == TAG('a','v','c','1') || b.type == TAG('a','v','c','3');
  bool hevc = b.type == TAG('h','v','c','1') || b.type == TAG('h','e','v','1');
  if (avc || hevc) {
    if (length(children) >= 78) {
      children.start += 78;
      uint32_t type = avc ? TAG('a','v','c','C') : TAG('h','v','c','C');
      visual_extras(m, children, e);
      if (find_box(m, children, type, &e->config) && e->config.start) {
        wuffs_base__slice_u8 config = payload_slice(m->data, e->config);
        // A non-standard hev1 muxer can put the complete configuration
        // in-band. Preserve an explicitly empty hvcC, distinct from an
        // absent or malformed box. Playback must verify the first sample.
        if (wuffs_mp4__entry_fields__avc_config_ok(&reader, config, hevc) ||
            (b.type == TAG('h','e','v','1') &&
             (!config.len || wuffs_mp4__entry_fields__hevc_annex_b_prefix(&reader, config)))) {
          return true;
        }
      }
    }
    e->config = (span){0};
    return true;
  }
  bool av1 = b.type == TAG('a','v','0','1');
  if (video && length(children) >= 78) {
    children.start += 78;
    if (av1 || b.type == TAG('v','p','0','9') || b.type == TAG('v','p','0','8')) {
      visual_config_entry(m, children, av1 ? TAG('a','v','1','C') : TAG('v','p','c','C'), e);
    } else if (b.type == TAG('a','v','0','2') || b.type == TAG('a','u','0','2')) {
#if defined(MP4_INDEX_AV2)
      e->av2_children = children;
#endif
      visual_config_entry(m, children, b.type == TAG('a','v','0','2') ?
                          TAG('a','v','2','C') : TAG('a','u','2','C'), e);
    } else if (b.type == TAG('m','p','4','v')) {
      span esds;
      if (find_box(m, children, TAG('e','s','d','s'), &esds) && esds.start &&
          !wuffs_mp4__entry_fields__esds_video(&reader, payload_slice(m->data, esds)).repr) {
        e->object_type = wuffs_mp4__entry_fields__object_type(&reader);
        size_t size = (size_t)wuffs_mp4__entry_fields__length(&reader);
        if (size) {
          size_t at = esds.start + (size_t)wuffs_mp4__entry_fields__start(&reader);
          e->config = (span){at, at + size};
        }
      }
    }
    visual_extras(m, children, e);
    return true;
  }
  if (b.type == TAG('m','p','4','a') && !aac_entry(m, children, &e->config)) {
    e->config = (span){0};
  }
  if (!e->config.start) {
    sound_entry(m, b, e);
  }
  return true;
}

static bool
av2_entry_type(uint32_t type) {
  return type == TAG('a','v','0','2') || type == TAG('a','u','0','2');
}

// Read every sample description. Like FFmpeg, keep the samples of every
// description when a later one has the entry type of the first, and else
// only those of the first: FFmpeg skips a description of another type.
// Both AV2 entries have the same codec, with different configuration
// placement. Preserve switches and let the transport select per sample.
static bool
description(movie* m, span stsd, track* t) {
  wuffs_mp4__header_box reader;
  if (!stsd.start ||
      wuffs_mp4__header_box__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__header_box__descriptions(&reader, payload_slice(m->data, stsd)).repr) {
    return false;
  }
  uint32_t count = wuffs_mp4__header_box__value(&reader);
  t->entries = calloc(count, sizeof(entry_info));
  if (!t->entries) {
    return false;
  }
  t->num_entries = count;
  stsd.start += 8;
  t->selected = 0;
  for (uint32_t i = 0; i < count; i++) {
    box b;
    if (!more_boxes(stsd) || !next_box(m, &stsd, &b) ||
        !sample_entry(m, b, &t->entries[i],
                      t->handler == TAG('v','i','d','e') || t->handler == TAG('p','i','c','t'))) {
      return false;
    }
    if (i && (t->entries[i].type == t->entries[0].type ||
              (av2_entry_type(t->entries[0].type) && av2_entry_type(t->entries[i].type)))) {
      t->selected = -1;
    }
  }
  return true;
}

// The timescale or track ID of a header box, and a media header's duration,
// read by the Wuffs header box reader.
static bool
clock_box(movie* m, span s, uint32_t* value, uint64_t* duration) {
  wuffs_mp4__header_box reader;
  if (!s.start || wuffs_mp4__header_box__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__header_box__clock(&reader, payload_slice(m->data, s)).repr) {
    return false;
  }
  *value = wuffs_mp4__header_box__value(&reader);
  if (duration) {
    *duration = wuffs_mp4__header_box__duration(&reader);
  }
  return true;
}

// A header box's transformation matrix, read by the Wuffs display matrix
// reader. An unreadable matrix stays the identity, as in FFmpeg, which reads
// a truncated header's missing bytes as zeros only to reject the box.
static void
display_matrix(movie* m, span s, bool is_track, int32_t values[9]) {
  static const int32_t identity[9] = {0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000};
  memcpy(values, identity, sizeof(identity));
  wuffs_mp4__display_matrix reader;
  if (!s.start ||
      wuffs_mp4__display_matrix__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__display_matrix__read(&reader, payload_slice(m->data, s), is_track).repr) {
    return;
  }
  for (uint32_t i = 0; i < 9; i++) {
    values[i] = (int32_t)wuffs_mp4__display_matrix__value(&reader, i);
  }
}

// FFmpeg's mov_read_tkhd: the track matrix times the movie matrix, each
// product shifted by its column's fixed-point fraction (16, 16, then 30).
static void
compose_display(const int32_t track[9], const int32_t movie[9], int32_t out[9]) {
  static const int shift[3] = {16, 16, 30};
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      int64_t sum = 0;
      for (int e = 0; e < 3; e++) {
        sum += ((int64_t)track[i * 3 + e] * movie[e * 3 + j]) >> shift[e];
      }
      out[i * 3 + j] = (int32_t)sum;
    }
  }
}

// Read the edit list with the Wuffs edit reader. Media times below -1 are
// rejected. FFmpeg plays every media rate as 1, also a dwell's 0, and so do
// the single-edit fields: they take the first non-empty edit and the empty
// edits before it. edits_simple tells whether that is the whole list, at
// rate 1.
static bool
edits(movie* m, span edts, track* t) {
  span elst;
  if (!find_box(m, edts, TAG('e','l','s','t'), &elst)) {
    return false;
  }
  if (!elst.start) {
    return true;
  }
  wuffs_mp4__edit_reader reader;
  wuffs_base__slice_u8 src = payload_slice(m->data, elst);
  if (wuffs_mp4__edit_reader__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__edit_reader__start(&reader, src).repr) {
    return false;
  }
  uint32_t count = wuffs_mp4__edit_reader__count(&reader);
  if (!count) {
    return true;
  }
  bool media = false, simple = true;
  uint64_t delay = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (!(i % 1024) && !opening_live(m)) return false;
    if (wuffs_mp4__edit_reader__next(&reader, src).repr) {
      return false;
    }
    int64_t time = wuffs_mp4__edit_reader__media_time(&reader);
    uint64_t duration = wuffs_mp4__edit_reader__segment_duration(&reader);
    uint32_t rate = wuffs_mp4__edit_reader__media_rate(&reader);
    if (time < -1) {
      return false;
    }
    if (rate != 0x10000 || media) {
      simple = false;
    }
    if (media) {
      // Only described by mp4_index_edit.
    } else if (time == -1) {
      if (delay > UINT64_MAX - duration) {
        return false;
      }
      delay += duration;
    } else {
      media = true;
      t->edit_start = time;
      t->edit_duration = duration;
    }
  }
  t->elst = elst;
  t->edit_count = count;
  t->edit_delay = delay;
  t->edits_simple = simple;
  if (!media) {
    // Only empty edits: like FFmpeg, present no sample.
    t->edit_start = 0;
    t->edit_duration = 0;
  }
  // In a fragmented movie, an edit of zero length lasts to the end of the
  // media. Its length is known once the fragments are read.
  t->edit_to_end = media && m->fragmented && !t->edit_duration;
  return true;
}

static const char mp4_refusal_data_reference[] =
    "An MP4/QuickTime data reference does not identify this file as the source. "
    "Moonshot plays only self-contained media.";
static const char mp4_refusal_item_reference[] =
    "This HEIF item data reference requires a separate data source. "
    "Moonshot reads only self-contained images.";
static const char mp4_refusal_reference_movie[] =
    "Moonshot cannot play a QuickTime reference movie. It never follows movie references.";

// Every sample description must select an entry that marks this file as
// the data source. No reference payload is handed to the host.
static bool
self_contained(movie* m, span minf, const track* t) {
  span dinf, dref;
  wuffs_mp4__reference_table reader;
  if (!find_box(m, minf, TAG('d','i','n','f'), &dinf) || !dinf.start ||
      !find_box(m, dinf, TAG('d','r','e','f'), &dref) || !dref.start ||
      wuffs_mp4__reference_table__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__reference_table__read(&reader, payload_slice(m->data, dref)).repr) {
    return false;
  }
  for (uint32_t i = 0; i < t->num_entries; i++) {
    uint32_t kind = wuffs_mp4__reference_table__lookup(&reader, t->entries[i].data_reference);
    if (kind == 2) {
      m->refusal = mp4_refusal_data_reference;
    }
    if (kind != 1) {
      return false;
    }
  }
  return true;
}

static bool
track_handler(movie* m, span trak, uint32_t* type) {
  span mdia, hdlr;
  wuffs_mp4__header_box reader;
  if (!find_box(m, trak, TAG('m','d','i','a'), &mdia) || !mdia.start ||
      !find_box(m, mdia, TAG('h','d','l','r'), &hdlr) || !hdlr.start ||
      wuffs_mp4__header_box__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__header_box__handler(&reader, payload_slice(m->data, hdlr)).repr) {
    return false;
  }
  *type = wuffs_mp4__header_box__value(&reader);
  return true;
}

// The roll recovery distance shared by every sample of the sample table:
// one roll group description mapped to by every run of the roll sbgp, read
// with the Wuffs roll group reader. A malformed or partial grouping gives 0,
// as FFmpeg reads neither box.
static int32_t
roll_distance(movie* m, span stbl) {
  wuffs_mp4__roll_group group;
  if (wuffs_mp4__roll_group__initialize(&group, sizeof(group), WUFFS_VERSION, 0).repr) {
    return 0;
  }
  while (more_boxes(stbl)) {
    box b;
    if (!next_box(m, &stbl, &b)) {
      return 0;
    }
    wuffs_base__slice_u8 src = payload_slice(m->data, b.payload);
    if ((b.type == TAG('s','g','p','d') && wuffs_mp4__roll_group__sgpd(&group, src).repr) ||
        (b.type == TAG('s','b','g','p') && wuffs_mp4__roll_group__sbgp(&group, src).repr)) {
      return 0;
    }
  }
  if (wuffs_mp4__roll_group__descriptions(&group) != 1 ||
      !wuffs_mp4__roll_group__has_mapping(&group) || !wuffs_mp4__roll_group__uniform(&group)) {
    return 0;
  }
  return (int32_t)wuffs_mp4__roll_group__distance(&group);
}

static void
track_labels(movie* m, span trak, span mdia, span mdhd, track* t) {
  uint32_t lang = wuffs_mp4__decoder__track_language(&m->decoder, payload_slice(m->data, mdhd));
  t->language[0] = (char)(lang >> 16);
  t->language[1] = (char)(lang >> 8);
  t->language[2] = (char)lang;
  t->language[3] = 0;
  span udta, name;
  bool named = find_box(m, trak, TAG('u','d','t','a'), &udta) && udta.start &&
               find_box(m, udta, TAG('n','a','m','e'), &name) && length(name);
  if (!named && (!find_box(m, mdia, TAG('h','d','l','r'), &name) || !name.start)) return;
  wuffs_base__slice_u8 src = payload_slice(m->data, name);
  uint32_t bounds = wuffs_mp4__decoder__track_text(&m->decoder, src, !named);
  unsigned at = bounds >> 8, n = bounds & 255;
  if (at > src.len || n > src.len - at || n >= sizeof t->name) return;
  memcpy(t->name, src.ptr + at, n);
  t->name[n] = 0;
  if (!named && (!strcmp(t->name, "VideoHandler") || !strcmp(t->name, "SoundHandler") ||
                 !strcmp(t->name, "Core Media Video") || !strcmp(t->name, "Core Media Audio") ||
                 !strcmp(t->name, "Video") || !strcmp(t->name, "Audio"))) t->name[0] = 0;
}

static bool
read_track(movie* m, span trak, track* t) {
  span tkhd, mdia, mdhd, minf, stbl, co64, stz2, stsd, edts;
  if (!find_box(m, trak, TAG('t','k','h','d'), &tkhd) ||
      !clock_box(m, tkhd, &t->id, NULL) ||
      !find_box(m, trak, TAG('e','d','t','s'), &edts) ||
      (edts.start && !edits(m, edts, t)) ||
      !find_box(m, trak, TAG('m','d','i','a'), &mdia) ||
      !find_box(m, mdia, TAG('m','d','h','d'), &mdhd) ||
      !clock_box(m, mdhd, &t->scale, &t->duration) ||
      !find_box(m, mdia, TAG('m','i','n','f'), &minf) ||
      !find_box(m, minf, TAG('s','t','b','l'), &stbl) ||
      !find_box(m, stbl, TAG('s','t','s','d'), &stsd) ||
      !description(m, stsd, t) ||
      !self_contained(m, minf, t) ||
      !find_box(m, stbl, TAG('s','t','t','s'), &t->stts) ||
      !find_box(m, stbl, TAG('c','t','t','s'), &t->ctts) ||
      !find_box(m, stbl, TAG('s','t','s','c'), &t->stsc) ||
      !find_box(m, stbl, TAG('s','t','s','z'), &t->stsz) ||
      !find_box(m, stbl, TAG('s','t','z','2'), &stz2) ||
      !find_box(m, stbl, TAG('s','t','s','s'), &t->stss) ||
      !find_box(m, stbl, TAG('s','t','p','s'), &t->stps) ||
      !find_box(m, stbl, TAG('s','t','c','o'), &t->offsets) ||
      !find_box(m, stbl, TAG('c','o','6','4'), &co64) ||
      (!!t->offsets.start == !!co64.start) ||
      (!!t->stsz.start == !!stz2.start)) {
    return false;
  }
  track_labels(m, trak, mdia, mdhd, t);
  int32_t own[9];
  display_matrix(m, tkhd, true, own);
  compose_display(own, m->movie_display, t->display);
  t->offset_width = co64.start ? 8 : 4;
  if (co64.start) {
    t->offsets = co64;
  }
  if (stz2.start) {
    t->stsz = stz2;
    t->compact_sizes = true;
  }
  t->roll = roll_distance(m, stbl);
  // FFmpeg takes the configuration of the description that the first chunk
  // uses, and the entry type of the first description.
  uint32_t primary = 0;
  wuffs_mp4__box_table stsc;
  if (!wuffs_mp4__box_table__initialize(&stsc, sizeof(stsc), WUFFS_VERSION, 0).repr) {
    uint32_t first = wuffs_mp4__box_table__first_description(&stsc, payload_slice(m->data, t->stsc));
    if (first > 1 && first <= t->num_entries &&
        t->entries[first - 1].type == t->entries[0].type) {
      primary = first - 1;
    }
  }
  const entry_info* e = &t->entries[primary];
  t->codec = t->entries[0].type;
  t->config = e->config;
  t->width = e->width;
  t->height = e->height;
  t->sar_num = e->sar_num;
  t->sar_den = e->sar_den;
  t->object_type = e->object_type;
  t->sound = e->sound;
  t->colour = e->colour;
  t->hdr = e->hdr;
  t->full_range = e->full_range;
  t->primaries = e->primaries;
  t->transfer = e->transfer;
  t->matrix = e->matrix;
  return true;
}

// A sample table read by the Wuffs table reader (index.wuffs), which checks
// its header and entry count and reads its entries.
typedef struct {
  wuffs_mp4__box_table reader;
  wuffs_base__slice_u8 src;
  uint32_t count;
} table;

static bool
read_table(const movie* m, span s, uint32_t width, bool allow_v1, table* t) {
  t->src = payload_slice(m->data, s);
  if (wuffs_mp4__box_table__initialize(&t->reader, sizeof(t->reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__box_table__start(&t->reader, t->src, width, allow_v1).repr) {
    return false;
  }
  t->count = wuffs_mp4__box_table__count(&t->reader);
  return true;
}

// Field field of entry i of a table.
static uint32_t
entry(table* t, uint32_t i, uint32_t field) {
  return wuffs_mp4__box_table__u32_at(&t->reader, t->src, i, field);
}

typedef struct {
  table t;
  uint32_t next, remaining, value;
} run;

// Entries of no samples describe none, as in FFmpeg's mov_merge_tts_data.
static bool
read_run(run* r) {
  while (!r->remaining) {
    if (r->next == r->t.count) {
      return false;
    }
    r->remaining = entry(&r->t, r->next, 0);
    r->value = entry(&r->t, r->next, 1);
    r->next++;
  }
  r->remaining--;
  return true;
}

// The samples a time-to-sample table describes.
static uint64_t
run_total(table* t) {
  wuffs_mp4__box_table__sum_counts(&t->reader, t->src);
  return wuffs_mp4__box_table__total(&t->reader);
}

// Whether a span lies inside the payload of an mdat. The mdats are in file
// order and do not overlap.
static bool
inside_mdat(const movie* m, uint64_t start, uint32_t size) {
  size_t low = 0, high = m->num_mdats;
  while (low < high) {
    size_t middle = low + (high - low) / 2;
    if (m->mdats[middle].end < start) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  for (; low < m->num_mdats && m->mdats[low].start <= start; low++) {
    if (size <= m->mdats[low].end - start) {
      return true;
    }
  }
  return false;
}

struct mp4_cursor {
  const movie* m;
  const track* t;
  size_t slot;
  run decode, compose;
  table chunks, mapping, sync, partial;
  wuffs_mp4__sample_sizes sizes;
  wuffs_base__slice_u8 size_table;
  uint32_t count;
  // FFmpeg's mov_merge_tts_data gives every sample of the sample size table
  // one decode and one composition entry: table entries beyond the sample
  // count are ignored and missing ones are zero. A sample past both tables
  // takes the duration of the last merged entry (mov_build_index).
  uint64_t stts_total, ctts_total, tts_count;
  uint32_t last_duration;
  uint32_t sample_no, map_no, sync_no, partial_no, per_chunk, description;
  uint32_t chunk, chunk_remaining;
  uint32_t pcm_bytes;  // A fixed-width, one-tick PCM table read by chunks.
  int64_t dts;
  uint64_t position;
  uint32_t emitted;
  bool table_done;
  // The fragment runs.
  wuffs_mp4__run_reader reader;
  wuffs_base__slice_u8 run_src;
  size_t run_no;
  uint32_t run_left, run_description;
  int64_t run_previous, last_dts;
  bool failed;
  // A video track with several edits: the samples FFmpeg's mov_fix_index
  // keeps, read ahead (edited_samples).
  mp4_sample* edited;
  size_t edited_count, edited_next;
};

static bool
cursor_init(mp4_cursor* c) {
  const movie* m = c->m;
  const track* t = c->t;
  if (!read_table(m, t->stts, 8, false, &c->decode.t) ||
      (t->ctts.start && !read_table(m, t->ctts, 8, true, &c->compose.t)) ||
      !read_table(m, t->stsc, 12, false, &c->mapping) ||
      !read_table(m, t->offsets, t->offset_width, false, &c->chunks) ||
      (t->stss.start && !read_table(m, t->stss, 4, false, &c->sync)) ||
      (t->stps.start && !read_table(m, t->stps, 4, false, &c->partial))) {
    return false;
  }
  // Sample sizes are read by the Wuffs reader of stsz and stz2 tables.
  c->size_table = payload_slice(m->data, t->stsz);
  if (wuffs_mp4__sample_sizes__initialize(&c->sizes, sizeof(c->sizes), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__sample_sizes__start(&c->sizes, c->size_table, t->compact_sizes).repr ||
      wuffs_mp4__run_reader__initialize(&c->reader, sizeof(c->reader), WUFFS_VERSION, 0).repr) {
    return false;
  }
  c->count = wuffs_mp4__sample_sizes__count(&c->sizes);
  c->stts_total = run_total(&c->decode.t);
  c->ctts_total = t->ctts.start ? run_total(&c->compose.t) : 0;
#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
  if (iso_av2(t)) {
    if (c->stts_total != c->count || (t->ctts.start && c->ctts_total != c->count)) return false;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < c->sync.count; ++i) {
      uint32_t sample = entry(&c->sync, i, 0);
      if (sample <= previous || sample > c->count) return false;
      previous = sample;
    }
    // A QuickTime partial sync sample does not make an AV2 closed key.
    c->partial.count = 0;
  }
#endif
  uint64_t stts_used = c->stts_total < c->count ? c->stts_total : c->count;
  uint64_t ctts_used = c->ctts_total < c->count ? c->ctts_total : c->count;
  c->tts_count = stts_used > ctts_used ? stts_used : ctts_used;
  c->last_dts = INT64_MIN;
  // ADPCM in chunk mode counts a sample a tick, up to about two a byte.
  bool adpcm = t->sound.format >= MP4_SOUND_ADPCM_MS && t->sound.format <= MP4_SOUND_ADPCM_IMA_QT;
  return c->count <= m->file_size || (adpcm && c->count / 4 <= m->file_size);
}

static bool
cursor_chunk(mp4_cursor* c) {
  if (c->map_no < c->mapping.count) {
    uint32_t first = entry(&c->mapping, c->map_no, 0);
    if (first < c->chunk + 1) {
      return false;
    }
    if (first == c->chunk + 1) {
      c->per_chunk = entry(&c->mapping, c->map_no, 1);
      c->description = entry(&c->mapping, c->map_no, 2);
      if (!c->per_chunk) {
        return false;
      }
      c->map_no++;
    }
  }
  if (!c->per_chunk || c->per_chunk > c->count - c->sample_no) {
    return false;
  }
  c->position = c->t->offset_width == 8
                    ? wuffs_mp4__box_table__u64_at(&c->chunks.reader, c->chunks.src, c->chunk)
                    : entry(&c->chunks, c->chunk, 0);
  c->chunk_remaining = c->per_chunk;
  c->chunk++;
  return true;
}

// A 48 kHz PCM hour can describe 172,800,000 samples in one stts
// entry. If every sample is exactly one PCM frame and one tick we can
// validate an entire chunk at once. No timing, sync or description
// boundary may be lost by doing so.
static bool
pcm_chunks(mp4_cursor* c) {
  const track* t = c->t;
  uint32_t format = t->sound.format;
  if ((format < MP4_SOUND_PCM_U8 || format > MP4_SOUND_PCM_S32BE) &&
      (format < MP4_SOUND_PCM_F32LE || format > MP4_SOUND_PCM_S64BE)) return false;
  uint32_t bytes = wuffs_mp4__sample_sizes__fixed(&c->sizes);
  uint32_t frame = t->sound.frame_bytes;
  // QuickTime can use a nominal size of one for PCM. In chunk mode
  // the sound entry supplies the actual frame width. Preserve the
  // nominal size for cursor callers while checking the actual extent.
  if (!frame || (bytes != 1 && bytes != frame) || t->handler != TAG('s','o','u','n') ||
      c->m->cut || c->m->fragmented || t->ctts.start || t->stss.start || t->stps.start ||
      c->decode.t.count != 1 || c->stts_total != c->count || entry(&c->decode.t, 0, 1) != 1)
    return false;
  // The byte length of each returned unit must fit mp4_sample.size.
  if (c->count > UINT32_MAX / frame) {
    for (uint32_t i = 0; i < c->mapping.count; ++i) {
      if (entry(&c->mapping, i, 1) > UINT32_MAX / frame) return false;
    }
  }
  c->pcm_bytes = bytes;
  return true;
}

// The next sample of the sample table. *keep is false for the sample of a
// description whose samples FFmpeg skips.
static int
table_next(mp4_cursor* c, mp4_sample* sample, bool* keep) {
  if (!c->chunk_remaining) {
    if (c->chunk == c->chunks.count) {
      return c->sample_no == c->count && c->map_no == c->mapping.count ? 0 : -1;
    }
    if (!cursor_chunk(c)) {
      return -1;
    }
  }

  if (c->pcm_bytes) {
    uint32_t n = c->chunk_remaining;
    uint32_t bytes = n * c->pcm_bytes;
    if (!inside_mdat(c->m, c->position, n * c->t->sound.frame_bytes)) return -1;
    *keep = c->t->selected < 0 || c->description == (uint32_t)c->t->selected + 1;
    *sample = (mp4_sample){.offset = c->position, .size = bytes, .ordinal = c->emitted,
        .dts = c->dts, .pts = c->dts, .duration = n, .description = c->description,
        .chunk = c->chunk - 1, .chunk_unit = true, .sync = true};
    c->sample_no += n;
    c->chunk_remaining = 0;
    c->dts += n;
    return 1;
  }
  uint32_t size = wuffs_mp4__sample_sizes__size(&c->sizes, c->size_table, c->sample_no);
  // FFmpeg reads ADPCM in chunk mode (a sample a tick of one byte) as frames
  // of the description's size from each chunk's offset (mov_build_index), so
  // its notional samples need not lie in the media data; reads check theirs.
  bool notional = c->t->sound.format >= MP4_SOUND_ADPCM_MS &&
                  c->t->sound.format <= MP4_SOUND_ADPCM_IMA_QT;
  if (!notional && !inside_mdat(c->m, c->position, size)) {
    // In a cut file the sample table ends with the first sample whose data
    // is not all in the file. FFmpeg also reads the partial sample, short.
    if (c->m->cut && (size > c->m->file_size || c->position > c->m->file_size - size)) {
      return 0;
    }
    return -1;
  }
  uint32_t duration = 0;
  if (c->sample_no < c->stts_total) {
    if (!read_run(&c->decode)) {
      return -1;
    }
    duration = c->decode.value;
  } else if (c->sample_no >= c->tts_count && c->tts_count == c->stts_total) {
    duration = c->decode.value;
  }
  int64_t composition = 0;
  if (c->t->ctts.start && c->sample_no < c->ctts_total) {
    if (!read_run(&c->compose)) {
      return -1;
    }
    // Signed in either version, as FFmpeg and QuickTime read it.
    composition = signed32(c->compose.value);
#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
    if (iso_av2(c->t) && !wuffs_mp4__box_table__version(&c->compose.t.reader))
      composition = c->compose.value;
#endif
  }
  // As FFmpeg's mov_build_index: without stss every sample is a sync
  // sample. Entries match in order, and one out of order or repeated stops
  // the matching. Tables whose first entries are 0 count from 0. With an
  // empty stss and no stps, every audio sample and the first video sample
  // are sync samples. QuickTime's partial sync samples (stps) also count.
  bool sync = false;
  uint32_t key = c->sample_no + ((c->sync.count && entry(&c->sync, 0, 0) > 0) ||
                                  (c->partial.count && entry(&c->partial, 0, 0) > 0));
  if (!c->t->stss.start || (c->sync.count && key == entry(&c->sync, c->sync_no, 0))) {
    sync = true;
    if (c->sync_no + 1 < c->sync.count) {
      c->sync_no++;
    }
  } else if (c->partial.count && key == entry(&c->partial, c->partial_no, 0)) {
    sync = true;
    if (c->partial_no + 1 < c->partial.count) {
      c->partial_no++;
    }
  } else if (c->t->stss.start && !c->sync.count && !c->partial.count &&
             (c->t->handler == TAG('s','o','u','n') || !c->sample_no)) {
    sync = true;
#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
    if (iso_av2(c->t)) sync = false;
#endif
  }
  if (c->dts > INT64_MAX - duration ||
      (composition > 0 && c->dts > INT64_MAX - composition) ||
      (composition < 0 && c->dts < INT64_MIN - composition)) {
    return -1;
  }
  *keep = c->t->selected < 0 || c->description == (uint32_t)c->t->selected + 1;
  *sample = (mp4_sample){
      .offset = c->position,
      .size = size,
      .ordinal = c->emitted,
      .dts = c->dts,
      .pts = c->dts + composition,
      .duration = duration,
      .sync = sync,
      .description = c->description,
      .chunk = c->chunk - 1,
  };
  c->sample_no++;
  c->chunk_remaining--;
  c->position += size;
  c->dts += duration;
  return 1;
}

// The next sample of the track's fragment runs, read with the Wuffs run
// reader. As FFmpeg, mark the samples whose decode time does not pass the
// last one before their run for discarding.
static int
run_next(mp4_cursor* c, mp4_sample* sample) {
  const movie* m = c->m;
  while (!c->run_left) {
    while (c->run_no < m->num_runs && m->runs[c->run_no].slot != c->slot) {
      c->run_no++;
    }
    if (c->run_no == m->num_runs) {
      return 0;
    }
    const frag_run* r = &m->runs[c->run_no++];
    c->run_src = payload_slice(m->run_bytes, (span){r->start, r->end});
    if (wuffs_mp4__run_reader__start(&c->reader, c->run_src, r->duration, r->size,
                                     r->flags).repr) {
      return -1;
    }
    c->run_left = r->count;
    c->position = r->data;
    c->dts = r->dts;
    c->run_description = r->description;
    c->run_previous = c->last_dts;
  }
  if (wuffs_mp4__run_reader__next(&c->reader, c->run_src).repr) {
    return -1;
  }
  uint32_t size = wuffs_mp4__run_reader__size(&c->reader);
  uint32_t duration = wuffs_mp4__run_reader__duration(&c->reader);
  int64_t composition = wuffs_mp4__run_reader__composition_offset(&c->reader);
#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
  if (iso_av2(c->t))
    composition = wuffs_mp4__run_reader__iso_composition_offset(&c->reader, c->run_src);
#endif
  if (!size || !inside_mdat(m, c->position, size) || c->dts > INT64_MAX - duration ||
      (composition > 0 && c->dts > INT64_MAX - composition) ||
      (composition < 0 && c->dts < INT64_MIN - composition)) {
    return -1;
  }
  *sample = (mp4_sample){
      .offset = c->position,
      .size = size,
      .ordinal = c->emitted,
      .dts = c->dts,
      .pts = c->dts + composition,
      .duration = duration,
      .sync = wuffs_mp4__run_reader__sync(&c->reader) != 0,
      .description = c->run_description,
      .discard = c->run_previous != INT64_MIN && c->run_previous >= c->dts,
      .chunk = UINT32_MAX,
  };
#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
  if (iso_av2(c->t))
    sample->sync = !(wuffs_mp4__run_reader__flags(&c->reader) & 0x10000);
#endif
  c->run_left--;
  c->position += size;
  c->dts += duration;
  return 1;
}

static int
cursor_next(mp4_cursor* c, mp4_sample* sample) {
  while (!c->table_done) {
    bool keep = false;
    int result = table_next(c, sample, &keep);
    if (result < 0) {
      return -1;
    }
    if (!result) {
      c->table_done = true;
    } else if (keep) {
      c->emitted++;
      c->last_dts = sample->dts;
      return 1;
    }
  }
  int result = run_next(c, sample);
  if (result > 0) {
    c->emitted++;
    c->last_dts = sample->dts;
  }
  return result;
}

// Read the top-level boxes: the movie, its media data, and the movie
// fragments after the movie. FFmpeg reads no fragment before the movie, as
// its track extends are then unknown. Other boxes, such as styp, sidx, mfra
// and free, do not change which samples are presented and are skipped.
static bool item_movie(movie* m, FILE* f, file_span meta);

static bool
load_metadata(movie* m, FILE* f) {
  file_span moov = {0}, meta = {0};
  uint64_t offset = 0;
  while (offset < m->file_size) {
    if (!opening_live(m)) return false;
    uint8_t bytes[32];
    uint64_t remaining = m->file_size - offset;
    size_t count = remaining < sizeof(bytes) ? (size_t)remaining : sizeof(bytes);
    MS_TRACE(ISO_BOX_READ, offset, count, m->file_size, 0);
    if (file_seek(f, (int64_t)offset, SEEK_SET) ||
        fread(bytes, 1, count, f) != count) {
      return false;
    }
    wuffs_base__io_buffer io = wuffs_base__ptr_u8__reader(bytes, count, true);
    io.meta.pos = offset;
    wuffs_base__status status = wuffs_mp4__decoder__read_header(
        &m->decoder, &io, m->file_size, true);
    if (!wuffs_base__status__is_ok(&status)) {
      // Like FFmpeg, ignore unreadable bytes after the movie and its media
      // data, such as a stray tail or a box that overruns the file. The error
      // disabled the decoder, which then reads the movie's boxes afresh.
      // After a complete movie, media data that overruns the file is a cut
      // file, which FFmpeg plays until its data ends: so does the index
      // (see table_next).
      const char* error = status.repr;
      if (moov.start) {
        status = wuffs_mp4__decoder__initialize(
            &m->decoder, sizeof(m->decoder), WUFFS_VERSION, 0);
        if (!wuffs_base__status__is_ok(&status)) {
          return false;
        }
        // The media data of a cut fragmented file runs to its end. Read
        // the header again without the file's bound to keep what remains.
        io = wuffs_base__ptr_u8__reader(bytes, count, true);
        io.meta.pos = offset;
        status = wuffs_mp4__decoder__read_header(&m->decoder, &io, UINT64_MAX, true);
        if (wuffs_base__status__is_ok(&status) && (m->fragmented_hint || !m->num_mdats) &&
            wuffs_mp4__decoder__box_type(&m->decoder) == TAG('m','d','a','t') &&
            wuffs_mp4__decoder__payload_offset(&m->decoder) <= m->file_size &&
            reserve((void**)&m->mdats, &m->mdats_capacity, m->num_mdats,
                    sizeof(*m->mdats))) {
          m->mdats[m->num_mdats++] =
              (file_span){wuffs_mp4__decoder__payload_offset(&m->decoder), m->file_size};
          m->cut = true;
        }
        status = wuffs_mp4__decoder__initialize(
            &m->decoder, sizeof(m->decoder), WUFFS_VERSION, 0);
        if (!wuffs_base__status__is_ok(&status)) {
          return false;
        }
        if (m->num_mdats) {
          break;
        }
      }
      fprintf(stderr, "box at %" PRIu64 ": %s\n", offset, error);
      return false;
    }
    file_span payload = {wuffs_mp4__decoder__payload_offset(&m->decoder),
                         wuffs_mp4__decoder__box_end(&m->decoder)};
    MS_TRACE(ISO_BOX, wuffs_mp4__decoder__box_type(&m->decoder), offset, payload.start, payload.end);
    switch (wuffs_mp4__decoder__box_type(&m->decoder)) {
      case TAG('f','t','y','p'):
        if (m->file_type.start) m->duplicate_file_type = true;
        m->file_type = payload;
        break;
      case TAG('m','o','o','v'):
        if (moov.start) {
          return false;
        }
        moov = payload;
        break;
      case TAG('m','d','a','t'):
        if (!reserve((void**)&m->mdats, &m->mdats_capacity, m->num_mdats,
                     sizeof(*m->mdats))) {
          return false;
        }
        m->mdats[m->num_mdats++] = payload;
        break;
      case TAG('m','e','t','a'):
        if (!meta.start) {
          meta = payload;
        }
        break;
      case TAG('m','o','o','f'):
        m->fragmented_hint = true;
        if (moov.start) {
          if (!reserve((void**)&m->moofs, &m->moofs_capacity, m->num_moofs,
                       sizeof(*m->moofs))) {
            return false;
          }
          m->moofs[m->num_moofs++] = (moof_span){offset, payload};
        }
        break;
    }
    offset = payload.end;
  }

  if (!moov.start && meta.start) {
    return item_movie(m, f, meta);
  }
  uint64_t size = moov.end - moov.start;
  // Inspect the movie for explicit references even without an mdat.
  // A playable file must still have local media after parsing the tracks.
  if (!size || size > 64 * 1024 * 1024 ||
      file_seek(f, (int64_t)moov.start, SEEK_SET)) {
    return false;
  }
  m->metadata_size = (size_t)size;
  m->metadata_start = moov.start;
  m->data = (uint8_t*)malloc(m->metadata_size);
  MS_TRACE(ISO_MOVIE, m->metadata_start, m->metadata_size, m->num_mdats, m->num_moofs);
  return m->data && read_data(m, m->data, m->metadata_size);
}

// ---- Still images (HEIF, ISO/IEC 23008-12)

static void
put32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

// A box built in a buffer: begin writes its header, end its size.
typedef struct {
  uint8_t* data;
  size_t size, capacity;
  bool failed;
} builder;

static void
put(builder* b, const void* bytes, size_t n) {
  if (n > SIZE_MAX - b->size) {
    b->failed = true;
  }
  while (!b->failed && b->size + n > b->capacity) {
    b->failed = !reserve((void**)&b->data, &b->capacity, b->capacity, 1);
  }
  if (b->failed) {
    return;
  }
  if (n) {
    memcpy(b->data + b->size, bytes, n);
  }
  b->size += n;
}

static void
put_u32(builder* b, uint32_t v) {
  uint8_t bytes[4];
  put32(bytes, v);
  put(b, bytes, 4);
}

static size_t
begin(builder* b, uint32_t type) {
  size_t at = b->size;
  put_u32(b, 0);
  put_u32(b, type);
  return at;
}

static void
end(builder* b, size_t at) {
  if (!b->failed) {
    put32(b->data + at, (uint32_t)(b->size - at));
  }
}

// A still AVIF image without a movie (23008-12 6, MIAF), as FFmpeg's mov.c
// reads its primary item: an av01 item (pitm, iinf) of one extent in the
// file or in idat (iloc), with the av1C, ispe, colr, irot and imir
// properties that ipma associates with it. The Wuffs item reader
// (index.wuffs) reads those payloads. The item is indexed as a video track of
// one sample at time 0, of timescale 1 and duration 1, over a movie built in
// m->data; FFmpeg's display matrix for irot and imir becomes the track
// header's matrix. Grid images and other item types are not indexed.
static bool
item_movie(movie* m, FILE* f, file_span meta) {
  uint64_t size = meta.end - meta.start;
  if (size < 4 || size > 64 * 1024 * 1024 || file_seek(f, (int64_t)meta.start, SEEK_SET)) {
    return false;
  }
  m->metadata_size = (size_t)size;
  m->metadata_start = meta.start;
  m->data = (uint8_t*)malloc(m->metadata_size);
  if (!m->data || !read_data(m, m->data, m->metadata_size)) {
    return false;
  }
  span children = {4, m->metadata_size};
  span pitm, iinf, iloc, iprp, idat, ipco = {0}, ipma = {0};
  wuffs_mp4__item_reader reader;
  if (!find_box(m, children, TAG('p','i','t','m'), &pitm) || !pitm.start ||
      !find_box(m, children, TAG('i','i','n','f'), &iinf) || !iinf.start ||
      !find_box(m, children, TAG('i','l','o','c'), &iloc) || !iloc.start ||
      !find_box(m, children, TAG('i','p','r','p'), &iprp) || !iprp.start ||
      !find_box(m, children, TAG('i','d','a','t'), &idat) ||
      !find_box(m, iprp, TAG('i','p','c','o'), &ipco) || !ipco.start ||
      !find_box(m, iprp, TAG('i','p','m','a'), &ipma) || !ipma.start ||
      wuffs_mp4__item_reader__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr) {
    return false;
  }
  uint32_t id = wuffs_mp4__item_reader__primary(&reader, payload_slice(m->data, pitm));
  if (wuffs_mp4__item_reader__find_type(&reader, payload_slice(m->data, iinf), id).repr ||
      wuffs_mp4__item_reader__item_type(&reader) != TAG('a','v','0','1') ||
      wuffs_mp4__item_reader__locate(&reader, payload_slice(m->data, iloc), id).repr) {
    return false;
  }
  // An item in another file or at a URL, through the meta box's dref.
  if (wuffs_mp4__item_reader__data_reference(&reader)) {
    m->refusal = mp4_refusal_item_reference;
    return false;
  }
  uint64_t offset = wuffs_mp4__item_reader__offset(&reader);
  uint64_t extent = wuffs_mp4__item_reader__length(&reader);
  if (wuffs_mp4__item_reader__idat(&reader)) {
    if (!idat.start) {
      return false;
    }
    offset += meta.start + idat.start;
  }
  if (!extent || extent > UINT32_MAX || offset > m->file_size ||
      extent > m->file_size - offset) {
    return false;
  }
  // The properties, in ipco order.
  box properties[256];
  uint32_t count = 0;
  for (span list = ipco; more_boxes(list) && count < 256; count++) {
    if (!next_box(m, &list, &properties[count])) {
      return false;
    }
  }
  span av1c = {0}, colr = {0};
  uint32_t width = 0, height = 0, angle = 0;
  bool mirror = false, axis = false, rotated = false;
  for (uint32_t n = 0; n < 256; n++) {
    uint32_t k = wuffs_mp4__item_reader__association(&reader, payload_slice(m->data, ipma), id,
                                                     n, count);
    if (!k) {
      break;
    }
    const box* p = &properties[k - 1];
    wuffs_base__slice_u8 payload = payload_slice(m->data, p->payload);
    if (p->type == TAG('a','v','1','C')) {
      // An AVIF item requires one configuration. The empty av1C fallback
      // for an MP4 track with in-band headers is not an image property.
      if (av1c.start || !payload.len) return false;
      av1c = p->payload;
    } else if (p->type == TAG('c','o','l','r') && !colr.start) {
      colr = p->payload;
    } else if (p->type == TAG('i','s','p','e')) {
      uint32_t status = wuffs_mp4__item_reader__ispe(&reader, payload);
      if (status == 2 && !wuffs_mp4__item_reader__essential(&reader)) continue;
      if (status != 1 || width) return false;
      width = wuffs_mp4__item_reader__width(&reader);
      height = wuffs_mp4__item_reader__height(&reader);
    } else if (p->type == TAG('i','r','o','t')) {
      uint32_t quarter_turns = wuffs_mp4__item_reader__irot(&reader, payload);
      if (quarter_turns >= 4 || rotated) return false;
      // Apply transforms in association order. Moving an earlier reflection
      // after a rotation reverses the direction of that rotation.
      angle = mirror ? ((4 - quarter_turns) & 3) : quarter_turns;
      rotated = true;
    } else if (p->type == TAG('i','m','i','r')) {
      uint32_t mirror_axis = wuffs_mp4__item_reader__imir(&reader, payload);
      if (mirror_axis >= 2 || mirror) return false;
      mirror = true;
      axis = mirror_axis != 0;
    }
  }
  if (!av1c.start || width > 65535 || height > 65535) {
    return false;
  }
  // Quarter turns anticlockwise, then reflect the output axis.
  static const int32_t cosines[4] = {1, 0, -1, 0};
  static const int32_t sines[4] = {0, 1, 0, -1};
  int32_t c = cosines[angle], s = sines[angle];
  int32_t matrix[9] = {c * 65536, -s * 65536, 0, s * 65536, c * 65536, 0, 0, 0, 1 << 30};
  if (mirror) {
    int32_t flip[3] = {axis ? -1 : 1, axis ? 1 : -1, 1};
    for (int i = 0; i < 9; i++) {
      matrix[i] *= flip[i % 3];
    }
  }

  builder b = {0};
  static const uint8_t zeros[80] = {0};
  size_t moov = begin(&b, TAG('m','o','o','v'));
  size_t mvhd = begin(&b, TAG('m','v','h','d'));
  put(&b, zeros, 12);
  put_u32(&b, 1);  // timescale
  put_u32(&b, 1);  // duration
  put_u32(&b, 0x00010000);
  put_u32(&b, 0x01000000);
  put(&b, zeros, 8);
  for (int i = 0; i < 9; i++) {
    put_u32(&b, i == 0 || i == 4 ? 0x00010000 : i == 8 ? 0x40000000 : 0);
  }
  put(&b, zeros, 24);
  put_u32(&b, 2);
  end(&b, mvhd);
  size_t trak = begin(&b, TAG('t','r','a','k'));
  size_t tkhd = begin(&b, TAG('t','k','h','d'));
  put_u32(&b, 3);
  put(&b, zeros, 8);
  put_u32(&b, 1);  // track ID
  put_u32(&b, 0);
  put_u32(&b, 1);  // duration
  put(&b, zeros, 16);
  for (int i = 0; i < 9; i++) {
    put_u32(&b, (uint32_t)matrix[i]);
  }
  put_u32(&b, width << 16);
  put_u32(&b, height << 16);
  end(&b, tkhd);
  size_t mdia = begin(&b, TAG('m','d','i','a'));
  size_t mdhd = begin(&b, TAG('m','d','h','d'));
  put(&b, zeros, 12);
  put_u32(&b, 1);
  put_u32(&b, 1);
  put_u32(&b, 0x55C40000);
  end(&b, mdhd);
  size_t hdlr = begin(&b, TAG('h','d','l','r'));
  put(&b, zeros, 8);
  put_u32(&b, TAG('v','i','d','e'));
  put(&b, zeros, 13);
  end(&b, hdlr);
  size_t minf = begin(&b, TAG('m','i','n','f'));
  size_t vmhd = begin(&b, TAG('v','m','h','d'));
  put_u32(&b, 1);
  put(&b, zeros, 8);
  end(&b, vmhd);
  size_t dinf = begin(&b, TAG('d','i','n','f'));
  size_t dref = begin(&b, TAG('d','r','e','f'));
  put_u32(&b, 0);
  put_u32(&b, 1);
  size_t url = begin(&b, TAG('u','r','l',' '));
  put_u32(&b, 1);
  end(&b, url);
  end(&b, dref);
  end(&b, dinf);
  size_t stbl = begin(&b, TAG('s','t','b','l'));
  size_t stsd = begin(&b, TAG('s','t','s','d'));
  put_u32(&b, 0);
  put_u32(&b, 1);
  size_t entry = begin(&b, TAG('a','v','0','1'));
  uint8_t visual[78] = {0};
  visual[7] = 1;  // data reference index
  visual[24] = (uint8_t)(width >> 8);
  visual[25] = (uint8_t)width;
  visual[26] = (uint8_t)(height >> 8);
  visual[27] = (uint8_t)height;
  put32(visual + 28, 0x00480000);
  put32(visual + 32, 0x00480000);
  visual[41] = 1;  // frame count
  visual[75] = 0x18;
  visual[76] = 0xFF;
  visual[77] = 0xFF;
  put(&b, visual, sizeof visual);
  size_t config = begin(&b, TAG('a','v','1','C'));
  put(&b, m->data + av1c.start, length(av1c));
  end(&b, config);
  if (colr.start) {
    size_t colour = begin(&b, TAG('c','o','l','r'));
    put(&b, m->data + colr.start, length(colr));
    end(&b, colour);
  }
  end(&b, entry);
  end(&b, stsd);
  size_t stts = begin(&b, TAG('s','t','t','s'));
  put_u32(&b, 0);
  put_u32(&b, 1);
  put_u32(&b, 1);
  put_u32(&b, 1);
  end(&b, stts);
  size_t stsc = begin(&b, TAG('s','t','s','c'));
  put_u32(&b, 0);
  put_u32(&b, 1);
  put_u32(&b, 1);
  put_u32(&b, 1);
  put_u32(&b, 1);
  end(&b, stsc);
  size_t stsz = begin(&b, TAG('s','t','s','z'));
  put_u32(&b, 0);
  put_u32(&b, (uint32_t)extent);
  put_u32(&b, 1);
  end(&b, stsz);
  size_t co64 = begin(&b, TAG('c','o','6','4'));
  put_u32(&b, 0);
  put_u32(&b, 1);
  put_u32(&b, (uint32_t)(offset >> 32));
  put_u32(&b, (uint32_t)offset);
  end(&b, co64);
  end(&b, stbl);
  end(&b, minf);
  end(&b, mdia);
  end(&b, trak);
  end(&b, moov);
  if (b.failed) {
    free(b.data);
    return false;
  }
  m->item_config = meta.start + av1c.start;
  m->item_width = width;
  m->item_height = height;
  free(m->data);
  // The movie's payload, as load_metadata keeps moov's.
  m->metadata_size = b.size - 8;
  m->data = (uint8_t*)malloc(m->metadata_size);
  if (!m->data) {
    free(b.data);
    return false;
  }
  memcpy(m->data, b.data + 8, m->metadata_size);
  free(b.data);
  m->item = true;
  // The extent is media data, as an idat is to FFmpeg.
  if (!reserve((void**)&m->mdats, &m->mdats_capacity, m->num_mdats, sizeof(*m->mdats))) {
    return false;
  }
  m->mdats[m->num_mdats++] = (file_span){offset, offset + extent};
  return true;
}

// Read Apple's gapless tag from a udta or meta box with the Wuffs gapless
// reader (index.wuffs). A later tag of the same trak replaces what it sets.
static void
gapless_tags(const movie* m, box container, track* t) {
  wuffs_mp4__gapless reader;
  if (wuffs_mp4__gapless__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr) {
    return;
  }
  wuffs_base__slice_u8 src = payload_slice(m->data, container.payload);
  if (container.type == TAG('m','e','t','a')) {
    wuffs_mp4__gapless__meta(&reader, src);
  } else if (container.type == TAG('u','d','t','a')) {
    wuffs_mp4__gapless__udta(&reader, src);
  } else {
    return;
  }
  if (wuffs_mp4__gapless__has_priming(&reader)) {
    t->gapless_priming = wuffs_mp4__gapless__priming(&reader);
  }
  if (wuffs_mp4__gapless__has_remainder(&reader)) {
    t->gapless_remainder = wuffs_mp4__gapless__remainder(&reader);
    t->gapless_samples = (int32_t)wuffs_mp4__gapless__samples(&reader);
  }
}

// The decode time after the sample table: the sum of its durations.
static bool
table_end(const movie* m, const track* t, int64_t* end) {
  table stts;
  if (!read_table(m, t->stts, 8, false, &stts) ||
      wuffs_mp4__box_table__decode_end(&stts.reader, stts.src).repr) {
    return false;
  }
  *end = (int64_t)wuffs_mp4__box_table__total(&stts.reader);
  return true;
}

// Whether a trak references another as its auxiliary image (tref 'auxl').
static bool
auxiliary(movie* m, span trak) {
  span tref, auxl;
  return find_box(m, trak, TAG('t','r','e','f'), &tref) && tref.start &&
         find_box(m, tref, TAG('a','u','x','l'), &auxl) && auxl.start;
}

static bool
video_entry(uint32_t codec) {
  return codec == TAG('a','v','0','1') || codec == TAG('v','p','0','9') ||
         codec == TAG('a','v','c','1') || codec == TAG('a','v','c','3') ||
         codec == TAG('h','v','c','1') || codec == TAG('h','e','v','1');
}

static bool
parse_tracks(movie* m) {
  span moov = {0, m->metadata_size};
  // A QuickTime reference movie may consist of moov/rmra alone, with no
  // movie header or local media. Never interpret its descriptors.
  span rmra, mvhd, mvex;
  if (!find_box(m, moov, TAG('r','m','r','a'), &rmra)) {
    return false;
  }
  if (rmra.start) {
    m->refusal = mp4_refusal_reference_movie;
    return false;
  }
  if (!find_box(m, moov, TAG('m','v','e','x'), &mvex) ||
      !find_box(m, moov, TAG('m','v','h','d'), &mvhd) ||
      !clock_box(m, mvhd, &m->timescale, NULL)) {
    return false;
  }
  display_matrix(m, mvhd, false, m->movie_display);
  // The track extends (8.8.3) of a fragmented movie, read by the Wuffs
  // fragment header. mehd only states the fragments' duration.
  if (mvex.start) {
    m->fragmented = true;
    while (more_boxes(mvex)) {
      box b;
      if (!next_box(m, &mvex, &b)) {
        return false;
      }
      if (b.type == TAG('t','r','e','x') &&
          wuffs_mp4__fragment_header__add_trex(&m->fragment,
                                               payload_slice(m->data, b.payload)).repr) {
        return false;
      }
    }
  }

  // FFmpeg gives moov's metadata to its latest stream, which is the latest
  // trak, whatever its handler.
  track* latest = NULL;
  while (more_boxes(moov)) {
    box b;
    if (!next_box(m, &moov, &b)) {
      return false;
    }
    if (b.type == TAG('u','d','t','a') || b.type == TAG('m','e','t','a')) {
      if (latest) {
        gapless_tags(m, b, latest);
      }
      continue;
    }
    if (b.type != TAG('t','r','a','k')) {
      continue;
    }
    latest = NULL;
    uint32_t handler;
    if (!track_handler(m, b.payload, &handler)) {
      return false;
    }
    // An image sequence (HEIF 'pict', 23008-12 7) is video to FFmpeg when
    // its entry is a video codec's, which mov.c recognizes by the entry
    // type. Its auxiliary tracks (alpha or depth, tref 'auxl') are not
    // indexed, nor is a sequence that does not read as a track.
    bool picture = handler == TAG('p','i','c','t');
    if (handler != TAG('v','i','d','e') && handler != TAG('s','o','u','n') && !picture) {
      continue;
    }
    if (picture && auxiliary(m, b.payload)) {
      continue;
    }
    if (m->num_tracks == sizeof(m->tracks) / sizeof(m->tracks[0])) {
      return false;
    }
    track* t = &m->tracks[m->num_tracks];
    t->handler = handler;
    t->edit_start = -1;
    t->edits_simple = true;
    bool parsed = read_track(m, b.payload, t);
    if (picture && (!parsed || !video_entry(t->codec))) {
      // Ignore unsupported image tracks as before, but an explicit
      // external reference on a non-auxiliary track refuses the movie.
      if (m->refusal) {
        return false;
      }
      free(t->entries);
      *t = (track){0};
      continue;
    }
    if (picture) {
      t->handler = TAG('v','i','d','e');
    } else if (!parsed) {
      if (!m->opening || !m->opening->stopped) {
        fprintf(stderr, "unsupported or invalid track at %" PRIu64 "\n",
                m->metadata_start + b.payload.start);
      }
      free(t->entries);
      *t = (track){0};
      return false;
    }
    mp4_cursor c = {.m = m, .t = t};
    if (!cursor_init(&c) || !table_end(m, t, &t->table_end)) {
      return false;
    }
    t->track_end = t->table_end;
    t->fragment_end = INT64_MIN;
    for (size_t i = 0; i < m->num_tracks; i++) {
      if (m->tracks[i].id == t->id) {
        return false;
      }
    }
    MS_TRACE(ISO_TRACK, t->id, t->handler, t->codec, t->scale);
    MS_TRACE(ISO_EDIT, t->id, t->edit_start, t->edit_delay, t->edit_duration);
    m->num_tracks++;
    latest = t;
  }
  return m->num_tracks != 0;
}

// The indexed track with this ID, or NULL.
static track*
find_track(movie* m, uint32_t id) {
  for (size_t i = 0; i < m->num_tracks; i++) {
    if (m->tracks[i].id == id) {
      return &m->tracks[i];
    }
  }
  return NULL;
}

// Keep a track run's payload for the cursor.
static bool
keep_run(movie* m, const uint8_t* data, span payload, frag_run* r) {
  size_t size = length(payload);
  if (size > RUN_BYTES_LIMIT - m->run_bytes_size ||
      !reserve((void**)&m->runs, &m->runs_capacity, m->num_runs, sizeof(*m->runs))) {
    return false;
  }
  if (m->run_bytes_size + size > m->run_bytes_capacity) {
    size_t next = m->run_bytes_capacity ? m->run_bytes_capacity : 65536;
    while (next < m->run_bytes_size + size) {
      next *= 2;
    }
    uint8_t* grown = realloc(m->run_bytes, next);
    if (!grown) {
      return false;
    }
    m->run_bytes = grown;
    m->run_bytes_capacity = next;
  }
  memcpy(m->run_bytes + m->run_bytes_size, data + payload.start, size);
  r->start = m->run_bytes_size;
  r->end = m->run_bytes_size + size;
  m->run_bytes_size += size;
  m->runs[m->num_runs++] = *r;
  return true;
}

// Read a track run (8.8.8) with the Wuffs run reader and index it. A run
// without a data offset starts at the base data offset when it is the
// first of its track fragment, else right after the previous run's data
// (8.8.8.3). The decode time continues from the track's previous run or
// from the tfdt. Like FFmpeg, reject a sample of size 0. A run of a track
// that is not indexed is still read, as its end is the base data offset of
// a later track fragment without one. Samples whose data would pass the
// end of a cut file are dropped, where FFmpeg stops reading.
static bool
read_trun(movie* m, const uint8_t* data, span payload, track* t, uint64_t* next_data) {
  wuffs_mp4__run_reader reader;
  wuffs_base__slice_u8 src = payload_slice(data, payload);
  wuffs_mp4__fragment_header* h = &m->fragment;
  if (wuffs_mp4__run_reader__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__run_reader__start(&reader, src,
                                   wuffs_mp4__fragment_header__default_duration(h),
                                   wuffs_mp4__fragment_header__default_size(h),
                                   wuffs_mp4__fragment_header__default_flags(h)).repr) {
    return false;
  }
  uint32_t count = wuffs_mp4__run_reader__sample_count(&reader);
#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
  if (iso_av2(t) && !wuffs_mp4__run_reader__iso_layout(&reader, src)) return false;
#endif
  uint64_t position = *next_data;
  if (wuffs_mp4__run_reader__has_data_offset(&reader)) {
    // As FFmpeg, add the signed offset in unsigned arithmetic. A sample
    // outside the media data is then refused by the cursor.
    position = wuffs_mp4__fragment_header__base_data_offset(h) +
               (uint64_t)wuffs_mp4__run_reader__data_offset(&reader);
  }
  frag_run r = {
      .data = position,
      .dts = t ? t->track_end : 0,
      .count = count,
      .duration = wuffs_mp4__fragment_header__default_duration(h),
      .size = wuffs_mp4__fragment_header__default_size(h),
      .flags = wuffs_mp4__fragment_header__default_flags(h),
      .description = wuffs_mp4__fragment_header__description_index(h),
      .slot = t ? (size_t)(t - m->tracks) : 0,
  };
  int64_t dts = r.dts, end = t ? t->fragment_end : 0;
  uint32_t kept = count;
  for (uint32_t i = 0; i < count; i++) {
    if (!(i % 1024) && !opening_live(m)) return false;
    if (wuffs_mp4__run_reader__next(&reader, src).repr) {
      return false;
    }
    uint32_t size = wuffs_mp4__run_reader__size(&reader);
    uint32_t duration = wuffs_mp4__run_reader__duration(&reader);
    int64_t composition = wuffs_mp4__run_reader__composition_offset(&reader);
#if defined(MP4_INDEX_AV2) && defined(MP4_INDEX_ISO_TIMING)
    if (iso_av2(t)) composition = wuffs_mp4__run_reader__iso_composition_offset(&reader, src);
#endif
    if (!size || position > UINT64_MAX - size || dts > INT64_MAX - duration) {
      return false;
    }
    if (kept < count || position + size > m->file_size) {
      kept = kept < count ? kept : i;
      position += size;
      continue;
    }
    position += size;
    if (t) {
      if ((composition > 0 && dts > INT64_MAX - composition) ||
          (composition < 0 && dts < INT64_MIN - composition)) {
        return false;
      }
      int64_t pts = dts + composition;
      if (pts > INT64_MAX - duration) return false;
      if (pts + duration > end) {
        end = pts + duration;
      }
    }
    dts += duration;
  }
  *next_data = position;
  if (!t) {
    return true;
  }
  t->track_end = dts;
  t->fragment_end = end;
  t->fragment_samples += kept;
  if (t->fragment_samples > m->file_size || t->fragment_samples > UINT32_MAX) {
    return false;
  }
  r.count = kept;
  return !kept || keep_run(m, data, payload, &r);
}

// Read a track fragment (8.8.6): its header, read against the track
// extends by the Wuffs fragment header, its decode time and its runs. As
// FFmpeg, ignore a fragment of a track without track extends, but refuse
// one with a run, which FFmpeg would credit to another track; and skip the
// decode time and runs of a sample description whose samples FFmpeg skips.
static bool
read_traf(movie* m, const uint8_t* data, const moof_span* moof, span traf,
          uint64_t* implicit) {
  wuffs_mp4__fragment_header* h = &m->fragment;
  bool seen = false, known = false, skip = false;
  track* t = NULL;
  uint64_t next_data = 0;
  while (more_boxes(traf)) {
    box b;
    if (!next_box_in(m, data, moof->payload.start, &traf, &b)) {
      return false;
    }
    wuffs_base__slice_u8 src = payload_slice(data, b.payload);
    if (b.type == TAG('t','f','h','d')) {
      if (seen) {
        return false;
      }
      seen = true;
      const char* status = wuffs_mp4__fragment_header__tfhd(h, src, moof->offset, *implicit).repr;
      if (status == wuffs_mp4__error__unknown_fragment_track) {
        continue;
      }
      if (status) {
        return false;
      }
      known = true;
      m->found_tfhd = true;
      next_data = wuffs_mp4__fragment_header__base_data_offset(h);
      t = find_track(m, wuffs_mp4__fragment_header__track_id(h));
      uint32_t description = wuffs_mp4__fragment_header__description_index(h);
      if (t) {
        skip = t->selected >= 0 && description != (uint32_t)t->selected + 1;
        if (!skip && (!description || description > t->num_entries)) {
          return false;
        }
      }
    } else if (b.type == TAG('t','f','d','t')) {
      if (!seen) {
        return false;
      }
      if (!known || !t || skip) {
        continue;
      }
      if (wuffs_mp4__fragment_header__tfdt(h, src).repr ||
          wuffs_mp4__fragment_header__decode_time(h) > INT64_MAX) {
        return false;
      }
      t->track_end = (int64_t)wuffs_mp4__fragment_header__decode_time(h);
    } else if (b.type == TAG('t','r','u','n')) {
      if (!known) {
        return false;
      }
      if (skip) {
        continue;
      }
      if (!read_trun(m, data, b.payload, t, &next_data)) {
        return false;
      }
      *implicit = next_data;
    }
  }
  return true;
}

// Read every movie fragment after the movie, one moof at a time.
static bool
read_fragments(movie* m) {
  if (!m->fragmented) {
    return true;
  }
  uint8_t* buffer = NULL;
  bool ok = true;
  for (size_t i = 0; ok && i < m->num_moofs; i++) {
    const moof_span* moof = &m->moofs[i];
    uint64_t size = moof->payload.end - moof->payload.start;
    if (size > MOOF_LIMIT) {
      ok = false;
      break;
    }
    uint8_t* grown = realloc(buffer, size ? (size_t)size : 1);
    if (!grown) {
      ok = false;
      break;
    }
    buffer = grown;
    if (!mp4_index_read(m, moof->payload.start, buffer, (size_t)size)) {
      ok = false;
      break;
    }
    // The base data offset of the first track fragment without one.
    uint64_t implicit = moof->offset;
    m->found_tfhd = false;
    span children = {0, (size_t)size};
    while (ok && more_boxes(children)) {
      box b;
      ok = next_box_in(m, buffer, moof->payload.start, &children, &b) &&
           (b.type != TAG('t','r','a','f') ||
            read_traf(m, buffer, moof, b.payload, &implicit));
    }
  }
  free(buffer);
  if (!ok) {
    if (!m->opening || !m->opening->stopped) fprintf(stderr, "invalid movie fragment\n");
    return false;
  }
  // An edit of zero length lasts to the end of the media: report the
  // length that reaches the last presentation end, rounded up.
  for (size_t i = 0; i < m->num_tracks; i++) {
    track* t = &m->tracks[i];
    if (!t->edit_to_end) {
      continue;
    }
    int64_t end = t->fragment_end;
    if (t->table_end > end) {
      end = t->table_end;
    }
    uint64_t ticks = end > t->edit_start ? (uint64_t)(end - t->edit_start) : 0;
    uint64_t seconds = ticks / t->scale, rest = ticks % t->scale;
    uint64_t part = (rest * m->timescale + t->scale - 1) / t->scale;
    if (seconds > (UINT64_MAX - part) / m->timescale) {
      return false;
    }
    t->edit_duration = seconds * m->timescale + part;
  }
  return true;
}

mp4_index*
mp4_index_open(FILE* f) {
  return mp4_index_open_checked(f, NULL);
}

mp4_index*
mp4_index_open_checked(FILE* f, const char** refusal) {
  return mp4_index_open_live(f, refusal, NULL, NULL, NULL);
}

mp4_index*
mp4_index_open_live(FILE* f, const char** refusal, bool (*live)(void*), void* context,
                    bool* stopped) {
  struct open_progress progress = {.live = live, .context = context};
  if (stopped) *stopped = false;
  int64_t size = 0;
  if (refusal) {
    *refusal = NULL;
  }
  if (!f || file_seek(f, 0, SEEK_END) || (size = file_tell(f)) <= 0) {
    return NULL;
  }
  MS_TRACE(ISO_BEGIN, size, live != NULL, 0, 0);
  movie* m = calloc(1, sizeof(*m));
  if (!m) {
    return NULL;
  }
  m->opening = live ? &progress : NULL;
  m->file = f;
  m->file_size = (uint64_t)size;
  wuffs_base__status status = wuffs_mp4__decoder__initialize(
      &m->decoder, sizeof(m->decoder), WUFFS_VERSION, 0);
  if (!wuffs_base__status__is_ok(&status) ||
      wuffs_mp4__fragment_header__initialize(&m->fragment, sizeof(m->fragment),
                                             WUFFS_VERSION, 0).repr ||
      !load_metadata(m, f) || !opening_live(m) || !parse_tracks(m) || !m->num_mdats ||
      !read_fragments(m) || !opening_live(m)) {
    if (stopped) *stopped = progress.stopped;
    if (refusal && !progress.stopped) {
      *refusal = m->refusal;
    }
    MS_TRACE(ISO_FAILED, progress.stopped, m->num_tracks, m->num_mdats, m->num_moofs);
    mp4_index_free(m);
    return NULL;
  }
  MS_TRACE(ISO_READY, m->num_tracks, m->timescale, m->num_runs, m->cut);
  m->opening = NULL;
  // The fragments' payloads are kept in run_bytes.
  free(m->moofs);
  m->moofs = NULL;
  m->num_moofs = m->moofs_capacity = 0;
  return m;
}

void
mp4_index_free(mp4_index* index) {
  if (index) {
    for (size_t i = 0; i < sizeof(index->tracks) / sizeof(index->tracks[0]); i++) {
      free(index->tracks[i].entries);
    }
    free(index->data);
    free(index->mdats);
    free(index->moofs);
    free(index->run_bytes);
    free(index->runs);
    free(index);
  }
}

uint32_t
mp4_index_timescale(const mp4_index* index) {
  return index->timescale;
}

bool
mp4_index_file_type(const mp4_index* index, uint64_t* offset, uint64_t* size) {
  if (!index || !offset || !size || !index->file_type.start || index->duplicate_file_type) {
    return false;
  }
  *offset = index->file_type.start;
  *size = index->file_type.end - *offset;
  return true;
}

size_t
mp4_index_track_count(const mp4_index* index) {
  return index->num_tracks;
}

static bool edited_track(const mp4_index* m, const track* t);

bool
mp4_index_track(const mp4_index* index, size_t i, mp4_track_info* info) {
  if (i >= index->num_tracks || !info) {
    return false;
  }
  const track* t = &index->tracks[i];
  size_t config_size = length(t->config);
  *info = (mp4_track_info){
      .id = t->id,
      .codec = t->codec,
      .timescale = t->scale,
      .config_offset = config_size || (t->config.start && (t->codec == TAG('a','v','0','1') ||
                                                            t->codec == TAG('h','e','v','1')))
                           ? (index->item ? index->item_config
                                          : index->metadata_start + t->config.start)
                           : 0,
      .config_size = config_size,
      .item_width = index->item_width,
      .item_height = index->item_height,
      .width = t->width,
      .height = t->height,
      .sar_num = t->sar_num,
      .sar_den = t->sar_den,
      .object_type = t->object_type,
      // A track with several edits is timed by its cursor (edited_samples).
      .edit_start = edited_track(index, t) ? -1 : t->edit_start,
      .edit_duration = edited_track(index, t) ? 0 : t->edit_duration,
      .edit_delay = edited_track(index, t) ? 0 : t->edit_delay,
      // With movie fragments, mdhd times only the sample table. Like
      // FFmpeg, which then trims no final audio frame, report none. FFmpeg
      // decides by the last fragment it read.
      .media_duration = index->found_tfhd ? 0 : t->duration,
      .handler = t->handler,
      .colour = t->colour,
      .full_range = t->full_range,
      .primaries = t->primaries,
      .transfer = t->transfer,
      .matrix = t->matrix,
      .hdr = t->hdr,
      .gapless_priming = t->gapless_priming,
      .gapless_remainder = t->gapless_remainder,
      .gapless_samples = t->gapless_samples,
      .edit_count = t->edit_count,
      .edits_simple = t->edits_simple,
      .fragmented = index->fragmented,
      .descriptions = t->num_entries,
      .roll_distance = t->roll,
  };

  memcpy(info->display, t->display, sizeof(info->display));
  memcpy(info->name, t->name, sizeof info->name);
  memcpy(info->language, t->language, sizeof info->language);
  return true;
}

bool
mp4_index_sound(const mp4_index* index, size_t i, mp4_sound* sound) {
  if (!index || i >= index->num_tracks || !sound) {
    return false;
  }
  *sound = index->tracks[i].sound;
  return true;
}

bool
mp4_index_edit(const mp4_index* index, size_t i, size_t number, mp4_edit* edit) {
  if (!index || i >= index->num_tracks || !edit) {
    return false;
  }
  const track* t = &index->tracks[i];
  if (number >= t->edit_count) {
    return false;
  }
  // The list was read whole by the Wuffs edit reader when the track was.
  wuffs_mp4__edit_reader reader;
  wuffs_base__slice_u8 src = payload_slice(index->data, t->elst);
  if (wuffs_mp4__edit_reader__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__edit_reader__start(&reader, src).repr) {
    return false;
  }
  for (size_t n = 0; n <= number; n++) {
    if (wuffs_mp4__edit_reader__next(&reader, src).repr) {
      return false;
    }
  }
  *edit = (mp4_edit){
      .media_time = wuffs_mp4__edit_reader__media_time(&reader),
      .duration = wuffs_mp4__edit_reader__segment_duration(&reader),
      .rate = wuffs_mp4__edit_reader__media_rate(&reader),
  };
  if (t->edit_to_end && edit->media_time >= 0 && !edit->duration) {
    edit->duration = t->edit_duration;
  }
  return true;
}

bool
mp4_index_description(const mp4_index* index, size_t i, uint32_t number,
                      mp4_description* description) {
  if (!index || i >= index->num_tracks || !description) {
    return false;
  }
  const track* t = &index->tracks[i];
  if (!number || number > t->num_entries) {
    return false;
  }
  const entry_info* e = &t->entries[number - 1];
  size_t size = length(e->config);
  *description = (mp4_description){
      .codec = e->type,
      .config_offset = size || (e->config.start && (e->type == TAG('a','v','0','1') ||
                                                   e->type == TAG('h','e','v','1')))
                           ? (index->item ? index->item_config
                                          : index->metadata_start + e->config.start)
                           : 0,
      .config_size = size,
  };
  return true;
}

#if defined(MP4_INDEX_AV2)
bool
mp4_index_av2_spacing(const mp4_index* index, size_t i, uint32_t number,
                      uint32_t* horizontal, uint32_t* vertical) {
  if (!index || !horizontal || !vertical || i >= index->num_tracks ||
      !number || number > index->tracks[i].num_entries) return false;
  const entry_info* e = &index->tracks[i].entries[number - 1];
  if (!av2_entry_type(e->type) || !e->sar_num || !e->sar_den) return false;
  *horizontal = e->sar_num;
  *vertical = e->sar_den;
  return true;
}

// The AV2 binding allows additional boxes on either side of av2C/au2C.
// Retain the individual description, even after the cursor selects a
// different one. A local box reader makes inspection cursor-independent.
bool
mp4_index_av2_boxes(const mp4_index* index, size_t i, uint32_t number,
                    bool (*visit)(void*, uint32_t, const uint8_t*, size_t), void* context) {
  if (!index || !visit || i >= index->num_tracks || !number ||
      number > index->tracks[i].num_entries) return false;
  const entry_info* e = &index->tracks[i].entries[number - 1];
  if (!av2_entry_type(e->type) || !length(e->config)) return false;
  span children = e->av2_children;
  if (!length(children) || children.end > index->metadata_size) return false;
  wuffs_mp4__decoder reader;
  if (wuffs_mp4__decoder__initialize(&reader, sizeof reader, WUFFS_VERSION, 0).repr) return false;
  while (length(children)) {
    wuffs_base__io_buffer io = wuffs_base__ptr_u8__reader(
        index->data + children.start, length(children), true);
    io.meta.pos = children.start;
    if (wuffs_mp4__decoder__read_header(&reader, &io, children.end, false).repr) return false;
    uint64_t start = wuffs_mp4__decoder__payload_offset(&reader);
    uint64_t end = wuffs_mp4__decoder__box_end(&reader);
    if (start <= children.start || end < start || end > children.end ||
        !visit(context, wuffs_mp4__decoder__box_type(&reader),
               index->data + (size_t)start, (size_t)(end - start))) return false;
    children.start = (size_t)end;
  }
  return true;
}
#endif

// ---- Several edits
//
// FFmpeg presents a video track with several edits, or an edit at another
// rate, through mov_fix_index: for each non-empty edit it keeps the samples
// from the keyframe before the edit's media time, marks those presented
// outside the edit discard, and times the rest one after the other from the
// edit's place in the movie, then moves every time back so the first
// presented picture starts at 0 (or after the leading empty edits). The
// cursor of such a track yields those samples, numbered in that order, with
// those times; mp4_index_track reports no edit for it. A track with one
// edit at rate 1 keeps its single-edit fields (mp4_time.h).

// A sound track is timed by its cursor in the same case, but as ISO
// 14496-12 presents its edits (edited_samples).
static bool
edited_track(const mp4_index* m, const track* t) {
  return (t->handler == TAG('v','i','d','e') || t->handler == TAG('s','o','u','n')) &&
         !t->edits_simple && t->edit_count && t->elst.start && m->timescale;
}

// The next packet of an ADPCM chunk with left samples to go, as
// mov_build_index cuts it. False where FFmpeg indexes no more.
bool
mp4_adpcm_cut(const mp4_sound* sound, uint64_t sample_size, uint64_t left,
              uint64_t* samples, uint64_t* bytes) {
  uint64_t spf = sound->frame_samples, bpf = sound->block_bytes;
  if (spf > 1 && !bpf) return false;
  if (spf >= 160) {
    // One frame a packet; a partial last frame is not indexed.
    if (left < spf) return false;
    *samples = spf;
    *bytes = bpf;
  } else if (spf > 1) {
    *samples = (1024 / spf) * spf < left ? (1024 / spf) * spf : left;
    *bytes = *samples / spf * bpf;
  } else {
    *samples = left < 1024 ? left : 1024;
    *bytes = *samples * sample_size;
  }
  return *samples > 0;
}

// Whether a PCM or ADPCM track's samples all last one tick in a sample
// table, as FFmpeg then reads sound a chunk at a time (mp4-sound.inc).
static bool
chunk_units(const mp4_cursor* c) {
  uint32_t format = c->t->sound.format;
  if ((format < MP4_SOUND_PCM_U8 || format > MP4_SOUND_PCM_S32BE) &&
      (format < MP4_SOUND_ADPCM_MS || format > MP4_SOUND_ADPCM_IMA_QT)) {
    return false;
  }
  mp4_cursor* probe = calloc(1, sizeof(*probe));
  if (!probe) return false;
  probe->m = c->m;
  probe->t = c->t;
  probe->slot = c->slot;
  bool every = cursor_init(probe);
  mp4_sample sample;
  int status = 0;
  while (every && (status = cursor_next(probe, &sample)) > 0) {
    every = sample.duration == 1 && sample.chunk != UINT32_MAX;
  }
  free(probe);
  return every && status == 0;
}

// fix_index_entry_timestamps: the last pending samples of out, discarded
// before an edit's first presented one, timed back from counter.
static void
time_back(mp4_sample* out, size_t count, size_t pending, const mp4_sample* base, size_t n,
          int64_t duration, int64_t counter) {
  for (size_t k = 0; k < pending; k++) {
    mp4_sample* before = &out[count - 1 - k];
    size_t b = before->ordinal;
    counter -= b + 1 < n ? base[b + 1].dts - base[b].dts : duration;
    before->dts = counter;
  }
}

// av_rescale: value * scale / from, rounded to nearest, halves away from 0.
static int64_t
rescale_near(uint64_t value, uint32_t scale, uint32_t from) {
  uint64_t whole = value / from, part = value % from;
  if (whole > (uint64_t)INT64_MAX / (scale ? scale : 1)) {
    return INT64_MAX;
  }
  uint64_t result = whole * scale + (part * scale + from / 2) / from;
  return result > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)result;
}

static int64_t
sat_add(int64_t a, int64_t b) {
  if (b > 0 && a > INT64_MAX - b) return INT64_MAX;
  if (b < 0 && a < INT64_MIN - b) return INT64_MIN;
  return a + b;
}

// find_prev_closest_index: the last keyframe whose decode time is at most
// target, refined, with composition offsets, back to a keyframe presented
// at most at target. -1 when there is none. FFmpeg moves its decode times
// and the target back by the same dts_shift, so raw times compare alike.
static int64_t
edit_entry(const mp4_sample* s, size_t n, int64_t target, bool offsets) {
  int64_t found = -1;
  for (size_t i = 0; i < n && s[i].dts <= target; i++) {
    if (s[i].sync) found = (int64_t)i;
  }
  if (found < 0) {
    for (size_t i = 0; i < n && s[i].dts <= target; i++) found = (int64_t)i;
    if (found < 0) return -1;
    while (found > 0 && s[found].dts == s[found - 1].dts) found--;
    return offsets ? -1 : found;
  }
  for (int64_t i = found; i > 0 && s[i].dts == s[i - 1].dts; i--) {
    if (s[i - 1].sync) found = i - 1;
  }
  if (offsets) {
    while (found >= 0 && !(s[found].pts <= target && s[found].sync)) found--;
  }
  return found;
}

// The most samples an edited track yields: edits that repeat the media
// could otherwise ask for any amount of memory.
#define EDITED_SAMPLES_MAX ((size_t)1 << 24)

static bool
push_sample(mp4_sample** out, size_t* count, size_t* limit, const mp4_sample* sample) {
  if (*count >= EDITED_SAMPLES_MAX) return false;
  if (*count == *limit) {
    mp4_sample* more = realloc(*out, *limit * 2 * sizeof(**out));
    if (!more) return false;
    *out = more;
    *limit *= 2;
  }
  (*out)[(*count)++] = *sample;
  return true;
}

static bool
edited_samples(mp4_cursor* c) {
  const movie* m = c->m;
  const track* t = c->t;
  // Read every sample of the table, a chunk at a time when its samples are
  // PCM frames.
  bool audio = t->handler == TAG('s','o','u','n');
  bool chunks = audio && ((t->sound.format <= MP4_SOUND_PCM_S32BE && pcm_chunks(c)) ||
                           chunk_units(c));
  bool adpcm = audio && t->sound.format >= MP4_SOUND_ADPCM_MS &&
               t->sound.format <= MP4_SOUND_ADPCM_IMA_QT;
  bool ima_qt = audio && t->sound.format == MP4_SOUND_ADPCM_IMA_QT;
  bool uniform_offset = true;
  uint64_t packet_offset = 0, packet_left = 0;
  size_t n = 0, capacity = 0;
  mp4_sample* base = NULL;
  mp4_sample sample;
  int status;
  int64_t shift = 0;  // FFmpeg's dts_shift: the largest negative offset.
  while ((status = cursor_next(c, &sample)) > 0) {
    if (audio && n && sample.pts - sample.dts != base[0].pts - base[0].dts) {
      uniform_offset = false;
      if (chunks) {
        // A coalesced PCM or ADPCM packet has only one timestamp.
        // Refuse to throw away offset changes between its source ticks.
        status = -1;
        break;
      }
    }
    if (chunks && adpcm) {
      // The table counts a tick a sample (often of one notional byte).
      // Accumulate only real packets so an edit can cut through a block
      // without changing what is fed to the decoder.
      if (packet_left) {
        --packet_left;
        continue;
      }
      if (!n || base[n - 1].chunk != sample.chunk) packet_offset = sample.offset;
      uint64_t cut, bytes;
      if (!mp4_adpcm_cut(&t->sound, sample.size, (uint64_t)c->chunk_remaining + 1,
                         &cut, &bytes) || !bytes || bytes > UINT32_MAX ||
          !inside_mdat(m, packet_offset, (uint32_t)bytes)) {
        status = -1;
        break;
      }
      sample.offset = packet_offset;
      sample.size = (uint32_t)bytes;
      sample.duration = (uint32_t)cut;
      packet_offset += bytes;
      packet_left = cut - 1;
    } else if (chunks && n && base[n - 1].chunk == sample.chunk) {
      base[n - 1].duration++;
      base[n - 1].size = sample.size > UINT32_MAX - base[n - 1].size ? UINT32_MAX
                                                                     : base[n - 1].size + sample.size;
      continue;
    }
    sample.chunk_unit = chunks;
    if (n == capacity) {
      size_t grown = capacity ? capacity * 2 : 1024;
      mp4_sample* more = realloc(base, grown * sizeof(*base));
      if (!more) {
        status = -1;
        break;
      }
      base = more;
      capacity = grown;
    }
    base[n++] = sample;
    if (sample.dts - sample.pts > shift) shift = sample.dts - sample.pts;
  }
  if (status < 0 || !n) {
    free(base);
    // An empty table yields nothing either way.
    return status == 0 && (c->edited = calloc(1, sizeof(*c->edited))) != NULL;
  }
  // FFmpeg refines with composition offsets when the table has a ctts box.
  // Track fragments carry their offsets in their runs: refine when any is
  // set, as a flat file with the same samples would.
  bool offsets = t->ctts.start != 0;
  for (size_t i = 0; i < n && m->fragmented && !offsets; i++) {
    offsets = base[i].pts != base[i].dts;
  }
  mp4_sample* out = n <= EDITED_SAMPLES_MAX ? malloc(n * 2 * sizeof(*out)) : NULL;
  size_t count = 0, limit = n * 2;
  wuffs_mp4__edit_reader reader;
  wuffs_base__slice_u8 src = payload_slice(m->data, t->elst);
  if (!out || wuffs_mp4__edit_reader__initialize(&reader, sizeof(reader), WUFFS_VERSION, 0).repr ||
      wuffs_mp4__edit_reader__start(&reader, src).repr) {
    free(base);
    free(out);
    return false;
  }
  // FFmpeg's new decode times start at -dts_shift and present at
  // decode time + offset + dts_shift. min_corrected_pts starts at -1, which
  // stands for none, also when it is then set below 0.
  // Only video needs a decode-time shift for reordered pictures. Audio
  // edit times already identify the presented tick on the movie clock.
  int64_t entry_end = audio ? 0 : -shift, empty = 0, lowest = -1;
  bool found_media = false;
  size_t ima_next = 0;
  for (uint32_t e = 0; e < t->edit_count; e++) {
    if (wuffs_mp4__edit_reader__next(&reader, src).repr) break;
    int64_t time = wuffs_mp4__edit_reader__media_time(&reader);
    uint64_t length = wuffs_mp4__edit_reader__segment_duration(&reader);
    int64_t duration = rescale_near(length, t->scale, m->timescale);
    if (!length && m->fragmented && time >= 0) {
      // In a fragmented movie an edit of no length lasts to the end of the
      // media (ISO 14496-12 8.6.6): of its last presented sample.
      int64_t last = 0;
      for (size_t i = 0; i < n; i++) {
        int64_t end = sat_add(base[i].pts, (int64_t)base[i].duration);
        if (end > last) last = end;
      }
      duration = last > time ? last - time : 0;
    }
    if (time >= 0 && (uint64_t)duration + (uint64_t)time > INT64_MAX) duration = 0;
    int64_t counter = entry_end;
    entry_end = sat_add(entry_end, duration);
    if (entry_end == INT64_MAX) break;
    if (!found_media && time == -1) {
      empty += duration;
      continue;
    }
    found_media = true;
    if (time == -1) {
      // An empty edit after the media presents nothing for its length.
      // FFmpeg would search media time -1 and present the samples before
      // its length; ISO 14496-12 presents nothing.
      continue;
    }
    uint32_t rate = wuffs_mp4__edit_reader__media_rate(&reader);
    if (!rate && audio) {
      // A dwell holds a picture. There is no held sound: like an empty
      // edit, it presents nothing for its length.
      continue;
    }
    if (!rate) {
      // A dwell (ISO 14496-12 8.6.6): the picture presented at the media
      // time, held for the edit's length. FFmpeg plays it at rate 1.
      size_t target = 0;
      for (size_t i = 1; i < n; i++) {
        bool before = base[i].pts <= time, best = base[target].pts <= time;
        if (before ? !best || base[i].pts > base[target].pts : !best && base[i].pts < base[target].pts) {
          target = i;
        }
      }
      int64_t from = edit_entry(base, n, base[target].pts, offsets);
      if (from < 0 || (size_t)from > target) from = (int64_t)target;
      int64_t back = counter;
      for (size_t i = target; i > (size_t)from; i--) {
        back -= base[i].dts - base[i - 1].dts;
      }
      for (size_t i = (size_t)from; i <= target; i++) {
        mp4_sample kept = base[i];
        kept.ordinal = (uint32_t)i;
        kept.dts = i < target ? back : counter;
        kept.discard = i < target;
        if (!push_sample(&out, &count, &limit, &kept)) {
          free(base);
          free(out);
          return false;
        }
        if (i < target) back += base[i + 1].dts - base[i].dts;
      }
      int64_t presented = counter + (base[target].pts - base[target].dts) + shift;
      if (lowest < 0 || presented < lowest) lowest = presented;
      continue;
    }
    if (audio) {
      // ISO 14496-12 presents the media [time, time + duration) exactly at
      // the edit's place. Each unit that overlaps it is presented, trimmed
      // to it; the units of the second before are decoded first, as
      // FFmpeg does, and not presented. FFmpeg instead keeps whole units at
      // every boundary after the first media edit's start.
      int64_t search = time - (int64_t)t->scale, end = sat_add(time, duration);
      // Preroll must start at the same packet when the edit and the
      // media shift together. Searching raw DTS with a negative-offset
      // PTS picks an earlier packet and can change decoder state.
      if (uniform_offset) search = sat_add(search, base[0].dts - base[0].pts);
      int64_t earliest = uniform_offset ? base[0].dts : base[0].dts - shift;
      if (search < earliest) search = earliest;
      int64_t from = edit_entry(base, n, search, offsets && !uniform_offset);
      if (ima_qt) {
        // An ima4 header omits the low seven predictor bits. They can
        // survive arbitrarily long. Continue through skipped packets
        // on a forward cut and replay from the beginning on a rewind.
        if (ima_next && sat_add(base[ima_next - 1].pts, base[ima_next - 1].duration) > time) {
          ima_next = 0;
        }
        from = (int64_t)ima_next;
      }
      for (size_t i = from < 0 ? 0 : (size_t)from; i < n; i++) {
        int64_t cts = base[i].pts, unit_end = sat_add(cts, (int64_t)base[i].duration);
        if (cts >= end) break;
        mp4_sample kept = base[i];
        kept.ordinal = (uint32_t)i;  // The table sample, until renumbered.
        if (ima_qt) {
          kept.adpcm_restart = i == 0;
          ima_next = i + 1;
        }
        if (unit_end <= time) {
          kept.discard = true;
          kept.dts = sat_add(counter - time, cts);
        } else {
          kept.trim_start = cts < time ? (uint32_t)(time - cts) : 0;
          kept.trim_end = unit_end > end ? (uint32_t)(unit_end - end) : 0;
          kept.dts = counter + (cts + (int64_t)kept.trim_start - time);
        }
        if (!push_sample(&out, &count, &limit, &kept)) {
          free(base);
          free(out);
          return false;
        }
        if (unit_end >= end) break;
      }
      continue;
    }
    int64_t start = edit_entry(base, n, time, offsets);
    if (start < 0) start = 0;
    bool encountered = false, key_after = false;
    size_t pending = 0;
    for (size_t i = (size_t)start; i < n; i++) {
      int64_t frame = i + 1 < n ? base[i + 1].dts - base[i].dts : duration;
      int64_t cts = base[i].pts;
      bool outside = cts < time || cts >= duration + time;
      if (outside) {
        if (!encountered) pending++;
      } else {
        int64_t presented = counter + (base[i].pts - base[i].dts) + shift;
        if (lowest < 0 || presented < lowest) lowest = presented;
        if (!encountered) {
          encountered = true;
          time_back(out, count, pending, base, n, duration, counter);
        }
      }
      mp4_sample kept = base[i];
      kept.ordinal = (uint32_t)i;  // The table sample, until renumbered.
      kept.dts = counter;
      kept.discard = base[i].discard || outside;
      if (!push_sample(&out, &count, &limit, &kept)) {
        free(base);
        free(out);
        return false;
      }
      if (encountered) counter += frame;
      if (cts + frame >= duration + time && base[i].sync) {
        if (offsets && !key_after) {
          key_after = true;
          continue;
        }
        break;
      }
    }
  }
  // Composition times from the new decode times; the first presented picture
  // at 0, or after the leading empty edits. Audio keeps its times.
  int64_t move = !audio && lowest - empty > 0 ? lowest - empty : 0;
  for (size_t j = 0; j < count; j++) {
    size_t b = out[j].ordinal;
    out[j].dts -= move;
    out[j].pts = audio ? out[j].dts : out[j].dts + (base[b].pts - base[b].dts) + shift;
    out[j].media_ordinal = (uint32_t)b;
    out[j].ordinal = (uint32_t)j;
  }
  free(base);
  if (!count) {
    free(out);
    out = calloc(1, sizeof(*out));
    if (!out) return false;
  }
  c->edited = out;
  c->edited_count = count;
  return true;
}

mp4_cursor*
mp4_index_media_cursor(const mp4_index* index, size_t i) {
  if (i >= index->num_tracks) {
    return NULL;
  }
  mp4_cursor* c = calloc(1, sizeof(*c));
  if (c) {
    c->m = index;
    c->t = &index->tracks[i];
    c->slot = i;
    if (!cursor_init(c)) {
      free(c);
      c = NULL;
    }
  }
  return c;
}

mp4_cursor*
mp4_index_cursor(const mp4_index* index, size_t i) {
  mp4_cursor* c = mp4_index_media_cursor(index, i);
  if (c && edited_track(index, c->t) && !edited_samples(c)) {
    mp4_cursor_free(c);
    c = NULL;
  }
  return c;
}

mp4_cursor*
mp4_index_pcm_cursor(const mp4_index* index, size_t i) {
  mp4_cursor* c = mp4_index_cursor(index, i);
  if (c && !c->edited) pcm_chunks(c);
  return c;
}

void
mp4_cursor_free(mp4_cursor* cursor) {
  if (cursor) {
    free(cursor->edited);
  }
  free(cursor);
}

int
mp4_cursor_next(mp4_cursor* cursor, mp4_sample* sample) {
  if (!cursor || !sample || cursor->failed) {
    return -1;
  }
  if (cursor->edited) {
    if (cursor->edited_next == cursor->edited_count) {
      return 0;
    }
    *sample = cursor->edited[cursor->edited_next++];
    return 1;
  }
  int result = cursor_next(cursor, sample);
  if (result > 0) sample->media_ordinal = sample->ordinal;
  cursor->failed = result < 0;
  return result;
}

int
mp4_cursor_visit_remaining(const mp4_cursor* cursor,
                           bool (*visit)(void*, const mp4_sample*), void* context) {
  if (!cursor || !visit) return -1;
  // Only the readers and positions advance. Slices into the movie and
  // the optional expanded edit list are immutable and stay with the
  // original cursor. This local copy never owns or frees their storage.
  mp4_cursor scan = *cursor;
  mp4_sample sample;
  int status;
  while ((status = mp4_cursor_next(&scan, &sample)) > 0) {
    if (!visit(context, &sample)) return 1;
  }
  return status;
}

bool
mp4_index_read(const mp4_index* index, uint64_t offset, void* dst, size_t size) {
  if (offset > index->file_size || size > index->file_size - offset) {
    return false;
  }
  if (!size) {
    return true;
  }
  MS_TRACE(ISO_READ, offset, size, index->opening != NULL, 0);
  bool ok = dst && !file_seek(index->file, (int64_t)offset, SEEK_SET) &&
            read_data(index, dst, size);
  MS_TRACE(ISO_READ_DONE, offset, size, ok, 0);
  return ok;
}

// ---- Optional chapter metadata, read once by the track survey.

static void
chapter_name(struct mp4_chapter_mark* dst, wuffs_mp4__chapter_reader* reader,
             const uint8_t* src, size_t size) {
  uint64_t offset = wuffs_mp4__chapter_reader__name_offset(reader);
  uint64_t length = wuffs_mp4__chapter_reader__name_size(reader);
  dst->name_length = 0;
  if (length <= sizeof dst->name && offset <= size && length <= size - offset) {
    dst->name_length = (size_t)length;
    memcpy(dst->name, src + offset, (size_t)length);
  }
}

static size_t
chapter_list(movie* m, wuffs_mp4__chapter_reader* reader,
             struct mp4_chapter_mark* marks, size_t capacity) {
  span udta, list;
  if (!find_box(m, (span){0, m->metadata_size}, TAG('u','d','t','a'), &udta) || !udta.start ||
      !find_box(m, udta, TAG('c','h','p','l'), &list) || !list.start) return 0;
  wuffs_base__slice_u8 src = payload_slice(m->data, list);
  if (wuffs_mp4__chapter_reader__start(reader, src).repr) return 0;
  uint32_t count = wuffs_mp4__chapter_reader__count(reader);
  for (uint32_t i = 0; i < count; ++i) {
    if (wuffs_mp4__chapter_reader__next(reader, src).repr) return 0;
    if (i < capacity) {
      marks[i].time_ns = wuffs_mp4__chapter_reader__time_ns(reader);
      chapter_name(&marks[i], reader, src.ptr, src.len);
    }
  }
  return count < capacity ? count : capacity;
}

// QuickTime Chapter Lists. A text track is only eligible if explicitly
// referenced by an enabled track. Resolve the first reference by track ID
// in this movie, regardless of the order of its track boxes.
static bool
chapter_track(movie* m, wuffs_mp4__chapter_reader* reader, span* result) {
  span moov = {0, m->metadata_size}, boxes = moov;
  uint32_t id = 0;
  while (more_boxes(boxes) && !id) {
    box b;
    if (!next_box(m, &boxes, &b)) return false;
    if (b.type != TAG('t','r','a','k')) continue;
    span tref, chap, tkhd;
    if (find_box(m, b.payload, TAG('t','r','e','f'), &tref) && tref.start &&
        find_box(m, tref, TAG('c','h','a','p'), &chap) && chap.start &&
        find_box(m, b.payload, TAG('t','k','h','d'), &tkhd) && tkhd.start) {
      id = wuffs_mp4__chapter_reader__reference(reader, payload_slice(m->data, tkhd),
                                                payload_slice(m->data, chap));
    }
  }
  if (!id) return false;
  *result = (span){0};
  while (more_boxes(moov)) {
    box b;
    if (!next_box(m, &moov, &b)) return false;
    if (b.type != TAG('t','r','a','k')) continue;
    span tkhd;
    uint32_t target, handler;
    if (!find_box(m, b.payload, TAG('t','k','h','d'), &tkhd) ||
        !clock_box(m, tkhd, &target, NULL) || target != id) continue;
    if (result->start || !track_handler(m, b.payload, &handler) ||
        (handler != TAG('t','e','x','t') && handler != TAG('s','b','t','l') &&
         handler != TAG('s','u','b','t'))) return false;
    *result = b.payload;
  }
  return result->start != 0;
}

static size_t
chapter_samples(movie* m, track* text, wuffs_mp4__chapter_reader* reader,
                struct mp4_chapter_mark* marks, size_t capacity, bool (*live)(void*), void* context) {
  // Only the ordinary local sample table and rate-one edit are supported.
  // Never send the text track through a video/audio decoder or use it to
  // discover another file. Reject incomplete timing rather than invent it.
  mp4_cursor c = {.m = m, .t = text};
  if ((text->codec != TAG('t','e','x','t') && text->codec != TAG('t','x','3','g')) ||
      text->num_entries != 1 || !text->edits_simple || !cursor_init(&c) ||
      c.count > 4096 || c.stts_total != c.count ||
      (text->ctts.start && c.ctts_total != c.count)) return 0;
  size_t count = 0;
  int64_t edit_end = INT64_MAX;
  if (text->edit_start >= 0 &&
      (text->edit_duration > INT64_MAX ||
       !mp4_time_ns((int64_t)text->edit_duration, m->timescale, -1,
                    text->edit_delay, m->timescale, &edit_end))) return 0;
  while (count < capacity) {
    if (live && !live(context)) return 0;
    mp4_sample sample;
    bool keep;
    int step = table_next(&c, &sample, &keep);
    if (!step) return c.sample_no == c.count ? count : 0;
    if (step < 0 || !keep || sample.description != 1) return 0;
    if (text->edit_start >= 0 && sample.pts < text->edit_start) {
      if (sample.pts <= text->edit_start - (int64_t)sample.duration) continue;
      sample.pts = text->edit_start;
    }
    int64_t ns;
    if (!mp4_time_ns(sample.pts, text->scale, text->edit_start, text->edit_delay,
                     m->timescale, &ns)) return 0;
    if (ns < 0 || ns >= edit_end) continue;
    // Sample modifiers can be large. Read only the prefix needed to bound
    // the title, even when the caller supplied a long movie.
    uint8_t bytes[2 + sizeof marks->name];
    size_t n = sample.size < sizeof bytes ? sample.size : sizeof bytes;
    if (!mp4_index_read(m, sample.offset, bytes, n) ||
        wuffs_mp4__chapter_reader__text(reader, wuffs_base__make_slice_u8(bytes, n),
                                         sample.size).repr) return 0;
    marks[count].time_ns = (uint64_t)ns;
    chapter_name(&marks[count], reader, bytes, n);
    ++count;
  }
  return count;
}

size_t
mp4_index_chapters(mp4_index* m, struct mp4_chapter_mark* marks, size_t capacity,
                   bool (*live)(void*), void* context) {
  wuffs_mp4__chapter_reader reader;
  if (!m || m->item || !marks || !capacity || (live && !live(context)) ||
      wuffs_mp4__chapter_reader__initialize(&reader, sizeof reader, WUFFS_VERSION, 0).repr) return 0;
  // Prefer the in-memory list when both are present. This avoids seeking
  // into media data on ordinary MP4 opens.
  size_t count = chapter_list(m, &reader, marks, capacity);
  if (count) return count;
  span trak;
  if (!chapter_track(m, &reader, &trak)) return 0;
  track text = {.edit_start = -1, .edits_simple = true};
  const char* saved = m->refusal;
  if (read_track(m, trak, &text)) {
    count = chapter_samples(m, &text, &reader, marks, capacity, live, context);
  }
  m->refusal = saved;
  free(text.entries);
  return count;
}

// ---- AVC NAL framing (../avc/avc_nal.h) with the Wuffs NAL framer.

static bool
nal_framer(wuffs_mp4__nal_framer* framer) {
  return !wuffs_mp4__nal_framer__initialize(framer, sizeof(*framer), WUFFS_VERSION, 0).repr;
}

static bool
nal_end(wuffs_base__status status) {
  return status.repr == wuffs_mp4__note__end_of_nal_units;
}

const char*
avc_visit_config(uint8_t* data, size_t size, unsigned* length_width,
                 avc_nal_visitor visit, void* context) {
  wuffs_mp4__nal_framer framer;
  if (!data || !nal_framer(&framer)) {
    return "Invalid AVC decoder configuration.";
  }
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8(data, size);
  wuffs_base__status status = wuffs_mp4__nal_framer__config_start(&framer, src);
  if (status.repr) {
    return "Invalid AVC decoder configuration.";
  }
  while (!(status = wuffs_mp4__nal_framer__config_next(&framer, src)).repr) {
    if (visit) {
      const char* error = visit(context, data + wuffs_mp4__nal_framer__nal_start(&framer),
                                (size_t)wuffs_mp4__nal_framer__nal_size(&framer));
      if (error) return error;
    }
  }
  if (!nal_end(status)) {
    return status.repr == wuffs_mp4__error__missing_avc_configuration_pps_count
               ? "Missing AVC configuration PPS count."
               : "Invalid AVC configuration parameter-set array.";
  }
  if (length_width) *length_width = wuffs_mp4__nal_framer__width(&framer);
  return NULL;
}

const char*
avc_visit_sample(uint8_t* data, size_t size, unsigned length_width,
                 avc_nal_visitor visit, void* context) {
  wuffs_mp4__nal_framer framer;
  if (!data || !nal_framer(&framer)) {
    return "Invalid AVC video sample.";
  }
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8(data, size);
  wuffs_base__status status = wuffs_mp4__nal_framer__sample_start(&framer, src, length_width);
  if (status.repr) {
    return "Invalid AVC video sample.";
  }
  while (!(status = wuffs_mp4__nal_framer__sample_next(&framer, src)).repr) {
    if (!visit) continue;
    wuffs_base__status split;
    while (!(split = wuffs_mp4__nal_framer__split_next(&framer, src)).repr) {
      const char* error = visit(context, data + wuffs_mp4__nal_framer__nal_start(&framer),
                                (size_t)wuffs_mp4__nal_framer__nal_size(&framer));
      if (error) return error;
    }
  }
  return nal_end(status) ? NULL : "Invalid AVC sample NAL length.";
}

bool
mp4_vpcc_colour(const uint8_t* record, size_t size, uint16_t* primaries,
                uint16_t* transfer, uint16_t* matrix, bool* full_range) {
  wuffs_mp4__entry_fields reader;
  if (!record || !entry_fields(&reader) ||
      wuffs_mp4__entry_fields__vpcc_colour(
          &reader, wuffs_base__make_slice_u8((uint8_t*)record, size)).repr) {
    return false;
  }
  *primaries = (uint16_t)wuffs_mp4__entry_fields__primaries(&reader);
  *transfer = (uint16_t)wuffs_mp4__entry_fields__transfer(&reader);
  *matrix = (uint16_t)wuffs_mp4__entry_fields__matrix(&reader);
  *full_range = wuffs_mp4__entry_fields__full_range(&reader) != 0;
  return true;
}

bool
mp4_file_type_prefix(const uint8_t* bytes, size_t count) {
  wuffs_mp4__decoder decoder;
  if (!bytes || count < 16 ||
      wuffs_mp4__decoder__initialize(&decoder, sizeof(decoder), WUFFS_VERSION, 0).repr) {
    return false;
  }
  wuffs_base__io_buffer src = wuffs_base__ptr_u8__reader((uint8_t*)bytes, count, true);
  if (wuffs_mp4__decoder__read_header(&decoder, &src, UINT64_MAX, false).repr) {
    return false;
  }
  uint32_t type = wuffs_mp4__decoder__box_type(&decoder);
  if (type == TAG('m','o','o','v')) {
    // Older QuickTime movies have no ftyp. Keep recognizing rmra here
    // so the index can explicitly refuse a reference movie.
    uint64_t end = wuffs_mp4__decoder__box_end(&decoder);
    if (wuffs_mp4__decoder__read_header(&decoder, &src, end, false).repr) return false;
    type = wuffs_mp4__decoder__box_type(&decoder);
    return type == TAG('r','m','r','a') || type == TAG('m','v','h','d');
  }
  if (type == TAG('w','i','d','e')) {
    // The eight-byte wide placeholder lets a writer expand an mdat
    // header later, without rewriting offsets into the media.
    if (wuffs_mp4__decoder__box_end(&decoder) != 8 ||
        wuffs_mp4__decoder__read_header(&decoder, &src, UINT64_MAX, false).repr) return false;
    type = wuffs_mp4__decoder__box_type(&decoder);
    if (type != TAG('m','d','a','t')) return false;
  }
  if (type == TAG('m','d','a','t')) {
    // A movie atom must still follow. The index checks that and the
    // actual extent before publishing any tracks.
    return wuffs_mp4__decoder__box_end(&decoder) > wuffs_mp4__decoder__payload_offset(&decoder);
  }
  if (type != TAG('f','t','y','p')) {
    return false;
  }
  uint64_t header = wuffs_mp4__decoder__payload_offset(&decoder);
  if (header == 16 && count < 24) {
    return false;  // A 64-bit size needs the whole prefix, as before.
  }
  return wuffs_mp4__decoder__box_end(&decoder) >= header + 8;
}

size_t
mp4_opus_head_from_dops(const uint8_t* dops, size_t size, uint8_t* head, size_t capacity) {
  wuffs_mp4__entry_fields reader;
  if (!dops || !head || !entry_fields(&reader)) {
    return 0;
  }
  return (size_t)wuffs_mp4__entry_fields__opus_head_from_dops(
      &reader, wuffs_base__make_slice_u8(head, capacity),
      wuffs_base__make_slice_u8((uint8_t*)dops, size));
}
