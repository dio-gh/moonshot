#ifndef MOONSHOT_HEVC_HOST_H
#define MOONSHOT_HEVC_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct hevc_host hevc_host;

// All three component buffers belong to the same storage allocation.
// For uniform 8-bit output the visible planes are tightly packed Y Cb Cr,
// in that order. Wider samples use two-byte little-endian cells and may
// include padding or cropping. Monochrome has neutral 4:2:0 display chroma.
typedef struct {
  const uint8_t* plane[3];  // Visible luma, Cb and Cr. 8-bit or LE16.
  size_t stride[3];         // Byte offsets to the same column next row.
  unsigned width, height;   // Luma after conformance cropping.
  unsigned bit_depth, chroma_bit_depth, chroma_format;
  unsigned matrix, primaries, transfer, sar_width, sar_height;
  bool full_range, range_present;
  bool idr, irap;
  bool tainted;
  int64_t pts, poc;
  uint64_t tag;
  unsigned handle;
  int64_t decode_ns, submit_ns;
} hevc_picture;

typedef struct {
  unsigned width, height;
  unsigned profile, level;
  bool full_range, range_present;
  unsigned matrix, primaries, transfer, sar_width, sar_height;
  unsigned bit_depth, chroma_bit_depth, chroma_format;
} hevc_sps_info;

// An ignored, non-base layer reports type 63 and first_slice false.
const char* hevc_probe_nal(const uint8_t* nal, size_t size, unsigned* type, bool* first_slice);
const char* hevc_probe_sps(const uint8_t* nal, size_t size, hevc_sps_info* info);

// Invoke the host from one controlling thread. This limits the internal
// decoder concurrency to 1..64 workers. A zero requests serial execution.
// Errors in an in-flight picture can surface on a later unit or at drain.
// Always drain after the last unit and continue polling until the queue is
// empty. On error reset or destroy before feeding a new sequence.
hevc_host* hevc_host_create(unsigned threads, unsigned extra_outputs);
void hevc_host_free(hevc_host* host);
typedef void (*hevc_sei_hook)(void* context, const uint8_t* rbsp, size_t size);
void hevc_host_set_sei_hook(hevc_host* host, hevc_sei_hook hook, void* context);
// Parameter sets may be supplied outside of access units. Each call borrows
// one escaped NAL including the two header bytes, with no framing.
const char* hevc_host_begin_unit(hevc_host* host, int64_t pts, uint64_t tag);
// Optional after begin_unit, before feeding any NAL. The caller discards
// this unit if among the next n outputs. Disposable pictures, including
// proven-unused references, may return only order and timing (NULL planes).
void hevc_host_preroll(hevc_host* host, uint64_t n);
// Optional between units. Prove which reference B pictures can be elided
// in this buffered preroll. The actual input and consecutive tags must
// match the plan. On an error before first output retry without preroll.
bool hevc_host_plan_preroll(hevc_host* host, uint64_t tag,
                           const uint8_t* const* samples, const uint32_t* sizes,
                           unsigned count, unsigned prefix, bool matroska);
// After begin_unit: prefer parallelism within this picture over frame pipelining.
void hevc_host_single_picture(hevc_host* host);
// After the first synchronous IRAP, opt into a terminal one-output run.
// Later units contribute only headers and DPB order. Stop at output_pending
// or EOF, then finish_input before polling. On error retry a normal run.
bool hevc_host_preview_tail(hevc_host* host);
// True if an order-only output is pending or a planned omission is still
// marked as a reference. Check this before publishing the seek target.
bool hevc_host_preroll_pending(const hevc_host* host);
const char* hevc_host_nal(hevc_host* host, const uint8_t* nal, size_t size);
const char* hevc_host_end_unit(hevc_host* host);
char hevc_host_unit_type(const hevc_host* host);  // K IRAP, I, P, B, or 0
bool hevc_host_unit_hidden(const hevc_host* host);
// After end_unit: a visible BLA_N_LP or IDR_N_LP, with no possible leading pictures.
bool hevc_host_unit_closed_irap(const hevc_host* host);
// A picture that would be displayed when decoding through this CRA.
// Excludes BLA leading pictures and pictures with pic_output_flag zero.
bool hevc_host_unit_suppressed_rasl(const hevc_host* host);
// Optional low-latency end of stream. Seal the input, then poll outputs
// until false. Each poll waits for just the next display-order picture.
// Always call drain to detect any late errors including hidden pictures.
const char* hevc_host_finish_input(hevc_host* host);
// Alternatively drain immediately after the final access unit, then poll
// outputs. On success all pictures, including hidden ones, are complete.
const char* hevc_host_drain(hevc_host* host);
// Poll outputs after each access unit until this returns false. The
// asynchronous pipeline can defer a ready picture to the next unit to
// maintain decoder occupancy. Drain then poll until false at end of input.
// Pictures remain valid until released. Reset invalidates all pictures,
// discards the DPB and retains parameter sets.
bool hevc_host_output(hevc_host* host, hevc_picture* picture);
bool hevc_host_output_pending(hevc_host* host);
void hevc_host_release(hevc_host* host, const hevc_picture* picture);
void hevc_host_reset(hevc_host* host);

#endif
