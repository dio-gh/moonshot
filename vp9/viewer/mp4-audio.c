#include "mp4-audio.h"
#include "moon-trace.h"
#include "../../mp4/mp4_input.h"
#include "../../mp4/mp4_time.h"

#include <stdlib.h>

#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__AAC
#define WUFFS_CONFIG__MODULE__MP3
#define WUFFS_CONFIG__MODULE__AC3
#define WUFFS_CONFIG__MODULE__AACFRAME
#define WUFFS_CONFIG__MODULE__ADPCM
#define WUFFS_CONFIG__MODULE__ALAC
#define WUFFS_CONFIG__MODULE__FLAC
#define WUFFS_CONFIG__MODULE__TRUEHD
#include "wuffs-aac.c"
#include "wuffs-mp3.c"
#include "wuffs-ac3.c"
#include "wuffs-adpcm.c"
#include "wuffs-alac.c"
#include "wuffs-flac.c"
#include "wuffs-truehd.c"
#ifdef WUFFS_VIEWER_CLASSIC
#define WUFFS_CONFIG__MODULE__AMR
#include "wuffs-amr.c"
#ifdef WUFFS_VIEWER_AMR_WB
#define WUFFS_CONFIG__MODULE__AMRWB
#include "wuffs-amrwb.c"
#endif
#include "../../amr/amr.inc"
#endif
// This unit holds the viewer's Wuffs AAC, AAC transport (aacframe, included
// by aac-pcm.h), MP3, AC-3, ADPCM (G.711), ALAC, FLAC and TrueHD
// implementations. The Matroska adapter shares them, the decode helpers below
// and the speaker query; the MP3 adapter shares the MP3 decoder, and the
// native FLAC adapter the FLAC decoder and stream parser.
#define AAC_PCM_IMPLEMENTATION
#include "aac-pcm.h"
#include "ac3-pcm.h"
#include "truehd-pcm.h"
#include "pcm-s16.h"

enum {
  MAX_CONFIG_BYTES = AAC_PCM_MAX_CONFIG_BYTES,
  MAX_PACKET_BYTES = AAC_PCM_MAX_PACKET_BYTES,
  // A seek decodes at least this many TrueHD units before the presented
  // ones, which covers the 128 units within which a major sync recurs.
  TRUEHD_WARM_UNITS = 128,
  // TrueHD samples read for the track's format: past the first major sync
  // even when the track starts after one.
  TRUEHD_PROBE_SAMPLES = 256,
};

struct mp4_audio_track {
  mp4_track_info info;
  uint32_t movie_scale;
  uint32_t rate;   // The decoded sample rate.
  uint32_t frame;  // Decoded samples per access unit.
  uint32_t ticks;  // Media ticks per sample, or 0 when the timescale is not a multiple of
                   // the rate (HE-AAC with the AAC core's rate as timescale).
  struct aac_pcm_format format;
  int64_t low;     // The media time of the first presented sample.
  bool ac3;        // An ac-3 or ec-3 entry (ac3-pcm.h).
  bool truehd;     // An mlpa entry with its dmlp box (truehd-pcm.h), else AAC.
  unsigned truehd_channels;  // The decoder's initial channels, from dmlp.
  size_t max_packet;
};

bool mp4_audio_detect(FILE* source) {
  return mp4_has_file_type(source);
}

bool mp4_audio_recover_zeros;

// Each open owns an even generation number and its low warning bit.
// A retiring producer cannot set the new file's warning after a reset.
static volatile LONG mp4_missing_state;

void mp4_audio_reset_missing(void) {
  for (;;) {
    LONG old = InterlockedCompareExchange(&mp4_missing_state, 0, 0);
    LONG next = (LONG)(((uint32_t)old & ~1u) + 2u);
    if (InterlockedCompareExchange(&mp4_missing_state, next, old) == old) return;
  }
}

bool mp4_audio_has_missing(void) {
  return (InterlockedCompareExchange(&mp4_missing_state, 0, 0) & 1) != 0;
}

// Limit gap treatment to an unambiguous single HEVC movie track. No
// audio-only file, still image, AVC or alternate video track qualifies.
static bool hevc_movie(const mp4_index* index) {
  bool found = false;
  for (size_t i = 0; i < mp4_index_track_count(index); ++i) {
    mp4_track_info info;
    if (!mp4_index_track(index, i, &info)) return false;
    if (info.handler != MP4_TAG('v','i','d','e')) continue;
    if (found || info.fragmented || info.item_width || info.item_height || info.descriptions != 1 ||
        (info.codec != MP4_TAG('h','v','c','1') && info.codec != MP4_TAG('h','e','v','1'))) {
      return false;
    }
    found = true;
  }
  return found;
}

// Decode the unit from fresh decoder state, as aac_pcm_probe does. With
// format, also decide implicit SBR there.
static bool probe_unit(const mp4_index* index, const struct mp4_audio_track* track,
                       const uint8_t* config, const mp4_sample* sample, bool* libfaac,
                       struct aac_pcm_format* format) {
  *libfaac = false;
  uint8_t* packet = sample->size <= MAX_PACKET_BYTES ? malloc(sample->size ? sample->size : 1)
                                                     : NULL;
  bool supported = true;
  if (packet && mp4_index_read(index, sample->offset, packet, sample->size)) {
    supported = format ? aac_pcm_probe_format(format, config, track->info.config_size, packet,
                                              sample->size, libfaac)
                       : aac_pcm_probe(&track->format, config, track->info.config_size, packet,
                                       sample->size, libfaac);
  }
  free(packet);
  return supported;
}

static bool compatible_config(mp4_index* index, size_t number, struct mp4_audio_track* track,
                              uint8_t* config) {
  const mp4_track_info* info = &track->info;
  if (!info->config_size || info->config_size > MAX_CONFIG_BYTES ||
      !mp4_index_read(index, info->config_offset, config, info->config_size)) {
    return false;
  }
  if (!aac_pcm_config(config, info->config_size, &track->format)) return false;
  // The first unit decides implicit SBR (HE-AAC signalled only in the access
  // units), and declines tools that the decoder lacks.
  mp4_cursor* cursor = mp4_index_media_cursor(index, number);
  if (!cursor) return false;
  // The first unit with bytes, as FFmpeg's command line drops empty ones.
  mp4_sample sample;
  int next;
  while ((next = mp4_cursor_next(cursor, &sample)) > 0 && !sample.size) {}
  bool libfaac, supported =
      next <= 0 || probe_unit(index, track, config, &sample, &libfaac, &track->format);
  mp4_cursor_free(cursor);
  if (!supported) return false;
  track->rate = track->format.rate;
  track->frame = track->format.frame;
  // Some muxers use a media timescale of ten ticks per sample; HE-AAC
  // tracks may use the AAC core's rate.
  if (!info->timescale || !track->rate) return false;
  track->ticks = info->timescale % track->rate ? 0 : info->timescale / track->rate;
  return true;
}

// An ac-3 or ec-3 track: its first sample decides the format, and every
// sample must give as many samples per channel (ETSI TS 102 366 Annex F).
static bool compatible_ac3(mp4_index* index, size_t number, struct mp4_audio_track* track) {
  mp4_cursor* cursor = mp4_index_cursor(index, number);
  if (!cursor) return false;
  mp4_sample sample;
  bool found = mp4_cursor_next(cursor, &sample) > 0 && sample.size <= AC3_PCM_MAX_PACKET_BYTES;
  mp4_cursor_free(cursor);
  uint8_t* packet = found ? malloc(sample.size ? sample.size : 1) : NULL;
  bool supported = packet && mp4_index_read(index, sample.offset, packet, sample.size) &&
                   !ac3_pcm_probe(packet, sample.size, &track->format);
  free(packet);
  if (!supported) return false;
  track->rate = track->format.rate;
  track->frame = track->format.frame;
  if (!track->info.timescale || !track->rate) return false;
  track->ticks = track->info.timescale % track->rate ? 0 : track->info.timescale / track->rate;
  return true;
}

// The samples of an mlpa track, one per packet, for truehd_pcm_probe.
struct truehd_mp4_probe {
  mp4_index* index;
  mp4_cursor* cursor;
  uint8_t* packet;
  unsigned left;
};

static bool truehd_mp4_next(void* context, const uint8_t** data, size_t* size) {
  struct truehd_mp4_probe* probe = context;
  mp4_sample sample;
  while (probe->left && mp4_cursor_next(probe->cursor, &sample) > 0) {
    --probe->left;
    if (!sample.size) continue;
    if (sample.size > TRUEHD_PCM_MAX_PACKET_BYTES ||
        !mp4_index_read(probe->index, sample.offset, probe->packet, sample.size)) {
      return false;
    }
    *data = probe->packet;
    *size = sample.size;
    return true;
  }
  return false;
}

// An mlpa track (MP4_SOUND_TRUEHD). FFmpeg's mov demuxer passes each sample
// to the decoder unparsed, with the channel layout of the dmlp box's channel
// assignment (libavformat/mov.c, mov_read_dmlp) until the decoder's first
// restart header sets its own. The first sample that decodes gives the
// format, and every presented sample must give as many samples as it.
static bool compatible_truehd(mp4_index* index, size_t number, struct mp4_audio_track* track) {
  uint8_t dmlp[10];
  if (track->info.config_size < sizeof dmlp ||
      !mp4_index_read(index, track->info.config_offset, dmlp, sizeof dmlp)) {
    return false;
  }
  wuffs_truehd__decoder* reader = wuffs_truehd__decoder__alloc();
  if (!reader) return false;
  uint32_t assignment = wuffs_truehd__decoder__dmlp_channel_assignment(
      reader, wuffs_base__make_slice_u8(dmlp, sizeof dmlp));
  free(reader);
  track->truehd_channels = truehd_pcm_assignment_channels(assignment);
  struct truehd_mp4_probe probe = {
      .index = index, .cursor = mp4_index_cursor(index, number),
      .packet = malloc(TRUEHD_PCM_MAX_PACKET_BYTES), .left = TRUEHD_PROBE_SAMPLES};
  bool supported = probe.cursor && probe.packet &&
                   !truehd_pcm_probe(true, true, track->truehd_channels, truehd_mp4_next, &probe,
                                     &track->format);
  free(probe.packet);
  mp4_cursor_free(probe.cursor);
  if (!supported) return false;
  track->rate = track->format.rate;
  track->frame = track->format.frame;
  if (!track->info.timescale || !track->rate) return false;
  track->ticks = track->info.timescale % track->rate ? 0 : track->info.timescale / track->rate;
  return true;
}

