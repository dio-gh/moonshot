#include "mp3-audio.h"
#include "moon-trace.h"

#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// Declarations only. mp4-audio.c holds the Wuffs MP3 and AAC
// implementations, which the MP4 and Matroska adapters share, and the video
// units the base.
#define WUFFS_NONMONOLITHIC
#include "wuffs-mp3.c"
#include "wuffs-sniff.c"
#include "wuffs-aac.c"
#include "aac-pcm.h"

bool mp3_audio_ffmpeg_rounding = false;

// FFmpeg 9.0.1 reads a standalone MP3 file in three layers, which this
// file follows:
//  - libavformat/mp3dec.c skips the ID3v2 tags, parses the first frame's
//    Xing, Info, VBRI and LAME tags, skipping that frame when it holds a
//    tag, then skips junk up to two consecutive frames of one stream within
//    64 KiB. The LAME delay and padding become the decoder's start skip
//    (delay + 529 samples) and an end discard (from frames * spf - padding
//    + 529 to frames * spf, by packet timestamp).
//  - libavcodec/mpegaudio_parser.c cuts packets from each frame's end to
//    the next frame's end, so bytes between frames lead the next packet.
//  - libavcodec/mpegaudiodec_template.c skips a packet's leading zero bytes,
//    drops a packet that starts with "TAG", and fails a packet that does not
//    then start with a frame header: such a frame is lost.
// The parsing is in Wuffs (mp3/stream.wuffs and the decoder's header
// checks). Frames of another sampling frequency or channel count than the
// first decoded frame are dropped (FFmpeg would reconfigure its output).

enum {
  CHUNK = AAC_PCM_CHUNK,
  ID3_HEADER = 10,
  INFO_BYTES = 2048,
  RESYNC_SPAN = 64 * 1024,
  WINDOW = 1 << 20,
  SEEK_WINDOW = 256 * 1024,
  MAX_FRAME = 4096,
  WARM_FRAMES = 8,
  MAX_SAMPLES = 1152,
  SEEK_INTERVAL = 128,
  SEEK_POINTS = 4096,
};

static const int64_t NS = INT64_C(1000000000);

// State immediately before packet index, once the leading skip is spent.
// These are header-walk counts. A seek still decodes its origin and all
// required reservoir and synthesis warm-up packets.
struct header_point {
  uint64_t index, pos, pts, presented;
};

struct mp3_seek_table {
  SRWLOCK lock;
  unsigned count;
  struct header_point points[SEEK_POINTS];
};

struct stream {
  FILE* file;
  uint32_t layer, rate, channels;
  uint64_t size;
  uint64_t audio;  // The parser's first byte.
  uint32_t start_skip;
  uint64_t first_discard, last_discard;  // Packet sample positions.
  wuffs_mp3__decoder* decoder;
  uint8_t* window;
  uint64_t window_base;
  size_t window_length;
  struct mp3_seek_table* table;
  bool tried_table, read_failed, short_read;
};

// One packet as FFmpeg's parser cuts it.
struct packet {
  uint64_t offset;  // The packet's first byte.
  uint64_t frame;   // The frame header's offset.
  uint32_t size;    // The frame's length, from its header.
  uint32_t samples;
  uint32_t header;
  bool decodable;  // Only zero bytes precede the header.
  bool tag;        // Starts with "TAG": dropped without an error.
};

static wuffs_base__slice_u8 slice(const void* p, size_t n) {
  return wuffs_base__make_slice_u8((uint8_t*)p, n);
}

static bool read_at(FILE* file, uint64_t offset, void* buffer, size_t size) {
  return offset <= (uint64_t)INT64_MAX && !_fseeki64(file, (int64_t)offset, SEEK_SET) &&
         fread(buffer, 1, size, file) == size;
}

// The bytes from pos on, at least MAX_FRAME unless the file ends.
static const uint8_t* window_at(struct stream* s, uint64_t pos, size_t* available) {
  *available = 0;
  if (pos >= s->size) return NULL;
  uint64_t rest = s->size - pos;
  uint64_t want = rest < MAX_FRAME ? rest : MAX_FRAME;
  if (pos < s->window_base || pos + want > s->window_base + s->window_length) {
    // At probes and jumps read a smaller first window. A long header
    // walk or ordinary playback then uses the full sequential window.
    size_t limit = s->short_read && s->size > WINDOW ? SEEK_WINDOW : WINDOW;
    s->short_read = false;
    size_t n = rest < limit ? (size_t)rest : limit;
    s->window_length = 0;
    if (!read_at(s->file, pos, s->window, n)) {
      s->read_failed = true;
      return NULL;
    }
    s->window_base = pos;
    s->window_length = n;
  }
  *available = (size_t)(s->window_base + s->window_length - pos);
  return s->window + (pos - s->window_base);
}

