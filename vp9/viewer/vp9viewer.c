#ifndef _WIN32
#error Moonshot requires Win32.
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <inttypes.h>
#include <stdlib.h>
#include <wchar.h>

#include "vp9window.h"
#include "moon-trace.h"
#include "moon-trace.inc"
#include "video-play.h"
#ifdef WUFFS_VIEWER_MKV_AUDIO
#include "mkv-audio.h"
#endif
#include "wuffs-sha256.c"

#include "picture-costs.h"

#ifndef WUFFS_AV1_EXTRACT
#include "color-matrix.h"
#include "hdr-video.h"

static unsigned component(int scaled) {
  if (scaled <= 0) {
    return 0;
  }
  if (scaled >= 255 * 256) {
    return 255;
  }
  return (unsigned)scaled >> 8;
}

static void write_bgra(uint32_t* pixel, unsigned luma, struct matrix m, int r, int g, int b) {
  int y = ((int)luma - m.y_offset) * m.y + 128;
  uint8_t* dst = (uint8_t*)pixel;
  dst[0] = (uint8_t)component(y + b);
  dst[1] = (uint8_t)component(y + g);
  dst[2] = (uint8_t)component(y + r);
  dst[3] = 255;
}

// The conversion of each pair of rows is independent, so bands of rows run
// on the system thread pool with results identical to one pass. A 4K picture
// takes about 20 ms in one pass, more than a 59.94 fps frame interval.
static volatile LONG convert_threads = 1;

void vp9_bitmap_convert_threads(unsigned threads) {
  InterlockedExchange(&convert_threads, (LONG)(threads ? threads : 1));
}

unsigned vp9_bitmap_convert_thread_count(void) {
  return (unsigned)InterlockedCompareExchange(&convert_threads, 0, 0);
}

struct convert_job {
  const uint8_t* i420;
  uint32_t* pixels;
  uint32_t w, h, stride, storage_height;
  struct matrix m;
  uint32_t band_rows;  // Even.
  volatile LONG next_band;
  uint32_t bands;
};

static void convert_band(const struct convert_job* job, uint32_t first_row, uint32_t end_row) {
  uint32_t w = job->w, stride = job->stride;
  struct matrix m = job->m;
  size_t y_size = (size_t)stride * job->storage_height;
  const uint8_t* y = job->i420 + (size_t)first_row * stride;
  const uint8_t* cb = job->i420 + y_size + (size_t)(first_row / 2) * (stride / 2);
  const uint8_t* cr = job->i420 + y_size + y_size / 4 + (size_t)(first_row / 2) * (stride / 2);
  uint32_t* out = job->pixels + (size_t)first_row * w;
  for (uint32_t row = first_row; row < end_row; row += 2) {
    for (size_t pair = 0; pair < w / 2; ++pair) {
      size_t x = 2 * pair;
      int u = cb[pair] - 128;
      int v = cr[pair] - 128;
      int r = v * m.red;
      int g = u * m.green_cb + v * m.green_cr;
      int b = u * m.blue;
      write_bgra(out + x, y[x], m, r, g, b);
      write_bgra(out + x + 1, y[x + 1], m, r, g, b);
      write_bgra(out + w + x, y[stride + x], m, r, g, b);
      write_bgra(out + w + x + 1, y[stride + x + 1], m, r, g, b);
    }
    y += 2 * (size_t)stride;
    cb += stride / 2;
    cr += stride / 2;
    out += 2 * (size_t)w;
  }
}

static void convert_bands(struct convert_job* job) {
  for (;;) {
    LONG band = InterlockedIncrement(&job->next_band) - 1;
    if ((uint32_t)band >= job->bands) return;
    uint32_t first = (uint32_t)band * job->band_rows;
    uint32_t end = first + job->band_rows < job->h ? first + job->band_rows : job->h;
    convert_band(job, first, end);
  }
}

static void CALLBACK convert_work(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK work) {
  (void)instance;
  (void)work;
  convert_bands(context);
}

bool vp9_bitmap_convert(struct bitmap* bitmap, const struct vp9_play_frame* frame) {
  uint32_t w = frame->width;
  uint32_t h = frame->height;
  uint32_t stride = frame->stride;
  uint32_t storage_height = frame->storage_height;
  if (!vp9_play_valid_dimensions(w, h) ||
      ((w | h | stride | storage_height) & 1) || w > stride ||
      h > storage_height) {
    return false;
  }
  size_t count = (size_t)w * h;
  if (count > bitmap->capacity) {
    uint32_t* pixels = realloc(bitmap->pixels, count * sizeof *pixels);
    if (!pixels) {
      return false;
    }
    bitmap->pixels = pixels;
    bitmap->capacity = count;
  }

  struct convert_job job = {
      .i420 = frame->i420, .pixels = bitmap->pixels, .w = w, .h = h, .stride = stride,
      .storage_height = storage_height,
      .m = color_matrix(frame->color_space, frame->color_range != 0)};
  // Bands of at least 64 rows; small pictures stay on this thread.
  uint32_t threads = (uint32_t)convert_threads;
  if (threads > 8) threads = 8;
  uint32_t bands = threads > 1 ? (h + 63) / 64 : 1;
  if (bands > 4 * threads) bands = 4 * threads;
  job.band_rows = ((h + bands - 1) / bands + 1) & ~1u;
  job.bands = (h + job.band_rows - 1) / job.band_rows;
  PTP_WORK work = job.bands > 1 ? CreateThreadpoolWork(convert_work, &job, NULL) : NULL;
  if (work) {
    for (uint32_t i = 1; i < threads && i < job.bands; ++i) SubmitThreadpoolWork(work);
    convert_bands(&job);
    WaitForThreadpoolWorkCallbacks(work, FALSE);
    CloseThreadpoolWork(work);
  } else {
    convert_band(&job, 0, h);
  }
  bitmap->av1 = (struct vp9_play_frame){0};
  bitmap->view_width = bitmap->view_height = 0;
  bitmap->width = w;
  bitmap->height = h;
  bitmap->render_width = frame->render_width ? frame->render_width : w;
  bitmap->render_height = frame->render_height ? frame->render_height : h;
  bitmap->timestamp_ns = frame->timestamp_ns;
  return true;
}

#endif

FILE* vp9_open_source(const wchar_t* path) {
  MS_TRACE(INPUT_OPEN, 0, 0, 0, 0);
#ifdef _MSC_VER
  FILE* file = NULL;
  if (_wfopen_s(&file, path, L"rb")) file = NULL;
#else
  FILE* file = _wfopen(path, L"rb");
#endif
  MS_TRACE(INPUT_OPENED, file != NULL, 0, 0, 0);
  return file;
}

