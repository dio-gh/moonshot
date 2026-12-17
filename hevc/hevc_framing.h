#ifndef MOONSHOT_HEVC_FRAMING_H
#define MOONSHOT_HEVC_FRAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// Each callback borrows the complete escaped NAL, including its two-byte
// header. The bytes are only valid for the duration of the callback.
typedef bool (*hevc_nal_visit)(void* context, uint8_t* nal, size_t length);

// Legacy Matroska mode accepts a version-0 record with the same checked
// layout and removes one post-RBSP zero from configuration parameter sets.
bool hevc_read_hvcc(uint8_t* config, size_t length, bool matroska_compat,
                   unsigned* sample_prefix,
                   hevc_nal_visit visit, void* context);
bool hevc_read_sample(uint8_t* sample, size_t length, unsigned prefix,
                     hevc_nal_visit visit, void* context);
// Matroska only. Drop a single terminal zero following a nonzero VCL
// payload byte. All syntax checks still apply to the resulting NAL.
bool hevc_read_matroska_sample(uint8_t* sample, size_t length, unsigned prefix,
                               hevc_nal_visit visit, void* context);
// Explicit alternative carriage for Annex B packets. Require an initial
// 00 00 00 01, followed by at least one complete NAL unit.
bool hevc_read_annex_b_sample(uint8_t* src, size_t length,
                              hevc_nal_visit visit, void* context);
bool hevc_read_annex_b(FILE* file, size_t max_nal, hevc_nal_visit visit,
                      void* context);

#endif
