#include "mkv-audio.h"
#include "moon-trace.h"
#include "player-stage.h"
#include "video-file.h"
#include "../../ebml/matroska_avc_aac.h"
#include "../../ebml/matroska_cluster_seek.h"
#include "../../ebml/matroska_content.h"
#include "../../ebml/viewer_language.h"
#ifdef VIEWER_VIDEO_TRACKS
#include "../../ebml/viewer_select.h"
#endif
#include "../../opus/native_opus.h"
#include "../../opus/opus_speaker_layout.h"

#include <intrin.h>
#include <stdlib.h>
#include <string.h>

// This unit holds the viewer's Wuffs Vorbis implementation. The AAC, AC-3,
// FLAC and TrueHD implementations, which aac-pcm.h, ac3-pcm.h, flac-pcm.h and
// truehd-pcm.h use, are in mp4-audio.c, and the base in the video units.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_NONMONOLITHIC
#include "wuffs-flac.c"
#include "wuffs-truehd.c"
#include "wuffs-aac.c"
#include "wuffs-ac3.c"
#include "aac-pcm.h"
#include "ac3-pcm.h"
#include "truehd-pcm.h"
#include "flac-pcm.h"
#include "wuffs-adpcm.c"
#include "wuffs-alac.c"
#include "pcm-s16.h"
#include "mp3-audio.h"
#include "wuffs-mp3.c"
#define WUFFS_CONFIG__MODULE__VORBIS
#include "wuffs-vorbis.c"
// ebml_lacing.h reads laces with the Wuffs EBML Block decoder. This unit takes
// only its declarations: the implementation is in the viewer's video units, as
// for matroska_avc_aac.c.
#include "wuffs-ebml.c"
#include "media-prefix.h"
#include "../../ebml/ebml_lacing.h"

// FFmpeg 9.0.1 presents a Matroska audio track as follows
// (libavformat/matroskadec.c, libavformat/demux.c, libavcodec/decode.c and
// libavcodec/aac/aacdec.c):
//
//  - Every frame decodes fully and its retained samples play back to back.
//    Block timestamps and BlockDuration only time them, so gaps and overlaps
//    do not change the sound, and a short final BlockDuration trims nothing.
//  - CodecDelay becomes a skip of round(CodecDelay * rate / 10^9) samples,
//    given to the first packet. A skip larger than a frame drops whole frames
//    and carries on into the next.
//  - DiscardPadding becomes a skip of that many samples (negative padding)
//    from its frame on, replacing any skip left, or an end trim (positive
//    padding) of its frame, applied after the skip.
//  - FFmpeg's AAC decoder takes libfaac's name in a fill element for 1,024
//    samples of encoder delay, unless the packet's own skip replaces it, so
//    a first frame naming libfaac starts a skip of 1,024 samples (the whole
//    frame with 1,024-sample frames) when there is no CodecDelay.
//  - The first presented frame's timestamp is its Block's, less CodecDelay,
//    plus the samples skipped in it, with both terms rounded to the track's
//    TimestampScale. Here the first presented sample follows the first
//    packet's time, exact in nanoseconds, by the samples decoded before it,
//    which agrees within a tick.
//
// Five FFmpeg behaviours contradict RFC 9559 or the codec standards and are
// not copied (test_mkv_audio.py builds a fixture for each):
//
//  - With CodecDelay, FFmpeg's start skip replaces the first packet's own
//    DiscardPadding. Here both apply: the larger start skip, and the end
//    trim.
//  - FFmpeg ignores positive DiscardPadding that exceeds its frame's
//    remaining samples and plays the frame whole. Here the padding ends the
//    Block, so it drops that frame and trims the laced frames before it.
//  - FFmpeg applies a laced Block's DiscardPadding to each of its frames.
//    Here negative padding starts the Block and positive padding ends it.
//  - FFmpeg plays samples that a negative Block timestamp puts before zero.
//    RFC 9559 section 11.2 decodes them without playing them, so here they
//    are skipped after CodecDelay.
//  - FFmpeg drops any later AAC frame that names libfaac, as where libfaac
//    encodes were joined. Only the first frame counts here, as for MP4.
//
// Integer PCM (A_PCM/INT/LIT and BIG) maps as matroska_parse_tracks does:
// BitDepth 8 is unsigned, 24 and 32 keep their width, and any other depth
// is read as 16 bits. Each frame's whole sample frames decode, as
// pcm_decode_frame drops a partial one, and become S16 as libswresample
// converts them (pcm-s16.h). The channels take FFmpeg's default layout.
// A_PCM/FLOAT/IEEE is 32-bit float, or 64-bit when BitDepth is 64.
//
// A_MS/ACM (VfW compatibility) carries a WAVEFORMATEX in CodecPrivate, read
// as ff_get_wav_header does: PCM is format tag 1 (integer) or 3 (IEEE
// float), G.711 is 6 (A-law) or 7 and 0x6C75 (mu-law), or 0xFFFE
// (WAVEFORMATEXTENSIBLE, cbSize at least 22) with such a subformat GUID.
// The sample width is wValidBitsPerSample when that is nonzero, else
// wBitsPerSample (8 for a 14-byte WAVEFORMAT). Integer widths round up to
// bytes: 1 is unsigned, 2 to 4 and 8 little-endian signed; float is 32 or
// 64 bits, little-endian (ff_get_pcm_codec_id). G.711 is a byte a sample
// whatever the width. ADPCM is format tag 2 (Microsoft, 1 to 6 channels) or
// 0x11 (IMA, 2- to 5-bit samples, 1 or 2 channels; 8 bits is ADPCM_ZORK):
// each Block's frames of nBlockAlign bytes decode in turn with the Wuffs
// adpcm package, as FFmpeg's adpcm_decode_frame takes them, and a frame that
// fails drops the rest of its Block. The channel
// count is nChannels; dwChannelMask is the layout when it names exactly that
// many channels, else the default layout applies. The sampling frequency is
// the track's, as matroska_parse_tracks keeps it.
//
// ALAC (A_ALAC) decodes a Block at a time with the Wuffs alac package, from
// the ALACSpecificConfig in CodecPrivate, whose channel count, layout and
// sampling frequency FFmpeg's decoder takes over the track's. A Block that
// fails to decode is dropped, as FFmpeg drops it.
//
// MP3 (A_MPEG/L3) decodes with the Wuffs mp3 package (mp3-audio.h). FFmpeg
// parses MP3 tracks into frames, so each frame of a Block decodes in turn;
// a frame that fails, or departs from the track's sampling frequency or
// channel count, presents nothing, as FFmpeg's decoder drops it.
//
// TrueHD and MLP (A_TRUEHD, A_MLP) decode with the Wuffs truehd package
// (truehd-pcm.h). FFmpeg parses the track as one byte stream, so access
// units are split across Blocks, and a Block's samples are those of the
// units it completes. A seek counts units from their lengths until shortly
// before the preroll, then decodes with a flushed decoder, which waits for a
// restart as FFmpeg's does after a seek; the units it drops meanwhile give
// silence here, which keeps the timeline. A seek may jump to a Cluster that
// Cues name: units carry no time, so the parser restarts there at the next
// major sync, and the timestamps of the Blocks that start at unit boundaries
// place the units counted since (truehd_place), against the unit of the
// first samples (the first Block's when it starts with a major sync, or else
// placed the same way). Should they not place them, uniquely and in time for
// the warm-up, the seek replays from the jump's origin (replay): the parser
// takes the packets before the jump again, and the units go on from there.
//
// Vorbis (A_VORBIS) decodes with the Wuffs vorbis package, configured from
// the three Xiph-laced headers in CodecPrivate. As in FFmpeg, the first
// packet only primes the overlap, each later packet presents the samples
// between the previous and its own block centre (a quarter of each block
// size), and a packet that fails to decode presents nothing. The lead is
// timed from the first packet that presents samples, less CodecDelay
// (start_skip), and laces by the samples of the earlier ones. Its channels
// take FFmpeg's Vorbis layouts. A seek skips decoding packets that end half
// a long block before the preroll; the first packet decoded after them
// primes the decoder again, so the output from the seek matches continuous
// decoding.

enum {
  SAMPLE_RATE = AAC_PCM_SAMPLE_RATE,
  CD_RATE = AAC_PCM_CD_RATE,
  CHUNK = AAC_PCM_CHUNK,
  MAX_SURVEY_TRACKS = 65536,
  FLAC_MAX_CHANNELS = FLAC_PCM_MAX_CHANNELS,
  FLAC_PRIVATE_PREFIX = 42,  // fLaC, a metadata block header and STREAMINFO.
  SCAN_CHUNK = 65536,
  MAX_CUES = 1 << 20,
  MP3_FRAMES = 16,  // Frames decoded from one Block.
  // A seek decodes at least this many MP3 frames before the presented ones,
  // which covers the bit reservoir (at most 511 bytes) and the overlap.
  MP3_WARM_FRAMES = 8,
  // A seek decodes at least this many TrueHD units before the presented
  // ones, which covers the 128 units within which a major sync recurs.
  TRUEHD_WARM_UNITS = 128,
  // After a Cue jump, Block timestamps place the TrueHD units (truehd_place):
  // at most this many constraints, and units counted before falling back to
  // decoding every Block from the start.
  TRUEHD_PLACE_CONSTRAINTS = 64,
  TRUEHD_PLACE_MIN_CONSTRAINTS = 8,
  TRUEHD_PLACE_MAX_UNITS = 512,
  MAX_FLAC_FRAME = 16 * 1024 * 1024,  // A decoded (ContentEncoding) FLAC frame.
  MAX_VORBIS_PRIVATE = 1024 * 1024,   // The scanner's CodecPrivate limit.
  VORBIS_MAX_FRAMES = 4096,           // Half the largest Vorbis block.
  VORBIS_MAX_CHANNELS = AAC_PCM_MAX_CHANNELS,  // The most the downmix takes.
  FLAC_PIECES = 64,  // Format changes within one Block, plus one.
};

static const int64_t NS = INT64_C(1000000000);

static bool local_aac_seek;

void mkv_audio_set_local_aac_seek(bool enabled) {
  local_aac_seek = enabled;
}

bool mkv_audio_local_aac_seek_enabled(void) {
  return local_aac_seek;
}

struct mkv_track {
  enum mkv_audio_codec codec;
  uint64_t number;
  uint32_t rate;
  unsigned channels;
  uint64_t codec_delay_ns;
  uint64_t seek_preroll_ns;
  uint8_t config[AAC_PCM_MAX_CONFIG_BYTES];  // AAC: AudioSpecificConfig.
  size_t config_size;
  struct aac_pcm_format format;              // AAC, and FLAC's matrix.
  uint8_t streaminfo[34];                    // FLAC.
  uint32_t flac_depth;
  uint32_t flac_min_block;
  uint32_t flac_max_block;
  enum pcm_s16_format pcm;  // PCM.
  uint32_t pcm_frame_bytes;  // 0 for ADPCM.
  uint32_t adpcm_align;      // ADPCM: nBlockAlign.
  uint32_t adpcm_bits;       // IMA ADPCM: wBitsPerSample, 2 to 5.
  uint8_t alac_config[24];   // ALAC: its ALACSpecificConfig.
  uint32_t vorbis_long;      // Vorbis: the long block size.
  // The track as the scanner reports it, for its ContentEncodings: header
  // stripping, zlib, bzlib or LZO1X, undone frame by frame
  // (matroska_content.h). Its own copy (matroska_codec_track_free).
  struct matroska_codec_track content;
};

static size_t frame_limit(const struct matroska_codec_track* t) {
  return t->codec == MATROSKA_AAC   ? AAC_PCM_MAX_PACKET_BYTES
         : t->codec == MATROSKA_AC3 ? AC3_PCM_MAX_PACKET_BYTES
         : t->codec == MATROSKA_TRUEHD ? TRUEHD_PCM_MAX_PACKET_BYTES
                                       : MAX_FLAC_FRAME;
}

// ---------------- Track selection

// The subtitle tracks subtitle-index.c lists, for the language rule.
enum { MAX_SURVEY_SUBTITLES = 64 };  // subtitle-index.c's MAX_SUB_TRACKS
struct survey_subtitle {
  char language[36];
  char name[128];
  bool flag_default, flag_forced, enabled;
};

// Per discovered source. All metadata and first-packet scans share one
// input allowance (including seeks, recovery and direct reads) and one
// allowance for decoded track metadata. Declaration caps apply to every
// walk, including disabled, unknown and duplicate entries. The user's
// explicitly opened file has no extra caps.
struct linked_budget {
  size_t bytes, content;
  unsigned steps, tracks, audio;
  bool silent;
  const char* error;
};

struct catalog {
  struct linked_budget* budget;
  struct audio_choices* choices;
  struct matroska_chapter_data* chapters;
  audio_continue live;
  void* context;
  bool ok, canceled;
};

// Keep cancellation sticky through cleanup. Some codec probes deliberately
// accept missing or damaged first packets, but never a canceled scan.
static bool catalog_live(void* context) {
  struct catalog* catalog = context;
  if (!catalog) return true;
  struct linked_budget* b = catalog->budget;
  if (b) {
    if (b->error) return false;
    if (!b->bytes) b->error = "Linked audio input limit exceeded.";
    else if (!b->steps) b->error = "Linked audio metadata work limit exceeded.";
    if (b->error) return false;
    --b->steps;
  }
  if (!catalog->canceled && catalog->live) catalog->canceled = !catalog->live(catalog->context);
  return !catalog->canceled;
}

static size_t* catalog_begin(struct catalog* catalog) {
  if (!catalog || !catalog->budget) return NULL;
  struct linked_budget* b = catalog->budget;
  b->tracks = b->audio = 0;
  return &b->bytes;
}

static bool catalog_track(void* context, uint64_t type, uint64_t size, size_t strip) {
  struct linked_budget* b = ((struct catalog*)context)->budget;
  if (++b->tracks > 256 || (type == 2 && ++b->audio > AUDIO_CHOICE_LIMIT)) {
    b->error = "Linked audio track limit exceeded.";
  } else if (size > b->content || strip > b->content - size) {
    b->error = "Linked audio track data limit exceeded.";
  } else {
    b->content -= (size_t)size + strip;
  }
  return !b->error;
}

// The EBML reader charges refills. Charge the non-streaming reads too.
static bool catalog_read(struct catalog* catalog, uint64_t size) {
  if (!catalog || !catalog->budget) return true;
  struct linked_budget* b = catalog->budget;
  if (size >= b->bytes) b->error = "Linked audio input limit exceeded.";
  if (b->error) return false;
  b->bytes -= (size_t)size;
  return true;
}

struct survey {
  struct catalog* catalog;
  struct matroska_codec_track* tracks;
  size_t count;
  size_t capacity;
  struct survey_subtitle subtitles[MAX_SURVEY_SUBTITLES];
  size_t subtitle_count;
  // Some subtitle track, supported or not, is enabled (subtitle-index.c's
  // enabled_subtitles).
  bool enabled_subtitles;
};

// The audio tracks, as many as FFmpeg reads, and the supported subtitle
// tracks, as many as subtitle-index.c keeps.
static bool survey_track(void* context, const struct matroska_codec_track* track) {
  struct survey* s = context;
  if (!catalog_live(s->catalog)) return false;
  if (track->type == 1 && s->catalog && s->catalog->choices) {
    struct audio_choices* choices = s->catalog->choices;
    if (choices->video_present) choices->video_name[0] = 0;
    else memcpy(choices->video_name, track->name, sizeof choices->video_name);
    choices->video_present = true;
    video_choice_add(&choices->video, track->number, track->name);
    return true;
  }
  if (track->type == 17 && track->codec == MATROSKA_SUBTITLE) {
    s->enabled_subtitles |= track->enabled;
    if (track->supported && s->subtitle_count < MAX_SURVEY_SUBTITLES) {
      struct survey_subtitle* sub = &s->subtitles[s->subtitle_count++];
      // As subtitle-index.c: LanguageBCP47 when present.
      snprintf(sub->language, sizeof sub->language, "%s",
               track->language_bcp47[0] ? track->language_bcp47 : track->language);
      snprintf(sub->name, sizeof sub->name, "%s", track->name);
      sub->flag_default = track->flag_default;
      sub->flag_forced = track->flag_forced;
      sub->enabled = track->enabled;
    }
    return true;
  }
  if (track->type != 2) return true;
  if (s->count == s->capacity) {
    size_t capacity = s->capacity ? 2 * s->capacity : 16;
    struct matroska_codec_track* tracks =
        capacity <= MAX_SURVEY_TRACKS ? realloc(s->tracks, capacity * sizeof *tracks) : NULL;
    if (!tracks) {
      if (s->catalog) s->catalog->choices->incomplete = true;
      return true;
    }
    s->tracks = tracks;
    s->capacity = capacity;
  }
  // Copies, with their header stripping and decoded CodecPrivate.
  if (matroska_codec_track_copy(&s->tracks[s->count], track)) ++s->count;
  else if (s->catalog) s->catalog->choices->incomplete = true;
  return true;
}

static bool read_at(FILE* file, uint64_t offset, void* buffer, size_t size) {
  int64_t here = _ftelli64(file);
  bool ok = here >= 0 && offset <= (uint64_t)INT64_MAX &&
            !_fseeki64(file, (int64_t)offset, SEEK_SET) && fread(buffer, 1, size, file) == size;
  if (here < 0 || _fseeki64(file, here, SEEK_SET)) ok = false;
  return ok;
}

// The CodecPrivate's first size bytes, decoded when ContentEncodings cover it.
static bool read_private(FILE* file, const struct matroska_codec_track* t, void* buffer,
                         size_t size) {
  if (size > t->private_size) return false;
  if (t->private_data) {
    memcpy(buffer, t->private_data, size);
    return true;
  }
  return read_at(file, t->private_offset, buffer, size);
}

// FFmpeg converts Matroska's floating-point frequencies to integers.
static uint32_t whole_frequency(double frequency) {
  return frequency >= 0 && frequency < 4294967296.0 ? (uint32_t)frequency : 0;
}

// A_MS/ACM: the PCM format, channel count and channel mask (0 for the
// default layout) of its WAVEFORMATEX, or false if it is not PCM that plays
// here.
static bool acm_pcm(FILE* file, const struct matroska_codec_track* t, enum pcm_s16_format* pcm,
                    uint64_t* channels, uint64_t* mask, uint32_t* block_align,
                    uint32_t* adpcm_bits) {
  uint8_t w[40] = {0};
  if (t->private_size < 14) return false;
  size_t size = t->private_size < sizeof w ? (size_t)t->private_size : sizeof w;
  if (!read_private(file, t, w, size)) return false;
  // The WAVEFORMATEX(TENSIBLE) fields, read by the Wuffs adpcm package.
  wuffs_adpcm__waveformatex header;
  if (wuffs_adpcm__waveformatex__initialize(&header, sizeof header, WUFFS_VERSION, 0).repr ||
      !wuffs_adpcm__waveformatex__parse(&header, wuffs_base__make_slice_u8(w, size),
                                        t->private_size)) {
    return false;
  }
  uint32_t tag = wuffs_adpcm__waveformatex__format_tag(&header);
  *channels = wuffs_adpcm__waveformatex__channels(&header);
  *block_align = wuffs_adpcm__waveformatex__block_align(&header);
  uint32_t bits = wuffs_adpcm__waveformatex__bits(&header);
  *mask = wuffs_adpcm__waveformatex__channel_mask(&header);
  if (tag == 3 && (bits == 32 || bits == 64)) {
    *pcm = bits == 32 ? PCM_S16_F32LE : PCM_S16_F64LE;
    return true;
  }
  // G.711 whatever the sample size (ff_codec_wav_tags).
  if (tag == 6 || tag == 7 || tag == 0x6C75) {
    *pcm = tag == 6 ? PCM_S16_ALAW : PCM_S16_ULAW;
    return true;
  }
  // Microsoft ADPCM in 1 to 6 channels, and IMA ADPCM of 2- to 5-bit samples
  // in 1 or 2 (adpcm_decode_init; 8 bits is ADPCM_ZORK), in frames of
  // nBlockAlign bytes.
  if (tag == 2 && *channels >= 1 && *channels <= 6) {
    *pcm = PCM_S16_ADPCM_MS;
    return true;
  }
  // 8-bit samples are ADPCM_ZORK.
  if (tag == 0x11 && bits == 8 && *channels >= 1 && *channels <= 2) {
    *pcm = PCM_S16_ADPCM_ZORK;
    return true;
  }
  if (tag == 0x11 && bits >= 2 && bits <= 5 && *channels >= 1 && *channels <= 2) {
    *adpcm_bits = bits;
    *pcm = PCM_S16_ADPCM_IMA_WAV;
    return true;
  }
  // Integer PCM takes whole bytes: 1 to 4, or 8 (ff_get_pcm_codec_id).
  if (tag != 1 || bits == 0 || bits > 64) return false;
  static const enum pcm_s16_format widths[8] = {
      PCM_S16_U8,   PCM_S16_S16LE, PCM_S16_S24LE, PCM_S16_S32LE,
      PCM_S16_NONE, PCM_S16_NONE,  PCM_S16_NONE,  PCM_S16_S64LE};
  *pcm = widths[(bits + 7) / 8 - 1];
  return *pcm != PCM_S16_NONE;
}

