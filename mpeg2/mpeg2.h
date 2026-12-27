// Elementary video framing for program stream extraction.
#ifndef MOONSHOT_MPEG2_H
#define MOONSHOT_MPEG2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 0 needs more bytes. SIZE_MAX is invalid. The first five outputs are
// updated only if a sequence header was present. Aspect codes follow the
// applicable standard, with 16 added for MPEG-2. Picture types are I=1,
// P=2, B=3. Field pairs form a single packet.
size_t mpeg2_packet_size(const uint8_t* src, size_t len, bool eof,
                         uint32_t* rate_num, uint32_t* rate_den,
                         uint32_t* width, uint32_t* height, uint32_t* aspect,
                         uint32_t* temporal, uint32_t* type);

// Return the configuration prefix of an access unit, through the last
// extension or user data preceding its first GOP or picture start code.
size_t mpeg2_config_size(const uint8_t* src, size_t len);

#endif
