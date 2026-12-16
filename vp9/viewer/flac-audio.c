#include "flac-audio.h"

#include <stdlib.h>
#include <string.h>

// Declarations only. mp4-audio.c holds the Wuffs FLAC implementation, which
// also parses the native stream (flac/stream.wuffs), and the AAC one, and
// the video units the base.
#define WUFFS_NONMONOLITHIC
#include "wuffs-flac.c"
#include "wuffs-aac.c"
#include "flac-pcm.h"

// FFmpeg 9.0.1 plays a native FLAC file (libavformat/flacdec.c with the FLAC
// parser) as every frame's samples back to back from 0 ns: it skips one
// leading ID3v2 tag and the metadata blocks, and presents no PCM for data
// that does not parse as a frame. Here the metadata structure, seek points
// and frame sync search are parsed in Wuffs (flac/stream.wuffs), and every
// frame is decoded and checked, header CRC-8 and frame CRC-16 included, by
// the Wuffs decoder (flac/decoder.wuffs). Bytes that do not form a valid
// frame are skipped up to the next frame that decodes.

enum {
  CHUNK = AAC_PCM_CHUNK,
  ID3_HEADER = 10,
  MARKER = 4,
  BLOCK_HEADER = 4,
  STREAMINFO = 34,
  SEEK_POINT = 18,
  MAX_SEEK_POINTS = 1 << 20,
  MIN_WINDOW = 1 << 20,
  // A stream without the fLaC marker (uncommon/10 and 11 of the IETF
  // testbench, a multicast capture) is taken when two frames that decode
  // follow each other from a sync code in its first RAW_SEARCH bytes.
  RAW_SEARCH = 1 << 18,
  RAW_READ = RAW_SEARCH + (1 << 20),
  // Bisection stops once the interval is this small, then decodes forward.
  BISECT_SPAN = 1 << 16,
  MAX_BISECT_STEPS = 64,
};

static const int64_t NS = INT64_C(1000000000);

struct seek_point {
  uint64_t sample;
  uint64_t offset;  // From the first frame.
};

struct frame {
  uint64_t offset;
  uint64_t size;
  uint64_t start;  // First sample number, from the header.
  uint32_t samples;
  uint32_t rate;
  unsigned channels;
};

struct stream {
  FILE* file;
  uint64_t size;
  uint64_t audio;  // The first frame's offset.
  uint8_t streaminfo[STREAMINFO];
  uint32_t rate;
  unsigned channels;
  uint32_t depth;
  uint32_t min_block, max_block;
  uint64_t total;  // From STREAMINFO, 0 when unknown.
  struct aac_downmix_matrix matrix;
  struct seek_point* points;
  size_t point_count;
  wuffs_flac__stream_parser* parser;
  wuffs_flac__decoder* decoder;
  uint8_t* cells;  // The last decoded frame.
  size_t cells_size;
  uint8_t* window;
  size_t window_capacity;
  uint64_t window_base;
  size_t window_length;
  size_t frame_bound;    // No valid frame is longer.
  uint32_t fixed_block;  // Samples per frame number in a fixed-blocking stream.
  bool first_decoded;
  // A stream from before the blocking strategy bit (RFC 9639 appendix B.1)
  // that numbers samples, not frames, though the bit says fixed.
  bool sample_numbered;
  // The first frame's sample number, the timeline's 0. Only a stream
  // without metadata starts elsewhere, as a multicast capture does.
  uint64_t origin;
};

static bool read_at(FILE* file, uint64_t offset, void* buffer, size_t size) {
  return offset <= (uint64_t)INT64_MAX && !_fseeki64(file, (int64_t)offset, SEEK_SET) &&
         fread(buffer, 1, size, file) == size;
}

static wuffs_base__slice_u8 slice(const void* p, size_t n) {
  return wuffs_base__make_slice_u8((uint8_t*)p, n);
}

