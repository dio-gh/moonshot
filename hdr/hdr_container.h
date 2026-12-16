#ifndef MOONSHOT_HDR_CONTAINER_H
#define MOONSHOT_HDR_CONTAINER_H

#include <stdbool.h>
#include <stdint.h>

// A container's HDR description of a video track, as coded. The demuxers
// only copy it; the viewer's hdr package reads it (hdr/metadata.wuffs, see
// vp9/viewer/hdr.md section 2.2).
struct hdr_container {
  // Matroska Colour (RFC 9559 5.1.4.1.28): MaxCLL and MaxFALL (unsigned
  // integers) and the MasteringMetadata floats, each as its big-endian bits
  // and width (4 or 8; 0 when absent), in the order PrimaryRChromaticityX,
  // PrimaryRChromaticityY, G X, G Y, B X, B Y, WhitePointChromaticityX,
  // WhitePointChromaticityY, LuminanceMax, LuminanceMin.
  bool has_max_cll, has_max_fall;
  uint64_t max_cll, max_fall;
  uint64_t mastering_bits[10];
  uint8_t mastering_width[10];
  // MP4 visual sample entry boxes: mdcv and clli payloads, and SmDm and
  // CoLL payloads with their FullBox header (version 0).
  bool has_mdcv, has_clli, has_smdm, has_coll;
  uint8_t mdcv[24], clli[4], smdm[28], coll[8];
};

// Matroska element IDs of the colour description.
enum {
  HDR_MKV_ID_VIDEO = 0xE0,
  HDR_MKV_ID_COLOUR = 0x55B0,
  HDR_MKV_ID_MATRIX = 0x55B1,
  HDR_MKV_ID_RANGE = 0x55B9,
  HDR_MKV_ID_TRANSFER = 0x55BA,
  HDR_MKV_ID_PRIMARIES = 0x55BB,
  HDR_MKV_ID_MAX_CLL = 0x55BC,
  HDR_MKV_ID_MAX_FALL = 0x55BD,
  HDR_MKV_ID_MASTERING = 0x55D0,
  HDR_MKV_ID_MASTERING_FIRST = 0x55D1,  // PrimaryRChromaticityX
  HDR_MKV_ID_MASTERING_LAST = 0x55DA,   // LuminanceMin
};

#endif
