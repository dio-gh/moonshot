// Test-only profiler for h264_host.c, compiled in with -DH264_HOST_PROF
// (Windows only). A sampler thread suspends each decoding thread about once a
// millisecond and records its instruction pointer with the picture it is
// decoding and whether it waits for reference rows. Every picture also gets
// its wall time, its thread's cycle count and its time waiting for
// references. At h264_host_free both tables go to the files named by the
// environment variable H264_PROF_OUT plus ".pics.tsv" and ".samples.tsv";
// instruction pointers are resolved to source lines with dbghelp, so the
// build needs -g. Only numbers and code locations are written.

#include <dbghelp.h>
#include <intrin.h>
#include <stdio.h>

enum { PROF_THREADS = 3 * THREADS_MAX, PROF_SAMPLES_MAX = 1 << 23, PROF_PICS_MAX = 1 << 20 };

typedef struct {
  int64_t seq;
  uint64_t rip;
  uint8_t state;  // 0 decoding, 1 waiting for reference rows.
} prof_sample;

typedef struct {
  int64_t seq;
  int64_t start_ns, end_ns, queued_ns, refwait_ns;
  uint64_t cycles;
  unsigned refwaits, nslices, types, inflight, rows_aligned;
  int slot;
} prof_pic;

static struct {
  HANDLE thread[PROF_THREADS];
  volatile int64_t seq[PROF_THREADS];  // -1 when idle.
  volatile LONG state[PROF_THREADS];
  int64_t wait_start[PROF_THREADS];
  uint64_t cycles_start[PROF_THREADS];
  unsigned nthreads;
  HANDLE sampler;
  volatile LONG quit;
  prof_sample* samples;
  size_t nsamples;
  prof_pic* pics;
  volatile LONG npics;
  bool on;
  uint64_t tsc0;
  int64_t ns0;
} prof;

static DWORD WINAPI prof_sampler(LPVOID argument) {
  (void)argument;
  HANDLE timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
  if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
  LARGE_INTEGER due;
  due.QuadPart = -10000;  // 1 ms.
  SetWaitableTimer(timer, &due, 1, NULL, NULL, FALSE);
  while (!prof.quit) {
    WaitForSingleObject(timer, INFINITE);
    for (unsigned i = 0; i < prof.nthreads && prof.nsamples < PROF_SAMPLES_MAX; ++i) {
      int64_t seq = prof.seq[i];
      if (seq < 0 || !prof.thread[i]) continue;
      if (SuspendThread(prof.thread[i]) == (DWORD)-1) continue;
      CONTEXT c;
      memset(&c, 0, sizeof(c));
      c.ContextFlags = CONTEXT_CONTROL;
      if (GetThreadContext(prof.thread[i], &c)) {
        prof_sample* s = &prof.samples[prof.nsamples++];
        s->seq = prof.seq[i];
        s->rip = c.Rip;
        s->state = (uint8_t)prof.state[i];
      }
      ResumeThread(prof.thread[i]);
    }
  }
  CloseHandle(timer);
  return 0;
}

static void prof_create(h264_host* h) {
  prof.on = getenv("H264_PROF_OUT") != NULL;
  if (!prof.on) return;
  prof.samples = calloc(PROF_SAMPLES_MAX, sizeof(prof_sample));
  prof.pics = calloc(PROF_PICS_MAX, sizeof(prof_pic));
  prof.nthreads = h->nworkers;
  for (unsigned i = 0; i < PROF_THREADS; ++i) prof.seq[i] = -1;
  for (unsigned i = 0; i < h->nworkers; ++i) {
    HANDLE t = h->nworkers > 1 ? h->workers[i].thread : GetCurrentThread();
    DuplicateHandle(GetCurrentProcess(), t, GetCurrentProcess(), &prof.thread[i], 0, FALSE, DUPLICATE_SAME_ACCESS);
  }
  for (unsigned i = 0; i < h->nworkers; ++i) {
    if (h->workers[i].db) {
      DuplicateHandle(GetCurrentProcess(), h->workers[i].db->thread, GetCurrentProcess(), &prof.thread[h->nworkers + i],
                      0, FALSE, DUPLICATE_SAME_ACCESS);
      prof.nthreads = 2 * h->nworkers;
    }
    if (h->workers[i].rc) {
      DuplicateHandle(GetCurrentProcess(), h->workers[i].rc->thread, GetCurrentProcess(),
                      &prof.thread[2 * h->nworkers + i], 0, FALSE, DUPLICATE_SAME_ACCESS);
      prof.nthreads = 3 * h->nworkers;
    }
  }
  prof.tsc0 = __rdtsc();
  prof.ns0 = host_now_ns();
  prof.sampler = CreateThread(NULL, 0, prof_sampler, NULL, 0, NULL);
  SetThreadPriority(prof.sampler, THREAD_PRIORITY_TIME_CRITICAL);
}

static void prof_job_begin(h264_host* h, worker* w, picture_job* j) {
  if (!prof.on) return;
  unsigned i = (unsigned)(w - h->workers);
  ULONG64 c = 0;
  QueryThreadCycleTime(GetCurrentThread(), &c);
  prof.cycles_start[i] = c;
  prof.state[i] = 0;
  prof.seq[i] = (int64_t)j->sequence;
}