// The fLaC marker's offset, after any ID3v2 tag, or UINT64_MAX.
static uint64_t marker_offset(FILE* file, wuffs_flac__stream_parser* parser) {
  uint8_t head[ID3_HEADER] = {0};
  uint8_t marker[MARKER];
  if (!read_at(file, 0, head, sizeof head)) return UINT64_MAX;
  uint64_t at = wuffs_flac__stream_parser__id3v2_size(parser, slice(head, sizeof head));
  if (!read_at(file, at, marker, sizeof marker) ||
      wuffs_flac__stream_parser__marker(parser, slice(marker, sizeof marker)).repr) {
    return UINT64_MAX;
  }
  return at;
}

// A raw FLAC stream's first frame: the offset of a frame that decodes
// without STREAMINFO, from the header alone, directly followed by another,
// in the file's first RAW_SEARCH bytes; UINT64_MAX when there is none. A
// header that defers its rate or depth to STREAMINFO does not decode, as
// FFmpeg's decoder then declines too. On success *info holds a STREAMINFO
// for the first frame's rate, channels and depth, with block sizes 16 to
// 65535 and no total, as FFmpeg's decoder takes them from that frame.
static uint64_t raw_start(FILE* file, wuffs_flac__stream_parser* parser,
                          uint8_t info[STREAMINFO]) {
  uint64_t found = UINT64_MAX;
  if (_fseeki64(file, 0, SEEK_END)) return found;
  int64_t size = _ftelli64(file);
  size_t n = size < 0 ? 0 : (uint64_t)size < RAW_READ ? (size_t)size : RAW_READ;
  uint8_t* data = n ? malloc(n) : NULL;
  wuffs_flac__decoder* decoder = malloc(sizeof__wuffs_flac__decoder());
  uint8_t* cells = malloc((size_t)65535 * FLAC_PCM_MAX_CHANNELS * 8);
  // Containers that can carry FLAC frames back to back, in a Matroska Block
  // or an MP4 sample, are never raw streams, nor are Ogg, RIFF or ID3.
  bool container = n >= 8 && data &&
                   read_at(file, 0, data, 8) &&
                   (!memcmp(data, "\x1A\x45\xDF\xA3", 4) || !memcmp(data, "OggS", 4) ||
                    !memcmp(data, "RIFF", 4) || !memcmp(data, "ID3", 3) ||
                    !memcmp(data + 4, "ftyp", 4) || !memcmp(data + 4, "moov", 4) ||
                    !memcmp(data + 4, "mdat", 4) || !memcmp(data + 4, "free", 4) ||
                    !memcmp(data + 4, "wide", 4) || !memcmp(data + 4, "skip", 4));
  if (!container && data && decoder && cells && read_at(file, 0, data, n)) {
    size_t limit = n < RAW_SEARCH ? n : RAW_SEARCH;
    for (size_t at = 0; at < limit && found == UINT64_MAX;) {
      uint64_t index = wuffs_flac__stream_parser__find_sync(parser, slice(data + at, limit - at));
      if (index >= limit - at) break;
      at += (size_t)index;
      wuffs_base__slice_u8 work = slice(cells, (size_t)65535 * FLAC_PCM_MAX_CHANNELS * 8);
      if (!wuffs_flac__decoder__initialize(decoder, sizeof__wuffs_flac__decoder(), WUFFS_VERSION,
                                           0).repr &&
          !wuffs_flac__decoder__decode(decoder, slice(data + at, n - at), work).repr) {
        uint64_t size1 = wuffs_flac__decoder__frame_size(decoder);
        uint32_t rate = wuffs_flac__decoder__sample_rate(decoder);
        unsigned channels = wuffs_flac__decoder__channel_count(decoder);
        uint32_t depth = wuffs_flac__decoder__bit_depth(decoder);
        if (size1 < n - at &&
            !wuffs_flac__decoder__decode(decoder, slice(data + at + size1, n - at - size1),
                                         work).repr) {
          found = at;
          memset(info, 0, STREAMINFO);
          info[0] = 0, info[1] = 16, info[2] = 0xFF, info[3] = 0xFF;
          uint64_t packed = ((uint64_t)rate << 44) | ((uint64_t)(channels - 1) << 41) |
                            ((uint64_t)(depth - 1) << 36);
          for (int i = 0; i < 8; ++i) info[10 + i] = (uint8_t)(packed >> (56 - 8 * i));
        }
      }
      ++at;
    }
  }
  free(data);
  free(decoder);
  free(cells);
  return found;
}