static uint32_t header_at(struct stream* s, uint64_t pos, uint32_t* header) {
  size_t available;
  const uint8_t* p = window_at(s, pos, &available);
  *header = wuffs_mp3__decoder__header_at(s->decoder, slice(p, available), 0);
  return wuffs_mp3__decoder__header_frame_size(s->decoder, *header);
}

static void stream_close(struct stream* s) {
  free(s->decoder);
  free(s->window);
  memset(s, 0, sizeof *s);
}

// After the ID3v2 tags (FFmpeg reads one after another).
static uint64_t skip_id3v2(struct stream* s) {
  uint64_t at = 0;
  for (;;) {
    uint8_t head[ID3_HEADER];
    if (at > s->size || s->size - at < ID3_HEADER) return at;
    if (!read_at(s->file, at, head, sizeof head)) {
      s->read_failed = true;
      return at;
    }
    uint64_t length = wuffs_mp3__decoder__id3v2_size(s->decoder, slice(head, sizeof head));
    if (!length) return at;
    at += length;
  }
}

// The resynchronization of mp3_read_header: the first offset within 64 KiB
// whose frame is followed by a frame of the same stream, else from itself.
static uint64_t resync(struct stream* s, uint64_t from) {
  for (uint64_t i = 0; i < RESYNC_SPAN && from + i < s->size; ++i) {
    uint32_t header, next;
    uint32_t size = header_at(s, from + i, &header);
    if (size && header_at(s, from + i + size, &next) &&
        wuffs_mp3__decoder__same_stream(s->decoder, header, next)) {
      return from + i;
    }
  }
  return from;
}

// A nonzero layer identifies MPEG audio, including unsupported Layer I.
static const char* stream_open(struct stream* s, FILE* file) {
  memset(s, 0, sizeof *s);
  s->file = file;
  if (_fseeki64(file, 0, SEEK_END)) return "Could not read the MPEG audio file.";
  int64_t size = _ftelli64(file);
  if (size < 0) return "Could not read the MPEG audio file.";
  s->size = (uint64_t)size;
  s->decoder = malloc(sizeof__wuffs_mp3__decoder());
  s->window = malloc(WINDOW);
  if (!s->decoder || !s->window ||
      wuffs_mp3__decoder__initialize(s->decoder, sizeof__wuffs_mp3__decoder(), WUFFS_VERSION, 0)
          .repr) {
    return "Could not allocate the MPEG audio decoder.";
  }
  wuffs_mp3__decoder__set_ffmpeg_rounding(s->decoder, mp3_audio_ffmpeg_rounding);
  uint64_t at = skip_id3v2(s);
  s->short_read = true;
  size_t available;
  const uint8_t* p = window_at(s, at, &available);
  if (available >= 4) {
    size_t n = available < INFO_BYTES ? available : INFO_BYTES;
    uint64_t rest = s->size - at - 4;
    wuffs_mp3__decoder__parse_info(s->decoder, slice(p, n), rest);
    s->start_skip = wuffs_mp3__decoder__info_start_skip(s->decoder);
    uint64_t frames = wuffs_mp3__decoder__info_frames(s->decoder);
    uint32_t spf = wuffs_mp3__decoder__info_samples(s->decoder);
    if (frames) {
      s->last_discard = frames * spf;
      s->first_discard = s->last_discard + 529 - wuffs_mp3__decoder__info_end_pad(s->decoder);
    }
    if (wuffs_mp3__decoder__info_skip_frame(s->decoder)) {
      uint32_t header;
      at += header_at(s, at, &header);
    }
  }
  s->audio = resync(s, at);
  uint32_t header, next;
  uint32_t first = header_at(s, s->audio, &header);
  if (!first || !header_at(s, s->audio + first, &next) ||
      !wuffs_mp3__decoder__same_stream(s->decoder, header, next)) {
    return "Could not identify an MPEG audio stream.";
  }
  s->layer = wuffs_mp3__decoder__header_layer(s->decoder, header);
  if (s->layer != 2 && s->layer != 3) return "MPEG audio Layer I is unsupported.";
  s->rate = wuffs_mp3__decoder__header_sample_rate(s->decoder, header);
  s->channels = wuffs_mp3__decoder__header_channels(s->decoder, header);
  return NULL;
}

