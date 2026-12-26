/* Headless transport probe. Exercise exactly the index, reverse cache, queue
   ownership and PNG conversion calls used by the GUI. */
struct transport {
  struct probe probe;
  const struct video_index* index;
  struct bitmap packed;
  uint64_t expected;
  uint64_t total;
  bool backwards;
};

static bool transport_frame(void* opaque, const struct vp9_play_frame* f) {
  struct transport* t = opaque;
  int64_t start, end;
  uint64_t hit;
  if (f->index != t->expected ||
      !video_index_frame_interval(t->index, f->index, &start, &end) ||
      start != f->timestamp_ns || end < start ||
      !video_index_frame_at_time(t->index, start, &hit) ||
      hit < f->index || (end > start && hit != f->index) ||
      // Packed VP9 (higher profiles, HDR or odd dimensions) also carries
      // an explicit depth. Only AV1 requires it on every implied-codec frame.
      (video_index_is_av1(t->index) && (!f->depth || f->codec != VP9_PLAY_CODEC_IMPLIED)) ||
      (f->codec != VP9_PLAY_CODEC_IMPLIED && !f->depth)) {
    t->probe.failed = true;
    return false;
  }
  t->expected = t->backwards ? (f->index ? f->index : t->total) - 1 : f->index + 1;
#ifdef VIEWER_HAS_AV1
  if (f->depth) {
    if (!av1_store(&t->packed, f)) {
      t->probe.failed = true;
      return false;
    }
    return probe_frame(&t->probe, &t->packed.av1);
  }
#endif
  return probe_frame(&t->probe, f);
}

static bool prime_one(void* opaque, const struct vp9_play_frame* f) {
  bool* done = opaque;
  *done = f->i420 != NULL;
  return false;
}

static int transport_probe(int argc, wchar_t** argv) {
  if (argc != 7) return 2;
  bool reverse = !wcscmp(argv[2], L"reverse");
  bool loop = !wcscmp(argv[2], L"loop");
  bool prepared = !wcscmp(argv[2], L"prepared");
  if (!(reverse || loop || prepared || !wcscmp(argv[2], L"forward"))) return 2;
  unsigned first = parse_positive(argv[3], 5000000);
  unsigned count = parse_positive(argv[4], 1000000);
  unsigned threads = parse_positive(argv[5], 64);
  if (!threads || !count || (!first && wcscmp(argv[3], L"0"))) return 2;
  FILE* file = vp9_open_source(argv[6]);
  if (!file) return 1;
  const char* detail = "No matching presentation.";
  struct video_index* index = NULL;
  struct vp9_video_timing timing = {0};
  video_reverse_cache cache = {0};
  struct transport t = {0};
  int code = 1;
  if (video_build_index(file, &index, NULL, NULL, &detail) != VP9_VIDEO_COMPLETE ||
      !video_index_timing(index, &timing) || first >= timing.count) goto done;
  if (_fseeki64(file, 0, SEEK_SET)) goto done;
  t.index = index;
  t.expected = first;
  t.total = timing.count;
  t.backwards = reverse || loop || prepared;
  t.probe.remaining = count;
  t.probe.hasher = wuffs_sha256__hasher__alloc();
  if (!t.probe.hasher) goto done;
  if (prepared) {
    bool primed = false;
    video_webm_seek_for_reverse(file, threads, index, first, &cache,
                                   prime_one, NULL, &primed, &detail);
    if (!primed || !video_reverse_cache_active(&cache)) goto done;
  }
  if (t.backwards) {
    video_webm_reverse_cached(file, threads, index, first, loop, &cache,
                                 transport_frame, NULL, &t, &detail);
  } else {
    video_webm_remember(file, threads, index, first, &cache, transport_frame, NULL, &t, &detail);
  }
  if (!t.probe.remaining && !t.probe.failed && !ferror(stdout) && !fflush(stdout)) code = 0;
done:
  if (code) fprintf(stderr, "Video transport check failed. %s\n", detail ? detail : "");
  free(t.probe.hasher);
  free(t.probe.bitmap.pixels);
  free(t.packed.pixels);
  video_reverse_cache_clear(&cache);
  video_index_release(index);
  fclose(file);
  return code;
}
