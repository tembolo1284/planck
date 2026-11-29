#ifndef PLANCK_ENGINE_REPLAYED_REPORTS_HPP
#define PLANCK_ENGINE_REPLAYED_REPORTS_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "planck/core/status.hpp"
#include "planck/core/types.hpp"
#include "planck/engine/messages.hpp"
#include "planck/mem/arena.hpp"

namespace planck::engine {

// What a shard told its sessions the last time round, as far as anyone
// could still want it: the latest reports of each session, caught while the
// shard replays its journal (S-41).
//
// A shard that replays tells nobody anything, because the connections its
// reports were for ended with the last run. But the clients come back, and
// the first thing one needs to know is what became of its orders. So the
// venue gives each shard one of these to fill during replay, and the
// gateway takes them all when it starts and holds the reports for the
// clients to ask for.
//
// One per shard, written only by that shard's thread during replay and
// read only after. The memory is taken once, at init(), and given back with
// release() once the gateway has what it wants.
class ReplayedReports {
public:
    struct Entry {
        // When the command that caused it was first handled. Reports of one
        // session from several shards are put in order by this.
        std::uint64_t timestamp_ns = 0;
        std::uint16_t length = 0;
        std::array<std::byte, wire::kMaxMessageSize> bytes{};
    };

    ReplayedReports() noexcept = default;
    ReplayedReports(const ReplayedReports&) = delete;
    ReplayedReports& operator=(const ReplayedReports&) = delete;

    // Keep the latest `per_session` reports, a power of two, of each of the
    // first `sessions` sessions to be sent any.
    [[nodiscard]] core::Status init(std::uint32_t per_session, std::uint32_t sessions) noexcept;
    [[nodiscard]] bool initialised() const noexcept { return !entries_.empty(); }
    void release() noexcept;

    void add(const Report& report, std::uint64_t timestamp_ns) noexcept;
    // The shape Shard::replay_reports_to() wants. `self` is a ReplayedReports.
    static void take(void* self, const Report& report, std::uint64_t timestamp_ns) noexcept;

    // How many reports are kept for a session, and the i-th of them, the
    // oldest first.
    [[nodiscard]] std::uint32_t kept(core::SessionId session) const noexcept;
    [[nodiscard]] const Entry& at(core::SessionId session, std::uint32_t index) const noexcept;

    // Reports seen in all, and those of sessions there was no room for.
    [[nodiscard]] std::uint64_t seen() const noexcept { return seen_; }
    [[nodiscard]] std::uint64_t dropped() const noexcept { return dropped_; }

private:
    static constexpr std::uint16_t kNoBlock = 0xFFFF;
    static constexpr std::size_t kSessionIds = 0x10000;

    mem::Arena arena_{};
    std::span<Entry> entries_{};
    // For each block, how many reports its session has been sent in all.
    std::span<std::uint64_t> totals_{};
    std::span<std::uint16_t> block_of_{};
    std::uint32_t per_session_ = 0;
    std::uint32_t sessions_ = 0;
    std::uint32_t blocks_ = 0;
    std::uint64_t seen_ = 0;
    std::uint64_t dropped_ = 0;
};

}  // namespace planck::engine

#endif  // PLANCK_ENGINE_REPLAYED_REPORTS_HPP