// A_ALAC: CodecPrivate is the ALACSpecificConfig (FFmpeg prefixes the
// header of the MP4 'alac' box), which gives the channel count, layout
// (ff_alac_ch_layouts) and sampling frequency, as FFmpeg's decoder takes
// them over the track's.
static bool alac_track(FILE* file, const struct matroska_codec_track* t, struct mkv_track* out) {
  wuffs_alac__decoder d;
  if (t->private_size < sizeof out->alac_config ||
      !read_private(file, t, out->alac_config, sizeof out->alac_config) ||
      wuffs_alac__decoder__initialize(&d, sizeof d, WUFFS_VERSION, 0).repr ||
      !wuffs_alac__decoder__set_config(
          &d, wuffs_base__make_slice_u8(out->alac_config, sizeof out->alac_config))) {
    return false;
  }
  out->pcm = PCM_S16_ALAC;
  out->rate = wuffs_alac__decoder__sample_rate(&d);
  out->channels = wuffs_alac__decoder__num_channels(&d);
  out->format.rate = out->rate;
  out->format.channels = out->channels;
  out->format.presented = out->channels == 1 ? 1 : 2;
  return pcm_s16_rate_supported(out->rate) &&
         (out->channels == 1 ||
          aac_downmix_stereo_matrix(out->channels, pcm_s16_alac_mask(out->channels),
                                    &out->format.matrix));
}

static bool pcm_track(FILE* file, const struct matroska_codec_track* t, struct mkv_track* out) {
  bool little = !strcmp(t->codec_id, "A_PCM/INT/LIT");
  uint64_t channels = t->channels, mask = 0;
  if (!strcmp(t->codec_id, "A_ALAC")) return alac_track(file, t, out);
  if (!strcmp(t->codec_id, "A_MS/ACM")) {
    if (!acm_pcm(file, t, &out->pcm, &channels, &mask, &out->adpcm_align,
                 &out->adpcm_bits)) {
      return false;
    }
  } else if (!strcmp(t->codec_id, "A_PCM/FLOAT/IEEE")) {
    out->pcm = t->bit_depth == 64 ? PCM_S16_F64LE : PCM_S16_F32LE;
  } else {
    switch (t->bit_depth) {
      case 8: out->pcm = PCM_S16_U8; break;
      case 24: out->pcm = little ? PCM_S16_S24LE : PCM_S16_S24BE; break;
      case 32: out->pcm = little ? PCM_S16_S32LE : PCM_S16_S32BE; break;
      default: out->pcm = little ? PCM_S16_S16LE : PCM_S16_S16BE; break;
    }
  }
  out->rate = whole_frequency(t->sampling_frequency);
  out->channels = channels > FLAC_MAX_CHANNELS ? 0 : (unsigned)channels;
  out->pcm_frame_bytes = (uint32_t)pcm_s16_bytes(out->pcm) * out->channels;
  out->format.rate = out->rate;
  out->format.channels = out->channels;
  out->format.presented = out->channels == 1 ? 1 : 2;
  return out->channels && pcm_s16_rate_supported(out->rate) &&
         (out->channels == 1 ||
          aac_downmix_stereo_matrix(out->channels, mask, &out->format.matrix));
}

static bool mp3_track(const struct matroska_codec_track* t, struct mkv_track* out) {
  out->rate = whole_frequency(t->sampling_frequency);
  out->channels = t->channels > 2 ? 0 : (unsigned)t->channels;
  out->format.rate = out->rate;
  out->format.channels = out->channels;
  out->format.presented = out->channels;
  static const uint32_t rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
  bool rate = false;
  for (size_t i = 0; i < sizeof rates / sizeof *rates; ++i) rate = rate || out->rate == rates[i];
  return out->channels && rate &&
         (out->channels == 1 || aac_downmix_stereo_matrix(out->channels, 0, &out->format.matrix));
}

static bool aac_track(FILE* file, const struct matroska_codec_track* t, struct mkv_track* out) {
  if (t->private_size) {
    if (t->private_size > sizeof out->config ||
        !read_private(file, t, out->config, (size_t)t->private_size)) return false;
    out->config_size = (size_t)t->private_size;
  } else {
    // A legacy codec ID: the configuration FFmpeg synthesizes (Wuffs).
    wuffs_aac__audio_specific_config asc;
    if (wuffs_aac__audio_specific_config__initialize(&asc, sizeof asc, WUFFS_VERSION, 0).repr) {
      return false;
    }
    uint32_t channels = t->channels > UINT32_MAX ? UINT32_MAX : (uint32_t)t->channels;
    out->config_size = (size_t)wuffs_aac__audio_specific_config__synthesize_matroska(
        &asc, wuffs_base__make_slice_u8(out->config, sizeof out->config),
        wuffs_base__make_slice_u8((uint8_t*)t->codec_id, strlen(t->codec_id)),
        whole_frequency(t->sampling_frequency), whole_frequency(t->output_sampling_frequency),
        channels);
  }
  if (!aac_pcm_config(out->config, out->config_size, &out->format)) return false;
  out->rate = out->format.rate;
  out->channels = out->format.channels;
  return true;
}

// Configure a Vorbis decoder from the track's Xiph-laced CodecPrivate: the
// identification, comment and setup headers, as FFmpeg splits them. The
// decoder must be fresh from vorbis_alloc.
static bool vorbis_configure(FILE* file, const struct matroska_codec_track* t,
                             wuffs_vorbis__decoder* d) {
  if (!t->private_size || t->private_size > MAX_VORBIS_PRIVATE) return false;
  uint8_t* data = malloc((size_t)t->private_size);
  size_t sizes[EBML_MAX_LACES], count = 0, offset = 0;
  bool ok = data && read_private(file, t, data, (size_t)t->private_size) &&
            ebml_lace_sizes(data, (size_t)t->private_size, 1, sizes, &count, &offset) &&
            count == 3 &&
            !wuffs_vorbis__decoder__initialize(d, sizeof__wuffs_vorbis__decoder(), WUFFS_VERSION,
                                               WUFFS_INITIALIZE__ALREADY_ZEROED).repr &&
            !wuffs_vorbis__decoder__configure(
                 d, wuffs_base__make_slice_u8(data + offset, sizes[0]),
                 wuffs_base__make_slice_u8(data + offset + sizes[0] + sizes[1], sizes[2])).repr;
  free(data);
  return ok;
}

// The decoder's arrays cover FFmpeg's limits (255 channels, 256 codebooks of
// 65536 entries), about 190 MB of address space. calloc's zero pages become
// resident only as far as a stream uses them, which initializing with
// WUFFS_INITIALIZE__ALREADY_ZEROED preserves.
static wuffs_vorbis__decoder* vorbis_alloc(void) {
  return calloc(1, sizeof__wuffs_vorbis__decoder());
}

static bool vorbis_track(FILE* file, const struct matroska_codec_track* t, struct mkv_track* out) {
  wuffs_vorbis__decoder* d = vorbis_alloc();
  bool ok = d && vorbis_configure(file, t, d);
  if (ok) {
    out->rate = wuffs_vorbis__decoder__sample_rate(d);
    out->channels = wuffs_vorbis__decoder__channels(d);
    out->vorbis_long = wuffs_vorbis__decoder__blocksize(d, true);
    out->format.rate = out->rate;
    out->format.channels = out->channels;
    out->format.presented = out->channels == 1 ? 1 : 2;
    // Above 8 channels the layout is unspecified, and FFmpeg's resampler
    // takes the default layout for the count, as aac_downmix_stereo_matrix
    // does; counts without one (9, 11, 13, 15, 17 to 23, 25 and up) have no
    // stereo downmix in FFmpeg either.
    ok = pcm_s16_rate_supported(out->rate) && out->channels <= VORBIS_MAX_CHANNELS &&
         (out->channels == 1 ||
          aac_downmix_stereo_matrix(out->channels, wuffs_vorbis__decoder__channel_mask(d),
                                    &out->format.matrix));
  }
  free(d);
  return ok;
}

struct first_packet {
  bool found;
  struct matroska_codec_packet packet;
};

static bool first_track(void* context, const struct matroska_codec_track* track) {
  (void)context;
  (void)track;
  return true;
}

static bool first_packet(void* context, const struct matroska_codec_packet* p) {
  struct first_packet* first = context;
  if (!first->found) first->packet = *p;
  first->found = true;
  return true;
}

// The first frame decides implicit SBR (HE-AAC signalled only in the
// frames), and declines tools that the decoder lacks, like an unsupported
// configuration.
static bool aac_frames_supported(FILE* file, int64_t here, const struct matroska_codec_track* t,
                                 struct mkv_track* track, struct catalog* catalog) {
  struct first_packet first = {0};
  const struct matroska_scan_options options = {
      .read_live = catalog ? catalog_live : NULL, .read_context = catalog,
      .read_budget = catalog_begin(catalog),
      .charge_track = catalog && catalog->budget ? catalog_track : NULL,
      .chunk_size = SCAN_CHUNK, .max_packets = 1, .only_track = t->number,
      .allow_header_stripping = true, .allow_zlib = true};
  if (_fseeki64(file, here, SEEK_SET)) return false;
  matroska_scan_with_options(file, &options, &first, first_track, first_packet);
  if (!catalog_live(catalog)) return false;
  // An encoded frame's decoded size is checked when it is decoded.
  uint64_t largest = t->compression == MATROSKA_COMPRESSION_NONE ? AAC_PCM_MAX_PACKET_BYTES
                                                                 : MAX_FLAC_FRAME;
  if (!first.found || first.packet.size > largest) return true;
  uint8_t* packet = malloc(first.packet.size ? (size_t)first.packet.size : 1);
  bool libfaac, supported = true;
  struct matroska_frame_decoder content;
  matroska_frame_decoder_init(&content, t, AAC_PCM_MAX_PACKET_BYTES);
  const uint8_t* frame;
  size_t size;
  if (packet && catalog_read(catalog, first.packet.size) &&
      read_at(file, first.packet.offset, packet, (size_t)first.packet.size) &&
      !matroska_frame_decode(&content, packet, (size_t)first.packet.size, &frame, &size)) {
    supported = aac_pcm_probe_format(&track->format, track->config, track->config_size, frame,
                                     size, &libfaac);
  }
  matroska_frame_decoder_free(&content);
  free(packet);
  track->rate = track->format.rate;
  track->channels = track->format.channels;
  return supported;
}

static bool flac_track(FILE* file, const struct matroska_codec_track* t, struct mkv_track* out) {
  uint8_t prefix[FLAC_PRIVATE_PREFIX];
  wuffs_flac__decoder flac;
  if (t->private_size < sizeof prefix ||
      !read_private(file, t, prefix, sizeof prefix) ||
      wuffs_flac__decoder__initialize(&flac, sizeof flac, WUFFS_VERSION, 0).repr ||
      wuffs_flac__decoder__configure_codec_private(
          &flac, wuffs_base__make_slice_u8(prefix, sizeof prefix)).repr) {
    return false;
  }
  memcpy(out->streaminfo, prefix + 8, sizeof out->streaminfo);
  out->rate = wuffs_flac__decoder__config_sample_rate(&flac);
  out->channels = wuffs_flac__decoder__config_channel_count(&flac);
  out->flac_depth = wuffs_flac__decoder__config_bit_depth(&flac);
  out->flac_min_block = wuffs_flac__decoder__config_min_block_size(&flac);
  out->flac_max_block = wuffs_flac__decoder__config_max_block_size(&flac);
  out->format.rate = out->rate;
  out->format.channels = out->channels;
  out->format.presented = out->channels == 1 ? 1 : 2;
  return !flac_pcm_format(out->rate, out->channels, out->flac_depth, &out->format.matrix);
}

// A_AC3 and A_EAC3: the first frame's format (ac3-pcm.h), once its
// ContentEncoding (header stripping or zlib) is undone.
static bool ac3_track(FILE* file, int64_t here, const struct matroska_codec_track* t,
                      struct mkv_track* out, struct catalog* catalog) {
  struct first_packet first = {0};
  const struct matroska_scan_options options = {
      .read_live = catalog ? catalog_live : NULL, .read_context = catalog,
      .read_budget = catalog_begin(catalog),
      .charge_track = catalog && catalog->budget ? catalog_track : NULL,
      .chunk_size = SCAN_CHUNK, .max_packets = 1, .only_track = t->number, .map_ac3 = true,
      .allow_header_stripping = true, .allow_zlib = true};
  if (_fseeki64(file, here, SEEK_SET)) return false;
  matroska_scan_with_options(file, &options, &first, first_track, first_packet);
  if (!catalog_live(catalog)) return false;
  uint64_t largest = t->compression == MATROSKA_COMPRESSION_NONE ? AC3_PCM_MAX_PACKET_BYTES
                                                                 : MAX_FLAC_FRAME;
  if (!first.found || first.packet.size > largest) return false;
  uint8_t* packet = malloc(first.packet.size ? (size_t)first.packet.size : 1);
  bool playable = false;
  struct matroska_frame_decoder content;
  matroska_frame_decoder_init(&content, t, AC3_PCM_MAX_PACKET_BYTES);
  const uint8_t* frame;
  size_t size;
  if (packet && catalog_read(catalog, first.packet.size) &&
      read_at(file, first.packet.offset, packet, (size_t)first.packet.size) &&
      !matroska_frame_decode(&content, packet, (size_t)first.packet.size, &frame, &size)) {
    playable = !ac3_pcm_probe(frame, size, &out->format);
  }
  matroska_frame_decoder_free(&content);
  free(packet);
  out->rate = out->format.rate;
  out->channels = out->format.channels;
  return playable;
}

// A_TRUEHD and A_MLP: the format of the first units that give samples
// (truehd-pcm.h), from the track's first packets.
enum { TRUEHD_PROBE_PACKETS = 64 };

struct truehd_probe {
  FILE* file;
  struct catalog* catalog;
  const struct matroska_codec_track* track;
  struct matroska_codec_packet packets[TRUEHD_PROBE_PACKETS];
  size_t count, next;
  uint8_t* packet;
  struct matroska_frame_decoder content;
};

static bool truehd_probe_packet(void* context, const struct matroska_codec_packet* p) {
  struct truehd_probe* probe = context;
  if (probe->count < TRUEHD_PROBE_PACKETS) probe->packets[probe->count++] = *p;
  return true;
}

static bool truehd_probe_next(void* context, const uint8_t** data, size_t* size) {
  struct truehd_probe* probe = context;
  if (probe->next == probe->count || !catalog_live(probe->catalog)) return false;
  const struct matroska_codec_packet* p = &probe->packets[probe->next++];
  if (p->size > TRUEHD_PCM_MAX_PACKET_BYTES) return false;
  free(probe->packet);
  probe->packet = malloc(p->size ? (size_t)p->size : 1);
  return probe->packet && catalog_read(probe->catalog, p->size) &&
         read_at(probe->file, p->offset, probe->packet, (size_t)p->size) &&
         !matroska_frame_decode(&probe->content, probe->packet, (size_t)p->size, data, size);
}

static bool truehd_track(FILE* file, int64_t here, const struct matroska_codec_track* t,
                         struct mkv_track* out, struct catalog* catalog) {
  struct truehd_probe* probe = calloc(1, sizeof *probe);
  if (!probe) return false;
  probe->file = file;
  probe->track = t;
  probe->catalog = catalog;
  const struct matroska_scan_options options = {
      .read_live = catalog ? catalog_live : NULL, .read_context = catalog,
      .read_budget = catalog_begin(catalog),
      .charge_track = catalog && catalog->budget ? catalog_track : NULL,
      .chunk_size = SCAN_CHUNK, .max_packets = TRUEHD_PROBE_PACKETS, .only_track = t->number,
      .map_truehd = true, .allow_header_stripping = true, .allow_zlib = true};
  bool playable = false;
  if (!_fseeki64(file, here, SEEK_SET)) {
    matroska_scan_with_options(file, &options, probe, first_track, truehd_probe_packet);
    matroska_frame_decoder_init(&probe->content, t, TRUEHD_PCM_MAX_PACKET_BYTES);
    playable = !truehd_pcm_probe(strcmp(t->codec_id, "A_MLP") != 0, false, 0, truehd_probe_next,
                                 probe, &out->format);
    matroska_frame_decoder_free(&probe->content);
  }
  free(probe->packet);
  free(probe);
  out->rate = out->format.rate;
  out->channels = out->format.channels;
  return playable;
}

// A codec ID cannot establish that an Opus track will play. Validate the
// actual OpusHead through the same Wuffs decoder used for audio playback.
static bool opus_supported(FILE* file, const struct matroska_codec_track* t,
                           struct mkv_track* selected) {
  if (t->unsupported_encoding || t->private_size < 19 || t->private_size > 65025 ||
      t->number >= (UINT64_C(1) << 56)) return false;
  size_t size = (size_t)t->private_size;
  uint8_t* bytes = malloc(size);
  const char* error = NULL;
  unsigned channels = 0, family = 0;
  bool conventional = bytes && read_private(file, t, bytes, size) &&
      native_opus_head_prefix(bytes, size, &channels, &family, NULL) && family <= 1 && channels <= 8;
  struct native_opus_stream* stream = conventional ? native_opus_stream_open(bytes, size, &error) : NULL;
  free(bytes);
  if (!stream) return false;
  selected->channels = channels;
  selected->format.matrix.layout = opus_speaker_layouts[channels].mask;
  native_opus_stream_close(stream);
  return true;
}

// Try one candidate. A successful selection takes ownership of its content.
static bool try_track(FILE* file, int64_t here, struct survey* s, size_t i,
                      struct mkv_track* selected, enum mkv_audio_codec* result) {
  const struct matroska_codec_track* t = &s->tracks[i];
  // Every codec below reads at most its CodecPrivate once, and only
  // from disk when it has no buffered decoded copy.
  if (!t->private_data && !catalog_read(s->catalog, t->private_size)) return false;
  if (!strcmp(t->codec_id, "A_OPUS")) {
    if (!opus_supported(file, t, selected)) {
      *result = MKV_AUDIO_UNSUPPORTED;
      if (!selected->content.unsupported_encoding)
        selected->content.unsupported_encoding = t->unsupported_encoding;
      return false;
    }
    *result = MKV_AUDIO_OPUS;
    selected->number = t->number;
    return true;
  }
  if (t->codec != MATROSKA_AAC && t->codec != MATROSKA_FLAC && t->codec != MATROSKA_PCM &&
      t->codec != MATROSKA_MP3 && t->codec != MATROSKA_AC3 && t->codec != MATROSKA_TRUEHD &&
      t->codec != MATROSKA_VORBIS) {
    return false;
  }
  *result = MKV_AUDIO_UNSUPPORTED;
  // Why the first such track's ContentEncodings cannot be undone, if so.
  if (!selected->content.unsupported_encoding) {
    selected->content.unsupported_encoding = t->unsupported_encoding;
  }
  struct mkv_track candidate = {0};
  bool playable = t->supported && (t->codec == MATROSKA_AAC      ? aac_track(file, t, &candidate)
                                   : t->codec == MATROSKA_PCM    ? pcm_track(file, t, &candidate)
                                   : t->codec == MATROSKA_MP3    ? mp3_track(t, &candidate)
                                   : t->codec == MATROSKA_AC3    ? ac3_track(file, here, t, &candidate, s->catalog)
                                   : t->codec == MATROSKA_TRUEHD ? truehd_track(file, here, t, &candidate, s->catalog)
                                   : t->codec == MATROSKA_VORBIS ? vorbis_track(file, t, &candidate)
                                                                 : flac_track(file, t, &candidate));
  if (playable && t->codec == MATROSKA_AAC) {
    playable = aac_frames_supported(file, here, t, &candidate, s->catalog);
  }
  if (!playable) return false;
  candidate.codec = t->codec == MATROSKA_AAC      ? MKV_AUDIO_AAC
                    : t->codec == MATROSKA_PCM    ? MKV_AUDIO_PCM
                    : t->codec == MATROSKA_MP3    ? MKV_AUDIO_MP3
                    : t->codec == MATROSKA_AC3    ? MKV_AUDIO_AC3
                    : t->codec == MATROSKA_TRUEHD ? MKV_AUDIO_TRUEHD
                    : t->codec == MATROSKA_VORBIS ? MKV_AUDIO_VORBIS
                                                  : MKV_AUDIO_FLAC;
  // The survey's copy moves to the selection.
  candidate.content = *t;
  s->tracks[i].header_strip = NULL;
  s->tracks[i].private_data = NULL;
  candidate.number = t->number;
  candidate.codec_delay_ns = t->codec_delay_ns;
  candidate.seek_preroll_ns = t->seek_preroll_ns;
  *selected = candidate;
  *result = candidate.codec;
  return true;
}

