#include "av1_frame_frontier.h"

#include <string.h>

_Static_assert(AV1_FRAME_SURFACES <= 16, "dependency mask fits uint16_t");
_Static_assert(AV1_FRAME_SLOTS + AV1_FRAME_LOOKAHEAD * 2 <= UINT8_MAX,
               "logical and queued pins fit uint8_t");

static av1_frame_event* event_at(av1_frame_frontier* queue, uint64_t ticket) {
  return &queue->events[ticket % AV1_FRAME_LOOKAHEAD];
}

static const av1_frame_event* const_event_at(const av1_frame_frontier* queue, uint64_t ticket) {
  return &queue->events[ticket % AV1_FRAME_LOOKAHEAD];
}

static void release_surface(av1_frame_frontier* queue, int surface) {
  av1_frame_surface* entry = &queue->surfaces[surface];
  if (--entry->pins == 0) {
    entry->decoded = false;
  }
}

static void av1_frontier_replace_slot(av1_frame_frontier* queue, int slot, int surface) {
  int old = queue->slots[slot];
  if (old == surface) {
    return;
  }
  if (surface >= 0) {
    queue->surfaces[surface].pins++;
  }
  if (old >= 0) {
    release_surface(queue, old);
  }
  queue->slots[slot] = (int8_t)surface;
}

void av1_frame_frontier_init(av1_frame_frontier* queue) {
  memset(queue, 0, sizeof *queue);
  memset(queue->slots, -1, sizeof queue->slots);
}

bool av1_frame_frontier_invalidate(av1_frame_frontier* queue, uint8_t valid_slots) {
  for (int slot = 0; slot < AV1_FRAME_SLOTS; slot++) {
    if ((valid_slots & (1u << slot)) && queue->slots[slot] < 0) {
      return false;
    }
  }
  for (int slot = 0; slot < AV1_FRAME_SLOTS; slot++) {
    if (!(valid_slots & (1u << slot))) {
      av1_frontier_replace_slot(queue, slot, -1);
    }
  }
  return true;
}

av1_frame_push_result av1_frame_frontier_push(av1_frame_frontier* queue, av1_frame_intent intent,
                                             uint64_t* ticket) {
  if (queue->next - queue->front >= AV1_FRAME_LOOKAHEAD) {
    return AV1_FRAME_PUSH_FULL;
  }
  if (!ticket || queue->next == UINT64_MAX ||
      intent.primary_slot < -1 || intent.primary_slot >= AV1_FRAME_SLOTS ||
      intent.existing_slot < -1 || intent.existing_slot >= AV1_FRAME_SLOTS ||
      (intent.refresh_slots & ~intent.valid_slots)) {
    return AV1_FRAME_PUSH_INVALID;
  }

  av1_frame_event event = {
      .ticket = queue->next, .state = AV1_FRAME_QUEUED, .surface = -1,
      .primary_surface = -1, .shown = intent.shown,
  };
  memset(event.references, -1, sizeof event.references);
  if (intent.existing_slot >= 0) {
    if (!intent.shown || intent.reference_mask || intent.primary_slot >= 0 ||
        queue->slots[intent.existing_slot] < 0) {
      return AV1_FRAME_PUSH_INVALID;
    }
    event.state = AV1_FRAME_EXISTING;
    event.surface = queue->slots[intent.existing_slot];
  }

  for (int slot = 0; slot < AV1_FRAME_SLOTS; slot++) {
    const uint8_t bit = (uint8_t)(1u << slot);
    const int surface = queue->slots[slot];
    if (((intent.valid_slots & ~intent.refresh_slots) & bit) && surface < 0) {
      return AV1_FRAME_PUSH_INVALID;
    }
    if (intent.reference_mask & bit) {
      if (surface < 0) {
        return AV1_FRAME_PUSH_INVALID;
      }
      event.references[slot] = (int8_t)surface;
      event.dependency_mask |= (uint16_t)(1u << surface);
    }
  }
  if (intent.primary_slot >= 0) {
    event.primary_surface = event.references[intent.primary_slot];
    if (event.primary_surface < 0) {
      return AV1_FRAME_PUSH_INVALID;
    }
  }
  if (event.surface < 0) {
    for (int surface = 0; surface < AV1_FRAME_SURFACES; surface++) {
      if (queue->surfaces[surface].pins == 0) {
        event.surface = (int8_t)surface;
        break;
      }
    }
    if (event.surface < 0) {
      return AV1_FRAME_PUSH_FULL;
    }
  }

  // The queued snapshot pins its producers and output before a refresh may
  // drop the last logical binding for a producer.
  for (int surface = 0; surface < AV1_FRAME_SURFACES; surface++) {
    if (event.dependency_mask & (1u << surface)) {
      queue->surfaces[surface].pins++;
    }
  }
  queue->surfaces[event.surface].pins++;
  for (int slot = 0; slot < AV1_FRAME_SLOTS; slot++) {
    const uint8_t bit = (uint8_t)(1u << slot);
    if (!(intent.valid_slots & bit)) {
      av1_frontier_replace_slot(queue, slot, -1);
    } else if (intent.refresh_slots & bit) {
      av1_frontier_replace_slot(queue, slot, event.surface);
    }
  }
  *event_at(queue, queue->next) = event;
  *ticket = queue->next++;
  return AV1_FRAME_PUSH_OK;
}

