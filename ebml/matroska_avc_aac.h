#ifndef MOONSHOT_MATROSKA_AVC_AAC_H
#define MOONSHOT_MATROSKA_AVC_AAC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "../hdr/hdr_container.h"

enum matroska_avc_aac_codec {
  MATROSKA_AVC,
  MATROSKA_AAC,
  MATROSKA_HEVC,
  MATROSKA_FLAC,
  // A_PCM/INT/LIT, A_PCM/INT/BIG, A_PCM/FLOAT/IEEE and A_MS/ACM (a
  // WAVEFORMATEX in CodecPrivate, which may name PCM), mapped only with the
  // map_pcm option.
  MATROSKA_PCM,
  // A_MPEG/L3, mapped only with the map_mp3 option.
  MATROSKA_MP3,
  // A_AC3 (and its A_AC3/BSID9 and A_AC3/BSID10 variants) or A_EAC3, mapped
  // only with the map_ac3 option.
  MATROSKA_AC3,
  // Survey only: a codec this scanner does not map.
  MATROSKA_UNMAPPED,
  // With matroska_scan_options.subtitles only: a TrackType 17 track whose
  // CodecID (kept in codec_id) is S_TEXT/UTF8, S_TEXT/ASS, S_ASS,
  // S_TEXT/SSA, S_SSA, S_TEXT/WEBVTT or S_HDMV/PGS.
  MATROSKA_SUBTITLE,
  // A_TRUEHD or A_MLP (codec_id tells which), mapped only with the
  // map_truehd option.
  MATROSKA_TRUEHD,
  // A_VORBIS, mapped only with the map_vorbis option. CodecPrivate holds the
  // three Vorbis headers, Xiph-laced.
  MATROSKA_VORBIS,
  // With map_classic only. See matroska_classic.h for the CodecIDs.
  MATROSKA_CLASSIC,
};

// A track's frame-scope ContentEncoding (RFC 9559 section 5.1.4.1.31), as
// matroska_content.h undoes it.
enum matroska_compression {
  MATROSKA_COMPRESSION_NONE,
  MATROSKA_COMPRESSION_HEADER_STRIP,  // ContentCompAlgo 3.
  MATROSKA_COMPRESSION_ZLIB,          // ContentCompAlgo 0.
  MATROSKA_COMPRESSION_BZLIB,         // ContentCompAlgo 1.
  MATROSKA_COMPRESSION_LZO1X,         // ContentCompAlgo 2.
  // Several ContentEncodings, in matroska_codec_track.encodings.
  MATROSKA_COMPRESSION_COMBINED,
};

enum {
  MATROSKA_MAX_ENCODINGS = 4,
  // FFmpeg's matroska_decode_buffer limit: it decodes no stored frame or
  // CodecPrivate of this many bytes or more. It bounds the ContentCompSettings
  // of a track in all and a decoded CodecPrivate here.
  MATROSKA_MAX_CONTENT = 10000000,
};