// The language rule of viewer_language.h applies: subtitle-index.c would
// list an English or enm subtitle track.
static bool wants_japanese_audio(const struct survey* s) {
  // FFmpeg ignores FlagEnabled: disabled subtitle tracks are listed only
  // when no enabled one exists (subtitle-index.c).
  struct viewer_sub_candidate candidates[MAX_SURVEY_SUBTITLES];
  size_t count = 0;
  for (size_t i = 0; i < s->subtitle_count; ++i) {
    const struct survey_subtitle* sub = &s->subtitles[i];
    if (s->enabled_subtitles && !sub->enabled) continue;
    candidates[count++] = (struct viewer_sub_candidate){sub->language, sub->name, sub->flag_default,
                                                        sub->flag_forced};
  }
  return viewer_preferred_subtitle(candidates, count) >= 0;
}

// The counter thread requests a bounded catalog in TrackEntry order. A
// decode or scan only needs a single track, with zero meaning automatic.
static enum mkv_audio_codec select_track(FILE* file, struct mkv_track* selected, uint64_t id,
                                         struct catalog* catalog) {
  struct audio_choices* choices = catalog ? catalog->choices : NULL;
  memset(selected, 0, sizeof *selected);
  if (!catalog_live(catalog)) return MKV_AUDIO_NONE;
  int64_t here = _ftelli64(file);
  if (here < 0) return MKV_AUDIO_NONE;
  // EBML's magic number, so that other files skip the scanner's diagnostics.
  bool ebml = catalog_read(catalog, 4) && viewer_read_ebml_prefix(file);
  if (_fseeki64(file, here, SEEK_SET) || !ebml) return MKV_AUDIO_NONE;
  const struct matroska_scan_options options = {
      .read_live = catalog ? catalog_live : NULL, .read_context = catalog,
      .read_budget = catalog_begin(catalog),
      .charge_track = catalog && catalog->budget ? catalog_track : NULL,
      .chunk_size = SCAN_CHUNK, .metadata_only = true, .survey = true, .map_pcm = true,
      .map_mp3 = true, .map_ac3 = true, .map_truehd = true, .map_vorbis = true, .allow_header_stripping = true,
      .allow_zlib = true, .subtitles = true, .chapters = catalog ? catalog->chapters : NULL};
  struct survey* s = calloc(1, sizeof *s);
  if (!s) return MKV_AUDIO_NONE;
  s->catalog = catalog;
  bool matroska = matroska_scan_with_options(file, &options, s, survey_track, NULL);
  enum mkv_audio_codec result = MKV_AUDIO_NONE;
  // FFmpeg ignores FlagEnabled: a disabled audio track plays when no
  // enabled one exists, of any codec.
  bool enabled_audio = false;
  for (size_t i = 0; matroska && i < s->count; ++i) {
    enabled_audio |= s->tracks[i].type == 2 && s->tracks[i].enabled;
  }
  bool prefer = !id && matroska && wants_japanese_audio(s);
  bool preferred = false;
  // A normal decode probes preferred candidates first. Catalog construction
  // checks each candidate once in file order and records the preferred one.
  unsigned passes = prefer && !choices ? 2 : 1;
  // A silent episode has no routes. Still check the sibling declarations
  // before admitting its index, but never probe an unused codec.
  if (catalog && catalog->budget && catalog->budget->silent) passes = 0;
  bool done = false;
  for (unsigned pass = 0; matroska && !done && pass < passes; ++pass) {
    for (size_t i = 0; i < s->count; ++i) {
      const struct matroska_codec_track* t = &s->tracks[i];
      if (t->type != 2 || (enabled_audio && !t->enabled) || (id && t->number != id)) continue;
      const char* language = t->language_bcp47[0] ? t->language_bcp47 : t->language;
      bool japanese = viewer_language_japanese(language);
      if (passes == 2 && japanese != (pass == 0)) continue;
      if (!catalog_live(catalog)) {
        matroska = false;
        break;
      }
      if (choices && choices->count == AUDIO_CHOICE_LIMIT) {
        choices->incomplete = true;
        if (!prefer || preferred) break;
        if (!japanese) continue;
      }
      if (!choices) {
        if (try_track(file, here, s, i, selected, &result)) {
          done = true;
          break;
        }
        continue;
      }
      struct mkv_track option = {0};
      enum mkv_audio_codec codec = MKV_AUDIO_NONE;
      if (!try_track(file, here, s, i, &option, &codec)) continue;
      static const wchar_t* const labels[] = {
          L"", L"AAC", L"FLAC", L"Opus", L"", L"PCM", L"MP3", L"AC-3", L"TrueHD", L"Vorbis"};
      matroska_codec_track_free(&option.content);
      bool pick = prefer && japanese && !preferred;
      unsigned at = choices->count;
      if (at < AUDIO_CHOICE_LIMIT || pick) {
        if (at == AUDIO_CHOICE_LIMIT) --at;
        else ++choices->count;
        struct audio_choice* choice = &choices->tracks[at];
        choice->id = t->number;
        choice->codec = labels[codec];
        choice->japanese = japanese;
        choice->channels = option.channels;
        choice->channel_mask = option.channels == 1 ? 4 : option.format.matrix.layout;
        choice->role_flags = t->role_flags;
        choice->truncated_identity = t->truncated_identity;
        memcpy(choice->matroska_codec, t->codec_id, sizeof choice->matroska_codec);
        memcpy(choice->name, t->name, sizeof choice->name);
        snprintf(choice->language, sizeof choice->language, "%s", language);
        if (pick) {
          choices->selected = at;
          preferred = true;
        }
      }
    }
  }
  for (size_t i = 0; i < s->count; ++i) matroska_codec_track_free(&s->tracks[i]);
  free(s->tracks);
  free(s);
  if (_fseeki64(file, here, SEEK_SET)) {
    matroska_codec_track_free(&selected->content);
    return MKV_AUDIO_NONE;
  }
  if (catalog) catalog->ok = matroska && catalog_live(catalog);
  return result;
}

bool mkv_audio_choices_with_chapters(FILE* file, struct audio_choices* choices,
                                    struct matroska_chapter_data* chapters,
                                    audio_continue live, void* context) {
  struct mkv_track track;
  struct catalog catalog = {
      .choices = choices, .chapters = chapters, .live = live, .context = context};
  *choices = (struct audio_choices){0};
  select_track(file, &track, 0, &catalog);
  if (!catalog.ok) *choices = (struct audio_choices){0};
#ifdef VIEWER_VIDEO_TRACKS
  else if (choices->video.count > 1)
    viewer_video_catalog(file, &choices->video, live, context);
#endif
  if (!catalog.ok && chapters) {
    free(chapters->bytes);
    *chapters = (struct matroska_chapter_data){0};
  }
  return catalog.ok;
}

void mkv_audio_choices(FILE* file, struct audio_choices* choices) {
  mkv_audio_choices_with_chapters(file, choices, NULL, NULL, NULL);
}

static bool same_audio_identity(const struct audio_choice* a, const struct audio_choice* b) {
  return !a->truncated_identity && !b->truncated_identity &&
         a->role_flags == b->role_flags && a->channels == b->channels &&
         a->channel_mask == b->channel_mask && !strcmp(a->matroska_codec, b->matroska_codec) &&
         viewer_language_same(a->language, b->language) && !strcmp(a->name, b->name);
}

const char* mkv_linked_audio_source(FILE* source, const struct audio_choices* root,
                                    uint64_t* mapping_row, audio_continue live, void* context) {
  if (!source || !root || !mapping_row || root->incomplete || root->count > AUDIO_CHOICE_LIMIT)
    return "Incomplete root audio track list.";
  struct audio_choices linked = {0};
  struct linked_budget budget = {
      .bytes = 64u << 20, .content = 32u << 20, .steps = 1u << 19, .silent = !root->count};
  struct catalog catalog = {
      .choices = &linked, .live = live, .context = context, .budget = &budget};
  struct mkv_track track;
  select_track(source, &track, 0, &catalog);
  if (!catalog_live(&catalog)) return budget.error ? budget.error : "Linked audio selection canceled.";
  if (!catalog.ok || linked.incomplete) return "Incomplete linked audio track list.";
  uint64_t pending[AUDIO_CHOICE_LIMIT];
  for (unsigned i = 0; i < root->count; ++i) {
    uint64_t id = 0;
    for (unsigned j = 0; j < linked.count; ++j) {
      const struct audio_choice* candidate = &linked.tracks[j];
      if (!same_audio_identity(&root->tracks[i], candidate)) continue;
      if (id) return "Ambiguous linked audio track.";
      id = candidate->id;
    }
    if (!id) return "No compatible linked audio track.";
    for (unsigned j = 0; j < i; ++j) {
      if (pending[j] == id) return "Duplicate linked audio track.";
    }
    pending[i] = id;
  }
  if (!catalog_live(&catalog)) return budget.error ? budget.error : "Linked audio selection canceled.";
  memcpy(mapping_row, pending, root->count * sizeof *pending);
  return NULL;
}

bool mkv_audio_detect_track_live(FILE* source, uint64_t id, uint64_t* opus_track,
                                 enum mkv_audio_codec* codec, audio_continue live, void* context) {
  struct catalog probe = {.live = live, .context = context};
  struct mkv_track track;
  *codec = select_track(source, &track, id, live ? &probe : NULL);
  matroska_codec_track_free(&track.content);
  if (probe.canceled) *codec = MKV_AUDIO_NONE;
  if (opus_track) *opus_track = *codec == MKV_AUDIO_OPUS ? track.number : 0;
  return !probe.canceled;
}

enum mkv_audio_codec mkv_audio_detect_track(FILE* source, uint64_t id, uint64_t* opus_track) {
  enum mkv_audio_codec codec;
  mkv_audio_detect_track_live(source, id, opus_track, &codec, NULL, NULL);
  return codec;
}

enum mkv_audio_codec mkv_audio_detect(FILE* source) { return mkv_audio_detect_track(source, 0, NULL); }

// ---------------- Presentation

// FFmpeg's av_rescale: a * b / c, rounded to nearest with halfway cases away
// from zero. (c - 1) * b must fit in 64 bits.
static bool rescale(int64_t a, uint64_t b, uint64_t c, int64_t* result) {
  if (!c) return false;
  uint64_t magnitude = a < 0 ? (uint64_t)0 - (uint64_t)a : (uint64_t)a;
  uint64_t whole = magnitude / c;
  if (b && whole > (uint64_t)INT64_MAX / b) return false;
  uint64_t value = whole * b + ((magnitude % c) * b + c / 2) / c;
  if (value > (uint64_t)INT64_MAX) return false;
  *result = a < 0 ? -(int64_t)value : (int64_t)value;
  return true;
}

// Samples to nanoseconds, rounded down.
static bool samples_ns(uint64_t samples, uint32_t rate, int64_t* ns) {
  uint64_t whole = samples / rate;
  if (whole > (uint64_t)(INT64_MAX / NS) - 1) return false;
  *ns = (int64_t)whole * NS + (int64_t)((samples % rate) * (uint64_t)NS / rate);
  return true;
}

struct cue_list {
  struct matroska_cue* cues;
  size_t count, capacity;
  const struct matroska_cluster_map* clusters;
  bool shifted;
};

struct run {
  FILE* file;
  struct mkv_track track;
  audio_emit_pcm emit;
  audio_continue keep_going;
  unsigned scan_steps;
  void* context;
  const char* detail;
  enum audio_decode_result result;  // Set when a callback stops the scan.
  bool aborted;

  // The timeline, as FFmpeg's decoder applies skips and trims.
  uint64_t index;     // Packets processed so far.
  uint64_t skip;      // Samples still to skip.
  int64_t first_ns;   // The first packet's time.
  uint64_t elapsed;   // Samples decoded before the lead, then before origin.
  bool lead_found;    // The first frame with presented samples.
  int64_t origin_ns;  // The first presented sample's time.
  uint64_t position;  // Presented samples so far.
  bool pending;       // A packet waits in next until the one after it.
  struct matroska_codec_packet next;

  // Seeking, as for MP4.
  int64_t skip_end;
  uint64_t prefix_end;  // AAC packet index through which to keep the live decoder.
  bool skipped;
  unsigned warmup;
  // A Cue-named Cluster to restart at once the lead is presented.
  const struct cue_list* cues;
  uint64_t jump;
  bool resync;  // The next packet's position comes from its timestamp.
  struct audio_seek_history* sound_history;
  bool sound_checked;
  bool ac3_preroll;

  uint8_t* packet;
  size_t packet_capacity;
  // The decoded packet: packet itself, or content's buffer.
  struct matroska_frame_decoder content;
  const uint8_t* frame;
  size_t frame_size;
  bool loaded;  // frame holds the packet that process() is handling.
  struct aac_pcm_decoder aac;
  struct aac_history_pool* survey;
  struct aac_history_cluster lc;
  unsigned lc_verify;
  bool lc_checked, lc_caught_up, lc_primed;
  int64_t lc_target;
  uint64_t lc_requested, lc_scanned, lc_noise;
  struct ac3_pcm_decoder ac3;
  struct truehd_pcm_decoder truehd;
  bool truehd_cold;  // A seek counted TrueHD Blocks without decoding them.
  // After a Cue jump, until Block timestamps place the units counted since
  // (truehd_place): the units counted, and each Block that starts at a unit
  // boundary, its time after the first packet's and the units before it.
  bool truehd_placing;
  uint64_t truehd_counted;
  size_t truehd_constraints;
  int64_t truehd_time[TRUEHD_PLACE_CONSTRAINTS];
  uint64_t truehd_before[TRUEHD_PLACE_CONSTRAINTS];
  // The timestamps did not place the units: decode on from the jump's
  // origin instead (replay), the packets before it feeding the parser again.
  bool truehd_replay;
  // The unit that the first samples decoded come from, counted from the
  // first Block's timestamp: 0 when that Block starts with a major sync,
  // otherwise placed by Block timestamps (truehd_place) as the track starts.
  // Cue jumps wait for it.
  bool truehd_origin_known;
  uint64_t truehd_origin;
  wuffs_flac__decoder* flac;
  uint8_t* flac_cells;
  size_t flac_cells_size;
  int16_t flac_pcm[CHUNK * FLAC_MAX_CHANNELS];
  // The decoded Block: every FLAC frame in it, as interleaved S16.
  int16_t* flac_block;
  size_t flac_block_capacity;  // In samples per channel.
  // Whether a decoded Block has held exactly one frame, and none has held
  // more: then a fixed-size frame's samples come from STREAMINFO.
  bool flac_single;
  bool flac_multiple;
  // A FLAC frame failed: the next Block is timed by its timestamp.
  bool flac_gap;
  // The decoded or parsed Block's format and its first frame's sample
  // number (flac_numbered), the first Block's, and the output following
  // format changes (flac-pcm.h).
  uint32_t flac_rate;
  unsigned flac_channels;
  // The Block's runs of frames in one format: the first sample, its first
  // value in flac_block, the format; the last piece followed, and the
  // Block's samples.
  struct flac_piece {
    uint32_t start;
    size_t values;
    uint32_t rate;
    unsigned channels;
  } flac_piece[FLAC_PIECES];
  unsigned flac_pieces;
  unsigned flac_followed;
  uint32_t flac_total;
  bool flac_numbered;
  uint64_t flac_number;
  bool flac_first_numbered;
  uint64_t flac_first_number;
  struct flac_pcm_follower follow;
  // A format change ended the FLAC audio that plays (flac_pcm_follow).
  bool ended;
  // A Cue jump landed where the FLAC format or numbering shows a change
  // before it, or where no Vorbis packet could be placed (vorbis_place):
  // the scan restarts, ignoring the packets already handled.
  bool replay;
  uint64_t delivered;
  uint64_t delivered_at_jump;
  uint64_t ignore;
  wuffs_mp3__decoder* mp3;
  bool mp3_cold;  // A seek skipped decoding MP3 Blocks.
  // A seek's last MP3_WARM_FRAMES skipped MP3 Blocks, oldest first from
  // mp3_saved_first. When the track's last Block is decoded cold, they prime
  // the decoder first, so that a seek past the end presents the last Block
  // as continuous decoding does.
  uint8_t* mp3_saved[MP3_WARM_FRAMES];
  size_t mp3_saved_size[MP3_WARM_FRAMES], mp3_saved_capacity[MP3_WARM_FRAMES];
  unsigned mp3_saved_count, mp3_saved_first;
  wuffs_vorbis__decoder* vorbis;
  uint32_t vorbis_previous;  // The last audio packet's block size, 0 before one.
  bool vorbis_cold;          // A seek skipped decoding Vorbis packets.
  // A seek's last skipped Vorbis packet. When the track's last packet is
  // decoded cold, it primes the decoder first, so that a seek past the end
  // presents the last packet as continuous decoding does.
  uint8_t* vorbis_saved;
  size_t vorbis_saved_size, vorbis_saved_capacity;
  bool vorbis_saved_valid;
  uint64_t vorbis_laced;     // The samples of the Block's earlier laces.
  uint64_t vorbis_offset;    // Those before the packet in process.
  // After a Cue jump, Vorbis packets are placed from their Block timestamps
  // (vorbis_place) before any is decoded or presented.
  bool vorbis_placing;
  bool vorbis_placed_first;  // The jump's first audio packet has gone.
  bool vorbis_replay;        // Placing failed: decode on from the jump instead.
  int64_t vorbis_low;        // The candidates for the second audio packet's
  int64_t vorbis_high;       // start, in samples from the first packet's.
  uint64_t vorbis_since;     // The samples of the packets since the second.
  uint64_t vorbis_tick;      // A multiple of TimestampScale, in nanoseconds.
  int16_t vorbis_pcm[VORBIS_MAX_FRAMES * VORBIS_MAX_CHANNELS];
  uint8_t mp3_bytes[WUFFS_MP3__DECODER_DST_BYTES_MAX];
  int16_t mp3_pcm[MP3_FRAMES * 1152 * 2];
  wuffs_adpcm__decoder adpcm;
  int16_t* adpcm_pcm;  // A packet's ADPCM frames.
  size_t adpcm_capacity;
  wuffs_alac__decoder alac;
  struct pcm_s16_alac_buffers alac_buffers;  // A packet's ALAC frame.
  struct aac_pcm_output out;
};

static bool fail_run(struct run* run, const char* detail) {
  run->detail = detail;
  run->result = AUDIO_DECODE_ERROR;
  run->aborted = true;
  return false;
}

static bool clock_range(struct run* run) {
  return fail_run(run, "Matroska audio timestamp exceeds the playback clock range.");
}

static bool continuing(struct run* run) {
  if (run->keep_going && !run->keep_going(run->context)) {
    run->result = AUDIO_DECODE_STOPPED;
    run->aborted = true;
    return false;
  }
  return true;
}

static bool run_live(void* context) {
  struct run* run = context;
  return !run->aborted && continuing(run);
}

// The selected track can start late or end early. Poll through the
// intervening EBML headers and 64 KiB refills, including after a jump.
// Keep the full per-packet checks without a kernel poll at every header.
static bool scan_live(void* context) {
  struct run* run = context;
  return !run->aborted && ((run->scan_steps++ & 15) || continuing(run));
}

static bool read_packet(struct run* run, const struct matroska_codec_packet* p);

// Read a packet and undo its ContentEncoding into frame and frame_size.
static bool load_packet(struct run* run, const struct matroska_codec_packet* p) {
  if (run->loaded) {
    // undecodable() has just decoded it.
    run->loaded = false;
    return true;
  }
  if (!read_packet(run, p)) return false;
  const char* error = matroska_frame_decode(&run->content, run->packet, (size_t)p->size,
                                            &run->frame, &run->frame_size);
  return error ? fail_run(run, error) : true;
}

// Whether a compressed packet fails to decode or decodes to nothing. FFmpeg's
// demuxer drops such a frame (matroska_decode_buffer, matroska_parse_frame),
// and so does the player; FFmpeg also drops the rest of its Cluster, which
// is not copied (ebml/README.md). A packet that decodes stays loaded for
// load_packet.
static bool undecodable(struct run* run, const struct matroska_codec_packet* p, bool* drop) {
  *drop = false;
  run->loaded = false;
  if (!matroska_frame_may_drop(&run->track.content)) return true;
  if (!read_packet(run, p)) return false;
  const char* error = matroska_frame_decode(&run->content, run->packet, (size_t)p->size,
                                            &run->frame, &run->frame_size);
  if (error == matroska_frame_undecodable) {
    *drop = true;
    return true;
  }
  if (error) return fail_run(run, error);
  run->loaded = true;
  return true;
}

