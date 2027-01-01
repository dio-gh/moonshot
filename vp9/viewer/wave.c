#include "wave.h"

#ifdef WUFFS_VIEWER_WAVE
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "wave-kernel.h"
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__WAVETALLY
#include "wuffs-wavetally.c"

#ifdef WUFFS_VIEWER_WAVE_FFT
#define analyze_create wave_fft_create
#define analyze_destroy wave_fft_destroy
#define analyze_step wave_fft_step
#define analyze_delay wave_fft_delay_samples
#define analyze_reset wave_fft_reset
#else
#define analyze_create wave_bank_create
#define analyze_destroy wave_bank_destroy
#define analyze_step wave_bank_step
#define analyze_delay wave_bank_delay_samples
#define analyze_reset wave_bank_reset
#endif

enum {
  LIMIT = 65536, RUNS = 4096, PACKET = 4096, HINTS = 2048,
  HOP = 1024, CELLS = 4096, BANDS = 96, REFERENCE = 2048, OVERVIEW = 256
};

struct interval { int64_t lo, hi; };

struct wave_level {
  uint16_t rms[8], peak[8];
  uint8_t coverage;
};

#ifdef WUFFS_VIEWER_WAVE_FFT
struct wave_color {
  void* plan;
  uint8_t (*bands)[BANDS];
};

static void drop_color(struct wave_color* p) {
  if (!p) return;
  wave_fft_destroy(p->plan);
  free(p->bands);
  free(p);
}

static struct wave_color* make_color(unsigned channels) {
  struct wave_color* p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->plan = wave_fft_probe_create(channels);
  p->bands = calloc(OVERVIEW * channels, sizeof *p->bands);
  if (p->plan && p->bands) return p;
  drop_color(p);
  return NULL;
}
#endif

// One scale per channel and time cell, no gain shared between channels.
// A 16-bit linear quantizer resolves much smaller features than the display.
struct spectrum {
  float scale;
  uint16_t weight[BANDS];
};

struct scan_state {
  void* kernel;
  struct interval seen[RUNS];
  size_t runs;
  int64_t cursor, emitted;
  unsigned delay[BANDS], tail;
  size_t steps;
  double (*history)[BANDS];
  unsigned pending;
  int16_t pcm[HOP * 8];
  size_t cell;
  bool active, dirty;
  double energy[8][BANDS];
  // Private workspace for at most PACKET changed broadband groups.
  uint8_t* scratch;
};

struct wave {
  volatile LONG references, stopped, sealed;
  volatile LONG64 epoch;
  // A single offline producer advances the DSP state. The display only
  // shares the result lock, and never waits on decode or kernel execution.
  SRWLOCK writer, result;
  int64_t lo, hi, span, cell_span;
  size_t count;
  unsigned channels;
  struct scan_state* scan;
  uint8_t* levels;  // 4 bytes sample count + 10 bytes per actual channel.
  struct spectrum* grid;
  uint8_t* hints;  // Provisional amplitude only. Never enters the sequential scan.
  struct wave_level overview[OVERVIEW];
  unsigned intervals, sampled, spacing;
#ifdef WUFFS_VIEWER_WAVE_FFT
  struct wave_color* color;
#endif
};

// ns * 48000 / 1e9 with halves away from zero and no overflowing multiply.
static int64_t tick(int64_t ns) {
  return (ns / 62500) * 3 +
         ((ns % 62500) * 3 + (ns < 0 ? -31250 : 31250)) / 62500;
}

struct wave* wave_create(int64_t lo, int64_t hi) {
  struct wave* w = calloc(1, sizeof *w);
  if (!w) return NULL;
  w->references = 1;
  InitializeSRWLock(&w->writer);
  InitializeSRWLock(&w->result);
  if (hi > lo && !wave_set_bounds(w, lo, hi)) {
    wave_release(w);
    return NULL;
  }
  return w;
}