struct matroska_codec_track {
  uint64_t number;
  enum matroska_avc_aac_codec codec;
  uint64_t private_offset;
  uint64_t private_size;
  // The CodecPrivate as its ContentEncodings of ContentEncodingScope 2 leave
  // it, decoded, private_size bytes (private_offset is then zero); or NULL:
  // read private_size bytes at private_offset. As in FFmpeg, a CodecPrivate
  // that does not decode is empty. Heap data, as header_strip.
  uint8_t* private_data;
  uint64_t codec_delay_ns;
  // Audio-side fields. An A_AAC track may lack CodecPrivate when its
  // legacy codec ID implies the configuration (A_AAC/MPEG4/LC and so on).
  uint64_t seek_preroll_ns;
  uint64_t type;  // TrackType: 1 video, 2 audio.
  // Audio\Channels and SamplingFrequency with their RFC 9559 defaults of 1
  // and 8000 Hz. OutputSamplingFrequency defaults to SamplingFrequency.
  uint64_t channels;
  double sampling_frequency;
  double output_sampling_frequency;
  uint64_t bit_depth;  // Zero when absent.
  // The CodecID up to its first NUL, or empty when longer than 31 bytes.
  char codec_id[32];
  bool enabled;
  bool flag_default;
  // Survey only: the codec is mapped and its packaging is supported, so a
  // scan with only_track set to this number delivers its packets.
  bool supported;
  bool expanded_time;  // TrackTimestampScale greater than one.
  // DefaultDuration in nanoseconds, zero when absent.
  uint64_t default_duration_ns;
  // Header stripping (ContentCompAlgo 3), with allow_header_stripping only:
  // these bytes precede every frame. Packets give the stored bytes alone.
  // With several encodings, the settings of each header stripping in
  // decoding order, strip_sizes[i] bytes for encodings[i]. Heap data: the
  // scan frees its own tracks' at its end, so a caller that keeps a track
  // past the scan copies it with matroska_codec_track_copy and frees the
  // copy with matroska_codec_track_free.
  uint8_t* header_strip;
  size_t header_strip_size;
  // Read for every track: Name (UTF-8, truncated to 127 bytes), Language
  // (default "eng") and LanguageBCP47 (empty when absent), FlagForced.
  char name[128];
  char language[16];
  char language_bcp47[36];
  bool flag_forced;
  // RFC 9559 5.1.4.1.7 through 5.1.4.1.11, bit 0 to 4, respectively:
  // hearing impaired, visual impaired, text descriptions, original, commentary.
  uint8_t role_flags;
  bool truncated_identity;  // A name or language did not fit the fields above.
  bool rescaled_time;  // Block deltas are in non-unit TrackTimestampScale ticks.
  // How packets are stored: header stripping, zlib, bzlib, LZO1X or several
  // of them (all but header stripping with allow_zlib only), or none.
  // Packets give the stored bytes; matroska_content.h decodes.
  enum matroska_compression compression;
  // Video\Colour: the H.273 code points with their RFC 9559 defaults
  // (MatrixCoefficients 2, Range 0, TransferCharacteristics 2, Primaries 2)
  // and the HDR description as coded.
  uint64_t colour_matrix, colour_range, colour_transfer, colour_primaries;
  struct hdr_container hdr;
  // The frame-scope ContentEncodings to undo, in decoding order: the highest
  // ContentEncodingOrder first (RFC 9559 section 5.1.4.1.31.1).
  enum matroska_compression encodings[MATROSKA_MAX_ENCODINGS];
  size_t strip_sizes[MATROSKA_MAX_ENCODINGS];
  uint8_t encoding_count;
  // Why the track's ContentEncodings cannot be undone (encryption, an
  // unknown algorithm, ...), or NULL. The scan fails with it when such a
  // track is selected; a survey reports the track unsupported.
  const char* unsupported_encoding;
  // Video geometry when map_classic is enabled. Zero if absent, DisplayUnit
  // defaults to pixels (0).
  uint64_t pixel_width, pixel_height, display_width, display_height, display_unit;
};

// A copy of a track with its own heap data (header_strip, private_data).
// Returns false, with *to empty, when memory runs out.
bool matroska_codec_track_copy(struct matroska_codec_track* to,
                               const struct matroska_codec_track* from);
// Frees the heap data of a copy, or of nothing (a zeroed track).
void matroska_codec_track_free(struct matroska_codec_track* track);

struct matroska_codec_packet {
  uint64_t track;
  uint64_t offset;
  uint64_t size;
  // The Block's time as FFmpeg's matroska_parse_block gives it, in the
  // track's ticks times the tick, but negative before zero, and with an
  // audio track's CodecDelay exact in nanoseconds (block_pts).
  int64_t pts_ns;
  // A BlockGroup's DiscardPadding, in nanoseconds, reported on each frame
  // of its Block. Positive padding ends the Block and negative padding
  // starts it (RFC 9559 section 5.1.3.5.7), so the value can span several
  // laced frames. lace_index and lace_count locate the frame.
  int64_t discard_padding_ns;
  bool has_pts;
  bool random_access;
  // The frame's position in its Block's lace and the Block's frame count.
  uint32_t lace_index;
  uint32_t lace_count;
  uint64_t cluster_offset;
  uint64_t block_offset;
  // With matroska_scan_options.read_payloads, the size bytes at offset,
  // borrowed for the callback. Otherwise NULL.
  const uint8_t* data;
  // A BlockGroup's BlockDuration in nanoseconds (the track's ticks, of
  // TimestampScale x TrackTimestampScale, as FFmpeg times them), or -1 when
  // absent.
  int64_t duration_ns;
};

typedef bool (*matroska_track_callback)(void*, const struct matroska_codec_track*);
typedef bool (*matroska_packet_callback)(void*, const struct matroska_codec_packet*);

struct matroska_cue {
  uint64_t track;
  uint64_t time_ns;
  uint64_t cluster_offset;
  uint64_t duration_ns;  // Optional Segment-clock hint. Verify against BlockDuration.
};

typedef bool (*matroska_cue_callback)(void*, const struct matroska_cue*);

// An AttachedFile. FileData is the region [data_offset, data_offset + size)
// of the source file; the strings are truncated and NUL-terminated.
struct matroska_attachment {
  char name[256];
  char mime[64];
  uint64_t data_offset;
  uint64_t data_size;
  bool font;  // font/*, a known TrueType/OpenType MIME type, or .ttf/.otf/.ttc
};

