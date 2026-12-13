// AvalancheEngine.h — declares the XXH3 64-bit hash function for file integrity.
// Used by FileManager.cpp to verify file transfers from Android.
// Pure C++ only, no Flutter, no Dart. 🧠

#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

// function:avalanche_xxh3_hex — computes XXH3 64-bit hash of data, returns lowercase hex string.
std::string avalanche_xxh3_hex(const uint8_t* data, size_t size);