struct probe {
  unsigned remaining;
  wuffs_sha256__hasher* hasher;
  struct bitmap bitmap;
  bool failed;
  bool header;
};

static void print_hash(wuffs_sha256__hasher* hasher) {
  wuffs_base__bitvec256 hash = wuffs_sha256__hasher__checksum_bitvec256(hasher);
  printf("%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "%016" PRIx64,
         hash.elements_u64[3], hash.elements_u64[2],
         hash.elements_u64[1], hash.elements_u64[0]);
}

static bool probe_frame(void* context, const struct vp9_play_frame* frame) {
  MS_TRACE(PROBE_FRAME, frame->index, frame->timestamp_ns, frame->width, frame->height);
  struct probe* probe = context;
  probe->failed = true;
#ifdef VIEWER_HAS_AV1
  if (frame->depth) {
    if (!av1_convert(&probe->bitmap, frame, 0, 0)) return false;
  } else
#endif
  if (!vp9_bitmap_convert(&probe->bitmap, frame)) {
    return false;
  }
  wuffs_sha256__hasher* hasher = probe->hasher;
  size_t hasher_size = sizeof__wuffs_sha256__hasher();
  if (wuffs_sha256__hasher__initialize(hasher, hasher_size, WUFFS_VERSION, 0).repr) {
    return false;
  }

  if (frame->depth) {
    // AV1 planes are tightly packed at the native depth and chroma layout.
    wuffs_sha256__hasher__update(hasher,
        wuffs_base__make_slice_u8((uint8_t*)frame->i420, frame->bytes));
  } else {
    uint32_t width = frame->width;
    uint32_t height = frame->height;
    uint32_t stride = frame->stride;
    uint32_t storage_height = frame->storage_height;
    const uint8_t* start = frame->i420;
    for (unsigned plane = 0; plane < 3; ++plane) {
      for (uint32_t y = 0; y < height; ++y) {
        wuffs_sha256__hasher__update(hasher,
            wuffs_base__make_slice_u8((uint8_t*)start + (size_t)y * stride, width));
      }
      start += (size_t)stride * storage_height;
      if (plane == 0) {
        width /= 2;
        height /= 2;
        stride /= 2;
        storage_height /= 2;
      }
    }
  }
  if (!probe->header) {
    puts(frame->depth
        ? "timestamp_ns\twidth\theight\tcolor_space\tcolor_range\tdepth\tlayout\tplanar_sha256\tbgra_sha256"
        : "timestamp_ns\twidth\theight\tcolor_space\tcolor_range\ti420_sha256\tbgra_sha256");
    probe->header = true;
  }
  printf("%" PRId64 "\t%" PRIu32 "\t%" PRIu32 "\t%" PRIu32 "\t%" PRIu32 "\t",
         frame->timestamp_ns, frame->width, frame->height, frame->color_space,
         frame->color_range);
  if (frame->depth) printf("%u\t%u\t", frame->depth, frame->layout);
  print_hash(hasher);
  if (wuffs_sha256__hasher__initialize(hasher, hasher_size, WUFFS_VERSION, 0).repr) {
    return false;
  }
  wuffs_sha256__hasher__update(hasher, wuffs_base__make_slice_u8(
      (uint8_t*)probe->bitmap.pixels, (size_t)frame->width * frame->height * 4));
  putchar('\t');
  print_hash(hasher);
  putchar('\n');
  probe->failed = false;
  return --probe->remaining != 0 && !ferror(stdout);
}

// --bench FILE START_SECONDS COUNT THREADS CONVERT [WIDTH HEIGHT]: headless decode
// throughput of COUNT pictures from the keyframe at or before START, with
// (CONVERT 1) or without (0) the player's queue copy and BGRA conversion.
// The optional client size uses the same aspect fit as the window. Native
// size otherwise. The UI thread, swap chain and endpoint are not timed.
#ifdef VP9_STAGE_TIMING
extern double vp9_stage_seconds[3];
extern unsigned long long vp9_stage_frames[3];
#endif

struct bench {
  unsigned remaining, count;
  bool convert;
  int client_w, client_h;
  double convert_seconds;
  struct bitmap bitmap;
  LARGE_INTEGER* stamps;
  FILE* frames;  // MOONSHOT_BENCH_FRAMES: one row of costs per picture.
  LARGE_INTEGER left;
};

static bool bench_frame(void* context, const struct vp9_play_frame* frame) {
  struct bench* bench = context;
  LARGE_INTEGER entered;
  QueryPerformanceCounter(&entered);
  double converted_s = 0;
  if (bench->convert) {
    LARGE_INTEGER before, after, frequency;
    QueryPerformanceCounter(&before);
    bool converted;
#ifdef VIEWER_HAS_AV1
    if (frame->depth) {
      // Zero dimensions select the scalar export oracle in av1_convert.
      // Measure the actual player path instead, including its owned copy.
      int tw = (int)frame->width, th = (int)frame->height;
      if (bench->client_w) {
        vp9_fit_viewport(bench->client_w, bench->client_h,
                         frame->render_width ? frame->render_width : frame->width,
                         frame->render_height ? frame->render_height : frame->height, &tw, &th);
      }
      converted = av1_store_output(&bench->bitmap, frame, tw, th, false) &&
                  bench->bitmap.view_width && bench->bitmap.view_height;
    } else
#endif
    converted = vp9_bitmap_convert(&bench->bitmap, frame);
    if (!converted) return false;
    QueryPerformanceCounter(&after);
    QueryPerformanceFrequency(&frequency);
    converted_s = (double)(after.QuadPart - before.QuadPart) / (double)frequency.QuadPart;
    bench->convert_seconds += converted_s;
  }
  QueryPerformanceCounter(&bench->stamps[bench->count++]);
  if (bench->frames && bench->left.QuadPart) {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    fprintf(bench->frames, "%llu\t%lld\t%.7f\t%.7f\n", (unsigned long long)frame->index,
            (long long)frame->timestamp_ns,
            (double)(entered.QuadPart - bench->left.QuadPart) / (double)frequency.QuadPart, converted_s);
  }
  QueryPerformanceCounter(&bench->left);
  return --bench->remaining != 0;
}

