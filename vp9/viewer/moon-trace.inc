// Optional binary flight recorder. Include once in the Windows entry point.
#include "moon-trace.h"
#ifdef MOONSHOT_TRACE
#include <windows.h>
#include <string.h>
#include <wchar.h>

enum {
  MS_LOG_STRIPES = 32,
  MS_LOG_BATCH = 2048,
  MS_LOG_BUFFER = 16 * MS_LOG_BATCH,
  MS_LOG_HEADER = 24,
  MS_LOG_DATA = 1,
  MS_LOG_DONE = 2,
  MS_LOG_LIMIT = 3
};

struct ms_log_record {
  const char* name;
  uint64_t ticks, values[4];
  uint32_t tid, seq;
};

struct ms_log_buffer {
  struct ms_log_record events[MS_LOG_BUFFER];
};

// The opener reserves all space before publishing the writer. The writer
// swaps batches under the short lane lock, then releases it before encoding.
struct ms_log_storage {
  struct ms_log_buffer buffers[MS_LOG_STRIPES + 1];
  // Per event, at most 2 bytes for the tag, 64 for its literal, 10 each
  // for time and four deltas, and 5 each for thread ID and sequence.
  uint8_t bytes[MS_LOG_HEADER + MS_LOG_BATCH * 126];
};

struct ms_log_lane {
  volatile LONG busy;
  uint32_t count;
  struct ms_log_buffer* buffer;
  uint8_t pad[48];
};

static struct ms_log_lane ms_log_lanes[MS_LOG_STRIPES];
static struct {
  HANDLE file, stop, thread;
  struct ms_log_storage* storage;
  uint64_t frequency, origin, size;
  volatile LONG64 dropped;
  volatile LONG state;
  volatile LONG full;
} ms_log;

enum ms_trace_state ms_trace_status(void) {
  return (enum ms_trace_state)InterlockedCompareExchange(&ms_log.state, 0, 0);
}

uint64_t ms_trace_dropped(void) {
  return (uint64_t)InterlockedCompareExchange64(&ms_log.dropped, 0, 0);
}

static __declspec(thread) uint32_t ms_log_seq, ms_log_hint;

static void ms_log_emit(const char* name, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  DWORD saved = GetLastError();
  DWORD id = GetCurrentThreadId();
  uint32_t slot = (id * 2654435761u) >> 27;
  uint32_t seq = ++ms_log_seq;
  // Bounded try only. A stalled producer or disk cannot stall another
  // producer. Remember the last successful lane across a burst. Avoid
  // hammering locks under overload when all lanes are already full.
  if (ReadAcquire(&ms_log.full) == -1) goto drop;
  for (uint32_t n = 0; n < MS_LOG_STRIPES; ++n) {
    unsigned index = (slot + ms_log_hint + n) % MS_LOG_STRIPES;
    struct ms_log_lane* lane = &ms_log_lanes[index];
    if (InterlockedCompareExchange(&lane->busy, 1, 0)) continue;
    // The writer obtains every lock after detaching the dispatch, before
    // releasing storage. Even a caller delayed after lookup is safe.
    if (!ms_trace_enabled()) {
      InterlockedExchange(&lane->busy, 0);
      goto done;
    }
    if (lane->count < MS_LOG_BUFFER) {
      LARGE_INTEGER ticks;
      QueryPerformanceCounter(&ticks);
      struct ms_log_record* event = &lane->buffer->events[lane->count++];
      *event = (struct ms_log_record){
          name, (uint64_t)ticks.QuadPart, {a, b, c, d}, id, seq};
      ms_log_hint += n;
      if (lane->count == MS_LOG_BUFFER) InterlockedOr(&ms_log.full, (LONG)(1u << index));
      InterlockedExchange(&lane->busy, 0);
      goto done;
    }
    InterlockedExchange(&lane->busy, 0);
  }
drop:
  InterlockedIncrement64(&ms_log.dropped);
done:
  SetLastError(saved);
}

static struct ms_trace_writer ms_log_writer = {ms_log_emit};

// Little-endian fixed headers, unsigned LEB128 and zigzag deltas. All
// subtraction wraps modulo 2^64, preserving even unsigned 64-bit counters.
static uint8_t* ms_log_put(uint8_t* p, uint64_t x) {
  while (x >= 128) {
    *p++ = (uint8_t)(x | 128);
    x >>= 7;
  }
  *p++ = (uint8_t)x;
  return p;
}

static uint8_t* ms_log_delta(uint8_t* p, uint64_t x) {
  return ms_log_put(p, (x << 1) ^ (0 - (x >> 63)));
}

