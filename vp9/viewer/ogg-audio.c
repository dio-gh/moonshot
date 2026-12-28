#include "ogg-audio.h"
#include "moon-trace.h"

#include <stdlib.h>
#include <string.h>

// This unit holds the viewer's Wuffs Ogg implementation. mkv-audio.c holds
// the Vorbis one, mp4-audio.c the AAC one that aac-pcm.h uses, and the video
// units the base.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__OGG
#define WUFFS_NONMONOLITHIC
#include "wuffs-ogg.c"
#include "wuffs-vorbis.c"
#include "wuffs-aac.c"
#include "aac-pcm.h"
// pcm-s16.h needs the adpcm and alac packages' declarations; mp4-audio.c
// holds their implementation.
#include "wuffs-adpcm.c"
#include "wuffs-alac.c"
#include "pcm-s16.h"

// An Ogg Vorbis file plays as follows (ogg/README.md; ogg/ogg_reference.py
// is the reference model that test_ogg_audio.py holds this to).
//
//  - Pages (RFC 3533) are parsed and their CRC-32 checked in Wuffs
//    (ogg/decoder.wuffs). Bytes that do not form a valid page are skipped to
//    the next capture pattern that does. Pages of other logical streams are
//    ignored; packets are rebuilt from the lacing values of the Vorbis
//    stream's pages, also in Wuffs (the packets struct), and a packet whose
//    start or end was lost is dropped. A page sequence number that does not
//    follow the last marks lost pages.
//  - The first Vorbis stream is the one whose identification header opens
//    the first beginning-of-stream page with one. Its three header packets
//    configure the Wuffs Vorbis decoder. A packet that fails to decode
//    presents nothing, as in FFmpeg 9.0.1.
//  - Timing (Vorbis I appendix A.2): a page's granule position is the end
//    of the last packet that completes on it. The packets up to the first
//    page with one form a batch, whose first audio packet only primes the
//    decoder; the packets after it end at the granule position minus the
//    samples of the packets after them, each packet returning a quarter of
//    the sum of its block size and the previous one's (libavformat/
//    oggparsevorbis.c times the first page the same way). From there the
//    decoded samples play back to back. After lost pages, the decoder
//    restarts the same way from the next timed page.
//  - Samples before position zero are discarded, as A.2 requires of a
//    negative start; FFmpeg presents them at negative times instead. On the
//    stream's last page, samples past its granule position are discarded,
//    as A.2 and FFmpeg's end trimming do. When that page is also the first
//    timed one, it cuts the end and the stream starts at zero, as libvorbis
//    reads it.
//  - A Vorbis stream chained after the first ends plays on back to back,
//    its first packet priming a new decoder. One with another rate or
//    channel count starts a new resampler on the original speaker layout.

enum {
  CHUNK = AAC_PCM_CHUNK,
  PAGE_MAX = 27 + 255 + 255 * 255,
  WINDOW = 1 << 20,
  PACKET_MAX = 1 << 28,  // A setup header within FFmpeg's limits is under 40 MB.
  FRAMES_MAX = 4096,     // Half the largest Vorbis block.
  CHANNELS_MAX = AAC_PCM_MAX_CHANNELS,
  BISECT_SPAN = 1 << 17,
  MAX_BISECT_STEPS = 64,
  // A page bounds the packets that complete on it.
  BATCH_MAX = 255,
};

static const int64_t NS = INT64_C(1000000000);
static const uint64_t NO_GRANULE = UINT64_MAX;
// Larger granule positions are not taken as timing.
static const uint64_t MAX_GRANULE = UINT64_C(1) << 62;

struct page {
  uint64_t offset;
  uint32_t size;
  uint32_t header;
  uint8_t type;  // 1: continued packet, 2: beginning of stream, 4: end of stream.
  uint64_t granule;
  uint32_t serial;
  uint32_t sequence;
  uint32_t segments;
  uint8_t lacing[255];
};

struct stream {
  FILE* file;
  uint64_t size;
  wuffs_ogg__decoder* ogg;
  uint8_t* window;
  uint64_t window_base;
  size_t window_length;
};

// The packets of one logical stream, in order. ogg/decoder.wuffs rebuilds
// them from the pages' lacing values; this holds the buffer they fill.
struct cursor {
  uint32_t serial;
  uint64_t next;  // Where the search for the next page starts.
  struct page page;
  wuffs_ogg__packets packets;
  uint8_t* packet;
  size_t capacity;
};

struct packet {
  const uint8_t* data;
  size_t length;
  uint64_t page_granule;  // The granule of the page the packet ends on.
  bool last_on_page;      // The page's granule is this packet's end.
  bool final;             // It ends on the stream's last page.
  bool after_loss;        // Pages were lost before it.
};

static bool read_at(FILE* file, uint64_t offset, void* buffer, size_t size) {
  return offset <= (uint64_t)INT64_MAX && !_fseeki64(file, (int64_t)offset, SEEK_SET) &&
         fread(buffer, 1, size, file) == size;
}

static wuffs_base__slice_u8 slice(const void* p, size_t n) {
  return wuffs_base__make_slice_u8((uint8_t*)p, n);
}

static void stream_close(struct stream* s) {
  free(s->ogg);
  free(s->window);
  memset(s, 0, sizeof *s);
}

static bool stream_open(struct stream* s, FILE* file) {
  memset(s, 0, sizeof *s);
  s->file = file;
  if (_fseeki64(file, 0, SEEK_END)) return false;
  int64_t size = _ftelli64(file);
  if (size < 0) return false;
  s->size = (uint64_t)size;
  s->ogg = malloc(sizeof__wuffs_ogg__decoder());
  s->window = malloc(WINDOW);
  return s->ogg && s->window &&
         !wuffs_ogg__decoder__initialize(s->ogg, sizeof__wuffs_ogg__decoder(), WUFFS_VERSION, 0)
              .repr;
}