bool flac_audio_detect(FILE* source) {
  int64_t here = _ftelli64(source);
  if (here < 0) return false;
  wuffs_flac__stream_parser* parser = malloc(sizeof__wuffs_flac__stream_parser());
  uint8_t info[STREAMINFO];
  bool found = parser &&
               !wuffs_flac__stream_parser__initialize(
                    parser, sizeof__wuffs_flac__stream_parser(), WUFFS_VERSION, 0).repr &&
               (marker_offset(source, parser) != UINT64_MAX ||
                raw_start(source, parser, info) != UINT64_MAX);
  free(parser);
  if (_fseeki64(source, here, SEEK_SET)) return false;
  return found;
}

static void stream_close(struct stream* s) {
  free(s->points);
  free(s->parser);
  free(s->decoder);
  free(s->cells);
  free(s->window);
  memset(s, 0, sizeof *s);
}

static int compare_points(const void* a, const void* b) {
  const struct seek_point* x = a;
  const struct seek_point* y = b;
  return x->sample < y->sample ? -1 : x->sample > y->sample;
}

static const char* read_seek_table(struct stream* s, uint64_t at, uint32_t length) {
  size_t count = length / SEEK_POINT;
  if (count > MAX_SEEK_POINTS) count = MAX_SEEK_POINTS;
  if (!count) return NULL;
  uint8_t* table = malloc(count * SEEK_POINT);
  s->points = malloc(count * sizeof *s->points);
  if (!table || !s->points) {
    free(table);
    return "Could not allocate the FLAC seek table.";
  }
  if (!read_at(s->file, at, table, count * SEEK_POINT)) {
    free(table);
    return "Could not read the FLAC seek table.";
  }
  for (size_t i = 0; i < count; ++i) {
    const uint8_t* p = table + i * SEEK_POINT;
    if (wuffs_flac__stream_parser__seek_point(s->parser, slice(p, SEEK_POINT)).repr ||
        wuffs_flac__stream_parser__point_is_placeholder(s->parser)) {
      continue;
    }
    s->points[s->point_count].sample = wuffs_flac__stream_parser__point_sample(s->parser);
    s->points[s->point_count].offset = wuffs_flac__stream_parser__point_offset(s->parser);
    s->point_count++;
  }
  free(table);
  // Points must ascend. A bad table only costs a verified decode, as every
  // jump is checked against the frame's own header.
  qsort(s->points, s->point_count, sizeof *s->points, compare_points);
  return NULL;
}

static const char* decode_at(struct stream* s, uint64_t pos, struct frame* f);