static DWORD ms_log_encode(uint8_t* out, const struct ms_log_record* events, uint32_t count) {
  const struct ms_log_record* dict[128] = {0};
  uint64_t last_ns = 0;
  uint32_t last_tid = 0, last_seq = 0;
  uint8_t* p = out;
  for (uint32_t i = 0; i < count; ++i) {
    const struct ms_log_record* event = &events[i];
    // Choose a slot entirely from literal bytes. A collision installs the
    // new literal and resets its predictors. Addresses never enter the file.
    size_t len = strlen(event->name);
    if (!len || len > 63) return 0;
    unsigned slot = (unsigned)(len * 13 + event->name[0] * 5 +
                               event->name[len / 2] * 19 + event->name[len - 1]) % 128;
    const struct ms_log_record* prev = dict[slot];
    if (prev && prev->name != event->name) prev = NULL;
    p = ms_log_put(p, 2 * slot + (prev == NULL));
    if (!prev) {
      *p++ = (uint8_t)len;
      memcpy(p, event->name, len);
      p += len;
    }
    dict[slot] = event;
    uint64_t ticks = event->ticks - ms_log.origin;
    uint64_t ns = (ticks / ms_log.frequency) * 1000000000 +
                  (ticks % ms_log.frequency) * 1000000000 / ms_log.frequency;
    p = ms_log_delta(p, ns - last_ns);
    p = ms_log_put(p, event->tid ^ last_tid);
    p = ms_log_put(p, (uint32_t)(event->seq - last_seq));
    last_ns = ns;
    last_tid = event->tid;
    last_seq = event->seq;
    for (unsigned j = 0; j < 4; ++j) {
      p = ms_log_delta(p, event->values[j] - (prev ? prev->values[j] : 0));
    }
  }
  return (DWORD)(p - out);
}

static bool ms_log_write(const void* src, DWORD len) {
  DWORD written = 0;
  if (!WriteFile(ms_log.file, src, len, &written, NULL) || written != len) return false;
  ms_log.size += written;
  return true;
}

// Each block decodes on its own. A stopped process or a short write leaves
// the complete prefix readable without inventing a successful end marker.
static bool ms_log_block(uint32_t type, uint32_t count, DWORD len) {
  uint8_t* p = ms_log.storage->bytes;
  uint64_t lost = ms_trace_dropped();
  memcpy(p, &len, 4);
  memcpy(p + 4, &count, 4);
  memcpy(p + 8, &lost, 8);
  memcpy(p + 16, &type, 4);
  uint32_t check = 2166136261u;
  for (unsigned i = 0; i < 20; ++i) check = (check ^ p[i]) * 16777619u;
  p += MS_LOG_HEADER;
  for (DWORD i = 0; i < len; ++i) check = (check ^ p[i]) * 16777619u;
  memcpy(p - 4, &check, 4);
  return ms_log_write(ms_log.storage->bytes, MS_LOG_HEADER + len);
}

static void ms_log_stop(void) {
  InterlockedExchangePointer(&ms_trace_dispatch, NULL);
  SetEvent(ms_log.stop);
}