// The bytes from pos on, at least want of them unless the file ends first.
static const uint8_t* window_at(struct stream* s, uint64_t pos, size_t want, size_t* available) {
  *available = 0;
  if (pos >= s->size) return NULL;
  uint64_t rest = s->size - pos;
  if (want > rest) want = (size_t)rest;
  if (pos < s->window_base || pos + want > s->window_base + s->window_length) {
    size_t n = rest < WINDOW ? (size_t)rest : WINDOW;
    s->window_length = 0;
    if (!read_at(s->file, pos, s->window, n)) return NULL;
    s->window_base = pos;
    s->window_length = n;
  }
  *available = (size_t)(s->window_base + s->window_length - pos);
  return s->window + (pos - s->window_base);
}

// Whether a valid page starts at at.
static bool read_page(struct stream* s, uint64_t at, struct page* p) {
  size_t available;
  const uint8_t* q = window_at(s, at, PAGE_MAX, &available);
  if (!available || wuffs_ogg__decoder__parse_page(s->ogg, slice(q, available)).repr) return false;
  p->offset = at;
  p->type = wuffs_ogg__decoder__header_type(s->ogg);
  p->granule = wuffs_ogg__decoder__granule(s->ogg);
  p->serial = wuffs_ogg__decoder__serial(s->ogg);
  p->sequence = wuffs_ogg__decoder__sequence(s->ogg);
  p->segments = wuffs_ogg__decoder__segment_count(s->ogg);
  p->header = wuffs_ogg__decoder__header_size(s->ogg);
  p->size = wuffs_ogg__decoder__page_size(s->ogg);
  MS_TRACE(AUDIO_OGG_PAGE, p->offset, p->size, p->granule, p->sequence);
  for (uint32_t i = 0; i < p->segments; ++i) {
    p->lacing[i] = (uint8_t)wuffs_ogg__decoder__lacing(s->ogg, i);
  }
  return true;
}

// The first valid page at or after from.
static bool next_page(struct stream* s, uint64_t from, struct page* p) {
  uint64_t at = from;
  while (at < s->size) {
    size_t available;
    const uint8_t* q = window_at(s, at, PAGE_MAX, &available);
    if (!available) return false;
    uint64_t index = wuffs_ogg__decoder__find_page(s->ogg, slice(q, available));
    if (index >= available) {
      at += available;
      continue;
    }
    if (read_page(s, at + index, p)) return true;
    at += index + 1;
  }
  return false;
}

static void cursor_start(struct cursor* c, uint32_t serial, uint64_t from) {
  c->serial = serial;
  c->next = from;
  // Only a mismatched Wuffs version or size fails, and step then reports it.
  wuffs_base__status status =
      wuffs_ogg__packets__initialize(&c->packets, sizeof c->packets, WUFFS_VERSION, 0);
  (void)status;
}

// Room for n more bytes after the pending packet's.
static bool reserve(struct cursor* c, uint64_t n) {
  uint64_t length = wuffs_ogg__packets__packet_length(&c->packets);
  if (length > PACKET_MAX || n > PACKET_MAX - length) return false;
  size_t need = (size_t)(length + n);
  if (need > c->capacity) {
    size_t capacity = c->capacity ? c->capacity : 4096;
    while (capacity < need) capacity *= 2;
    uint8_t* grown = realloc(c->packet, capacity);
    if (!grown) return false;
    c->packet = grown;
    c->capacity = capacity;
  }
  return true;
}

// The next packet of the cursor's stream, valid until the next call. False
// at the end of the stream, with *error set if reading failed. Pages are
// read here; wuffs_ogg__packets decides which bytes form packets (continued
// packets, orphans, lost pages and the end of stream, ogg/decoder.wuffs) and
// copies them.
static bool next_packet(struct stream* s, struct cursor* c, struct packet* out,
                        const char** error) {
  wuffs_ogg__packets* k = &c->packets;
  for (;;) {
    if (!wuffs_ogg__packets__in_page(k)) {
      if (wuffs_ogg__packets__ended(k)) return false;
      struct page p;
      do {
        if (!next_page(s, c->next, &p)) return false;
        c->next = p.offset + p.size;
      } while (p.serial != c->serial);
      wuffs_ogg__packets__begin_page(k, p.type, p.sequence, slice(p.lacing, p.segments));
      c->page = p;
    }
    size_t available;
    uint32_t body_size = c->page.size - c->page.header;
    const uint8_t* body = window_at(s, c->page.offset + c->page.header, body_size, &available);
    if (available < body_size) {
      *error = "Could not read an Ogg page.";
      return false;
    }
    wuffs_base__slice_u8 page_body = slice(body, available);
    wuffs_base__status status = wuffs_ogg__packets__step(k, page_body);
    if (status.repr == wuffs_ogg__error__ogg_packet_too_large ||
        (!status.repr && !reserve(c, wuffs_ogg__packets__span_length(k)))) {
      *error = "An Ogg packet is too large.";
      return false;
    }
    if (!status.repr) {
      status = wuffs_ogg__packets__copy_span(k, slice(c->packet, c->capacity), page_body);
    }
    if (status.repr) {
      *error = "Could not read an Ogg page.";
      return false;
    }
    if (wuffs_ogg__packets__packet_ready(k)) {
      out->data = c->packet;
      out->length = (size_t)wuffs_ogg__packets__packet_length(k);
      out->page_granule = c->page.granule;
      out->last_on_page = wuffs_ogg__packets__last_on_page(k);
      out->final = c->page.type & 4;
      out->after_loss = wuffs_ogg__packets__after_loss(k);
      return true;
    }
  }
}

// ---------------- Vorbis streams