// Open (or after a skipped run, restart) the TrueHD decoder. A restart keeps
// the channels it last set, as FFmpeg's flushed decoder keeps its layout.
static const char* open_truehd(struct truehd_pcm_decoder* d, const struct mp4_audio_track* track) {
  bool first = !d->decoder;
  const char* detail = truehd_pcm_open(d, true);
  if (!detail && first) {
    wuffs_truehd__decoder__set_initial_channels(d->decoder, track->truehd_channels);
  }
  return detail;
}

// Map a presented sample position onto the presentation clock.
static bool rescale(int64_t a, uint64_t b, uint64_t c, int64_t* result);

// Samples to media ticks, rounded as av_rescale when not a whole multiple.
static bool sample_ticks(const struct mp4_audio_track* track, uint64_t samples, int64_t* ticks) {
  if (track->ticks) {
    if (samples > (uint64_t)INT64_MAX / track->ticks) return false;
    *ticks = (int64_t)(samples * track->ticks);
    return true;
  }
  return samples <= (uint64_t)INT64_MAX &&
         rescale((int64_t)samples, track->info.timescale, track->rate, ticks);
}

static bool timestamp(const struct mp4_audio_track* track, uint64_t position, int64_t* ns) {
  int64_t ticks;
  if (!sample_ticks(track, position, &ticks) || track->low > INT64_MAX - ticks) return false;
  return mp4_time_ns(track->low + ticks, track->info.timescale,
                     track->info.edit_start, track->info.edit_delay, track->movie_scale, ns);
}

static wuffs_base__status open_decoder(const struct mp4_audio_track* track, const uint8_t* config,
                                       struct aac_pcm_decoder* decoder) {
  return aac_pcm_open(decoder, &track->format, config, track->info.config_size);
}

// Whether the access unit has libfaac's name in a fill element, as FFmpeg's
// decoder reads it. The unit is decoded from fresh decoder state.
static bool libfaac_named(const mp4_index* index, const struct mp4_audio_track* track,
                          const uint8_t* config, const mp4_sample* sample) {
  bool libfaac;
  probe_unit(index, track, config, sample, &libfaac, NULL);
  return libfaac;
}

// FFmpeg's av_rescale: a * b / c, rounded to nearest with halfway cases away
// from zero. b and c are below 2^32.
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

// The decoded samples that FFmpeg 9.0.1 presents, which play back to back.
// The MP4 timing only selects them (libavformat/mov.c mov_fix_index and
// mov_finalize_packet, libavformat/demux.c and libavcodec/decode.c):
//
//  - With an edit, skip accounting starts at the access unit that begins
//    at or before one second ahead of the edit's media time. AAC also
//    restores state from all earlier media packets. The units before the
//    edit are decoded and discarded, and the skip adds up their sample table
//    durations and the part of a straddling unit that precedes the edit.
//    Each discarded unit takes its decoded samples (the frame: 1,024, or 960
//    with frameLengthFlag 1) off the skip, and the rest of the skip comes off
//    the units that follow.
//  - Every later unit presents all its decoded samples, whatever its sample
//    table duration, so gaps and overlaps in the timestamps do not change the
//    sound.
//  - The last unit read is the first whose duration reaches the edit end, or
//    the final unit. Its end is trimmed against the stream duration: the
//    least of the mdhd duration, the sample table total and the edit.
//  - A unit marked discard (mp4_sample.discard: overlapping track
//    fragments) is decoded and its samples dropped, as AV_PKT_FLAG_DISCARD
//    makes libavcodec/decode.c do. Like an edit's leading units, it takes
//    its decoded samples off the start skip. A unit of no bytes is neither
//    decoded nor presented: FFmpeg's command line drops empty packets
//    (fftools/ffmpeg_dec.c, decode()). Neither moves the units that follow.
//  - FFmpeg's decoder takes libfaac's name in a fill element for 1,024
//    samples of encoder delay, and skips them unless the demuxer's start
//    skip replaces that skip (decode_fill in libavcodec/aac/aacdec.c). So
//    when the edit skips nothing and the first unit decoded names libfaac,
//    the presentation starts 1,024 samples in: with 1,024-sample frames at
//    the next unit, at its own timestamp, and otherwise in the unit that the
//    skip ends in, at its timestamp plus the samples skipped in it. libfaac
//    names itself in its first frame.
//  - Without an edit, Apple's gapless tag (iTunSMPB, mp4_index.h) places
//    the presentation (mov_read_custom). Its priming is the start skip, and
//    the first presented sample keeps the timestamp of its unit plus the
//    skipped part. With a remainder, the samples from the stream duration
//    less the remainder on are discarded, when the duration exceeds both the
//    remainder and the tag's sample count. That end replaces the last
//    unit's trim: the last unit read is the first that reaches it.
//
// Six FFmpeg behaviours contradict the sample table, the edit or the
// gapless tag, and are not copied:
//
//  - FFmpeg's skip is in media ticks, and so are its readings of the tag's
//    counts. Here they are in samples, which differs only when the
//    timescale is a larger multiple of the sample rate.
//  - With an edit, FFmpeg takes a tag's priming for the start skip in place
//    of the edit's, and also cuts the tag's remainder from the edit's end.
//    Here the edit, which places the presentation exactly, governs, and the
//    tag is ignored.
//  - FFmpeg keeps a unit whose trim exceeds its frame, which only
//    happens when its sample table duration is longer, and, under the tag's
//    end, the units that start after a stream duration shorter than the
//    sample table. Here such units are dropped.
//  - FFmpeg measures the stream duration without the leading empty edit.
//    Here an empty edit only delays the presentation.
//  - Without a composition offset box, when decoding starts after the first
//    unit (an edit more than a second in), FFmpeg reads the durations from
//    the start of the sample table, so it trims the last unit by another
//    unit's duration, or by none. Here the trim uses the unit's own.
//  - FFmpeg's decoder drops any later frame that names libfaac too, as
//    where libfaac encodes were joined, so the rest of the audio plays
//    1,024 samples ahead of its timestamps. The standard gives fill
//    elements no such meaning. Here only the first unit decoded counts.
struct layout {
  uint64_t first;       // The first unit decoded. Earlier units are not read.
  uint64_t lead;        // The first unit with presented samples.
  uint64_t last;        // The last unit read.
  uint32_t lead_skip;   // Decoded samples of the lead unit before the presentation.
  uint32_t last_count;  // Presented samples of the last unit.
  uint32_t packet_bytes;  // Largest payload in the optional packet directory.
  uint64_t frames;      // Presented samples in all.
};

struct mp4_cached_plan {
  size_t number;
  uint64_t selection;
  int64_t file_size;
  bool hevc;
  struct mp4_audio_track track;
  struct layout layout;
  // For a simple Opus presentation, keep the exact sample-table totals.
  // Decoded frames still come from the packets, not stts durations.
  mp4_sound sound;
  uint64_t samples, total_ticks;
  int64_t origin;
  uint8_t config[MAX_CONFIG_BYTES];
};

struct mp4_audio_session {
  FILE* source;
  uint64_t selection;
  struct aac_history_pool* pool;
  const struct mp4_cached_plan* cached;
};

// Compact directory for direct access to dense, unfragmented tracks.
// The ordinary validation pass already has these spans. Do not retain an
// index cursor (it borrows metadata and a FILE specific to this worker).
struct mp4_audio_packet {
  uint64_t offset;
  uint32_t size, duration;
};

// One immutable directory per pinned session, at most 8 MiB. A racing
// planner can finish with its own directory, but never replaces the winner.
typedef char mp4_directory_budget[
    sizeof(struct mp4_audio_packet) * AAC_HISTORY_SHARED <= 8 * 1024 * 1024 ? 1 : -1];
static void publish_audio_plan(const struct mp4_audio_session* session,
                               struct mp4_cached_plan* copy, struct mp4_audio_packet** own) {
  struct aac_history_pool* pool = session->pool;
  copy->selection = session->selection;
  if (*own && !_fseeki64(session->source, 0, SEEK_END)) {
    copy->file_size = _ftelli64(session->source);
  }
  AcquireSRWLockExclusive(&pool->lock);
  if (!pool->plan) {
    pool->plan = copy;
    pool->packets = *own;
    *own = NULL;
  } else free(copy);
  ReleaseSRWLockExclusive(&pool->lock);
}

static bool dense_audio_packet(const mp4_sample* sample, uint64_t ordinal) {
  return sample->size && !sample->discard && sample->media_ordinal == ordinal &&
         sample->description == 1;
}

struct mp4_plan_progress {
  audio_continue keep_going;
  void* context;
  unsigned units;
  bool stopped;
  bool directory;
  struct mp4_audio_packet* packets;
};

static int plan_next(struct mp4_plan_progress* progress, mp4_cursor* cursor, mp4_sample* sample) {
  if (!(progress->units++ & 1023) && progress->keep_going &&
      !progress->keep_going(progress->context)) {
    progress->stopped = true;
    return -1;
  }
  int next = mp4_cursor_next(cursor, sample);
  if (next > 0 && !((progress->units - 1) & 1023))
    MS_TRACE(AUDIO_MP4_WALK, progress->units, sample->offset, sample->size, sample->duration);
  return next;
}

static bool checked_add(int64_t a, int64_t b, int64_t* sum) {
  if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return false;
  *sum = a + b;
  return true;
}

