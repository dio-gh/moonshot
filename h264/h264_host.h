#ifndef MOONSHOT_H264_HOST_H
#define MOONSHOT_H264_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The host drives the Wuffs h264 package: NAL routing, parameter sets,
// picture order count, the decoded picture buffer, reference lists, implicit
// weights and output order. Wuffs decodes the slice data.
typedef struct h264_host h264_host;

typedef struct {
  const uint8_t* plane[3];  // Cropped Y, Cb and Cr.
  size_t stride[3];
  unsigned width, height;   // Cropped luma size.
  int64_t pts;              // From h264_host_begin_unit.
  uint64_t tag;
  bool idr;
  bool tainted;             // Strict mode: see h264_host_set_strict.
  bool full_range;
  bool range_present;      // The VUI signals full_range (else: the container's).
  unsigned matrix;          // matrix_coefficients (2 when unspecified).
  unsigned primaries;       // colour_primaries (2 when unspecified).
  unsigned transfer;        // transfer_characteristics (2 when unspecified).
  unsigned sar_width;       // Sample aspect ratio, zero when unspecified.
  unsigned sar_height;
  unsigned handle;          // Pass the picture back to h264_host_release.
  unsigned bit_depth;       // 8, or 9 to 14 with two-byte little-endian samples.
  unsigned chroma_format;   // chroma_format_idc. 0 (monochrome) has mid-grey
                            // 4:2:0 chroma planes; 1 is 4:2:0; 2 is 4:2:2,
                            // with Cb and Cr planes of half the luma width
                            // and the full luma height; 3 is 4:4:4, with Cb
                            // and Cr planes of the luma size.
  int64_t decode_ns;        // Wall time from the start of decoding the
                            // picture to its last row, including waits for
                            // rows of reference pictures still decoding.
  int64_t submit_ns;        // Wall time from the end of its access unit (or
                            // its last slice) to its last row.
  bool interlaced;          // The sequence may code fields (frame_mbs_only_flag
                            // 0): the picture is a frame, two fields woven
                            // line by line, or one field whose lines also
                            // stand in for the missing field.
  bool top_field_first;     // Coded as fields: the top field was decoded
                            // first. A frame: its top field's POC is not
                            // larger than its bottom field's.
  uint64_t second_tag;      // The tag of the access unit holding the second
                            // field when the two fields of this frame came
                            // in different access units; equal to tag
                            // otherwise, and for frames and unpaired fields.
} h264_picture;

typedef struct {
  unsigned width, height;   // Cropped luma size.
  unsigned profile, level;
  bool full_range;
  unsigned matrix, primaries, transfer;
  unsigned sar_width, sar_height;
  unsigned bit_depth;       // 8 to 14.
  unsigned chroma_format;   // chroma_format_idc.
} h264_sps_info;

// Parse one SPS NAL unit (with its header byte) without decoding pictures.
const char* h264_probe_sps(const uint8_t* nal, size_t size, h264_sps_info* info);

// threads: the number of decoding threads (1 decodes in the calling
// thread). Up to that many pictures decode in parallel; with 2 or more, a
// picture's deblocking (and with 3 or more its reconstruction) runs on
// threads of its own, and fewer pictures decode at once (about threads / 3)
// so that each one finishes sooner. extra_outputs: output pictures the
// caller may hold at once beyond the first one.
h264_host* h264_host_create(unsigned threads, unsigned extra_outputs);
void h264_host_free(h264_host* host);

// The deepest samples the caller handles, 8 (the default) to 14. Streams with
// deeper samples fail as unsupported at their first IDR picture.
void h264_host_set_max_bit_depth(h264_host* host, unsigned bits);

// Whether the caller handles 4:4:4 pictures (chroma planes of the luma
// size), off by default. Without it 4:4:4 streams fail as unsupported at
// their first IDR picture.
void h264_host_set_allow_444(h264_host* host, bool allow);

// Called with the RBSP of every SEI NAL unit (emulation prevention bytes
// removed, NAL header byte skipped) as it is fed, in decode order, so that
// the caller can read the messages it needs (the viewer's HDR metadata,
// hdr/metadata.wuffs). The bytes are borrowed for the call only.
typedef void (*h264_sei_hook)(void* context, const uint8_t* rbsp, size_t size);
void h264_host_set_sei_hook(h264_host* host, h264_sei_hook hook, void* context);

// Whether the caller handles 4:2:2 pictures (chroma planes of half the luma
// width and the full luma height), off by default. Without it 4:2:2 streams
// fail as unsupported at their first IDR picture.
void h264_host_set_allow_422(h264_host* host, bool allow);