bool wave_set_bounds(struct wave* w, int64_t lo, int64_t hi) {
  if (!w || wave_cancelled(w)) return false;
  lo = tick(lo);
  hi = tick(hi);
  if (hi <= lo || hi - lo >= (INT64_C(1) << 34)) return false;
  if (!TryAcquireSRWLockExclusive(&w->writer)) return false;
  if (!w->count) {
    w->lo = lo;
    w->hi = hi;
    w->span = (hi - lo + LIMIT - 1) / LIMIT;
    w->count = (size_t)((hi - lo + w->span - 1) / w->span);
    w->cell_span = (hi - lo + CELLS - 1) / CELLS;
    if (w->cell_span < HOP) w->cell_span = HOP;
    // At least half a second between probes. Short clips finish quickly
    // enough that a second pass would only add start-up cost.
    if (hi - lo >= 12 * 48000) {
      w->intervals = 16;
      while (w->intervals < OVERVIEW && hi - lo >= (int64_t)w->intervals * 48000)
        w->intervals *= 2;
    }
  }
  bool ok = w->lo == lo && w->hi == hi;
  ReleaseSRWLockExclusive(&w->writer);
  return ok;
}

void wave_retain(struct wave* w) {
  if (w) InterlockedIncrement(&w->references);
}

static void drop_scan(struct scan_state* s) {
  if (!s) return;
  if (s->kernel) analyze_destroy(s->kernel);
  free(s->scratch);
  free(s->history);
  free(s);
}

void wave_release(struct wave* w) {
  if (w && !InterlockedDecrement(&w->references)) {
#ifdef WUFFS_VIEWER_WAVE_FFT
    drop_color(w->color);
#endif
    free(w->levels);
    free(w->hints);
    free(w->grid);
    drop_scan(w->scan);
    free(w);
  }
}

void wave_cancel(struct wave* w) {
  if (w) InterlockedExchange(&w->stopped, 1);
}

bool wave_cancelled(struct wave* w) {
  return !w || InterlockedCompareExchange(&w->stopped, 0, 0) != 0;
}

uint64_t wave_epoch(void* token) {
  struct wave* w = token;
  return wave_cancelled(w) ? 0 : (uint64_t)InterlockedCompareExchange64(&w->epoch, 0, 0);
}

static size_t stride(unsigned channels) {
  return 4 + 10 * channels;
}

static bool allocate_scan(struct wave* w, unsigned channels) {
  size_t row = stride(channels);
  size_t cells = (size_t)((w->hi - w->lo + w->cell_span - 1) / w->cell_span);
  struct scan_state* s = calloc(1, sizeof *s);
  if (!s) return false;
  for (unsigned k = 0; k < BANDS; k++) {
    unsigned delay = analyze_delay(k);
    if (delay > 16 * HOP) {
      free(s);
      return false;
    }
    s->delay[k] = delay;
    unsigned tail = (delay + HOP - 1) / HOP;
    if (s->tail < tail) s->tail = tail;
  }
  s->history = calloc((s->tail + 1) * channels, sizeof *s->history);
  s->kernel = analyze_create(channels);
  s->scratch = malloc(row * (w->count < PACKET ? w->count : PACKET));
  struct spectrum* grid = calloc(cells * channels, sizeof *grid);
  uint8_t* levels = calloc(w->count, row);
  if (!s->history || !s->kernel || !s->scratch || !grid || !levels) {
    drop_scan(s);
    free(levels);
    free(grid);
    return false;
  }
  // A coarse snapshot may already be visible to the display.
  AcquireSRWLockExclusive(&w->result);
  w->levels = levels;
  w->grid = grid;
  w->scan = s;
  w->channels = channels;
  ReleaseSRWLockExclusive(&w->result);
  return true;
}

