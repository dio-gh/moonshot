#ifndef MOONSHOT_TRANSPORT_SOUND_H
#define MOONSHOT_TRANSPORT_SOUND_H

#include "transport.h"
#include <string.h>

// The elementary stream is read a PES at a time. Never walk or retain a
// file's worth of TS packet positions in order to start the audio device.
// Metadata, origin and codec are known once the first payload has arrived.
struct transport_sound {
  struct ts_audio* cursor;
  FILE* file;
  audio_continue live;
  void* ctx;
  struct sound_stream track;
  int64_t origin;
  const uint8_t* data;
  size_t available;
  uint64_t position;
  enum audio_decode_result status;
  const char* message;
};

static inline bool transport_sound_start(struct transport_sound* s, FILE* file, uint64_t id,
                                        audio_continue live, void* ctx) {
  *s = (struct transport_sound){.file = file, .live = live, .ctx = ctx};
  s->cursor = classic_transport_begin(file, id, live, ctx, &s->message);
  if (!s->cursor) {
    s->status = live && !live(ctx) ? AUDIO_DECODE_STOPPED : AUDIO_DECODE_ERROR;
    return false;
  }
  s->status = classic_transport_next(s->cursor, &s->track, &s->data, &s->available,
                                     &s->origin, &s->message);
  if (s->origin < 0) s->origin = 0;
  if (!s->available && s->status == AUDIO_DECODE_COMPLETE) s->status = AUDIO_DECODE_NO_TRACK;
  return s->status == AUDIO_DECODE_COMPLETE;
}

static inline bool transport_sound_rewind(struct transport_sound* s) {
  classic_transport_end(s->cursor);
  return transport_sound_start(s, s->file, s->track.id, s->live, s->ctx);
}

static inline size_t transport_sound_take(struct transport_sound* s, uint8_t* data, size_t count) {
  size_t used = 0;
  while (used < count && s->status == AUDIO_DECODE_COMPLETE) {
    if (!s->available) {
      int64_t pts;
      s->status = classic_transport_next(s->cursor, NULL, &s->data, &s->available,
                                         &pts, &s->message);
      if (s->status != AUDIO_DECODE_COMPLETE || !s->available) break;
    }
    size_t n = count - used;
    if (n > s->available) n = s->available;
    if (data) memcpy(data + used, s->data, n);
    used += n;
    s->position += n;
    s->data += n;
    s->available -= n;
  }
  return used;
}

#endif
