// A single, preallocated mailbox shared by the analysis worker and the
// forward PCM producer. None of this is reached from the WASAPI callback.
// Old sessions may outlive the UI. Each attached producer holds one
// reference until joined. A track change gets a new mailbox.
#ifndef MOONSHOT_VIEWER_WAVE_FEED_H
#define MOONSHOT_VIEWER_WAVE_FEED_H

#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { WAVE_FEED_FRAMES = 1024 };
struct wave_feed {
  volatile LONG references;
  volatile LONG layout;  // Actual raw source layout, zero until confirmed.
  volatile LONG state;   // Empty, writing, ready, reading.
  int64_t pts;
  unsigned frames;
  int16_t pcm[WAVE_FEED_FRAMES * 8];
};

static inline void wave_feed_drop(struct wave_feed* feed) {
  if (feed && !InterlockedDecrement(&feed->references)) free(feed);
}

// The callback copy is bounded. An occupied mailbox means skip the packet.
// Comparing complete layouts rejects endpoint downmix and speaker changes.
static inline void wave_feed_offer(struct wave_feed* feed, int64_t pts, unsigned layout,
                                   const int16_t* pcm, size_t frames) {
  unsigned n = layout & 255;
  if (!feed || !frames || !pcm || !n || n > 8 || pts == INT64_MIN ||
      (unsigned)InterlockedCompareExchange(&feed->layout, 0, 0) != layout ||
      InterlockedCompareExchange(&feed->state, 1, 0)) return;
  if (frames > WAVE_FEED_FRAMES) frames = WAVE_FEED_FRAMES;
  memcpy(feed->pcm, pcm, frames*n*sizeof *pcm);
  feed->frames = (unsigned)frames;
  feed->pts = pts;
  InterlockedExchange(&feed->state, 2);
}
#endif