// Simple edits refer to composition time. Shift the edit into the
// planner's clock, preserving a leading gap by cutting it from the
// available duration. The output timestamp restores the same offset.
static bool media_edit(const struct mp4_audio_track* track, int64_t offset,
                       int64_t* start, int64_t* length, int64_t* end) {
  const mp4_track_info* info = &track->info;
  if (info->edit_duration > (uint64_t)INT64_MAX || offset == INT64_MIN ||
      !rescale((int64_t)info->edit_duration, info->timescale, track->movie_scale, length) ||
      !checked_add(info->edit_start, *length, end) || !checked_add(*end, -offset, end) ||
      !checked_add(info->edit_start, -offset, start)) {
    return false;
  }
  if (*start < 0) *start = 0;
  *length = *end > *start ? *end - *start : 0;
  return true;
}

// A sound track with several edits, or one edit at another rate, is timed by
// its cursor (mp4_index.h): every unit is decoded from the first, a unit
// marked discard presents nothing, the others their samples inside their
// edit, and a gap in the times, an empty edit or a dwell, presents silence
// (ISO 14496-12 8.6.6).
static bool edited_sound(const mp4_track_info* info) {
  return info->edit_start < 0 && !info->edits_simple && info->edit_count;
}

// Media ticks to samples, as av_rescale rounds them.
static bool tick_samples(const struct mp4_audio_track* track, int64_t ticks, int64_t* samples) {
  if (track->ticks) {
    *samples = ticks / track->ticks;
    return true;
  }
  return rescale(ticks, track->rate, track->info.timescale, samples) && *samples >= 0;
}

// An edited unit's presented samples [start, start + count) of its decoded
// frame, and the silence before them: from next_dts, the media time after
// the last presented sample, to the unit's time.
static bool edited_unit(const struct mp4_audio_track* track, const mp4_sample* sample,
                        int64_t next_dts, bool found, uint32_t* start, uint32_t* count,
                        uint64_t* silence, int64_t* after) {
  *start = *count = 0;
  *silence = 0;
  *after = next_dts;
  if (!sample->size || sample->discard) return true;
  int64_t head, tail, kept;
  if (!tick_samples(track, sample->trim_start, &head) ||
      !tick_samples(track, sample->trim_end, &tail)) {
    return false;
  }
  if (head + tail >= (int64_t)track->frame) return true;
  *start = (uint32_t)head;
  *count = track->frame - (uint32_t)(head + tail);
  int64_t gap = 0;
  if (found && sample->dts > next_dts && !tick_samples(track, sample->dts - next_dts, &gap)) {
    return false;
  }
  *silence = (uint64_t)gap;
  return sample_ticks(track, *count, &kept) && checked_add(sample->dts, kept, after);
}

// The layout of an edited track: the lead is the first unit presenting
// samples, the last the last one, and frames counts the silence too.
static bool plan_edited(const mp4_index* index, size_t number, struct mp4_audio_track* track,
                        struct layout* layout, struct mp4_plan_progress* progress,
                        const char** detail) {
  *layout = (struct layout){0};
  mp4_cursor* cursor = mp4_index_cursor(index, number);
  if (!cursor) {
    *detail = "Could not initialize the MP4 audio cursor.";
    return false;
  }
  mp4_sample sample;
  int next;
  bool found = false, ok = true;
  int64_t next_dts = 0;
  for (uint64_t i = 0; ok && (next = plan_next(progress, cursor, &sample)) > 0; ++i) {
    uint32_t start, count;
    uint64_t silence;
    ok = sample.size <= track->max_packet &&
         edited_unit(track, &sample, next_dts, found, &start, &count, &silence, &next_dts);
    if (!ok || !count) continue;
    if (!found) {
      found = true;
      layout->lead = i;
      layout->lead_skip = start;
      track->low = sample.dts;
    }
    layout->last = i;
    layout->last_count = count;
    layout->frames += silence + count;
  }
  mp4_cursor_free(cursor);
  if (!ok || next < 0) {
    *detail = "Unsupported MP4 audio edit.";
    return false;
  }
  return true;
}