struct link {
  uint32_t serial;
  uint64_t end_offset;  // After the page that ends its headers.
  wuffs_vorbis__decoder* vorbis;
  uint32_t rate;
  unsigned channels;
  uint64_t mask;
};

static void link_close(struct link* l) {
  free(l->vorbis);
  l->vorbis = NULL;
}

// Whether a page begins a Vorbis stream: it is a beginning-of-stream page
// whose first packet starts with an identification header.
static bool vorbis_bos(struct stream* s, const struct page* p) {
  static const uint8_t id[7] = {1, 'v', 'o', 'r', 'b', 'i', 's'};
  if (!(p->type & 2) || p->size - p->header < sizeof id) return false;
  size_t available;
  const uint8_t* body = window_at(s, p->offset + p->header, sizeof id, &available);
  return available >= sizeof id && !memcmp(body, id, sizeof id);
}

// The first page at or after from that begins a Vorbis stream, among the
// beginning-of-stream pages that open a (chained) Ogg segment.
static bool find_link(struct stream* s, uint64_t from, struct page* found) {
  struct page p;
  bool bos = false;
  for (uint64_t at = from; next_page(s, at, &p); at = p.offset + p.size) {
    if (vorbis_bos(s, &p)) {
      *found = p;
      return true;
    }
    if (p.type & 2) {
      bos = true;
    } else if (bos) {
      return false;  // Past the segment's beginning-of-stream pages.
    }
  }
  return false;
}

// Read the stream's three headers and configure a decoder for them. The
// decoder's arrays cover FFmpeg's limits, about 190 MB of address space, of
// which calloc's zero pages become resident only as far as a stream uses
// them.
static const char* link_open(struct stream* s, struct cursor* c, const struct page* bos,
                             struct link* l) {
  memset(l, 0, sizeof *l);
  l->serial = bos->serial;
  cursor_start(c, bos->serial, bos->offset);
  uint8_t* headers[3] = {NULL, NULL, NULL};
  size_t sizes[3] = {0, 0, 0};
  const char* error = NULL;
  for (int i = 0; i < 3 && !error; ++i) {
    struct packet p;
    if (!next_packet(s, c, &p, &error)) {
      if (!error) error = "The Ogg Vorbis headers are incomplete.";
      break;
    }
    if (!p.length || p.data[0] != 1 + 2 * i) {
      error = "The Ogg Vorbis headers are malformed.";
      break;
    }
    if (i != 1) {
      headers[i] = malloc(p.length);
      if (!headers[i]) {
        error = "Could not allocate the Ogg Vorbis headers.";
        break;
      }
      memcpy(headers[i], p.data, p.length);
      sizes[i] = p.length;
    }
  }
  if (!error) {
    l->vorbis = calloc(1, sizeof__wuffs_vorbis__decoder());
    if (!l->vorbis ||
        wuffs_vorbis__decoder__initialize(l->vorbis, sizeof__wuffs_vorbis__decoder(),
                                          WUFFS_VERSION, WUFFS_INITIALIZE__ALREADY_ZEROED)
            .repr) {
      error = "Could not allocate the Vorbis decoder.";
    } else if (wuffs_vorbis__decoder__configure(l->vorbis, slice(headers[0], sizes[0]),
                                                slice(headers[2], sizes[2]))
                   .repr) {
      error = "The Ogg Vorbis headers are malformed.";
    }
  }
  free(headers[0]);
  free(headers[2]);
  if (error) {
    link_close(l);
    return error;
  }
  l->rate = wuffs_vorbis__decoder__sample_rate(l->vorbis);
  l->channels = wuffs_vorbis__decoder__channels(l->vorbis);
  l->mask = wuffs_vorbis__decoder__channel_mask(l->vorbis);
  l->end_offset = c->next;
  return NULL;
}

// Above 8 channels the layout is unspecified, and FFmpeg's resampler takes
// the default layout for the count, as aac_downmix_stereo_matrix does.
static const char* link_format(const struct link* l, struct aac_downmix_matrix* matrix) {
  if (!pcm_s16_rate_supported(l->rate)) return "Playback does not support this Vorbis rate.";
  if (l->channels > CHANNELS_MAX ||
      (l->channels > 1 && !aac_downmix_stereo_matrix(l->channels, l->mask, matrix))) {
    return "Playback does not support this Vorbis channel layout.";
  }
  return NULL;
}

// The packets that complete on one page, with their block sizes (0 for a
// packet that is not audio).
struct batch {
  uint8_t* data;
  size_t length, capacity;
  size_t offsets[BATCH_MAX + 1];
  uint32_t blocks[BATCH_MAX];
  bool final[BATCH_MAX];
  uint64_t final_granule;
  unsigned count;
  uint64_t granule;
};

static bool batch_add(struct batch* b, const struct packet* p, uint32_t block) {
  if (b->count >= BATCH_MAX) return false;
  if (b->length + p->length > b->capacity) {
    size_t capacity = b->capacity ? b->capacity : 1 << 16;
    while (capacity < b->length + p->length) capacity *= 2;
    uint8_t* grown = realloc(b->data, capacity);
    if (!grown) return false;
    b->data = grown;
    b->capacity = capacity;
  }
  memcpy(b->data + b->length, p->data, p->length);
  b->offsets[b->count] = b->length;
  b->length += p->length;
  b->offsets[b->count + 1] = b->length;
  b->blocks[b->count] = block;
  b->final[b->count] = p->final;
  if (p->final) b->final_granule = p->page_granule;
  b->count++;
  return true;
}