// Read a packet's stored bytes into run->packet.
static bool read_packet(struct run* run, const struct matroska_codec_packet* p) {
  if (p->data) return true;  // hold_payload already copied this frame to packet.
  if (p->size > SIZE_MAX / 2 || p->size > MAX_FLAC_FRAME ||
      (run->track.codec == MKV_AUDIO_AAC && run->track.content.compression ==
       MATROSKA_COMPRESSION_NONE && p->size > AAC_PCM_MAX_PACKET_BYTES) ||
      (run->track.codec == MKV_AUDIO_AC3 && run->track.content.compression ==
       MATROSKA_COMPRESSION_NONE && p->size > AC3_PCM_MAX_PACKET_BYTES)) {
    return fail_run(run, "Unsupported Matroska audio packet size.");
  }
  if (p->size > run->packet_capacity) {
    uint8_t* grown = realloc(run->packet, (size_t)p->size);
    if (!grown) return fail_run(run, "Could not allocate a Matroska audio packet.");
    run->packet = grown;
    run->packet_capacity = (size_t)p->size;
  }
  if (!read_at(run->file, p->offset, run->packet, (size_t)p->size)) {
    return fail_run(run, "Could not read a Matroska audio packet.");
  }
  return true;
}

static wuffs_base__status open_decoder(struct run* run) {
  if (run->track.codec == MKV_AUDIO_AC3) {
    const char* detail = ac3_pcm_open(&run->ac3);
    return wuffs_base__make_status(detail);
  }
  if (run->track.codec == MKV_AUDIO_PCM && run->track.pcm == PCM_S16_ALAC) {
    wuffs_base__status status =
        wuffs_alac__decoder__initialize(&run->alac, sizeof run->alac, WUFFS_VERSION, 0);
    if (status.repr) return status;
    if (!wuffs_alac__decoder__set_config(
            &run->alac, wuffs_base__make_slice_u8(run->track.alac_config,
                                                  sizeof run->track.alac_config))) {
      return wuffs_base__make_status("#mkv-audio: bad ALAC configuration");
    }
    if (!pcm_s16_alac_alloc(&run->alac_buffers, &run->alac)) {
      return wuffs_base__make_status("#mkv-audio: could not allocate the ALAC buffers");
    }
    return wuffs_base__make_status(NULL);
  }
  if (run->track.codec == MKV_AUDIO_PCM) {
    return wuffs_adpcm__decoder__initialize(&run->adpcm, sizeof run->adpcm, WUFFS_VERSION, 0);
  }
  if (run->track.codec == MKV_AUDIO_TRUEHD) {
    const char* detail =
        truehd_pcm_open(&run->truehd, strcmp(run->track.content.codec_id, "A_MLP") != 0);
    // The probe's format, so that silence can fill units before the first
    // that decodes.
    run->truehd.rate = run->track.rate;
    run->truehd.channels = run->track.channels;
    run->truehd.mask = run->track.format.core_mask;
    return wuffs_base__make_status(detail);
  }
  if (run->track.codec == MKV_AUDIO_VORBIS) {
    return wuffs_base__make_status(vorbis_configure(run->file, &run->track.content, run->vorbis)
                                       ? NULL
                                       : "#invalid Vorbis CodecPrivate");
  }
  if (run->track.codec == MKV_AUDIO_MP3) {
    wuffs_base__status status = wuffs_mp3__decoder__initialize(
        run->mp3, sizeof__wuffs_mp3__decoder(), WUFFS_VERSION, 0);
    if (!status.repr) wuffs_mp3__decoder__set_ffmpeg_rounding(run->mp3, mp3_audio_ffmpeg_rounding);
    return status;
  }
  if (run->track.codec == MKV_AUDIO_AAC) {
    return aac_pcm_open(&run->aac, &run->track.format, run->track.config,
                        run->track.config_size);
  }
  wuffs_base__status status = wuffs_flac__decoder__initialize(
      run->flac, sizeof__wuffs_flac__decoder(), WUFFS_VERSION, 0);
  if (status.repr) return status;
  status = wuffs_flac__decoder__configure(
      run->flac, wuffs_base__make_slice_u8(run->track.streaminfo, sizeof run->track.streaminfo));
  // FFmpeg's decoder ignores the CRC-16 footer; every other check holds.
  // Frames may change the rate and channel count, as FFmpeg follows them.
  if (!status.repr) wuffs_flac__decoder__set_options(run->flac, 1, 1);
  return status;
}

// The samples of a loaded MP3 Block's frames, from their headers alone,
// counting those of the track's sampling frequency and channel count.
static uint32_t mp3_count(struct run* run) {
  uint32_t samples = 0;
  size_t at = 0;
  const wuffs_base__slice_u8 all = wuffs_base__make_slice_u8((uint8_t*)run->frame, run->frame_size);
  for (unsigned i = 0; i < MP3_FRAMES; ++i) {
    uint32_t header = wuffs_mp3__decoder__header_at(run->mp3, all, at);
    uint32_t length = wuffs_mp3__decoder__frame_cut(run->mp3, all, at);
    if (!length) break;
    at += length;
    if (wuffs_mp3__decoder__header_sample_rate(run->mp3, header) == run->track.rate &&
        wuffs_mp3__decoder__header_channels(run->mp3, header) == run->track.channels) {
      samples += wuffs_mp3__decoder__header_samples(run->mp3, header);
    }
  }
  return samples;
}

// Read and decode a packet. Returns its samples per channel, 0 on error.
// A FLAC Block's first frame header: its format, number and size, without
// decoding it. A header that does not parse keeps the last Block's format
// and takes STREAMINFO's block size.
static bool flac_header(struct run* run, const struct matroska_codec_packet* p,
                        uint32_t* samples) {
  uint8_t bytes[16];
  const uint8_t* header = bytes;
  size_t size = p->size < sizeof bytes ? (size_t)p->size : sizeof bytes;
  if (run->track.content.compression == MATROSKA_COMPRESSION_NONE && !run->loaded) {
    if (!read_at(run->file, p->offset, bytes, size)) {
      return fail_run(run, "Could not read a Matroska FLAC Block.");
    }
  } else {
    if (!load_packet(run, p)) return false;
    run->loaded = true;  // For the decode that may follow.
    header = run->frame;
    size = run->frame_size < sizeof bytes ? run->frame_size : sizeof bytes;
  }
  uint32_t rate, block;
  unsigned channels;
  uint64_t number;
  *samples = run->track.flac_max_block;
  run->flac_numbered = false;
  bool variable;
  if (flac_pcm_header_format(header, size, run->track.rate, &rate, &channels, &block, &number,
                             &variable)) {
    *samples = block;
    run->flac_rate = rate;
    run->flac_channels = channels;
    run->flac_numbered = variable || number <= UINT64_MAX / run->track.flac_max_block;
    run->flac_number = variable ? number : number * run->track.flac_max_block;
  }
  run->flac_piece[0] = (struct flac_piece){0, 0, run->flac_rate, run->flac_channels};
  run->flac_pieces = 1;
  run->flac_total = *samples;
  return true;
}

// Decode an MP3 Block's frames in turn to run->mp3_pcm. A frame that fails
// presents nothing.
static uint32_t mp3_decode(struct run* run, const uint8_t* frame, size_t frame_size) {
  uint32_t frames = 0;
  size_t at = 0;
  const wuffs_base__slice_u8 all = wuffs_base__make_slice_u8((uint8_t*)frame, frame_size);
  for (unsigned i = 0; i < MP3_FRAMES; ++i) {
    size_t n = wuffs_mp3__decoder__frame_cut(run->mp3, all, at);
    if (!n) break;
    const uint8_t* q = frame + at;
    wuffs_base__status status = wuffs_mp3__decoder__decode(
        run->mp3, wuffs_base__make_slice_u8((uint8_t*)q, n),
        wuffs_base__make_slice_u8(run->mp3_bytes, sizeof run->mp3_bytes));
    at += n;
    if (status.repr || wuffs_mp3__decoder__sample_rate(run->mp3) != run->track.rate ||
        wuffs_mp3__decoder__channels(run->mp3) != run->track.channels) {
      continue;
    }
    uint32_t count = wuffs_mp3__decoder__samples(run->mp3);
    int16_t* out = run->mp3_pcm + (size_t)frames * run->track.channels;
    for (size_t k = 0; k < (size_t)count * run->track.channels; ++k) {
      out[k] = (int16_t)(uint16_t)(run->mp3_bytes[2 * k] | (run->mp3_bytes[2 * k + 1] << 8));
    }
    frames += count;
  }
  return frames;
}

static wuffs_base__status decode_aac(struct run* run, uint64_t offset,
                                     const uint8_t* frame, size_t size) {
  run->aac.key = offset;
  bool counting = MOONSHOT_STAGE_ENABLED() || ms_trace_enabled();
  uint32_t noise = counting ? wuffs_aac__decoder__pns_state(run->aac.decoder) : 0;
  wuffs_base__status status = aac_pcm_decode(&run->aac, &run->track.format, frame, size);
  if (local_aac_seek && run->aac.token && status.repr) aac_history_mkv_local(run->aac.token, true);
  if (counting) {
    run->lc_noise += noise != wuffs_aac__decoder__pns_state(run->aac.decoder);
    MS_TRACE(AUDIO_MKV_AAC, offset, run->aac.scan, status.repr != NULL, run->lc_noise);
    if (run->aac.scan && !(++run->lc_scanned & 4095)) {
      MOONSHOT_STAGE(54, run->emit != NULL, run->lc_scanned, run->lc_noise, run->index, offset);
    }
  }
  return status;
}

static uint32_t decode_ac3(struct run* run, bool discard) {
  const char* detail = ac3_pcm_packet(&run->ac3, run->frame, run->frame_size, discard);
  if (!detail && run->ac3.samples != run->track.format.frame) {
    detail = "An AC-3 packet's sample count departs from the first packet's.";
  }
  return detail ? (fail_run(run, detail), 0) : run->ac3.samples;
}

static uint32_t decode_packet(struct run* run, const struct matroska_codec_packet* p) {
  if (!load_packet(run, p)) return 0;
  wuffs_base__status status;
  if (run->track.codec == MKV_AUDIO_AAC) {
    status = decode_aac(run, p->offset, run->frame, run->frame_size);
    if (status.repr) {
      return fail_run(run, aac_pcm_unsupported(status) ? aac_pcm_unsupported_detail : status.repr),
             0;
    }
    return run->track.format.frame;
  }
  if (run->track.codec == MKV_AUDIO_AC3) return decode_ac3(run, false);
  if (run->track.codec == MKV_AUDIO_TRUEHD) {
    const char* detail = truehd_pcm_decode(&run->truehd, run->frame, run->frame_size);
    return detail ? (fail_run(run, detail), 0) : run->truehd.samples;
  }
  if (run->track.codec == MKV_AUDIO_MP3) return mp3_decode(run, run->frame, run->frame_size);
  if (run->track.codec == MKV_AUDIO_PCM && run->track.pcm == PCM_S16_ALAC) {
    // ALAC: a frame a packet. One that fails is dropped, as FFmpeg drops it.
    return pcm_s16_alac_packet(&run->alac, &run->alac_buffers, run->frame, run->frame_size);
  }
  if (run->track.codec == MKV_AUDIO_PCM) {
    // ADPCM: each frame of the packet in turn.
    size_t need = pcm_s16_adpcm_capacity(run->frame_size, run->track.channels);
    if (need > run->adpcm_capacity) {
      int16_t* grown = realloc(run->adpcm_pcm, need * sizeof *grown);
      if (!grown) return fail_run(run, "Could not allocate the ADPCM buffer."), 0;
      run->adpcm_pcm = grown;
      run->adpcm_capacity = need;
    }
    size_t frames = pcm_s16_adpcm_packet(&run->adpcm, run->track.pcm, run->frame, run->frame_size,
                                         run->track.channels, run->track.adpcm_align,
                                         run->track.adpcm_bits, run->adpcm_pcm,
                                         run->adpcm_capacity);
    if (frames > UINT32_MAX / 2) return fail_run(run, "Unsupported Matroska audio packet size."), 0;
    return (uint32_t)frames;
  }
  // Every FLAC frame in the Block, as FFmpeg's decoder takes them in turn
  // from one packet. A frame that fails ends the Block's frames, as FFmpeg
  // then drops the rest of the packet; fewer than 10 bytes left, too short
  // for a frame, are ignored as FFmpeg ignores them. Only the CRC-16 footer
  // may fail, as FFmpeg's decoder does not check it.
  uint32_t total = 0;
  size_t at = 0, values = 0;
  unsigned frames = 0;
  run->flac_pieces = 0;
  run->flac_total = 0;
  while (run->frame_size - at >= 10) {
    status = wuffs_flac__decoder__decode(
        run->flac, wuffs_base__make_slice_u8((uint8_t*)run->frame + at, run->frame_size - at),
        wuffs_base__make_slice_u8(run->flac_cells, run->flac_cells_size));
    if (status.repr) {
      run->flac_gap = true;
      break;
    }
    uint32_t samples = wuffs_flac__decoder__samples_per_channel(run->flac);
    uint32_t rate = wuffs_flac__decoder__sample_rate(run->flac);
    unsigned format = wuffs_flac__decoder__channel_count(run->flac);
    if (!frames) {
      run->flac_rate = rate;
      run->flac_channels = format;
      uint64_t number = wuffs_flac__decoder__coded_number(run->flac);
      run->flac_numbered = wuffs_flac__decoder__variable_blocking(run->flac) ||
                           number <= UINT64_MAX / run->track.flac_max_block;
      run->flac_number = wuffs_flac__decoder__variable_blocking(run->flac)
                             ? number
                             : number * run->track.flac_max_block;
    }
    if (!frames || rate != run->flac_piece[run->flac_pieces - 1].rate ||
        format != run->flac_piece[run->flac_pieces - 1].channels) {
      // FFmpeg's decoder takes the Block's frames in turn, each in its own
      // format, so the output follows a change within a Block too.
      if (run->flac_pieces == FLAC_PIECES) break;
      run->flac_piece[run->flac_pieces++] = (struct flac_piece){total, values, rate, format};
    }
    if (total > UINT32_MAX / 2 - samples) break;
    if ((size_t)total + samples > run->flac_block_capacity) {
      size_t capacity = 2 * ((size_t)total + samples);
      // Room for any channel count, as the format may change.
      int16_t* grown = realloc(run->flac_block, capacity * FLAC_PCM_MAX_CHANNELS * sizeof *grown);
      if (!grown) return fail_run(run, "Could not allocate a Matroska FLAC Block."), 0;
      run->flac_block = grown;
      run->flac_block_capacity = capacity;
    }
    for (uint32_t done = 0; done < samples;) {
      uint32_t n = samples - done < CHUNK ? samples - done : CHUNK;
      flac_pcm_to_s16(run->flac_cells, format, run->track.flac_depth, samples, done, n,
                      run->flac_block + values + (size_t)done * format);
      done += n;
    }
    values += (size_t)samples * format;
    total += samples;
    run->flac_total = total;
    at += (size_t)wuffs_flac__decoder__frame_size(run->flac);
    frames++;
  }
  if (frames == 1 && at == run->frame_size) {
    run->flac_single = true;
  } else if (frames > 1) {
    run->flac_multiple = true;
  }
  return total;
}

static bool time_at(const struct run* run, uint64_t position, int64_t* ns) {
  // FLAC times each segment of one format from its own origin.
  if (run->follow.open) return flac_pcm_follower_time(&run->follow, position, ns);
  int64_t offset;
  if (!samples_ns(position, run->track.rate, &offset) ||
      (run->origin_ns > 0 && offset > INT64_MAX - run->origin_ns)) return false;
  *ns = run->origin_ns + offset;
  return true;
}

// The packet's time: its Block's timestamp less CodecDelay, then the
// earlier frames of its lace when the track has no DefaultDuration.
static bool packet_time(const struct run* run, const struct matroska_codec_packet* p,
                        uint32_t samples, int64_t* ns) {
  *ns = p->pts_ns;
  if (p->has_pts || !p->lace_index) return true;
  // Laced Vorbis packets vary in size, and the priming packet presents
  // nothing (Vorbis I section 4.3.8).
  uint64_t before = run->track.codec == MKV_AUDIO_VORBIS ? run->vorbis_offset
                                                         : (uint64_t)p->lace_index * samples;
  int64_t offset;
  if (!samples_ns(before, run->track.rate, &offset) ||
      (*ns > 0 && offset > INT64_MAX - *ns)) return false;
  *ns += offset;
  return true;
}

// Nanoseconds to samples, as FFmpeg rescales DiscardPadding and CodecDelay.
static bool ns_samples(const struct run* run, uint64_t ns, uint64_t* samples) {
  int64_t value;
  if (ns > (uint64_t)INT64_MAX || !rescale((int64_t)ns, run->track.rate, (uint64_t)NS, &value)) {
    return false;
  }
  *samples = (uint64_t)value;
  return true;
}

// The first packet's skip: CodecDelay or its negative DiscardPadding,
// whichever is larger, then the samples its Block timestamp puts before
// zero (RFC 9559 section 11.2).
static bool start_skip(struct run* run, const struct matroska_codec_packet* p,
                       uint64_t* skip) {
  uint64_t delay;
  if (!ns_samples(run, run->track.codec_delay_ns, &delay)) {
    return fail_run(run, "Unsupported Matroska CodecDelay.");
  }
  // The Vorbis decoder itself discards what CodecDelay counts, the priming
  // packet's samples (RFC 9559 describes CodecDelay as samples "discarded by
  // the decoder"), so the first packet that presents samples skips none for
  // it: CodecDelay only shifts its timestamp. FFmpeg loses the skip with the
  // priming packet, which presents nothing.
  if (run->track.codec == MKV_AUDIO_VORBIS) delay = 0;
  if (delay > *skip) *skip = delay;
  if (p->pts_ns < 0 && run->track.codec_delay_ns <= (uint64_t)INT64_MAX) {
    int64_t block = p->pts_ns + (int64_t)run->track.codec_delay_ns;
    if (block < 0) {
      uint64_t before = (uint64_t)0 - (uint64_t)block;
      uint64_t rate = run->track.rate;
      uint64_t samples = before / (uint64_t)NS * rate +
                         ((before % (uint64_t)NS) * rate + (uint64_t)NS - 1) / (uint64_t)NS;
      if (samples > UINT64_MAX - *skip) return clock_range(run);
      *skip += samples;
    }
  }
  return true;
}

// Follow the Block's formats through piece upto, its samples from start on
// being at position.
static bool flac_follow_upto(struct run* run, unsigned upto, uint32_t start, uint64_t position) {
  for (unsigned k = run->flac_followed + 1; k <= upto && k < run->flac_pieces; ++k) {
    const struct flac_piece* piece = &run->flac_piece[k];
    enum audio_decode_result step;
    run->flac_followed = k;
    uint64_t at = position + (piece->start > start ? piece->start - start : 0);
    if (!flac_pcm_follow(&run->follow, run->emit ? &run->out : NULL, piece->rate,
                         piece->channels, at, &step, &run->detail)) {
      if (step != AUDIO_DECODE_COMPLETE) return fail_run(run, run->detail);
      // Play what came before the change, as for native FLAC.
      run->ended = true;
      return false;
    }
  }
  return true;
}

// Present frames [start, start + count) of the decoded FLAC Block, each
// piece in its format.
static bool present_flac(struct run* run, uint32_t start, uint32_t count, uint64_t position) {
  for (unsigned k = 0; k < run->flac_pieces; ++k) {
    const struct flac_piece* piece = &run->flac_piece[k];
    uint32_t end = k + 1 < run->flac_pieces ? run->flac_piece[k + 1].start : run->flac_total;
    uint32_t lo = piece->start > start ? piece->start : start;
    uint32_t hi = end < start + count ? end : start + count;
    if (lo >= hi) continue;
    if (!flac_follow_upto(run, k, start, position)) return false;
    for (uint32_t i = lo; i < hi;) {
      uint32_t n = hi - i < CHUNK ? hi - i : CHUNK;
      enum audio_decode_result step = flac_pcm_present(
          &run->follow, &run->out,
          run->flac_block + piece->values + (size_t)(i - piece->start) * piece->channels, n,
          position + (i - start), &run->detail);
      if (step != AUDIO_DECODE_COMPLETE) {
        run->result = step;
        run->aborted = true;
        return false;
      }
      i += n;
    }
  }
  return true;
}