static bool plan_track(const mp4_index* index, size_t number, struct mp4_audio_track* track,
                       const uint8_t* config, struct layout* layout,
                       struct mp4_plan_progress* progress, const char** detail) {
  const mp4_track_info* info = &track->info;
  const uint32_t frame_samples = track->frame;
  const int64_t frame = frame_samples;
  bool edit = info->edit_start >= 0;
  int64_t media_time = 0;
  int64_t edit_length = 0, edit_end = INT64_MAX;
  int64_t composition = 0, search = 0;
  // The gapless tag's skip, which makes a later unit the lead.
  int64_t gapless_skip = edit ? 0 : (int64_t)info->gapless_priming;

  // Pass 1: the sample table total and the first unit decoded.
  mp4_cursor* cursor = mp4_index_cursor(index, number);
  if (!cursor) {
    *detail = "Could not initialize the MP4 audio cursor.";
    return false;
  }
  uint64_t count = 0;
  int64_t total = 0, last_dts = 0;
  uint32_t last_duration = 0;
  mp4_sample sample;
  // The first unit read under an edit, as mov_fix_index's
  // find_prev_closest_index: the first of the sync samples (stss; without
  // stss every sample) at the latest timestamp at or before the search, or
  // failing that of any samples, or failing that the first. Each candidate
  // keeps its first unit with bytes, the first unit decoded.
  struct {
    uint64_t first;
    int64_t dts;
    bool set, found;
    mp4_sample sample;
  } any = {0}, key = {0};
  int next;
  *layout = (struct layout){0};
  while ((next = plan_next(progress, cursor, &sample)) > 0) {
    // The index checked PTS = DTS + a 32-bit composition offset. A
    // constant offset moves the presentation without changing any packet
    // duration. Translate the edit from composition to decode time once,
    // keeping only its overlap with nonnegative DTS. Restore the offset
    // at the output origin, including any gap before the first sample.
    if (!count) {
      composition = sample.pts - sample.dts;
      if (edit) {
        if (!media_edit(track, composition, &media_time, &edit_length, &edit_end)) {
          mp4_cursor_free(cursor);
          *detail = "Unsupported MP4 audio edit.";
          return false;
        }
        search = media_time > (int64_t)info->timescale ? media_time - info->timescale : 0;
      }
    }
    if (sample.pts - sample.dts != composition || sample.size > track->max_packet ||
        !checked_add(total, sample.duration, &total)) {
      mp4_cursor_free(cursor);
      *detail = "Unsupported MP4 AAC packet size or audio timing.";
      return false;
    }
    if (edit && sample.dts <= search && (!count || sample.dts != last_dts)) {
      any.first = count;
      any.found = false;
    }
    if (edit && sample.dts <= search && sample.sync && (!key.set || sample.dts != key.dts)) {
      key.first = count;
      key.dts = sample.dts;
      key.set = true;
      key.found = false;
    }
    if (count >= any.first && sample.size && !any.found) {
      any.sample = sample;
      any.found = true;
    }
    if (key.set && count >= key.first && sample.size && !key.found) {
      key.sample = sample;
      key.found = true;
    }
    last_dts = sample.dts;
    last_duration = sample.duration;
    ++count;
  }
  mp4_cursor_free(cursor);
  if (next < 0) {
    *detail = "Malformed MP4 audio sample table.";
    return false;
  }
  if (!count || (edit && composition && edit_end <= 0)) return true;
  layout->first = key.set ? key.first : any.first;
  const bool first_found = key.set ? key.found : any.found;
  const mp4_sample first_sample = key.set ? key.sample : any.sample;
  // The stream duration: the least of the mdhd duration, the sample table
  // total and, below, the edit.
  int64_t stream = (int64_t)(info->media_duration < (uint64_t)INT64_MAX ? info->media_duration
                                                                        : INT64_MAX);
  if (total > 0 && total < stream) stream = total;
  int64_t gapless_end = 0;
  if (!edit && info->gapless_remainder) {
    int64_t duration = 0;
    if (!rescale(stream, track->rate, info->timescale, &duration)) {
      *detail = "Unsupported MP4 AAC packet size or audio timing.";
      return false;
    }
    if (duration > (int64_t)info->gapless_remainder && duration > info->gapless_samples) {
      gapless_end = duration - (int64_t)info->gapless_remainder;
    }
  }

  // Pass 2: the units discarded before the edit and the last unit read.
  int64_t skip = 0;
  uint64_t discarded = 0;
  bool dropped = false;
  layout->last = count - 1;
  if (gapless_end) {
    cursor = mp4_index_cursor(index, number);
    if (!cursor) {
      *detail = "Could not initialize the MP4 audio cursor.";
      return false;
    }
    for (uint64_t i = 0; (next = plan_next(progress, cursor, &sample)) > 0; ++i) {
      int64_t start = 0, span = 0;
      if (!rescale(sample.dts, track->rate, info->timescale, &start) ||
          !rescale(sample.duration, track->rate, info->timescale, &span)) {
        next = -1;
        break;
      }
      if (span < frame) span = frame;
      if (start >= gapless_end - span) {
        layout->last = i;
        last_dts = sample.dts;
        last_duration = sample.duration;
        break;
      }
    }
    mp4_cursor_free(cursor);
    if (next < 0) {
      *detail = "Unsupported MP4 AAC packet size or audio timing.";
      return false;
    }
  } else if (edit) {
    cursor = mp4_index_cursor(index, number);
    if (!cursor) {
      *detail = "Could not initialize the MP4 audio cursor.";
      return false;
    }
    bool started = false;
    for (uint64_t i = 0; (next = plan_next(progress, cursor, &sample)) > 0; ++i) {
      if (i < layout->first) continue;
      // FFmpeg gives the final unit the edit's length.
      int64_t length = i + 1 < count ? (int64_t)sample.duration : edit_length;
      int64_t stop;
      if (!checked_add(sample.dts, length, &stop)) stop = INT64_MAX;
      bool discard = false, ok = true;
      if (sample.dts < media_time || sample.dts >= edit_end) {
        if (sample.dts < media_time && stop > media_time) {
          ok = checked_add(skip, media_time - sample.dts, &skip);
          started = true;
        } else if (!started) {
          ok = checked_add(skip, length, &skip);
          ++discarded;
        } else {
          discard = true;
        }
      } else {
        started = true;
      }
      if (!ok) {
        next = -1;
        break;
      }
      if (stop >= edit_end) {
        layout->last = i;
        last_dts = sample.dts;
        last_duration = sample.duration;
        dropped = discard;
        break;
      }
    }
    mp4_cursor_free(cursor);
    if (next < 0) {
      *detail = "Unsupported MP4 audio edit.";
      return false;
    }
  }

  // The last unit's trim, from FFmpeg's discard padding. As in FFmpeg, the
  // stream duration is compared with the unit's timestamp from the edit's
  // media time.
  if (edit && edit_length < stream) stream = edit_length;
  int64_t pts = last_dts - media_time;
  int64_t duration = last_duration;
  if (!duration && stream >= pts) duration = stream - pts;
  int64_t kept = stream < pts ? 0 : duration < stream - pts ? duration : stream - pts;
  int64_t start = 0, first_discard = 0, end = 0, span = 0, padding = 0;
  if (!rescale(pts, track->rate, info->timescale, &start) ||
      !rescale(kept, track->rate, info->timescale, &first_discard) ||
      !rescale(stream, track->rate, info->timescale, &end) ||
      !rescale(duration, track->rate, info->timescale, &span) ||
      !checked_add(start, first_discard, &first_discard)) {
    *detail = "Unsupported MP4 AAC packet size or audio timing.";
    return false;
  }
  if (gapless_end) first_discard = gapless_end;
  if (span < frame) span = frame;
  if (first_discard && start < end && start <= INT64_MAX - span && start + span >= first_discard) {
    padding = start + span - first_discard < span ? start + span - first_discard : span;
  }

  // Follow the decoder: each discarded unit takes a whole frame off the skip.
  int64_t samples_skipped = 0;
  if (!rescale(skip, track->rate, info->timescale, &samples_skipped)) {
    *detail = "Unsupported MP4 audio edit.";
    return false;
  }
  bool libfaac = false;
  if (gapless_skip) {
    samples_skipped = gapless_skip;
  } else if (!skip && !discarded && first_found && !track->ac3 && !track->truehd &&
             libfaac_named(index, track, config, &first_sample)) {
    // 1,024 samples whatever the frame length: with 960-sample frames the
    // presentation starts 64 samples into the second unit.
    samples_skipped = AAC_PCM_LIBFAAC_SKIP;
    libfaac = true;
  }
  // Pass 3: the lead, walking the units from the first decoded. Each decoded
  // unit before the lead takes a frame off the skip; the edit's leading
  // units and units marked discard do so even when less is left. Then the
  // presented units up to the last read.
  uint64_t remaining = (uint64_t)samples_skipped;
  const uint64_t leading_end = layout->first + discarded;  // After the edit's leading units.
  uint64_t lead = UINT64_MAX, middle = 0;
  int64_t lead_dts_found = 0;
  bool last_presents = false;
  // Where the skip would end if units of no bytes were decoded too.
  uint64_t full_remaining = (uint64_t)samples_skipped;
  int64_t full_dts = 0;
  bool full_found = false;
  cursor = mp4_index_cursor(index, number);
  if (!cursor) {
    *detail = "Could not initialize the MP4 audio cursor.";
    return false;
  }
  // Keep the memory bound independent of media length. A directory is
  // optional, including on allocation failure, like the PNS checkpoints.
  if (progress->directory && !track->format.sbr_mode &&
      !info->fragmented && info->descriptions == 1 && layout->last >= 2 * AAC_PCM_SEEK_PREFIX_UNITS &&
      layout->last < AAC_HISTORY_SHARED) {
    progress->packets = malloc((size_t)(layout->last + 1) * sizeof *progress->packets);
  }
  for (uint64_t i = 0; i <= layout->last && (next = plan_next(progress, cursor, &sample)) > 0; ++i) {
    if (progress->packets) {
      if (!dense_audio_packet(&sample, i)) {
        free(progress->packets);
        progress->packets = NULL;
      } else {
        progress->packets[i] = (struct mp4_audio_packet){sample.offset, sample.size, sample.duration};
        if (sample.size > layout->packet_bytes) layout->packet_bytes = sample.size;
      }
    }
    if (i < layout->first) continue;
    bool empty = !sample.size;
    bool presents = !empty && !sample.discard;
    if (!full_found) {
      if (i < leading_end || sample.discard || full_remaining >= frame_samples) {
        full_remaining = full_remaining > frame_samples ? full_remaining - frame_samples : 0;
      } else {
        full_found = true;
        full_dts = sample.dts;
      }
    }
    if (lead == UINT64_MAX) {
      if (empty) continue;
      if (i < leading_end || !presents || remaining >= frame_samples) {
        remaining = remaining > frame_samples ? remaining - frame_samples : 0;
        continue;
      }
      lead = i;
      lead_dts_found = sample.dts;
      if (i == layout->last) last_presents = true;
      continue;
    }
    if (i == layout->last) {
      last_presents = presents;
    } else if (presents) {
      ++middle;
    }
  }
  mp4_cursor_free(cursor);
  if (next < 0) {
    *detail = "Malformed MP4 audio sample table.";
    return false;
  }
  if (lead == UINT64_MAX) return true;
  layout->lead = lead;
  layout->lead_skip = (uint32_t)remaining;
  // The first presented sample keeps its unit's timestamp plus the part
  // skipped, as libavcodec/decode.c advances a trimmed frame's timestamp:
  // after libfaac's frame the next unit's, and under the gapless tag the
  // skip's place in the sample table. An edit's skip ends at its media time.
  // A unit of no bytes ahead of the lead takes nothing off the skip, which
  // drops a whole later unit, and FFmpeg's presentation starts later by the
  // difference.
  int64_t lead_ticks = 0, full_ticks = 0, low = 0, late = 0;
  if (!sample_ticks(track, layout->lead_skip, &lead_ticks) ||
      !checked_add(lead_dts_found, lead_ticks, &low) || !full_found ||
      !sample_ticks(track, full_remaining, &full_ticks) ||
      !checked_add(full_dts, full_ticks, &late) || !checked_add(low, -late, &late) ||
      (edit && !libfaac && !checked_add(media_time, late, &low)) ||
      !checked_add(low, composition, &track->low)) {
    *detail = "Unsupported MP4 AAC packet size or audio timing.";
    return false;
  }
  int64_t last_count = layout->lead == layout->last ? frame - layout->lead_skip : frame;
  if (dropped || !last_presents) {
    last_count = 0;
  } else if (padding > 0) {
    last_count = padding < last_count ? last_count - padding : 0;
  }
  layout->last_count = (uint32_t)last_count;
  layout->frames = layout->lead == layout->last
      ? (uint64_t)last_count
      : (frame_samples - layout->lead_skip) + middle * frame_samples + (uint64_t)last_count;
  int64_t end_ns;
  if (!timestamp(track, layout->frames, &end_ns)) {
    *detail = "MP4 audio timestamp exceeds the playback clock range.";
    return false;
  }
  return true;
}

// The same initial format checks feed automatic selection, the track
// catalog and explicit-track playback. Track IDs survive index rebuilds.
static const wchar_t* choose_format(mp4_index* index, size_t number, struct mp4_audio_track* track,
                                     mp4_sound* sound, uint8_t* config, bool* recognized) {
  const mp4_track_info* info = &track->info;
  if (info->handler != MP4_TAG('s','o','u','n')) return NULL;
  if (mp4_index_sound(index, number, sound)) {
    if (sound->format == MP4_SOUND_OPUS) return L"Opus";
    if (sound->format == MP4_SOUND_MP3) return L"MP3";
    if (sound->format == MP4_SOUND_FLAC) return L"FLAC";
#ifdef WUFFS_VIEWER_CLASSIC
    if (sound->format == MP4_SOUND_AMR_NB && sound->amr_frames_per_sample) return L"AMR-NB";
#ifdef WUFFS_VIEWER_AMR_WB
    if (sound->format == MP4_SOUND_AMR_WB && sound->amr_frames_per_sample) return L"AMR-WB";
#endif
#endif
    if (pcm_s16_known(sound->format)) return L"PCM";
    track->truehd = sound->format == MP4_SOUND_TRUEHD;
  }
  track->ac3 = info->codec == MP4_TAG('a','c','-','3') || info->codec == MP4_TAG('e','c','-','3');
  if (!track->ac3 && !track->truehd &&
      (info->codec != MP4_TAG('m','p','4','a') || !info->config_size)) return NULL;
  *recognized = true;
  track->max_packet = track->ac3 ? AC3_PCM_MAX_PACKET_BYTES
                      : track->truehd ? TRUEHD_PCM_MAX_PACKET_BYTES : MAX_PACKET_BYTES;
  if (track->ac3) return compatible_ac3(index, number, track) ? L"AC-3" : NULL;
  if (track->truehd) return compatible_truehd(index, number, track) ? L"TrueHD" : NULL;
  return compatible_config(index, number, track, config) ? L"AAC" : NULL;
}

size_t mp4_audio_choices_with_chapters(FILE* file, struct audio_choices* choices,
                                       struct mp4_chapter_mark* marks, size_t capacity,
                                       audio_continue live, void* context) {
  return mp4_audio_survey(file, choices, marks, capacity, live, context, NULL);
}

