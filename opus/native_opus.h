#ifndef MOONSHOT_NATIVE_OPUS_H
#define MOONSHOT_NATIVE_OPUS_H

#include "opus_pcm.h"

enum opus_native_phase {
  OPUS_NATIVE_PHASE_AUTO,
  OPUS_NATIVE_PHASE_OFF,
  OPUS_NATIVE_PHASE_ON,
};

// Decode the first Opus audio track from a caller-owned FILE. Both callbacks
// may request a stop by returning false. keep_going is optional. On an error
// detail, when provided, receives a stable diagnostic.
enum opus_play_result native_opus_decode_webm(FILE* source,
                                              opus_play_pcm pcm,
                                              opus_play_continue keep_going,
                                              void* context,
                                              const char** detail);

// As above, also report the OpusHead mapping family before the first PCM
// callback. Callbacks receive channels in OpusHead order.
enum opus_play_result native_opus_decode_webm_with_family(
    FILE* source,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    const char** detail);

// Select RFC 8251 intensity phase inversion for each Opus decoder in the
// track. AUTO uses each decoder's output channel count to select the policy.
enum opus_play_result native_opus_decode_webm_with_phase(
    FILE* source,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    enum opus_native_phase phase,
    const char** detail);

// As native_opus_decode_webm_with_family, but a nonzero track decodes the
// A_OPUS track of that TrackNumber (opus_webm_read_track).
enum opus_play_result native_opus_decode_webm_track(
    FILE* source,
    uint64_t track,
    opus_play_pcm pcm,
    opus_play_continue keep_going,
    void* context,
    unsigned* mapping_family,
    const char** detail);

#ifdef WUFFS_VIEWER_MP4_AUDIO
#include "opuswebm.h"
// Optional exact decoder checkpoints scoped to a single immutable file
// and track. Ownership stays with the viewer's audio session. The first
// callback still establishes the presentation origin on every seek.
struct native_opus_history;
struct native_opus_history* native_opus_history_create(void);
void native_opus_history_free(struct native_opus_history* history);
// On the pinned file, collect a bounded prefix of exact mono/stereo
// checkpoints during the viewer's normal packet extent scan. No PCM is
// emitted. The scan's callbacks still see the complete track.
const char* native_opus_history_scan(FILE* source, uint64_t track,
    struct native_opus_history* history, void* context, opus_webm_track_fn on_track,
    opus_webm_packet_fn on_packet, opus_play_continue keep_going);
enum opus_play_result native_opus_decode_webm_seek(
    FILE* source, uint64_t track, int64_t start_ns, struct native_opus_history* history,
    opus_play_pcm pcm, opus_play_continue keep_going, void* context,
    unsigned* mapping_family, const char** detail);
#endif

// A track's packets decoded one at a time, for containers other than WebM
// and Matroska, which time and trim the samples themselves. head is an
// OpusHead identification header. Decoding uses the same Wuffs decoders and
// multistream layouts as the WebM reader. Returns NULL with *error set on
// failure.
struct native_opus_stream;
#ifdef WUFFS_VIEWER_MP4_AUDIO
// Position immediately after a complete MP4 packet. ready_ns is the end
// of the last presentation block touched by that packet, rounded up to
// the block grid. Restore only if that whole block may be skipped.
struct native_opus_position {
  uint64_t next_packet;
  int64_t decoded, ready_ns;
};
bool native_opus_stream_checkpoint(struct native_opus_stream* stream,
    struct native_opus_history* history, uint64_t track,
    struct native_opus_position* point, int64_t skip_end);
#endif
// The channel count, mapping family and pre-skip of an OpusHead of any
// mapping family, read by opus/head.wuffs (head.decode_prefix). False for a
// header under 19 bytes.
bool native_opus_head_prefix(const uint8_t* head, size_t head_len, unsigned* channels,
                             unsigned* family, uint32_t* pre_skip);
struct native_opus_stream* native_opus_stream_open(const uint8_t* head, size_t head_len,
                                                   const char** error);
unsigned native_opus_stream_channels(const struct native_opus_stream* stream);
unsigned native_opus_stream_family(const struct native_opus_stream* stream);
uint32_t native_opus_stream_pre_skip(const struct native_opus_stream* stream);
// Decode a packet into interleaved S16 samples in OpusHead channel order,
// valid until the next call. Returns NULL or an error.
const char* native_opus_stream_decode(struct native_opus_stream* stream, const uint8_t* data,
                                      size_t len, const int16_t** pcm, uint32_t* frames);
// The samples per channel that a packet decodes to, from its framing alone
// (RFC 6716 3.1, and Appendix B for the first stream of a multistream
// packet), or 0 for an invalid packet.
uint32_t native_opus_stream_samples(const struct native_opus_stream* stream, const uint8_t* data,
                                    size_t len);
void native_opus_stream_close(struct native_opus_stream* stream);

#endif