// Read packets, from first when given, up to the first that a granule
// position times. *anchor is then the end of the batch's first audio packet,
// which only primes the decoder. The end-of-stream page's granule position
// may cut the end instead, so when it times the batch, the batch starts at
// fallback, as libvorbis starts a stream whose first audio page is also its
// last ("the spec says the end is cut, not beginning"), and as FFmpeg times
// no stream from such a page. False at the end of the stream.
static bool read_anchor(struct stream* s, struct cursor* c, const struct link* l,
                        struct batch* b, const struct packet* first, int64_t fallback,
                        int64_t* anchor, const char** error) {
  b->count = 0;
  b->length = 0;
  struct packet p;
  if (first) p = *first;
  for (bool have = first != NULL; have || next_packet(s, c, &p, error); have = false) {
    uint32_t block = wuffs_vorbis__decoder__packet_block_size(
        l->vorbis, slice(p.data, p.length));
    if (b->count == BATCH_MAX || (p.after_loss && !have)) {
      b->count = 0;  // Untimed, or after a loss: start over.
      b->length = 0;
    }
    if (!batch_add(b, &p, block)) {
      *error = "Could not allocate an Ogg page's packets.";
      return false;
    }
    if (!p.last_on_page || p.page_granule > MAX_GRANULE) continue;
    // Each packet after the first audio one ends a quarter of its and the
    // previous block sizes after it.
    int64_t end = (int64_t)p.page_granule;
    unsigned primer = b->count;
    for (unsigned i = 0; i < b->count; ++i) {
      if (b->blocks[i]) {
        primer = i;
        break;
      }
    }
    if (primer == b->count) continue;  // No audio packet yet.
    b->granule = p.page_granule;
    if (p.final) {
      *anchor = fallback;
      return true;
    }
    uint32_t next = 0;
    for (unsigned i = b->count; i-- > primer;) {
      if (!b->blocks[i]) continue;
      if (next) end -= (int64_t)(b->blocks[i] + next) / 4;
      next = b->blocks[i];
    }
    *anchor = end;
    return true;
  }
  return false;
}

// ---------------- Presentation

struct run {
  struct stream s;
  struct cursor c;
  struct link link;
  struct batch batch;
  audio_emit_pcm emit;
  audio_continue keep_going;
  void* context;
  struct aac_pcm_output out;
  unsigned layout;  // Fixed by the first link, across rate and speaker changes.
  struct aac_pcm_placement placement;
  wuffs_aac__downmixer* mono;
  uint32_t rate;
  unsigned channels;
  // Presentation positions are link positions plus offset. The output
  // counts from origin, the first presented sample's, at origin_ns, and
  // starts over when a chained link changes the rate or channels.
  int64_t offset;
  uint64_t origin;
  int64_t origin_ns;
  int64_t end;         // The presentation position after the last decoded sample.
  bool any;            // Some sample was presented.
  int64_t position;    // The link position after the last decoded packet's samples.
  int64_t target_ns;   // Seeking: present nothing that ends before this.
  uint64_t target;     // The same in the first link's samples, for the jump.
  // Seeking: held[last_held] has the samples of the last packet skipped,
  // the other held buffer those of the one before.
  bool skipping;
  unsigned last_held;
  struct held {
    int64_t start, offset;
    uint32_t from, to;
  } held_at[2];
  bool chained;        // The link's offset follows from its first timed batch.
  const char* detail;
  int64_t emitted_ns;  // The end of the last output frame emitted.
  bool silent;         // Output only moves emitted_ns on.
  int16_t pcm[FRAMES_MAX * CHANNELS_MAX];
  int16_t held[2][FRAMES_MAX * CHANNELS_MAX];
};

// Emit output, noting where it ends.
static bool track(void* context, const int16_t* pcm, size_t frames, unsigned layout,
                  int64_t pts) {
  struct run* run = context;
  int64_t end = pts + (int64_t)(frames * UINT64_C(1000000000) / AAC_PCM_SAMPLE_RATE);
  if (end > run->emitted_ns) run->emitted_ns = end;
  if (run->silent) return true;
  if (layout == run->layout) return run->emit(run->context, pcm, frames, layout, pts);
  if (run->layout != 1)
    return aac_pcm_place(&run->placement, pcm, frames, pts, run->emit, run->context);
  // A mono first link fixes the stream to the centered half-sum of the
  // same stereo samples that a stereo device would hear.
  int16_t mono[CHUNK];
  if (layout != 2 || !run->mono || frames > CHUNK || wuffs_aac__downmixer__mix(run->mono,
          wuffs_base__make_slice_u8((uint8_t*)mono, frames * 2),
          wuffs_base__make_slice_u8((uint8_t*)pcm, frames * 4)) != frames) return false;
  return run->emit(run->context, mono, frames, 1, pts);
}

static bool time_at(uint64_t position, uint32_t rate, int64_t* ns) {
  uint64_t whole = position / rate;
  if (whole > (uint64_t)(INT64_MAX / NS) - 1) return false;
  *ns = (int64_t)whole * NS + (int64_t)((position % rate) * (uint64_t)NS / rate);
  return true;
}

// Present the decoded samples [from, to) of a packet whose samples start at
// link position start.
static enum audio_decode_result present(struct run* run, const int16_t* pcm, int64_t start,
                                        uint32_t from, uint32_t to) {
  for (uint32_t done = from; done < to;) {
    uint32_t n = to - done < CHUNK ? to - done : CHUNK;
    uint64_t absolute = (uint64_t)(start + run->offset + done);
    uint64_t position = absolute - run->origin;
    int64_t begin_ns;
    if (!time_at(position, run->rate, &begin_ns) || begin_ns > INT64_MAX - run->origin_ns) {
      run->detail = "Ogg Vorbis audio exceeds the playback clock range.";
      return AUDIO_DECODE_ERROR;
    }
    enum audio_decode_result step = aac_pcm_present_s16(
        &run->out, pcm + (size_t)done * run->channels, n, position,
        run->origin_ns + begin_ns, track, run, &run->detail);
    if (step != AUDIO_DECODE_COMPLETE) return step;
    done += n;
    run->any = true;
  }
  return AUDIO_DECODE_COMPLETE;
}

