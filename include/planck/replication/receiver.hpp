#ifndef PLANCK_REPLICATION_RECEIVER_HPP
#define PLANCK_REPLICATION_RECEIVER_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "planck/core/config.hpp"
#include "planck/core/status.hpp"
#include "planck/core/types.hpp"
#include "planck/journal/format.hpp"
#include "planck/journal/identity.hpp"
#include "planck/net/socket.hpp"
#include "planck/replication/link.hpp"
#include "planck/wire/following.hpp"

namespace planck::replication {

struct ReceiverConfig {
    // The primary's replication port.
    net::Endpoint primary{};
    // Where the standby keeps its copy of the journal. It must exist.
    std::string_view directory{};
    // Records are on the standby's disk within this long of arriving.
    // Zero syncs every batch as it arrives.
    core::Nanos sync_interval{10'000'000};
    // How soon to try the primary again, how long it may say nothing, and
    // how often to tell it that the standby is still there.
    core::Nanos retry{250'000'000};
    core::Nanos timeout{5'000'000'000};
    core::Nanos heartbeat{500'000'000};
    // The identity this copy keeps (S-49): a store begun in Standby mode
    // on `directory`, which must outlive this. What it holds is what the
    // copy has followed so far, and a primary's identity is written there
    // before anything it sends is acknowledged. Null: this copy keeps no
    // identity, and can follow only a venue that has none.
    journal::IdentityStore* identity = nullptr;
    // Follow a venue that was started without an identity (rule 7 of
    // docs/wire_v5.md). Tests and a closed lab set it.
    bool allow_unmanaged = false;
    // Null: the system's monotonic clock, in nanoseconds. Tests set it.
    std::uint64_t (*clock)() noexcept = nullptr;
};

struct ReceiverStats {
    // Times the primary let the standby follow it, and attempts that came
    // to nothing: no answer, a silence, or something senseless.
    std::uint64_t attached = 0;
    std::uint64_t failures = 0;
    std::uint64_t records = 0;
    std::uint64_t bytes = 0;
    std::uint64_t syncs = 0;
    // Bytes of a record cut short by a crash of the standby, removed from
    // the end of its files when it next started.
    std::uint64_t truncated_bytes = 0;
};

// The standby's side of replication (S-43). It connects to a primary, says
// how much of each shard's journal it already holds, and writes what the
// primary sends after that into journal files that are, byte for byte, the
// primary's. A venue started on them is the primary as of the last record
// they hold.
//
// It checks every record before it writes it. It never overwrites one.
// If the primary says the two journals have parted company, or the files
// here turn out to be some other venue's, it stops for good and says why:
// see refused(). Deciding which copy to keep is a person's job.
//
// It is a consumer like any other (docs/wire_v5.md), and judges the
// primary by wire::Following before it takes anything from it: another
// history, an earlier generation than it has followed, and that
// generation under another epoch are each refused for good. A later
// generation of its history is followed, and is what it holds from then
// on. Whatever it follows is in its venue.identity before it says that a
// single record has arrived, so a venue started on this copy is the next
// generation of the history copied.
//
// One thread. No memory is taken after init().
class Receiver {
public:
    Receiver() noexcept = default;
    ~Receiver() noexcept;
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    [[nodiscard]] core::Status init(const ReceiverConfig& config) noexcept;
    [[nodiscard]] bool initialised() const noexcept { return directory_length_ != 0; }

    // One pass: connect if need be, read, write, sync when due, acknowledge.
    // Never blocks on the network. Returns how many things it did.
    std::size_t poll() noexcept;
    // Sync everything written. For shutdown.
    void finish() noexcept;

    // True while the primary is sending.
    [[nodiscard]] bool following() const noexcept { return link_ == Link::Streaming; }
    // True once this standby can never follow that primary: the primary
    // said so, or the files here are not that venue's. It does not try
    // again. why() says which, and which shard.
    [[nodiscard]] bool refused() const noexcept { return refused_; }
    [[nodiscard]] Verdict why() const noexcept { return verdict_; }
    [[nodiscard]] std::uint16_t refused_shard() const noexcept { return refused_shard_; }
    // Which venue this copy follows, and which start of it: what its
    // identity held when it began, and since then the primary last
    // accepted.
    [[nodiscard]] const wire::Following& follows() const noexcept { return follows_; }

