// Streaming log spectrum for decoded 48 kHz PCM. One FFT packs two real
// channels. Three overlapping analysis windows trade time for frequency
// resolution without computing a long full-rate transform.
#include "wave-kernel.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(_M_X64) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

enum {
  WF_HOP = 1024,
  WF_N = 2048,
  WF_M = 512,
  WF_L = 256,
  WF_W = 256,
  WF_HIST = 18,
  WF_STAGES = 6,
  WF_BINS = WF_N / 2 + WF_M / 2 + WF_L / 2
};

typedef struct {
  float prev[WF_STAGES][WF_HIST];
  float x[WF_N + WF_M + WF_L];
} wf_channel;

typedef struct {
  float re[WF_N], im[WF_N], tmp[WF_HOP + WF_STAGES * WF_HIST];
} wf_scratch;

typedef struct {
  unsigned band;
  float lower, upper;
} wf_weight;

typedef struct {
  unsigned channels;
  float taps[5];
  float cosines[WF_N], sines[WF_N];
  float window[WF_N + WF_M + WF_L];
  uint16_t reversed[WF_N];
  wf_weight weights[WF_BINS];
  wf_scratch scratch;
  wf_channel* stream;
} wf_plan;

size_t wave_fft_persistent_bytes(unsigned channels) {
  if (!channels || channels > 8) return 0;
  return sizeof(wf_plan) - sizeof(wf_scratch) + channels * sizeof(wf_channel);
}

size_t wave_fft_scratch_bytes(unsigned channels) {
  return channels && channels <= 8 ? sizeof(wf_scratch) : 0;
}

static double wf_blend(double f, double lo, double hi) {
  double t = f < lo ? 0 : f > hi ? 1 : (f - lo) / (hi - lo);
  return t * t * (3 - 2 * t);
}

// Relative to the center of the supplied 1024-sample hop (also on flush).
// For decimation D the FIR group delay is 9*(D - 1) full-rate samples.
// The final sample at the decimator output aligns with the end of the hop.
unsigned wave_fft_delay_samples(unsigned band) {
  if (band >= 96) return 0;
  double f = 20 * pow(1000, (double)band / 95);
  double hi = wf_blend(f, 420, 660);
  double mid = wf_blend(f, 70, 145);
  return (unsigned)(512 * hi + 3712 * (mid - hi) + 8216 * (1 - mid) + 0.5);
}

// For one-sided power, Parseval's factor is 2 / (N * sum(window^2)).
// The two-channel unpack below keeps an extra 2 in each amplitude.
static void wf_weights(wf_plan* p, unsigned off, unsigned n, unsigned rate) {
  const double pi = 3.14159265358979323846;
  double squares = 0;
  unsigned width = rate == 750 ? WF_W : n;
  for (unsigned j = 0; j < width; ++j) {
    double v = sin(pi * ((double)j + 0.5) / (double)width);
    // At 50% overlap, squared sine windows sum to 1. At the two higher
    // overlap ratios the squared Hann windows also sum to a constant.
    v = n == WF_N ? sin(pi * 0.5 * v * v) : rate == 750 ? 1 : v * v;
    p->window[off + j] = (float)v;
    squares += v * v;
  }
  for (unsigned k = 1; k < n / 2; ++k) {
    double f = (double)k * (double)rate / (double)n;
    double hi = wf_blend(f, 420, 660);
    double mid = wf_blend(f, 70, 145);
    double share = n == WF_HOP ? 1 : rate == 48000 ? hi : rate == 3000 ? mid - hi : 1 - mid;
    // Stop subsonic DC leakage and exclude the ultrasonic range.
    share *= wf_blend(f, 13, 19) * (1 - wf_blend(f, 20500, 21500));
    double gain = share / (2 * (double)n * squares * 32768.0 * 32768.0);
    double idx = log(f / 20) * (95 / log(1000.0));
    if (idx < 0) idx = 0;
    if (idx > 95) idx = 95;
    unsigned band = idx >= 95 ? 94u : (unsigned)idx;
    double frac = idx - (double)band;
    wf_weight* w = p->weights + off / 2 + k;
    w->band = band;
    w->lower = (float)(gain * (1 - frac));
    w->upper = (float)(gain * frac);
  }
}

