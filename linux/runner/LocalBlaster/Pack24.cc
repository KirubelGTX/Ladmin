// Pack24.cc — packs/unpacks 24-bit big-endian numbers used in the file-transfer packet headers.
#include "Pack24.h"

// function:pack_uint24 — writes a 32-bit value into 3 bytes, big endian, for the packet counter/total fields. calls: nothing.
void pack_uint24(unsigned char* out, uint32_t val) {
    out[0] = (val >> 16) & 0xFF;
    out[1] = (val >> 8) & 0xFF;
    out[2] = val & 0xFF;
}

// function:unpack_uint24 — reads 3 big-endian bytes back into a 32-bit value. calls: nothing.
uint32_t unpack_uint24(const unsigned char* in) {
    return ((uint32_t)in[0] << 16) | ((uint32_t)in[1] << 8) | (uint32_t)in[2];
}
