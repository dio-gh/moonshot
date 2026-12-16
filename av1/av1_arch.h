// On Windows Clang 18 hides the AVX headers from immintrin.h without
// -mavx2. Declare the intrinsics for Wuffs' target-specific functions
// without changing the instruction set of the portable decoder.
#if defined(__clang__) && defined(_MSC_VER) && defined(_M_X64) && \
    !defined(WUFFS_CONFIG__AVOID_CPU_ARCH) && !defined(__AVX2__)
#include <immintrin.h>
#include <avxintrin.h>
#include <avx2intrin.h>
#endif