static unsigned detect_layer(FILE* source) {
  int64_t here = _ftelli64(source);
  if (here < 0) return 0;
  uint8_t prefix[WUFFS_SNIFF__MAX_PREFIX];
  unsigned layer = 0;
  // A container can itself hold consecutive MPEG audio frames near the start.
  size_t n = _fseeki64(source, 0, SEEK_SET) ? 0 : fread(prefix, 1, sizeof prefix, source);
  if (n >= 8 && !(wuffs_sniff__prefix(slice(prefix, n)) & WUFFS_SNIFF__SKIP_MP3_AAC)) {
    struct stream s;
    stream_open(&s, source);
    layer = s.layer;
    stream_close(&s);
  }
  if (_fseeki64(source, here, SEEK_SET)) return 0;
  return layer;
}

unsigned mpeg_audio_layer(FILE* source) {
  unsigned layer = detect_layer(source);
  return layer == 2 || layer == 3 ? layer : 0;
}

bool mp3_audio_detect(FILE* source) {
  return detect_layer(source) != 0;
}

// The packet that starts at pos, as mpegaudio_parser.c cuts it. False at the
// end of the file.
static bool next_packet(struct stream* s, uint64_t pos, struct packet* k) {
  memset(k, 0, sizeof *k);
  if (pos >= s->size) return false;
  k->offset = pos;
  k->decodable = true;
  uint64_t at = pos;
  size_t available = 0;
  const uint8_t* p = window_at(s, pos, &available);
  k->tag = wuffs_mp3__decoder__starts_id3v1(s->decoder, slice(p, available)) != 0;
  for (;;) {
    p = window_at(s, at, &available);
    if (available < 4) {
      // No frame header before the end: a packet of junk.
      k->frame = s->size;
      k->size = 0;
      k->decodable = false;
      return true;
    }
    // The Wuffs scan finds the next frame header in the window and reports
    // junk before it.
    uint64_t found = wuffs_mp3__decoder__find_frame(s->decoder, slice(p, available));
    uint64_t offset = found & ~(UINT64_C(1) << 63);
    if (found >> 63) k->decodable = false;
    if (offset < available - 3) {
      uint32_t header = wuffs_mp3__decoder__header_at(s->decoder, slice(p, available), offset);
      k->frame = at + offset;
      k->size = wuffs_mp3__decoder__header_frame_size(s->decoder, header);
      k->header = header;
      k->samples = wuffs_mp3__decoder__header_samples(s->decoder, header);
      // Layer II requires a complete frame. Use one decision for duration,
      // seeking and playback, before the decoder touches synthesis history.
      if (s->layer == 2 &&
          (k->size > s->size - k->frame ||
           wuffs_mp3__decoder__header_layer(s->decoder, header) != 2 ||
           wuffs_mp3__decoder__header_sample_rate(s->decoder, header) != s->rate ||
           wuffs_mp3__decoder__header_channels(s->decoder, header) != s->channels)) {
        k->decodable = false;
      }
      return true;
    }
    at += offset;
  }
}

static uint64_t packet_end(const struct stream* s, const struct packet* k) {
  uint64_t end = k->frame + k->size;
  return end < s->size ? end : s->size;
}

// Only the viewer's pinned open file can retain points across workers.
// Keep a bounded prefix (over three hours at 48 kHz). When full, continue
// walking from its last covered point. No I/O under the publication lock.
static void remember(struct stream* s, struct header_point point) {
  if (!point.presented || point.pos >= s->size || s->read_failed) return;
  if (!s->table && !s->tried_table) {
    s->tried_table = true;
    struct mp3_seek_table* own = calloc(1, sizeof *own);
    s->table = aac_history_mp3(s->file, &own);
    free(own);
  }
  struct mp3_seek_table* table = s->table;
  if (!table) return;
  AcquireSRWLockExclusive(&table->lock);
  unsigned n = table->count;
  if (n < SEEK_POINTS && (!n || (table->points[n - 1].index < point.index &&
                                 table->points[n - 1].presented <= point.presented))) {
    table->points[table->count++] = point;
  }
  ReleaseSRWLockExclusive(&table->lock);
}

