#include "chapter-play.h"
#include "mkv-audio.h"

#include <stdlib.h>

// Only per-occurrence data is stored. Repeating a long interval thousands of
// times must not expand the source video index or duplicate its frames.
struct occurrence {
  uint64_t first, last;  // Inclusive source frame numbers.
  uint64_t base;         // First presented frame number.
};

struct chapter_video {
  struct video_index* source[MATROSKA_ROSTER_LIMIT];
  uint64_t tracks[MATROSKA_ROSTER_LIMIT][AUDIO_CHOICE_LIMIT];
  unsigned audio_count, selected;
  struct matroska_program* program;
  struct matroska_roster* roster;
  uint64_t count;
  struct occurrence cuts[];
};

void chapter_video_close(struct chapter_video* video) {
  if (!video) return;
  for (size_t i = 0; i < MATROSKA_ROSTER_LIMIT; ++i) video_index_release(video->source[i]);
  matroska_roster_release(video->roster);
  free(video->program);
  free(video);
}

const struct matroska_program* chapter_program(const struct chapter_video* video) {
  return video ? video->program : NULL;
}

struct matroska_roster* chapter_roster(const struct chapter_video* video) {
  return video ? video->roster : NULL;
}

static const char* validate_source(struct video_index* source, struct vp9_video_timing* timing,
                                   vp9_play_continue live, void* context) {
  if (!video_index_timing(source, timing) || !timing->count || timing->end_pts_ns <= 0) {
    return "Missing ordered chapter video timing.";
  }
  // Reject duplicate or decreasing PTS once per source. Repeated occurrences
  // do not cause any extra scan of the codec's full set of pictures.
  int64_t end = timing->first_pts_ns;
  for (uint64_t i = 0; i < timing->count; ++i) {
    if (!(i & 1023) && live && !live(context)) return "Ordered chapter indexing cancelled.";
    int64_t begin, previous = end;
    if (!video_index_frame_interval(source, i, &begin, &end) ||
        begin != previous || end <= begin) {
      return "Ordered chapters require contiguous, increasing picture intervals.";
    }
  }
  return end == timing->end_pts_ns ? NULL : "Inconsistent ordered chapter video timing.";
}

static const char* load_link(struct chapter_video* video, size_t id,
                             uint32_t frame_limit, uint64_t* byte_limit,
                             const struct audio_choices* choices, vp9_play_continue live,
                             void* context) {
  FILE* input = matroska_roster_open(video->roster, id);
  if (!input) return "Cannot open the verified chapter source.";
  int64_t size = _fseeki64(input, 0, SEEK_END) ? -1 : _ftelli64(input);
  if (size <= 0 || (uint64_t)size > *byte_limit || _fseeki64(input, 0, SEEK_SET)) {
    fclose(input);
    return "Linked chapter source size limit exceeded.";
  }
  *byte_limit -= (uint64_t)size;
  const char* error = mkv_linked_audio_source(input, choices, video->tracks[id], live, context);
  if (!error) {
    const char* detail = NULL;  // A decoder may leave a default diagnostic even on success.
    if (_fseeki64(input, 0, SEEK_SET) ||
        video_build_bounded_index(input, &video->source[id], frame_limit, live, context, &detail) !=
            VP9_VIDEO_COMPLETE) {
      error = "Cannot index the linked chapter video.";
    }
  }
  fclose(input);
  return error;
}