typedef bool (*matroska_attachment_callback)(void*, const struct matroska_attachment*);

// Owner of a bounded Chapters payload and the primary SegmentUUID. The
// empty payload pointer and zero UUID mean absent. Free bytes after use.
struct matroska_chapter_data {
  uint8_t uuid[16];
  uint8_t* bytes;
  size_t size;
};

// Before playback, read Chapters without mapping any tracks or blocks.
// Scan all Segment child headers and skip Cluster payloads, independently
// of possibly incomplete SeekHead entries. Requires a seekable file at byte
// zero. A successful result owns bytes as above.
bool matroska_probe_chapters(FILE* input, struct matroska_chapter_data* result,
                             bool (*live)(void*), void* context);

// For authorized local sibling handles only. Pass an unbuffered file at
// byte zero. Identity-only mode stops after Info and never loads Chapters.
// The read cap is debited even on failure. Never accept a partial result.
bool matroska_probe_limited(FILE* input, struct matroska_chapter_data* result,
                            bool (*live)(void*), void* context,
                            size_t* read_budget, bool identity_only);

struct matroska_scan_options {
  size_t chunk_size;
  // Absolute Cluster element offset from a previous scan of the same file.
  // Zero starts at the first Cluster. Seeking starts at the Cluster boundary,
  // which may precede the selected random-access packet.
  uint64_t start_cluster_offset;
  // Zero scans through the end. Otherwise stop after delivering this many packets.
  uint64_t max_packets;
  bool metadata_only;
  // Optional. Reports early Cues or those named in the early SeekHead.
  matroska_cue_callback on_cue;
  // Report cues of every declared track, not only of mapped tracks.
  bool any_track_cues;
  // Nonzero maps only this TrackNumber. Other tracks are skipped like
  // unmapped ones, whatever their codec or packaging, and this one even
  // when disabled: the caller has selected it.
  uint64_t only_track;
  // Map disabled tracks too (FlagEnabled 0), as FFmpeg, which ignores the
  // flag, does. The caller selects by matroska_codec_track.enabled: the
  // players take a disabled track only when no enabled one of its type
  // exists. A survey reports every track with its flag, and its supported
  // flag then ignores FlagEnabled. Otherwise a disabled track stays
  // unmapped.
  bool map_disabled;
  // With metadata_only, report every TrackEntry, mapped or not, and set
  // its supported flag instead of failing on unsupported packaging.
  bool survey;
  // Map integer PCM tracks (MATROSKA_PCM). Without it they stay unmapped.
  bool map_pcm;
  // Map MP3 tracks (MATROSKA_MP3). Without it they stay unmapped.
  bool map_mp3;
  // Map AC-3 and E-AC-3 tracks (MATROSKA_AC3). Without it they stay unmapped.
  bool map_ac3;
  // Map TrueHD and MLP tracks (MATROSKA_TRUEHD). Without it they stay unmapped.
  bool map_truehd;
  // Map Vorbis tracks (MATROSKA_VORBIS), also in WebM files. Without it they
  // stay unmapped.
  bool map_vorbis;
  // Nonzero: only codecs whose bit (1 << enum matroska_avc_aac_codec) is set
  // are selected, with the same effect on the other tracks.
  uint32_t codec_mask;
  // Read each selected packet through the scanner's sequential input and
  // lend it to on_packet, so no second file handle or seek is needed.
  bool read_payloads;
  // Sequential background audio survey. Permit larger reads after
  // observing the density and throughput of the first video Blocks.
  bool bulk_survey;
  // Accept ContentEncodings that strip a header of up to 255 bytes from
  // every frame, and report them in the track. Other encodings stay
  // unsupported unless allow_zlib.
  bool allow_header_stripping;
  // Map subtitle tracks (TrackType 17) to MATROSKA_SUBTITLE. A subtitle track
  // whose packaging is unsupported (encryption, zlib without allow_zlib, ...) is reported with
  // supported false instead of failing the scan, and its blocks are skipped.
  // BlockAdditions are allowed on subtitle blocks (content ignored); a laced
  // or empty subtitle block is skipped alone.
  bool subtitles;
  // Use smaller reads after skipping large payloads, and seek across
  // skips larger than chunk_size. Compatible with read_payloads: selected
  // frames are still read in full.
  bool sparse_blocks;
  // Optional. Reports every AttachedFile of an Attachments element: before
  // the first Cluster, or, when the SeekHead names a later one, before the
  // first packet (otherwise when the scan reaches it).
  matroska_attachment_callback on_attachment;
  // Optional. The scan stops (and fails) once *cancel becomes nonzero; it is
  // checked before every element.
  const volatile long* cancel;
  // Likewise accept frame-scope ContentCompression that decompresses: zlib
  // (ContentCompAlgo 0), bzlib (1) and LZO1X (2), and several encodings in
  // ContentEncodingOrder. Such a frame may fail to decode, and the caller
  // drops it (matroska_frame_undecodable). Encryption, encodings of the
  // CodecPrivate and unknown algorithms stay unsupported.
  bool allow_zlib;
  // Damaged data: by default the scan recovers as FFmpeg's matroskadec does
  // (matroska_resync). It continues at the next Top-Level Element ID found
  // byte by byte after the last element accepted at its level, and treats
  // truncated input as the end. strict fails at the first damaged element.
  bool strict;
  // Viewer only. Accept an AVC track with no CodecPrivate provisionally.
  // The consumer must prove in-band Annex B parameter sets and an IDR.
  bool allow_inband_avc;
  // Optional. Counts the recoveries from damaged data.
  uint64_t* resyncs;
  // Optional. Info's Duration, in TimestampScale ticks, when the scan reads
  // one, and the TimestampScale in force (left unchanged when absent).
  double* info_duration;
  uint64_t* timestamp_scale;
  // Map every track whatever its codec, enabled or not, with codec
  // MATROSKA_UNMAPPED when unknown and lacing allowed: for container dumps.
  bool map_all;
  // Optional. Pass a zeroed result. The scanner transfers ownership on
  // success only. A metadata-only scan finds early Chapters and ones named
  // by a SeekHead. A full scan also finds unindexed late Chapters.
  struct matroska_chapter_data* chapters;
  // Optional per-generation cancellation at each element and refill, and
  // an optional refill cap shared across scans. Exhaustion or cancellation
  // aborts without resynchronizing. Normal playback has no read cap.
  size_t* read_budget;
  bool (*read_live)(void*);
  void* read_context;
  // Optional work cap for catalog probes. Called on every declaration,
  // even a disabled, malformed or unmapped one, before holding a copy.
  // Sizes include decoded CodecPrivate and header stripping where present.
  bool (*charge_track)(void* read_context, uint64_t type, uint64_t private_size,
                       size_t header_size);
  // Include classic video tracks and WebM. With only_track, read_payloads
  // and allow_zlib, also lend the selected track's unencoded CodecPrivate
  // in private_data for the duration of its callback.
  bool map_classic;
};