static struct header_point prior_point(struct stream* s, uint64_t limit) {
  struct header_point point = {0};
  if (!limit || s->read_failed) return point;
  struct mp3_seek_table* table = s->table = aac_history_mp3(s->file, NULL);
  if (!table) return point;
  AcquireSRWLockShared(&table->lock);
  unsigned lo = 0, hi = table->count;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    if (table->points[mid].presented <= limit) lo = mid + 1;
    else hi = mid;
  }
  if (lo) point = table->points[lo - 1];
  ReleaseSRWLockShared(&table->lock);
  return point;
}

// ---------------- Presentation

struct run {
  struct stream s;
  audio_emit_pcm emit;
  audio_continue keep_going;
  void* context;
  struct aac_pcm_output out;
  uint32_t rate;
  unsigned channels;
  uint8_t pcm[WUFFS_MP3__DECODER_DST_BYTES_MAX];
  int16_t samples[MAX_SAMPLES * 2];
  const char* detail;
};

static bool time_at(uint64_t position, uint32_t rate, int64_t* ns) {
  uint64_t whole = position / rate;
  if (whole > (uint64_t)(INT64_MAX / NS) - 1) return false;
  *ns = (int64_t)whole * NS + (int64_t)((position % rate) * (uint64_t)NS / rate);
  return true;
}

// Decode the packet's frame. Returns its sample count per channel, or 0
// when FFmpeg presents nothing for it.
static uint32_t decode_packet(struct run* run, const struct packet* k) {
  struct stream* s = &run->s;
  if (!k->decodable || k->tag || !k->size) return 0;
  size_t available;
  const uint8_t* p = window_at(s, k->frame, &available);
  if (available < 4) return 0;
  size_t n = available < k->size ? available : k->size;
  wuffs_base__slice_u8 dst = slice(run->pcm, sizeof run->pcm);
  wuffs_base__status status = s->layer == 2
      ? wuffs_mp3__decoder__decode_layer2(s->decoder, slice(p, n), dst)
      : wuffs_mp3__decoder__decode(s->decoder, slice(p, n), dst);
  if (status.repr) return 0;
  uint32_t rate = wuffs_mp3__decoder__sample_rate(s->decoder);
  unsigned channels = wuffs_mp3__decoder__channels(s->decoder);
  if (run->rate && (rate != run->rate || channels != run->channels)) return 0;
  uint32_t samples = wuffs_mp3__decoder__samples(s->decoder);
  for (size_t i = 0; i < (size_t)samples * channels; ++i) {
    run->samples[i] = (int16_t)(uint16_t)(run->pcm[2 * i] | (run->pcm[2 * i + 1] << 8));
  }
  return samples;
}

// Present frames [from, to) of the decoded frame at position.
static enum audio_decode_result present(struct run* run, uint32_t from, uint32_t to,
                                        uint64_t position) {
  for (uint32_t done = from; done < to;) {
    uint32_t n = to - done < CHUNK ? to - done : CHUNK;
    int64_t begin_ns;
    if (!time_at(position, run->rate, &begin_ns)) {
      run->detail = "MPEG audio exceeds the playback clock range.";
      return AUDIO_DECODE_ERROR;
    }
    enum audio_decode_result step = aac_pcm_present_s16(
        &run->out, run->samples + (size_t)done * run->channels, n, position, begin_ns,
        run->emit, run->context, &run->detail);
    if (step != AUDIO_DECODE_COMPLETE) return step;
    done += n;
    position += n;
  }
  return AUDIO_DECODE_COMPLETE;
}

// The kept part [*from, *to) of a decoded frame: the start skip counts
// decoded samples, the end discard packet timestamps.
static void kept(struct run* run, uint64_t* skip, uint64_t pts, uint32_t samples,
                 uint32_t* from, uint32_t* to) {
  const struct stream* s = &run->s;
  *from = 0;
  *to = samples;
  if (*skip) {
    uint64_t n = *skip < samples ? *skip : samples;
    *from = (uint32_t)n;
    *skip -= n;
  }
  uint64_t end = pts + samples;
  if (s->last_discard && end >= s->first_discard && pts < s->last_discard) {
    uint64_t discard = end - s->first_discard;
    if (discard > samples) discard = samples;
    *to = samples - (uint32_t)discard;
  }
  if (*to < *from) *to = *from;
}

