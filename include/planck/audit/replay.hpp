#ifndef PLANCK_AUDIT_REPLAY_HPP
#define PLANCK_AUDIT_REPLAY_HPP

#include "planck/audit/state.hpp"

namespace planck::audit {

struct ReplayAudit {
    std::uint64_t commands = 0;
    std::uint64_t reports = 0;
    std::uint64_t events = 0;
    std::uint64_t trades = 0;

    std::uint64_t command_digest = 0;
    std::uint64_t report_digest = 0;
    std::uint64_t market_digest = 0;
    std::uint64_t client_digest = 0;

    StateResult state{};

    constexpr bool operator==(const ReplayAudit&) const noexcept = default;
};

// Strict, read-only replay.
//
// Unlike daemon recovery, a missing journal or torn tail is an error.
//
// The caller holds offline venue ownership and supplies the exact
// journal configuration fingerprint.
[[nodiscard]] core::Status replay_once(
    const char* path,
    const engine::ShardConfig& config,
    std::uint64_t fingerprint,
    std::uint32_t market_ring_capacity,
    ReplayAudit& out
) noexcept;

// Two fresh shards, different output ring sizes, identical evidence.
[[nodiscard]] core::Status replay_twice(
    const char* path,
    const engine::ShardConfig& config,
    std::uint64_t fingerprint,
    ReplayAudit& out
) noexcept;

}  // namespace planck::audit

#endif  // PLANCK_AUDIT_REPLAY_HPP
