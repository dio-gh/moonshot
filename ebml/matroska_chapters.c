#include "matroska_chapters.h"

#include <stdlib.h>
#include <string.h>

#include "wuffs-ebml.c"

static bool display_mark(const struct matroska_chapter_data* data,
                         wuffs_ebml__chapter_decoder* decoder, uint32_t i,
                         struct matroska_chapter_mark* mark) {
  if (!wuffs_ebml__chapter_decoder__marker_visible(decoder, i)) return false;
  *mark = (struct matroska_chapter_mark){
    .uid = wuffs_ebml__chapter_decoder__marker_uid(decoder, i),
    .time_ns = wuffs_ebml__chapter_decoder__marker_start(decoder, i),
    .visible = true,
  };
  uint64_t begin = wuffs_ebml__chapter_decoder__display_begin(decoder, i);
  uint64_t end = wuffs_ebml__chapter_decoder__display_end(decoder, i);
  if (begin < end && end <= data->size) {
    wuffs_ebml__chapter_display* display = wuffs_ebml__chapter_display__alloc();
    if (display) {
      wuffs_base__io_buffer io = wuffs_base__make_io_buffer(
          wuffs_base__make_slice_u8(data->bytes, data->size),
          wuffs_base__make_io_buffer_meta((size_t)end, (size_t)begin, 0, true));
      wuffs_base__status status = wuffs_ebml__chapter_display__decode(display, &io, end);
      uint64_t position = wuffs_ebml__chapter_display__name_begin(display);
      uint64_t length = wuffs_ebml__chapter_display__length(display);
      if (!status.repr && position >= begin && position <= end && length <= end - position) {
        mark->name = data->bytes + position;
        mark->name_length = (size_t)length;
      }
      free(display);
    }
  }
  return true;
}

size_t matroska_chapter_marks(const struct matroska_chapter_data* data, uint64_t edition,
                              struct matroska_chapter_mark* marks, size_t capacity) {
  if (!data || !data->bytes || !data->size || !marks || !capacity) return 0;
  wuffs_ebml__chapter_decoder* decoder = wuffs_ebml__chapter_decoder__alloc();
  if (!decoder) return 0;
  wuffs_base__slice_u8 bytes = wuffs_base__make_slice_u8(data->bytes, data->size);
  wuffs_base__io_buffer io = wuffs_base__make_io_buffer(
      bytes, wuffs_base__make_io_buffer_meta(data->size, 0, 0, true));
  wuffs_base__status status = wuffs_ebml__chapter_decoder__decode(decoder, &io, data->size, edition);
  size_t count = 0;
  if (!status.repr && !wuffs_ebml__chapter_decoder__ordered(decoder)) {
    uint32_t n = wuffs_ebml__chapter_decoder__marker_count(decoder);
    for (uint32_t i = 0; i < n && count < capacity; ++i) {
      if (display_mark(data, decoder, i, &marks[count])) ++count;
    }
  }
  free(decoder);
  return count;
}

// RFC 9559 sections 17.2 and 20. This host layer consumes only the chapter
// decoder's validated fields. A linked edition expands in place. Count all
// visits (even markers) and bytes processed, bounding repeated subgraphs.
enum {
  MAX_SOURCES = 64,
  MAX_LINK_DEPTH = 16,
  MAX_VISITS = 4096,
  MAX_DECODE_BYTES = 32 * 1024 * 1024,
};

struct expansion {
  const struct matroska_chapter_source* sources;
  size_t count;
  const volatile long* cancel;
  const struct matroska_provider* provider;
  struct matroska_program* program;
  size_t source_stack[MAX_LINK_DEPTH];
  uint64_t edition_stack[MAX_LINK_DEPTH];
  size_t visits;
  size_t bytes;
};

static const char* append(struct expansion* work, size_t source, uint64_t uid,
                          uint64_t start, uint64_t end) {
  struct matroska_program* program = work->program;
  int64_t limit = work->sources[source].duration_ns;
  if (limit <= 0 || end < start || end > (uint64_t)limit) return "chapter outside source";
  if (start == end) return NULL;
  int64_t duration = (int64_t)(end - start);
  if (duration > INT64_MAX - program->duration_ns) return "chapter timeline overflow";
  if (program->count >= MAX_VISITS) return "too many chapter spans";
  struct matroska_span* span = &program->spans[program->count++];
  span->source = source;
  span->chapter_uid = uid;
  span->start_ns = (int64_t)start;
  span->end_ns = (int64_t)end;
  span->begin_ns = program->duration_ns;
  program->duration_ns += duration;
  span->finish_ns = program->duration_ns;
  return NULL;
}

static bool cancelled(const struct expansion* work) {
  const struct matroska_provider* p = work->provider;
  return (work->cancel && *work->cancel) || (p && p->live && !p->live(p->context));
}