// Keep unrounded energy for the current time cell between packets. Restore
// compressed values only when revisiting a partially known cell after a gap.
static void publish(struct wave* w) {
  struct scan_state* s = w->scan;
  if (!s->dirty) return;
  struct spectrum packed[8];
  for (unsigned c = 0; c < w->channels; c++) {
    double largest = 0;
    for (unsigned k = 0; k < BANDS; k++) {
      if (largest < s->energy[c][k]) largest = s->energy[c][k];
    }
    packed[c].scale = (float)(largest / 65535.0);
    double factor = largest > 0 ? 65535.0 / largest : 0;
    for (unsigned k = 0; k < BANDS; k++) {
      packed[c].weight[k] = (uint16_t)(s->energy[c][k] * factor + 0.5);
    }
  }
  AcquireSRWLockExclusive(&w->result);
  memcpy(w->grid + s->cell * w->channels, packed, w->channels * sizeof *packed);
  ReleaseSRWLockExclusive(&w->result);
  s->dirty = false;
}

static void select_cell(struct wave* w, size_t cell) {
  struct scan_state* s = w->scan;
  if (s->active && s->cell == cell) return;
  publish(w);
  s->active = true;
  s->cell = cell;
  for (unsigned c = 0; c < w->channels; c++) {
    const struct spectrum* v = w->grid + cell*w->channels + c;
    for (unsigned k = 0; k < BANDS; k++) s->energy[c][k] = (double)v->scale * v->weight[k];
  }
}

// The power envelope is delayed by a frequency-dependent amount. Keep
// enough observations to project each band back onto the same source hop,
// with weights given by the overlap of the two neighboring measurements.
// This history belongs to the scan, never to the ledger of seek intervals.
static bool step(struct wave* w) {
  struct scan_state* s = w->scan;
  double hop[8][BANDS] = {0};
  if (wave_cancelled(w) || !analyze_step(s->kernel, s->pcm, s->pending, hop)) return false;
  size_t slots = s->tail + 1;
  for (unsigned c = 0; c < w->channels; c++) {
    double* current = s->history[(s->steps % slots) * w->channels + c];
    for (unsigned k = 0; k < BANDS; k++) {
      // S16 mean-square energy is normalized. Exclude NaN, infinities
      // and invalid scaling before any packing conversion.
      if (!(hop[c][k] >= 0 && hop[c][k] <= 1e12)) return false;
      current[k] = hop[c][k] < 1e-30 ? 0 : hop[c][k];
    }
  }
  s->pending = 0;
  if (s->steps++ < s->tail) return true;
  size_t source = s->steps - slots;
  for (unsigned k = 0; k < BANDS; k++) {
    size_t i = (source + s->delay[k] / HOP) % slots;
    size_t j = (i + 1) % slots;
    double f = (double)(s->delay[k] % HOP) / HOP;
    for (unsigned c = 0; c < w->channels; c++) {
      hop[c][k] = (1.0-f)*s->history[i*w->channels + c][k] + f*s->history[j*w->channels + c][k];
    }
  }
  int64_t at = s->emitted;
  int64_t end = at + HOP;
  if (end > s->cursor) end = s->cursor;
  while (at < end) {
    size_t i = (size_t)((at - w->lo) / w->cell_span);
    int64_t n = w->cell_span - ((at - w->lo) % w->cell_span);
    if (n > end - at) n = end - at;
    select_cell(w, i);
    for (unsigned c = 0; c < w->channels; c++) {
      for (unsigned k = 0; k < BANDS; k++) s->energy[c][k] += (double)n * hop[c][k];
    }
    s->dirty = true;
    at += n;
  }
  s->emitted = end;
  return true;
}

static bool drain(struct wave* w) {
  struct scan_state* s = w->scan;
  if (s->pending && !step(w)) return false;
  if (s->emitted < s->cursor) {
    memset(s->pcm, 0, sizeof s->pcm);
    for (unsigned n = 0; n < s->tail; n++) {
      s->pending = HOP;
      if (!step(w)) return false;
    }
  }
  publish(w);
  return s->emitted == s->cursor;
}

