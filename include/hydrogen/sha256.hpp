#pragma once

// SHA-256 (FIPS 180-4), self-contained. Fed bytes in any number of pieces;
// the digest of the pieces is the digest of their concatenation.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace hydrogen {

class Sha256 {
public:
    using Digest = std::array<std::uint8_t, 32>;

    Sha256() noexcept;
    void update(std::string_view bytes) noexcept;
    Digest finish() noexcept;

private:
    void block(const std::uint8_t* p) noexcept;

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buf_{};
    std::uint64_t total_ = 0;
    std::size_t used_ = 0;
};

// Lowercase hex, two characters a byte.
std::string to_hex(std::span<const std::uint8_t> bytes);

// The digest of bytes, as lowercase hex.
std::string sha256_hex(std::string_view bytes);

}  // namespace hydrogen
