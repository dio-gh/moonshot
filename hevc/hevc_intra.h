#ifndef MOONSHOT_HEVC_INTRA_H
#define MOONSHOT_HEVC_INTRA_H

#include "hevc_internal.h"

// Place the predictor at (x,y) in component coordinates, before residual
// addition and before all in-loop filters. mode is predModeIntra (H.265
// clauses 8.4.2 and 8.4.3), after the 4:2:2 remap if applicable.
const char* hevc_intra_predict(hevc_frame* dst, const hevc_params* p,
                              unsigned component, unsigned x, unsigned y,
                              unsigned log2_size, unsigned mode, unsigned bypass);
#endif