const char* chapter_video_open(struct matroska_program* program,
                               struct video_index* source, struct matroska_roster* roster,
                               const struct audio_choices* choices, vp9_play_continue live,
                               void* context, struct chapter_video** out) {
  if (!out || !program || !source || !program->ordered || !program->count ||
      program->count > 4096) return "Missing ordered chapter input.";
  *out = NULL;
  size_t sources = roster ? matroska_roster_count(roster) : 1;
  if (!sources || sources > MATROSKA_ROSTER_LIMIT || (roster && (!choices ||
      choices->count > AUDIO_CHOICE_LIMIT || (choices->count && choices->selected >= choices->count)))) {
    return "Invalid linked chapter sources.";
  }
  struct chapter_video* video = calloc(1, sizeof *video + program->count * sizeof video->cuts[0]);
  if (!video) return "Allocating the ordered chapter index failed.";
  video_index_retain(source);
  video->source[0] = source;
  video->program = program;
  video->roster = matroska_roster_retain(roster);
  if (roster) {
    video->audio_count = choices->count;
    video->selected = choices->selected;
    for (unsigned i = 0; i < choices->count; ++i) video->tracks[0][i] = choices->tracks[i].id;
  }
  struct vp9_video_timing timing[MATROSKA_ROSTER_LIMIT] = {0};
  const char* error = validate_source(source, &timing[0], live, context);
  if (error) goto fail;
  // Charge each additional source once. This bounds indexing and cold
  // preroll while leaving the explicitly opened file's limits unchanged.
  uint32_t remaining_frames = 2 * 1024 * 1024;
  uint64_t remaining_bytes = UINT64_C(8) << 30;
  for (size_t i = 0; i < program->count; ++i) {
    const struct matroska_span* s = &program->spans[i];
    struct occurrence* c = &video->cuts[i];
    c->base = video->count;
    if (live && !live(context)) {
      error = "Ordered chapter indexing cancelled.";
      goto fail;
    }
    if (s->source >= sources) {
      error = "Unresolved chapter source.";
      goto fail;
    }
    struct vp9_video_timing* t = &timing[s->source];
    if (!video->source[s->source]) {
      error = load_link(video, s->source, remaining_frames, &remaining_bytes, choices, live, context);
      if (error) goto fail;
      error = validate_source(video->source[s->source], t, live, context);
      if (error) goto fail;
      remaining_frames -= (uint32_t)t->count;
    }
    struct video_index* index = video->source[s->source];
    error = "The ordered chapter lies outside the video presentation.";
    if (s->start_ns < t->first_pts_ns || s->end_ns > t->end_pts_ns ||
        !video_index_frame_at_time(index, s->start_ns, &c->first) ||
        !video_index_frame_at_time(index, s->end_ns - 1, &c->last) ||
        c->last < c->first || c->last >= t->count) goto fail;
    uint64_t count = c->last - c->first + 1;
    // Leave the upper end of the range for provisional frame IDs.
    if (count > (UINT64_C(1) << 48) - video->count) goto fail;
    video->count += count;
  }
  *out = video;
  return NULL;
fail:
  video->program = NULL;
  chapter_video_close(video);
  return error;
}

bool chapter_timing(const struct chapter_video* video, struct vp9_video_timing* timing) {
  if (!video || !timing) return false;
  timing->count = video->count;
  timing->first_pts_ns = 0;
  timing->end_pts_ns = video->program->duration_ns;
  return true;
}

static size_t occurrence_at(const struct chapter_video* video, uint64_t frame) {
  size_t lo = 0, hi = video->program->count;
  while (lo + 1 < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (video->cuts[mid].base <= frame) lo = mid;
    else hi = mid;
  }
  return lo;
}

bool chapter_frame_at(const struct chapter_video* video, int64_t pts, uint64_t* frame) {
  if (!video || !frame) return false;
  if (pts < 0) pts = 0;
  if (pts >= video->program->duration_ns) pts = video->program->duration_ns - 1;
  int64_t source;
  const struct matroska_span* s = matroska_lookup_time(video->program, pts, &source);
  uint64_t raw;
  if (!s || !video_index_frame_at_time(video->source[s->source], source, &raw)) return false;
  const struct occurrence* c = &video->cuts[s - video->program->spans];
  if (raw < c->first || raw > c->last) return false;
  *frame = c->base + (raw - c->first);
  return true;
}

bool chapter_interval(const struct chapter_video* video, uint64_t frame,
                      int64_t* pts, int64_t* end) {
  if (!video || frame >= video->count) return false;
  size_t i = occurrence_at(video, frame);
  const struct occurrence* c = &video->cuts[i];
  int64_t a, b;
  return video_index_frame_interval(video->source[video->program->spans[i].source], c->first + (frame - c->base), &a, &b) &&
         matroska_clip_interval(&video->program->spans[i], a, b, pts, end);
}

