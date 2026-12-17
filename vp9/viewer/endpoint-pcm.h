#ifndef MOONSHOT_VIEWER_ENDPOINT_PCM_H
#define MOONSHOT_VIEWER_ENDPOINT_PCM_H

// A default-device change can put buffered surround PCM on a stereo
// endpoint. Keep ring offsets and preview pages in source frames. Only
// convert the samples handed to the actual endpoint, after rate matching.
#ifdef WUFFS_VIEWER_MP4_AUDIO
#define WUFFS_NONMONOLITHIC
#include "wuffs-aac.c"
#include "../../aac/downmix_matrix.h"
#include "speaker-mask.h"
void aac_pcm_pin_worker_speakers(void);
#endif

struct endpoint_pcm {
  unsigned channels;
  uint32_t mask;
#ifdef WUFFS_VIEWER_MP4_AUDIO
  wuffs_aac__downmixer* stereo;
  wuffs_aac__downmixer* mono;
#endif
};

static void close_endpoint_pcm(struct endpoint_pcm* out) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
  free(out->stereo);
  free(out->mono);
#endif
  *out = (struct endpoint_pcm){0};
}

#ifdef WUFFS_VIEWER_MP4_AUDIO
// Called at endpoint negotiation only, outside the render loop. The
// coefficients and S16 rounding match the normal producer-side downmix.
static bool prepare_endpoint_pcm(struct endpoint_pcm* out, unsigned channels,
                                 uint32_t mask, uint32_t speakers) {
  close_endpoint_pcm(out);
  out->channels = channels;
  out->mask = mask;
  if (channels == 1) return true;
  if (channels > 2) {
    uint32_t source = mask ? mask : opus_speaker_layouts[channels].mask;
    if ((source & speakers) == source) return true;
    struct aac_downmix_matrix matrix;
    if (!aac_downmix_stereo_matrix(channels, source, &matrix)) return false;
    out->stereo = wuffs_aac__downmixer__alloc();
    if (!out->stereo || wuffs_aac__downmixer__configure(out->stereo, channels, 2).repr)
      return false;
    for (unsigned i = 0; i < 2; ++i) {
      for (unsigned j = 0; j < channels; ++j) {
        if (wuffs_aac__downmixer__set_coefficient(out->stereo, i, j,
              (uint32_t)matrix.coefficient[i][j]).repr) return false;
      }
    }
    out->channels = 2;
    out->mask = 0;
  }
  if (speakers == 0x4) {
    // Mono devices hear a centered half-sum of the same stereo samples.
    out->mono = wuffs_aac__downmixer__alloc();
    if (!out->mono || wuffs_aac__downmixer__configure(out->mono, 2, 1).repr ||
        wuffs_aac__downmixer__set_coefficient(out->mono, 0, 0, 16384).repr ||
        wuffs_aac__downmixer__set_coefficient(out->mono, 0, 1, 16384).repr) return false;
    out->channels = 1;
    out->mask = 0;
  }
  return true;
}
#endif

static bool copy_endpoint_pcm(const struct endpoint_pcm* out, unsigned channels, BYTE* dst,
                              const int16_t* src, size_t frames) {
#ifdef WUFFS_VIEWER_MP4_AUDIO
  if (out->mono || out->stereo) {
    uint8_t scratch[256 * 4];
    while (frames) {
      size_t n = frames < 256 ? frames : 256;
      uint8_t* input = (uint8_t*)src;
      if (out->stereo) {
        uint8_t* stereo = out->mono ? scratch : dst;
        if (wuffs_aac__downmixer__mix(out->stereo,
                wuffs_base__make_slice_u8(stereo, n * 4),
                wuffs_base__make_slice_u8(input, n * channels * 2)) != n) return false;
        input = stereo;
      }
      if (out->mono && wuffs_aac__downmixer__mix(out->mono,
              wuffs_base__make_slice_u8(dst, n * 2),
              wuffs_base__make_slice_u8(input, n * 4)) != n) return false;
      dst += n * out->channels * 2;
      src += n * channels;
      frames -= n;
    }
    return true;
  }
#else
  (void)out;
#endif
  memcpy(dst, src, frames * channels * sizeof *src);
  return true;
}

#endif
