#ifndef MOONSHOT_MATROSKA_RESOLVER_H
#define MOONSHOT_MATROSKA_RESOLVER_H

#include "matroska_chapters.h"

enum { MATROSKA_ROSTER_LIMIT = 8 };  // Includes the user-selected source, index 0.
struct matroska_roster;

// Probe the open Matroska input and rewind it. For an ordered edition,
// transfer the program (free with free) and, only if external segments were
// needed, one reference to the immutable roster. Otherwise both are NULL.
// Failure returns a diagnostic with both outputs NULL.
const char* matroska_resolve_program(FILE* root, const wchar_t* selected_path,
                                     bool (*live)(void*), void* context,
                                     struct matroska_program** out,
                                     struct matroska_roster** roster);

// As above with borrowed, previously scanned root metadata. This does not
// change the input position. The metadata must belong to this same stream.
// A returned roster guarantees a full, bounded top-level probe on the
// pinned root matching both its SegmentUUID and chapter bytes, before
// sibling discovery. It does not validate track or packet contents.
const char* matroska_resolve_metadata(FILE* root, const wchar_t* selected_path,
                                      const struct matroska_chapter_data* data,
                                      bool (*live)(void*), void* context,
                                      struct matroska_program** out,
                                      struct matroska_roster** roster);

// Thread-safe. Retain the roster before leaving the lock that protects
// its owner. NULL is accepted by all four functions and returns NULL or 0.
struct matroska_roster* matroska_roster_retain(struct matroska_roster* roster);
void matroska_roster_release(struct matroska_roster* roster);
size_t matroska_roster_count(const struct matroska_roster* roster);

// Independent binary stream at byte zero, on the same verified file object.
// Close with fclose. Automatic sibling permission is for the verified
// Matroska stream only, never its sidecars or any content-directed path.
FILE* matroska_roster_open(const struct matroska_roster* roster, size_t source);

#endif