// Decode one packet, whose samples start at run->position, and present those
// from link position zero on, up to the final granule on the last page.
// Seeking skips packets that end before the target, except the first that
// presents samples, which carries the origin.
static enum audio_decode_result decode_packet(struct run* run, const uint8_t* data, size_t length,
                                              bool final, uint64_t final_granule) {
  wuffs_base__status status = wuffs_vorbis__decoder__decode(
      run->link.vorbis, slice(data, length), slice(run->pcm, sizeof run->pcm));
  if (status.repr) return AUDIO_DECODE_COMPLETE;  // FFmpeg drops it too.
  uint32_t frames = wuffs_vorbis__decoder__frames(run->link.vorbis);
  int64_t start = run->position;
  run->position += frames;
  int64_t from = start < 0 ? -start : 0;
  int64_t to = frames;
  if (final && final_granule != NO_GRANULE && (int64_t)final_granule < start + to) {
    to = (int64_t)final_granule - start;
  }
  if (from >= to) return AUDIO_DECODE_COMPLETE;
  run->end = start + run->offset + to;
  int64_t end_ns;
  if (run->any && run->target_ns != INT64_MIN &&
      time_at((uint64_t)(run->end - (int64_t)run->origin), run->rate, &end_ns) &&
      end_ns <= run->target_ns - run->origin_ns) {
    // Abandon the resampled run so far: its output precedes the seek. Keep
    // the samples, which a seek past the end presents.
    run->out.active = false;
    if (!run->skipping) run->held_at[0].to = run->held_at[1].to = 0;
    run->skipping = true;
    run->last_held ^= 1;
    struct held* h = &run->held_at[run->last_held];
    *h = (struct held){start, run->offset, (uint32_t)from, (uint32_t)to};
    memcpy(run->held[run->last_held], run->pcm, (size_t)to * run->channels * sizeof *run->pcm);
    return AUDIO_DECODE_COMPLETE;
  }
  if (run->skipping) {
    run->skipping = false;
    run->out.active = false;
    run->out.restarted = true;
  }
  return present(run, run->pcm, start, (uint32_t)from, (uint32_t)to);
}

// A seek past the end presents the last samples that were skipped: the
// last packet's, after the one before when that ends where they start. A
// resampler restarts on silence, and the final output chunk must not reach
// it, as it would when the last page's granule position leaves the last
// packet fewer samples than the resampling filter's length.
static enum audio_decode_result present_held(struct run* run) {
  if (!run->skipping) return AUDIO_DECODE_COMPLETE;
  run->skipping = false;
  run->out.active = false;
  run->out.restarted = true;
  const struct held* before = &run->held_at[run->last_held ^ 1];
  const struct held* last = &run->held_at[run->last_held];
  bool both = before->from < before->to && before->start + before->offset + before->to ==
                                               last->start + last->offset + last->from;
  for (unsigned k = both ? 0 : 1; k < 2; ++k) {
    unsigned i = k ? run->last_held : run->last_held ^ 1;
    const struct held* h = &run->held_at[i];
    if (h->from >= h->to) continue;
    run->offset = h->offset;
    enum audio_decode_result step = present(run, run->held[i], h->start, h->from, h->to);
    if (step != AUDIO_DECODE_COMPLETE) return step;
  }
  return AUDIO_DECODE_COMPLETE;
}

// Reconfigure after the previous resampler has flushed. Later links may
// downmix or use a subset of the original speakers. Only the first link
// consults the endpoint, so a change of default device cannot split a chain.
static const char* open_output(struct run* run, const struct link* next,
                                struct aac_downmix_matrix* matrix) {
  unsigned n = next->channels;
  const struct aac_downmix_matrix* input = n == 1 ? NULL : matrix;
  uint32_t target = audio_pcm_mask(run->layout);
  if (n == 1 && run->layout && run->layout != 1 && !(target & 4)) {
    aac_pcm_upmix_matrix(matrix);
    input = matrix;
  }
  const char* error = run->layout
      ? aac_pcm_output_for_speakers(&run->out, next->rate, n, input, target)
      : aac_pcm_output_open(&run->out, next->rate, n, input);
  if (error) return error;
  if (!run->layout) run->layout = run->out.layout;
  if (run->layout != run->out.layout) {
    if (run->layout == 1) {
      if (!run->mono) {
        run->mono = wuffs_aac__downmixer__alloc();
        if (!run->mono || wuffs_aac__downmixer__configure(run->mono, 2, 1).repr ||
            wuffs_aac__downmixer__set_coefficient(run->mono, 0, 0, 16384).repr ||
            wuffs_aac__downmixer__set_coefficient(run->mono, 0, 1, 16384).repr)
          return "Could not initialize the Ogg chain's mono mixer.";
      }
    } else if (!aac_pcm_placement_init(&run->placement, run->out.layout, run->layout)) {
      return "Unsupported Ogg Vorbis channel layout change.";
    }
  }
  run->rate = next->rate;
  run->channels = n;
  return NULL;
}