// start_ns is INT64_MIN to present every frame.
static enum audio_decode_result run_audio(FILE* source, int64_t start_ns, audio_emit_pcm emit,
                                          audio_continue keep_going, void* context,
                                          const char** detail) {
  if (keep_going && !keep_going(context)) return AUDIO_DECODE_STOPPED;
  struct run* run = calloc(1, sizeof *run);
  if (!run) {
    *detail = "Could not allocate the MPEG audio state.";
    return AUDIO_DECODE_ERROR;
  }
  run->emit = emit;
  run->keep_going = keep_going;
  run->context = context;
  struct stream* s = &run->s;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  const char* error = stream_open(s, source);
  if (error) {
    *detail = error;
    if (!s->layer) result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }

  // Seeking: the packet index of the first frame to present, from a walk of
  // the headers that counts the samples each would present.
  uint64_t target = 0, present_from = 0, warm_from = 0;
  MS_TRACE(AUDIO_MPEG_RAW, start_ns, s->layer, s->rate, s->audio);
  struct header_point origin = {0}, jump = {0};
  if (start_ns != INT64_MIN && start_ns > 0) {
    struct packet k;
    uint32_t rate = s->rate;
    if (rate) {
      uint64_t sample = (uint64_t)(start_ns / NS) * rate +
                        (uint64_t)(start_ns % NS) * rate / (uint64_t)NS;
      target = sample > AAC_PCM_SEEK_PREROLL_SAMPLES ? sample - AAC_PCM_SEEK_PREROLL_SAMPLES : 0;
    }
    uint64_t pos = s->audio, presented = 0, skip = s->start_skip, pts = 0, index = 0;
    // At most MAX_SAMPLES kept samples per packet. Reserving this much
    // distance guarantees at least WARM_FRAMES packets before the target.
    uint64_t limit = target > WARM_FRAMES * MAX_SAMPLES ? target - WARM_FRAMES * MAX_SAMPLES : 0;
    while (target && next_packet(s, pos, &k)) {
      if (!(index & 1023)) MS_TRACE(AUDIO_MPEG_SCAN, index, pos, presented, target);
      if (keep_going && !keep_going(context)) {
        result = AUDIO_DECODE_STOPPED;
        goto done;
      }
      uint32_t from = 0, to = 0;
      if (k.decodable && !k.tag && k.size) kept(run, &skip, pts, k.samples, &from, &to);
      if (presented + (to - from) > target) {
        present_from = index;
        break;
      }
      if (to > from) warm_from = index;
      presented += to - from;
      pts += k.samples;
      pos = packet_end(s, &k);
      index++;
      if (!origin.index && presented) {
        origin = (struct header_point){index, pos, pts, presented};
        jump = prior_point(s, limit);
        if (jump.index > index) {
          s->short_read = true;
          index = jump.index;
          pos = jump.pos;
          pts = jump.pts;
          presented = jump.presented;
        }
      } else if (!(index % SEEK_INTERVAL) && presented) {
        struct header_point point = {index, pos, pts, presented};
        remember(s, point);
        if (presented <= limit) jump = point;
      }
    }
  }

  // Layer II needs the last complete frame to refill all 16 synthesis
  // slots. The optional fixed-point oracle carries a rounding remainder
  // across frames, so it must run from the beginning for an exact seek.
  if (s->layer == 3) {
    warm_from = present_from > WARM_FRAMES ? present_from - WARM_FRAMES : 0;
  } else if (mp3_audio_ffmpeg_rounding) {
    warm_from = 0;
  }

  uint64_t pos = s->audio, position = 0, skip = s->start_skip, pts = 0, index = 0;
  s->short_read = present_from != 0;
  MS_TRACE(AUDIO_MPEG_SEEK, target, present_from, warm_from, jump.index);
  bool first = true, skipped = false, gap = false;
  struct packet k;
  while (next_packet(s, pos, &k)) {
    if (keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    pos = packet_end(s, &k);
    uint64_t current = index++;
    MS_TRACE(AUDIO_MPEG_FRAME, current, k.frame, k.size, k.decodable);
    // The first presented frame carries the track origin. Frames before the
    // seek are skipped without decoding, except the last few, which restore
    // the bit reservoir, IMDCT overlap and synthesis window.
    bool show = first || current >= present_from;
    bool warm = !show && current >= warm_from;
    uint32_t samples = 0, from = 0, to = 0;
    if (show || warm) {
      if (gap) wuffs_mp3__decoder__flush(s->decoder);
      gap = false;
      samples = decode_packet(run, &k);
    } else {
      gap = true;
      if (k.decodable && !k.tag && k.size) samples = k.samples;
    }
    if (samples) kept(run, &skip, pts, samples, &from, &to);
    pts += k.samples;
    if (!show || to <= from) {
      if (!show && to > from) skipped = true;
      position += to - from;
      continue;
    }
    if (!run->rate) {
      run->rate = wuffs_mp3__decoder__sample_rate(s->decoder);
      run->channels = wuffs_mp3__decoder__channels(s->decoder);
      error = aac_pcm_output_open(&run->out, run->rate, run->channels, NULL);
      if (error) {
        *detail = error;
        goto done;
      }
      run->out.origin_ns = 0;
    }
    if (skipped) {
      run->out.active = false;
      run->out.restarted = true;
      skipped = false;
    }
    result = present(run, from, to, position);
    if (result != AUDIO_DECODE_COMPLETE) {
      *detail = run->detail;
      goto done;
    }
    first = false;
    position += to - from;
    // Do not walk the skipped headers twice. A damaged leading frame may
    // decode differently from its header. In that case retain the ordinary
    // second walk with the decoder's actual skip and sample counts.
    if (index == origin.index && pos == origin.pos && pts == origin.pts &&
        position == origin.presented && !skip && !s->read_failed &&
        jump.index > index && jump.index <= warm_from) {
      MS_TRACE(AUDIO_MPEG_JUMP, index, jump.index, jump.pos, jump.presented);
      gap = true;
      skipped = jump.presented > position;
      s->short_read = true;
      pos = jump.pos;
      pts = jump.pts;
      index = jump.index;
      position = jump.presented;
    }
  }
  if (first) {
    *detail = "No MPEG audio frame decodes.";
    result = AUDIO_DECODE_ERROR;
    goto done;
  }
  result = aac_pcm_finish(&run->out, emit, context, &run->detail);
  if (result != AUDIO_DECODE_COMPLETE) *detail = run->detail;

done:
  aac_pcm_output_close(&run->out);
  stream_close(s);
  free(run);
  return result;
}

enum audio_decode_result mp3_play_native_audio(FILE* source, audio_emit_pcm emit,
                                               audio_continue keep_going, void* context,
                                               const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) return AUDIO_DECODE_ERROR;
  return run_audio(source, INT64_MIN, emit, keep_going, context, detail);
}