// Parse the metadata and configure the decoder. Returns NULL, or an error
// message; *flac reports whether the file is FLAC at all.
static const char* stream_open(struct stream* s, FILE* file, bool seek_table, bool* flac) {
  memset(s, 0, sizeof *s);
  *flac = false;
  s->file = file;
  if (_fseeki64(file, 0, SEEK_END)) return "Could not read the FLAC file.";
  int64_t size = _ftelli64(file);
  if (size < 0) return "Could not read the FLAC file.";
  s->size = (uint64_t)size;
  s->parser = malloc(sizeof__wuffs_flac__stream_parser());
  s->decoder = malloc(sizeof__wuffs_flac__decoder());
  if (!s->parser || !s->decoder ||
      wuffs_flac__stream_parser__initialize(s->parser, sizeof__wuffs_flac__stream_parser(),
                                            WUFFS_VERSION, 0).repr ||
      wuffs_flac__decoder__initialize(s->decoder, sizeof__wuffs_flac__decoder(), WUFFS_VERSION,
                                      0).repr) {
    return "Could not allocate the FLAC decoder.";
  }
  uint64_t at = marker_offset(file, s->parser);
  bool raw = at == UINT64_MAX;
  if (raw) {
    at = raw_start(file, s->parser, s->streaminfo);
    if (at == UINT64_MAX) return "This is not a FLAC file.";
    if (wuffs_flac__decoder__configure(s->decoder, slice(s->streaminfo, STREAMINFO)).repr) {
      return "The FLAC stream is malformed.";
    }
  } else {
    at += MARKER;
  }
  *flac = true;
  bool streaminfo = raw;
  while (!raw) {
    uint8_t header[BLOCK_HEADER];
    if (!read_at(file, at, header, sizeof header) ||
        wuffs_flac__stream_parser__metadata_block_header(s->parser, slice(header, sizeof header))
            .repr) {
      return "The FLAC metadata is malformed.";
    }
    at += BLOCK_HEADER;
    uint32_t type = wuffs_flac__stream_parser__block_type(s->parser);
    uint32_t length = wuffs_flac__stream_parser__block_length(s->parser);
    if (type == 0) {
      if (!read_at(file, at, s->streaminfo, sizeof s->streaminfo) ||
          wuffs_flac__decoder__configure(s->decoder, slice(s->streaminfo, STREAMINFO)).repr) {
        return "The FLAC STREAMINFO is malformed.";
      }
      streaminfo = true;
    } else if (type == 3 && seek_table && !s->points) {
      const char* error = read_seek_table(s, at, length);
      if (error) return error;
    }
    at += length;
    if (at > s->size) return "The FLAC metadata is truncated.";
    if (wuffs_flac__stream_parser__is_last_block(s->parser)) break;
  }
  if (!streaminfo) return "The FLAC metadata is malformed.";
  s->audio = at;
  s->rate = wuffs_flac__decoder__config_sample_rate(s->decoder);
  s->channels = wuffs_flac__decoder__config_channel_count(s->decoder);
  s->depth = wuffs_flac__decoder__config_bit_depth(s->decoder);
  s->min_block = wuffs_flac__decoder__config_min_block_size(s->decoder);
  s->max_block = wuffs_flac__decoder__config_max_block_size(s->decoder);
  s->total = wuffs_flac__decoder__config_total_samples(s->decoder);
  const char* unsupported = flac_pcm_format(s->rate, s->channels, s->depth, &s->matrix);
  if (unsupported) return unsupported;
  if (s->min_block == s->max_block) s->fixed_block = s->max_block;
  // Frames may change the sample rate and channel count (RFC 9639 section
  // 9), as FFmpeg follows them. The bit depth and block size still bind.
  wuffs_flac__decoder__set_options(s->decoder, 0, 1);
  // Verbatim subframes, one extra bit for a side channel, and the frame
  // header and footer bound an encoder's frames. Others are rejected.
  uint64_t bound = (uint64_t)s->max_block * FLAC_PCM_MAX_CHANNELS * (s->depth + 1) / 8 +
                   (uint64_t)FLAC_PCM_MAX_CHANNELS * 8 + 64;
  s->frame_bound = (size_t)bound;
  s->window_capacity = 2 * s->frame_bound > MIN_WINDOW ? 2 * s->frame_bound : MIN_WINDOW;
  s->window = malloc(s->window_capacity);
  s->cells_size = (size_t)s->max_block * FLAC_PCM_MAX_CHANNELS * 8;
  s->cells = malloc(s->cells_size);
  if (!s->window || !s->cells) return "Could not allocate FLAC buffers.";
  // RFC 9639 appendix B.1: before 2007, a variable block size stream had no
  // blocking strategy bit and numbered samples. Its STREAMINFO block sizes
  // differ. Confirm that from the second frame's number.
  struct frame first, second;
  if (s->min_block != s->max_block && !decode_at(s, s->audio, &first) &&
      !wuffs_flac__decoder__variable_blocking(s->decoder) && first.samples > 1 &&
      !decode_at(s, first.offset + first.size, &second) &&
      !wuffs_flac__decoder__variable_blocking(s->decoder) &&
      wuffs_flac__decoder__coded_number(s->decoder) == first.samples) {
    s->sample_numbered = true;
  }
  s->first_decoded = false;
  s->fixed_block = s->min_block == s->max_block ? s->max_block : 0;
  if (raw) {
    struct frame first;
    if (decode_at(s, s->audio, &first)) return "The FLAC stream is malformed.";
    s->origin = first.start;
    s->first_decoded = false;
    s->fixed_block = 0;
  }
  return NULL;
}

