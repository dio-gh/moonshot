// H.265 clauses 7.3.8.3, 8.7.2 and 8.7.3. Include after the Wuffs module.
#ifndef MOONSHOT_HEVC_FILTERS_H
#define MOONSHOT_HEVC_FILTERS_H
#include "hevc_internal.h"
#include "entropy.h"

// Once per CTU, including slices without SAO. The tree has assigned the CTU's
// independent slice and tile IDs. Left and above in the same slice and tile
// must already have published their SAO parameters.
const char* he_filters_sao_read(he_entropy* e, hevc_frame* dst,
                                const hevc_params* p, unsigned ctu_x, unsigned ctu_y);

// Once per complete reconstructed picture, before publishing any reference.
// All block QPs are final. Failure invalidates the picture.
bool he_filters_apply(hevc_frame* dst, const hevc_params* p);

// For hosts that can commit complete CTU rows in increasing raster order.
// Keep frame metadata and p alive. Each successful push reports an exclusive
// luma row count ready for consumers. Call finish after the final push before
// publishing all remaining rows. Always destroy, including on early abort.
typedef struct he_filter_stream he_filter_stream;
he_filter_stream* he_filters_begin(hevc_frame* dst, const hevc_params* p);
bool he_filters_push(he_filter_stream* s, unsigned ctu_y, unsigned* ready);
bool he_filters_finish(he_filter_stream* s);
void he_filters_destroy(he_filter_stream* s);

// The dispatcher returns only after all invoked workers have returned.
bool he_workers_run(void* pool, unsigned jobs,
                    bool (*work)(void*, unsigned i, unsigned count), void* arg);
bool he_filters_parallel(hevc_frame* dst, const hevc_params* p,
                         void* pool, unsigned threads);
#endif