static int run_bench(int argc, wchar_t** argv) {
  if (argc != 7 && argc != 9) return 2;
  double start = _wtof(argv[3]);
  unsigned count = (unsigned)_wtoi(argv[4]), threads = (unsigned)_wtoi(argv[5]);
  if (!count || count > INT32_MAX || !threads || threads > 64) return 2;
  struct bench bench = {.remaining = count, .convert = _wtoi(argv[6]) != 0};
  if (argc == 9) {
    bench.client_w = _wtoi(argv[7]);
    bench.client_h = _wtoi(argv[8]);
    if (!bench.convert || bench.client_w <= 0 || bench.client_h <= 0 ||
        bench.client_w > 32768 || bench.client_h > 32768) return 2;
  }
  vp9_bitmap_convert_threads(threads);
  wchar_t* frames_path = NULL;
  size_t frames_length = 0;
  if (!_wdupenv_s(&frames_path, &frames_length, L"MOONSHOT_BENCH_FRAMES") && frames_path &&
      frames_path[0] && !_wfopen_s(&bench.frames, frames_path, L"w") && bench.frames) {
    fputs("index\ttimestamp_ns\tdecode_s\tconvert_s\n", bench.frames);
  }
  free(frames_path);
  bench.stamps = calloc(count + 1, sizeof *bench.stamps);
  FILE* file = vp9_open_source(argv[2]);
  if (!file || !bench.stamps) return 1;
  struct video_index* index = NULL;
  const char* detail = NULL;
  if (video_build_index(file, &index, NULL, NULL, &detail) != VP9_VIDEO_COMPLETE) {
    fprintf(stderr, "Moonshot: %s\n", detail ? detail : "Indexing failed.");
    return 1;
  }
  uint64_t frame = 0, key = 0;
  video_index_frame_at_time(index, (int64_t)(start * 1e9), &frame);
  if (frame && !video_index_adjacent_keyframe(index, frame + 1, false, &key)) key = 0;
  LARGE_INTEGER frequency, begin;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&begin);
  enum vp9_video_result result = video_webm_remember(file, threads, index, key, NULL,
                                                       bench_frame, NULL, &bench, &detail);
  fclose(file);
  video_index_release(index);
  if (bench.frames) fclose(bench.frames);
  free(bench.bitmap.pixels);
  if (bench.count < 2 || (bench.remaining && result != VP9_VIDEO_COMPLETE)) {
    if (detail) fprintf(stderr, "Moonshot: %s\n", detail);
    free(bench.stamps);
    return 1;
  }
  double f = (double)frequency.QuadPart;
  double total = (double)(bench.stamps[bench.count - 1].QuadPart - begin.QuadPart) / f;
  // Exclude the start-up picture: steady rate over the remaining ones.
  double steady = (double)(bench.stamps[bench.count - 1].QuadPart - bench.stamps[0].QuadPart) / f;
  double worst = 1e300;
  unsigned window = bench.count > 61 ? 60 : bench.count - 1;
  for (unsigned i = window; i < bench.count; ++i) {
    double span = (double)(bench.stamps[i].QuadPart - bench.stamps[i - window].QuadPart) / f;
    if (span > 0 && window / span < worst) worst = window / span;
  }
  printf("start_frame=%llu pictures=%u total_s=%.3f steady_fps=%.2f worst_60_fps=%.2f\n",
         (unsigned long long)key, bench.count, total, (bench.count - 1) / steady, worst);
  printf("convert_ms_per_picture=%.3f\n", bench.convert_seconds * 1e3 / bench.count);
#ifdef VP9_STAGE_TIMING
  const char* names[3] = {"tiles_rows_ms", "loop_filter_ms", "single_thread_ms"};
  for (int i = 0; i < 3; ++i) {
    if (vp9_stage_frames[i])
      printf("%s=%.3f frames=%llu\n", names[i], vp9_stage_seconds[i] * 1e3 / vp9_stage_frames[i],
             vp9_stage_frames[i]);
  }
#endif
  if (bench.convert && bench.bitmap.view_width) {
    printf("queue_bgra=%ux%u\n", bench.bitmap.view_width, bench.bitmap.view_height);
  }
  free(bench.stamps);
  return 0;
}

static int run_probe(const wchar_t* path, unsigned threads, unsigned count) {
  vp9_bitmap_convert_threads(threads);
  FILE* file = vp9_open_source(path);
  if (!file) {
    fputs("Moonshot: opening the input failed.\n", stderr);
    return 1;
  }
  struct probe probe = {0};
  probe.remaining = count;
  probe.hasher = wuffs_sha256__hasher__alloc();
  if (!probe.hasher) {
    fclose(file);
    fputs("Moonshot: allocating the probe hasher failed.\n", stderr);
    return 1;
  }
  const char* detail = NULL;
  bool okay = video_webm_remember(file, threads, NULL, 0, NULL,
      probe_frame, NULL, &probe, &detail) == VP9_VIDEO_COMPLETE;
  fclose(file);
  free(probe.hasher);
  free(probe.bitmap.pixels);
  if (!okay && probe.remaining) {
    fprintf(stderr, "Moonshot: %s\n", detail ? detail : "Probe failed.");
    return 1;
  }
  return probe.failed || probe.remaining == count || fflush(stdout) != 0 || ferror(stdout);
}

// --costs FILE THREADS MAX_SHOWN: headless decode without conversion. Every
// coded picture prints "codec type bytes seconds" (picture-costs.h); the
// decoders time themselves, so the display callback costs nothing here.
struct costs_run {
  unsigned remaining;
  unsigned shown;
  uint32_t width, height;
};

static bool costs_frame(void* context, const struct vp9_play_frame* frame) {
  struct costs_run* run = context;
  if (!run->shown++) {
    run->width = frame->width;
    run->height = frame->height;
  }
  return --run->remaining != 0;
}

static int run_costs(int argc, wchar_t** argv) {
  if (argc != 5) return 2;
  unsigned threads = (unsigned)_wtoi(argv[3]);
  struct costs_run run = {.remaining = (unsigned)_wtoi(argv[4])};
  if (!threads || !run.remaining) return 2;
  FILE* file = vp9_open_source(argv[2]);
  if (!file) {
    fputs("Moonshot: opening the input failed.\n", stderr);
    return 1;
  }
  picture_costs_file = stdout;
  const char* detail = NULL;
  enum vp9_video_result result = video_webm_remember(file, threads, NULL, 0, NULL,
      costs_frame, NULL, &run, &detail);
  fclose(file);
  printf("# shown %u width %u height %u result %d\n", run.shown, run.width, run.height,
         (int)result);
  if (result != VP9_VIDEO_COMPLETE && run.remaining) {
    fprintf(stderr, "Moonshot: %s\n", detail ? detail : "Cost run failed.");
    return 1;
  }
  return fflush(stdout) != 0;
}

