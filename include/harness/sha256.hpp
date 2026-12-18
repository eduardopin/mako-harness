#pragma once
// Pure C++20 SHA-256 (FIPS 180-4), zero external dependencies.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace wh {

class Sha256 {
    uint32_t state_[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint8_t  buf_[64]{};
    size_t   buf_len_    = 0;
    uint64_t total_bits_ = 0;

    void compress(const uint8_t block[64]);

public:
    void update(const void* data, size_t nbytes);
    void update(const std::string& s) { update(s.data(), s.size()); }

    std::array<uint8_t, 32> finalize();

    static std::string hex(const std::array<uint8_t, 32>& d, size_t n_hex_chars = 64);
    static std::string hash_hex(const void* data, size_t nbytes, size_t n_hex_chars = 64);
    static std::string hash_hex(const std::string& s, size_t n_hex_chars = 64) {
        return hash_hex(s.data(), s.size(), n_hex_chars);
    }
};

} // namespace wh
