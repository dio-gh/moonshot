#ifndef MOONSHOT_MP4_INDEX_H
#define MOONSHOT_MP4_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct mp4_index mp4_index;
typedef struct mp4_cursor mp4_cursor;

// A complete, independently bounded sample read. Empty and short reads
// must be rejected at the I/O layer before attempting playback recovery.
bool mp4_zero_sample(uint8_t* src, size_t size);

// handler is MP4_TAG('v','i','d','e') or MP4_TAG('s','o','u','n') (an AVIF image
// sequence or still image is video, README.md), and codec is
// the sample-entry type. config_size is 0 for an entry whose decoder
// configuration the index does not read (see README.md). Such a track still
// has its samples indexed, so it never prevents reading the other tracks.
// For av01 the configuration is the av1C payload (AV1CodecConfigurationRecord)
// and for vp09 the complete vpcC payload, its version 1 FullBox header
// included. An empty av1C, which leaves the sequence header to the samples,
// gives a config_offset with a config_size of 0. The same distinction
// records an explicitly empty hev1 hvcC for players that handle in-band
// Annex B. Missing or malformed records have no offset. colour reports the first
// nclx or nclc colr box of a configured avc1, avc3, hvc1 or hev1 entry, or
// of a configured
// av01 or vp09 entry, as H.273 code points. nclc carries no range flag.
// media_duration is the mdhd duration in media ticks, or 0 when the box
// leaves it unknown (all ones).
//
// The gapless fields come from Apple's iTunSMPB tag, a "----" item of an
// ilst in a meta box of moov, directly or in its udta. As in FFmpeg's
// mov_read_custom, the tag belongs to the trak that precedes it most
// closely, whatever its handler, and a tag ahead of every trak is ignored.
// A tag inside a trak is not read: FFmpeg reads one before the track has
// its timescale, so it scales the tag's counts by the sample rate over
// 90,000. The tag's text holds hexadecimal fields, read as sscanf's
// "%*X %X %X %X" reads them into ints. gapless_priming is the first of
// those fields when it lies in (0, 16384), else 0. gapless_remainder is the
// second when it is positive, else 0, and gapless_samples the third, from
// the same tag. A later tag of the same trak replaces what it sets.
//
// The edit fields describe a single edit: edit_start is the media time of
// the first non-empty edit (-1 without an edit list), edit_duration its
// length in movie ticks, and edit_delay the summed length of the empty
// edits before it. edits_simple tells whether they describe the whole edit
// list at rate 1; mp4_index_edit lists every edit. In a fragmented movie a
// non-empty edit of zero length lasts to the end of the media, and
// edit_duration then reports that length.
//
// A video track whose edits are not simple is timed by its cursor instead,
// as FFmpeg's mov_fix_index times it, also in a movie with fragments, where
// FFmpeg keeps only the first media edit's start. Its edit_start is -1, its
// edit_duration and edit_delay 0, and edits_simple and mp4_index_edit still
// describe the edit list. So is a sound track whose edits are not simple,
// but as ISO 14496-12 8.6.6 presents them, which FFmpeg does only where
// every edit boundary falls between units (see mp4_index_cursor).
//
// fragmented is true when the movie has movie fragments (mvex), whose
// samples follow those of the sample table. media_duration is then 0 when
// the last movie fragment has a track fragment, as mdhd only times the
// sample table and FFmpeg trims no audio. codec is the entry type of the first
// sample description, and the configuration and colour come from the one
// the first chunk uses, as in FFmpeg; descriptions counts them all.
// roll_distance is the roll recovery distance shared by every sample of the
// sample table, such as -1 for AAC, else 0.
// display is the track header's transformation matrix {a, b, u, c, d, v,
// x, y, w} times the movie header's, as FFmpeg composes them: a picture
// point (p, q) is presented at (a p + c q + x, b p + d q + y), with 16.16
// values and 2.30 u, v and w (ISO/IEC 14496-12 6.2.2).
// The HDR boxes of a visual sample entry (avc1, avc3, hvc1, hev1, av01,
// vp09), payloads as coded, for the viewer's hdr package to read
// (hdr/metadata.wuffs): mdcv and clli (ISO/IEC 14496-12, as HEVC SEI
// payloads 137 and 144), and SmDm and CoLL (VP codec ISO binding) whose
// FullBox version is 0, each the first such box, as FFmpeg's mov_read_mdcv,
// mov_read_clli, mov_read_smdm and mov_read_coll keep the first.
typedef struct {
  bool has_mdcv, has_clli, has_smdm, has_coll;
  uint8_t mdcv[24], clli[4], smdm[28], coll[8];
} mp4_hdr_boxes;