void* wave_fft_create(unsigned channels) {
  size_t bytes = wave_fft_persistent_bytes(channels) + wave_fft_scratch_bytes(channels);
  if (!bytes) return NULL;
  wf_plan* p = (wf_plan*)calloc(1, bytes);
  if (!p) return NULL;
  p->channels = channels;
  p->stream = (wf_channel*)(p + 1);
  const double pi = 3.14159265358979323846;
  // Symmetric 19-tap Hann-windowed half-band sinc. Alternate taps vanish.
  // Normalize odd and even phases to 1/2 for unity DC and a Nyquist zero.
  double h[5], sum = 0;
  for (unsigned i = 0; i < 5; ++i) {
    double r = (double)(2 * i + 1);
    h[i] = sin(pi * r / 2) * (1 + cos(pi * r / 10)) / (2 * pi * r);
    sum += h[i];
  }
  for (unsigned i = 0; i < 5; ++i) p->taps[i] = (float)(0.25 * h[i] / sum);
  for (unsigned n = 1; n < WF_N; n *= 2) {
    for (unsigned j = 0; j < n; ++j) {
      double angle = pi * (double)j / (double)n;
      p->cosines[n + j] = (float)cos(angle);
      p->sines[n + j] = (float)-sin(angle);
    }
  }
  for (unsigned i = 1; i < WF_N; ++i) {
    p->reversed[i] = (uint16_t)((p->reversed[i / 2] >> 1) | ((i & 1u) * (WF_N / 2)));
  }
  wf_weights(p, 0, WF_N, 48000);
  wf_weights(p, WF_N, WF_M, 3000);
  wf_weights(p, WF_N + WF_M, WF_L, 750);
  return p;
}

void wave_fft_destroy(void* owner) {
  free(owner);
}

void wave_fft_reset(void* owner) {
  wf_plan* p = (wf_plan*)owner;
  if (p) memset(p->stream, 0, sizeof(wf_channel) * p->channels);
}

static void wf_push(wf_plan* p, unsigned channel, const int16_t* pcm, unsigned frames) {
  wf_channel* s = &p->stream[channel];
  float* base = s->x;
  memmove(base, base + WF_HOP, sizeof(float) * WF_HOP);
  float* cur = p->scratch.tmp + WF_STAGES * WF_HIST;
  for (unsigned j = 0; j < frames; ++j) cur[j] = (float)pcm[j * p->channels + channel];
  memset(cur + frames, 0, (WF_HOP - frames) * sizeof(float));
  memcpy(base + WF_HOP, cur, WF_HOP * sizeof(float));
  unsigned count = WF_HOP;
  const float* t = p->taps;
  for (unsigned stage = 0; stage < WF_STAGES; ++stage) {
    cur -= WF_HIST;
    memcpy(cur, s->prev[stage], WF_HIST * sizeof(float));
    memcpy(s->prev[stage], cur + count, WF_HIST * sizeof(float));
    count /= 2;
    // The last input sample of each pair aligns every decimation level
    // with the end of the hop. The write index always trails unread data.
    for (unsigned j = 0; j < count; ++j) {
      const float* q = cur + 2 * j + 1;
      cur[j] = (q[8] + q[10]) * t[0] + (q[6] + q[12]) * t[1] +
               (q[4] + q[14]) * t[2] + (q[2] + q[16]) * t[3] +
               (q[0] + q[18]) * t[4] + q[9] * 0.5f;
    }
    if (stage == 3 || stage == 5) {
      unsigned n = stage == 3 ? WF_M : WF_W;
      float* dst = base + (stage == 3 ? WF_N : WF_N + WF_M);
      memmove(dst, dst + count, (n - count) * sizeof(float));
      memcpy(dst + n - count, cur, count * sizeof(float));
    }
  }
}