static bool scan_spectrum(struct wave* w, int64_t a, int64_t b, const int16_t* p) {
  struct scan_state* s = w->scan;
  // Only fresh samples reach this point. Contiguous chunks carry the
  // filter and hop state, including repeated packet prefixes. A jump
  // flushes precisely the preceding run and never joins unrelated audio.
  if (a != s->cursor) {
    if (!drain(w)) return false;
    analyze_reset(s->kernel);
    s->steps = 0;
    s->cursor = s->emitted = a;
  }
  while (a < b) {
    size_t n = HOP - s->pending;
    if ((int64_t)n > b - a) n = (size_t)(b - a);
    memcpy(s->pcm + s->pending * w->channels, p, n*w->channels*sizeof *p);
    p += n * w->channels;
    s->pending += (unsigned)n;
    s->cursor = a += (int64_t)n;
    if (s->pending == HOP && !step(w)) return false;
  }
  publish(w);
  return true;
}

void wave_seal(struct wave* w) {
  if (!w) return;
  AcquireSRWLockExclusive(&w->writer);
  bool first = !InterlockedExchange(&w->sealed, 1);
  if (first) wave_overview_clear(w);
  if (first && w->scan && !wave_cancelled(w)) {
    if (w->scan->cursor > w->scan->emitted && drain(w)) {
      InterlockedIncrement64(&w->epoch);
    }
    if (w->hints) {
      AcquireSRWLockExclusive(&w->result);
      uint8_t* old = w->hints;
      w->hints = NULL;
      InterlockedIncrement64(&w->epoch);
      ReleaseSRWLockExclusive(&w->result);
      free(old);
    }
    drop_scan(w->scan);
    w->scan = NULL;
  }
  ReleaseSRWLockExclusive(&w->writer);
}

static bool tally(struct wave* w, int64_t a, int64_t b, const int16_t* p) {
  if (!scan_spectrum(w, a, b, p)) return false;
  size_t first = (size_t)((a - w->lo) / w->span);
  size_t stride_bytes = stride(w->channels);
  size_t bytes = 0;
  uint8_t* scratch = w->scan->scratch;
  uint8_t* dst = w->levels + first*stride_bytes;
  while (a < b) {
    int64_t n = w->span - ((a - w->lo) % w->span);
    if (n > b - a) n = b - a;
    if (wave_cancelled(w)) return false;
    uint8_t* t = scratch + bytes;
    memcpy(t, dst + bytes, stride_bytes);
    uint32_t known;
    memcpy(&known, t, 4);
    known += (uint32_t)n;
    memcpy(t, &known, 4);
    size_t values = (size_t)n * w->channels;
    if (!wuffs_wavetally__add_s16(wuffs_base__make_slice_u8(t + 4, stride_bytes - 4),
            wuffs_base__make_slice_u8((uint8_t*)p, values * 2), w->channels)) return false;
    p += values;
    bytes += stride_bytes;
    a += n;
  }
  AcquireSRWLockExclusive(&w->result);
  memcpy(dst, scratch, bytes);
  ReleaseSRWLockExclusive(&w->result);
  return true;
}

// Union a half-open interval into the ledger, tallying precisely the parts
// not yet known. Adjacent runs coalesce.
static bool insert(struct wave* w, int64_t start, size_t frames, unsigned channels,
                   const int16_t* p) {
  if (!w->count || wave_cancelled(w) || InterlockedCompareExchange(&w->sealed, 0, 0) ||
      (w->channels && w->channels != channels)) return false;
  int64_t a = start > w->lo ? start : w->lo;
  int64_t b = start + (int64_t)frames;
  if (b > w->hi) b = w->hi;
  if (b <= a) return true;
  if (!w->levels && !allocate_scan(w, channels)) return false;
  struct scan_state* s = w->scan;
  if (!s) return false;
  size_t i = 0, j = s->runs;
  while (i < j) {
    size_t m = i + (j-i)/2;
    if (s->seen[m].hi < a) i = m + 1;
    else j = m;
  }
  j = i;
  int64_t at = a, lo = a, hi = b;
  if ((i == s->runs || s->seen[i].lo > b) &&
      s->runs >= RUNS) return false;
  bool changed = false;
  while (j < s->runs && s->seen[j].lo <= b) {
    if (at < s->seen[j].lo) {
      if (!tally(w, at, s->seen[j].lo, p + (size_t)(at-start)*channels)) return false;
      changed = true;
    }
    if (lo > s->seen[j].lo) lo = s->seen[j].lo;
    if (hi < s->seen[j].hi) hi = s->seen[j].hi;
    at = s->seen[j++].hi;
  }
  if (at < b) {
    if (!tally(w, at, b, p + (size_t)(at-start)*channels)) return false;
    changed = true;
  }
  if (changed) {
    if (j < s->runs) memmove(s->seen+i+1, s->seen+j, (s->runs-j)*sizeof *s->seen);
    s->seen[i].lo = lo;
    s->seen[i].hi = hi;
    s->runs = s->runs - (j-i) + 1;
    InterlockedIncrement64(&w->epoch);
  }
  return true;
}