bool matroska_scan_with_options(FILE* input, const struct matroska_scan_options* options,
                                void* context, matroska_track_callback on_track,
                                matroska_packet_callback on_packet);

// Optional, synchronous consumers of the primary reader's otherwise skipped
// Blocks. Supply a fresh observer per scan. Returning false detaches that
// observer only. A complete index requires clean EOF. A streaming consumer
// may use each validated prefix packet and resume independently on failure.
// The caller checks source identity before and after the scan.
struct matroska_observer {
  FILE* source;
  uint64_t number;  // Selected AVC/HEVC TrackNumber. Ignored for subtitles.
  void* context;
  matroska_track_callback on_track;
  matroska_packet_callback on_packet;
  bool complete;
  // Synchronously offer already buffered bytes to a separate, verified
  // same-file directory reader. This cannot supply a position or a time.
  void* directory;
  void (*on_cluster_bytes)(void*, FILE*, uint64_t, const uint8_t*, size_t);
};

// The selected AAC or AC-3 extent reader can also report ordinary AVC/HEVC Block
// headers and lend subtitle packets. Neither consumer can stop audio.
// A foreground video restart can lend the text packets it encounters
// when subtitles->source is input. Such a partial scan never sets complete.
bool matroska_scan_with_observers(FILE* input, const struct matroska_scan_options* options,
    void* context, matroska_track_callback on_track, matroska_packet_callback on_packet,
    struct matroska_observer* video, struct matroska_observer* subtitles);

// Exact foreground audio replay. While *active is true, the reader may
// coalesce slow refills. Clear it on the scanning thread at the target.
// The flag must outlive the call. No background work or observer loans.
bool matroska_scan_preroll(FILE* input, const struct matroska_scan_options* options,
    void* context, matroska_track_callback on_track, matroska_packet_callback on_packet,
    const bool* active);

// The caller owns a binary FILE at byte zero. Callbacks receive source-file
// regions synchronously in file order and can abort by returning false.
// AVC and HEVC packets are in decode order. Their PTS can move backwards.
// Use an independent file handle to read regions during the scan.
bool matroska_scan(FILE* input, size_t chunk_size, void* context,
                   matroska_track_callback on_track,
                   matroska_packet_callback on_packet);

// Original entry point, retained for users of the AVC/AAC scanner.
bool matroska_avc_aac_scan(FILE* input, size_t chunk_size, void* context,
                           matroska_track_callback on_track,
                           matroska_packet_callback on_packet);

#endif