// A supported chained link follows the last decoded sample of its predecessor.
static enum audio_decode_result switch_output(struct run* run, const struct link* next,
                                              const char** declined) {
  struct aac_downmix_matrix matrix;
  *declined = link_format(next, &matrix);
  if (*declined) return AUDIO_DECODE_COMPLETE;
  int64_t at;
  if (!time_at((uint64_t)(run->end - (int64_t)run->origin), run->rate, &at) ||
      at > INT64_MAX - run->origin_ns) {
    run->detail = "Ogg Vorbis audio exceeds the playback clock range.";
    return AUDIO_DECODE_ERROR;
  }
  // The next output follows where this one's frames end. A seek that skipped
  // its end runs its last samples silently, as a seek past the end presents
  // them, so the next output starts where it does in continuous playback.
  bool skipping = run->skipping;
  run->silent = skipping;
  enum audio_decode_result step = present_held(run);
  if (step == AUDIO_DECODE_COMPLETE) step = aac_pcm_finish(&run->out, track, run, &run->detail);
  run->silent = false;
  run->skipping = skipping;
  if (step != AUDIO_DECODE_COMPLETE) return step;
  run->detail = open_output(run, next, &matrix);
  if (run->detail) return AUDIO_DECODE_ERROR;
  run->origin_ns += at;
  // The last output's resampler ends on its own frame grid, up to a frame
  // after the samples: the next output follows it.
  if (run->origin_ns < run->emitted_ns) run->origin_ns = run->emitted_ns;
  run->out.origin_ns = run->origin_ns;
  run->origin = 0;
  run->end = 0;
  run->held_at[0].to = run->held_at[1].to = 0;  // The held samples belong to the last output.
  return AUDIO_DECODE_COMPLETE;
}

// Decode a timed batch: its first audio packet primes the decoder, which
// restarts, and ends at anchor.
static enum audio_decode_result decode_batch(struct run* run, int64_t anchor) {
  struct batch* b = &run->batch;
  wuffs_vorbis__decoder__restart(run->link.vorbis);
  run->position = anchor;
  bool primed = false;
  for (unsigned i = 0; i < b->count; ++i) {
    const uint8_t* data = b->data + b->offsets[i];
    size_t length = b->offsets[i + 1] - b->offsets[i];
    if (!primed) {
      if (!b->blocks[i]) continue;
      primed = true;
      // Its samples, if any, precede the anchor and are not presented.
      wuffs_vorbis__decoder__decode(run->link.vorbis, slice(data, length),
                                    slice(run->pcm, sizeof run->pcm));
      continue;
    }
    enum audio_decode_result step =
        decode_packet(run, data, length, b->final[i], b->final_granule);
    if (step != AUDIO_DECODE_COMPLETE) return step;
  }
  return AUDIO_DECODE_COMPLETE;
}

// After lost pages, decoding restarts with a timed batch from packet p on.
// Its timing follows the next granule position, as libvorbis and FFmpeg
// time it. The resampled run so far is finished, and a new one starts there.
static enum audio_decode_result resync(struct run* run, const struct packet* p) {
  int64_t anchor;
  const char* error = NULL;
  if (!run->skipping) {
    enum audio_decode_result step = aac_pcm_finish(&run->out, track, run, &run->detail);
    if (step != AUDIO_DECODE_COMPLETE) return step;
  }
  if (!read_anchor(&run->s, &run->c, &run->link, &run->batch, p, run->end - run->offset, &anchor,
                   &error)) {
    run->detail = error;
    return error ? AUDIO_DECODE_ERROR : AUDIO_DECODE_COMPLETE;
  }
  // Presentation never goes back.
  if (anchor < run->end - run->offset) anchor = run->end - run->offset;
  return decode_batch(run, anchor);
}

// Decode a packet, or resynchronize after lost pages.
static enum audio_decode_result next_step(struct run* run, const struct packet* p) {
  MS_TRACE(AUDIO_OGG_PACKET, p->length, p->page_granule, p->final, p->after_loss);
  if (p->after_loss) return resync(run, p);
  return decode_packet(run, p->data, p->length, p->final, p->page_granule);
}

// Decode the link from the cursor on: a timed batch, then packet by packet.
static enum audio_decode_result play_link(struct run* run) {
  int64_t anchor;
  const char* error = NULL;
  if (!read_anchor(&run->s, &run->c, &run->link, &run->batch, NULL, 0, &anchor, &error)) {
    run->detail = error;
    return error ? AUDIO_DECODE_ERROR : AUDIO_DECODE_COMPLETE;
  }
  if (run->chained) {
    // A chained stream's first sample from position zero follows the last
    // one decoded.
    run->chained = false;
    run->offset = run->end - (anchor > 0 ? anchor : 0);
  }
  enum audio_decode_result step = decode_batch(run, anchor);
  if (step != AUDIO_DECODE_COMPLETE) return step;
  struct packet p;
  while (next_packet(&run->s, &run->c, &p, &error)) {
    if (run->keep_going && !run->keep_going(run->context)) return AUDIO_DECODE_STOPPED;
    step = next_step(run, &p);
    if (step != AUDIO_DECODE_COMPLETE) return step;
  }
  if (error) {
    run->detail = error;
    return AUDIO_DECODE_ERROR;
  }
  return AUDIO_DECODE_COMPLETE;
}

// The last page of the file, which tells whether it is a single Vorbis
// stream.
static bool last_page(struct stream* s, struct page* last) {
  uint64_t from = s->size > 2 * (uint64_t)PAGE_MAX ? s->size - 2 * (uint64_t)PAGE_MAX : 0;
  struct page p;
  bool found = false;
  for (uint64_t at = from; next_page(s, at, &p); at = p.offset + p.size) {
    *last = p;
    found = true;
  }
  return found;
}

// The stream's next page from at that carries a granule position, before
// end. *chained is set if a beginning-of-stream page comes first.
static bool timed_page(struct run* run, uint64_t at, uint64_t end, struct page* p,
                       bool* chained) {
  for (; next_page(&run->s, at, p) && p->offset < end; at = p->offset + p->size) {
    if (p->type & 2) *chained = true;
    if (p->serial == run->link.serial && p->granule <= MAX_GRANULE) return true;
  }
  return false;
}