static const char* find_segment(struct expansion* work, uint64_t hi, uint64_t lo,
                                size_t* target) {
  uint8_t uuid[16];
  for (size_t i = 0; i < 8; ++i) {
    uuid[7 - i] = (uint8_t)(hi >> (8 * i));
    uuid[15 - i] = (uint8_t)(lo >> (8 * i));
  }
  size_t found = work->count;
  for (size_t i = 0; i < work->count; ++i) {
    if (memcmp(work->sources[i].data.uuid, uuid, sizeof uuid)) continue;
    if (found != work->count) return "ambiguous chapter SegmentUUID";
    found = i;
  }
  if (found == work->count) {
    const struct matroska_provider* p = work->provider;
    if (!p) return "missing chapter SegmentUUID";
    if (found >= p->capacity) return "chapter source limit exceeded";
    const char* error = p->supply(p->context, found, uuid);
    if (error) return error;
    if (memcmp(work->sources[found].data.uuid, uuid, sizeof uuid))
      return "mismatched chapter SegmentUUID";
    ++work->count;
  }
  *target = found;
  return NULL;
}

static const char* expand(struct expansion* work, size_t depth, size_t source,
                          uint64_t edition, uint64_t referring_uid) {
  if (cancelled(work)) return "chapter scan cancelled";
  if (depth >= MAX_LINK_DEPTH) return "chapter link depth exceeded";
  const struct matroska_chapter_source* input = &work->sources[source];
  if (input->duration_ns <= 0) return "missing source duration";
  if (!input->data.bytes) {
    if (input->data.size || edition) return "missing chapter edition";
    return append(work, source, referring_uid, 0, (uint64_t)input->duration_ns);
  }
  if (!input->data.size || input->data.size > MAX_DECODE_BYTES - work->bytes) {
    return "chapter byte limit exceeded";
  }
  work->bytes += input->data.size;
  wuffs_ebml__chapter_decoder* decoder = wuffs_ebml__chapter_decoder__alloc();
  if (!decoder) return "allocating chapter decoder failed";
  wuffs_base__io_buffer src = wuffs_base__make_io_buffer(
      wuffs_base__make_slice_u8(input->data.bytes, input->data.size),
      wuffs_base__make_io_buffer_meta(input->data.size, 0, 0, true));
  wuffs_base__status status = wuffs_ebml__chapter_decoder__decode(
      decoder, &src, input->data.size, edition);
  const char* error = status.repr;
  if (error) goto done;
  if (src.meta.ri != input->data.size) {
    error = "incomplete chapter decode";
    goto done;
  }
  edition = wuffs_ebml__chapter_decoder__edition_uid(decoder);
  bool ordered = wuffs_ebml__chapter_decoder__ordered(decoder) != 0;
  if (!depth) {
    work->program->ordered = ordered;
    work->program->edition_uid = edition;
  }
  if (!ordered) {
    if (depth && work->provider && input->duration_ns == INT64_MAX) {
      error = "linked simple edition requires a known source duration";
      goto done;
    }
    error = append(work, source, referring_uid, 0, (uint64_t)input->duration_ns);
    goto done;
  }
  for (size_t i = 0; i < depth; ++i) {
    if (work->source_stack[i] == source && work->edition_stack[i] == edition) {
      error = "chapter edition cycle";
      goto done;
    }
  }
  work->source_stack[depth] = source;
  work->edition_stack[depth] = edition;
  uint32_t count = wuffs_ebml__chapter_decoder__leaf_count(decoder);
  for (uint32_t i = 0; i < count; ++i) {
    if (cancelled(work)) {
      error = "chapter scan cancelled";
      break;
    }
    if (++work->visits > MAX_VISITS) {
      error = "too many chapter visits";
      break;
    }
    size_t target = source;
    uint64_t hi = wuffs_ebml__chapter_decoder__leaf_segment_hi(decoder, i);
    uint64_t lo = wuffs_ebml__chapter_decoder__leaf_segment_lo(decoder, i);
    if (hi || lo) {
      static const uint8_t empty[16] = {0};
      if (!memcmp(input->data.uuid, empty, sizeof empty)) {
        error = "linked source has no SegmentUUID";
        break;
      }
      error = find_segment(work, hi, lo, &target);
      if (error) break;
      if (target == source) {
        error = "chapter links to own Segment";
        break;
      }
    }
    uint64_t uid = wuffs_ebml__chapter_decoder__leaf_uid(decoder, i);
    uint64_t linked = wuffs_ebml__chapter_decoder__leaf_edition(decoder, i);
    struct matroska_program* program = work->program;
    int64_t begin = program->duration_ns;
    size_t before = program->mark_count;
    if (linked) {
      // Playback replaces the entire atom. Its local start/end are not an
      // additional cut to apply to the referenced edition (section 17.2.2).
      error = expand(work, depth + 1, target, linked, uid);
    } else {
      error = append(work, target, uid,
                     wuffs_ebml__chapter_decoder__leaf_start(decoder, i),
                     wuffs_ebml__chapter_decoder__leaf_end(decoder, i));
    }
    if (error) break;
    // Expanded editions provide their own leaf names. For an ordinary
    // segment link or a plain target edition, preserve the referring
    // chapter's display. Presentation time always belongs to this visit.
    if (program->mark_count == before && before < sizeof program->marks / sizeof *program->marks) {
      struct matroska_chapter_mark mark;
      uint32_t atom = wuffs_ebml__chapter_decoder__leaf_marker(decoder, i);
      if (display_mark(&input->data, decoder, atom, &mark)) {
        struct matroska_program_mark* dest = &program->marks[program->mark_count++];
        dest->uid = uid;
        dest->time_ns = (uint64_t)begin;
        if (mark.name_length && mark.name_length <= sizeof dest->name) {
          dest->name_length = mark.name_length;
          memcpy(dest->name, mark.name, mark.name_length);
        }
      }
    }
  }
done:
  free(decoder);
  return error;
}

