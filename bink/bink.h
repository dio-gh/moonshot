// A BIKi checkpoint is the prior picture including partial-block padding.
// The caller binds it to a particular stream, geometry and sample index.
#ifndef MOONSHOT_BINK_H
#define MOONSHOT_BINK_H

#include "../classic/codec.h"

size_t classic_bink_checkpoint_size(void* state);
bool classic_bink_save(void* state, uint8_t* dst, size_t size);
bool classic_bink_restore(void* state, const uint8_t* src, size_t size);

#endif