// A Hann in the time domain is a three-tap stencil in the frequency
// domain. Its derivative gives each bin an instantaneous frequency.
// Bound the move to one bin so overlapping tones cannot send energy
// to an unrelated band. Only bass needs sub-bin resolution.
static void wf_bass(const float* r, const float* i, unsigned ch, double* energy) {
  const double scale = 1.0 / (2 * WF_L * (WF_L * 0.375) * 32768.0 * 32768.0);
  float x[53], y[53];
  for (unsigned j = 0; j < 53; ++j) {
    unsigned back = (WF_L - j) & (WF_L - 1);
    x[j] = (ch & 1) ? i[j] + i[back] : r[j] + r[back];
    y[j] = (ch & 1) ? r[back] - r[j] : i[j] - i[back];
  }
  for (unsigned j = 4; j <= 51; ++j) {
    double a = 0.5 * x[j] - 0.25 * (x[j-1] + x[j+1]);
    double b = 0.5 * y[j] - 0.25 * (y[j-1] + y[j+1]);
    double power = a * a + b * b;
    if (power < 1e-8) continue;
    double shift = 0.25 * ((x[j-1] - x[j+1]) * a + (y[j-1] - y[j+1]) * b) / power;
    double f = (j + (shift < -1 ? -1 : shift > 1 ? 1 : shift)) * (750.0 / WF_L);
    double gain = wf_blend(f, 14, 19) * (1 - wf_blend(f, 70, 145));
    if (gain <= 0) continue;
    double index = log(f / 20) * (95 / log(1000.0));
    if (index < 0) index = 0;
    unsigned band = (unsigned)index;
    double frac = index - band;
    energy[band] += power * scale * gain * (1 - frac);
    energy[band + 1] += power * scale * gain * frac;
  }
}

static void wf_transform(wf_plan* p, unsigned ch, unsigned off, unsigned n, double energy[8][96]) {
  float* re = p->scratch.re;
  float* im = p->scratch.im;
  const float* x = p->stream[ch].x + off;
  const float* y = ch + 1 < p->channels ? p->stream[ch + 1].x + off : NULL;
  const float* w = p->window + off;
  unsigned stride = WF_N / n;
  // The reverse-order neighbors for the first, unity butterfly are
  // separated by n/2 in the input. Read one permutation index per pair
  // and consume the two windowed values before storing either result.
  for (unsigned j = 0; j < n; j += 2) {
    unsigned k = p->reversed[j * stride], h = k + n / 2;
    float a = x[k] * w[k], b = x[h] * w[h];
    float c = y ? y[k] * w[k] : 0, d = y ? y[h] * w[h] : 0;
    re[j] = a + b; im[j] = c + d;
    re[j+1] = a - b; im[j+1] = c - d;
  }
  for (unsigned half = 2; half < n; half *= 2) {
    for (unsigned a = 0; a < n; a += 2 * half) {
      unsigned j = 0;
#if defined(_M_X64) || defined(__x86_64__)
      // Four independent butterflies per SSE2 vector. Keep the scalar
      // operation order, including separate multiplies before each sum.
      for (; j + 4 <= half; j += 4) {
        unsigned b = a + j, c = b + half;
        __m128 wr = _mm_loadu_ps(p->cosines + half + j);
        __m128 wi = _mm_loadu_ps(p->sines + half + j);
        __m128 cr = _mm_loadu_ps(re + c), ci = _mm_loadu_ps(im + c);
        __m128 br = _mm_loadu_ps(re + b), bi = _mm_loadu_ps(im + b);
        __m128 r = _mm_sub_ps(_mm_mul_ps(cr, wr), _mm_mul_ps(ci, wi));
        __m128 i = _mm_add_ps(_mm_mul_ps(cr, wi), _mm_mul_ps(ci, wr));
        _mm_storeu_ps(re + c, _mm_sub_ps(br, r));
        _mm_storeu_ps(im + c, _mm_sub_ps(bi, i));
        _mm_storeu_ps(re + b, _mm_add_ps(br, r));
        _mm_storeu_ps(im + b, _mm_add_ps(bi, i));
      }
#endif
      for (; j < half; ++j) {
        unsigned b = a + j, c = b + half;
        float wr = p->cosines[half + j], wi = p->sines[half + j];
        float r = re[c] * wr - im[c] * wi;
        float i = re[c] * wi + im[c] * wr;
        re[c] = re[b] - r; im[c] = im[b] - i;
        re[b] += r; im[b] += i;
      }
    }
  }
  if (n == WF_L) {
    wf_bass(re, im, ch, energy[ch]);
    if (y) wf_bass(re, im, ch + 1, energy[ch + 1]);
    return;
  }
  // Unpack X[k] = (Z[k] + conj(Z[-k])) / 2 and Y[k] analogously.
  for (unsigned k = 1; k < n / 2; ++k) {
    const wf_weight* m = &p->weights[off / 2 + k];
    if (m->lower + m->upper == 0) continue;
    unsigned b = m->band;
    float r = re[k] + re[n - k], i = im[k] - im[n - k];
    float power = r * r + i * i;
    energy[ch][b] += power * m->lower;
    energy[ch][b + 1] += power * m->upper;
    if (y) {
      r = im[k] + im[n - k]; i = re[n - k] - re[k];
      power = r * r + i * i;
      energy[ch + 1][b] += power * m->lower;
      energy[ch + 1][b + 1] += power * m->upper;
    }
  }
}

