#ifndef PLANCK_RECOVERY_SERVICE_HPP
#define PLANCK_RECOVERY_SERVICE_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

#include "planck/core/config.hpp"
#include "planck/core/status.hpp"
#include "planck/core/types.hpp"
#include "planck/engine/messages.hpp"
#include "planck/feed/tee.hpp"
#include "planck/mem/arena.hpp"
#include "planck/net/poller.hpp"
#include "planck/net/socket.hpp"
#include "planck/recovery/book_image.hpp"
#include "planck/wire/codec.hpp"
#include "planck/wire/recovery.hpp"

namespace planck::recovery {

struct StreamConfig {
    std::uint16_t stream_id = 0;
    // The shard's own order capacity.
    std::uint32_t order_capacity = 0;
};

struct ServiceConfig {
    // One entry per feed stream, in the publisher's order.
    std::span<const StreamConfig> streams{};
    // Where subscribers connect. Port 0 lets the kernel choose: see
    // Service::local_endpoint().
    net::Endpoint listen{net::kAnyAddress, 0};

    // Records the publisher can be ahead of the service by, per stream.
    // Power of two. If the service falls further behind than this it has
    // lost the stream for good: see ServiceStats::streams_lost.
    std::uint32_t tee_capacity = 1U << 16;
    // Messages kept per stream for ReplayRequest. Power of two.
    std::uint32_t history_messages = 1U << 16;