static const char* compile_program(const struct matroska_chapter_source* sources,
                                   size_t count, uint64_t edition_uid,
                                   const volatile long* cancel,
                                   const struct matroska_provider* provider,
                                   struct matroska_program** out) {
  if (!out) return "missing chapter result";
  *out = NULL;
  if (!sources || !count || count > MAX_SOURCES) return "invalid chapter source count";
  size_t capacity = sources[0].data.bytes ? MAX_VISITS : 1;
  struct matroska_program* program = calloc(1, sizeof *program + capacity * sizeof program->spans[0]);
  if (!program) return "allocating chapter timeline failed";
  struct expansion work = {
    .sources = sources, .count = count, .cancel = cancel, .provider = provider, .program = program,
  };
  const char* error = expand(&work, 0, 0, edition_uid, 0);
  if (!error && !program->count) error = "ordered edition has no playable duration";
  if (error) {
    free(program);
    return error;
  }
  *out = program;
  return NULL;
}

const char* matroska_compile_program(const struct matroska_chapter_source* sources,
                                    size_t count, uint64_t edition_uid,
                                    const volatile long* cancel,
                                    struct matroska_program** out) {
  return compile_program(sources, count, edition_uid, cancel, NULL, out);
}

const char* matroska_compile_linked(const struct matroska_chapter_source* sources,
                                    const struct matroska_provider* provider,
                                    struct matroska_program** out) {
  if (!provider || !provider->supply || !provider->capacity || provider->capacity > MAX_SOURCES)
    return "invalid chapter provider";
  return compile_program(sources, 1, 0, NULL, provider, out);
}

const struct matroska_span* matroska_lookup_time(const struct matroska_program* program,
                                                 int64_t pts_ns, int64_t* source_ns) {
  if (!program || !source_ns || pts_ns < 0 || pts_ns >= program->duration_ns) return NULL;
  size_t lo = 0, hi = program->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (pts_ns < program->spans[mid].finish_ns) hi = mid;
    else lo = mid + 1;
  }
  if (lo == program->count) return NULL;
  const struct matroska_span* span = &program->spans[lo];
  *source_ns = span->start_ns + (pts_ns - span->begin_ns);
  return span;
}

bool matroska_clip_interval(const struct matroska_span* span,
                            int64_t start_ns, int64_t end_ns,
                            int64_t* begin_ns, int64_t* finish_ns) {
  if (!span || !begin_ns || !finish_ns) return false;
  if (start_ns < span->start_ns) start_ns = span->start_ns;
  if (end_ns > span->end_ns) end_ns = span->end_ns;
  if (end_ns <= start_ns) return false;
  *begin_ns = span->begin_ns + (start_ns - span->start_ns);
  *finish_ns = span->begin_ns + (end_ns - span->start_ns);
  return true;
}

enum { NS = 1000000000 };

// rate <= NS, so both products and the result fit into signed 64 bits.
static int64_t sample_number(int64_t ns, int64_t rate, int64_t* fraction) {
  int64_t partial = (ns % NS) * rate;
  *fraction = partial % NS;
  return (ns / NS) * rate + partial / NS;
}

bool matroska_clip_samples(const struct matroska_span* span, uint32_t rate,
                           struct matroska_samples* samples) {
  if (!span || !samples || !rate || rate > NS) return false;
  int64_t f_start, f_begin, f_finish;
  int64_t start = sample_number(span->start_ns, rate, &f_start);
  int64_t begin = sample_number(span->begin_ns, rate, &f_begin);
  int64_t finish = sample_number(span->finish_ns, rate, &f_finish);
  // ceil(begin * rate) + floor((start - begin) * rate), with times
  // expressed in seconds. Borrow one sample for a negative fraction.
  samples->source_first = start + (f_begin != 0) - (f_start < f_begin);
  samples->output_first = begin + (f_begin != 0);
  samples->count = (finish + (f_finish != 0)) - samples->output_first;
  return true;
}