    // Shards known, which is none until the primary has first been heard
    // from, and for each its id, the records written and those on disk.
    [[nodiscard]] std::size_t shards() const noexcept { return shard_count_; }
    [[nodiscard]] std::uint16_t shard_id(std::size_t index) const noexcept {
        return shards_[index].header.shard;
    }
    [[nodiscard]] std::uint64_t written(std::size_t index) const noexcept {
        return shards_[index].written;
    }
    [[nodiscard]] std::uint64_t synced(std::size_t index) const noexcept {
        return shards_[index].synced;
    }
    [[nodiscard]] const ReceiverStats& stats() const noexcept { return stats_; }

private:
    // Greeted: it has said who it follows. Met: the primary has said who
    // it is, and is one to follow.
    enum class Link : std::uint8_t { Down, Connecting, Greeted, Met, Placed, Streaming };

    // No count of records is this large: what has been acknowledged
    // before anything has.
    static constexpr std::uint64_t kNothingSaid = ~std::uint64_t{0};

    struct Shard {
        int fd = -1;
        journal::FileHeader header{};
        std::uint64_t written = 0;
        std::uint64_t synced = 0;
        // What the primary was last told.
        std::uint64_t acked_written = kNothingSaid;
        std::uint64_t acked_synced = kNothingSaid;
        std::uint32_t last_checksum = 0;
    };

    static constexpr std::size_t kRxBytes = std::size_t{1} << 18;

    [[nodiscard]] std::uint64_t now() const noexcept;
    void connect(std::uint64_t time) noexcept;
    void failed(std::uint64_t time) noexcept;
    void refuse(Verdict verdict, std::uint16_t shard) noexcept;
    std::size_t read(std::uint64_t time) noexcept;
    void handle(const Frame& frame) noexcept;
    // Judge the primary by what it says it is, and keep its identity if
    // it is one to follow.
    void meet(const Frame& frame) noexcept;
    // Open or begin the files the primary describes, and say where each
    // stands. False if they cannot be this primary's.
    [[nodiscard]] bool adopt(const Frame& frame) noexcept;
    [[nodiscard]] core::Status open(Shard& shard, const journal::FileHeader& header) noexcept;
    void take(const Frame& frame) noexcept;
    void sync() noexcept;
    std::size_t acknowledge(std::uint64_t time) noexcept;
    template <typename T>
    [[nodiscard]] bool say(const T& message) noexcept;

    std::array<Shard, core::kMaxShards> shards_{};
    std::size_t shard_count_ = 0;
    std::array<char, 256> directory_{};
    std::size_t directory_length_ = 0;
    net::Endpoint primary_{};
    net::Socket socket_{};
    Link link_ = Link::Down;
    journal::IdentityStore* identity_ = nullptr;
    wire::Following follows_{};
    bool refused_ = false;
    Verdict verdict_ = Verdict::Go;
    std::uint16_t refused_shard_ = 0;
    bool unsynced_ = false;
    std::uint64_t retry_at_ns_ = 0;
    std::uint64_t heard_ns_ = 0;
    std::uint64_t said_ns_ = 0;
    std::uint64_t last_sync_ns_ = 0;
    std::uint64_t sync_interval_ns_ = 0;
    std::uint64_t retry_ns_ = 0;
    std::uint64_t timeout_ns_ = 0;
    std::uint64_t heartbeat_ns_ = 0;
    std::uint64_t (*clock_)() noexcept = nullptr;
    std::array<std::byte, kRxBytes> rx_{};
    std::size_t rx_length_ = 0;
    // The file header being looked at. It lives here and not on the stack
    // because a 64-byte struct on the stack gets a 64-byte aligned store
    // from a compiler with AVX-512, and the address sanitizer's stack of
    // GCC 11 does not keep that alignment: the test then dies in memcpy.
    journal::FileHeader incoming_{};
    ReceiverStats stats_{};
};

}  // namespace planck::replication

#endif  // PLANCK_REPLICATION_RECEIVER_HPP