    // ---- limits: what one subscriber, or all of them, can make it do ----
    // Connections at once, in all and from one address. More are closed
    // as soon as they are accepted.
    std::uint32_t max_connections = 64;
    std::uint32_t max_per_address = 4;
    // Most messages one ReplayRequest may ask for. More is TooMany.
    std::uint32_t max_replay_messages = 1U << 14;
    // Requests one connection may make a second, and in one burst. More
    // are answered Busy.
    std::uint32_t requests_per_second = 20;
    // A stream's snapshot is made at most this often. A request inside
    // that time gets the one already made, which is as good: the feed
    // from its last_sequence on is still held.
    core::Nanos snapshot_interval{100'000'000};
    // Unsent bytes the kernel may hold for one connection: what a
    // subscriber that stops reading can tie up, times max_connections.
    std::uint32_t send_buffer_bytes = 256U << 10;
    // A connection that asks nothing for this long is closed.
    core::Nanos idle_timeout{30'000'000'000};
    // So is one that has not taken the whole of an answer in this long.
    core::Nanos answer_timeout{10'000'000'000};

    // Which venue this is, and which start of it: the same two the
    // publisher puts in every datagram. Every SnapshotBegin and
    // ReplayBegin carries them.
    wire::VenueId venue{};
    std::uint64_t epoch = 0;

    // Null: the system's monotonic clock, in nanoseconds. Tests set it.
    std::uint64_t (*clock)() noexcept = nullptr;
};

// Plain counters, written only by the service's thread.
struct ServiceStats {
    // Feed messages taken from the publisher and applied.
    std::uint64_t messages = 0;
    // Streams whose books can no longer be vouched for: the publisher got
    // too far ahead, or a message did not fit. Every request for such a
    // stream is NotReady until the venue restarts.
    std::uint64_t streams_lost = 0;
    std::uint64_t connections = 0;
    // Closed on arrival: too many connections, in all or from one address.
    std::uint64_t connections_refused = 0;
    std::uint64_t snapshot_requests = 0;
    // Snapshots written. The rest of the requests shared one.
    std::uint64_t snapshots_made = 0;
    std::uint64_t replay_requests = 0;
    std::uint64_t replayed_messages = 0;
    std::array<std::uint64_t, wire::kRecoveryRejectReasonCount> rejected{};
    // Connections dropped for sending something that is not a request.
    std::uint64_t protocol_errors = 0;
    // Dropped for being idle, or for not reading an answer in time.
    std::uint64_t timeouts = 0;
    // Dropped because the messages being replayed were overwritten first.
    std::uint64_t replay_overruns = 0;
    std::uint64_t bytes_out = 0;
};

// Gives a subscriber that has lost its place the books and the messages it
// missed, over TCP (S-38, S-39).
//
//   publisher --tee ring--> [ service ] <--TCP--> subscribers
//
// For each stream it keeps a BookImage, fed by a copy of everything the
// publisher sends, and the most recent messages. It never talks to a shard
// and nothing waits for it: the publisher drops what the service is too
// slow to take, and the service then says it has lost the stream.
//
// Everything a subscriber can make it do is bounded: see the limits in
// ServiceConfig. An answer goes down the connection that asked and nowhere
// else, which is why this is TCP.
//
// One thread. All memory is taken at init().
class Service {
public:
    static constexpr std::size_t kMaxConnections = 256;

    Service() noexcept = default;
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    [[nodiscard]] core::Status init(const ServiceConfig& config) noexcept;
    [[nodiscard]] bool initialised() const noexcept { return stream_count_ != 0; }

    // The ring the publisher writes stream `index` to. Give these to
    // PublisherConfig::tee before the publisher starts.
    [[nodiscard]] feed::Tee* tee(std::size_t index) noexcept { return &streams_[index].tee; }

    // One pass: take what the publisher sent, accept, read requests, send
    // answers, close what has timed out. Never blocks. Returns how many
    // things it did.
    std::size_t poll() noexcept;
    void run(const std::atomic<bool>& stop) noexcept;

    [[nodiscard]] core::Status local_endpoint(net::Endpoint& out) const noexcept {
        return listener_.local_endpoint(out);
    }
    // The last feed message the service has applied to a stream.
    [[nodiscard]] std::uint64_t last_sequence(std::size_t index) const noexcept {
        return streams_[index].last;
    }
    [[nodiscard]] bool lost(std::size_t index) const noexcept { return streams_[index].lost; }
    [[nodiscard]] std::size_t connections() const noexcept { return live_; }
    [[nodiscard]] const ServiceStats& stats() const noexcept { return stats_; }

private:
    struct Stream {
        BookImage image{};
        feed::Tee tee{};
        std::span<engine::MarketEvent> history{};
        // The snapshot most recently made, and who is still being sent it.
        std::span<std::byte> snapshot{};
        std::size_t snapshot_bytes = 0;
        std::uint64_t snapshot_made_ns = 0;
        std::uint32_t snapshot_users = 0;
        bool snapshot_valid = false;
        std::uint64_t last = 0;
        std::uint16_t stream_id = 0;
        bool lost = false;
    };

    enum class Answer : std::uint8_t { None, Short, Snapshot, Replay };

    struct Connection {
        net::Socket socket{};
        net::Endpoint peer{};
        std::span<std::byte> tx{};
        std::size_t tx_length = 0;
        std::size_t tx_sent = 0;
        std::array<std::byte, 64> rx{};
        std::size_t rx_length = 0;
        Stream* stream = nullptr;
        // Snapshot: bytes of it sent. Replay: the next message and how many.
        std::size_t snapshot_offset = 0;
        std::uint64_t replay_next = 0;
        std::uint32_t replay_left = 0;
        // Requests it may still make, in billionths of one.
        std::uint64_t allowance = 0;
        std::uint64_t allowance_ns = 0;
        // When it last asked, or finished being answered.
        std::uint64_t active_ns = 0;
        std::uint64_t answer_started_ns = 0;
        Answer answer = Answer::None;
        bool readable = false;
        bool live = false;
    };

    static constexpr std::size_t kTxBytes = std::size_t{16} << 10;
    static constexpr std::size_t kMaxRecordsPerPoll = 4096;
    static constexpr std::size_t kMaxAcceptsPerPoll = 8;
    static constexpr std::size_t kMaxSendsPerPoll = 8;
    static constexpr std::uint64_t kListenerToken = ~std::uint64_t{0};

    std::size_t drain(Stream& stream) noexcept;
    void lose(Stream& stream) noexcept;
    std::size_t accept() noexcept;
    std::size_t serve(Connection& connection, std::uint64_t now) noexcept;
    // Read what has arrived and act on one request, if one is whole.
    std::size_t read(Connection& connection, std::uint64_t now) noexcept;
    void request(Connection& connection, const wire::Frame& frame, std::uint64_t now) noexcept;
    void snapshot(Connection& connection, const wire::SnapshotRequest& request,
                  std::uint64_t now) noexcept;
    void replay(Connection& connection, const wire::ReplayRequest& request) noexcept;
    void reject(Connection& connection, wire::RecoveryRejectReason reason) noexcept;
    // Send as much of the answer as the connection will take.
    std::size_t pump(Connection& connection, std::uint64_t now) noexcept;
    // Put the next replayed messages in the send buffer. False if they are
    // no longer held.
    [[nodiscard]] bool refill(Connection& connection) noexcept;
    void finish(Connection& connection, std::uint64_t now) noexcept;
    void drop(Connection& connection) noexcept;
    [[nodiscard]] bool allowed(Connection& connection, std::uint64_t now) const noexcept;
    [[nodiscard]] Stream* find(std::uint16_t stream_id) noexcept;
    [[nodiscard]] std::uint64_t oldest(const Stream& stream) const noexcept;
    [[nodiscard]] std::uint64_t now() const noexcept;

    std::array<Stream, core::kMaxShards> streams_{};
    std::size_t stream_count_ = 0;
    std::array<Connection, kMaxConnections> connections_{};
    std::size_t live_ = 0;
    net::Socket listener_{};
    net::Poller poller_{};
    std::uint64_t history_mask_ = 0;
    std::uint32_t max_connections_ = 0;
    std::uint32_t max_per_address_ = 0;
    std::uint32_t max_replay_messages_ = 0;
    wire::VenueId venue_{};
    std::uint64_t epoch_ = 0;
    std::uint32_t send_buffer_bytes_ = 0;
    std::uint64_t requests_per_second_ = 0;
    std::uint64_t snapshot_interval_ns_ = 0;
    std::uint64_t idle_timeout_ns_ = 0;
    std::uint64_t answer_timeout_ns_ = 0;
    std::uint64_t (*clock_)() noexcept = nullptr;
    ServiceStats stats_{};
    mem::Arena arena_{};
};

}  // namespace planck::recovery

#endif  // PLANCK_RECOVERY_SERVICE_HPP