static uint64_t ms_log_cpu_ns(FILETIME t) {
  return (((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime) * 100;
}

static DWORD WINAPI ms_log_drain(void* unused) {
  (void)unused;
  struct ms_log_buffer* spare = &ms_log.storage->buffers[MS_LOG_STRIPES];
  enum ms_trace_state result = MS_TRACE_COMPLETE;
  ULONGLONG pulse = GetTickCount64();
  DWORD delay = 10;
  for (;;) {
    bool closing = WaitForSingleObject(ms_log.stop, delay) == WAIT_OBJECT_0;
    // Independent progress marker for a stuck UI or decoder. Process CPU
    // clocks are cumulative. A stalled writer cannot report its own stall.
    if (!closing && GetTickCount64() - pulse >= 250 && ReadAcquire(&ms_log.full) != -1) {
      FILETIME created, exited, kernel = {0}, user = {0};
      GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
      MS_TRACE(TRACE_HEARTBEAT, ms_log_cpu_ns(user), ms_log_cpu_ns(kernel),
               ms_trace_dropped(), ms_log.size);
      pulse = GetTickCount64();
    }
    bool acquired_all = true;
    unsigned processed = 0;
    for (unsigned i = 0; i < MS_LOG_STRIPES; ++i) {
      struct ms_log_lane* lane = &ms_log_lanes[i];
      if (InterlockedCompareExchange(&lane->busy, 1, 0)) {
        acquired_all = false;
        continue;
      }
      uint32_t count = lane->count;
      if (count) {
        struct ms_log_buffer* buffer = lane->buffer;
        lane->buffer = spare;
        lane->count = 0;
        spare = buffer;
        if (count == MS_LOG_BUFFER) InterlockedAnd(&ms_log.full, (LONG)~(1u << i));
      }
      InterlockedExchange(&lane->busy, 0);
      if (!count) continue;
      processed += count;
      uint32_t sent = 0;
      while (sent < count && result == MS_TRACE_COMPLETE) {
        uint32_t n = count - sent;
        if (n > MS_LOG_BATCH) n = MS_LOG_BATCH;
        DWORD len = ms_log_encode(ms_log.storage->bytes + MS_LOG_HEADER, spare->events + sent, n);
        // Keep room for an explicit limit marker even under constant load.
        if (ms_log.size + 2 * MS_LOG_HEADER + len > 256u * 1024 * 1024) {
          result = MS_TRACE_FULL;
        } else if (!len || !ms_log_block(MS_LOG_DATA, n, len)) {
          result = MS_TRACE_ERROR;
        }
        if (result != MS_TRACE_COMPLETE) ms_log_stop();
        else sent += n;
      }
      if (sent < count) InterlockedAdd64(&ms_log.dropped, count - sent);
    }
    if (closing && acquired_all) break;
    if (closing) Sleep(1);
    delay = processed >= MS_LOG_BATCH ? 0 : 10;
  }
  if (result != MS_TRACE_ERROR &&
      !ms_log_block(result == MS_TRACE_FULL ? MS_LOG_LIMIT : MS_LOG_DONE, 0, 0)) {
    result = MS_TRACE_ERROR;
  }
  if (!CloseHandle(ms_log.file)) result = MS_TRACE_ERROR;
  VirtualFree(ms_log.storage, 0, MEM_RELEASE);
  InterlockedCompareExchange(&ms_log.state, result, MS_TRACE_ACTIVE);
  return 0;
}

// A diagnostic destination is a new, explicit file, never a URL, device
// namespace or alternate stream on an existing file. Allow relative names,
// ordinary UNC shares and extended drive/UNC paths.
static bool ms_log_path(const wchar_t* p) {
  if (!p || !*p) return false;
  if (p[0] == L'\\' && p[1] == L'\\') {
    if (p[2] == L'.') return false;
    if (p[2] == L'?') {
      if (p[3] != L'\\') return false;
      p += 4;
      if (_wcsnicmp(p, L"UNC\\", 4) == 0) return !wcschr(p, L':');
      if (!p[0] || p[1] != L':' || p[2] != L'\\') return false;
    }
  }
  if (((L'A' <= p[0] && p[0] <= L'Z') || (L'a' <= p[0] && p[0] <= L'z')) &&
      p[1] == L':') p += 2;
  return !wcschr(p, L':');
}

bool ms_trace_open(const wchar_t* path) {
  if (ms_trace_status() != MS_TRACE_OFF) return false;
  InterlockedExchange(&ms_log.state, MS_TRACE_ERROR);
  LARGE_INTEGER freq, origin;
  if (!ms_log_path(path) || !QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0 ||
      (uint64_t)freq.QuadPart > UINT64_MAX / 1000000000 ||
      !QueryPerformanceCounter(&origin)) return false;
  ms_log.frequency = (uint64_t)freq.QuadPart;
  ms_log.origin = (uint64_t)origin.QuadPart;
  ms_log.storage = (struct ms_log_storage*)VirtualAlloc(
      NULL, sizeof *ms_log.storage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!ms_log.storage) return false;
  // Pre-touch the ordinary working set, including the writer's spare, so
  // routine render/audio events do not need to fault in fresh pages. Only
  // large bursts (e.g. a long file's packet tables) touch the overflow.
  for (unsigned i = 0; i <= MS_LOG_STRIPES; ++i) {
    struct ms_log_buffer* buffer = &ms_log.storage->buffers[i];
    memset(buffer->events, 0, MS_LOG_BATCH * sizeof *buffer->events);
    if (i < MS_LOG_STRIPES) ms_log_lanes[i].buffer = buffer;
  }
  ms_log.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!ms_log.stop) goto fail;
  ms_log.file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  if (ms_log.file == INVALID_HANDLE_VALUE) goto fail;
  uint8_t header[MS_LOG_HEADER] = {'M', 'S', 'T', 'R', 'A', 'C', 'E', 1};
  memcpy(header + 8, &ms_log.frequency, 8);
  memcpy(header + 16, &ms_log.origin, 8);
  if (GetFileType(ms_log.file) != FILE_TYPE_DISK || !ms_log_write(header, sizeof header)) goto fail;
  ms_log.thread = CreateThread(NULL, 0, ms_log_drain, NULL, 0, NULL);
  if (!ms_log.thread) goto fail;
  InterlockedExchange(&ms_log.state, MS_TRACE_ACTIVE);
  InterlockedExchangePointer(&ms_trace_dispatch, &ms_log_writer);
  return true;
fail:
  if (ms_log.file && ms_log.file != INVALID_HANDLE_VALUE) CloseHandle(ms_log.file);
  if (ms_log.stop) CloseHandle(ms_log.stop);
  VirtualFree(ms_log.storage, 0, MEM_RELEASE);
  return false;
}

void ms_trace_close(void) {
  if (!ms_log.thread) return;
  ms_log_stop();
  if (WaitForSingleObject(ms_log.thread, 1500) == WAIT_OBJECT_0) {
    CloseHandle(ms_log.stop);
  } else {
    // Leave the stop event and storage alive for the outstanding writer.
    InterlockedCompareExchange(&ms_log.state, MS_TRACE_TIMEOUT, MS_TRACE_ACTIVE);
  }
  CloseHandle(ms_log.thread);
  ms_log.thread = NULL;
}
#endif
