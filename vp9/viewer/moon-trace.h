#ifndef MOONSHOT_TRACE_H
#define MOONSHOT_TRACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// MS_TRACE(NAME, a, b, c, d) records four integer bit patterns. Use a single
// uppercase identifier (1..63 bytes). Never pass pointers, paths, strings,
// media contents, or expressions with side effects. Disabled arguments do
// not run. Event names are compile-time literals, never taken from media.
enum ms_trace_state {
  MS_TRACE_OFF,
  MS_TRACE_ACTIVE,
  MS_TRACE_COMPLETE,
  MS_TRACE_FULL,
  MS_TRACE_ERROR,
  MS_TRACE_TIMEOUT
};

#ifdef MOONSHOT_TRACE
#ifdef __cplusplus
extern "C" {
#endif

// One session per process. Open and close from the main thread. The writer
// owns the file and reports truncation, write failure and timeout separately.
bool ms_trace_open(const wchar_t* path);
void ms_trace_close(void);
enum ms_trace_state ms_trace_status(void);
uint64_t ms_trace_dropped(void);

// Some standalone tools link selected viewer objects without the viewer's
// entry point. They share the default empty dispatch, with no writer required.
struct ms_trace_writer {
  void (*emit)(const char*, uint64_t, uint64_t, uint64_t, uint64_t);
};
__declspec(selectany) void* volatile ms_trace_dispatch = NULL;

#ifdef __cplusplus
}
#endif

static inline const struct ms_trace_writer* ms_trace_get_writer(void) {
#ifdef __clang__
  return (const struct ms_trace_writer*)__atomic_load_n(&ms_trace_dispatch, __ATOMIC_ACQUIRE);
#else
  // The MSVC Windows build uses /volatile:ms on x64.
  return (const struct ms_trace_writer*)ms_trace_dispatch;
#endif
}

static inline bool ms_trace_enabled(void) { return ms_trace_get_writer() != NULL; }

// Bitwise OR requires integer operands. In particular a mistakenly logged
// pointer must fail to compile instead of silently disclosing an address.
#define MS_TRACE_INTEGER(value) ((uint64_t)((value) | 0))
#define MS_TRACE(name, a, b, c, d)                                              \
  do {                                                                         \
    const struct ms_trace_writer* ms_trace_target_ = ms_trace_get_writer();     \
    if (ms_trace_target_) {                                                    \
      ms_trace_target_->emit(#name, MS_TRACE_INTEGER(a), MS_TRACE_INTEGER(b),  \
                             MS_TRACE_INTEGER(c), MS_TRACE_INTEGER(d));        \
    }                                                                          \
  } while (0)

#else

static inline bool ms_trace_enabled(void) { return false; }
static inline bool ms_trace_open(const wchar_t* path) {
  (void)path;
  return false;
}
static inline void ms_trace_close(void) {}
static inline enum ms_trace_state ms_trace_status(void) { return MS_TRACE_OFF; }
static inline uint64_t ms_trace_dropped(void) { return 0; }
#define MS_TRACE(name, a, b, c, d) ((void)0)
#endif

#endif
