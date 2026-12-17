#ifndef MOONSHOT_VIEWER_SPEAKER_MASK_H
#define MOONSHOT_VIEWER_SPEAKER_MASK_H

// A missing or inconsistent mask cannot promise any surround speakers.
// Conventional mono/stereo formats need no mask. The 18 named positions
// use the same bit indices in Windows and our decoded PCM.
static inline uint32_t mix_speaker_mask(const WAVEFORMATEX* mix) {
  if (!mix || !mix->nChannels) return 0;
  if (mix->nChannels == 1) return 0x4;
  if (mix->nChannels == 2) return 0x3;
  if (mix->wFormatTag != WAVE_FORMAT_EXTENSIBLE || mix->cbSize < 22) return 0;
  uint32_t mask = ((const WAVEFORMATEXTENSIBLE*)mix)->dwChannelMask;
  if (mask & ~UINT32_C(0x3FFFF)) return 0;
  unsigned count = 0;
  for (uint32_t m = mask; m; m &= m - 1) ++count;
  return count == mix->nChannels ? mask : 0;
}

#endif