bool chapter_adjacent_key(const struct chapter_video* video, uint64_t current,
                          bool next, uint64_t* frame) {
  if (!video || !frame || current >= video->count) return false;
  size_t i = occurrence_at(video, current);
  uint64_t query = video->cuts[i].first + (current - video->cuts[i].base);
  while (true) {
    const struct occurrence* c = &video->cuts[i];
    uint64_t key;
    if (video_index_adjacent_keyframe(video->source[video->program->spans[i].source], query, next, &key) &&
        key >= c->first && key <= c->last) {
      *frame = c->base + (key - c->first);
      return true;
    }
    // A cross-cut query includes the first (or last) visible keyframe.
    if (next) {
      if (++i == video->program->count) return false;
      c = &video->cuts[i];
      if (!c->first) {
        // The first independently decodable picture opens the source.
        *frame = c->base;
        return true;
      }
      query = c->first - 1;
    } else {
      if (!i) return false;
      c = &video->cuts[--i];
      if (c->last && video_index_adjacent_keyframe(video->source[video->program->spans[i].source], c->last - 1, true, &key) &&
          key == c->last) {
        *frame = c->base + (key - c->first);
        return true;
      }
      if (!c->last) {
        *frame = c->base;
        return true;
      }
      query = c->last;
    }
  }
}

struct delivery {
  const struct video_index* source;
  const struct occurrence* cut;
  const struct matroska_span* span;
  uint64_t expected;
  bool reverse;
  bool complete, stopped;
  vp9_play_display display;
  vp9_play_continue live;
  void* context;
};

static bool delivering(void* opaque) {
  struct delivery* d = opaque;
  return !d->live || d->live(d->context);
}

static bool deliver(void* opaque, const struct vp9_play_frame* input) {
  struct delivery* d = opaque;
  if (d->complete || d->stopped) return false;
  if (input->index != d->expected || input->index < d->cut->first || input->index > d->cut->last) {
    d->stopped = true;
    return false;
  }
  struct vp9_play_frame frame = *input;
  frame.index = d->cut->base + (input->index - d->cut->first);
  int64_t a, b, end;
  if (!video_index_frame_interval(d->source, input->index, &a, &b) ||
      input->timestamp_ns != a ||
      !matroska_clip_interval(d->span, a, b, &frame.timestamp_ns, &end)) {
    d->stopped = true;
    return false;
  }
  if (!d->display(d->context, &frame)) {
    d->stopped = true;
    return false;
  }
  if (input->index == (d->reverse ? d->cut->first : d->cut->last)) {
    d->complete = true;
    return false;  // Intentional stop at the exact end of this occurrence.
  }
  if (d->reverse) --d->expected;
  else ++d->expected;
  return true;
}