// For a file whose last page belongs to the one Vorbis stream, whose
// granule positions and page sequence numbers grow with the offset: the
// last page after the page at from whose granule is at most target, found by
// bisection and then a scan of the last span. False when the pages show a
// chained stream after all (RFC 3533 asks for a new serial number, which
// files do not always give), and then playback decodes on from the start.
static bool seek_page(struct run* run, const struct page* from, const struct page* last,
                      uint64_t target, struct page* found) {
  uint64_t low = from->offset + from->size, high = run->s.size;
  struct page lower = *from;
  bool any = false, chained = false;
  struct page p;
  for (unsigned step = 0; step < MAX_BISECT_STEPS && high - low > BISECT_SPAN; ++step) {
    if (run->keep_going && !run->keep_going(run->context)) return false;
    uint64_t middle = low + (high - low) / 2;
    bool timed = timed_page(run, middle, high, &p, &chained);
    if (chained || (timed && (p.sequence <= lower.sequence || p.sequence > last->sequence ||
                              p.granule < lower.granule || p.granule > last->granule))) {
      return false;
    }
    if (timed && p.granule <= target) {
      *found = lower = p;
      any = true;
      low = p.offset + p.size;
    } else {
      high = middle;
    }
  }
  for (uint64_t at = low; timed_page(run, at, high, &p, &chained) && p.granule <= target;
       at = p.offset + p.size) {
    if (chained || p.sequence <= lower.sequence || p.granule < lower.granule) return false;
    *found = lower = p;
    any = true;
  }
  return any && !chained;
}

// seek_page, for a page after which a page other than the last times the
// packets: the last page's granule position may cut the end.
static bool jump_page(struct run* run, const struct page* from, const struct page* last,
                      uint64_t target, struct page* found) {
  for (unsigned tries = 0; tries < 4 && seek_page(run, from, last, target, found); ++tries) {
    struct page p;
    bool chained = false;
    if (!timed_page(run, found->offset + found->size, run->s.size, &p, &chained) || chained) {
      return false;
    }
    if (!(p.type & 4)) return true;
    if (!found->granule) return false;
    target = found->granule - 1;
  }
  return false;
}

// start_ns is INT64_MIN to present every sample.
static enum audio_decode_result run_audio(FILE* source, int64_t start_ns, audio_emit_pcm emit,
                                          audio_continue keep_going, void* context,
                                          const char** detail) {
  if (keep_going && !keep_going(context)) return AUDIO_DECODE_STOPPED;
  struct run* run = calloc(1, sizeof *run);
  if (!run) {
    *detail = "Could not allocate the Ogg audio state.";
    return AUDIO_DECODE_ERROR;
  }
  run->emit = emit;
  run->keep_going = keep_going;
  run->context = context;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct page bos;
  if (!stream_open(&run->s, source)) {
    *detail = "Could not read the Ogg file.";
    goto done;
  }
  if (!find_link(&run->s, 0, &bos)) {
    *detail = "The Ogg file has no Vorbis stream.";
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  const char* error = link_open(&run->s, &run->c, &bos, &run->link);
  struct aac_downmix_matrix matrix;
  if (!error) error = link_format(&run->link, &matrix);
  if (!error) error = open_output(run, &run->link, &matrix);
  if (error) {
    *detail = error;
    goto done;
  }

  run->target_ns = INT64_MIN;
  if (start_ns != INT64_MIN && start_ns > 0) {
    uint64_t sample = (uint64_t)(start_ns / NS) * run->rate +
                      (uint64_t)(start_ns % NS) * run->rate / (uint64_t)NS;
    run->target = sample > AAC_PCM_SEEK_PREROLL_SAMPLES ? sample - AAC_PCM_SEEK_PREROLL_SAMPLES : 0;
    int64_t preroll;
    time_at(AAC_PCM_SEEK_PREROLL_SAMPLES, run->rate, &preroll);
    run->target_ns = start_ns - preroll;
  }
  struct page last;
  bool single = last_page(&run->s, &last) && last.serial == run->link.serial;
  MS_TRACE(AUDIO_OGG_SEEK, start_ns, run->target, run->rate, single);
  for (bool first_link = true;; first_link = false) {
    if (first_link) {
      // The first timed batch sets the origin; a seek in a single stream
      // then jumps to a page found by bisection.
      int64_t anchor;
      error = NULL;
      if (!read_anchor(&run->s, &run->c, &run->link, &run->batch, NULL, 0, &anchor, &error)) {
        *detail = error ? error : "The Ogg Vorbis stream has no timed audio.";
        goto done;
      }
      run->origin = anchor > 0 ? (uint64_t)anchor : 0;
      if (!time_at(run->origin, run->rate, &run->origin_ns)) {
        *detail = "Ogg Vorbis audio exceeds the playback clock range.";
        goto done;
      }
      run->out.origin_ns = run->origin_ns;
      run->end = (int64_t)run->origin;
      result = decode_batch(run, anchor);
      if (result != AUDIO_DECODE_COMPLETE) {
        *detail = run->detail;
        goto done;
      }
      // The packet that completes after the page jumped to, and the next,
      // which primes the decoder, span at most two long blocks, and end
      // before the target. A third precedes the last granule position.
      uint64_t limit = run->target;
      if (single && last.granule != NO_GRANULE && limit > last.granule) limit = last.granule;
      limit = limit > 3 * FRAMES_MAX ? limit - 3 * FRAMES_MAX : 0;
      struct page jump;
      if (run->target && single && run->position > 0 && limit > (uint64_t)run->position &&
          jump_page(run, &run->c.page, &last, limit, &jump) && jump.granule > (uint64_t)run->position) {
        MS_TRACE(AUDIO_OGG_JUMP, run->target, jump.offset, jump.size, jump.granule);
        cursor_start(&run->c, run->link.serial, jump.offset + jump.size);
        run->out.active = false;
      } else {
        struct packet p;
        while (next_packet(&run->s, &run->c, &p, &error)) {
          if (keep_going && !keep_going(context)) {
            result = AUDIO_DECODE_STOPPED;
            goto done;
          }
          result = next_step(run, &p);
          if (result != AUDIO_DECODE_COMPLETE) {
            *detail = run->detail;
            goto done;
          }
        }
        if (error) {
          *detail = error;
          result = AUDIO_DECODE_ERROR;
          goto done;
        }
        goto next_link;
      }
    }
    result = play_link(run);
    if (result != AUDIO_DECODE_COMPLETE) {
      *detail = run->detail;
      goto done;
    }
  next_link:
    // A chained stream: back to back with the samples presented so far.
    if (!find_link(&run->s, run->c.next, &bos)) break;
    struct link next;
    struct cursor saved = run->c;
    run->c.packet = NULL;
    run->c.capacity = 0;
    error = link_open(&run->s, &run->c, &bos, &next);
    free(saved.packet);
    if (!error && (next.rate != run->rate || next.channels != run->channels ||
                   next.mask != run->link.mask)) {
      result = switch_output(run, &next, &error);
      if (result != AUDIO_DECODE_COMPLETE) {
        *detail = run->detail;
        link_close(&next);
        goto done;
      }
    }
    if (error) {
      link_close(&next);
      break;
    }
    link_close(&run->link);
    run->link = next;
    run->chained = true;
  }
  result = present_held(run);
  if (result == AUDIO_DECODE_COMPLETE) {
    result = aac_pcm_finish(&run->out, track, run, &run->detail);
  }
  if (result != AUDIO_DECODE_COMPLETE) *detail = run->detail;
  if (result == AUDIO_DECODE_COMPLETE && !run->any && start_ns == INT64_MIN) {
    *detail = "The Ogg Vorbis stream presents no samples.";
    result = AUDIO_DECODE_ERROR;
  }

done:
  aac_pcm_output_close(&run->out);
  free(run->mono);
  link_close(&run->link);
  free(run->c.packet);
  free(run->batch.data);
  stream_close(&run->s);
  free(run);
  return result;
}

bool ogg_audio_detect(FILE* source) {
  int64_t here = _ftelli64(source);
  if (here < 0) return false;
  struct stream s;
  struct page p, bos;
  bool found = stream_open(&s, source) && read_page(&s, 0, &p) && (p.type & 2) &&
               find_link(&s, 0, &bos);
  stream_close(&s);
  if (_fseeki64(source, here, SEEK_SET)) return false;
  return found;
}

enum audio_decode_result ogg_play_native_audio(FILE* source, audio_emit_pcm emit,
                                               audio_continue keep_going, void* context,
                                               const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) return AUDIO_DECODE_ERROR;
  return run_audio(source, INT64_MIN, emit, keep_going, context, detail);
}

