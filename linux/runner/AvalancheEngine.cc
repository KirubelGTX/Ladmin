// AvalancheEngine.cpp — XXH3 64-bit file integrity engine for wadmin PC side.
// Computes XXH3 64-bit hash of reassembled file bytes for transfer verification.
// Called by FileManager.cpp after all fo:dt chunks are collected. 🧠
// No Flutter, no Dart, pure C++ only.

#include "AvalancheEngine.h"
#define XXH_STATIC_LINKING_ONLY
#define XXH_IMPLEMENTATION
#include "xxhash.h"
#include <sstream>
#include <iomanip>

// function:avalanche_xxh3_hex — computes XXH3 64-bit hash of data, returns lowercase hex string.
std::string avalanche_xxh3_hex(const uint8_t* data, size_t size) {
    XXH64_hash_t result = XXH3_64bits(data, size);
    std::ostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill('0') << result;
    return oss.str();
}