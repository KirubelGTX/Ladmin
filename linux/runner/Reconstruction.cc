// Reconstruction.cc — pure math password reconstructor, zero dependencies.
// Given the masterPasswordHash and the full SSID (e.g. "Admin-A1B2C3D4"),
// rebuilds the exact same password HotspotManager.kt's randomize() derived
// on the Android side. No syscalls, no OpenSSL, no OS includes — bundles
// its own SHA-256 so this file compiles on literally any C++ machine. 🧠

#include <string>
#include <cstdint>
#include <cstring>

// ── bundled SHA-256 implementation (self-contained, no external lib) ──
namespace sha256_internal {

    // function:rotr — rotates a 32-bit value right by n bits. calls: nothing.
    inline uint32_t rotr(uint32_t x, uint32_t n) {
        return (x >> n) | (x << (32 - n));
    }

    // function:sha256 — computes SHA-256 digest of input bytes, returns 32 raw hash bytes.
    // calls: rotr.
    void sha256(const uint8_t* data, size_t len, uint8_t outHash[32]) {
        static const uint32_t k[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
        };

        uint32_t h[8] = {
            0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
            0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
        };

        // pad message: 0x80, zeros, then 64-bit big-endian bit length
        size_t withOne = len + 1;
        size_t padded = ((withOne + 8 + 63) / 64) * 64;
        std::string msg(padded, '\0');
        memcpy(&msg[0], data, len);
        msg[len] = static_cast<char>(0x80);
        uint64_t bitLen = static_cast<uint64_t>(len) * 8;
        for (int i = 0; i < 8; ++i) {
            msg[padded - 1 - i] = static_cast<char>((bitLen >> (8 * i)) & 0xff);
        }

        // process each 64-byte chunk
        for (size_t chunk = 0; chunk < padded; chunk += 64) {
            uint32_t w[64];
            const uint8_t* p = reinterpret_cast<const uint8_t*>(&msg[chunk]);
            for (int i = 0; i < 16; ++i) {
                w[i] = (static_cast<uint32_t>(p[i*4]) << 24) |
                       (static_cast<uint32_t>(p[i*4+1]) << 16) |
                       (static_cast<uint32_t>(p[i*4+2]) << 8) |
                       (static_cast<uint32_t>(p[i*4+3]));
            }
            for (int i = 16; i < 64; ++i) {
                uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
                uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
                w[i] = w[i-16] + s0 + w[i-7] + s1;
            }

            uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
            uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

            for (int i = 0; i < 64; ++i) {
                uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
                uint32_t ch = (e & f) ^ ((~e) & g);
                uint32_t temp1 = hh + S1 + ch + k[i] + w[i];
                uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
                uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                uint32_t temp2 = S0 + maj;

                hh = g; g = f; f = e; e = d + temp1;
                d = c; c = b; b = a; a = temp1 + temp2;
            }

            h[0] += a; h[1] += b; h[2] += c; h[3] += d;
            h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
        }

        for (int i = 0; i < 8; ++i) {
            outHash[i*4]   = static_cast<uint8_t>((h[i] >> 24) & 0xff);
            outHash[i*4+1] = static_cast<uint8_t>((h[i] >> 16) & 0xff);
            outHash[i*4+2] = static_cast<uint8_t>((h[i] >> 8) & 0xff);
            outHash[i*4+3] = static_cast<uint8_t>(h[i] & 0xff);
        }
    }

} // namespace sha256_internal

// function:construct — rebuilds the hotspot password from masterPasswordHash + full ssid.
// matches Android randomize(): SHA256(hash+ssid+"pass_salt") -> first 8 hex chars -> uppercase.
// calls: sha256_internal::sha256.
std::string construct(std::string hash, std::string ssid) {
    static const char hexChars[] = "0123456789abcdef";

    std::string combined = hash + ssid + "pass_salt";
    uint8_t digest[32];
    sha256_internal::sha256(
        reinterpret_cast<const uint8_t*>(combined.data()),
        combined.size(),
        digest
    );

    // only need the first 4 bytes -> 8 hex chars, matches passHex.substring(0, 8)
    std::string password;
    password.reserve(8);
    for (int i = 0; i < 4; ++i) {
        password += hexChars[(digest[i] >> 4) & 0xf];
        password += hexChars[digest[i] & 0xf];
    }

    for (auto& ch : password) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }

    return password;
}