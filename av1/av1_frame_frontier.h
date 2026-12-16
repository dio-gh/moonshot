#ifndef MOONSHOT_AV1_FRAME_FRONTIER_H
#define MOONSHOT_AV1_FRAME_FRONTIER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  AV1_FRAME_SLOTS = 8,
  AV1_FRAME_LOOKAHEAD = 8,
  AV1_FRAME_SURFACES = AV1_FRAME_SLOTS + AV1_FRAME_LOOKAHEAD,
};

typedef enum {
  AV1_FRAME_QUEUED,
  AV1_FRAME_RUNNING,
  AV1_FRAME_DECODED,
  AV1_FRAME_FAILED,
  AV1_FRAME_EXISTING,
} av1_frame_state;

typedef struct {
  uint8_t valid_slots;
  uint8_t refresh_slots;
  uint8_t reference_mask;
  int8_t primary_slot;  // -1 for frame defaults.
  int8_t existing_slot;  // -1 for a newly coded picture.
  bool shown;
} av1_frame_intent;

typedef struct {
  uint64_t ticket;
  av1_frame_state state;
  uint16_t dependency_mask;
  int8_t surface;
  int8_t references[AV1_FRAME_SLOTS];
  int8_t primary_surface;
  bool shown;
} av1_frame_event;

typedef struct {
  uint8_t pins;
  bool decoded;
} av1_frame_surface;

typedef struct {
  av1_frame_event events[AV1_FRAME_LOOKAHEAD];
  av1_frame_surface surfaces[AV1_FRAME_SURFACES];
  int8_t slots[AV1_FRAME_SLOTS];
  uint64_t front;
  uint64_t next;
} av1_frame_frontier;

typedef enum {
  AV1_FRAME_PUSH_OK,
  AV1_FRAME_PUSH_FULL,
  AV1_FRAME_PUSH_INVALID,
} av1_frame_push_result;

// The coordinator owns this state. Workers receive frozen event inputs and
// report results after completing their writes to the corresponding surface.
void av1_frame_frontier_init(av1_frame_frontier* queue);

// A sequence update may invalidate logical slots while queued snapshots keep
// their existing pins. Pass the validated post-sequence mask from Wuffs.
bool av1_frame_frontier_invalidate(av1_frame_frontier* queue, uint8_t valid_slots);

// The intent describes a validated header. Resolve all sources against the
// pre-refresh slot map, then publish the new speculative header bindings.
av1_frame_push_result av1_frame_frontier_push(av1_frame_frontier* queue, av1_frame_intent intent,
                                             uint64_t* ticket);

const av1_frame_event* av1_frame_frontier_event(const av1_frame_frontier* queue, uint64_t ticket);

// Reserve up to capacity runnable jobs in coded order. Show-existing
// events require no worker. The caller supplies capacity result entries.
size_t av1_frame_frontier_start(av1_frame_frontier* queue, size_t capacity, uint64_t* tickets);
bool av1_frame_frontier_finish(av1_frame_frontier* queue, uint64_t ticket, bool success);

// Drain display events and failures in coded order even when workers
// complete in a different order. A failure stays at the front for reporting.
const av1_frame_event* av1_frame_frontier_next(const av1_frame_frontier* queue);
bool av1_frame_frontier_pop(av1_frame_frontier* queue);

#endif
