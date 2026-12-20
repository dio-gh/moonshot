#ifndef MOONSHOT_PLAYER_STAGE_H
#define MOONSHOT_PLAYER_STAGE_H

#include <stdint.h>

// Optional numeric diagnostics. Only the player installs a sink, before
// launching workers. Other users of the same decoder objects need no sink.
// Pass side-effect-free numbers only, never paths, addresses or payloads.
#if defined(WUFFS_VP9_VIEWER)
typedef void (*moonshot_stage_fn)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);
__declspec(selectany) moonshot_stage_fn moonshot_stage_sink = 0;
#define MOONSHOT_STAGE_ENABLED() (moonshot_stage_sink != 0)
#define MOONSHOT_STAGE(code, a, b, c, d, e)                                       \
  do {                                                                            \
    if (MOONSHOT_STAGE_ENABLED())                                                  \
      moonshot_stage_sink((int64_t)(code), (int64_t)(a), (int64_t)(b),            \
                          (int64_t)(c), (int64_t)(d), (int64_t)(e));               \
  } while (0)
#else
#define MOONSHOT_STAGE_ENABLED() 0
#define MOONSHOT_STAGE(code, a, b, c, d, e)                                       \
  do {                                                                            \
    if (0) { (void)(code); (void)(a); (void)(b); (void)(c); (void)(d); (void)(e); } \
  } while (0)
#endif
#endif