static void prof_job_end(h264_host* h, worker* w, picture_job* j, int64_t refwait_ns, unsigned refwaits) {
  if (!prof.on) return;
  unsigned i = (unsigned)(w - h->workers);
  ULONG64 c = 0;
  QueryThreadCycleTime(GetCurrentThread(), &c);
  prof.seq[i] = -1;
  LONG n = InterlockedIncrement(&prof.npics) - 1;
  if (n >= PROF_PICS_MAX) return;
  prof_pic* p = &prof.pics[n];
  p->seq = (int64_t)j->sequence;
  p->start_ns = j->start_ns;
  p->end_ns = host_now_ns();
  p->queued_ns = j->queued_ns;
  p->refwait_ns = refwait_ns;
  p->refwaits = refwaits;
  p->cycles = c - prof.cycles_start[i];
  p->nslices = j->nslices;
  p->slot = j->slot;
  unsigned types = 0, aligned = 1;
  for (unsigned k = 0; k < j->nslices; ++k) {
    types |= 1u << (j->slices[k].type % 5);
    if (h->wmbs && j->slices[k].first_mb % h->wmbs) aligned = 0;
  }
  p->types = types;
  p->rows_aligned = aligned;
  p->inflight = h->inflight;
}

// Stage 1 (deblocker) or 2 (reconstructor) of a worker starts (seq) or
// ends (-1) a row of a picture.
static void prof_stage(h264_host* h, worker* w, unsigned stage, int64_t seq) {
  if (!prof.on) return;
  unsigned i = stage * h->nworkers + (unsigned)(w - h->workers);
  if (i < PROF_THREADS) prof.seq[i] = seq;
}

static void prof_wait(h264_host* h, worker* w, bool begin) {
  if (!prof.on) return;
  unsigned i = (unsigned)(w - h->workers);
  prof.state[i] = begin ? 1 : 0;
}

static int compare_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return x < y ? -1 : x > y;
}

static void prof_free(h264_host* h) {
  (void)h;
  if (!prof.on) return;
  prof.quit = 1;
  WaitForSingleObject(prof.sampler, INFINITE);
  const char* base = getenv("H264_PROF_OUT");
  char name[1024];
  snprintf(name, sizeof(name), "%s.pics.tsv", base);
  double tsc_hz = (double)(__rdtsc() - prof.tsc0) * 1e9 / (double)(host_now_ns() - prof.ns0);
  FILE* f = fopen(name, "w");
  if (f) {
    fprintf(f, "# tsc_hz %.0f threads %u\n", tsc_hz, prof.nthreads);
    fprintf(f, "seq\tslot\tstart_ns\tend_ns\tqueued_ns\trefwait_ns\trefwaits\tcycles\tnslices\ttypes\taligned\tinflight\n");
    LONG n = prof.npics < PROF_PICS_MAX ? prof.npics : PROF_PICS_MAX;
    for (LONG k = 0; k < n; ++k) {
      prof_pic* p = &prof.pics[k];
      fprintf(f, "%lld\t%d\t%lld\t%lld\t%lld\t%lld\t%u\t%llu\t%u\t%u\t%u\t%u\n", (long long)p->seq, p->slot,
              (long long)p->start_ns, (long long)p->end_ns, (long long)p->queued_ns, (long long)p->refwait_ns,
              p->refwaits, (unsigned long long)p->cycles, p->nslices, p->types, p->rows_aligned, p->inflight);
    }
    fclose(f);
  }
  // Resolve each distinct instruction pointer once.
  uint64_t* rips = malloc((prof.nsamples + 1) * sizeof(uint64_t));
  size_t nr = 0;
  for (size_t k = 0; k < prof.nsamples; ++k) rips[nr++] = prof.samples[k].rip;
  qsort(rips, nr, sizeof(uint64_t), compare_u64);
  size_t nu = 0;
  for (size_t k = 0; k < nr; ++k) {
    if (!nu || rips[nu - 1] != rips[k]) rips[nu++] = rips[k];
  }
  HANDLE process = GetCurrentProcess();
  SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
  SymInitialize(process, NULL, TRUE);
  char** names = calloc(nu + 1, sizeof(char*));
  for (size_t k = 0; k < nu; ++k) {
    char text[600];
    char buffer[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO* sym = (SYMBOL_INFO*)buffer;
    memset(buffer, 0, sizeof(buffer));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 displacement = 0;
    const char* fn = SymFromAddr(process, rips[k], &displacement, sym) ? sym->Name : "?";
    IMAGEHLP_LINE64 line;
    memset(&line, 0, sizeof(line));
    line.SizeOfStruct = sizeof(line);
    DWORD ld = 0;
    if (SymGetLineFromAddr64(process, rips[k], &ld, &line)) {
      const char* file = strrchr(line.FileName, '\\');
      file = file ? file + 1 : line.FileName;
      snprintf(text, sizeof(text), "%s\t%s:%lu", fn, file, (unsigned long)line.LineNumber);
    } else {
      snprintf(text, sizeof(text), "%s\t?", fn);
    }
    names[k] = _strdup(text);
  }
  snprintf(name, sizeof(name), "%s.samples.tsv", base);
  f = fopen(name, "w");
  if (f) {
    fprintf(f, "seq\tstate\tfunction\tline\n");
    for (size_t k = 0; k < prof.nsamples; ++k) {
      uint64_t key = prof.samples[k].rip;
      size_t lo = 0, hi = nu;
      while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (rips[mid] <= key) lo = mid; else hi = mid;
      }
      fprintf(f, "%lld\t%u\t%s\n", (long long)prof.samples[k].seq, prof.samples[k].state, names[lo]);
    }
    fclose(f);
  }
  SymCleanup(process);
}