size_t mp4_audio_survey(FILE* file, struct audio_choices* choices,
                        struct mp4_chapter_mark* marks, size_t capacity,
                        audio_continue live, void* context, bool (*video)(const mp4_track_info*)) {
  *choices = (struct audio_choices){0};
  int64_t here = _ftelli64(file);
  mp4_index* index = here >= 0 && mp4_audio_detect(file) ?
      mp4_index_open_live(file, NULL, live, context, NULL) : NULL;
  uint8_t config[MAX_CONFIG_BYTES];
  for (size_t n = 0; index && n < mp4_index_track_count(index); ++n) {
    if (live && !live(context)) break;
    struct mp4_audio_track track = {.movie_scale = mp4_index_timescale(index)};
    mp4_sound sound = {0};
    bool recognized = false;
    if (!mp4_index_track(index, n, &track.info)) continue;
    if (track.info.handler == MP4_TAG('v','i','d','e')) {
      if (video && video(&track.info))
        video_choice_add(&choices->video, track.info.id, track.info.name);
      if (choices->video_present) choices->video_name[0] = 0;
      else memcpy(choices->video_name, track.info.name, sizeof choices->video_name);
      choices->video_present = true;
      continue;
    }
    if (choices->count >= AUDIO_CHOICE_LIMIT) continue;
    const wchar_t* label = choose_format(index, n, &track, &sound, config, &recognized);
    if (label) {
      struct audio_choice* choice = &choices->tracks[choices->count++];
      *choice = (struct audio_choice){.id = track.info.id, .codec = label};
      memcpy(choice->name, track.info.name, sizeof choice->name);
      memcpy(choice->language, track.info.language, sizeof track.info.language);
    }
  }
  size_t chapters = mp4_index_chapters(index, marks, capacity, live, context);
  mp4_index_free(index);
  if (here >= 0) _fseeki64(file, here, SEEK_SET);
  return chapters;
}

void mp4_audio_choices(FILE* file, struct audio_choices* choices) {
  mp4_audio_choices_with_chapters(file, choices, NULL, 0, NULL, NULL);
}

const wchar_t* mp4_audio_label(FILE* file) {
  struct audio_choices choices;
  mp4_audio_choices(file, &choices);
  return choices.count ? choices.tracks[0].codec : L"AAC";
}

// A cached complete LC unit was previously read and validated through
// this pinned open file. Postpone its payload read until it is one of
// the last two units needed for overlap. A miss (including an omitted
// channel) flushes these before resuming the ordinary syntax walk.
struct lc_prefix {
  mp4_sample samples[2];
  uint32_t after[2];
  unsigned count;
};

static void defer_lc(struct lc_prefix* prefix, struct aac_pcm_decoder* d,
                     mp4_sample sample, uint32_t after) {
  if (prefix->count == 2) {
    // Both retained units have all channels. They supersede any older
    // pending synthesis history. Preserve the noise state before them.
    d->pending = 0;
    wuffs_aac__decoder__restore_pns_state(d->decoder, prefix->after[0]);
    ++d->units;
    prefix->samples[0] = prefix->samples[1];
    prefix->after[0] = prefix->after[1];
    --prefix->count;
  }
  prefix->samples[prefix->count] = sample;
  prefix->after[prefix->count++] = after;
}

// On a dense track each unit between the lead and tail contributes one
// frame. Find the first non-skipped packet on the same integer grid as
// playback, even for an edit that cuts through an access unit. The final
// packet is never skipped, including a request beyond EOF.
static uint64_t fixed_frame_resume(const struct mp4_audio_track* track, const struct layout* layout,
                          int64_t skip_end) {
  uint64_t lo = layout->lead + 1, hi = layout->last;
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    uint64_t after = (mid + 1 - layout->lead) * track->frame - layout->lead_skip;
    int64_t end;
    if (!timestamp(track, after, &end) || end > skip_end) hi = mid;
    else lo = mid + 1;
  }
  return lo;
}

static mp4_sample audio_packet_sample(const struct mp4_audio_packet* packets, uint64_t i) {
  return (mp4_sample){.offset = packets[i].offset, .size = packets[i].size,
                      .duration = packets[i].duration, .description = 1,
                      .media_ordinal = (uint32_t)i};
}

// Batch adjacent payloads in the existing packet buffer. Never read
// an interleaved video span to reach the next audio chunk. A failed
// lookahead still permits the current packet if its own read succeeds.
struct mp4_audio_window {
  uint64_t offset;
  size_t size;
  FILE* file;
  uint64_t file_size;
};

// An indexed read or its equivalent on the current worker's pinned handle.
// The directory owns no FILE or cursor from the worker that validated it.
static bool read_audio_span(const mp4_index* index, const struct mp4_audio_window* window, uint64_t offset,
                    uint8_t* buffer, size_t size) {
  MS_TRACE(AUDIO_MP4_SPAN, offset, size, index != NULL, 0);
  if (index) return mp4_index_read(index, offset, buffer, size);
  return offset <= window->file_size && size <= window->file_size - offset &&
         !_fseeki64(window->file, (int64_t)offset, SEEK_SET) &&
         fread(buffer, 1, size, window->file) == size;
}

typedef char audio_lookahead_budget[
    MAX_PACKET_BYTES <= (int)AC3_PCM_MAX_PACKET_BYTES &&
    MAX_PACKET_BYTES <= (int)TRUEHD_PCM_MAX_PACKET_BYTES ? 1 : -1];
static uint8_t* read_audio_packet(const mp4_index* index, const struct mp4_audio_packet* packets,
                        uint64_t last, const mp4_sample* sample, struct mp4_audio_window* window,
                        uint8_t* buffer) {
  if (!packets) return mp4_index_read(index, sample->offset, buffer, sample->size) ? buffer : NULL;
  uint64_t delta = sample->offset - window->offset;
  if (delta <= window->size && sample->size <= window->size - delta) return buffer + delta;
  size_t size = sample->size;
  // Other codecs admit larger packets. Bound lookahead by the smallest
  // packet buffer and always permit a single validated larger payload.
  for (uint64_t i = sample->media_ordinal; size < MAX_PACKET_BYTES && i < last; ++i) {
    const struct mp4_audio_packet* next = &packets[i + 1];
    if (next->offset != sample->offset + size || next->size > MAX_PACKET_BYTES - size) break;
    size += next->size;
  }
  if (!read_audio_span(index, window, sample->offset, buffer, size)) {
    if (size == sample->size || !read_audio_span(index, window, sample->offset, buffer, sample->size))
      return NULL;
    size = sample->size;
  }
  window->offset = sample->offset;
  window->size = size;
  return buffer;
}

#include "mp4-sound.inc"

// A noise-free landing does not imply a noise-free suffix. Keep enough
// compressed units ahead to rebuild a skipped prefix in bounded slices
// before any later PNS block needs it. The two passes never alternate
// file reads: during catch-up, playback consumes the buffered units.
enum { LC_HISTORY_SLICE = 256, LC_LOOKAHEAD_BYTES = 4 * 1024 * 1024 };
struct lc_guard {
  struct aac_pcm_decoder scout;
  uint8_t* bytes;
  uint64_t first, next, history;
  size_t depth, stride;
  uint32_t initial;
};

static void lc_guard_close(struct lc_guard* g) {
  aac_pcm_close(&g->scout);
  free(g->bytes);
  *g = (struct lc_guard){0};
}

enum lc_check { LC_INDEPENDENT, LC_EXACT, LC_REPLAY, LC_STOPPED };

static enum lc_check lc_guard_step(struct lc_guard* g, struct aac_pcm_decoder* d, uint64_t token,
    const mp4_index* index, const struct mp4_audio_track* track, const uint8_t* config,
    const struct mp4_audio_packet* packets, const struct layout* layout, uint64_t i, struct mp4_audio_window* window,
    uint8_t* packet, audio_continue live, void* context) {
  struct aac_pcm_decoder* scout = &g->scout;
  const uint64_t last = layout->last;
  if (!g->depth) {
    g->first = g->next = i;
    g->depth = (size_t)(1 + (i + LC_HISTORY_SLICE - 1) / LC_HISTORY_SLICE);
    if (g->depth > last + 1 - i) g->depth = (size_t)(last + 1 - i);
    g->stride = layout->packet_bytes;
    if (!g->stride || g->depth > LC_LOOKAHEAD_BYTES / g->stride ||
        !(g->bytes = malloc(g->stride * g->depth)) ||
        open_decoder(track, config, scout).repr) return LC_REPLAY;
    // Settle implicit SBR with the same first packet as the real decoder.
    mp4_sample first = audio_packet_sample(packets, 0);
    uint8_t* raw = read_audio_packet(index, packets, last, &first, window, packet);
    if (!raw || aac_pcm_decode(scout, &track->format, raw, first.size).repr) return LC_REPLAY;
    g->initial = wuffs_aac__decoder__pns_state(scout->decoder);
    wuffs_aac__decoder__scan_lc(scout->decoder, true);
  }
  while (!g->history && g->next <= last && g->next < i + g->depth) {
    if (live && !live(context)) return LC_STOPPED;
    mp4_sample s = audio_packet_sample(packets, g->next);
    uint8_t* raw = read_audio_packet(index, packets, last, &s, window, packet);
    if (!raw || s.size > g->stride || aac_pcm_decode(scout, &track->format, raw, s.size).repr)
      return LC_REPLAY;
    if (g->initial != wuffs_aac__decoder__pns_state(scout->decoder) ||
        !wuffs_aac__decoder__all_channels_present(scout->decoder)) {
      // An immediate dependency needs ordinary serial reconstruction.
      // Otherwise we have at least ceil(first / LC_HISTORY_SLICE) units.
      if (i == g->first) return LC_REPLAY;
      g->history = 1;
      wuffs_aac__decoder__restore_pns_state(scout->decoder, g->initial);
      break;
    }
    memcpy(g->bytes + g->next % g->depth * g->stride, raw, s.size);
    ++g->next;
  }
  if (g->history) {
    for (unsigned n = 0; g->history < g->first && n < LC_HISTORY_SLICE; ++n, ++g->history) {
      if (live && !live(context)) return LC_STOPPED;
      uint32_t state;
      if (token && aac_history_step(token, g->history, true, &state)) {
        wuffs_aac__decoder__restore_pns_state(scout->decoder, state);
        continue;
      }
      mp4_sample s = audio_packet_sample(packets, g->history);
      uint8_t* raw = read_audio_packet(index, packets, last, &s, window, packet);
      if (!raw || aac_pcm_decode(scout, &track->format, raw, s.size).repr) return LC_REPLAY;
      if (token && wuffs_aac__decoder__all_channels_present(scout->decoder)) {
        state = wuffs_aac__decoder__pns_state(scout->decoder);
        aac_history_step(token, g->history, false, &state);
      }
    }
    if (g->history == g->first) {
      wuffs_aac__decoder__restore_pns_state(d->decoder,
          wuffs_aac__decoder__pns_state(scout->decoder));
      return LC_EXACT;
    }
  }
  return LC_INDEPENDENT;
}