static unsigned parse_positive(const wchar_t* text, unsigned limit) {
  unsigned value = 0;
  for (; *text; ++text) {
    if (*text < L'0' || *text > L'9') {
      return 0;
    }
    value = 10 * value + (unsigned)(*text - L'0');
    if (value > limit) {
      return 0;
    }
  }
  return value;
}

static int usage(FILE* output, int status) {
  HANDLE handle = GetStdHandle(status ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
  if (!handle || handle == INVALID_HANDLE_VALUE || GetFileType(handle) == FILE_TYPE_UNKNOWN) {
    MessageBoxW(NULL, L"Open a file with O or drop a video or audio file onto the window.\n"
        L"Space pauses. Tap comma or period to step, or hold to play.\n"
        L"G seeks. L toggles looping. R toggles fractional refresh matching.\n"
#ifdef VIEWER_VIDEO_TRACKS
        L"V cycles video tracks. B cycles coded views. Hold Shift to go back.\n"
#endif
        L"A cycles audio tracks. S cycles subtitles.\n"
        L"Up, Down or the mouse wheel adjust volume. M toggles mute.\n--no-settings skips loading and saving mute, volume and loop.\n"
        L"I shows frame information. D opens diagnostics. E saves a PNG.\n\n"
        L"--flight-log FILE records timing and media structure to a new compressed file.\n"
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
        L"Audio levels appear above the timeline. --no-waveform hides them.\n"
#endif
#ifdef WUFFS_VIEWER_AVC
        L"--strict-seek verifies Matroska Cluster boundaries before jumping.\n"
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
        L"--exact-aac-seek uses full Matroska AAC history. Default local restarts can change samples and timing.\n"
#endif
        L"Other options: --threads N, --ahead 2..12, --probe N, --count, --diagnose, --trace FILE, --match-refresh, --ordered-chapters, --no-ordered-chapters, --gdi, --uncapped.",
        status ? L"Unrecognized or incomplete Moonshot arguments" : L"Moonshot",
        MB_OK | (status ? MB_ICONERROR : MB_ICONINFORMATION));
    return status;
  }
  fputs("Usage: Moonshot [--threads 1..64] [--ahead 2..12] [--match-refresh | --uncapped] [--ordered-chapters | --no-ordered-chapters] "
#ifdef WUFFS_VIEWER_MKV_AUDIO
        "[--local-aac-seek | --exact-aac-seek] "
#endif
#ifdef WUFFS_VIEWER_AVC
        "[--strict-seek] "
#endif
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
        "[--waveform | --no-waveform] "
#endif
        "[--flight-log FILE] [--no-settings] [--probe FRAME_COUNT | --count] [INPUT]\n"
        "Press O to open a video or audio file, or drop one onto the window.\n"
        "Space pauses or resumes. Tap , or . to step while paused, or hold to play.\n"
        "G seeks. L toggles looping. R toggles fractional refresh matching.\n"
#ifdef VIEWER_VIDEO_TRACKS
        "V cycles video tracks. B cycles coded views. Hold Shift to go back.\n"
#endif
        "A cycles audio tracks. S cycles subtitles.\n"
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
        "Audio levels appear above the timeline. --no-waveform hides them.\n"
#endif
        "Up, Down or the mouse wheel adjust volume. M toggles mute.\n--no-settings skips loading and saving mute, volume and loop.\n"
        "I toggles frame information. D opens diagnostics. E exports PNG. Escape or Q closes the window.\n"
        "--probe prints hashes for up to FRAME_COUNT frames without opening a window.\n"
        "--count prints the track's declared visible frame count.\n"
        "--diagnose writes a summary when stderr is redirected.\n"
        "--trace FILE saves frame timing and available DXGI feedback when the viewer closes.\n"
        "--flight-log FILE streams compressed timing and media structure to a new file.\n"
        "Matroska playback automatically checks for an indexed default ordered edition.\n"
        "--ordered-chapters requires a complete chapter scan and refuses invalid or unavailable links.\n"
        "--no-ordered-chapters plays the original file alone.\n"
#ifdef WUFFS_VIEWER_AVC
        "--strict-seek verifies Matroska Cluster boundaries before jumping.\n"
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
        "--exact-aac-seek uses full Matroska AAC history. Default local restarts can change samples and timing.\n"
#endif
        "--gdi uses the compatibility renderer.\n"
        "--uncapped benchmarks video without media pacing or audio.\n"
        "--test-index-delay MS holds the frame index back (tests of seeking before it).\n"
        "--seek-test FILE PICTURES [--no-index] [--reference] [--no-restart-check]\n"
        "  [--repeat] SECONDS...\n"
        "  compares seeks by time through Cues with indexed seeks (and with a decode from\n"
        "  the first picture) by picture hashes, headless.\n",
        output);
#ifndef WUFFS_VP9_VIEWER_NATIVE_AUDIO
  fputs("This build plays video only.\n", output);
#endif
  return status;
}

#include "video-transport.inc"

// --colour N INPUT: the effective colour description and HDR metadata of
// the first N pictures, one line each (hdr.md section 2), for comparison
// with ffprobe. No pixels are converted or written.
struct colour_probe {
  unsigned remaining;
};

static bool colour_frame(void* context, const struct vp9_play_frame* f) {
  struct colour_probe* probe = context;
  const struct vp9_hdr_metadata* h = &f->hdr;
  printf("%" PRIu64 "\t%" PRId64 "\ttransfer=%" PRIu32 "\tprimaries=%" PRIu32
         "\tmatrix=%" PRIu32 "\tspace=%" PRIu32 "\trange=%" PRIu32 "\tdepth=%" PRIu32,
         f->index, f->timestamp_ns, f->transfer, f->primaries, f->matrix, f->color_space,
         f->color_range, f->depth);
  if (h->has_primaries) {
    printf("\tprimaries_xy=%u,%u,%u,%u,%u,%u,%u,%u",
           h->primary_x[0], h->primary_y[0], h->primary_x[1], h->primary_y[1],
           h->primary_x[2], h->primary_y[2], h->white_x, h->white_y);
  }
  if (h->has_luminance) {
    printf("\tluminance=%" PRIu32 ",%" PRIu32, h->max_luminance, h->min_luminance);
  }
  if (h->has_light) printf("\tlight=%u,%u", h->max_cll, h->max_fall);
  if (f->container_colour) fputs("\tcontainer_colour=1", stdout);
  putchar('\n');
  return --probe->remaining != 0 && !ferror(stdout);
}

static int colour_probe(int argc, wchar_t** argv) {
  unsigned count = argc == 4 ? parse_positive(argv[2], 1000000) : 0;
  if (!count) {
    fputs("Usage: Moonshot --colour FRAME_COUNT INPUT\n", stderr);
    return 2;
  }
  FILE* file = vp9_open_source(argv[3]);
  if (!file) {
    fputs("Moonshot: opening the input failed.\n", stderr);
    return 1;
  }
  struct colour_probe probe = {count};
  const char* detail = NULL;
  bool okay = video_webm_remember(file, 1, NULL, 0, NULL, colour_frame, NULL, &probe,
                                  &detail) == VP9_VIDEO_COMPLETE;
  fclose(file);
  if (!okay && probe.remaining) {
    fprintf(stderr, "Moonshot: %s\n", detail ? detail : "Probe failed.");
    return 1;
  }
  return probe.remaining == count || fflush(stdout) != 0;
}

// --seek-test FILE PICTURES [--no-index] [--reference] SECONDS...: headless seeks by time,
// each in seconds after the first picture. Prints the time to the first
// possible seek, each provisional (Cue) seek's latency and picture hashes,
// then, unless --no-index, the index time and the same seeks through the
// index, and whether their pictures match (--reference: also with the same
// pictures of one decode from the first picture). Prints no path or picture.
struct seek_capture {
  wuffs_sha256__hasher* hasher;
  unsigned wanted, got;
  uint64_t first_index;
  int64_t first_pts;
  uint64_t hash[64];
  LARGE_INTEGER first_at;
  struct viewer_seek_info info;
};

static bool seek_hash(wuffs_sha256__hasher* hasher, const struct vp9_play_frame* frame,
                      uint64_t* out) {
  if (wuffs_sha256__hasher__initialize(hasher, sizeof__wuffs_sha256__hasher(), WUFFS_VERSION,
                                       0).repr) {
    return false;
  }
  if (frame->depth) {
    wuffs_sha256__hasher__update(hasher,
        wuffs_base__make_slice_u8((uint8_t*)frame->i420, frame->bytes));
  } else {
    uint32_t width = frame->width, height = frame->height;
    uint32_t stride = frame->stride, storage_height = frame->storage_height;
    const uint8_t* start = frame->i420;
    for (unsigned plane = 0; plane < 3; ++plane) {
      for (uint32_t y = 0; y < height; ++y) {
        wuffs_sha256__hasher__update(hasher,
            wuffs_base__make_slice_u8((uint8_t*)start + (size_t)y * stride, width));
      }
      start += (size_t)stride * storage_height;
      if (plane == 0) width /= 2, height /= 2, stride /= 2, storage_height /= 2;
    }
  }
  wuffs_base__bitvec256 hash = wuffs_sha256__hasher__checksum_bitvec256(hasher);
  *out = hash.elements_u64[3];
  return true;
}

static bool seek_capture_frame(void* context, const struct vp9_play_frame* frame) {
  struct seek_capture* c = context;
  if (frame->skipped) return true;
  if (!c->got) {
    c->first_index = frame->index;
    c->first_pts = frame->timestamp_ns;
    QueryPerformanceCounter(&c->first_at);
  }
  uint64_t hash;
  if (!seek_hash(c->hasher, frame, &hash)) return false;
  c->hash[c->got++] = hash;
  return c->got < c->wanted;
}

// --seek-test --reference: every picture's hash, decoding from the first.
struct seek_reference {
  wuffs_sha256__hasher* hasher;
  uint64_t* hash;
  size_t got, capacity;
};

static bool seek_reference_frame(void* context, const struct vp9_play_frame* frame) {
  struct seek_reference* r = context;
  if (frame->skipped || r->got >= r->capacity || frame->index != r->got) return false;
  return seek_hash(r->hasher, frame, &r->hash[r->got++]);
}

static double seek_ms(LARGE_INTEGER from, LARGE_INTEGER to) {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  return (double)(to.QuadPart - from.QuadPart) * 1e3 / (double)f.QuadPart;
}

static void seek_print(const struct seek_capture* c) {
  printf(" first_pts=%" PRId64 " pictures=%u hashes=", c->first_pts, c->got);
  for (unsigned i = 0; i < c->got; ++i) printf("%s%016" PRIx64, i ? "," : "", c->hash[i]);
  printf("\n");
}

extern bool avc_play_restart_checks;  // avc-play.h
extern volatile long avc_play_check_passes, avc_play_marking_reads;
extern volatile long av1_play_hidden_keys, av1_play_shown_existing, av1_play_forward_anchors;  // av1-play.c

static int run_seek_test(int argc, wchar_t** argv, unsigned threads) {
  if (argc < 5) return 2;
  unsigned pictures = parse_positive(argv[3], 64);
  bool use_index = true;
  int first_time = 4;
  if (!wcscmp(argv[4], L"--no-index")) use_index = false, ++first_time;
  bool reference = first_time < argc && !wcscmp(argv[first_time], L"--reference");
  first_time += reference;
  if (first_time < argc && !wcscmp(argv[first_time], L"--no-restart-check")) {
    avc_play_restart_checks = false;
    ++first_time;
  }
  bool repeat = first_time < argc && !wcscmp(argv[first_time], L"--repeat");
  first_time += repeat;
  unsigned repeat_passes = 0, repeat_same = 0, repeat_count = 0;
  int times = argc - first_time;
  if (!pictures || times <= 0 || times > 256) return 2;
  struct seek_capture* provisional = calloc((size_t)times, sizeof(*provisional));
  wuffs_sha256__hasher* hasher = wuffs_sha256__hasher__alloc();
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  FILE* file = vp9_open_source(argv[2]);
  if (!file || !provisional || !hasher) return 1;
  struct video_seek_table* table = video_seek_prepare(file, NULL, NULL);
  QueryPerformanceCounter(&t1);
  int64_t first_pts, end_pts;
  video_seek_span(table, &first_pts, &end_pts);
  printf("seek_table=%d prepare_ms=%.1f first_pts=%" PRId64 " end_pts=%" PRId64 "\n",
         table != NULL, seek_ms(t0, t1), first_pts, end_pts);
  for (int i = 0; table && i < times; ++i) {
    int64_t at = first_pts + (int64_t)(_wtof(argv[first_time + i]) * 1e9);
    struct seek_capture* c = &provisional[i];
    *c = (struct seek_capture){.hasher = hasher, .wanted = pictures};
    const char* detail = NULL;
    _fseeki64(file, 0, SEEK_SET);
    long first_before = avc_play_check_passes;
    QueryPerformanceCounter(&t0);
    enum vp9_video_result result = video_seek_time(file, threads, table, at, 0, &c->info,
        seek_capture_frame, NULL, c, &detail);
    QueryPerformanceCounter(&t1);
    static const char* const kinds[] = {"unchecked", "idr", "sei", "strict", "first", "irap"};
    printf("provisional t=%ls result=%d restart=%s kind=%s back=%u sei=%x first_ms=%.1f"
           " total_ms=%.1f", argv[first_time + i], result == VP9_VIDEO_COMPLETE || c->got == pictures,
           c->info.proven ? "proven" : "unverified", kinds[c->info.restart_kind % (sizeof kinds / sizeof kinds[0])],
           c->info.steps_back, c->info.recovery_sei,
           c->got ? seek_ms(t0, c->first_at) : -1.0, seek_ms(t0, t1));
    seek_print(c);
    if (result != VP9_VIDEO_COMPLETE && c->got != pictures && detail) {
      printf("provisional detail t=%ls %s\n", argv[first_time + i], detail);
    }
    if (repeat) {
      // The same seek again: cached restart verdicts, no check pass.
      struct seek_capture again = {.hasher = hasher, .wanted = pictures};
      long before = avc_play_check_passes;
      _fseeki64(file, 0, SEEK_SET);
      video_seek_time(file, threads, table, at, 0, &again.info, seek_capture_frame, NULL, &again,
                      &detail);
      unsigned passes = (unsigned)(avc_play_check_passes - before);
      bool same = again.got == c->got && !memcmp(again.hash, c->hash, c->got * sizeof(c->hash[0]));
      repeat_passes += passes, repeat_same += same, ++repeat_count;
      printf("repeat provisional t=%ls first_passes=%ld passes=%u %s\n", argv[first_time + i],
             before - first_before, passes, same ? "same" : "differs");
    }
  }
  int status = 0;
  if (use_index) {
    struct video_index* index = NULL;
    const char* detail = NULL;
    _fseeki64(file, 0, SEEK_SET);
    QueryPerformanceCounter(&t0);
    av1_play_hidden_keys = av1_play_shown_existing = av1_play_forward_anchors = 0;  // The index scan's own.
    enum vp9_video_result result = video_build_index(file, &index, NULL, NULL, &detail);
    QueryPerformanceCounter(&t1);
    struct vp9_video_timing timing = {0};
    if (result == VP9_VIDEO_COMPLETE) video_index_timing(index, &timing);
    printf("index result=%d index_ms=%.1f count=%" PRIu64 " first_pts=%" PRId64
           " end_pts=%" PRId64 "\n", result == VP9_VIDEO_COMPLETE, seek_ms(t0, t1),
           timing.count, timing.first_pts_ns, timing.end_pts_ns);
    if (result != VP9_VIDEO_COMPLETE) {
      printf("index detail=%s\n", detail ? detail : "none");
      status = 3;
    }
    if (av1_play_hidden_keys || av1_play_shown_existing) {
      printf("av1 hidden_keys=%ld shown_existing=%ld forward_anchors=%ld\n", av1_play_hidden_keys,
             av1_play_shown_existing, av1_play_forward_anchors);
    }
    unsigned equal = 0, compared = 0, proven = 0, checked_equal = 0, differs = 0;
    // The player's index-arrival decision for strict seeks by time
    // (video_index_restart_held): held means a re-seek through the index.
    for (int i = 0; index && table && i < times; ++i) {
      if (provisional[i].info.restart_kind != VIEWER_RESTART_STRICT || provisional[i].info.proven) continue;
      int64_t at = timing.first_pts_ns + (int64_t)(_wtof(argv[first_time + i]) * 1e9);
      bool held = false;
      long before = avc_play_marking_reads;
      bool answered = video_index_restart_held(index, file, at, &held, NULL, NULL);
      printf("redecide t=%ls %s marking_reads=%ld\n", argv[first_time + i],
             !answered ? "unanswered" : held ? "reseek" : "keep", avc_play_marking_reads - before);
    }
    unsigned ref_equal = 0, ref_compared = 0;
    struct seek_reference ref = {.hasher = hasher};
    if (reference && index && timing.count && timing.count < (1u << 24)) {
      // The pictures of a decode from the first picture: no restart at all.
      ref.capacity = (size_t)timing.count;
      ref.hash = calloc(ref.capacity, sizeof(uint64_t));
      _fseeki64(file, 0, SEEK_SET);
      if (ref.hash) {
        video_webm_remember(file, threads, index, 0, NULL, seek_reference_frame, NULL, &ref,
                            &detail);
      }
      printf("reference pictures=%zu of %" PRIu64 "\n", ref.got, timing.count);
    }
    for (int i = 0; index && i < times; ++i) {
      int64_t at = timing.first_pts_ns + (int64_t)(_wtof(argv[first_time + i]) * 1e9);
      uint64_t frame = 0;
      struct seek_capture c = {.hasher = hasher, .wanted = pictures};
      _fseeki64(file, 0, SEEK_SET);
      long first_before = avc_play_check_passes, reads_before = avc_play_marking_reads;
      QueryPerformanceCounter(&t0);
      if (video_index_frame_at_time(index, at, &frame)) {
        video_webm_remember(file, threads, index, frame, NULL, seek_capture_frame, NULL, &c,
                            &detail);
      }
      QueryPerformanceCounter(&t1);
      printf("indexed t=%ls frame=%" PRIu64 " marking_reads=%ld first_ms=%.1f total_ms=%.1f",
             argv[first_time + i], frame, avc_play_marking_reads - reads_before,
             c.got ? seek_ms(t0, c.first_at) : -1.0, seek_ms(t0, t1));
      seek_print(&c);
      if (repeat) {
        struct seek_capture again = {.hasher = hasher, .wanted = pictures};
        long before = avc_play_check_passes;
        _fseeki64(file, 0, SEEK_SET);
        video_webm_remember(file, threads, index, frame, NULL, seek_capture_frame, NULL, &again,
                            &detail);
        unsigned passes = (unsigned)(avc_play_check_passes - before);
        bool same = again.got == c.got && !memcmp(again.hash, c.hash, c.got * sizeof(c.hash[0]));
        repeat_passes += passes, repeat_same += same, ++repeat_count;
        printf("repeat indexed t=%ls first_passes=%ld passes=%u %s\n", argv[first_time + i],
               before - first_before, passes, same ? "same" : "differs");
      }
      uint64_t restart = 0;
      if (table && video_index_restart_offset(index, at, &restart)) {
        // The check the player makes when the index arrives.
        bool same_restart = restart == provisional[i].info.restart_offset;
        proven += provisional[i].info.proven;
        checked_equal += same_restart;
        differs += !same_restart;
        printf("check t=%ls %s %s\n", argv[first_time + i],
               provisional[i].info.proven ? "proven" : "unverified",
               same_restart ? "equal" : "differs");
      }
      if (table) {
        ++compared;
        bool same = c.got == provisional[i].got && c.got &&
                    !memcmp(c.hash, provisional[i].hash, c.got * sizeof(c.hash[0]));
        equal += same;
        if (!same) printf("MISMATCH t=%ls\n", argv[first_time + i]);
      }
      // MP4 has no provisional table but can still check its indexed
      // starts against uninterrupted output. Require the complete window.
      if (ref.hash) {
        ++ref_compared;
        bool same_ref = c.got && frame + c.got <= ref.got &&
                        (c.got == pictures || frame + c.got == timing.count) &&
                        !memcmp(c.hash, ref.hash + frame, c.got * sizeof(c.hash[0]));
        ref_equal += same_ref;
        printf("reference t=%ls %s\n", argv[first_time + i], same_ref ? "equal" : "differs");
      }
    }
    // Keyframe arrows before the index: the adjacent Cue point's picture
    // must be the index's adjacent keyframe, from the picture at each time.
    unsigned cue_equal = 0, cue_compared = 0;
    for (int i = 0; index && table && i < times; ++i) {
      int64_t at = timing.first_pts_ns + (int64_t)(_wtof(argv[first_time + i]) * 1e9);
      uint64_t frame = 0;
      int64_t pts = 0, end = 0;
      if (!video_index_frame_at_time(index, at, &frame) ||
          !video_index_frame_interval(index, frame, &pts, &end)) continue;
      for (int next = 0; next < 2; ++next) {
        uint64_t key = 0, by_cue = 0;
        int64_t cue = 0;
        bool indexed = video_index_adjacent_keyframe(index, frame, next, &key);
        bool cued = video_seek_adjacent_cue(table, pts, next, &cue) &&
                    video_index_frame_at_time(index, cue, &by_cue);
        bool same = indexed == cued && (!indexed || key == by_cue);
        ++cue_compared;
        cue_equal += same;
        if (!same) {
          printf("cue key t=%ls %s index=%d:%" PRIu64 " cue=%d:%" PRIu64 "\n", argv[first_time + i],
                 next ? "next" : "previous", indexed, key, cued, by_cue);
        }
      }
    }
    if (table) printf("cue_keys equal=%u/%u\n", cue_equal, cue_compared);
    // Step back from a seek's own picture before the index: a seek by time
    // to just before its time must show the index's previous picture.
    unsigned back_equal = 0, back_compared = 0;
    for (int i = 0; index && table && i < times; ++i) {
      uint64_t frame = 0;
      if (!provisional[i].got || !video_index_frame_at_time(index, provisional[i].first_pts, &frame) ||
          !frame) continue;
      struct seek_capture before = {.hasher = hasher, .wanted = 1};
      struct seek_capture indexed = {.hasher = hasher, .wanted = 1};
      _fseeki64(file, 0, SEEK_SET);
      video_seek_time(file, threads, table, provisional[i].first_pts - 1, 0, &before.info,
                      seek_capture_frame, NULL, &before, &detail);
      _fseeki64(file, 0, SEEK_SET);
      video_webm_remember(file, threads, index, frame - 1, NULL, seek_capture_frame, NULL, &indexed,
                          &detail);
      bool same = before.got && indexed.got && before.hash[0] == indexed.hash[0];
      ++back_compared;
      back_equal += same;
      if (!same) printf("step back t=%ls differs\n", argv[first_time + i]);
    }
    if (table) printf("step_back equal=%u/%u\n", back_equal, back_compared);
    printf("checks proven=%u unverified=%u restart_equal=%u restart_differs=%u\n", proven,
           compared - proven, checked_equal, differs);
    printf("equal=%u/%u\n", equal, compared);
    if (equal != compared) status = 3;
    if (ref.hash) {
      printf("reference_equal=%u/%u\n", ref_equal, ref_compared);
      if (!ref_compared || ref_equal != ref_compared || ref.got != ref.capacity) status = 3;
      free(ref.hash);
    } else if (reference) {
      fputs("reference decode unavailable\n", stderr);
      status = 3;
    }
    video_index_release(index);
  }
  if (repeat) {
    printf("repeat passes=%u same=%u/%u\n", repeat_passes, repeat_same, repeat_count);
    if (repeat_same != repeat_count || repeat_passes) status = 3;
  }
  video_seek_release(table);
  fclose(file);
  free(hasher);
  free(provisional);
  return status || fflush(stdout) != 0;
}

static int count_video(const wchar_t* path) {
  FILE* file = vp9_open_source(path);
  if (!file) {
    fputs("Moonshot: opening input failed.\n", stderr);
    return 1;
  }
  uint64_t presentations = 0;
  const char* message = NULL;
  enum vp9_video_result result = video_count_video(file, &presentations, NULL, NULL, &message);
  fclose(file);
  if (result != VP9_VIDEO_COMPLETE) {
    fprintf(stderr, "Moonshot: %s\n", message ? message : "Count failed.");
    return 1;
  }
  return printf("%" PRIu64 "\n", presentations) < 0 || fflush(stdout) != 0;
}

int wmain(int argc, wchar_t** argv) {
  if (argc > 1 && !wcscmp(argv[1], L"--seek-test")) {
    vp9_bitmap_convert_threads(1);
    return run_seek_test(argc, argv, 8);
  }
  if (argc > 1 && !wcscmp(argv[1], L"--colour")) return colour_probe(argc, argv);
  if (argc > 1 && !wcscmp(argv[1], L"--transport")) return transport_probe(argc, argv);
  if (argc > 1 && !wcscmp(argv[1], L"--bench")) return run_bench(argc, argv);
  if (argc > 1 && !wcscmp(argv[1], L"--costs")) return run_costs(argc, argv);
  unsigned ahead = 0;
  unsigned threads = 0;
  unsigned probe = 0;
  bool count = false;
  bool diagnose = false;
  bool no_settings = false;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  extern bool vp9_wave_requested;
  bool waveform_option = false, waveform = true;
#endif
  bool match_refresh = false;
  bool force_gdi = false;
  enum vp9_chapter_mode ordered_chapters = CHAPTERS_AUTO;
  bool uncapped = false;
  bool local_aac_seek = false;
  bool exact_aac_seek = false;
  bool strict_seek = false;
  const wchar_t* trace_path = NULL;
  const wchar_t* flight_path = NULL;
  const wchar_t* path = NULL;
  for (int i = 1; i < argc; ++i) {
    if (!wcscmp(argv[i], L"--help")) {
      return usage(stdout, 0);
    }
    if (!threads && !wcscmp(argv[i], L"--threads") && i + 1 < argc) {
      threads = parse_positive(argv[++i], 64);
      if (!threads) {
        return usage(stderr, 2);
      }
    } else if (!ahead && !wcscmp(argv[i], L"--ahead") && i + 1 < argc) {
      ahead = parse_positive(argv[++i], 12);
      if (ahead < 2) return usage(stderr, 2);
    } else if (!probe && !wcscmp(argv[i], L"--probe") && i + 1 < argc) {
      probe = parse_positive(argv[++i], 1000000);
      if (!probe) {
        return usage(stderr, 2);
      }
    } else if (!count && !wcscmp(argv[i], L"--count")) {
      count = true;
    } else if (!diagnose && !wcscmp(argv[i], L"--diagnose")) {
      diagnose = true;
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
    } else if (!waveform_option &&
               (!wcscmp(argv[i], L"--waveform") || !wcscmp(argv[i], L"--no-waveform"))) {
      waveform_option = true;
      waveform = !wcscmp(argv[i], L"--waveform");
#endif
    } else if (!no_settings && !wcscmp(argv[i], L"--no-settings")) {
      no_settings = true;
    } else if (!match_refresh && !wcscmp(argv[i], L"--match-refresh")) {
      match_refresh = true;
#ifdef WUFFS_VIEWER_AVC
    } else if (!strict_seek && !wcscmp(argv[i], L"--strict-seek")) {
      strict_seek = true;
#endif
#ifdef WUFFS_VIEWER_MKV_AUDIO
    } else if (!exact_aac_seek && !local_aac_seek && !wcscmp(argv[i], L"--local-aac-seek")) {
      local_aac_seek = true;
    } else if (!exact_aac_seek && !local_aac_seek && !wcscmp(argv[i], L"--exact-aac-seek")) {
      exact_aac_seek = true;
#endif
#ifdef WUFFS_VIEWER_AV1
    } else if (ordered_chapters == CHAPTERS_AUTO && !wcscmp(argv[i], L"--ordered-chapters")) {
      ordered_chapters = CHAPTERS_STRICT;
    } else if (ordered_chapters == CHAPTERS_AUTO && !wcscmp(argv[i], L"--no-ordered-chapters")) {
      ordered_chapters = CHAPTERS_OFF;
#endif
    } else if (!force_gdi && !wcscmp(argv[i], L"--gdi")) {
      force_gdi = true;
    } else if (!uncapped && !wcscmp(argv[i], L"--uncapped")) {
      uncapped = true;
    } else if (!vp9_test_index_delay_ms && !wcscmp(argv[i], L"--test-index-delay") && i + 1 < argc) {
      vp9_test_index_delay_ms = parse_positive(argv[++i], 3600000);
      if (!vp9_test_index_delay_ms) return usage(stderr, 2);
    } else if (!trace_path && !wcscmp(argv[i], L"--trace") &&
               i + 1 < argc && argv[i + 1][0] != L'-' && argv[i + 1][0]) {
      trace_path = argv[++i];
    } else if (!flight_path && !wcscmp(argv[i], L"--flight-log") &&
               i + 1 < argc && argv[i + 1][0] != L'-' && argv[i + 1][0]) {
      flight_path = argv[++i];
    } else if (!path && argv[i][0] != L'-') {
      path = argv[i];
    } else {
      return usage(stderr, 2);
    }
  }
#if defined(WUFFS_VP9_VIEWER_NATIVE_AUDIO) && defined(WUFFS_VIEWER_WAVE)
  if (waveform_option && (uncapped || probe || count)) return usage(stderr, 2);
  vp9_wave_requested = waveform && !uncapped && !probe && !count;
#endif
  if (((local_aac_seek || exact_aac_seek || strict_seek) && (uncapped || probe || count)) ||
      (ahead && (uncapped || probe || count)) || (uncapped && match_refresh) || (probe && count) || ((probe || count) &&
        (!path || diagnose || trace_path || match_refresh || force_gdi || uncapped || ordered_chapters != CHAPTERS_AUTO))) {
    return usage(stderr, 2);
  }
  if (!threads) {
    DWORD_PTR mask = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &mask, &system)) {
      while (mask && threads < 64) { mask &= mask - 1; ++threads; }
    }
    if (!threads) threads = 1;
  }
  if (flight_path && !ms_trace_open(flight_path)) {
    if (count || probe) fputs("Moonshot could not create the flight log.\n", stderr);
    else vp9_startup_error(L"Could not create the flight log. Choose a new writable file.");
    return 1;
  }
  MS_TRACE(PLAYER_START, threads, ahead, count, probe);