enum audio_decode_result ogg_play_native_audio_from(FILE* source, int64_t start_ns,
                                                    audio_emit_pcm emit,
                                                    audio_continue keep_going, void* context,
                                                    const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) return AUDIO_DECODE_ERROR;
  return run_audio(source, start_ns, emit, keep_going, context, detail);
}

// Each chained stream presents from its first timed sample at or after
// position zero to its last granule position, back to back, as run_audio
// plays them.
bool ogg_scan_native_audio(FILE* source, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  struct stream s;
  struct cursor c = {0};
  struct link l = {0};
  struct batch b = {0};
  struct page bos;
  bool found = false;
  // The current output's samples: from origin to total, from origin_ns on.
  uint64_t origin = 0, total = 0;
  int64_t origin_ns = 0;
  uint32_t rate = 0;
  unsigned channels = 0;
  uint64_t mask = 0;
  if (!stream_open(&s, source)) goto done;
  for (uint64_t from = 0; find_link(&s, from, &bos);) {
    if (keep_going && !keep_going(context)) {
      found = false;
      goto done;
    }
    link_close(&l);
    if (link_open(&s, &c, &bos, &l)) break;
    if (found && (l.rate != rate || l.channels != channels || l.mask != mask)) {
      struct aac_downmix_matrix matrix;
      int64_t at;
      if (link_format(&l, &matrix) || !time_at(total - origin, rate, &at) ||
          at > INT64_MAX - origin_ns) {
        break;
      }
      origin_ns += at;
      origin = total = 0;
      rate = l.rate;
      channels = l.channels;
      mask = l.mask;
    }
    int64_t anchor;
    const char* error = NULL;
    if (!read_anchor(&s, &c, &l, &b, NULL, 0, &anchor, &error)) {
      if (error || !found) break;
      from = c.next;
      continue;
    }
    uint64_t start = anchor > 0 ? (uint64_t)anchor : 0;
    uint64_t final = b.granule;
    uint64_t at = c.next;
    // Every page is read: a chained link may reuse a serial number.
    if (!wuffs_ogg__packets__ended(&c.packets)) {
      struct page p;
      for (; next_page(&s, at, &p); at = p.offset + p.size) {
        if (p.serial != l.serial) continue;
        if (p.granule <= MAX_GRANULE) final = p.granule;
        if (p.type & 4) {
          at = p.offset + p.size;
          break;
        }
      }
    }
    if (!found) {
      struct aac_downmix_matrix matrix;
      if (link_format(&l, &matrix)) break;
      rate = l.rate;
      channels = l.channels;
      mask = l.mask;
      origin = total = start;
      if (!time_at(origin, rate, &origin_ns)) break;
      *first = origin_ns;
      found = true;
    }
    if (final > start) total += final - start;
    from = at;
  }
  int64_t span;
  if (found && (!time_at(total - origin, rate, &span) || span > INT64_MAX - origin_ns)) {
    found = false;
  }
  if (found) {
    *end = origin_ns + span;
    found = *end > *first;
  }
done:
  link_close(&l);
  free(c.packet);
  free(b.data);
  stream_close(&s);
  return found;
}