bool wave_fft_step(void* owner, const int16_t* pcm, unsigned frames, double energy[8][96]) {
  wf_plan* p = (wf_plan*)owner;
  if (!p || !pcm || !frames || frames > WF_HOP || !energy) return false;
  memset(energy, 0, 8 * 96 * sizeof(double));
  for (unsigned ch = 0; ch < p->channels; ch += 2) {
    wf_push(p, ch, pcm, frames);
    if (ch + 1 < p->channels) wf_push(p, ch + 1, pcm, frames);
    wf_transform(p, ch, 0, WF_N, energy);
    wf_transform(p, ch, WF_N, WF_M, energy);
    wf_transform(p, ch, WF_N + WF_M, WF_L, energy);
  }
  return true;
}

// A probe has neither past nor future samples for the streaming bands.
// One packed transform covers every frequency, with 46.875 Hz spacing.
// A private plan keeps the original butterfly, weights and log grid while
// avoiding any packet-to-packet state or frequency-dependent delay.
void* wave_fft_probe_create(unsigned channels) {
  wf_plan* p = wave_fft_create(channels);
  if (p) {
    wf_weights(p, 0, WF_HOP, 48000);
    memcpy(p->window + WF_HOP, p->window, WF_HOP * sizeof(float));
  }
  return p;
}

bool wave_fft_probe(void* owner, const int16_t* pcm, unsigned frames, double energy[8][96]) {
  wf_plan* p = owner;
  if (!p || !pcm || frames < 256 || frames > WF_HOP || !energy) return false;
  // Stretch the taper to the measured packet, then zero-pad. Subtract
  // the mean so even an offset in a quiet signal cannot mimic bass.
  for (unsigned j = 0; j < frames; ++j)
    p->window[j] = p->window[WF_HOP + j * WF_HOP / frames];
  for (unsigned c = 0; c < p->channels; ++c) {
    float* x = p->stream[c].x;
    int32_t sum = 0;
    for (unsigned j = 0; j < frames; ++j) sum += pcm[j * p->channels + c];
    float mean = (float)sum / (float)frames;
    for (unsigned j = 0; j < frames; ++j) x[j] = pcm[j * p->channels + c] - mean;
    memset(x + frames, 0, (WF_HOP - frames) * sizeof(float));
  }
  memset(energy, 0, 8 * 96 * sizeof(double));
  for (unsigned c = 0; c < p->channels; c += 2)
    wf_transform(p, c, 0, WF_HOP, energy);
  return true;
}