// Present frames [start, start + count) of the decoded packet.
static bool present(struct run* run, uint32_t start, uint32_t count,
                    uint64_t position) {
  if (run->track.codec == MKV_AUDIO_FLAC) return present_flac(run, start, count, position);
  for (uint32_t done = 0; done < count;) {
    uint32_t n = count - done < CHUNK ? count - done : CHUNK;
    int64_t begin_ns;
    if (!time_at(run, position + done, &begin_ns)) return clock_range(run);
    enum audio_decode_result step;
    if (run->track.codec == MKV_AUDIO_AAC || run->track.codec == MKV_AUDIO_AC3) {
      const uint8_t* words = run->track.codec == MKV_AUDIO_AAC ? run->aac.words : run->ac3.words;
      step = aac_pcm_present(&run->out, words, start + done, n, position + done, begin_ns,
                             run->emit, run->context, &run->detail);
    } else if (run->track.codec == MKV_AUDIO_TRUEHD) {
      step = aac_pcm_present_s16(&run->out,
                                 run->truehd.pcm + (size_t)(start + done) * run->track.channels,
                                 n, position + done, begin_ns, run->emit, run->context,
                                 &run->detail);
    } else if (run->track.codec == MKV_AUDIO_MP3) {
      step = aac_pcm_present_s16(&run->out,
                                 run->mp3_pcm + (size_t)(start + done) * run->track.channels, n,
                                 position + done, begin_ns, run->emit, run->context,
                                 &run->detail);
    } else if (run->track.codec == MKV_AUDIO_PCM && pcm_s16_framed(run->track.pcm)) {
      const int16_t* decoded =
          run->track.pcm == PCM_S16_ALAC ? run->alac_buffers.pcm : run->adpcm_pcm;
      step = aac_pcm_present_s16(&run->out, decoded + (size_t)(start + done) * run->track.channels,
                                 n, position + done, begin_ns, run->emit, run->context,
                                 &run->detail);
    } else if (run->track.codec == MKV_AUDIO_VORBIS) {
      step = aac_pcm_present_s16(&run->out,
                                 run->vorbis_pcm + (size_t)(start + done) * run->track.channels,
                                 n, position + done, begin_ns, run->emit, run->context,
                                 &run->detail);
    } else if (run->track.codec == MKV_AUDIO_PCM) {
      pcm_s16_convert(run->track.pcm,
                      run->frame + (size_t)(start + done) * run->track.pcm_frame_bytes,
                      (size_t)n * run->track.channels, run->flac_pcm);
      step = aac_pcm_present_s16(&run->out, run->flac_pcm, n, position + done, begin_ns,
                                 run->emit, run->context, &run->detail);
    } else {
      return false;
    }
    if (step != AUDIO_DECODE_COMPLETE) {
      run->result = step;
      run->aborted = true;
      return false;
    }
    done += n;
  }
  return true;
}

// floor(t * rate / NS), for |t| below 2^62.
static int64_t floor_samples(int64_t t, uint32_t rate) {
  int64_t whole = t / NS, part = t % NS;
  if (part < 0) {
    part += NS;
    whole -= 1;
  }
  return whole * (int64_t)rate + (int64_t)((uint64_t)part * rate / NS);
}

// floor(a / b) for b > 0.
static int64_t floor_div(int64_t a, int64_t b) {
  int64_t q = a / b;
  return q - (a % b < 0);
}

static uint64_t gcd64(uint64_t a, uint64_t b) {
  while (b) {
    uint64_t t = a % b;
    a = b;
    b = t;
  }
  return a;
}

// A Cue jump: the packets after it are placed by vorbis_place.
static void vorbis_jump(struct run* run) {
  run->vorbis_placing = true;
  run->vorbis_placed_first = false;
  run->vorbis_low = INT64_MIN;
  run->vorbis_high = INT64_MAX;
  run->vorbis_since = 0;
  // Block timestamps are whole TimestampScale ticks before CodecDelay.
  uint64_t at = (uint64_t)run->first_ns + run->track.codec_delay_ns;
  run->vorbis_tick = (int64_t)at < 0 ? (uint64_t)0 - at : at;
  run->vorbis_previous = 0;
  run->vorbis_cold = true;
  run->vorbis_saved_valid = false;
  run->index = run->index > 2 ? run->index : 2;
  run->skip = 0;
  run->out.active = false;
  run->skipped = true;
}

// Places a packet after a Cue jump, or returns false with vorbis_replay set
// to decode on from the jump's origin instead.
//
// Continuous decoding times every packet by the samples before it, from the
// first one's timestamp. Each packet's samples are its block size and the
// previous one's over four, so every packet starts a multiple of step =
// gcd(short / 2, (short + long) / 4, long / 2) samples after the first. A
// Block timestamp is its packet's first sample's time, rounded to whole
// TimestampScale ticks as muxers write it, so it and the first packet's lie
// within one tick of the exact difference. The jump's first audio packet
// only primes the restarted decoder; its predecessor's block size is
// unknown, so it bounds the next packet's start but has no place itself.
// Packets are skipped without decoding, as continuous decoding skips them
// wherever they lie, until one has to be decoded (or the last arrives):
// then the one start that agrees with every timestamp so far places it, and
// decoding goes on as continuous decoding does. No start, or more than one
// then, replays the packets after the jump's origin instead.
static bool vorbis_place(struct run* run, const struct matroska_codec_packet* p, bool last,
                         uint32_t block, uint32_t nominal) {
  if (!block && !last) return true;  // A packet that is not audio has no samples.
  uint32_t rate = run->track.rate;
  int64_t shorter = (int64_t)wuffs_vorbis__decoder__blocksize(run->vorbis, false);
  int64_t longer = (int64_t)run->track.vorbis_long;
  int64_t step = (int64_t)gcd64(gcd64((uint64_t)shorter / 2, (uint64_t)(shorter + longer) / 4),
                                (uint64_t)longer / 2);
  const int64_t limit = (int64_t)1 << 61;
  if (block && !p->lace_index && step > 0) {
    uint64_t at = (uint64_t)p->pts_ns + run->track.codec_delay_ns;
    run->vorbis_tick = gcd64(run->vorbis_tick, (int64_t)at < 0 ? (uint64_t)0 - at : at);
    int64_t tick = (int64_t)run->vorbis_tick;
    int64_t t = p->pts_ns - run->first_ns;
    if (tick && tick < limit && p->pts_ns > -limit && p->pts_ns < limit && run->first_ns > -limit &&
        run->first_ns < limit) {
      int64_t low = -floor_samples(-(t - tick), rate);
      int64_t high = floor_samples(t + tick, rate);
      if (!run->vorbis_placed_first) {
        low += (shorter + block) / 4;
        high += (longer + block) / 4;
      } else {
        low -= (int64_t)run->vorbis_since;
        high -= (int64_t)run->vorbis_since;
      }
      if (low > run->vorbis_low) run->vorbis_low = low;
      if (high < run->vorbis_high) run->vorbis_high = high;
    }
  }
  // The starts that agree with every timestamp so far, multiples of step.
  bool bounded = step > 0 && run->vorbis_low > -limit && run->vorbis_high < limit;
  int64_t lowest = bounded ? -floor_div(-run->vorbis_low, step) * step : 0;
  int64_t highest = bounded ? floor_div(run->vorbis_high, step) * step : 0;
  if (!bounded || lowest > highest) {
    run->vorbis_replay = true;
    return false;
  }
  // The latest this packet's samples may end. One start left places the
  // packets only when one has to be decoded, or at the last: until then,
  // later timestamps may still disagree with it.
  int64_t end;
  if (!run->vorbis_placed_first) {
    end = highest;  // Where the next packet's start.
  } else {
    end = highest + (int64_t)run->vorbis_since + nominal;
  }
  uint64_t ends = end > (int64_t)run->elapsed ? (uint64_t)(end - (int64_t)run->elapsed) : 0;
  int64_t warm_ns;
  bool skipped = !last && end <= limit &&
                 time_at(run, ends + run->track.vorbis_long / 2, &warm_ns) &&
                 warm_ns <= run->skip_end;
  if (!skipped && run->vorbis_placed_first && lowest == highest) {
    int64_t start = lowest + (int64_t)run->vorbis_since;
    if (start < (int64_t)run->elapsed) {
      run->vorbis_replay = true;
      return false;
    }
    run->position = (uint64_t)(start - (int64_t)run->elapsed);
    run->vorbis_placing = false;
    return true;
  }
  // Continuous decoding must skip it without decoding wherever it lies
  // (vorbis_packet): its samples end half a long block before the preroll.
  if (!skipped) {
    run->vorbis_replay = true;
    return false;
  }
  if (!run->vorbis_placed_first) {
    run->vorbis_placed_first = true;
  } else {
    run->vorbis_since += nominal;
  }
  return true;
}

// Decode a Vorbis packet, or only read its block size while a seek skips
// packets or a scan counts samples. Sets the samples it presents: the
// previous and current block sizes over four, none for the first packet or
// one that fails to decode.
// Keep the Block in run->frame as the latest one a seek skipped, dropping
// the oldest kept when MP3_WARM_FRAMES are.
static bool mp3_save(struct run* run) {
  unsigned slot = (run->mp3_saved_first + run->mp3_saved_count) % MP3_WARM_FRAMES;
  if (run->mp3_saved_count == MP3_WARM_FRAMES) {
    run->mp3_saved_first = (run->mp3_saved_first + 1) % MP3_WARM_FRAMES;
  } else {
    run->mp3_saved_count++;
  }
  if (run->frame_size > run->mp3_saved_capacity[slot]) {
    uint8_t* grown = realloc(run->mp3_saved[slot], run->frame_size);
    if (!grown) return fail_run(run, "Could not allocate the MP3 Block copy.");
    run->mp3_saved[slot] = grown;
    run->mp3_saved_capacity[slot] = run->frame_size;
  }
  if (run->frame_size) memcpy(run->mp3_saved[slot], run->frame, run->frame_size);
  run->mp3_saved_size[slot] = run->frame_size;
  return true;
}

// Restart the MP3 decoder from a flush, primed by the Blocks a seek skipped
// last when the Block about to decode is the track's last. Their samples
// are not presented.
static void mp3_restart(struct run* run, bool last) {
  wuffs_mp3__decoder__flush(run->mp3);
  for (unsigned i = 0; last && i < run->mp3_saved_count; ++i) {
    unsigned slot = (run->mp3_saved_first + i) % MP3_WARM_FRAMES;
    mp3_decode(run, run->mp3_saved[slot], run->mp3_saved_size[slot]);
  }
  run->mp3_saved_count = 0;
  run->mp3_saved_first = 0;
}

// Keep the packet in run->frame as the last one a seek skipped.
static bool vorbis_save(struct run* run) {
  if (run->frame_size > run->vorbis_saved_capacity) {
    uint8_t* grown = realloc(run->vorbis_saved, run->frame_size);
    if (!grown) return fail_run(run, "Could not allocate the Vorbis packet copy.");
    run->vorbis_saved = grown;
    run->vorbis_saved_capacity = run->frame_size;
  }
  if (run->frame_size) memcpy(run->vorbis_saved, run->frame, run->frame_size);
  run->vorbis_saved_size = run->frame_size;
  run->vorbis_saved_valid = true;
  return true;
}

static bool vorbis_packet(struct run* run, const struct matroska_codec_packet* p, bool last,
                          uint32_t* samples) {
  if (!load_packet(run, p)) return false;
  if (!p->lace_index) run->vorbis_laced = 0;
  run->vorbis_offset = run->vorbis_laced;
  wuffs_base__slice_u8 src = wuffs_base__make_slice_u8((uint8_t*)run->frame, run->frame_size);
  uint32_t block = wuffs_vorbis__decoder__packet_block_size(run->vorbis, src);
  uint32_t nominal = block && run->vorbis_previous ? (run->vorbis_previous + block) / 4 : 0;
  if (run->vorbis_placing) {
    if (!vorbis_place(run, p, last, block, nominal)) return false;
    if (run->vorbis_placing) {
      // Skipped without decoding, wherever it lies.
      if (!vorbis_save(run)) return false;
      if (block) run->vorbis_previous = block;
      *samples = nominal;
      run->vorbis_laced += nominal;
      return true;
    }
  }
  bool skip = !run->emit;
  if (run->emit && run->lead_found && !last && run->skip_end != INT64_MIN) {
    // Packets ending half a long block before the preroll need no decoding:
    // the first one decoded after them then ends before the preroll too.
    int64_t warm_ns;
    skip = time_at(run, run->position + nominal + run->track.vorbis_long / 2, &warm_ns) &&
           warm_ns <= run->skip_end;
    if (skip) run->vorbis_cold = true;
  }
  if (skip) {
    if (run->emit && !vorbis_save(run)) return false;
    if (block) run->vorbis_previous = block;
    *samples = nominal;
    run->vorbis_laced += nominal;
    return true;
  }
  bool primed = run->vorbis_cold;
  if (primed) wuffs_vorbis__decoder__restart(run->vorbis);
  run->vorbis_cold = false;
  if (primed && last && run->vorbis_saved_valid) {
    // The packet skipped before the last primes the decoder, which then
    // presents the last packet's samples.
    primed = wuffs_vorbis__decoder__decode(
                 run->vorbis,
                 wuffs_base__make_slice_u8(run->vorbis_saved, run->vorbis_saved_size),
                 wuffs_base__make_slice_u8((uint8_t*)run->vorbis_pcm, sizeof run->vorbis_pcm))
                 .repr != NULL;
  }
  run->vorbis_saved_valid = false;
  wuffs_base__status status = wuffs_vorbis__decoder__decode(
      run->vorbis, src,
      wuffs_base__make_slice_u8((uint8_t*)run->vorbis_pcm, sizeof run->vorbis_pcm));
  if (status.repr) {
    *samples = 0;  // FFmpeg drops a packet that fails to decode.
    return true;
  }
  if (block) run->vorbis_previous = block;
  *samples = wuffs_vorbis__decoder__frames(run->vorbis);
  if (primed && nominal) {
    // Only timing: the restarted decoder presents nothing for this packet,
    // which ends before the preroll unless it is the last.
    memset(run->vorbis_pcm, 0, (size_t)nominal * run->track.channels * sizeof(int16_t));
    *samples = nominal;
  }
  run->vorbis_laced += *samples;
  return true;
}

// Give up on placing the units after a TrueHD Cue jump: run_audio replays
// from the jump's origin instead.
static bool truehd_unplaced(struct run* run) {
  run->truehd_replay = true;
  return false;
}

// TrueHD units carry no time, and after a Cue jump the units skipped are not
// counted. Block timestamps, rounded to TimestampScale ticks, place them: the
// first unit counted since the jump is unit m of the track if every Block
// that starts at a unit boundary, after the jump, is within half a tick of
// unit m + before's exact time (muxers round to the nearest tick). The
// greatest common divisor of the Block times bounds the tick from above.
// Sets *m and returns 1 when exactly one m fits, 0 while several still do
// (or too few Blocks bound the tick), and -1 when none does.
static int truehd_place(const struct run* run, int64_t* m) {
  size_t n = run->truehd_constraints;
  if (n < TRUEHD_PLACE_MIN_CONSTRAINTS) return 0;
  uint64_t tick = 0;
  for (size_t k = 0; k < n; ++k) tick = gcd64(tick, (uint64_t)run->truehd_time[k]);
  if (!tick) return -1;
  const uint64_t unit = run->track.format.frame;
  // The first constraint's nearest unit, then its neighbours.
  int64_t estimate;
  if (!unit || !rescale(run->truehd_time[0], run->track.rate, (uint64_t)NS * unit, &estimate)) {
    return -1;
  }
  estimate -= (int64_t)run->truehd_before[0];
  // The units within half a tick of the first constraint, and two more.
  int64_t radius;
  if (!rescale((int64_t)(tick / 2), run->track.rate, (uint64_t)NS * unit, &radius)) return -1;
  if (radius > 64) return 0;
  radius += 2;
  int fits = 0;
  for (int64_t candidate = estimate - radius; candidate <= estimate + radius; ++candidate) {
    bool fit = true;
    for (size_t k = 0; fit && k < n; ++k) {
      int64_t index = candidate + (int64_t)run->truehd_before[k];
      int64_t ns;
      fit = index >= 0 && (uint64_t)index <= (uint64_t)INT64_MAX / unit &&
            rescale(index * (int64_t)unit, NS, run->track.rate, &ns);
      // One nanosecond more for rescale's rounding.
      uint64_t error = fit ? (uint64_t)(ns > run->truehd_time[k] ? ns - run->truehd_time[k]
                                                               : run->truehd_time[k] - ns)
                           : 0;
      fit = fit && 2 * error <= tick + 2;
    }
    if (fit) {
      *m = candidate;
      ++fits;
    }
  }
  return fits == 1 ? 1 : fits ? 0 : -1;
}

// Count a TrueHD packet after a Cue jump, until Block timestamps place the
// units. The parser restarts at the jump and finds the next major sync, as
// FFmpeg's does after a seek. Returns false to stop the scan; sets *placed
// and *before (the units before this packet's) once the units are placed.
static bool truehd_placing(struct run* run, const struct matroska_codec_packet* p,
                           bool* placed, uint64_t* position) {
  *placed = false;
  bool boundary = run->truehd_counted && !run->truehd.carry_size;
  uint64_t before = run->truehd_counted;
  if (!load_packet(run, p)) return false;
  const char* detail = truehd_pcm_count(&run->truehd, run->frame, run->frame_size);
  if (detail) return fail_run(run, detail);
  run->truehd_counted += run->truehd.units;
  if (boundary && !p->lace_index && p->pts_ns > run->first_ns &&
      run->truehd_constraints < TRUEHD_PLACE_CONSTRAINTS) {
    run->truehd_time[run->truehd_constraints] = p->pts_ns - run->first_ns;
    run->truehd_before[run->truehd_constraints] = before;
    run->truehd_constraints++;
  }
  int64_t m = 0;
  int result = truehd_place(run, &m);
  if (result < 0) return truehd_unplaced(run);
  if (result > 0) {
    // Samples since the first packet, before this packet's units.
    if (m < (int64_t)run->truehd_origin) return truehd_unplaced(run);
    uint64_t at = ((uint64_t)m - run->truehd_origin + before) * run->track.format.frame;
    *position = at > run->elapsed ? at - run->elapsed : 0;
    *placed = true;
    run->truehd_placing = false;
    return true;
  }
  if (run->truehd_counted > TRUEHD_PLACE_MAX_UNITS ||
      run->truehd_constraints >= TRUEHD_PLACE_CONSTRAINTS) {
    return truehd_unplaced(run);
  }
  return true;
}