// Strict reference accounting, off by default, for a decode that starts at a
// non-IDR I picture (an open-GOP sync sample): the host then marks pictures
// that may differ from a decode started further back. A picture is tainted
// when one of its reference lists holds a substitute for a missing entry, a
// tainted picture, a long-term or gap frame, or (while earlier reference
// frames may still be held further back) when it is a B or field picture.
// With a recovery point SEI whose exact_match_flag is set (H.264 D.2.8) only
// pictures before the recovery point in output order are tainted. Long-term
// marking and memory_management_control_operation 1 for a missing picture
// make the start unsafe. The state settles once no later picture can be
// tainted: every held reference and waiting picture is clean and no earlier
// reference frame can remain. An earlier long-term frame that no picture
// after the start refers to or replaces is assumed absent.
void h264_host_set_strict(h264_host* host, bool strict);
enum { H264_STRICT_PENDING = 0, H264_STRICT_SETTLED = 1, H264_STRICT_UNSAFE = 2 };
int h264_host_strict_state(const h264_host* host);

// The recovery point SEI of the access unit being fed (sei.wuffs): 0, or
// 0x80000000 | broken_link_flag << 25 | exact_match_flag << 24 |
// recovery_frame_cnt (0xFFFFFF when larger).
uint32_t h264_host_unit_recovery(const h264_host* host);

// First parsed slice of the current or just-ended access unit, in decode
// order. K for IDR, I, P (including SP), B, lowercase for non-reference
// pictures, or zero if none. Cleared by begin_unit and reset.
char h264_host_unit_type(const h264_host* host);
// After end_unit: a complete IDR with no pending field or colour plane.
bool h264_host_unit_closed_idr(const h264_host* host);

// Long-term marking in a stretch of the stream, without decoding pictures:
// feed parameter sets and slices in decode order. Each slice sets
// H264_MARK_SLICE, and H264_MARK_IDR for an IDR slice, H264_MARK_LONG_TERM
// when a reference picture marks a long-term frame (long_term_reference_flag
// of an IDR, memory_management_control_operation 3 or 6) and H264_MARK_RESET
// for memory_management_control_operation 5. The Wuffs decoder parses the
// parameter sets and slice headers.
typedef struct h264_marking_scan h264_marking_scan;
enum { H264_MARK_SLICE = 1, H264_MARK_IDR = 2, H264_MARK_LONG_TERM = 4, H264_MARK_RESET = 8 };
h264_marking_scan* h264_marking_scan_create(void);
void h264_marking_scan_free(h264_marking_scan* scan);
const char* h264_marking_scan_nal(h264_marking_scan* scan, const uint8_t* nal, size_t size,
                                  unsigned* flags);

// Feed one access unit: begin, every NAL unit (with its header byte and
// without a start code or length prefix), then end.
const char* h264_host_begin_unit(h264_host* host, int64_t pts, uint64_t tag);
// Optional after begin_unit, before feeding any NAL. The caller discards
// this unit if among the next n outputs. Eligible non-reference frames can
// then return order and timing only (all plane pointers NULL).
void h264_host_preroll(h264_host* host, uint64_t n);
// Optional after preroll(UINT64_MAX) on an indexed, replayable walk.
// Defer proof of unused reference B pictures to subsequent list construction
// and marking. On a conflict, discard the host and retry without this call.
// Require !preroll_pending before accepting the first visible output.
void h264_host_preroll_b(h264_host* host);
bool h264_host_preroll_conflict(const h264_host* host);
// True if any picture awaiting output or marked for reference lacks pixels.
bool h264_host_preroll_pending(const h264_host* host);
const char* h264_host_nal(h264_host* host, const uint8_t* nal, size_t size);
const char* h264_host_end_unit(h264_host* host);

// End of stream: every decoded picture becomes available for output.
const char* h264_host_drain(h264_host* host);

// Take the next picture in output order once it is decoded. It stays valid
// until released, also across a change of picture size at an IDR picture,
// which outputs the earlier pictures first. Returns false when no output picture is ready yet.
bool h264_host_output(h264_host* host, h264_picture* picture);
// Whether pictures are queued for output, decoded or not.
bool h264_host_output_pending(h264_host* host);
void h264_host_release(h264_host* host, const h264_picture* picture);

// Forget all pictures and decoding state but keep the parameter sets. The
// next access unit must start decoding: an IDR picture, or an I picture
// used as a recovery point (its POC and frame_num anchor the new sequence).
void h264_host_reset(h264_host* host);

#endif