bool wave_append_s16(void* token, int64_t ns, uint32_t rate, unsigned channels,
                     const int16_t* pcm, size_t frames) {
  struct wave* w = token;
  if (!w || rate != 48000 || !channels || channels > 8 || (!pcm && frames) ||
      frames > UINT32_MAX || ns == INT64_MIN) return false;
  int64_t start = tick(ns);
  while (frames) {
    size_t n = frames > PACKET ? PACKET : frames;
    AcquireSRWLockExclusive(&w->writer);
    bool ok = insert(w, start, n, channels, pcm);
    ReleaseSRWLockExclusive(&w->writer);
    if (!ok) return false;
    frames -= n;
    pcm += n * channels;
    start += (int64_t)n;
  }
  return !wave_cancelled(w);
}

// The sequential worker may also receive a recent playback packet while
// far behind the active playhead. Keep a bounded, disjoint cache indexed by
// the same sample groups as the final result. Replacements never add twice.
// This packet may come from a fast seek and cannot seed spectral history.
void wave_hint_s16(struct wave* w, int64_t ns, unsigned channels, const int16_t* pcm, unsigned frames) {
  if (!w || !pcm || !frames || frames > HINTS || ns == INT64_MIN || wave_cancelled(w) ||
      !TryAcquireSRWLockExclusive(&w->writer)) return;
  int64_t a = tick(ns), b = a + frames;
  if (a < w->lo || b > w->hi || !w->scan || channels != w->channels ||
      a < w->scan->cursor || wave_cancelled(w)) goto done;
  size_t first = (size_t)((a - w->lo) / w->span);
  size_t row = stride(channels), nrows = 0;
  uint8_t* staging = w->scan->scratch;
  while (a < b) {
    int64_t n = w->span - ((a - w->lo) % w->span);
    if (n > b - a) n = b - a;
    uint8_t* t = staging + nrows*row;
    // The high half identifies the group, the low half counts its samples.
    uint32_t key = ((uint32_t)(first+nrows) << 16) | (uint32_t)n;
    memcpy(t, &key, 4);
    memset(t+4, 0, row-4);
    size_t values = (size_t)n*channels;
    if (!wuffs_wavetally__add_s16(wuffs_base__make_slice_u8(t+4, row-4),
            wuffs_base__make_slice_u8((uint8_t*)pcm, values*2), channels)) goto done;
    nrows++;
    pcm += values;
    a += n;
  }
  uint8_t* fresh = w->hints ? NULL : calloc(HINTS, row);
  if (!fresh && !w->hints) goto done;
  if (!TryAcquireSRWLockExclusive(&w->result)) {
    free(fresh);
    goto done;
  }
  if (fresh) w->hints = fresh;
  size_t at = first % HINTS;
  size_t head = nrows < HINTS-at ? nrows : HINTS-at;
  memcpy(w->hints + at*row, staging, head*row);
  if (head < nrows) memcpy(w->hints, staging + head*row, (nrows-head)*row);
  InterlockedIncrement64(&w->epoch);
  ReleaseSRWLockExclusive(&w->result);
done:
  ReleaseSRWLockExclusive(&w->writer);
}