// The bytes from pos on, at least a frame's worth unless the file ends.
static const uint8_t* window_at(struct stream* s, uint64_t pos, size_t* available) {
  *available = 0;
  if (pos >= s->size) return NULL;
  uint64_t rest = s->size - pos;
  uint64_t want = rest < s->frame_bound ? rest : s->frame_bound;
  if (pos < s->window_base || pos + want > s->window_base + s->window_length) {
    size_t n = rest < s->window_capacity ? (size_t)rest : s->window_capacity;
    s->window_length = 0;
    if (!read_at(s->file, pos, s->window, n)) return NULL;
    s->window_base = pos;
    s->window_length = n;
  }
  *available = (size_t)(s->window_base + s->window_length - pos);
  return s->window + (pos - s->window_base);
}

// Decode the frame at pos into s->cells. Returns NULL or the error. A
// chained frame, the one that follows the last frame decoded, may fail only
// its CRC-16 footer and still decode, as FFmpeg's decoder ignores the
// footer. A frame found by searching must also match its footer.
static const char* decode_chained(struct stream* s, uint64_t pos, struct frame* f, bool chained) {
  size_t available;
  const uint8_t* p = window_at(s, pos, &available);
  if (!available) return "The FLAC stream ended.";
  wuffs_flac__decoder__set_options(s->decoder, chained, 1);
  wuffs_base__status status = wuffs_flac__decoder__decode(s->decoder, slice(p, available),
                                                          slice(s->cells, s->cells_size));
  if (status.repr) return status.repr;
  f->offset = pos;
  f->size = wuffs_flac__decoder__frame_size(s->decoder);
  f->samples = wuffs_flac__decoder__samples_per_channel(s->decoder);
  f->rate = wuffs_flac__decoder__sample_rate(s->decoder);
  f->channels = wuffs_flac__decoder__channel_count(s->decoder);
  uint64_t number = wuffs_flac__decoder__coded_number(s->decoder);
  if (wuffs_flac__decoder__variable_blocking(s->decoder) || s->sample_numbered) {
    f->start = number;
  } else {
    // A fixed-blocking stream numbers frames. Without equal STREAMINFO
    // block sizes, the first frame's size is the stream's.
    if (!s->fixed_block && !s->first_decoded) s->fixed_block = f->samples;
    f->start = number * (s->fixed_block ? s->fixed_block : f->samples);
  }
  f->start = f->start > s->origin ? f->start - s->origin : 0;
  s->first_decoded = true;
  return NULL;
}

static const char* decode_at(struct stream* s, uint64_t pos, struct frame* f) {
  return decode_chained(s, pos, f, false);
}

// The first frame that decodes at or after from and starts before limit.
static bool find_frame(struct stream* s, uint64_t from, uint64_t limit, struct frame* f,
                       audio_continue keep_going, void* context) {
  uint64_t pos = from;
  while (pos < limit && pos < s->size) {
    if (keep_going && !keep_going(context)) return false;
    size_t available;
    const uint8_t* p = window_at(s, pos, &available);
    if (!available) return false;
    uint64_t span = limit - pos + 1;
    size_t n = span < available ? (size_t)span : available;
    uint64_t index = wuffs_flac__stream_parser__find_sync(s->parser, slice(p, n));
    if (index >= n) {
      if (n == available && pos + n >= s->size) return false;
      pos += n > 1 ? n - 1 : 1;
      continue;
    }
    uint64_t candidate = pos + index;
    if (candidate >= limit) return false;
    if (!decode_at(s, candidate, f)) return true;
    pos = candidate + 1;
  }
  return false;
}