enum vp9_video_result chapter_play_video(
    FILE* file, unsigned threads, const struct chapter_video* video, uint64_t first,
    enum chapter_direction direction, bool loop, video_reverse_cache* cache,
    vp9_play_display display, vp9_play_continue live, void* context, const char** detail) {
  if (!video || !file || !display || !detail || first >= video->count ||
      (direction != CHAPTER_FORWARD && !cache)) {
    if (detail) *detail = "Invalid ordered chapter playback request.";
    return VP9_VIDEO_ERROR;
  }
  bool reverse = direction == CHAPTER_REVERSE;
  size_t i = occurrence_at(video, first);
  while (!live || live(context)) {
    const struct occurrence* c = &video->cuts[i];
    size_t id = video->program->spans[i].source;
    struct video_index* source = video->source[id];
    struct delivery d = {
      .source = source, .cut = c, .span = &video->program->spans[i],
      .expected = c->first + (first - c->base),
      .reverse = reverse, .display = display, .live = live, .context = context,
    };
    // Never use another segment's picture numbers as reverse cache keys.
    if (cache && cache->chapter_source != id) {
      video_reverse_cache_clear(cache);
      cache->chapter_source = id;
    }
    FILE* input = id ? matroska_roster_open(video->roster, id) : file;
    if (!input || (!id && _fseeki64(input, 0, SEEK_SET))) {
      *detail = "Cannot restart ordered chapter input.";
      return VP9_VIDEO_ERROR;
    }
    enum vp9_video_result result;
    if (reverse) {
      result = video_webm_reverse_cached(input, threads, source, d.expected, false, cache,
          deliver, delivering, &d, detail);
    } else if (direction == CHAPTER_PRIME_REVERSE) {
      result = video_webm_seek_for_reverse(input, threads, source, d.expected, cache,
          deliver, delivering, &d, detail);
      direction = CHAPTER_FORWARD;
    } else {
      result = video_webm_remember(input, threads, source, d.expected, cache,
          deliver, delivering, &d, detail);
    }
    if (id) fclose(input);
    if (!d.complete) {
      if (result == VP9_VIDEO_COMPLETE || !*detail) *detail = "Incomplete ordered chapter.";
      return VP9_VIDEO_ERROR;
    }
    *detail = NULL;
    if (reverse) {
      if (!i && !loop) return VP9_VIDEO_COMPLETE;
      first = i ? c->base - 1 : video->count - 1;
      i = i ? i - 1 : video->program->count - 1;
    } else {
      if (++i == video->program->count) {
        if (!loop) return VP9_VIDEO_COMPLETE;
        i = 0;
      }
      first = video->cuts[i].base;
    }
  }
  *detail = "Ordered chapter playback cancelled.";
  return VP9_VIDEO_ERROR;
}

enum { RATE = 48000, NS = 1000000000 };

static int64_t frame_time(int64_t k) {
  // Only for samples whose start lies inside an indexed span.
  return (k / RATE) * NS + ((k % RATE) * NS + RATE / 2) / RATE;
}

static int64_t pcm_position(int64_t ns) {
  // Round to the same grid as audio-output.c, including negative preroll.
  int64_t fraction = (ns % NS) * RATE;
  return (ns / NS) * RATE + (fraction + (fraction < 0 ? -NS / 2 : NS / 2)) / NS;
}

struct sound {
  const struct matroska_program* program;
  size_t next;
  size_t source;
  int64_t seek;
  struct matroska_samples left;
  audio_emit_pcm emit;
  audio_continue live;
  void* context;
  unsigned layout;
  bool bad, cut;
};

static bool sound_live(void* opaque) {
  struct sound* sound = opaque;
  return !sound->live || sound->live(sound->context);
}

// Stereo and surround use the same frame clock. Limit each fill to a normal
// decode packet and reuse immutable silence for gaps between source chunks.
static bool emit_frames(struct sound* sound, const int16_t* data, int64_t count) {
  static const int16_t zero[960 * 8] = {0};
  while (count > 0) {
    size_t n = count > 960 ? 960 : (size_t)count;
    if (!sound_live(sound) ||
        !sound->emit(sound->context, data ? data : zero, n, sound->layout,
                     frame_time(sound->left.output_first))) return false;
    sound->left.source_first += n;
    sound->left.output_first += n;
    sound->left.count -= n;
    if (data) data += n * audio_pcm_channels(sound->layout);
    count -= n;
  }
  return true;
}

// Find the next nonempty PCM occurrence. Keep one decoder pass open while
// advancing through the source, including across discarded gaps. Only a
// backward dependency (or an overlapping repeat) needs a fresh pass.
static bool next_samples(struct sound* sound) {
  struct matroska_samples* left = &sound->left;
  int64_t current = left->source_first;
  while (sound->next < sound->program->count) {
    const struct matroska_span* s = &sound->program->spans[sound->next++];
    if (!matroska_clip_samples(s, RATE, left)) {
      sound->bad = true;
      return false;
    }
    if (!left->count || sound->seek >= left->output_first + left->count) continue;
    if (sound->seek > left->output_first) {
      int64_t skip = sound->seek - left->output_first;
      left->source_first += skip;
      left->output_first += skip;
      left->count -= skip;
    }
    bool same = s->source == sound->source;
    sound->source = s->source;
    return same && left->source_first >= current;
  }
  left->count = 0;
  return false;
}