typedef struct {
  uint32_t id, codec, timescale;
  char name[128], language[4];
  uint64_t config_offset;
  size_t config_size;
  int64_t edit_start;
  uint64_t edit_duration, edit_delay, media_duration;
  uint32_t handler;
  bool colour, full_range;
  uint16_t primaries, transfer, matrix;
  uint32_t gapless_priming, gapless_remainder;
  int32_t gapless_samples;
  uint32_t edit_count;
  bool edits_simple;
  bool fragmented;
  uint32_t descriptions;
  int32_t roll_distance;
  int32_t display[9];
  mp4_hdr_boxes hdr;
  // AVIF still image extents before rotation. Both zero if unspecified
  // or if this is a movie track, including an AVIF image sequence.
  uint32_t item_width, item_height;
  // VisualSampleEntry dimensions, optional pasp spacing and the object
  // type of an mp4v DecoderConfigDescriptor. Zero denotes absence. For
  // mp4v, config names the DecoderSpecificInfo payload, if present.
  uint32_t width, height, sar_num, sar_den;
  uint32_t object_type;
} mp4_track_info;

// The sound description of a PCM, Opus, MP3, FLAC, AMR-NB/WB or TrueHD entry,
// which the Wuffs sound_entry reader (sound.wuffs) parses as FFmpeg's
// mov_parse_stsd_audio does. format is one of MP4_SOUND_*, MP4_SOUND_NONE for
// other entries. channels, bits and rate are the entry's (for FLAC, AMR-NB/WB
// and TrueHD as written, unchecked). frame_bytes is FFmpeg's PCM
// sample_size: bits / 8 times the channels, and 0 for compressed formats.
// frame_samples is a QuickTime version 1 or 2 description's samples per
// packet, else 0, and block_bytes its bytes per frame (as FFmpeg reads them:
// 64 samples in 34 bytes a channel for most IMA ADPCM, sound.wuffs). The configuration (config_offset and config_size in
// mp4_track_info and mp4_description) of an Opus, FLAC ('fLaC'), AMR-NB/WB
// ('samr'/'sawb') or TrueHD ('mlpa') entry is the whole payload of its dOps, dfLa,
// damr or dmlp box, after the box header: dfLa's starts with its version and
// flags. Without that box the entry's format is MP4_SOUND_NONE.
enum {
  MP4_SOUND_NONE, MP4_SOUND_PCM_U8, MP4_SOUND_PCM_S8, MP4_SOUND_PCM_S16LE,
  MP4_SOUND_PCM_S16BE, MP4_SOUND_PCM_S24LE, MP4_SOUND_PCM_S24BE, MP4_SOUND_PCM_S32LE,
  MP4_SOUND_PCM_S32BE, MP4_SOUND_OPUS, MP4_SOUND_MP3,
  MP4_SOUND_FLAC = 12, MP4_SOUND_AMR_NB, MP4_SOUND_TRUEHD,
  // fl32, fl64, lpcm and fpcm floating point.
  MP4_SOUND_PCM_F32LE = 15, MP4_SOUND_PCM_F32BE, MP4_SOUND_PCM_F64LE, MP4_SOUND_PCM_F64BE,
  // G.711, unsigned lpcm and 64-bit integer lpcm.
  MP4_SOUND_ULAW = 19, MP4_SOUND_ALAW, MP4_SOUND_PCM_U16LE, MP4_SOUND_PCM_U16BE,
  MP4_SOUND_PCM_U24LE, MP4_SOUND_PCM_U24BE, MP4_SOUND_PCM_U32LE, MP4_SOUND_PCM_U32BE,
  MP4_SOUND_PCM_S64LE, MP4_SOUND_PCM_S64BE,
  // Microsoft ADPCM ("ms" 0x0002), IMA ADPCM ("ms" 0x0011) and QuickTime IMA
  // ADPCM ('ima4').
  MP4_SOUND_ADPCM_MS = 29, MP4_SOUND_ADPCM_IMA_WAV, MP4_SOUND_ADPCM_IMA_QT,
  // Apple Lossless ('alac'), whose configuration is its alac box payload.
  MP4_SOUND_ALAC = 33, MP4_SOUND_AMR_WB,
};
typedef struct {
  uint32_t format;
  uint32_t channels, bits, rate, frame_bytes, frame_samples, block_bytes;
  uint32_t amr_frames_per_sample;  // 1..15 in damr, else 0.
} mp4_sound;

