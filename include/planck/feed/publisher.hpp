#ifndef PLANCK_FEED_PUBLISHER_HPP
#define PLANCK_FEED_PUBLISHER_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

#include "planck/core/config.hpp"
#include "planck/core/status.hpp"
#include "planck/core/types.hpp"
#include "planck/engine/shard.hpp"
#include "planck/feed/tee.hpp"
#include "planck/mem/arena.hpp"
#include "planck/net/socket.hpp"
#include "planck/sys/clock.hpp"
#include "planck/wire/market_data.hpp"

namespace planck::feed {

struct PublisherConfig {
    // Every shard, already initialised. The publisher becomes the only
    // consumer of each shard's market ring.
    std::span<engine::Shard* const> shards{};
    // Where each shard's stream is sent, one entry per shard in the same
    // order. Normally a multicast group and port each.
    std::span<const net::Endpoint> destinations{};

    // Where subscribers send retransmit requests. Port 0 lets the kernel
    // choose: see Publisher::retransmit_endpoint().
    net::Endpoint retransmit_listen{net::kAnyAddress, 0};
    // Messages kept per stream for retransmission. Power of two.
    std::uint32_t history_messages = 1U << 16;

    // ---- what the retransmit port will do for strangers (S-40) ----
    // A request names its own return address and nothing proves it, so
    // this port can be made to send to anyone. These bound how much.
    // Messages resent in a second: to one address, and in all.
    std::uint32_t retransmit_per_address = 8192;
    std::uint32_t retransmit_per_second = 65536;
    // Null: the system's monotonic clock, in nanoseconds. Tests set it.
    std::uint64_t (*clock)() noexcept = nullptr;

    // Empty, or one ring per shard in the same order: a copy of everything
    // published goes there, numbered, for whoever keeps the books for
    // recovery. The publisher never waits for it. See tee_dropped.
    std::span<Tee* const> tee{};

    // A quiet stream sends a heartbeat this often, so subscribers can tell
    // "nothing happened" from "I lost the feed".
    core::Nanos heartbeat_interval{1'000'000'000};

    // Which venue this is, and which start of it. Every datagram carries
    // both: data, heartbeats and retransmissions alike. The epoch is the
    // one the gateway gives at login. All zero for an unmanaged venue
    // that names no start.
    wire::VenueId venue{};
    std::uint64_t epoch = 0;
    std::uint8_t multicast_ttl = 1;

    // Publish nothing a shard did until the command that caused it is
    // safe: hold each event until Shard::committed() has reached it, which
    // means on disk unless the shard's commit rule says otherwise. Every
    // shard must then be journaling, with a recorder running. Without this
    // a power cut can leave subscribers having seen trades that the venue,
    // rebuilt from its journal, never made.
    bool hold_until_durable = false;

    bool pin = false;
    std::size_t cpu = 0;
    engine::IdlePolicy idle = engine::IdlePolicy::Spin;
};

// Plain counters, written only by the publisher thread.
struct PublisherStats {
    std::uint64_t messages = 0;
    std::uint64_t datagrams = 0;
    std::uint64_t heartbeats = 0;
    // Datagrams the kernel refused. Subscribers see a gap and re-request.
    std::uint64_t send_failures = 0;
    std::uint64_t retransmit_requests = 0;
    std::uint64_t retransmitted_messages = 0;
    // Requests for messages older than the history holds, or otherwise bad.
    std::uint64_t retransmit_refused = 0;
    // Requests not answered, or answered in part, because the address or
    // the port as a whole had used up what it may have this second.
    std::uint64_t retransmit_limited = 0;
    // Messages published that the tee had no room for. The feed is whole.
    // The recovery service sees the gap and gives up on that stream.
    std::uint64_t tee_dropped = 0;
};

// Turns each shard's market events into a public, sequenced UDP stream.
//
//   shard --market ring--> [ publisher ] --UDP--> everyone
//
// Each shard has its own stream with its own sequence numbers, starting at 1.
// Events are packed several to a datagram, never split across two, and every
// datagram says which sequence number it starts at.
//
// UDP loses packets. The publisher keeps the most recent messages of each
// stream and resends any range a subscriber asks for. A request is a single
// PacketHeader naming the stream, the first sequence wanted and how many,
// sent to the retransmit port. The reply goes back to the sender of the
// request in the same datagram format as the live stream.
class Publisher {
public:
    // Most messages resent for one request. A subscriber that needs more
    // asks again.
    static constexpr std::uint32_t kMaxRetransmitMessages = 512;