enum audio_decode_result mp3_play_native_audio_from(FILE* source, int64_t start_ns,
                                                    audio_emit_pcm emit,
                                                    audio_continue keep_going, void* context,
                                                    const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) return AUDIO_DECODE_ERROR;
  return run_audio(source, start_ns, emit, keep_going, context, detail);
}

bool mp3_scan_native_audio(FILE* source, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  struct run* run = calloc(1, sizeof *run);
  if (!run) return false;
  struct stream* s = &run->s;
  bool found = false;
  uint32_t rate = 0;
  uint64_t presented = 0;
  if (!stream_open(s, source)) {
    uint64_t pos = s->audio, skip = s->start_skip, pts = 0, index = 0;
    bool compatible = true;
    struct packet k;
    while (next_packet(s, pos, &k)) {
      if (keep_going && !keep_going(context)) break;
      uint32_t from = 0, to = 0;
      if (k.decodable && !k.tag && k.size) {
        uint32_t r = wuffs_mp3__decoder__header_sample_rate(s->decoder, k.header);
        if (wuffs_mp3__decoder__header_layer(s->decoder, k.header) == s->layer) {
          if (!rate) rate = r;
          if (r == rate) kept(run, &skip, pts, k.samples, &from, &to);
          else compatible = false;
        } else compatible = false;
      }
      presented += to - from;
      pts += k.samples;
      pos = packet_end(s, &k);
      // The extent ignores other layers/rates, while the seek pass counts
      // their headers. Only share the prefix where the two walks agree.
      ++index;
      if (compatible && !(index % SEEK_INTERVAL)) {
        remember(s, (struct header_point){index, pos, pts, presented});
      }
    }
    found = rate && presented && (!keep_going || keep_going(context)) &&
            time_at(presented, rate, end);
  }
  if (found) *first = 0;
  stream_close(s);
  free(run);
  return found;
}