// ---------------- Presentation

struct run {
  struct stream s;
  audio_emit_pcm emit;
  audio_continue keep_going;
  void* context;
  // The output follows the frames' format (flac-pcm.h), from origin 0.
  struct flac_pcm_follower follow;
  struct aac_pcm_output out;
  int16_t pcm[CHUNK * FLAC_PCM_MAX_CHANNELS];
  const char* detail;
};

static bool time_at(uint64_t position, uint32_t rate, int64_t* ns) {
  return flac_pcm_time_at(position, rate, ns);
}

// Open the output for the frame's format, ending the segment before it.
// False, with run->detail, when the stream cannot go on in this format
// (flac_pcm_follow).
static bool follow_format(struct run* run, const struct frame* f, uint64_t position,
                          enum audio_decode_result* result) {
  return flac_pcm_follow(&run->follow, &run->out, f->rate, f->channels, position, result,
                         &run->detail);
}

// Present the decoded frame's samples from position on.
static enum audio_decode_result present(struct run* run, const struct frame* f,
                                        uint64_t position) {
  for (uint32_t done = 0; done < f->samples;) {
    uint32_t n = f->samples - done < CHUNK ? f->samples - done : CHUNK;
    flac_pcm_to_s16(run->s.cells, f->channels, run->s.depth, f->samples, done, n, run->pcm);
    enum audio_decode_result step =
        flac_pcm_present(&run->follow, &run->out, run->pcm, n, position + done, &run->detail);
    if (step != AUDIO_DECODE_COMPLETE) return step;
    done += n;
  }
  return AUDIO_DECODE_COMPLETE;
}

// A frame at or after the one at pos, starting at or before target, as late
// as the seek table or a bisection of the file finds. False to decode on
// from pos.
static bool seek_frame(struct run* run, uint64_t pos, uint64_t position, uint64_t target,
                       struct frame* found) {
  struct stream* s = &run->s;
  struct frame f;
  // The seek table, checked against the frame header there.
  for (size_t i = s->point_count; i-- > 0;) {
    const struct seek_point* p = &s->points[i];
    if (p->sample > target) continue;
    if (p->sample < position || p->offset > s->size - s->audio) break;
    if (!decode_at(s, s->audio + p->offset, &f) && f.start == p->sample) {
      *found = f;
      return true;
    }
    break;
  }
  // Bisection on frame headers.
  bool any = false;
  uint64_t low = pos, high = s->size;
  uint64_t span = 2 * (uint64_t)s->frame_bound > BISECT_SPAN ? 2 * (uint64_t)s->frame_bound
                                                             : BISECT_SPAN;
  for (unsigned step = 0; step < MAX_BISECT_STEPS && high > low && high - low > span; ++step) {
    uint64_t middle = low + (high - low) / 2;
    if (!find_frame(s, middle, high, &f, run->keep_going, run->context)) {
      if (run->keep_going && !run->keep_going(run->context)) return false;
      high = middle;
    } else if (f.start <= target && f.start > position) {
      low = f.offset;
      position = f.start;
      *found = f;
      any = true;
    } else {
      high = middle;
    }
  }
  return any;
}