    Publisher() noexcept = default;
    Publisher(const Publisher&) = delete;
    Publisher& operator=(const Publisher&) = delete;

    [[nodiscard]] core::Status init(const PublisherConfig& config) noexcept;

    // One pass over every stream, then service retransmit requests. Never
    // blocks. Returns how many things it did.
    std::size_t poll() noexcept;

    void run(const std::atomic<bool>& stop) noexcept;

    [[nodiscard]] bool initialised() const noexcept { return stream_count_ != 0; }
    [[nodiscard]] core::Status retransmit_endpoint(net::Endpoint& out) const noexcept {
        return requests_.local_endpoint(out);
    }
    // Sequence number the next message on a stream will carry.
    [[nodiscard]] std::uint64_t next_sequence(std::size_t stream) const noexcept {
        return streams_[stream].next_sequence;
    }
    [[nodiscard]] const PublisherStats& stats() const noexcept { return stats_; }

private:
    struct Stream {
        engine::Shard* shard = nullptr;
        net::Socket socket{};
        engine::MarketEvent* history = nullptr;
        Tee* tee = nullptr;
        std::uint64_t next_sequence = 1;
        std::uint64_t last_send_tsc = 0;
        std::uint16_t stream_id = 0;
    };

    // One datagram being filled.
    struct Packet {
        std::array<std::byte, wire::kMaxDatagramSize> bytes{};
        std::size_t length = sizeof(wire::PacketHeader);
        std::uint64_t first_sequence = 0;
        std::uint16_t count = 0;
    };

    // What one address, or everyone, may still be resent. Filled at a
    // steady rate up to one second's worth.
    struct Budget {
        std::uint64_t messages = 0;
        std::uint64_t filled_ns = 0;
        std::uint32_t address = 0;
        bool used = false;
    };
    static constexpr std::size_t kBudgets = 64;

    static constexpr std::size_t kMaxEventsPerPoll = 256;
    static constexpr std::size_t kMaxRequestsPerPoll = 8;

    std::size_t publish(Stream& stream) noexcept;
    void append(Stream& stream, const engine::MarketEvent& event) noexcept;
    // Write the header and send. to == nullptr sends on the live stream.
    void flush(Stream& stream, const net::Endpoint* to) noexcept;
    void heartbeat_if_quiet(Stream& stream) noexcept;
    std::size_t serve_requests() noexcept;
    void retransmit(Stream& stream, std::uint64_t first, std::uint32_t count,
                    const net::Endpoint& to) noexcept;
    // How many of `wanted` messages may be resent to this address now.
    // Takes them off both budgets.
    [[nodiscard]] std::uint32_t allow(std::uint32_t address, std::uint32_t wanted) noexcept;
    static void fill(Budget& budget, std::uint64_t now, std::uint32_t per_second) noexcept;
    void idle() const noexcept;

    std::array<Stream, core::kMaxShards> streams_{};
    std::size_t stream_count_ = 0;
    Packet packet_{};
    net::Socket requests_{};
    std::array<Budget, kBudgets> budgets_{};
    Budget budget_{};
    std::uint32_t retransmit_per_address_ = 0;
    std::uint32_t retransmit_per_second_ = 0;
    std::uint64_t (*wall_)() noexcept = nullptr;
    std::uint64_t history_mask_ = 0;
    bool hold_until_durable_ = false;
    std::uint64_t heartbeat_ticks_ = 0;
    engine::IdlePolicy idle_ = engine::IdlePolicy::Spin;
    wire::VenueId venue_{};
    std::uint64_t epoch_ = 0;
    PublisherStats stats_{};
    sys::TscClock clock_{};
    mem::Arena arena_{};
};

}  // namespace planck::feed

#endif  // PLANCK_FEED_PUBLISHER_HPP