static uint16_t root(uint64_t value) {
  uint32_t n = 0;
  for (uint32_t bit = 32768; bit; bit >>= 1) {
    uint32_t x = n | bit;
    if ((uint64_t)x * x <= value) n = x;
  }
  return (uint16_t)n;
}

static void band_ratios(const double energy[BANDS], uint8_t band[BANDS]) {
  double total = 0;
  for (unsigned k = 0; k < BANDS; k++) total += energy[k];
  if (!(total > 0)) return;
  double factor = 255.0 / total, carry = 0;
  unsigned previous = 0;
  for (unsigned k = 0; k < BANDS; k++) {
    carry += energy[k];
    unsigned current = (unsigned)(carry * factor + 0.5);
    band[k] = (uint8_t)(current - previous);
    previous = current;
  }
}

unsigned wave_overview_intervals(struct wave* w) {
  return wave_cancelled(w) ? 0 : w->intervals;
}

bool wave_overview_target(struct wave* w, unsigned slot, int64_t* pts) {
  if (!pts || !slot || slot >= wave_overview_intervals(w)) return false;
  // The slot is interior by at least 24000 ticks, even at signed limits.
  int64_t at = w->lo + (w->hi - w->lo) * slot / w->intervals;
  *pts = (at / 3) * 62500 + (at % 3) * 62500 / 3;
  return true;
}

bool wave_overview_sample(struct wave* w, unsigned slot, int64_t pts, unsigned channels,
                          const int16_t* pcm, size_t frames) {
  int64_t target;
  if (!pcm || !frames || frames > 48000 || pts == INT64_MIN || !channels || channels > 8 ||
      !wave_overview_target(w, slot, &target)) return false;
  int64_t offset = tick(target) - tick(pts);
  if (offset < 0 || (uint64_t)offset >= frames) return false;
  // Take only the packet containing the probe. Never substitute a
  // decoder's first output or preroll when a seek misses the interval.
  if (frames > HOP) {
    size_t skip = (size_t)offset > HOP / 2 ? (size_t)offset - HOP / 2 : 0;
    if (skip > frames - HOP) skip = frames - HOP;
    pcm += skip * channels;
    frames = HOP;
  }
  uint8_t sums[80] = {0};
  if (!wuffs_wavetally__add_s16(wuffs_base__make_slice_u8(sums, 10 * channels),
      wuffs_base__make_slice_u8((uint8_t*)pcm, frames * channels * 2), channels)) return false;
  struct wave_level level = {0};
  for (unsigned c = 0; c < channels; c++) {
    uint64_t sum;
    memcpy(&sum, sums + c*10, 8);
    level.rms[c] = root(sum / frames);
    memcpy(&level.peak[c], sums + c*10 + 8, 2);
    // Keep near-silent dither from setting the provisional reference.
    if (level.peak[c] <= 8 && level.rms[c] <= 3) level.peak[c] = level.rms[c] = 0;
  }
  uint64_t weight = frames * 255 * w->intervals / (uint64_t)(w->hi - w->lo);
  level.coverage = (uint8_t)(weight ? weight : 1);
  // The only writer here is the scan worker, before its sequential pass.
  if (wave_cancelled(w) || InterlockedCompareExchange(&w->sealed, 0, 0)) return false;
  if (w->sampled && w->sampled != channels) return false;
#ifdef WUFFS_VIEWER_WAVE_FFT
  struct wave_color* fresh = !w->sampled ? make_color(channels) : NULL;
  struct wave_color* color = fresh ? fresh : w->color;
  uint8_t shade[8][BANDS] = {0};
  double energy[8][BANDS];
  if (color && wave_fft_probe(color->plan, pcm, (unsigned)frames, energy)) {
    for (unsigned c = 0; c < channels; ++c) {
      if (level.peak[c]) band_ratios(energy[c], shade[c]);
    }
  }
#endif
  AcquireSRWLockExclusive(&w->result);
  bool ok = !w->levels && (!w->sampled || w->sampled == channels) &&
            !InterlockedCompareExchange(&w->sealed, 0, 0) && !wave_cancelled(w);
  if (ok) {
#ifdef WUFFS_VIEWER_WAVE_FFT
    if (color) {
      w->color = color;
      fresh = NULL;
      memcpy(color->bands + slot * channels, shade, channels * sizeof *shade);
    }
#endif
    w->overview[slot] = level;
    w->sampled = channels;
    // Narrow the buckets only at the end of a bisection level. A slow
    // drive can still give an overview if it cannot finish the last pass.
    unsigned step = w->intervals - slot;
    if (!w->spacing) w->spacing = w->intervals / 16;
    if (!(step & (step - 1)) && step < w->spacing) w->spacing = step;
    InterlockedIncrement64(&w->epoch);
  }
  ReleaseSRWLockExclusive(&w->result);
#ifdef WUFFS_VIEWER_WAVE_FFT
  drop_color(fresh);
#endif
  return ok;
}