#if defined(__clang__)
  MS_TRACE(BUILD_CLANG, 0, 3, 2, __clang_major__);
#elif defined(_MSC_VER)
  MS_TRACE(BUILD_MSVC, 0, 3, 2, _MSC_VER);
#endif
  MS_TRACE(PLAYER_OPTIONS, strict_seek, exact_aac_seek, force_gdi, match_refresh);
#ifdef WUFFS_VIEWER_MKV_AUDIO
  // Interactive Matroska playback can restart eligible AAC-LC near the
  // requested time. Keep probes and non-player callers exact by default.
  mkv_audio_set_local_aac_seek(!count && !probe && !uncapped && !exact_aac_seek);
#endif
#ifdef WUFFS_VIEWER_AVC
  video_seek_set_strict(strict_seek);
#endif
  int result = count ? count_video(path) : probe ? run_probe(path, threads, probe) :
      vp9_show_window(path, threads, diagnose, trace_path, match_refresh, force_gdi, uncapped,
                      ahead, ordered_chapters, no_settings);
  if (flight_path) {
    MS_TRACE(PLAYER_EXIT, result, ms_trace_dropped(), 0, 0);
    ms_trace_close();
    if (ms_trace_status() != MS_TRACE_COMPLETE || ms_trace_dropped()) {
      fprintf(stderr, "Moonshot flight log incomplete (status %u, %" PRIu64 " events lost).\n",
              (unsigned)ms_trace_status(), ms_trace_dropped());
      if (!result) result = 1;
    }
  }
  return result;
}
