// --costs: the decode cost of every coded picture, by picture type, for the
// read-ahead measurements (readahead-plan.md). Test instrumentation only:
// picture_costs_file is NULL unless vp9viewer runs with --costs.
#ifndef PICTURE_COSTS_H
#define PICTURE_COSTS_H

#include <stddef.h>
#include <stdio.h>
#include <windows.h>

// One definition per link, from whichever object includes this header: the
// codec adapters are also linked into test programs without vp9viewer.c.
__declspec(selectany) FILE* picture_costs_file = NULL;

static inline double picture_costs_now(void) {
  LARGE_INTEGER counter, frequency;
  QueryPerformanceCounter(&counter);
  QueryPerformanceFrequency(&frequency);
  return (double)counter.QuadPart / (double)frequency.QuadPart;
}

// codec: 'v' VP9, 'a' AV1 (one line per temporal unit), 'h' H.264 (one line
// per access unit). type letters, uppercase if shown, lowercase if hidden:
// K keyframe or IDR, I intra-only or non-IDR I, P inter or P, B (H.264),
// S show-existing. H.264 uses lowercase for non-reference pictures.
static inline void picture_costs_note(char codec, const char* type, size_t bytes,
                                      double seconds) {
  fprintf(picture_costs_file, "%c\t%s\t%zu\t%.7f\n", codec, type, bytes, seconds);
}

#endif