void wave_overview_clear(struct wave* w) {
  if (!w) return;
  AcquireSRWLockExclusive(&w->result);
#ifdef WUFFS_VIEWER_WAVE_FFT
  struct wave_color* old = w->color;
  w->color = NULL;
#endif
  if (w->spacing) {
    // Preserve the channel count so even an aborted first packet can
    // publish a blank view to invalidate an already cached preview.
    memset(w->overview, 0, sizeof w->overview);
    w->spacing = 0;
    InterlockedIncrement64(&w->epoch);
  }
  ReleaseSRWLockExclusive(&w->result);
#ifdef WUFFS_VIEWER_WAVE_FFT
  drop_color(old);
#endif
}

static void coarse(const struct wave* w, size_t x, size_t width, struct wave_bin* b, bool color) {
  if (!w->spacing || (w->channels && w->sampled != w->channels)) return;
  // Prefer an already measured midpoint of the next, finer subdivision.
  // Never extrapolate beyond half a coarse interval or invent a spectrum.
  unsigned step = w->spacing > 1 ? w->spacing / 2 : 1;
  for (; step <= w->spacing; step *= 2) {
    size_t slot = ((2*x + 1) * w->intervals + step*width) / (2*step*width) * step;
    if (!slot || slot >= w->intervals) continue;
    const struct wave_level* level = w->overview + slot;
    if (!level->coverage) continue;
    memcpy(b->rms, level->rms, sizeof b->rms);
    memcpy(b->peak, level->peak, sizeof b->peak);
#ifdef WUFFS_VIEWER_WAVE_FFT
    if (color && w->color)
      memcpy(b->band, w->color->bands + slot * w->sampled, w->sampled * sizeof *b->band);
#else
    (void)color;
#endif
    b->coverage = (uint8_t)((level->coverage + step - 1) / step);
    return;
  }
}

// The output intervals and broadband fields are identical to the original
// waveform. Each pixel covers one or more complete sample groups.
static void envelope(const struct wave* w, size_t x, size_t width, struct wave_bin* out,
                     int64_t* begin, int64_t* end, bool hint) {
  size_t a = (x * w->count) / width;
  size_t b = ((x + 1) * w->count) / width;
  if (a == b) b++;
  *begin = (int64_t)a * w->span;
  *end = b == w->count ? w->hi - w->lo : (int64_t)b * w->span;
  uint64_t sums[8] = {0}, seen = 0;
  size_t row = stride(w->channels);
  for (size_t i = a; i < b; i++) {
    const uint8_t* t = hint ? w->hints + (i % HINTS)*row : w->levels + i*row;
    uint32_t count;
    memcpy(&count, t, 4);
    if (hint) {
      if ((count >> 16) != i) continue;
      count &= 65535;
    }
    if (!count) continue;
    seen += count;
    for (unsigned c = 0; c < w->channels; c++) {
      uint64_t sum;
      uint16_t peak;
      memcpy(&sum, t + 4 + c*10, 8);
      memcpy(&peak, t + 4 + c*10 + 8, 2);
      sums[c] += sum;
      if (peak > out->peak[c]) out->peak[c] = peak;
    }
  }
  if (!seen) return;
  uint64_t cov = seen*255/(uint64_t)(*end-*begin);
  if (hint && cov > 127) cov = 127;
  out->coverage = (uint8_t)(cov ? cov : 1);
  for (unsigned c = 0; c < w->channels; c++) out->rms[c] = root(sums[c]/seen);
}