// skip_before_ns is INT64_MIN to decode every access unit. Otherwise the
// first presented access unit is still presented, so callers see the track
// origin, and so is the last one. Earlier units can still be needed to
// establish overlap, noise or other state.
static enum audio_decode_result run_audio(
    FILE* source, uint64_t id, int64_t skip_before_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, int64_t* first, int64_t* end, const char** detail, bool probe) {
  const LONG generation = InterlockedCompareExchange(&mp4_missing_state, 0, 0) & ~1L;
  if (keep_going && !keep_going(context)) return AUDIO_DECODE_STOPPED;
  if (!mp4_audio_detect(source)) return AUDIO_DECODE_NO_TRACK;
  const char* refusal = NULL;
  mp4_index* index = NULL;
  struct mp4_audio_track track;
  struct mp4_audio_window window = {0};
  mp4_cursor* cursor = NULL;
  mp4_cursor* media = NULL;
  struct aac_pcm_decoder decoder = {0};
  struct ac3_pcm_decoder ac3 = {0};
  struct truehd_pcm_decoder truehd = {0};
  enum audio_decode_result result = AUDIO_DECODE_ERROR;
  struct aac_pcm_output resampled = {0};
  uint8_t* packet = NULL;
  struct mp4_audio_packet* own_packets = NULL;
  const struct mp4_audio_packet* packets = NULL;
  struct lc_guard guard = {0};
  struct layout layout;
  bool aac_present = false, edited = false, stopped = false;
  int16_t* silence = NULL;
  size_t number = 0;
  uint8_t config[MAX_CONFIG_BYTES];
  // The plan, configuration and packet directory are published together
  // and immutable until the last worker releases this pinned file.
  struct aac_history_pool* pool = source == aac_scope.file ? aac_scope.pool : NULL;
  const struct mp4_cached_plan* cached = NULL;
  if (pool) {
    AcquireSRWLockShared(&pool->lock);
    cached = pool->plan;
    ReleaseSRWLockShared(&pool->lock);
  }
  struct mp4_audio_session session = {source, id, pool, cached};
  MS_TRACE(AUDIO_MP4_OPEN, id, skip_before_ns, emit != NULL, cached != NULL);
  // The dense directory covers the complete, validated presentation.
  // Only reuse it directly for the identical selection on a pinned file.
  // Changing between automatic and explicit selection still goes through
  // the index, even if the cached track has the requested ID.
  if (cached && pool->packets && cached->selection == id && cached->file_size > 0) {
    MS_TRACE(AUDIO_MP4_CACHE, id, cached->number, cached->file_size, cached->sound.format);
    if (_fseeki64(source, 0, SEEK_END) || _ftelli64(source) != cached->file_size) {
      *detail = "Could not verify the MP4 audio file size.";
      return AUDIO_DECODE_ERROR;
    }
    window.file = source;
    window.file_size = (uint64_t)cached->file_size;
    number = cached->number;
    track = cached->track;
    if (cached->sound.format == MP4_SOUND_OPUS) {
      return run_sound(&session, NULL, number, &track, &cached->sound, skip_before_ns, emit,
                       keep_going, context, first, end, detail);
    }
    layout = cached->layout;
    packets = pool->packets;
    if (!track.ac3 && !track.truehd) memcpy(config, cached->config, track.info.config_size);
    goto planned;
  }
  index = mp4_index_open_live(source, &refusal, keep_going, context, &stopped);
  MS_TRACE(AUDIO_MP4_INDEX, id, index != NULL, stopped, 0);
  if (!index) {
    if (stopped) return AUDIO_DECODE_STOPPED;
    *detail = refusal ? refusal : "Could not read the MP4 audio index.";
    return AUDIO_DECODE_ERROR;
  }
  for (; number < mp4_index_track_count(index); ++number) {
    track = (struct mp4_audio_track){.movie_scale = mp4_index_timescale(index)};
    if (!mp4_index_track(index, number, &track.info) || (id && track.info.id != id)) continue;
    mp4_sound sound = {0};
    if (cached && cached->number == number && pool->packets && !cached->sound.format) {
      // Avoid temporary Wuffs decoders on each subsequent seek.
      // The playback decoder still checks the first actual unit.
      track = cached->track;
      if (!track.ac3 && !track.truehd) memcpy(config, cached->config, track.info.config_size);
    } else if (!choose_format(index, number, &track, &sound, config, &aac_present)) {
      continue;
    }
    if (!track.max_packet) {
      result = run_sound(&session, index, number, &track, &sound, skip_before_ns, emit,
                         keep_going, context, first, end, detail);
      goto done;
    }
    track.low = track.info.edit_start < 0 ? 0 : track.info.edit_start;
    edited = edited_sound(&track.info);
    if (cached && cached->number == number) {
      layout = cached->layout;
      track.low = cached->track.low;
      packets = pool->packets;
    } else {
      struct mp4_plan_progress progress = {.keep_going = keep_going, .context = context,
          .directory = (pool && !cached) || (emit && skip_before_ns != INT64_MIN)};
      MS_TRACE(AUDIO_MP4_PLAN, number, edited, track.info.fragmented, progress.directory);
      if (!(edited ? plan_edited(index, number, &track, &layout, &progress, detail)
                   : plan_track(index, number, &track, config, &layout, &progress, detail))) {
        free(progress.packets);
        if (progress.stopped) {
          result = AUDIO_DECODE_STOPPED;
          *detail = NULL;
        }
        goto done;
      }
      packets = own_packets = progress.packets;
      if (pool && !cached) {
        struct mp4_cached_plan* copy = malloc(sizeof *copy);
        if (copy) {
          *copy = (struct mp4_cached_plan){.number = number, .track = track, .layout = layout};
          if (own_packets) {
            if (!track.ac3 && !track.truehd) memcpy(copy->config, config, track.info.config_size);
            copy->hevc = hevc_movie(index);
          }
          publish_audio_plan(&session, copy, &own_packets);
        }
      }
    }
    cursor = mp4_index_cursor(index, number);
    if (!cursor) {
      *detail = "Could not initialize the MP4 audio cursor.";
      goto done;
    }
    break;
  }
  if (!cursor) {
    if (aac_present) {
      *detail = "MP4 audio needs AAC-LC without SBR or PS, in a channel layout that FFmpeg "
                "downmixes to stereo, or AC-3 or E-AC-3 (FFmpeg's subset), or TrueHD.";
    } else {
      result = AUDIO_DECODE_NO_TRACK;
    }
    goto done;
  }
planned:
  MS_TRACE(AUDIO_MP4_LAYOUT, number, track.rate, layout.frames, packets != NULL);
  if (!layout.frames) {
    result = AUDIO_DECODE_NO_TRACK;
    goto done;
  }
  if (!emit) {
    if (!timestamp(&track, 0, first) || !timestamp(&track, layout.frames, end)) {
      *detail = "MP4 audio timestamp exceeds the playback clock range.";
      goto done;
    }
    result = AUDIO_DECODE_COMPLETE;
    goto done;
  }
  wuffs_base__status status =
      track.ac3      ? wuffs_base__make_status(ac3_pcm_open(&ac3))
      : track.truehd ? wuffs_base__make_status(open_truehd(&truehd, &track))
                     : open_decoder(&track, config, &decoder);
  if (status.repr) {
    *detail = status.repr;
    goto done;
  }
  const struct aac_pcm_format* format = &track.format;
  *detail = aac_pcm_output_open(&resampled, track.rate, format->channels,
                                format->channels > 1 ? &format->matrix : NULL);
  if (*detail) goto done;
  resampled.keep_going = keep_going;
  resampled.keep_context = context;
  if (!timestamp(&track, 0, &resampled.origin_ns)) {
    *detail = "MP4 audio timestamp exceeds the playback clock range.";
    goto done;
  }
  packet = malloc(track.max_packet);
  silence = edited ? calloc((size_t)AAC_PCM_CHUNK * format->channels, sizeof *silence) : NULL;
  if (!packet || (edited && !silence)) {
    *detail = "Could not allocate an MP4 AAC packet.";
    goto done;
  }
  const uint32_t frame_samples = track.frame;

  // The skip threshold, in nanoseconds on the presentation clock.
  int64_t skip_end = INT64_MIN;
  if (skip_before_ns != INT64_MIN) {
    int64_t preroll = (int64_t)(track.truehd ? (uint32_t)TRUEHD_WARM_UNITS * track.frame
                                             : AAC_PCM_SEEK_PREROLL_SAMPLES) *
                      INT64_C(1000000000) / track.rate;
    skip_end = skip_before_ns > INT64_MIN + preroll ? skip_before_ns - preroll : INT64_MIN;
  }
  const bool aac = !track.ac3 && !track.truehd;
  const bool scan = aac && !format->sbr_mode && wuffs_aac__decoder__can_scan_lc(decoder.decoder);
  // This playback policy is only for a simple indexed AAC-LC timeline.
  // At 48 kHz one media tick is one output sample and no resampler can
  // mix a preceding good sample into a missing interval. Implicit SBR
  // must already have been ruled out by the first intact access unit.
  const bool recover = !probe && mp4_audio_recover_zeros && scan && !edited && !track.info.fragmented &&
                       track.info.descriptions == 1 && track.ticks == 1 &&
                       track.rate == AAC_PCM_SAMPLE_RATE && frame_samples == 1024 &&
                       format->core_rate == track.rate && format->core_channels == format->channels &&
                       !aac_pcm_resampling(&resampled) && (index ? hevc_movie(index) : cached->hevc);
  struct audio_seek_history* ac3_history = !probe && track.ac3 && !edited
      ? audio_seek_history_open(source, AUDIO_POINT_AC3_MP4, number, sizeof__wuffs_ac3__decoder())
      : NULL;
  uint64_t ac3_resume = 0;
  bool in_gap = false;
  struct lc_prefix prefix = {0};
  if (scan && !probe) decoder.token = aac_history_track(source, AAC_HISTORY_MP4, number);
  if (aac && (edited || !scan)) skip_end = INT64_MIN;
  uint64_t next_media = 0;
  bool keep_prefix = !probe && !track.ac3 && !track.truehd &&
                     aac_pcm_seek_prefix(format, resampled.origin_ns, skip_end);
  const uint64_t token = decoder.token;
  uint64_t resume = packets && !keep_prefix && skip_end != INT64_MIN
                        ? fixed_frame_resume(&track, &layout, skip_end) : 0;
  MS_TRACE(AUDIO_MP4_SEEK, skip_end, resume, scan, keep_prefix);
  uint64_t overlap_end = 0;
  bool unknown_noise = false;
  bool skipped = false;
  unsigned warmup = 0;
  uint64_t presented = 0;  // Samples of the units before this one.
  int64_t next_dts = 0;    // An edited track's media time after the last presented sample.
  bool found = false;
  mp4_sample sample;
  for (uint64_t i = 0; i <= layout.last; ++i) {
    if (keep_going && !keep_going(context)) {
      result = AUDIO_DECODE_STOPPED;
      goto done;
    }
    // Keep the first packet (including the implicit SBR decision) and
    // the first presented packet (including a mid-frame edit). Skip only
    // the interior of a long run, with two whole packets for LC overlap.
    uint64_t to = i == layout.lead + 1 ? resume : i == 1 ? layout.lead : 0;
    if (scan && packets && to > i + (probe ? 2 : AAC_PCM_SEEK_PREFIX_UNITS) &&
        decoder.units && !in_gap) {
      lc_guard_close(&guard);
      i = to - 2;
      if (i > layout.lead) presented = (i - layout.lead) * frame_samples - layout.lead_skip;
      prefix.count = decoder.pending = 0;
      uint32_t state;
      // An amplitude probe warms the overlap locally and deliberately
      // keeps the decoder's own noise phase, with no history token.
      if (!probe) {
        unknown_noise = !token || !aac_history_step(token, i - 1, true, &state);
        if (!unknown_noise) wuffs_aac__decoder__restore_pns_state(decoder.decoder, state);
      }
      // Never publish speculative noise states to another seek.
      decoder.token = unknown_noise ? 0 : token;
      overlap_end = to;
      MS_TRACE(AUDIO_MP4_LC_JUMP, i, to, presented, unknown_noise);
    }
    // The same isolated amplitude probe can warm AC-3 overlap locally.
    // No approximate dither state can reach ac3_history.
    if (probe && track.ac3 && !edited && packets && i == layout.lead + 1 && resume > i + 2) {
      i = resume - 2;
      presented = (i - layout.lead) * frame_samples - layout.lead_skip;
      resampled.active = false;
      skipped = true;
    }
    // Keep the actual first presentation and its format checks. A saved
    // decoder includes the dither generator and overlap after the last
    // complete packet. Only a dense directory can skip cursor traversal.
    if (ac3_history && i == layout.lead + 1 && skip_end != INT64_MIN) {
      struct audio_seek_point point = {.offset = i, .ready_ns = skip_end};
      if (audio_seek_resume(ac3_history, &point, ac3.decoder)) {
        ac3_resume = point.index;
        MS_TRACE(AUDIO_MP4_AC3_JUMP, ac3_resume, point.position, point.ready_ns, packets != NULL);
        if (packets) i = ac3_resume;
        presented = point.position;
        resampled.active = false;
        skipped = true;
      }
    }
    // TrueHD's skip threshold already includes the full major-sync
    // preroll. Restore the exact sample grid at its first warm-up unit.
    if (track.truehd && packets && i == layout.lead + 1 && resume > i) {
      MS_TRACE(AUDIO_MP4_TRUEHD_JUMP, i, resume, skip_end, 0);
      i = resume;
      presented = (i - layout.lead) * frame_samples - layout.lead_skip;
      resampled.active = false;
      skipped = true;
    }
    if (packets) {
      sample = audio_packet_sample(packets, i);
    } else if (mp4_cursor_next(cursor, &sample) <= 0) {
      *detail = "Malformed MP4 audio sample table.";
      goto done;
    }
    MS_TRACE(AUDIO_MP4_PACKET, i, sample.offset, sample.size, sample.duration);
    if ((i < layout.first && !aac) || i < ac3_resume) continue;
    // The unit's presented samples, and their position in the presentation.
    bool last = i == layout.last;
    uint32_t start = 0, frames = 0;
    uint64_t position = presented;
    if (edited) {
      uint64_t gap;
      if (!edited_unit(&track, &sample, next_dts, found, &start, &frames, &gap, &next_dts)) {
        *detail = "Unsupported MP4 audio edit.";
        goto done;
      }
      found = found || frames;
      // The silence of an empty edit or a dwell before the unit.
      if (skipped && gap) resampled.restarted = true;
      for (uint64_t sent = 0; sent < gap;) {
        if (keep_going && !keep_going(context)) {
          result = AUDIO_DECODE_STOPPED;
          goto done;
        }
        uint32_t n = gap - sent < AAC_PCM_CHUNK ? (uint32_t)(gap - sent) : AAC_PCM_CHUNK;
        int64_t at;
        if (!timestamp(&track, position + sent, &at)) {
          *detail = "MP4 audio timestamp exceeds the playback clock range.";
          goto done;
        }
        enum audio_decode_result step = aac_pcm_present_s16(&resampled, silence, n, position + sent,
                                                            at, emit, context, detail);
        if (step != AUDIO_DECODE_COMPLETE) {
          result = step;
          goto done;
        }
        sent += n;
      }
      position += gap;
      presented += gap;
    } else if (i >= layout.lead && sample.size && !sample.discard) {
      start = i == layout.lead ? layout.lead_skip : 0;
      frames = last ? layout.last_count : frame_samples - start;
    }
    presented += frames;
    if (!sample.size) continue;
    int64_t begin_ns = 0, end_ns = 0;
    if (!timestamp(&track, position, &begin_ns) ||
        !timestamp(&track, position + frames, &end_ns)) {
      *detail = "MP4 audio timestamp exceeds the playback clock range.";
      goto done;
    }
    bool skip = i > layout.lead && !last && end_ns <= skip_end &&
                !(keep_prefix && i - layout.lead <= AAC_PCM_SEEK_PREFIX_UNITS);
    bool conceal = false;
    if (aac) {
      // The edit selects samples of the original media, including the
      // noise sequence and synthesis state of packets outside that edit.
      // Walk a second cursor only for a mixed edit list. Rewinds replay
      // from packet zero, without expanding repeated edits in memory.
      if (edited && !frames) continue;
      if (edited && (!media || next_media > sample.media_ordinal)) {
        if (media) {
          status = open_decoder(&track, config, &decoder);
          if (status.repr) {
            *detail = status.repr;
            goto done;
          }
          mp4_cursor_free(media);
        }
        media = mp4_index_media_cursor(index, number);
        if (!media) {
          *detail = "Could not initialize the MP4 audio cursor.";
          goto done;
        }
        next_media = 0;
      }
      uint64_t replay = i;
      if (unknown_noise) {
        enum lc_check step = lc_guard_step(&guard, &decoder, token, index, &track, config,
                                            packets, &layout, i, &window, packet,
                                            keep_going, context);
        MS_TRACE(AUDIO_MP4_LC_GUARD, i, step, guard.next, guard.history);
        if (step == LC_STOPPED) {
          result = AUDIO_DECODE_STOPPED;
          goto done;
        }
        if (step == LC_REPLAY) {
          lc_guard_close(&guard);
          status = open_decoder(&track, config, &decoder);
          if (status.repr) {
            *detail = status.repr;
            goto done;
          }
          replay = overlap_end = 0;
          prefix.count = 0;
        }
        if (step != LC_INDEPENDENT) {
          decoder.token = token;
          unknown_noise = false;
        }
      }
      if (guard.depth && i >= guard.next) lc_guard_close(&guard);
      do {
        mp4_sample raw = sample;
        if (media) {
          if (keep_going && !keep_going(context)) {
            result = AUDIO_DECODE_STOPPED;
            goto done;
          }
          if (mp4_cursor_next(media, &raw) != 1 || raw.size > track.max_packet) {
            *detail = "Malformed MP4 audio sample table.";
            goto done;
          }
          ++next_media;
        } else if (replay < i) {
          if (keep_going && !keep_going(context)) {
            result = AUDIO_DECODE_STOPPED;
            goto done;
          }
          raw = audio_packet_sample(packets, replay);
        }
        ++replay;
        if (!raw.size) continue;
        uint32_t after;
        if ((skip || replay <= i) && !edited && !in_gap && decoder.units && decoder.token &&
            aac_history_step(decoder.token, raw.media_ordinal, true, &after)) {
          defer_lc(&prefix, &decoder, raw, after);
          continue;
        }
        for (unsigned j = 0; j < prefix.count; ++j) {
          const mp4_sample* held = &prefix.samples[j];
          uint8_t* bytes = read_audio_packet(index, packets, layout.last, held, &window, packet);
          if (!bytes) {
            *detail = "Could not read an MP4 AAC packet.";
            goto done;
          }
          decoder.key = held->media_ordinal;
          decoder.scan = true;
          status = aac_pcm_decode(&decoder, format, bytes, held->size);
          if (status.repr) {
            *detail = aac_pcm_unsupported(status) ? aac_pcm_unsupported_detail : status.repr;
            goto done;
          }
        }
        prefix.count = 0;
        uint8_t* bytes = guard.depth ? guard.bytes + i % guard.depth * guard.stride
                                     : read_audio_packet(index, packets, layout.last, &raw, &window, packet);
        if (!bytes) {
          *detail = "Could not read an MP4 AAC packet.";
          goto done;
        }
        // ISO/IEC 14496-3, subpart 4: a raw_data_block terminates with
        // ID_END (111). A complete nonempty all-zero sample cannot be
        // coded silence. Preserve its indexed time as a declared gap.
        // Never reinterpret a short read, parse error or configuration
        // change as a missing packet. No forward search or gap-sized buffer.
        if (recover && decoder.units && raw.description == 1 && !raw.discard &&
            raw.duration == frame_samples && mp4_zero_sample(bytes, raw.size)) {
          InterlockedCompareExchange(&mp4_missing_state, generation | 1L, generation);
          in_gap = true;
          conceal = replay > i;
          continue;
        }
        if (in_gap) {
          // Neither overlap nor perceptual-noise history can be recovered
          // from absent bits. Throw away pending seek blocks and the
          // history token. Synthesize the next intact block from fresh
          // state, but mute its one-frame overlap (14496-3, 4.6.11).
          aac_pcm_close(&decoder);
          status = open_decoder(&track, config, &decoder);
          if (status.repr) {
            *detail = status.repr;
            goto done;
          }
          in_gap = false;
          conceal = replay > i;
          unknown_noise = false;
          overlap_end = 0;
          resume = 0;
        }
        decoder.key = raw.media_ordinal;
        // While the scout is active, synthesize the two overlap units
        // directly. A pending block would save the as-yet unknown state
        // and undo a correction made just before it was drained.
        decoder.scan = scan && decoder.units && !guard.depth &&
                       (skip || !frames || raw.media_ordinal < sample.media_ordinal);
        uint32_t before = unknown_noise ? wuffs_aac__decoder__pns_state(decoder.decoder) : 0;
        status = aac_pcm_decode(&decoder, format, bytes, raw.size);
        // An LC packet without noise bands is independent of every older
        // PNS draw. The full-period 32-bit generator cannot wrap within
        // one block (at most 64 * 1024 draws). If a draw is needed, or
        // either overlap packet omits a channel, rebuild from the original
        // sequence *before* presenting this packet. Preserve the running
        // resampler and the origin callback, even on a late first draw.
        if ((unknown_noise && (status.repr || before != wuffs_aac__decoder__pns_state(decoder.decoder))) ||
            (i < overlap_end && !wuffs_aac__decoder__all_channels_present(decoder.decoder))) {
          if (probe) {
            result = AUDIO_DECODE_STOPPED;
            goto done;
          }
          lc_guard_close(&guard);
          status = open_decoder(&track, config, &decoder);
          if (status.repr) {
            *detail = status.repr;
            goto done;
          }
          decoder.token = token;
          unknown_noise = false;
          replay = overlap_end = 0;
          prefix.count = 0;
          continue;
        }
        if (status.repr) {
          *detail = aac_pcm_unsupported(status) ? aac_pcm_unsupported_detail : status.repr;
          goto done;
        }
      } while (replay <= i || (media && next_media <= sample.media_ordinal));
    }
    if (track.ac3) {
      // Even a packet outside the presented range can consume dither.
      // Follow the same Wuffs state as uninterrupted decoding.
      // Avoid reading across a possible checkpoint jump. After it,
      // batch only to the end of the seek's preroll before streaming.
      uint64_t last_read = i == layout.lead && resume > i ? i : layout.last;
      uint64_t preroll_units = AAC_PCM_SEEK_PREROLL_SAMPLES / frame_samples + 2;
      if (i > layout.lead && i <= resume && layout.last - resume >= preroll_units)
        last_read = resume + preroll_units;
      uint8_t* bytes = read_audio_packet(index, packets, last_read, &sample, &window, packet);
      if (!bytes) {
        *detail = "Could not read an MP4 audio packet.";
        goto done;
      }
      *detail = ac3_pcm_packet(&ac3, bytes, sample.size, skip);
      if (!*detail && ac3.samples != frame_samples)
        *detail = "An AC-3 sample's length departs from the first sample's.";
      if (*detail) goto done;
      if (ac3_history && !last && i >= layout.lead) {
        struct audio_seek_point point = {i + 1, i + 1, presented, 0, end_ns};
        audio_seek_save(ac3_history, point, ac3.decoder);
      }
    }
    if (skip) {
      // Abandon the resampled run so far. Its pending output precedes the
      // seek, so it would only be trimmed.
      resampled.active = false;
      skipped = true;
      continue;
    }
    if (skipped) {
      // The AAC decoder has retained its generator and final two blocks.
      skipped = false;
      status = track.truehd ? wuffs_base__make_status(open_truehd(&truehd, &track))
                            : wuffs_base__make_status(NULL);
      if (status.repr) {
        *detail = status.repr;
        goto done;
      }
      // A restarted TrueHD decoder drops units until its next major sync.
      // AC-3 has already decoded every skipped packet. A grouped packet
      // can span the whole preroll and must be presented immediately.
      warmup = track.truehd ? TRUEHD_WARM_UNITS : aac ? AAC_PCM_SEEK_WARMUP_UNITS : 0;
      resampled.restarted = true;
    }
    if (track.truehd) {
      uint64_t last_read = i == layout.lead && resume > i ? i : layout.last;
      uint8_t* bytes = read_audio_packet(index, packets, last_read, &sample, &window, packet);
      if (!bytes) {
        *detail = "Could not read an MP4 audio packet.";
        goto done;
      }
      *detail = truehd_pcm_decode_sample(&truehd, bytes, sample.size);
      if (*detail) goto done;
    }
    // A warm-up unit is presented only when it is the last one. It then
    // precedes the seek by more than the preroll, and only carries timing.
    // The last warm-up unit already decodes exactly, so a resampled run
    // takes it as history for the first presented unit's output frames.
    bool present = frames > 0;
    bool history = false;
    const bool warming = warmup > 0;
    if (warmup) {
      --warmup;
      history = present && !warmup && aac_pcm_resampling(&resampled);
      present = present && last;
    }
    if (conceal && present) memset(decoder.words, 0, decoder.words_size);
    if (track.truehd && truehd.samples != frame_samples && (present || history)) {
      if (!warming || truehd.samples > frame_samples) {
        *detail = "A TrueHD sample's length departs from the first sample's.";
        goto done;
      }
      // A warm-up sample only carries timing (the last one, after a seek
      // past it) or resampler history. Units the restarted decoder drops
      // until its next major sync give silence.
      *detail = truehd_pcm_reserve(&truehd, frame_samples - truehd.samples);
      if (*detail) goto done;
      memset(truehd.pcm + (size_t)truehd.samples * track.format.channels, 0,
             (size_t)(frame_samples - truehd.samples) * track.format.channels *
                 sizeof *truehd.pcm);
      truehd.samples = frame_samples;
    }
    for (uint32_t sent = 0; (present || history) && sent < frames;) {
      uint32_t n = frames - sent < AAC_PCM_CHUNK ? frames - sent : AAC_PCM_CHUNK;
      int64_t at = begin_ns;
      if (sent && !timestamp(&track, position + sent, &at)) {
        *detail = "MP4 audio timestamp exceeds the playback clock range.";
        goto done;
      }
      enum audio_decode_result step =
          track.truehd
              ? aac_pcm_present_s16(&resampled,
                                    truehd.pcm + (size_t)(start + sent) * track.format.channels,
                                    n, position + sent, at, emit, context, detail)
              : aac_pcm_present(&resampled, track.ac3 ? ac3.words : decoder.words, start + sent,
                                n, position + sent, at, emit, context, detail);
      if (step != AUDIO_DECODE_COMPLETE) {
        result = step;
        goto done;
      }
      sent += n;
    }
  }
  {
    enum audio_decode_result step = aac_pcm_finish(&resampled, emit, context, detail);
    if (step != AUDIO_DECODE_COMPLETE) {
      result = step;
      goto done;
    }
  }
  result = AUDIO_DECODE_COMPLETE;

done:
  MS_TRACE(AUDIO_MP4_END, id, number, result, edited);
  lc_guard_close(&guard);
  free(own_packets);
  free(packet);
  free(silence);
  aac_pcm_output_close(&resampled);
  aac_pcm_close(&decoder);
  ac3_pcm_close(&ac3);
  truehd_pcm_close(&truehd);
  mp4_cursor_free(media);
  mp4_cursor_free(cursor);
  mp4_index_free(index);
  return result;
}