// Process one packet of the selected track. last is true for the final one.
static bool process(struct run* run, const struct matroska_codec_packet* p, bool last) {
  if (!continuing(run)) return false;
  bool drop;
  if (!undecodable(run, p, &drop)) return false;
  if (drop) return true;
  bool aac = run->track.codec == MKV_AUDIO_AAC;
  // AAC packets give the configuration's frame length, 1,024 or 960 samples
  // (or the SBR output's), and AC-3 packets every one the first one's. A
  // FLAC frame is decoded to learn its size, unless STREAMINFO fixes it and
  // the frame is not presented.
  bool framed = aac || run->track.codec == MKV_AUDIO_AC3;
  uint32_t samples = run->track.format.frame;
  bool decoded = false;
  bool pcm = run->track.codec == MKV_AUDIO_PCM;
  bool mp3 = run->track.codec == MKV_AUDIO_MP3;
  bool truehd = run->track.codec == MKV_AUDIO_TRUEHD;
  bool vorbis = run->track.codec == MKV_AUDIO_VORBIS;
  bool flac = run->track.codec == MKV_AUDIO_FLAC;
  if (truehd && !run->index && !p->lace_index) {
    if (!load_packet(run, p)) return false;
    run->loaded = true;  // For the branch below.
    run->truehd_origin_known =
        run->truehd.decoder &&
        wuffs_truehd__decoder__is_major_sync(
            run->truehd.decoder, wuffs_base__make_slice_u8((uint8_t*)run->frame, run->frame_size));
  }
  // Otherwise the units decoded from the start are placed as after a jump.
  const bool truehd_origin = truehd && run->cues && !run->truehd_origin_known &&
                             !run->truehd_placing && !run->resync;
  const bool truehd_boundary = run->truehd_counted && !run->truehd.carry_size;
  const uint64_t truehd_before = run->truehd_counted;
  if (truehd && run->resync) {
    // A Cue jump: the units skipped are not counted, so the parser starts
    // afresh and the units' place comes from Block timestamps.
    run->resync = false;
    run->index = run->index > 2 ? run->index : 2;
    run->skip = 0;
    run->out.active = false;
    run->skipped = true;
    const char* detail = truehd_pcm_open(&run->truehd, run->truehd.truehd);
    if (detail) return fail_run(run, detail);
    run->truehd_cold = true;
    run->truehd_placing = true;
    run->truehd_counted = 0;
    run->truehd_constraints = 0;
  }
  if (truehd && run->truehd_placing) {
    bool placed;
    uint64_t position;
    // The last packet is presented, so it needs its place beforehand.
    if (last) return truehd_unplaced(run);
    if (!truehd_placing(run, p, &placed, &position)) return false;
    if (!placed) return true;
    // The packet's units follow at their place. The decoder's warm-up must
    // still fit before the preroll.
    int64_t warm_ns;
    run->position = position + run->truehd.samples;
    run->index++;
    if (!time_at(run, run->position + (uint64_t)TRUEHD_WARM_UNITS * run->track.format.frame,
                 &warm_ns) ||
        warm_ns > run->skip_end) {
      return truehd_unplaced(run);
    }
    return true;
  }
  if (vorbis) {
    if (!vorbis_packet(run, p, last, &samples)) return false;
    if (run->vorbis_placing) return true;  // Skipped after a Cue jump, not yet placed.
    decoded = true;
    // As in FFmpeg, the lead is timed from the first packet that presents
    // samples. The priming packet only primes the decoder.
    if (!samples && !run->index) return true;
  } else if (truehd && (!run->emit || (run->lead_found && !last && run->skip_end != INT64_MIN))) {
    // A scan counts the units from their lengths, as does a seek until
    // TRUEHD_WARM_UNITS before the preroll.
    int64_t warm_ns = 0;
    bool count = !run->emit ||
                 (time_at(run, run->position + (uint64_t)TRUEHD_WARM_UNITS * run->track.format.frame,
                          &warm_ns) &&
                  warm_ns <= run->skip_end);
    if (!load_packet(run, p)) return false;
    if (count) {
      const char* detail = truehd_pcm_count(&run->truehd, run->frame, run->frame_size);
      if (detail) return fail_run(run, detail);
      samples = run->truehd.samples;
      run->truehd_cold = run->emit != NULL;
    } else {
      if (run->truehd_cold) truehd_pcm_restart(&run->truehd);
      run->truehd_cold = false;
      samples = decode_packet(run, p);
      if (run->aborted) return false;
    }
    decoded = true;
  } else if (truehd) {
    // Every Block decodes in turn, as units span Blocks and depend on
    // earlier ones.
    if (run->truehd_cold) truehd_pcm_restart(&run->truehd);
    run->truehd_cold = false;
    samples = decode_packet(run, p);
    if (run->aborted) return false;
    decoded = true;
  } else if (mp3 && run->emit && run->lead_found && !last && run->skip_end != INT64_MIN) {
    // A seek skips decoding Blocks that end MP3_WARM_FRAMES frames before
    // the preroll. The decoder then restarts from a flush.
    if (!load_packet(run, p)) return false;
    samples = mp3_count(run);
    int64_t warm_ns;
    decoded = time_at(run, run->position + samples + MP3_WARM_FRAMES * 1152, &warm_ns) &&
              warm_ns <= run->skip_end;
    if (decoded) {
      run->mp3_cold = true;
      if (!mp3_save(run)) return false;
    } else {
      if (run->mp3_cold) mp3_restart(run, false);
      run->mp3_cold = false;
      samples = decode_packet(run, p);
      if (run->aborted) return false;
      decoded = true;
    }
  } else if (mp3 && !run->emit) {
    // A scan counts the frames from their headers.
    if (!load_packet(run, p)) return false;
    samples = mp3_count(run);
    decoded = true;
  } else if (mp3) {
    // Every Block decodes in turn, as each frame depends on earlier ones.
    if (run->mp3_cold) mp3_restart(run, last);
    run->mp3_cold = false;
    samples = decode_packet(run, p);
    if (run->aborted) return false;
    decoded = true;
  } else if (pcm && pcm_s16_framed(run->track.pcm)) {
    // Every Block is decoded to learn its sample count. Zork's predictors
    // continue across Blocks, including a restart at a verified position.
    samples = decode_packet(run, p);
    if (run->aborted) return false;
    decoded = true;
    if (!samples) return true;
  } else if (pcm) {
    // Whole sample frames; a packet's count is its size, once its
    // ContentEncoding is undone.
    uint64_t bytes = p->size;
    if (run->track.content.compression != MATROSKA_COMPRESSION_NONE) {
      if (!load_packet(run, p)) return false;
      bytes = run->frame_size;
      decoded = true;
    }
    uint64_t frames = bytes / run->track.pcm_frame_bytes;
    if (frames > UINT32_MAX / 2) return fail_run(run, "Unsupported Matroska audio packet size.");
    samples = (uint32_t)frames;
    if (!samples) return true;
  } else if (!framed) {
    // Skipped and scanned Blocks are taken to hold one frame of STREAMINFO's
    // fixed size once a decoded Block has shown that, and none has held more.
    bool fixed = run->track.flac_min_block == run->track.flac_max_block &&
                 run->flac_single && !run->flac_multiple;
    if (fixed && !last && (!run->emit || run->skip_end != INT64_MIN)) {
      // Its header still gives its format, which the output follows.
      if (!flac_header(run, p, &samples)) return false;
    } else {
      samples = decode_packet(run, p);
      if (run->aborted) return false;
      if (!samples) return true;  // As FFmpeg drops a packet that fails.
      decoded = true;
    }
  }
  if (truehd_origin) {
    run->truehd_counted += run->truehd.units;
    if (truehd_boundary && !p->lace_index && p->pts_ns > run->first_ns &&
        run->truehd_constraints < TRUEHD_PLACE_CONSTRAINTS) {
      run->truehd_time[run->truehd_constraints] = p->pts_ns - run->first_ns;
      run->truehd_before[run->truehd_constraints] = truehd_before;
      run->truehd_constraints++;
    }
    int64_t m = 0;
    int placed = truehd_place(run, &m);
    if (placed > 0 && m >= 0) {
      run->truehd_origin = (uint64_t)m;
      run->truehd_origin_known = true;
    } else if (placed || run->truehd_counted > TRUEHD_PLACE_MAX_UNITS ||
               run->truehd_constraints >= TRUEHD_PLACE_CONSTRAINTS) {
      run->cues = NULL;  // No Cue jumps.
    }
  }
  int64_t pts;
  if (!packet_time(run, p, samples, &pts)) return clock_range(run);
  if (run->resync) {
    // Fixed-size FLAC and MP3 frames can use the packet timestamp.
    // PCM and AC-3 instead restore a counted prefix.
    run->resync = false;
    run->index = run->index > 2 ? run->index : 2;
    run->skip = 0;
    uint64_t unit = samples;
    if (mp3) unit = run->track.rate >= 32000 ? 1152 : 576;
    int64_t frame = 0;
    if (pts > run->first_ns &&
        !rescale(pts - run->first_ns, run->track.rate, (uint64_t)NS * unit, &frame)) {
      return clock_range(run);
    }
    uint64_t at = (uint64_t)frame * unit;
    if (flac && run->emit &&
        !(run->follow.open && !run->follow.start && run->follow.rate == run->track.rate &&
          run->flac_rate == run->follow.rate && run->flac_channels == run->follow.channels &&
          run->flac_numbered && run->flac_first_numbered &&
          run->flac_number - run->flac_first_number == at)) {
      // The format or the frame numbering changed before the Cluster the
      // jump landed in, so where the segment there starts is not known.
      // Decode on from the packets already handled instead.
      run->replay = true;
      return false;
    }
    // The MP3 decoder restarts from a flush.
    if (mp3) {
      run->mp3_cold = true;
      run->mp3_saved_count = 0;
      run->mp3_saved_first = 0;
    }
    run->position = at > run->elapsed ? at - run->elapsed : 0;
    run->out.active = false;
    run->skipped = true;
  }

  // DiscardPadding as skip-samples side data. Negative padding starts the
  // Block's first frame. Positive padding ends the Block, and spans earlier
  // frames when it exceeds the last, taken to be as long as this one.
  uint64_t side_skip = 0, discard = 0;
  if (p->discard_padding_ns < 0 && !p->lace_index &&
      !ns_samples(run, (uint64_t)0 - (uint64_t)p->discard_padding_ns, &side_skip)) {
    return clock_range(run);
  }
  if (p->discard_padding_ns > 0) {
    uint64_t later = p->lace_count > p->lace_index ? p->lace_count - 1 - p->lace_index : 0;
    if (!ns_samples(run, (uint64_t)p->discard_padding_ns, &discard)) return clock_range(run);
    discard = discard > later * samples ? discard - later * samples : 0;
  }
  if (!run->index) {
    run->first_ns = pts;
    run->flac_first_numbered = flac && run->flac_numbered;
    run->flac_first_number = run->flac_number;
    if (!start_skip(run, p, &side_skip)) return false;
    // libfaac's name in the first frame, which the packet's own skip replaces.
    if (!side_skip && aac) {
      if (!load_packet(run, p)) return false;
      bool libfaac;
      aac_pcm_probe(&run->track.format, run->track.config, run->track.config_size, run->frame,
                    run->frame_size, &libfaac);
      if (libfaac) run->skip = AAC_PCM_LIBFAAC_SKIP;
    }
  }
  if (side_skip) run->skip = side_skip;
  uint32_t start = 0, count = samples;
  if (run->skip >= samples) {
    run->skip -= samples;
    count = 0;
  } else {
    start = (uint32_t)run->skip;
    count = samples - start;
    run->skip = 0;
  }
  // Positive DiscardPadding trims the end, and drops a frame it exceeds.
  count -= discard < count ? (uint32_t)discard : count;
  run->index++;

  // The lead's frames follow the first packet's back to back, so the
  // first presented sample is timed from the first packet's timestamp.
  // Block timestamps, rounded to TimestampScale, only time the first. The
  // offset rounds to the nearest nanosecond, as muxers round CodecDelay.
  bool lead = false;
  if (!count && !run->lead_found) run->elapsed += samples;
  if (count && !run->lead_found) {
    int64_t offset;
    if (run->elapsed > (uint64_t)INT64_MAX - start ||
        !rescale((int64_t)(run->elapsed + start), (uint64_t)NS, run->track.rate, &offset) ||
        (run->first_ns > 0 && offset > INT64_MAX - run->first_ns)) {
      return clock_range(run);
    }
    run->lead_found = true;
    run->elapsed += start;
    run->origin_ns = run->first_ns + offset;
    run->out.origin_ns = run->origin_ns;
    run->follow.zero_ns = run->origin_ns;
    run->position = 0;
    if (aac && aac_pcm_seek_prefix(&run->track.format, run->origin_ns, run->skip_end)) {
      run->prefix_end = run->index + AAC_PCM_SEEK_PREFIX_UNITS;
      run->cues = NULL;  // A Cue jump would lose the PNS state.
    }
    lead = true;
    MOONSHOT_STAGE(52, run->emit != NULL, run->origin_ns, run->index, run->prefix_end, p->offset);
    MS_TRACE(AUDIO_MKV_ORIGIN, run->origin_ns, run->index, run->prefix_end, p->offset);
  }
  if (run->flac_gap && run->lead_found && !lead) {
    // FFmpeg drops a FLAC frame that fails, and ffplay then times the
    // audio after it by the Block timestamps, so the audio stays in sync
    // with the video. Its samples follow on as continuous decoding has
    // them; only their time moves, by the samples the Block's timestamp
    // puts between them and those presented so far.
    run->flac_gap = false;
    int64_t at;
    const struct flac_pcm_follower* f = &run->follow;
    if (pts > f->origin_ns && rescale(pts - f->origin_ns, f->rate, NS, &at) &&
        f->start + (uint64_t)at + start > run->position) {
      uint64_t gap = f->start + (uint64_t)at + start - run->position;
      int64_t gap_ns;
      if (gap > (uint64_t)INT64_MAX || !rescale((int64_t)gap, NS, f->rate, &gap_ns) ||
          run->out.origin_ns > INT64_MAX - gap_ns) {
        return clock_range(run);
      }
      run->position += gap;
      if (run->out.active) run->out.origin_ns += gap_ns;
    }
  }
  if (flac && run->lead_found) {
    // A Block in a new format starts a segment (flac-pcm.h).
    enum audio_decode_result step;
    if (!flac_pcm_follow(&run->follow, run->emit ? &run->out : NULL, run->flac_rate,
                         run->flac_channels, run->position, &step, &run->detail)) {
      if (step != AUDIO_DECODE_COMPLETE || !run->position) return fail_run(run, run->detail);
      // Play what came before the change, as for native FLAC.
      run->ended = true;
      return false;
    }
    run->flac_followed = 0;
  }
  uint64_t position = run->position;
  int64_t end_ns = 0;
  if (run->lead_found && !time_at(run, position + count, &end_ns)) return clock_range(run);
  run->position += count;
  // Later formats in the Block, unless it is presented, which follows them.
  if (flac && run->lead_found &&
      (!run->emit || !count || (!lead && !last && end_ns <= run->skip_end)) &&
      !flac_follow_upto(run, FLAC_PIECES, start, position)) {
    return false;
  }
  if (!run->emit) {
    // The pinned duration walk already visits every packet. Survey LC
    // on that walk, with the same lead, trims and Wuffs state as a seek.
    // A failure ends checkpointing only. Playback must still encounter
    // that packet and report its own error, even on a later distant seek.
    if (run->aac.token) {
      run->aac.scan = run->lead_found && !lead;
      if (!p->data || decode_aac(run, p->offset, p->data, (size_t)p->size).repr) {
        aac_history_survey_end(run->survey);
        run->survey = NULL;
        run->aac.token = 0;
      }
    } else if (run->sound_history && run->track.codec == MKV_AUDIO_AC3) {
      // Only a pinned uncompressed survey can publish AC-3 state. The
      // length alone says nothing about dither draws or overlap. An
      // invalid packet ends state publication at its exact prefix while
      // leaving duration, subtitles and the video index independent.
      if (!p->data || ac3_pcm_packet(&run->ac3, p->data, (size_t)p->size, true) ||
          run->ac3.samples != run->track.format.frame) {
        MS_TRACE(AUDIO_MKV_AC3_STOP, p->offset, run->index, p->size, run->ac3.samples);
        run->sound_history = NULL;
      }
    }
    return true;
  }

  if (run->lead_found && !lead && !last && end_ns <= run->skip_end &&
      (!aac || run->index > run->prefix_end)) {
    if (aac) {
      run->aac.scan = true;
      if (!decode_packet(run, p)) return false;
      run->aac.scan = false;
    } else if (framed) {
      // Zero-bit mantissas consume a variable number of dither draws.
      // Scan them exactly. Wuffs defers the final overlap transform
      // until the next unit whose samples are needed.
      if (!load_packet(run, p) || !decode_ac3(run, true)) return false;
    }
    // Abandon the resampled run so far. Its pending output precedes the
    // seek, so it would only be trimmed.
    run->out.active = false;
    run->skipped = true;
    return true;
  }
  // Only an exact foreground replay can borrow the larger scan window.
  // Once the first unskipped packet follows the lead, ordinary playback
  // resumes with the normal refill policy.
  if (!lead && run->lead_found) run->ac3_preroll = false;
  if (run->skipped) {
    MOONSHOT_STAGE(55, run->skip_end, run->lc_scanned, run->lc_noise, run->index, p->offset);
    // AAC has traversed the skipped spectral syntax to retain its exact
    // generator state. FLAC frames decode independently.
    run->skipped = false;
    run->out.restarted = true;
    // Undo a FLAC gap's shift of the old run.
    run->out.origin_ns = flac ? run->follow.origin_ns : run->origin_ns;
    // AC-3 already has its exact overlap. A grouped packet can even
    // span the whole preroll, so its first samples must be available.
    if (aac) run->warmup = AAC_PCM_SEEK_WARMUP_UNITS;
  }
  if (pcm) {
    if (count && !decoded && !load_packet(run, p)) return false;
  } else if (!decoded) {
    // AAC, AC-3 and FLAC: TrueHD, MP3 and Vorbis Blocks were decoded above. AC-3's
    // count is its real one, checked against the first packet's.
    uint32_t decoded_samples = decode_packet(run, p);
    if (run->aborted || ((framed || mp3 || truehd) && !decoded_samples)) return false;
    if (!framed && !mp3 && !truehd && decoded_samples != samples) {
      // A skipped Block was taken to hold one frame of STREAMINFO's size.
      // Present what it holds, up to that.
      if (decoded_samples < count + start) {
        count = decoded_samples > start ? decoded_samples - start : 0;
        run->position = position + count;  // The next Block's timestamp times the rest.
      }
      samples = decoded_samples;
    }
  }
  // A warm-up frame is presented only when it is the last one. It then
  // precedes the seek by more than the preroll, and only carries timing.
  // The last warm-up frame already decodes exactly, so a resampled run
  // takes it as history for the first presented frame's output.
  bool shown = count > 0;
  bool history = false;
  if (run->warmup) {
    --run->warmup;
    history = shown && !run->warmup && aac_pcm_resampling(&run->out);
    shown = shown && last;
  }
  if ((shown || history) && !present(run, start, count, position)) return false;
  return !flac || !run->lead_found || flac_follow_upto(run, FLAC_PIECES, start, position);
}

static bool run_track(void* context, const struct matroska_codec_track* track) {
  struct run* run = context;
  return track->number == run->track.number;
}

static bool chosen_jump(struct run* run);

// A TrueHD packet that a replay ignores, as process() handled it before the
// jump: its bytes go through the parser again, so that the parser resumes
// where continuous decoding has it. The decoder restarts (truehd_cold)
// before it decodes again.
static bool truehd_refeed(struct run* run, const struct matroska_codec_packet* p) {
  bool drop;
  if (!undecodable(run, p, &drop)) return false;
  if (drop) return true;
  if (!load_packet(run, p)) return false;
  const char* detail = truehd_pcm_count(&run->truehd, run->frame, run->frame_size);
  return detail ? fail_run(run, detail) : true;
}

// Optional local approximation. Verify a simple, regularly timed stretch
// of untrimmed AAC-LC from a Cluster through the requested sample.
// A locally checked video Cue, unlike the directory, cannot prove that
// the nominated Cluster belongs to the Segment.
// Neither the relative packet times nor a quiet window can establish
// that an unseen prefix had no edits, damaged units or noise draws.
struct lc_probe {
  struct run* run;
  struct aac_pcm_decoder decoder;
  struct matroska_codec_packet previous;
  uint64_t scale, index, cue;
  uint64_t lead_offset;
  unsigned count, skipped, lead_units;
  bool accepted;
};

static bool lc_near(const struct aac_history_cluster* point, int64_t threshold) {
  return point->offset && point->ready_ns <= threshold &&
         (uint64_t)threshold - (uint64_t)point->ready_ns < 12 * (uint64_t)NS;
}

static bool lc_regular_time(const struct run* run, const struct matroska_codec_packet* p,
                            uint64_t position, uint64_t tick) {
  int64_t begin, pts;
  if ((!p->has_pts && !p->lace_index) || p->pts_ns < 0 ||
      !packet_time(run, p, run->track.format.frame, &pts) ||
      !time_at(run, position, &begin) || begin < 0) return false;
  uint64_t a = (uint64_t)begin, b = (uint64_t)pts;
  return (a < b ? b - a : a - b) <= tick + 1;
}

// Wuffs validates the Block's lace sizes. The scanner can omit empty
// frames, so count only complete sequences of adjacent access units.
// Without DefaultDuration, packet_time adds the preceding samples to
// the Block timestamp. With it, accept either rounding of the exact
// frame duration in ns and still check every resulting timestamp.
static bool lc_unit(const struct run* run, const struct matroska_codec_packet* prev,
                    const struct matroska_codec_packet* p, uint64_t tick) {
  if (!p->size || p->size > AAC_PCM_MAX_PACKET_BYTES || p->discard_padding_ns ||
      !p->lace_count || p->lace_count > EBML_MAX_LACES || p->lace_index >= p->lace_count)
    return false;
  if (prev && prev->lace_index + 1 < prev->lace_count) {
    if (p->lace_index != prev->lace_index + 1 || p->lace_count != prev->lace_count ||
        p->block_offset != prev->block_offset || p->cluster_offset != prev->cluster_offset ||
        p->offset < prev->offset || p->offset - prev->offset != prev->size) return false;
  } else if (p->lace_index || !p->has_pts) {
    return false;
  }
  if (p->lace_count == 1) return true;
  uint64_t duration = run->track.content.default_duration_ns;
  uint64_t ns = (uint64_t)NS * run->track.format.frame;
  uint32_t rate = run->track.rate;
  if (!rate || (duration && (duration < ns / rate || duration > (ns + rate - 1) / rate)))
    return false;
  if (p->duration_ns >= 0) {
    int64_t expected;
    if (!samples_ns((uint64_t)p->lace_count * run->track.format.frame, rate, &expected) ||
        (uint64_t)llabs(expected - p->duration_ns) > tick + 1) return false;
  }
  return true;
}

// One whole LC unit was decoded and discarded for CodecDelay. Require
// the exact rounded duration and a simple, complete, unpadded first
// Block. Confirm the timestamp grid against the actual tick at the probe.
static bool lc_priming(const struct run* run, const struct matroska_codec_packet* p) {
  uint64_t ns = (uint64_t)NS * run->track.format.frame;
  uint64_t duration = run->track.content.default_duration_ns;
  uint32_t rate = run->track.rate;
  return rate && run->track.format.frame == 1024 && !run->lead_found && !run->skip && !run->track.seek_preroll_ns &&
         run->first_ns >= -500000 && run->first_ns <= 500000 &&
         run->elapsed == run->track.format.frame &&
         run->track.codec_delay_ns == (ns + rate / 2) / rate &&
         (!duration || duration == ns / rate || duration == (ns + rate - 1) / rate) &&
         p->lace_count == 1 && lc_unit(run, NULL, p, 1000000) &&
         wuffs_aac__decoder__all_channels_present(run->aac.decoder);
}

static bool lc_probe_track(void* context, const struct matroska_codec_track* t) {
  struct lc_probe* q = context;
  return t->number == q->run->track.number && t->codec == MATROSKA_AAC &&
         !t->rescaled_time && t->codec_delay_ns == q->run->track.codec_delay_ns &&
         t->compression == MATROSKA_COMPRESSION_NONE;
}

