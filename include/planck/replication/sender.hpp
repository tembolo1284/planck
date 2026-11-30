#ifndef PLANCK_REPLICATION_SENDER_HPP
#define PLANCK_REPLICATION_SENDER_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "planck/core/config.hpp"
#include "planck/core/status.hpp"
#include "planck/core/types.hpp"
#include "planck/journal/format.hpp"
#include "planck/journal/recorder.hpp"
#include "planck/net/socket.hpp"
#include "planck/replication/link.hpp"

namespace planck::replication {

struct SenderConfig {
    // Where a standby connects. Port 0 lets the kernel choose.
    net::Endpoint listen{net::kAnyAddress, 0};
    // The journal directory, and the shards in the recorder's order.
    std::string_view directory{};
    std::span<const core::ShardId> shards{};
    // Says how far each journal file has been written. Must outlive this.
    const journal::Recorder* recorder = nullptr;
    // With nothing to send, say so this often. A standby that says nothing
    // for `timeout` is given up on. It may connect again.
    core::Nanos heartbeat{500'000'000};
    core::Nanos timeout{5'000'000'000};
    // Null: the system's monotonic clock, in nanoseconds. Tests set it.
    std::uint64_t (*clock)() noexcept = nullptr;
};

struct SenderStats {
    // Standbys that connected, and those turned away because one was
    // already attached.
    std::uint64_t connections = 0;
    std::uint64_t refused = 0;
    // Standbys told why they cannot follow this primary, by reason.
    std::array<std::uint64_t, kVerdictCount> verdicts{};
    std::uint64_t records = 0;
    std::uint64_t bytes = 0;
    // Standbys dropped: gone quiet, hung up, or said something senseless.
    std::uint64_t timeouts = 0;
    std::uint64_t disconnects = 0;
    std::uint64_t protocol_errors = 0;
};

// The primary's side of replication (S-43). It reads the journal files the
// recorder writes, never further than the recorder says is whole, and sends
// the records to one standby, which writes the same files.
//
// It shares nothing with the shards and takes nothing from the recorder but
// a number, so a standby that is slow, absent or hostile costs the venue
// nothing but this thread's time. A standby that falls behind is simply
// behind: the journal file is the buffer, and it is as long as it needs
// to be.
//
// One thread. No memory is taken after init().
class Sender {
public:
    Sender() noexcept = default;
    ~Sender() noexcept;
    Sender(const Sender&) = delete;
    Sender& operator=(const Sender&) = delete;

    [[nodiscard]] core::Status init(const SenderConfig& config) noexcept;
    [[nodiscard]] bool initialised() const noexcept { return shard_count_ != 0; }

    // One pass: accept, read what the standby says, send what it lacks.
    // Never blocks on the network. Returns how many things it did.
    std::size_t poll() noexcept;

    [[nodiscard]] core::Status local_endpoint(net::Endpoint& out) const noexcept {
        return listener_.local_endpoint(out);
    }
    // True while a standby is attached and has been told to go ahead.
    [[nodiscard]] bool following() const noexcept {
        return following_.load(std::memory_order_acquire);
    }
    // How far the standby says it has got with shard `index`: records
    // handed to its kernel, and records on its disk. Any thread. Zero
    // until it says. They never go back while one standby is attached.
    [[nodiscard]] std::uint64_t standby_written(std::size_t index) const noexcept {
        return shards_[index].acked_written.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t standby_synced(std::size_t index) const noexcept {
        return shards_[index].acked_synced.load(std::memory_order_acquire);
    }
    [[nodiscard]] const SenderStats& stats() const noexcept { return stats_; }

private:
    enum class State : std::uint8_t { None, Greeting, Placing, Streaming, Leaving };

    struct Shard {
        int fd = -1;
        journal::FileHeader header{};
        // The next record to send.
        std::uint64_t next = 1;
        std::atomic<std::uint64_t> acked_written{0};
        std::atomic<std::uint64_t> acked_synced{0};
        bool placed = false;
    };

    static constexpr std::size_t kTxBytes = std::size_t{1} << 17;
    static constexpr std::size_t kMaxSendsPerPoll = 8;

    [[nodiscard]] std::uint64_t now() const noexcept;
    std::size_t accept() noexcept;
    std::size_t read() noexcept;
    void handle(const Frame& frame) noexcept;
    void place(const Position& position) noexcept;
    void leave(Verdict verdict, std::uint16_t shard) noexcept;
    std::size_t pump() noexcept;
    // Put the next records some shard owes into the send buffer.
    [[nodiscard]] bool fill() noexcept;
    template <typename T>
    void queue(const T& message) noexcept;
    void drop() noexcept;
    [[nodiscard]] Shard* find(std::uint16_t shard) noexcept;

    std::array<Shard, core::kMaxShards> shards_{};
    std::size_t shard_count_ = 0;
    const journal::Recorder* recorder_ = nullptr;
    net::Socket listener_{};
    net::Socket standby_{};
    State state_ = State::None;
    std::atomic<bool> following_{false};
    std::size_t placed_ = 0;
    std::size_t turn_ = 0;
    std::uint64_t heard_ns_ = 0;
    std::uint64_t said_ns_ = 0;
    std::uint64_t heartbeat_ns_ = 0;
    std::uint64_t timeout_ns_ = 0;
    std::uint64_t (*clock_)() noexcept = nullptr;
    std::array<std::byte, 256> rx_{};
    std::size_t rx_length_ = 0;
    std::array<std::byte, kTxBytes> tx_{};
    std::size_t tx_length_ = 0;
    std::size_t tx_sent_ = 0;
    SenderStats stats_{};
};

}  // namespace planck::replication

#endif  // PLANCK_REPLICATION_SENDER_HPP
