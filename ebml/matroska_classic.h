#ifndef MOONSHOT_MATROSKA_CLASSIC_H
#define MOONSHOT_MATROSKA_CLASSIC_H

#include <string.h>

// Matroska Codec Mappings. VfW requires a second identification from the
// BITMAPINFOHEADER in CodecPrivate. Microsoft MPEG-4 V3 is a different codec.
enum matroska_classic_id {
  MKV_UNKNOWN, MKV_VP8, MKV_MPEG4, MKV_H263, MKV_MJPEG, MKV_MPEG12, MKV_VFW,
};

static inline enum matroska_classic_id matroska_classic_id(const char* id) {
  if (!strcmp(id, "V_VP8")) return MKV_VP8;
  if (!strcmp(id, "V_MPEG4/ISO/SP") || !strcmp(id, "V_MPEG4/ISO/ASP") ||
      !strcmp(id, "V_MPEG4/ISO/AP")) return MKV_MPEG4;
  if (!strcmp(id, "V_MPEG1") || !strcmp(id, "V_MPEG2")) return MKV_MPEG12;
  if (!strcmp(id, "V_MJPEG")) return MKV_MJPEG;
  if (!strcmp(id, "V_MS/VFW/FOURCC")) return MKV_VFW;
  if (!strcmp(id, "V_H263")) return MKV_H263;
  return MKV_UNKNOWN;
}

#endif
