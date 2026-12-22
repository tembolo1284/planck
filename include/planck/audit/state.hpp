#ifndef PLANCK_AUDIT_STATE_HPP
#define PLANCK_AUDIT_STATE_HPP

#include <cstddef>
#include <cstdint>
#include <span>

#include "planck/engine/shard.hpp"
#include "planck/recovery/book_image.hpp"

namespace planck::audit {

// Version 1: FNV-1a over explicitly encoded little-endian integers and
// length-delimited wire messages. Not cryptographic authentication.
inline constexpr std::uint32_t kAuditVersion = 1;

struct Digest {
    std::uint64_t value = 0xcbf29ce484222325ULL;

    void bytes(std::span<const std::byte> data) noexcept {
        for (const auto byte : data) {
            value ^= std::to_integer<std::uint64_t>(byte);
            value *= 0x100000001b3ULL;
        }
    }

    void number(std::uint64_t n) noexcept {
        for (unsigned i = 0; i < 8; ++i) {
            value ^= n & 0xffU;
            value *= 0x100000001b3ULL;
            n >>= 8;
        }
    }
};

struct StateResult {
    std::uint64_t digest = 0;
    std::uint32_t resting = 0;

    constexpr bool operator==(const StateResult&) const noexcept = default;
};

// Offline only. All commands must be finished and the market ring drained.
// Compare the feed-derived order image with the engine's resting orders,
// price-level totals, FIFO links and best quotes. Output only on success.
[[nodiscard]] core::Status inspect_state(
    const engine::Shard& shard,
    const recovery::BookImage& image,
    StateResult& out
) noexcept;

}  // namespace planck::audit

#endif  // PLANCK_AUDIT_STATE_HPP
