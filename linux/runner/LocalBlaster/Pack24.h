// Pack24.h — declarations for the 24-bit big-endian pack/unpack helpers.
#pragma once
#include <cstdint>

void pack_uint24(unsigned char* out, uint32_t val);
uint32_t unpack_uint24(const unsigned char* in);