// start_ns is INT64_MIN to present every frame.
static enum audio_decode_result run_audio(FILE* source, int64_t start_ns, audio_emit_pcm emit,
                                          audio_continue keep_going, void* context,
                                          const char** detail) {
  if (keep_going && !keep_going(context)) return AUDIO_DECODE_STOPPED;
  struct run* run = calloc(1, sizeof *run);
  if (!run) {
    *detail = "Could not allocate the FLAC audio state.";
    return AUDIO_DECODE_ERROR;
  }
  run->emit = emit;
  run->keep_going = keep_going;
  run->context = context;
  run->follow.emit = emit;
  run->follow.context = context;
  struct stream* s = &run->s;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  bool flac;
  const char* error = stream_open(s, source, start_ns != INT64_MIN, &flac);
  if (error) {
    *detail = error;
    if (!flac) result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  run->follow.depth = s->depth;

  // Decoding resumes this many samples before the requested instant.
  uint64_t target = 0;
  if (start_ns != INT64_MIN && start_ns > 0) {
    uint64_t sample = (uint64_t)(start_ns / NS) * s->rate +
                      (uint64_t)(start_ns % NS) * s->rate / (uint64_t)NS;
    target = sample > AAC_PCM_SEEK_PREROLL_SAMPLES ? sample - AAC_PCM_SEEK_PREROLL_SAMPLES : 0;
  }
  uint64_t pos = s->audio, position = 0;
  bool first = true, skipped = false, pending = false;
  struct frame f, held = {0};
  while (pos < s->size) {
    if (keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    if (decode_chained(s, pos, &f, !first)) {
      // Skip to the next frame that decodes, as FFmpeg's parser does.
      if (!find_frame(s, pos + 1, s->size, &f, keep_going, context)) {
        if (keep_going && !keep_going(context)) {
          result = AUDIO_DECODE_STOPPED;
          goto done;
        }
        if (first) {
          *detail = "No valid FLAC frame follows the metadata.";
          goto done;
        }
        break;
      }
    }
    if (!first && target > position + f.samples) {
      // Seeking: frames that end before the resumption are not presented,
      // but the output follows their format, so that each segment starts
      // where continuous decoding starts it.
      run->out.active = false;
      if (!follow_format(run, &f, position, &result)) {
        if (result == AUDIO_DECODE_COMPLETE) break;
        *detail = run->detail;
        goto done;
      }
      if (!skipped) {
        skipped = true;
        struct frame jump;
        // A jump is taken only to a frame in the segment's format: one in
        // another shows a change before it, whose position only decoding
        // on finds.
        if (seek_frame(run, f.offset + f.size, position + f.samples, target, &jump) &&
            jump.rate == run->follow.rate && jump.channels == run->follow.channels) {
          // Decode the frame found there again, as the search went on.
          pos = jump.offset;
          position = jump.start;
          continue;
        }
      }
      held = f;
      pending = true;
      pos = f.offset + f.size;
      position += f.samples;
      continue;
    }
    if (skipped) {
      run->out.active = false;
      run->out.restarted = true;
      skipped = false;
    }
    pending = false;
    if (!follow_format(run, &f, position, &result)) {
      if (result != AUDIO_DECODE_COMPLETE || first) {
        if (result == AUDIO_DECODE_COMPLETE) result = AUDIO_DECODE_ERROR;
        *detail = run->detail;
        goto done;
      }
      break;  // Play what came before the change.
    }
    result = present(run, &f, position);
    if (result != AUDIO_DECODE_COMPLETE) {
      *detail = run->detail;
      goto done;
    }
    first = false;
    pos = f.offset + f.size;
    position += f.samples;
  }
  if (pending) {
    // A seek past the end still presents the final frame.
    if (decode_at(s, held.offset, &f)) {
      *detail = "Could not decode the final FLAC frame.";
      result = AUDIO_DECODE_ERROR;
      goto done;
    }
    run->out.active = false;
    run->out.restarted = true;
    if (!follow_format(run, &f, position - f.samples, &result)) {
      if (result == AUDIO_DECODE_COMPLETE) result = AUDIO_DECODE_ERROR;
      *detail = run->detail;
      goto done;
    }
    result = present(run, &f, position - f.samples);
    if (result != AUDIO_DECODE_COMPLETE) {
      *detail = run->detail;
      goto done;
    }
  }
  result = flac_pcm_finish(&run->follow, &run->out, &run->detail);
  if (result != AUDIO_DECODE_COMPLETE) *detail = run->detail;

done:
  aac_pcm_output_close(&run->out);
  stream_close(s);
  free(run);
  return result;
}

enum audio_decode_result flac_play_native_audio(FILE* source, audio_emit_pcm emit,
                                                audio_continue keep_going, void* context,
                                                const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) return AUDIO_DECODE_ERROR;
  return run_audio(source, INT64_MIN, emit, keep_going, context, detail);
}

enum audio_decode_result flac_play_native_audio_from(FILE* source, int64_t start_ns,
                                                     audio_emit_pcm emit,
                                                     audio_continue keep_going, void* context,
                                                     const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) return AUDIO_DECODE_ERROR;
  return run_audio(source, start_ns, emit, keep_going, context, detail);
}