static bool lc_probe_packet(void* context, const struct matroska_codec_packet* p) {
  struct lc_probe* q = context;
  struct run* run = q->run;
  const struct aac_pcm_format* f = &run->track.format;
  if (!run_live(run) || !q->scale || q->scale > 1000000 || run->origin_ns < 0 || !p->data ||
      !lc_unit(run, q->count ? &q->previous : NULL, p, q->scale)) return false;
  if (!q->count) {
    if (q->cue && p->cluster_offset != q->cue) return false;
    if (q->lead_units) {
      if (p->offset != q->lead_offset || p->pts_ns != run->first_ns) return false;
    } else {
      int64_t ordinal;
      // Index the presented units. CodecDelay has already shifted p->pts_ns.
      if (p->pts_ns <= run->origin_ns ||
          !rescale(p->pts_ns - run->origin_ns, f->rate, (uint64_t)NS * f->frame,
                   &ordinal) || ordinal <= AAC_PCM_SEEK_PREFIX_UNITS ||
          (uint64_t)ordinal > UINT64_MAX / f->frame - 1024) return false;
      q->index = (uint64_t)ordinal;
    }
  }
  // Both the first and current timestamp may have been rounded. At the
  // admitted rates a tick is much shorter than half one LC access unit.
  uint64_t start = (q->index + q->count) * f->frame;
  int64_t end;
  if (!lc_regular_time(run, p, start, q->scale) ||
      !time_at(run, start + f->frame, &end)) return false;
  if (aac_pcm_decode(&q->decoder, f, p->data, (size_t)p->size).repr ||
      !wuffs_aac__decoder__all_channels_present(q->decoder.decoder)) return false;
  q->decoder.scan = true;
  q->previous = *p;
  q->previous.data = NULL;
  ++q->count;
  bool more = p->lace_index + 1 < p->lace_count;
  if (q->lead_units) {
    if (q->count < q->lead_units) return true;
    q->accepted = !more;
    return false;
  }
  if (end <= run->skip_end) ++q->skipped;
  if (end <= run->lc_target || more) return true;
  q->accepted = q->skipped >= 2;
  return false;
}

static void lc_probe_at(struct lc_probe* q, uint64_t offset, size_t* budget, unsigned limit) {
  struct run* run = q->run;
  q->scale = 1000000;
  struct matroska_scan_options options = {
      .chunk_size = SCAN_CHUNK, .only_track = run->track.number, .start_cluster_offset = offset,
      .read_payloads = true, .strict = true, .max_packets = limit, .timestamp_scale = &q->scale,
      .read_budget = budget, .read_live = run_live, .read_context = run};
  if (!aac_pcm_open(&q->decoder, &run->track.format, run->track.config, run->track.config_size).repr &&
      !_fseeki64(run->file, 0, SEEK_SET)) {
    matroska_scan_with_options(run->file, &options, q, lc_probe_track, lc_probe_packet);
  }
  aac_pcm_close(&q->decoder);
}

// Probe on this same pinned handle, restoring the scanner's physical
// cursor even on refusal. The outer decoder has only processed the lead.
// Never hand the private decoder a cache token. The actual seek reuses
// the lead's PNS state and consumes the checked local units again.
static bool lc_local(struct run* run, const struct matroska_codec_packet* held,
                     struct aac_history_cluster* exact) {
  if (!local_aac_seek || !run->emit) return false;
  bool primed = run->lc_primed;
  if (primed) {
    if (run->index != 2 || run->skip || run->elapsed != run->track.format.frame ||
        run->position != run->track.format.frame || held->lace_count != 1 ||
        run->next.lace_count != 1 || !wuffs_aac__decoder__all_channels_present(run->aac.decoder))
      return false;
  } else if (run->index != 1 || run->elapsed || run->first_ns < 0 || run->track.codec_delay_ns) {
    return false;
  }
  if (run->track.content.rescaled_time ||
      (run->track.rate != SAMPLE_RATE && run->track.rate != CD_RATE) ||
      run->track.channels > 2 || run->track.seek_preroll_ns > (uint64_t)NS ||
      !lc_unit(run, NULL, held, 1000000) || !lc_unit(run, held, &run->next, 1000000) ||
      run->skip_end < NS ||
      lc_near(exact, run->skip_end) || !aac_history_mkv_local(run->aac.token, false) ||
      !lc_regular_time(run, &run->next, run->position, 1000000)) return false;
  int64_t here = _ftelli64(run->file);
  if (here < 0 || !run_live(run)) return false;
  int64_t latest = run->skip_end - NS / 4;
  uint64_t offset = 0, serial = 0;
  MS_TRACE(AUDIO_MKV_LC_PLAN, run->lc_target, latest, primed, run->track.number);
  bool cue = aac_history_local_cue(run->file, run->aac.token, run->lc_requested,
                                    run->lc_target, latest, &offset, &serial);
  MS_TRACE(AUDIO_MKV_LC_CUE, cue, offset, serial, run->lc_target);
  // A track with CodecDelay cannot use a partial directory. Without a
  // validated Cue keep the normal exact walk and checkpoint fallback.
  if (primed && !cue) return false;
  if (!cue) {
    const struct matroska_cluster_map* map = NULL;
    if (!aac_history_directory(run->file, run->lc_target, run_live, run, &map) ||
        !map || map->unordered || !run_live(run)) return false;
    MS_TRACE(AUDIO_MKV_LC_MAP, run->lc_target, latest, map->count, 0);
    size_t lo = 0, hi = map->count;
    while (lo < hi) {
      size_t i = lo + (hi - lo) / 2;
      if (map->entries[i].time_ns <= latest) lo = i + 1;
      else hi = i;
    }
    if (!lo) return false;
    offset = map->entries[lo - 1].offset;
  }
  if (offset <= run->next.cluster_offset || offset <= exact->offset) return false;
  // The extent worker may have caught up while the directory was built.
  exact->ready_ns = run->skip_end;
  if (aac_history_mkv(run->aac.token, exact, true) &&
      (exact->offset >= offset || lc_near(exact, run->skip_end))) return false;
  // A lead or lookahead inside a lace has unexamined siblings. Verify
  // the entire Block before jumping. Both probes share the original
  // byte and packet limits. Neither contributes to exact history.
  struct lc_probe lead = {.run = run, .cue = held->cluster_offset, .lead_offset = held->offset};
  if (held->lace_count > 1) lead.lead_units = held->lace_count;
  else if (run->next.lace_count > 1) lead.lead_units = 1 + run->next.lace_count;
  struct lc_probe q = {.run = run, .cue = cue ? offset : 0};
  size_t budget = 16 * 1024 * 1024;
  if (lead.lead_units) lc_probe_at(&lead, held->cluster_offset, &budget, lead.lead_units);
  if ((!lead.lead_units || lead.accepted) && budget && run_live(run))
    lc_probe_at(&q, offset, &budget, 1024 - lead.count);
  if (_fseeki64(run->file, here, SEEK_SET)) return fail_run(run, "Could not restore audio input.");
  if (primed && q.accepted) {
    int64_t half = (int64_t)(q.scale / 2);
    q.accepted = run->first_ns >= -half && run->first_ns <= half &&
                 lc_regular_time(run, held, 0, q.scale) &&
                 lc_regular_time(run, &run->next, run->position, q.scale);
  }
  // A failed video restart, a contrary directory entry or a new plan
  // (even at the same timestamp) revokes this loan. Check again before
  // changing decoder state. Never publish the inferred packet index.
  if (cue && q.accepted) {
    uint64_t current = 0, generation = 0;
    q.accepted = run_live(run) && aac_history_local_cue(run->file, run->aac.token,
        run->lc_requested, run->lc_target, latest, &current, &generation) &&
        current == offset && generation == serial;
  }
  exact->ready_ns = run->skip_end;
  bool known = aac_history_mkv(run->aac.token, exact, true) &&
               (exact->offset >= offset || lc_near(exact, run->skip_end));
  bool use = q.accepted && !known && run_live(run) && aac_history_mkv_local(run->aac.token, false);
  if (cue) MOONSHOT_STAGE(111, use, run->lc_target, run->track.number, serial, offset);
  // Only the packet count includes the discarded priming unit.
  uint64_t index = q.index + (primed && q.index ? 1 : 0);
  MOONSHOT_STAGE(57, use, index, q.count + lead.count, q.skipped, offset);
  MS_TRACE(AUDIO_MKV_LC_PROBE, offset, q.count + lead.count, q.skipped, q.accepted);
  MS_TRACE(AUDIO_MKV_LC_LOCAL, use, index, known, serial);
  if (!use) return false;
  run->jump = offset;
  run->index = index;
  run->position = q.index * run->track.format.frame;
  run->aac.token = 0;
  return true;
}

// A timestamp-only Cue cannot reproduce the LC noise generator, trims
// or overlap. Publish a boundary seen in our own walk only after the
// next two access units have decoded with every channel present. On
// restart both units fit before the seek threshold and are replayed by
// aac_pcm_drain. No audio from the target or any later time is skipped.
static bool lc_boundary(struct run* run, const struct matroska_codec_packet* held) {
  bool first = !run->lc_checked;
  bool crossing = run->next.cluster_offset > held->cluster_offset;
  if (first || (crossing && run->skipped && !run->lc_caught_up)) {
    run->lc_checked = true;
    struct aac_history_cluster p = {.ready_ns = run->skip_end};
    if (!run->prefix_end && run->skip_end != INT64_MIN) {
      aac_history_mkv(run->aac.token, &p, true);
      if (first && (lc_local(run, held, &p) || run->aborted)) return false;
      if (first && run->emit && !lc_near(&p, run->skip_end)) {
        MS_TRACE(AUDIO_MKV_LC_FOLLOW, run->skip_end, p.offset, p.index, p.ready_ns);
        aac_history_follow(run->aac.token, run->skip_end, &p, run_live, run);
        MS_TRACE(AUDIO_MKV_LC_FOLLOW_END, run->aborted, p.offset, p.index, p.ready_ns);
        if (run->aborted) return false;
      }
    }
    // One additional restart can use a newly published exact checkpoint
    // from a concurrent survey. After the first boundary, never wait
    // or repeatedly reread the file header to chase a moving producer.
    if (p.offset > run->next.cluster_offset &&
        (first || (p.index > run->index + 2 * AAC_PCM_SEEK_PREFIX_UNITS &&
                   lc_near(&p, run->skip_end)))) {
      run->lc_caught_up = !first;
      run->lc_verify = 0;
      run->jump = p.offset;
      MOONSHOT_STAGE(53, run->skip_end, p.ready_ns, p.index, p.position, p.offset);
      MS_TRACE(AUDIO_MKV_LC_EXACT, run->skip_end, p.ready_ns, p.index, p.offset);
      run->index = p.index;
      run->position = p.position;
      run->skip = p.skip;
      run->aac.pending = 0;
      wuffs_aac__decoder__restore_pns_state(run->aac.decoder, p.noise);
      return false;
    }
  }
  if (run->lc_verify) {
    // The survey can exceed the optional per-packet cache. A pending
    // unit was just validated or restored from a complete packet. A
    // sparse unit instead drained pending work and was fully decoded.
    if (run->aac.key != held->offset ||
        (!run->aac.pending && !wuffs_aac__decoder__all_channels_present(run->aac.decoder))) {
      run->lc_verify = 0;
    } else if (!--run->lc_verify && time_at(run, run->position, &run->lc.ready_ns)) {
      aac_history_mkv(run->aac.token, &run->lc, false);
    }
  }
  if (!run->lc_verify && crossing) {
    run->lc = (struct aac_history_cluster){
        run->next.cluster_offset, run->index, run->position, run->skip,
        wuffs_aac__decoder__pns_state(run->aac.decoder), 0};
    run->lc_verify = 2;
  }
  return true;
}

// read_payloads only lends bytes for this callback. After processing the
// preceding packet keep one uncompressed AAC or AC-3 packet for the next
// callback (or EOF). Oversize packets retain read_packet's usual refusal.
static void hold_payload(struct run* run) {
  if (!run->next.data) return;
  if (run->next.size > run->packet_capacity) {
    run->next.data = NULL;
    return;
  }
  memcpy(run->packet, run->next.data, (size_t)run->next.size);
  run->next.data = run->packet;
}

static __declspec(thread) struct {
  void (*progress)(void*, uint64_t);
  void* context;
  struct matroska_observer* video;
  struct matroska_observer* subtitles;
} extent_observer;

void mkv_audio_scan_progress(void (*progress)(void*, uint64_t), void* context) {
  extent_observer.progress = progress;
  extent_observer.context = context;
}

void mkv_audio_scan_video(struct matroska_observer* observer) {
  extent_observer.video = observer;
}

void mkv_audio_scan_subtitles(struct matroska_observer* observer) {
  extent_observer.subtitles = observer;
}

// The pinned audio reader is independent of the count worker's other open
// handle. Only a matched observer may borrow its scan. In particular a
// video configuration read must never reposition the scanner's handle.
static struct matroska_observer* matched_observer(FILE* source, struct matroska_observer* observer) {
  struct video_file_stamp stamp;
  return observer && observer->source != source && file_stamp(observer->source, &stamp) &&
         stamp.file && same_file(source, &stamp) ? observer : NULL;
}

// A pinned duration walk can share PCM positions. AC-3 checkpoints come
// only from successful spectral scans or decodes, never headers alone.
static bool sound_boundary(struct run* run, const struct matroska_codec_packet* held) {
  void* decoder = run->track.codec == MKV_AUDIO_AC3 ? (void*)run->ac3.decoder : &run->adpcm;
  if (!run->sound_checked) {
    run->sound_checked = true;
    struct audio_seek_point point = {.offset = run->next.cluster_offset, .ready_ns = run->skip_end};
    if (run->emit && run->skip_end != INT64_MIN &&
        audio_seek_resume(run->sound_history, &point, decoder)) {
      run->jump = point.offset;
      run->index = point.index;
      run->position = point.position;
      run->skip = point.skip;
      run->out.active = false;
      run->skipped = true;
      return false;
    }
  }
  if (run->next.cluster_offset > held->cluster_offset) {
    struct audio_seek_point point = {run->next.cluster_offset, run->index,
                                     run->position, run->skip, 0};
    if (time_at(run, run->position, &point.ready_ns))
      audio_seek_save(run->sound_history, point, decoder);
  }
  return true;
}

static bool run_packet(void* context, const struct matroska_codec_packet* p) {
  struct run* run = context;
  MS_TRACE(AUDIO_MKV_PACKET, p->track, p->offset, p->size, p->has_pts ? p->pts_ns : INT64_MIN);
  if (p->lace_count > 1 || p->discard_padding_ns)
    MS_TRACE(AUDIO_MKV_LACE, p->offset, p->lace_index, p->lace_count, p->discard_padding_ns);
  if (run->ignore) {
    --run->ignore;
    if (run->track.codec == MKV_AUDIO_TRUEHD && !truehd_refeed(run, p)) return false;
    return continuing(run);
  }
  run->delivered++;
  if (local_aac_seek && run->aac.token &&
      (!lc_unit(run, run->pending ? &run->next : NULL, p, 1000000) ||
       (run->pending && run->lead_found && run->next.lace_count > 1 &&
        !lc_regular_time(run, &run->next, run->position, 1000000))))
    aac_history_mkv_local(run->aac.token, true);
  if (!run->emit && (run->track.codec == MKV_AUDIO_AAC || run->track.codec == MKV_AUDIO_AC3) &&
      extent_observer.progress &&
      (!run->pending || run->next.cluster_offset != p->cluster_offset)) {
    extent_observer.progress(extent_observer.context, p->offset);
  }
  if (!run->pending) {
    run->next = *p;
    hold_payload(run);
    run->pending = true;
    return continuing(run);
  }
  struct matroska_codec_packet held = run->next;
  run->next = *p;
  if (!process(run, &held, false)) return false;
  if (local_aac_seek && run->emit && run->aac.token && run->index == 1 && !run->lead_found)
    run->lc_primed = lc_priming(run, &held);
  if (run->aac.token && run->lead_found &&
      run->track.content.compression == MATROSKA_COMPRESSION_NONE && !lc_boundary(run, &held))
    return false;
  if (run->sound_history && run->lead_found && !sound_boundary(run, &held)) return false;
  // Once the lead is presented, a seek may restart at a later Cluster.
  if (run->cues && run->lead_found &&
      (run->track.codec != MKV_AUDIO_TRUEHD || run->truehd_origin_known) && chosen_jump(run)) {
    run->delivered_at_jump = run->delivered;
    return false;
  }
  if (run->aborted) return false;
  hold_payload(run);
  return true;
}

static bool scan_packets(struct run* run, const struct matroska_scan_options* options,
                         struct matroska_observer* video, struct matroska_observer* subs) {
  if (run->ac3_preroll)
    return matroska_scan_preroll(run->file, options, run, run_track, run_packet, &run->ac3_preroll);
  return matroska_scan_with_observers(run->file, options, run, run_track, run_packet, video, subs);
}

static bool collect_cue(void* context, const struct matroska_cue* cue) {
  struct cue_list* list = context;
  if (list->count == list->capacity) {
    if (list->capacity >= MAX_CUES) return true;
    size_t capacity = list->capacity ? 2 * list->capacity : 256;
    struct matroska_cue* grown = realloc(list->cues, capacity * sizeof *grown);
    if (!grown) return true;
    list->cues = grown;
    list->capacity = capacity;
  }
  list->cues[list->count++] = *cue;
  return true;
}

static bool any_track(void* context, const struct matroska_codec_track* track) {
  struct cue_list* cues = context;
  if (track->codec_delay_ns || track->rescaled_time) cues->shifted = true;
  return true;
}

// The file's Cues for any track, when its SeekHead or early metadata has them.
static void read_cues(FILE* file, uint64_t number, struct cue_list* list,
                      audio_continue live, void* context) {
  int64_t here = _ftelli64(file);
  if (here < 0) return;
  const struct matroska_scan_options options = {
      .chunk_size = SCAN_CHUNK, .metadata_only = true, .on_cue = collect_cue,
      .read_live = live, .read_context = context,
      .any_track_cues = true, .only_track = number, .map_pcm = true, .map_mp3 = true,
      .map_ac3 = true, .map_truehd = true, .map_vorbis = true, .allow_header_stripping = true,
      .allow_zlib = true};
  if (!matroska_scan_with_options(file, &options, list, any_track, NULL)) list->count = 0;
  if (_fseeki64(file, here, SEEK_SET)) list->count = 0;
}

// Unpinned PCM seeks cannot borrow an extent. Prove the position of a
// Cue restart with the same retained-sample accounting as that extent.
// Uncompressed PCM only needs packet sizes. For packet codecs this walk
// also recovers the actual decoded lengths and any Zork predictor history.
struct pcm_prefix {
  struct run scan;
  uint64_t stop;
  int64_t skip_end;
  bool reached;
};

static bool prefix_packet(void* context, const struct matroska_codec_packet* p) {
  struct pcm_prefix* prefix = context;
  if (p->cluster_offset >= prefix->stop) {
    // A strict walk from the start must reach the exact Cue-named
    // Cluster. A later one cannot prove that the Cue named a boundary.
    prefix->reached = p->cluster_offset == prefix->stop;
    return false;
  }
  // A misleading Cue must not make an early seek scan a distant tail.
  int64_t ready;
  if (prefix->scan.lead_found && (!time_at(&prefix->scan, prefix->scan.position, &ready) ||
                                  ready > prefix->skip_end)) return false;
  return process(&prefix->scan, p, false);
}

static bool verify_pcm_prefix(struct run* run, uint64_t cluster) {
  int64_t here = _ftelli64(run->file);
  struct pcm_prefix* prefix = here >= 0 ? calloc(1, sizeof *prefix) : NULL;
  if (!prefix) return false;
  struct run* scan = &prefix->scan;
  scan->file = run->file;
  scan->track = run->track;  // Borrow the live track and its ContentEncodings.
  scan->keep_going = run->keep_going;
  scan->context = run->context;
  scan->skip_end = INT64_MIN;
  prefix->stop = cluster;
  prefix->skip_end = run->skip_end;
  matroska_frame_decoder_init(&scan->content, &scan->track.content, frame_limit(&scan->track.content));
  const struct matroska_scan_options options = {
      .chunk_size = SCAN_CHUNK, .only_track = scan->track.number, .map_pcm = true,
      .strict = true,
      .allow_header_stripping = true, .allow_zlib = true, .read_live = run_live, .read_context = scan};
  if (!open_decoder(scan).repr && !_fseeki64(scan->file, 0, SEEK_SET))
    matroska_scan_with_options(scan->file, &options, prefix, run_track, prefix_packet);
  if (scan->aborted && scan->result == AUDIO_DECODE_STOPPED) {
    run->aborted = true;
    run->result = AUDIO_DECODE_STOPPED;
  }
  if (_fseeki64(run->file, here, SEEK_SET)) fail_run(run, "Could not restore audio input.");
  int64_t ready;
  bool use = !run->aborted && !scan->aborted && prefix->reached && scan->lead_found &&
             scan->origin_ns == run->origin_ns && scan->position >= run->position &&
             time_at(scan, scan->position, &ready) && ready <= run->skip_end;
  if (use) {
    run->index = scan->index;
    run->position = scan->position;
    run->skip = scan->skip;
    run->out.active = false;
    run->skipped = true;
    if (run->track.pcm == PCM_S16_ADPCM_ZORK) run->adpcm = scan->adpcm;
  }
  free(scan->packet);
  free(scan->adpcm_pcm);
  pcm_s16_alac_free(&scan->alac_buffers);
  matroska_frame_decoder_free(&scan->content);
  free(prefix);
  return use;
}

