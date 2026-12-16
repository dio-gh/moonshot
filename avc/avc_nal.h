#ifndef MOONSHOT_AVC_NAL_H
#define MOONSHOT_AVC_NAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// NAL data is borrowed for the call. The pointer type matches the generated
// Wuffs read-only slice ABI. The visitor must leave the data unchanged.
typedef const char* (*avc_nal_visitor)(void*, uint8_t*, size_t);

// The Wuffs NAL framer (mp4/nal.wuffs) reads the framing; these functions,
// defined in mp4/mp4_index.c, hand the NAL units it finds to the visitor.

// Read the AVCDecoderConfigurationRecord payload, beginning at its version
// byte, and visit its SPS and then PPS units. Empty arrays are allowed for
// avc3's in-band parameter sets. Reserved bits and any bytes after the PPS
// array are ignored, as in FFmpeg.
const char* avc_visit_config(uint8_t* data, size_t size, unsigned* length_width,
                             avc_nal_visitor visit, void* context);

// Visit the length-prefixed NAL units of a sample. Annex B start codes inside
// one length field split it into NAL units, as in FFmpeg's
// ff_h2645_packet_split. Validate with a NULL visitor if no NAL must be
// delivered on malformed framing. A visitor may stop a structurally valid
// stream by returning an error.
const char* avc_visit_sample(uint8_t* data, size_t size, unsigned length_width,
                             avc_nal_visitor visit, void* context);

#endif