bool flac_scan_native_audio(FILE* source, audio_continue keep_going, void* context,
                            int64_t* first, int64_t* end) {
  struct stream s;
  bool flac, found = false;
  const char* error = stream_open(&s, source, false, &flac);
  struct frame f, last = {0};
  if (!error && (!decode_at(&s, s.audio, &f) ||
                 find_frame(&s, s.audio + 1, s.size, &f, keep_going, context))) {
    last = f;
    found = true;
    // The last frame: chain from the first that decodes near the end.
    uint64_t tail = 2 * (uint64_t)s.frame_bound + BISECT_SPAN;
    uint64_t from = s.size - s.audio > tail ? s.size - tail : s.audio;
    uint64_t pos = from;
    while (find_frame(&s, pos, s.size, &f, keep_going, context)) {
      if (f.start >= last.start) last = f;
      pos = f.offset + f.size;
    }
    if (keep_going && !keep_going(context)) found = false;
  }
  uint64_t samples = last.start + last.samples;
  if (found && samples < s.total && last.offset == s.audio && s.size - s.audio > 2 * s.frame_bound) {
    samples = s.total;  // No frame found near the end of a long stream.
  }
  if (found && (!time_at(samples, s.rate, end) || !samples)) found = false;
  if (found) *first = 0;
  stream_close(&s);
  return found;
}

int flac_audio_md5(FILE* source, audio_continue keep_going, void* context) {
  struct stream s = {0};
  bool flac;
  int result = FLAC_MD5_UNCHECKED;
  wuffs_flac__md5* md5 = malloc(sizeof__wuffs_flac__md5());
  if (!md5 || wuffs_flac__md5__initialize(md5, sizeof__wuffs_flac__md5(), WUFFS_VERSION, 0).repr ||
      stream_open(&s, source, false, &flac)) {
    free(md5);
    stream_close(&s);
    return result;
  }
  wuffs_flac__md5__begin(md5);
  uint64_t pos = s.audio, position = 0;
  struct frame f;
  bool ok = true;
  while (ok && pos < s.size) {
    if (keep_going && !keep_going(context)) {
      ok = false;
      break;
    }
    // Every frame must decode in sequence, footer checksums included, with
    // the STREAMINFO format. Trailing bytes after the last frame, such as an
    // ID3v1 tag, end the stream.
    if (decode_at(&s, pos, &f)) {
      uint64_t rest = s.size - pos;
      ok = position == s.total || (!s.total && rest <= 128);
      break;
    }
    if (f.start != position || f.rate != s.rate || f.channels != s.channels) {
      ok = false;
      break;
    }
    wuffs_flac__md5__update_frame(md5, slice(s.cells, s.cells_size), f.channels, f.samples,
                                  s.depth);
    pos = f.offset + f.size;
    position += f.samples;
  }
  if (ok && (!s.total || position == s.total)) {
    wuffs_flac__md5__finish(md5);
    uint32_t compared = wuffs_flac__md5__compare(md5, slice(s.streaminfo + 18, 16));
    result = compared == 2 ? FLAC_MD5_UNKNOWN : compared == 1 ? FLAC_MD5_MATCH : FLAC_MD5_MISMATCH;
  }
  free(md5);
  stream_close(&s);
  return result;
}
