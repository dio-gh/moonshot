#ifndef MOONSHOT_MATROSKA_CHAPTERS_H
#define MOONSHOT_MATROSKA_CHAPTERS_H

#include "matroska_avc_aac.h"

struct matroska_chapter_mark {
  uint64_t uid;
  uint64_t time_ns;
  const uint8_t* name;  // Borrowed from the Chapters payload.
  size_t name_length;
  bool visible;
};

// Visible markers of a simple edition. Ordered markers need the compiled
// presentation times and are returned in matroska_program instead.
size_t matroska_chapter_marks(const struct matroska_chapter_data* data, uint64_t edition,
                              struct matroska_chapter_mark* marks, size_t capacity);

// Index zero is the selected Segment. Any further sources must already have
// been authorized by the caller. This interface cannot discover or open paths.
// Duration is the exclusive end of the source timeline, in nanoseconds.
struct matroska_chapter_source {
  struct matroska_chapter_data data;
  int64_t duration_ns;
};

// A span is a single occurrence, even if another span repeats the same source
// time. Every interval (including the full program) excludes its end.
struct matroska_span {
  size_t source;
  uint64_t chapter_uid;
  int64_t start_ns, end_ns;           // Source timestamps.
  int64_t begin_ns, finish_ns;        // Presentation timestamps.
};

// A linked chapter's text belongs to the segment defining the chapter,
// which need not be the one containing its media. Preserve a bounded copy
// before releasing the segment metadata, with no pointer into another file.
struct matroska_program_mark {
  uint64_t uid, time_ns;
  size_t name_length;
  uint8_t name[384];
};

struct matroska_program {
  bool ordered;
  uint64_t edition_uid;
  int64_t duration_ns;
  size_t mark_count;
  struct matroska_program_mark marks[256];
  size_t count;
  struct matroska_span spans[];
};

// Compile one shared timeline for video, audio and subtitles. Edition zero
// requests the default. No Chapters or a simple edition gives one full span.
// On success returns NULL and transfers *out to the caller, which frees it
// with free(). On failure returns a diagnostic and leaves *out NULL. The
// data.bytes of each source stays with the caller and is borrowed only here.
const char* matroska_compile_program(const struct matroska_chapter_source* sources,
                                    size_t count, uint64_t edition_uid,
                                    const volatile long* cancel,
                                    struct matroska_program** out);

// Resolve missing UUIDs only when reached from a selected, enabled ordered
// leaf. The provider owns a mutable, initially one-element source table and
// fills the next slot with the validated match before returning success.
struct matroska_provider {
  size_t capacity;
  const char* (*supply)(void*, size_t, const uint8_t[16]);
  bool (*live)(void*);
  void* context;
};

const char* matroska_compile_linked(const struct matroska_chapter_source* sources,
                                    const struct matroska_provider* provider,
                                    struct matroska_program** out);

// Seek, step, reverse and loop in presentation time. The returned occurrence
// identifies the source and the actual preroll target for the decoder.
const struct matroska_span* matroska_lookup_time(const struct matroska_program* program,
                                                 int64_t pts_ns, int64_t* source_ns);

// Clip the interval of a decoded picture or a subtitle cue to one occurrence.
// A false result means that the object is invisible in this occurrence. The
// source start can be negative, for example after applying CodecDelay.
bool matroska_clip_interval(const struct matroska_span* span,
                            int64_t start_ns, int64_t end_ns,
                            int64_t* begin_ns, int64_t* finish_ns);

struct matroska_samples {
  int64_t source_first;
  int64_t output_first;
  int64_t count;
};

// For PCM whose sample k covers [k/rate,(k+1)/rate), find the source
// sample active at the first output sample instant. Cut only after decoding
// and applying delay and padding. Output sample indices are measured from
// presentation zero so adjacent spans always tile without rounding drift.
bool matroska_clip_samples(const struct matroska_span* span, uint32_t rate,
                           struct matroska_samples* samples);

#endif