const av1_frame_event* av1_frame_frontier_event(const av1_frame_frontier* queue, uint64_t ticket) {
  if (ticket < queue->front || ticket >= queue->next) {
    return NULL;
  }
  return const_event_at(queue, ticket);
}

size_t av1_frame_frontier_start(av1_frame_frontier* queue, size_t capacity, uint64_t* tickets) {
  uint16_t available = 0;
  for (int i = 0; i < AV1_FRAME_SURFACES; i++) {
    if (queue->surfaces[i].decoded) {
      available |= (uint16_t)(1u << i);
    }
  }
  size_t count = 0;
  for (uint64_t t = queue->front; count < capacity && t < queue->next; t++) {
    av1_frame_event* event = event_at(queue, t);
    if (event->state == AV1_FRAME_FAILED) {
      break;
    }
    if (event->state == AV1_FRAME_QUEUED && (event->dependency_mask & ~available) == 0) {
      event->state = AV1_FRAME_RUNNING;
      tickets[count++] = t;
    }
  }
  return count;
}

bool av1_frame_frontier_finish(av1_frame_frontier* queue, uint64_t ticket, bool success) {
  if (ticket < queue->front || ticket >= queue->next) {
    return false;
  }
  av1_frame_event* event = event_at(queue, ticket);
  if (event->state != AV1_FRAME_RUNNING) {
    return false;
  }
  event->state = success ? AV1_FRAME_DECODED : AV1_FRAME_FAILED;
  queue->surfaces[event->surface].decoded = success;
  return true;
}

const av1_frame_event* av1_frame_frontier_next(const av1_frame_frontier* queue) {
  const av1_frame_event* event = av1_frame_frontier_event(queue, queue->front);
  if (event && (event->state == AV1_FRAME_DECODED || event->state == AV1_FRAME_FAILED ||
                (event->state == AV1_FRAME_EXISTING && queue->surfaces[event->surface].decoded))) {
    return event;
  }
  return NULL;
}

bool av1_frame_frontier_pop(av1_frame_frontier* queue) {
  const av1_frame_event* event = av1_frame_frontier_next(queue);
  if (!event || event->state == AV1_FRAME_FAILED) {
    return false;
  }
  for (int i = 0; i < AV1_FRAME_SURFACES; i++) {
    if (event->dependency_mask & (1u << i)) {
      release_surface(queue, i);
    }
  }
  release_surface(queue, event->surface);
  queue->front++;
  return true;
}