// Choose the latest Cue-named Cluster after the pending packet's that starts
// a second or more before the decode restart. A Cluster's audio may begin
// before or a little after its Cue's time. Returns whether to jump there.
static bool chosen_jump(struct run* run) {
  const struct cue_list* cues = run->cues;
  run->cues = NULL;
  uint64_t best = 0, best_time = 0;
  for (size_t i = 0; i < cues->count; ++i) {
    const struct matroska_cue* cue = &cues->cues[i];
    if (cue->cluster_offset <= run->next.cluster_offset || cue->time_ns > (uint64_t)INT64_MAX ||
        run->skip_end < NS || (int64_t)cue->time_ns > run->skip_end - NS) continue;
    if (!best || cue->time_ns > best_time) {
      best = cue->cluster_offset;
      best_time = cue->time_ns;
    }
  }
  // A Cue can name a valid-looking Cluster inside a Void or packet.
  // Verify membership in physical order, independent of timestamp order.
  if (!best) return false;
  if (run->track.codec == MKV_AUDIO_PCM) {
    if (!verify_pcm_prefix(run, best)) return false;
    run->jump = best;
    return true;
  }
  if (!cues->clusters) return false;
  size_t lo = 0, hi = cues->clusters->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    uint64_t position = cues->clusters->entries[mid].offset;
    if (position == best) {
      run->jump = best;
      return true;
    }
    if (position < best) lo = mid + 1;
    else hi = mid;
  }
  return false;
}

static volatile long long cue_jumps, cue_replays, cue_fallbacks;

uint64_t mkv_audio_cue_jumps(void) {
  return (uint64_t)cue_jumps;
}

uint64_t mkv_audio_cue_replays(void) {
  return (uint64_t)cue_replays;
}

uint64_t mkv_audio_cue_fallbacks(void) {
  return (uint64_t)cue_fallbacks;
}

// The state a Vorbis or TrueHD Cue jump changes, to replay from the jump's
// origin.
struct replay_mark {
  uint64_t index, skip, position;
  bool skipped, out_active, vorbis_cold;
  uint32_t vorbis_previous;
  uint64_t vorbis_laced, vorbis_offset;
};

static void mark_replay(const struct run* run, struct replay_mark* mark) {
  *mark = (struct replay_mark){.index = run->index, .skip = run->skip, .position = run->position,
                               .skipped = run->skipped, .out_active = run->out.active,
                               .vorbis_cold = run->vorbis_cold,
                               .vorbis_previous = run->vorbis_previous,
                               .vorbis_laced = run->vorbis_laced,
                               .vorbis_offset = run->vorbis_offset};
}

// Placing only skips packets, so restoring this state, then replaying from
// the packet held back at the jump (run_audio), resumes continuous decoding
// where the jump left it.
static void replay(struct run* run, const struct replay_mark* mark) {
  run->index = mark->index;
  run->skip = mark->skip;
  run->position = mark->position;
  run->skipped = mark->skipped;
  run->out.active = mark->out_active;
  run->vorbis_cold = mark->vorbis_cold;
  run->vorbis_previous = mark->vorbis_previous;
  run->vorbis_laced = mark->vorbis_laced;
  run->vorbis_offset = mark->vorbis_offset;
  run->vorbis_placing = false;
  run->vorbis_replay = false;
  run->vorbis_saved_valid = false;
  if (run->track.codec == MKV_AUDIO_TRUEHD) {
    // The parser starts again, and the packets the replay ignores feed it
    // (truehd_refeed). The jump came while counting units, so the decoder
    // restarts before it decodes, as in continuous decoding.
    const char* detail = truehd_pcm_open(&run->truehd, run->truehd.truehd);
    if (detail) fail_run(run, detail);
    run->truehd_cold = true;
    run->truehd_placing = false;
    run->truehd_replay = false;
  }
  run->replay = true;
}

// skip_before_ns is INT64_MIN to decode every packet.
static enum audio_decode_result run_audio(FILE* source, uint64_t id, int64_t skip_before_ns,
                                          audio_emit_pcm emit, audio_continue keep_going,
                                          void* context, int64_t* first, int64_t* end,
                                          const char** detail) {
  if (keep_going && !keep_going(context)) return AUDIO_DECODE_STOPPED;
  struct run* run = calloc(1, sizeof *run);
  if (!run) {
    *detail = "Could not allocate the Matroska audio state.";
    return AUDIO_DECODE_ERROR;
  }
  run->file = source;
  run->emit = emit;
  run->keep_going = keep_going;
  run->context = context;
  run->skip_end = INT64_MIN;
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct cue_list cues = {0};
  struct matroska_cluster_map* own_clusters = NULL;
  int64_t here = _ftelli64(source);
  MOONSHOT_STAGE(50, emit != NULL, skip_before_ns, id, here, 0);
  MS_TRACE(AUDIO_MKV_OPEN, emit != NULL, skip_before_ns, id, here);
  struct catalog probe = {.live = keep_going, .context = context};
  enum mkv_audio_codec codec = here < 0 ? MKV_AUDIO_NONE :
      select_track(source, &run->track, id, keep_going ? &probe : NULL);
  if (probe.canceled) {
    result = AUDIO_DECODE_STOPPED;
    goto done;
  }
  if (codec == MKV_AUDIO_UNSUPPORTED && run->track.content.unsupported_encoding) {
    // Encryption, for one: the track's frames cannot be read.
    *detail = run->track.content.unsupported_encoding;
    goto done;
  }
  if (codec == MKV_AUDIO_UNSUPPORTED) {
    *detail = "Matroska audio needs AAC-LC without SBR or PS, in a channel layout that FFmpeg "
              "downmixes to stereo, or FLAC with up to eight channels at 7.35 to 96, 176.4, "
              "192, 352.8 or 384 kHz, or PCM, G.711, Microsoft or IMA ADPCM or ALAC with up to "
              "eight channels, or MP3, or AC-3 or E-AC-3 (FFmpeg's subset), or TrueHD or MLP in a "
              "layout FFmpeg downmixes to stereo, or Vorbis in a layout FFmpeg downmixes to "
              "stereo (up to eight, 10, 12, 14, 16 or 24 channels) at the rates above.";
    goto done;
  }
  if (codec != MKV_AUDIO_AAC && codec != MKV_AUDIO_FLAC && codec != MKV_AUDIO_PCM &&
      codec != MKV_AUDIO_MP3 && codec != MKV_AUDIO_AC3 && codec != MKV_AUDIO_TRUEHD &&
      codec != MKV_AUDIO_VORBIS) {
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  if (codec == MKV_AUDIO_MP3) {
    run->mp3 = malloc(sizeof__wuffs_mp3__decoder());
    if (!run->mp3) {
      *detail = "Could not allocate the MP3 decoder.";
      goto done;
    }
  }
  if (codec == MKV_AUDIO_VORBIS) {
    run->vorbis = vorbis_alloc();
    if (!run->vorbis) {
      *detail = "Could not allocate the Vorbis decoder.";
      goto done;
    }
  }
  if (codec == MKV_AUDIO_FLAC) {
    run->flac = malloc(sizeof__wuffs_flac__decoder());
    run->flac_cells_size = (size_t)run->track.flac_max_block * FLAC_PCM_MAX_CHANNELS * 8;
    run->flac_rate = run->track.rate;
    run->flac_channels = run->track.channels;
    run->follow.depth = run->track.flac_depth;
    run->follow.emit = emit;
    run->follow.keep_going = keep_going;
    run->follow.context = context;
    run->flac_cells = malloc(run->flac_cells_size);
    if (!run->flac || !run->flac_cells) {
      *detail = "Could not allocate the FLAC decoder.";
      goto done;
    }
  }
  wuffs_base__status status = open_decoder(run);
  MS_TRACE(AUDIO_MKV_TRACK, codec, run->track.number, run->track.rate, run->track.channels);
  if (status.repr) {
    *detail = status.repr;
    goto done;
  }
  bool plain_aac = codec == MKV_AUDIO_AAC &&
      run->track.content.compression == MATROSKA_COMPRESSION_NONE;
  bool plain_ac3 = codec == MKV_AUDIO_AC3 &&
      run->track.content.compression == MATROSKA_COMPRESSION_NONE;
  const struct aac_pcm_format* format = &run->track.format;
  if (codec == MKV_AUDIO_AAC) {
    if (!format->sbr_mode && wuffs_aac__decoder__can_scan_lc(run->aac.decoder)) {
      if (emit || plain_aac)
        run->aac.token = aac_history_track(source, AAC_HISTORY_MKV, run->track.number);
    } else {
      skip_before_ns = INT64_MIN;
    }
  } else if (codec == MKV_AUDIO_PCM || (emit && codec == MKV_AUDIO_AC3) ||
             (plain_ac3 && extent_observer.progress)) {
    bool ac3 = codec == MKV_AUDIO_AC3;
    size_t bytes = ac3 ? sizeof__wuffs_ac3__decoder() :
        run->track.pcm == PCM_S16_ADPCM_ZORK ? sizeof run->adpcm : 0;
    run->sound_history = audio_seek_history_open(source, ac3 ? AUDIO_POINT_AC3_MKV : AUDIO_POINT_PCM,
                                                 run->track.number, bytes);
  }
  if (emit) {
    *detail = aac_pcm_output_open(
        &run->out, run->track.rate, run->track.channels,
        format->channels > 1 ? &format->matrix : NULL);
    if (*detail) goto done;
    run->out.keep_going = keep_going;
    run->out.keep_context = context;
  }
  if (skip_before_ns != INT64_MIN) {
    run->lc_requested = id;
    run->lc_target = skip_before_ns;
    int64_t preroll = (int64_t)AAC_PCM_SEEK_PREROLL_SAMPLES * NS / run->track.rate;
    if (run->track.seek_preroll_ns > (uint64_t)preroll &&
        run->track.seek_preroll_ns <= (uint64_t)NS * 60) {
      preroll = (int64_t)run->track.seek_preroll_ns;
    }
    run->skip_end = skip_before_ns > INT64_MIN + preroll ? skip_before_ns - preroll : INT64_MIN;
    // A PCM Cue requires an exact prefix count. For other eligible codecs
    // process, vorbis_place or truehd_place place the units at the jump.
    // AAC and AC-3 Cues lack the skipped generator and synthesis state.
    if ((codec == MKV_AUDIO_PCM && !run->sound_history) ||
        codec == MKV_AUDIO_MP3 || codec == MKV_AUDIO_VORBIS || codec == MKV_AUDIO_TRUEHD ||
        (codec == MKV_AUDIO_FLAC && run->track.flac_min_block == run->track.flac_max_block)) {
      if (run->skip_end >= NS) read_cues(source, run->track.number, &cues, run_live, run);
      MS_TRACE(AUDIO_MKV_CUES, run->skip_end, cues.count, codec, run->sound_history != NULL);
      if (cues.count && codec == MKV_AUDIO_PCM) {
        // The required sample count walk already visits the restart
        // Cluster. Use it instead of mapping every Cluster through EOF.
        run->cues = &cues;
      } else if (cues.count) {
        cues.clusters = aac_history_clusters(source, &own_clusters);
        if (!cues.clusters && !aac_history_directory(source,
            cues.shifted ? INT64_MAX : skip_before_ns,
            run_live, run, &cues.clusters)) {
          // Audio-only and unbound callers lack a video directory. The
          // offset check ignores timestamp order and units. Reopens of
          // one pinned file can keep this map, never a pathname lookup.
          MS_TRACE(AUDIO_MKV_WALK, run->track.number, skip_before_ns, 0, 0);
          own_clusters = matroska_hevc_cluster_map_read(source, 1, run_live, run);
          MS_TRACE(AUDIO_MKV_WALK_END, own_clusters != NULL, own_clusters ? own_clusters->count : 0, 0, 0);
          cues.clusters = aac_history_clusters(source, &own_clusters);
        }
        if (cues.clusters) run->cues = &cues;
      }
      if (!run_live(run)) {
        result = AUDIO_DECODE_STOPPED;
        goto done;
      }
    }
  }

  matroska_frame_decoder_init(&run->content, &run->track.content,
                              frame_limit(&run->track.content));
  MOONSHOT_STAGE(51, codec, run->track.rate, run->track.number, run->aac.token, run->skip_end);
  struct matroska_scan_options options = {.chunk_size = SCAN_CHUNK,
                                          .read_live = keep_going ? scan_live : NULL,
                                          .read_context = run,
                                          .only_track = run->track.number,
                                          .map_pcm = codec == MKV_AUDIO_PCM,
                                          .map_mp3 = codec == MKV_AUDIO_MP3,
                                          .map_ac3 = codec == MKV_AUDIO_AC3,
                                          .map_truehd = codec == MKV_AUDIO_TRUEHD,
                                          .map_vorbis = codec == MKV_AUDIO_VORBIS,
                                          .allow_header_stripping = true, .allow_zlib = true};
  if ((plain_aac && (emit || run->aac.token)) ||
      (plain_ac3 && (emit || extent_observer.progress))) {
    // Avoid two seeks and a second read for every access unit.
    size_t capacity = plain_ac3 ? AC3_PCM_MAX_PACKET_BYTES : AAC_PCM_MAX_PACKET_BYTES;
    run->packet = malloc(capacity);
    if (run->packet) {
      run->packet_capacity = capacity;
      options.read_payloads = true;
      options.bulk_survey = !emit && extent_observer.progress;
    } else if (!emit) {
      run->aac.token = 0;
      run->sound_history = NULL;
    }
  }
  if (options.bulk_survey && run->aac.token) run->survey = aac_history_survey_begin(run->aac.token);
  run->ac3_preroll = emit && plain_ac3 && run->skip_end != INT64_MIN;
  // With a saved AC-3 jump the first pass only needs the lead and its
  // successor. Do not fetch a full window of audio that will be skipped.
  // The actual restart rechecks the point and uses normal read-ahead.
  if (emit && plain_ac3 && audio_seek_indexed(run->sound_history, run->skip_end))
    options.chunk_size = SCAN_CHUNK / 4;
  struct matroska_observer* video = options.bulk_survey ? matched_observer(source, extent_observer.video) : NULL;
  struct matroska_observer* subs = options.bulk_survey ? matched_observer(source, extent_observer.subtitles) : NULL;
  MS_TRACE(AUDIO_MKV_SCAN, run->skip_end, options.bulk_survey, video != NULL, subs != NULL);
  bool scanned = !_fseeki64(source, here, SEEK_SET) && scan_packets(run, &options, video, subs);
  if (video && !matched_observer(source, video)) video->complete = false;
  if (subs && !matched_observer(source, subs)) subs->complete = false;
  while (!scanned && !run->aborted && run->jump && (codec == MKV_AUDIO_AAC || run->sound_history)) {
    MS_TRACE(AUDIO_MKV_RESTART, codec, run->jump, run->position, run->index);
    options.chunk_size = SCAN_CHUNK;
    options.start_cluster_offset = run->jump;
    run->jump = 0;
    run->pending = false;
    scanned = !_fseeki64(source, here, SEEK_SET) && scan_packets(run, &options, NULL, NULL);
  }
  if (!scanned && !run->aborted && run->jump && codec != MKV_AUDIO_AAC) {
    MS_TRACE(AUDIO_MKV_JUMP, codec, run->jump, run->position, run->index);
    // Resume at the chosen Cluster. The packet held back precedes it.
    _InterlockedIncrement64(&cue_jumps);
    struct replay_mark mark;
    mark_replay(run, &mark);
    run->pending = false;
    if (codec == MKV_AUDIO_VORBIS) {
      vorbis_jump(run);
    } else if (codec != MKV_AUDIO_PCM) {
      run->resync = true;
    }
    options.start_cluster_offset = run->jump;
    scanned = !_fseeki64(source, here, SEEK_SET) &&
              matroska_scan_with_options(source, &options, run, run_track, run_packet);
    if (!run->aborted && scanned && (run->vorbis_placing || run->truehd_placing) &&
        run->pending && process(run, &run->next, true)) {
      run->pending = false;  // The track ended while placing: its last packet placed them.
    }
    if (!run->aborted && (run->vorbis_replay || run->truehd_replay ||
                          (scanned && (run->vorbis_placing || run->truehd_placing)))) {
      // No Vorbis packet could be placed before one had to be decoded, or
      // at the last, or no TrueHD units: undo what the jump changed, and
      // replay as below.
      _InterlockedDecrement64(&cue_jumps);
      _InterlockedIncrement64(&cue_replays);
      if (codec == MKV_AUDIO_TRUEHD) _InterlockedIncrement64(&cue_fallbacks);
      replay(run, &mark);
      scanned = false;
    }
    if (!scanned && run->replay && !run->aborted) {
      // Decode on from the packet held back at the jump, every packet in
      // turn (process).
      run->replay = false;
      run->resync = false;
      run->pending = false;
      run->ignore = run->delivered_at_jump - 1;
      MS_TRACE(AUDIO_MKV_REPLAY, codec, run->ignore, run->position, run->index);
      run->delivered = run->delivered_at_jump - 1;
      options.start_cluster_offset = 0;
      scanned = !_fseeki64(source, here, SEEK_SET) &&
                matroska_scan_with_options(source, &options, run, run_track, run_packet);
    }
  }
  if (run->ended && !run->aborted) {
    // A format change that cannot be followed ends the audio there.
    scanned = true;
    run->pending = false;
  }
  if (run->aborted) {
    result = run->result;
    *detail = run->detail;
    goto done;
  }
  if (!scanned) {
    *detail = "Malformed Matroska audio.";
    goto done;
  }
  if (run->pending && !process(run, &run->next, true)) {
    result = run->result;
    *detail = run->detail;
    goto done;
  }
  if (!run->lead_found) {
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  if (!emit) {
    if (!time_at(run, run->position, end)) {
      *detail = "Matroska audio timestamp exceeds the playback clock range.";
      goto done;
    }
    *first = run->origin_ns;
    result = AUDIO_DECODE_COMPLETE;
    goto done;
  }
  result = codec == MKV_AUDIO_FLAC ? flac_pcm_finish(&run->follow, &run->out, &run->detail)
                                   : aac_pcm_finish(&run->out, emit, context, &run->detail);
  if (result != AUDIO_DECODE_COMPLETE) *detail = run->detail;

done:
  aac_history_survey_end(run->survey);
  MOONSHOT_STAGE(56, emit != NULL, result, run->delivered, run->lc_scanned, run->lc_noise);
  MS_TRACE(AUDIO_MKV_END, result, run->delivered, run->lc_scanned, run->lc_noise);
  free(own_clusters);
  free(cues.cues);
  aac_pcm_output_close(&run->out);
  aac_pcm_close(&run->aac);
  ac3_pcm_close(&run->ac3);
  truehd_pcm_close(&run->truehd);
  free(run->flac);
  free(run->flac_cells);
  free(run->flac_block);
  free(run->mp3);
  free(run->adpcm_pcm);
  pcm_s16_alac_free(&run->alac_buffers);
  free(run->vorbis);
  free(run->vorbis_saved);
  for (unsigned i = 0; i < MP3_WARM_FRAMES; ++i) free(run->mp3_saved[i]);
  free(run->packet);
  matroska_frame_decoder_free(&run->content);
  matroska_codec_track_free(&run->track.content);
  free(run);
  return result;
}

enum audio_decode_result mkv_play_native_audio(
    FILE* source, audio_emit_pcm emit, audio_continue keep_going, void* context,
    const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) {
    *detail = "No Matroska audio sink.";
    return AUDIO_DECODE_ERROR;
  }
  return run_audio(source, 0, INT64_MIN, emit, keep_going, context, NULL, NULL, detail);
}

enum audio_decode_result mkv_play_native_audio_from(
    FILE* source, int64_t start_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  return mkv_play_native_track_from(source, 0, start_ns, emit, keep_going, context, detail);
}

enum audio_decode_result mkv_play_native_track_from(
    FILE* source, uint64_t id, int64_t start_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) {
    *detail = "No Matroska audio sink.";
    return AUDIO_DECODE_ERROR;
  }
  return run_audio(source, id, start_ns, emit, keep_going, context, NULL, NULL, detail);
}

bool mkv_scan_native_audio(FILE* source, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  return mkv_scan_native_track(source, 0, keep_going, context, first, end);
}

bool mkv_scan_native_track(FILE* source, uint64_t id, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  const char* detail = NULL;
  int64_t a = 0, b = 0;
  if (!first || !end ||
      run_audio(source, id, INT64_MIN, NULL, keep_going, context, &a, &b, &detail) !=
          AUDIO_DECODE_COMPLETE) {
    return false;
  }
  *first = a;
  *end = b;
  return true;
}
