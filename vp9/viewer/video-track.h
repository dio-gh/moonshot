#ifndef MOONSHOT_VIEWER_VIDEO_TRACK_H
#define MOONSHOT_VIEWER_VIDEO_TRACK_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// Keep file-local IDs separate from the numbered presentation targets
// within a coded stream. A zero in either field means automatic selection.
struct video_request {
  uint64_t track;
  uint32_t view;
};

enum { VIDEO_CHOICE_LIMIT = 64 };
struct video_choice {
  uint64_t id;
  char name[128];
};
struct video_choices {
  struct video_choice tracks[VIDEO_CHOICE_LIMIT];
  unsigned count, selected;
};

static inline void video_choice_add(struct video_choices* list, uint64_t id, const char* name) {
  if (!id || list->count >= VIDEO_CHOICE_LIMIT) return;
  for (unsigned i = 0; i < list->count; ++i)
    if (list->tracks[i].id == id) return;
  struct video_choice* choice = &list->tracks[list->count++];
  choice->id = id;
  if (name) memcpy(choice->name, name, sizeof choice->name);
  else choice->name[0] = 0;
}

#if defined(WUFFS_VP9_VIEWER) && defined(WUFFS_VIEWER_AV1) && defined(WUFFS_VIEWER_AVC)
#define VIEWER_VIDEO_TRACKS 1
// Each worker binds a by-value snapshot of the request while holding the
// same lock that pins its generation. No shared "current stream" pointer.
void viewer_video_bind(struct video_request request);
struct video_request viewer_video_request(void);
static inline bool viewer_video_accept(uint64_t id) {
  uint64_t track = viewer_video_request().track;
  return !track || track == id;
}
#else
static inline bool viewer_video_accept(uint64_t id) {
  (void)id;
  return true;
}
#endif

#endif