// In ADPCM chunk mode the sample table counts ticks. Both the edited
// cursor and the plain playback path need the same packet boundaries.
bool mp4_adpcm_cut(const mp4_sound* sound, uint64_t sample_size, uint64_t left,
                   uint64_t* samples, uint64_t* bytes);

// description is the one-based sample description index. discard marks a
// sample that FFmpeg decodes but does not present: a fragment sample whose
// decode time does not pass the last one before its track run. size may be
// 0 in a sample table, as FFmpeg indexes an empty packet, which its decoders
// skip.
typedef struct {
  uint64_t offset;
  uint32_t size, ordinal;
  int64_t dts, pts;
  uint32_t duration;
  uint32_t description;
  // Before edit-list repetition or cuts, in mp4_index_media_cursor.
  // Applies to packet tracks, not coalesced PCM and ADPCM chunks.
  uint32_t media_ordinal;
  bool sync;
  bool discard;
  // The zero-based chunk of a sample table sample, or UINT32_MAX for a
  // fragment run's sample.
  uint32_t chunk;
  // For a sound track timed by its edits: the media ticks of the start and
  // end of the unit that lie outside its edit, which are not presented.
  uint32_t trim_start, trim_end;
  // For a PCM track timed by its edits whose samples all last one tick in a
  // sample table, as FFmpeg reads such a track: the unit is a whole chunk,
  // of duration samples from offset, and size is their summed size. In
  // ADPCM chunk mode it is one compressed packet of that chunk instead.
  bool chunk_unit;
  // An edited QuickTime IMA track restarting at the first media packet.
  bool adpcm_restart;
} mp4_sample;

// One entry of a track's edit list. media_time is -1 for an empty edit.
// duration is in movie ticks. rate is the 16.16 media rate: 0x10000, 0 for
// a dwell, which holds the sample at media_time, or any other value, which
// FFmpeg plays as 1.
typedef struct {
  int64_t media_time;
  uint64_t duration;
  uint32_t rate;
} mp4_edit;

// A sample description. config_size is 0 when the index does not read its
// configuration.
typedef struct {
  uint32_t codec;
  uint64_t config_offset;
  size_t config_size;
} mp4_description;

// Big-endian fourcc. The supported entries are listed in README.md.
#define MP4_TAG(a,b,c,d) ((uint32_t)(a)<<24 | (uint32_t)(b)<<16 | (uint32_t)(c)<<8 | (uint32_t)(d))

// Open a seekable file and retain its bounded movie metadata. The index borrows
// the FILE*, which the caller must keep open until the index is freed.
// Calls sharing a FILE* require external synchronization.
mp4_index* mp4_index_open(FILE* f);
// Like mp4_index_open. If refusal is supplied, set *refusal to a static
// diagnostic for an unsupported data reference or QuickTime reference
// movie, otherwise NULL. Moonshot never follows such references.
mp4_index* mp4_index_open_checked(FILE* f, const char** refusal);
// The callback is borrowed only while opening. False cancels the metadata
// walk and sets *stopped if supplied, with no partially usable index.
mp4_index* mp4_index_open_live(FILE* f, const char** refusal, bool (*live)(void*), void* context,
                               bool* stopped);
void mp4_index_free(mp4_index* index);
uint32_t mp4_index_timescale(const mp4_index* index);
// The payload of the unique top-level ftyp, for brand-dependent transports.
bool mp4_index_file_type(const mp4_index* index, uint64_t* offset, uint64_t* size);
size_t mp4_index_track_count(const mp4_index* index);
bool mp4_index_track(const mp4_index* index, size_t track, mp4_track_info* info);
// The sound description of a track's primary sample description.
bool mp4_index_sound(const mp4_index* index, size_t track, mp4_sound* sound);
// Chapter points in movie presentation time. The name is a counted UTF-8
// or BOM-prefixed UTF-16 string. Larger names fall back to unnamed marks.
struct mp4_chapter_mark {
  uint64_t time_ns;
  size_t name_length;
  uint8_t name[384];
};
// Optional, for an already opened index. Reuses its bounded metadata and
// local sample reader. As with mp4_index_read, this can move the input
// cursor. Absent or unsupported metadata leaves the A/V index intact.
size_t mp4_index_chapters(mp4_index* index, struct mp4_chapter_mark* marks, size_t capacity,
                          bool (*live)(void*), void* context);