enum audio_decode_result mp4_play_native_audio(
    FILE* source, audio_emit_pcm emit, audio_continue keep_going, void* context,
    const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) {
    *detail = "No MP4 audio sink.";
    return AUDIO_DECODE_ERROR;
  }
  return run_audio(source, 0, INT64_MIN, emit, keep_going, context, NULL, NULL, detail, false);
}

enum audio_decode_result mp4_play_native_audio_from(
    FILE* source, int64_t start_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  return mp4_play_native_track_from(source, 0, start_ns, emit, keep_going, context, detail);
}

enum audio_decode_result mp4_play_native_track_from(
    FILE* source, uint64_t id, int64_t start_ns, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  if (!detail) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  if (!emit) {
    *detail = "No MP4 audio sink.";
    return AUDIO_DECODE_ERROR;
  }
  return run_audio(source, id, start_ns, emit, keep_going, context, NULL, NULL, detail, false);
}

#ifdef WUFFS_VIEWER_WAVE
enum audio_decode_result mp4_wave_probe(
    FILE* source, uint64_t id, int64_t target, audio_emit_pcm emit, audio_continue keep_going,
    void* context, const char** detail) {
  if (!emit || !detail || !keep_going || target == INT64_MIN) return AUDIO_DECODE_ERROR;
  *detail = NULL;
  return run_audio(source, id, target, emit, keep_going, context, NULL, NULL, detail, true);
}
#endif

bool mp4_scan_native_audio(FILE* source, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  return mp4_scan_native_track(source, 0, keep_going, context, first, end);
}

bool mp4_scan_native_track(FILE* source, uint64_t id, audio_continue keep_going, void* context,
                           int64_t* first, int64_t* end) {
  const char* detail = NULL;
  int64_t a, b;
  if (!first || !end ||
      run_audio(source, id, INT64_MIN, NULL, keep_going, context, &a, &b, &detail, false) !=
          AUDIO_DECODE_COMPLETE) {
    return false;
  }
  *first = a;
  *end = b;
  return true;
}
