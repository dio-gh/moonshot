// Clang targeting Windows hides AVX intrinsics when the baseline target
// lacks AVX2. Declare them only for the runtime-dispatched Wuffs kernels.
#if defined(__clang__) && defined(_MSC_VER) && defined(_M_X64) && \
    !defined(WUFFS_CONFIG__AVOID_CPU_ARCH) && !defined(__AVX2__)
#include <immintrin.h>
#include <avxintrin.h>
#include <avx2intrin.h>
#endif