// Edit list entry i of a track, i below edit_count.
bool mp4_index_edit(const mp4_index* index, size_t track, size_t i, mp4_edit* edit);
// Sample description number (one-based) of a track.
bool mp4_index_description(const mp4_index* index, size_t track, uint32_t number,
                           mp4_description* description);

#if defined(MP4_INDEX_AV2)
// For a verified direct pasp only. Spacing was parsed by Wuffs at
// index construction and belongs to the indicated description.
bool mp4_index_av2_spacing(const mp4_index* index, size_t track, uint32_t number,
                           uint32_t* horizontal, uint32_t* vertical);

// Draft AV2 transport only. Visit direct visual sample entry children.
// The payloads borrow immutable storage until mp4_index_free. A false
// return from visit stops the walk and rejects this entry.
bool mp4_index_av2_boxes(const mp4_index* index, size_t track, uint32_t number,
                         bool (*visit)(void*, uint32_t, const uint8_t*, size_t), void* context);
#endif

// Cursor lifetime must end before its index is freed. Each cursor advances
// independently in track-local decode order: the sample table's samples,
// then those of the track's fragment runs in file order. Like FFmpeg, it
// skips the samples of a sample description of another entry type than the
// first. ordinal counts the samples returned. Return 1 for a sample, 0 for
// end of track, or -1 for a malformed index table.
//
// For a track timed by its edits (see mp4_track_info), the cursor returns
// each edit's samples in turn, from the keyframe before the edit, so a
// sample can come more than once. Their times are those of FFmpeg's index:
// one after the other from each edit's place in the movie, with the first
// presented sample at the summed length of the leading empty edits, in media
// ticks. Samples presented outside their edit are marked discard.
//
// A sound track's units instead present the media [media_time, media_time
// + duration) of each edit exactly at the edit's place: dts and pts are the
// presentation time of a unit's first presented tick, from the start of
// the leading empty edits, and trim_start and trim_end its ticks outside
// the edit. The units of the second before each edit come first, marked
// discard, to be decoded and not presented. QuickTime IMA instead keeps
// decoding through forward cuts and restarts from the first packet on a
// backward cut to reproduce its predictor. An empty edit or a dwell after
// the first media edit leaves a gap in the times, which presents silence.
mp4_cursor* mp4_index_cursor(const mp4_index* index, size_t track);
// For PCM playback only. On a regular fixed-width, one-tick PCM track
// this returns one chunk_unit per chunk. Otherwise identical to
// mp4_index_cursor. Callers must also handle individual samples.
mp4_cursor* mp4_index_pcm_cursor(const mp4_index* index, size_t track);
// Original packet sequence for decoders whose history can outlive an edit.
mp4_cursor* mp4_index_media_cursor(const mp4_index* index, size_t track);
void mp4_cursor_free(mp4_cursor* cursor);
int mp4_cursor_next(mp4_cursor* cursor, mp4_sample* sample);
// Visit the remaining samples without advancing cursor. The caller keeps
// the cursor and its index alive throughout. Each sample is borrowed for
// one call. Return 0 at end, 1 if visit stopped, or -1 on a table error.
int mp4_cursor_visit_remaining(const mp4_cursor* cursor,
                               bool (*visit)(void*, const mp4_sample*), void* context);

// Read a sample/config span into a caller-owned buffer. The buffer must have
// at least size bytes. Bounds are checked against the indexed file size.
bool mp4_index_read(const mp4_index* index, uint64_t offset, void* dst, size_t size);

// The colour fields of a vpcC record of size bytes, read by index.wuffs:
// false, leaving the outputs alone, unless it is a valid version 1 record.
bool mp4_vpcc_colour(const uint8_t* record, size_t size, uint16_t* primaries,
                     uint16_t* transfer, uint16_t* matrix, bool* full_range);

// Whether the first count bytes of a file (count >= 16, or >= 24 for a
// 64-bit size) start with an ftyp box of at least 8 payload bytes, read by
// the Wuffs box header reader (decoder.wuffs). Also recognize QuickTime
// moov/mvhd, mdat, wide followed by mdat, and moov/rmra for an explicit
// reference movie refusal. The index checks the complete box extents.
bool mp4_file_type_prefix(const uint8_t* bytes, size_t count);

// The OpusHead that a dOps payload describes, written to head (capacity of
// at least 276 bytes) by the Wuffs entry field reader; returns its size, or
// 0 for a dOps that is not version 0 or is short.
size_t mp4_opus_head_from_dops(const uint8_t* dops, size_t size, uint8_t* head, size_t capacity);

#endif