bool wave_reference(void* token, unsigned* reference) {
  struct wave* w = token;
  if (!reference || !wave_epoch(w) || !TryAcquireSRWLockShared(&w->result)) return false;
  uint32_t hist[8193] = {0};
  uint32_t total = 0;
  size_t n = w->count < REFERENCE ? w->count : REFERENCE;
  for (size_t x = 0; x < n; x++) {
    struct wave_bin b = {0};
    int64_t lo, hi;
    if (w->levels) envelope(w, x, n, &b, &lo, &hi, false);
    if (!b.coverage && w->sampled) coarse(w, x, n, &b, false);
    if (!b.coverage) continue;
    unsigned value = 0;
    unsigned channels = w->channels ? w->channels : w->sampled;
    for (unsigned c = 0; c < channels; c++) {
      value += (unsigned)(3.0*sqrt(2.0*b.rms[c])+sqrt(2.0*b.peak[c])+0.5);
    }
    if (value) {
      hist[value] += b.coverage;
      total += b.coverage;
    }
  }
  ReleaseSRWLockShared(&w->result);
  uint32_t target = (95*total+99)/100;
  for (unsigned i = 0; i <= 8192; i++) {
    if (hist[i] >= target) {
      *reference = i;
      return true;
    }
    target -= hist[i];
  }
  return false;
}

// Scale by the fraction of each cell covered by the requested pixel.
// The sum over channels and spectral bands is never used for graph height.
static void colors(const struct wave* w, int64_t a, int64_t b, struct wave_bin* out) {
  for (unsigned c = 0; c < w->channels; c++) {
    if (!out->peak[c]) continue;
    double sum[BANDS] = {0};
    int64_t at = a;
    while (at < b) {
      size_t cell = (size_t)(at / w->cell_span);
      int64_t left = (int64_t)cell * w->cell_span;
      int64_t right = left + w->cell_span;
      if (right > w->hi - w->lo) right = w->hi - w->lo;
      int64_t next = right > b ? b : right;
      const struct spectrum* v = w->grid + cell*w->channels + c;
      double scale = (double)v->scale * (double)(next-at)/(double)(right-left);
      if (scale > 0) {
        for (unsigned k = 0; k < BANDS; k++) sum[k] += scale*v->weight[k];
      }
      at = next;
    }
    band_ratios(sum, out->band[c]);
  }
}

bool wave_view(void* token, int64_t lo_ns, int64_t hi_ns, size_t width,
               struct wave_bin* out, unsigned* channels) {
  struct wave* w = token;
  if (!out || !channels || !width || width > LIMIT || !wave_epoch(w) ||
      !TryAcquireSRWLockShared(&w->result)) return false;
  if (tick(lo_ns) != w->lo || tick(hi_ns) != w->hi || (!w->levels && !w->sampled)) {
    ReleaseSRWLockShared(&w->result);
    return false;
  }
  *channels = w->channels ? w->channels : w->sampled;
  memset(out, 0, sizeof *out * width);
  for (size_t x = 0; x < width; x++) {
    int64_t a, b;
    if (w->levels) {
      envelope(w, x, width, out+x, &a, &b, false);
      if (out[x].coverage) colors(w, a, b, out+x);
      else if (w->hints) envelope(w, x, width, out+x, &a, &b, true);
    }
    if (!out[x].coverage && w->sampled) coarse(w, x, width, out+x, true);
  }
  ReleaseSRWLockShared(&w->result);
  return true;
}
#endif