static bool clip_pcm(void* opaque, const int16_t* samples, size_t frames, unsigned layout,
                     int64_t timestamp) {
  struct sound* sound = opaque;
  unsigned channels = audio_pcm_channels(layout);
  if (!channels || channels > 8 || (sound->layout && sound->layout != layout) ||
      !samples || frames > SIZE_MAX / channels || frames > INT64_MAX) {
    sound->bad = true;
    return false;
  }
  if (!frames) return true;
  sound->layout = layout;
  struct matroska_samples* left = &sound->left;
  int64_t packet = pcm_position(timestamp);
  do {
    if (packet > left->source_first) {
      int64_t gap = packet - left->source_first;
      if (!emit_frames(sound, NULL, gap < left->count ? gap : left->count)) return false;
    }
    // A cut may fall inside this very packet, so always index the original
    // PCM from the new source cursor, even when two occurrences abut.
    if (left->count) {
      int64_t skip = left->source_first - packet;
      if ((uint64_t)skip >= frames) return true;
      int64_t n = (int64_t)frames - skip;
      if (n > left->count) n = left->count;
      if (!emit_frames(sound, samples + (size_t)skip * channels, n)) return false;
      if (left->count) return true;
    }
  } while (next_samples(sound));
  sound->cut = true;
  return false;
}

enum audio_decode_result chapter_play_audio(
    FILE* file, const struct video_index* index, uint64_t track,
    int64_t start_ns, chapter_decode_audio decode, audio_emit_pcm emit,
    audio_continue live, void* context, const char** detail) {
  const struct chapter_video* video = video_index_chapters(index);
  const struct matroska_program* program = chapter_program(video);
  if (!program || !file || !decode || !emit || !detail) return AUDIO_DECODE_ERROR;
  unsigned choice = video->selected;
  if (video->roster) {
    if (!video->audio_count) return AUDIO_DECODE_NO_TRACK;
    if (track) {
      choice = 0;
      while (choice < video->audio_count && video->tracks[0][choice] != track) ++choice;
      if (choice == video->audio_count) {
        *detail = "Cannot route the ordered chapter audio track.";
        return AUDIO_DECODE_ERROR;
      }
    }
  }
  struct sound sound = {.program = program, .emit = emit, .live = live, .context = context};
  if (start_ns > 0) {
    sound.seek = (start_ns / NS) * RATE + ((start_ns % NS) * RATE + NS - 1) / NS;
  }
  next_samples(&sound);
  while (sound.left.count) {
    if (!sound_live(&sound)) return AUDIO_DECODE_STOPPED;
    size_t id = sound.source;
    FILE* input = id ? matroska_roster_open(video->roster, id) : file;
    if (!input || (!id && _fseeki64(input, 0, SEEK_SET))) {
      *detail = "Cannot restart ordered chapter audio.";
      return AUDIO_DECODE_ERROR;
    }
    // Finite preroll cannot reconstruct every predictive state (including
    // AAC perceptual-noise substitution). Restore linearly until a decoder
    // can provide a proof of an exact restart or a state checkpoint.
    sound.cut = false;
    uint64_t selected = video->roster ? video->tracks[id][choice] : track;
    enum audio_decode_result result = decode(input, selected, INT64_MIN,
        clip_pcm, sound_live, &sound, detail);
    if (id) fclose(input);
    if (sound.bad) {
      *detail = "Unsupported ordered chapter PCM layout.";
      return AUDIO_DECODE_ERROR;
    }
    if (sound.cut && (result == AUDIO_DECODE_STOPPED || result == AUDIO_DECODE_COMPLETE)) {
      *detail = NULL;  // Private callback stop at a completed run.
      continue;
    }
    if (result != AUDIO_DECODE_COMPLETE) return result;
    if (!sound.layout) return AUDIO_DECODE_NO_TRACK;
    // The source audio may legitimately finish earlier than the video.
    do {
      if (!emit_frames(&sound, NULL, sound.left.count)) return AUDIO_DECODE_STOPPED;
    } while (next_samples(&sound));
  }
  return AUDIO_DECODE_COMPLETE;
}
