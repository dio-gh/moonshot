#ifndef MOONSHOT_VIEWER_WAVE_KERNEL_H
#define MOONSHOT_VIEWER_WAVE_KERNEL_H
#include <stdbool.h>
#include <stdint.h>

// Offline worker only. Interleaved s16 at 48 kHz, one to eight source
// channels. Process 1024 frames, or 1..1023 on final flush followed by
// zero hops for the delayed bands. The caller provides zeroed energy
// storage for each hop. Report finite nonnegative mean-square energy over
// 1024 samples, scaled nominally to 0.5 combined for a 32768-amplitude sine.
// Centers: 20 * pow(1000, i / 95.0) Hz. Delay refers to the hop center.
void* wave_bank_create(unsigned channels);
void wave_bank_destroy(void*);
void wave_bank_reset(void*);
unsigned wave_bank_delay_samples(unsigned band);
bool wave_bank_step(void*, const int16_t* pcm, unsigned frames, double energy[8][96]);

void* wave_fft_create(unsigned channels);
void wave_fft_destroy(void*);
void wave_fft_reset(void*);
unsigned wave_fft_delay_samples(unsigned band);
bool wave_fft_step(void*, const int16_t* pcm, unsigned frames, double energy[8][96]);

// Separate single-window plan for approximate colors. Full-rate relative
// powers only. Never pass this plan to wave_fft_step or reuse a scan plan.
void* wave_fft_probe_create(unsigned channels);
bool wave_fft_probe(void*, const int16_t* pcm, unsigned frames, double energy[8][96]);
#endif
