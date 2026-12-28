#include "hevc_framing.h"
#include "hevc_host.h"
#include <stdlib.h>
#include <string.h>

// Expose the small stack framer. hevc_host.c owns the implementation.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__MODULES
#define WUFFS_NONMONOLITHIC
#include "wuffs-hevc.c"

typedef char hevc_framer_stack_bound[sizeof(wuffs_hevc__framer) <= 512 ? 1 : -1];

static bool frame_init(wuffs_hevc__framer* f) {
  return !wuffs_hevc__framer__initialize(f, sizeof *f, WUFFS_VERSION, 0).repr;
}

static bool frame_visit(wuffs_hevc__framer* f, uint8_t* src, size_t length, unsigned width, bool compat,
                        unsigned* sample_prefix, hevc_nal_visit visit, void* context) {
  wuffs_base__slice_u8 input = wuffs_base__make_slice_u8(src, length);
  if (!src || !visit || !wuffs_hevc__framer__start(f, input, width, compat)) {
    return false;
  }
  for (;;) {
    unsigned result = wuffs_hevc__framer__next(f, input);
    if (result != 2) {
      if (result == 1 && sample_prefix) {
        *sample_prefix = wuffs_hevc__framer__width(f);
      }
      return result == 1;
    }
    uint64_t start = wuffs_hevc__framer__offset(f);
    uint64_t size = wuffs_hevc__framer__size(f);
    if (start > length || size > length - start || !visit(context, src + start, (size_t)size)) {
      return false;
    }
  }
}

static bool frame_units(uint8_t* src, size_t length, unsigned width, bool compat,
                        unsigned* sample_prefix, hevc_nal_visit visit, void* context) {
  wuffs_hevc__framer f;
  return frame_init(&f) &&
         frame_visit(&f, src, length, width, compat, sample_prefix, visit, context);
}

bool hevc_read_hvcc(uint8_t* config, size_t length, bool matroska_compat,
                    unsigned* sample_prefix, hevc_nal_visit visit, void* context) {
  return sample_prefix && frame_units(config, length, 0, matroska_compat, sample_prefix, visit, context);
}

bool hevc_read_sample(uint8_t* sample, size_t length, unsigned prefix,
                      hevc_nal_visit visit, void* context) {
  return prefix && frame_units(sample, length, prefix, false, NULL, visit, context);
}

bool hevc_read_matroska_sample(uint8_t* sample, size_t length, unsigned prefix,
                               hevc_nal_visit visit, void* context) {
  return prefix && frame_units(sample, length, prefix, true, NULL, visit, context);
}

const char* hevc_probe_nal(const uint8_t* nal, size_t size, unsigned* type, bool* first_slice) {
  if (!nal || !type || !first_slice) {
    return "bad HEVC NAL probe";
  }
  wuffs_hevc__framer f;
  if (!frame_init(&f)) {
    return "HEVC probe initialization failed";
  }
  unsigned g = wuffs_hevc__framer__probe(&f, wuffs_base__make_slice_u8((uint8_t*)nal, size));
  if (g > 127) {
    return g == UINT32_MAX ? "invalid HEVC NAL header" : "unsupported HEVC layer";
  }
  *type = g & 63;
  *first_slice = (g & 64) != 0;
  return NULL;
}

bool hevc_read_annex_b_sample(uint8_t* src, size_t length,
                              hevc_nal_visit visit, void* context) {
  if (!src || !visit || length < 6) {
    return false;
  }
  wuffs_hevc__framer f;
  if (!frame_init(&f)) {
    return false;
  }
  bool ok = false;
  for (size_t i = 0; i < length;) {
    unsigned code = wuffs_hevc__framer__scan(&f, wuffs_base__make_slice_u8(src + i, length - i));
    size_t used = (size_t)wuffs_hevc__framer__consumed(&f);
    size_t bytes = (size_t)wuffs_hevc__framer__size(&f);
    if (!code || !used || used > length - i || bytes > used) {
      break;
    }
    if (!i) {
      // Only accept the four-byte start code at the very beginning.
      if (code != 2 || used != 4 || bytes) {
        break;
      }
    } else if (bytes < 2 || !visit(context, src + i, bytes)) {
      break;
    }
    i += used;
    if (code == 1) {
      ok = i == length;
      break;
    }
  }
  return ok;
}

bool hevc_read_annex_b(FILE* file, size_t max_nal, hevc_nal_visit visit, void* context) {
  if (!file || !visit || max_nal < 2) {
    return false;
  }
  wuffs_hevc__framer f;
  if (!frame_init(&f)) {
    return false;
  }
  uint8_t buffer[65536];
  uint8_t* nal = NULL;
  size_t size = 0, capacity = 0, count;
  bool have_start = false, ok = false;
  while ((count = fread(buffer, 1, sizeof buffer, file)) != 0) {
    for (size_t i = 0; i < count;) {
      wuffs_base__slice_u8 input = wuffs_base__make_slice_u8(buffer + i, count - i);
      unsigned result = wuffs_hevc__framer__scan(&f, input);
      size_t used = (size_t)wuffs_hevc__framer__consumed(&f);
      uint64_t zeros = wuffs_hevc__framer__prepend(&f);
      size_t bytes = (size_t)wuffs_hevc__framer__size(&f);
      if (!result || !used || used > count - i || bytes > used ||
          zeros > max_nal - size || bytes > max_nal - size - zeros) {
        goto done;
      }
      if (bytes) {
        size_t needed = size + (size_t)zeros + bytes;
        if (needed > capacity) {
          size_t cap = capacity ? capacity : (max_nal < 4096 ? max_nal : 4096);
          while (cap < needed) {
            cap = cap > max_nal / 2 ? max_nal : cap * 2;
          }
          uint8_t* p = realloc(nal, cap);
          if (!p) {
            goto done;
          }
          nal = p;
          capacity = cap;
        }
        memset(nal + size, 0, (size_t)zeros);
        memcpy(nal + size + (size_t)zeros, buffer + i, bytes);
        size = needed;
      }
      if (result == 2) {
        if (have_start && (size < 2 || !visit(context, nal, size))) {
          goto done;
        }
        have_start = true;
        size = 0;
      }
      i += used;
    }
  }
  ok = !ferror(file) && have_start && size >= 2 && visit(context, nal, size);
done:
  free(nal);
  return ok;
}
