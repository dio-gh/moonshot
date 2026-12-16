#ifndef MOONSHOT_VIDEO_QUEUE_H
#define MOONSHOT_VIDEO_QUEUE_H

#include "vp9window.h"
#include <stdlib.h>

enum { VIDEO_MAX_QUEUE_SLOTS = 12 };

// Called with the queue lock held and no unpublished writer. A new picture
// size may lower the physical ring length after playback has already begun.
// Preserve the wrapped ready range in display order. Drop spare allocations,
// otherwise rotating the original ring eventually allocates the larger
// picture in every slot even when only two pictures can be ready at once.
static inline void video_shrink_queue(struct bitmap* queue, unsigned slots,
                                      unsigned first, unsigned ready) {
  struct bitmap saved[VIDEO_MAX_QUEUE_SLOTS];
  for (unsigned i = 0; i < ready; ++i) {
    unsigned src = (first + i) % slots;
    saved[i] = queue[src];
    queue[src] = (struct bitmap){0};
  }
  for (unsigned i = 0; i < slots; ++i) {
    free(queue[i].pixels);
    queue[i] = (struct bitmap){0};
  }
  for (unsigned i = 0; i < ready; ++i) queue[i] = saved[i];
}

// A superseded picture can return to the producer slot via display history.
// Keep useful capacity, but release an unnecessarily large allocation when
// retaining one such buffer per slot would exceed the normal AV1 budget.
static inline void video_trim_slot(struct bitmap* slot, size_t needed_cells, unsigned slots) {
  size_t budget_cells = (192u * 1024u * 1024u) / sizeof(*slot->pixels);
  if (slot->capacity > needed_cells && slot->capacity > budget_cells / slots) {
    free(slot->pixels);
    *slot = (struct bitmap){0};
  }
}

#endif
