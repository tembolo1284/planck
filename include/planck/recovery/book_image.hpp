#ifndef PLANCK_RECOVERY_BOOK_IMAGE_HPP
#define PLANCK_RECOVERY_BOOK_IMAGE_HPP

#include <cstddef>
#include <cstdint>
#include <span>

#include "planck/core/status.hpp"
#include "planck/mem/arena.hpp"
#include "planck/wire/market_data.hpp"
#include "planck/wire/recovery.hpp"

namespace planck::recovery {

// The resting orders of one market data stream, kept up to date from the
// stream itself, and able to write them out as a snapshot.
//
// This is the whole idea of feed recovery (S-38): nobody asks a matching
// shard what its books hold. Whoever serves snapshots reads the same feed a
// subscriber reads, applies it, and can say at any moment "these are the
// books as of message N". A shard is never interrupted, and a snapshot is
// consistent with the stream by construction, because it is made from the
// stream.
//
// It keeps one list of every resting order in the order they started
// resting, over all symbols. That is enough to rebuild every book exactly:
// time priority at a price is arrival order, a fill takes quantity without
// moving an order, and an order only ever leaves. So replaying the list as
// MdAddOrder messages, oldest first, puts the right order at the front of
// every price. If planck ever lets an order change price or regain
// quantity, this stops being true and the list needs to become per price.
//
// A subscriber uses the same class the other way round: reset(), restore()
// each order of a snapshot, then apply() the feed.
//
// One thread. All memory is taken at init().
class BookImage {
public:
    BookImage() noexcept = default;
    BookImage(const BookImage&) = delete;
    BookImage& operator=(const BookImage&) = delete;

    // Room for `order_capacity` resting orders at once, over all symbols of
    // the stream: the shard's own capacity is the number to give.
    //   InvalidArgument  zero, or more than 2^30.
    //   Capacity         the memory could not be had.
    [[nodiscard]] core::Status init(std::uint32_t order_capacity) noexcept;
    [[nodiscard]] bool initialised() const noexcept { return slots_.data() != nullptr; }

    // Apply the feed message numbered `sequence`: an MdAddOrder, MdExecuted
    // or MdDeleted, as published. It must be the one after last_sequence().
    //   Protocol  out of turn, not a market data message, or one that does
    //             not fit the books: an order added twice, a fill or a
    //             delete of an order that is not there, a fill for more
    //             than is open.
    //   Capacity  more orders resting than there is room for.
    // After anything but Ok the image is no longer a copy of the books and
    // says so: consistent() is false and every later apply() is refused,
    // until reset().
    [[nodiscard]] core::Status apply(std::uint64_t sequence,
                                     std::span<const std::byte> message) noexcept;

    // Forget everything and stand at `last_sequence`, with no orders.
    void reset(std::uint64_t last_sequence) noexcept;
    // Put back one order of a snapshot. Call in the order they arrive.
    //   Protocol, Capacity  as for apply(), and with the same consequence.
    [[nodiscard]] core::Status restore(const wire::MdAddOrder& order) noexcept;

    [[nodiscard]] bool consistent() const noexcept { return consistent_; }
    // The books are as they stood after this feed message.
    [[nodiscard]] std::uint64_t last_sequence() const noexcept { return last_sequence_; }
    [[nodiscard]] std::uint32_t orders() const noexcept { return orders_; }
    [[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }

    // How many bytes a snapshot of `orders` orders takes.
    [[nodiscard]] static constexpr std::size_t snapshot_bytes(std::uint32_t orders) noexcept {
        return sizeof(wire::SnapshotBegin) + std::size_t{orders} * sizeof(wire::MdAddOrder) +
               sizeof(wire::SnapshotEnd);
    }

    // Write the snapshot: SnapshotBegin, an MdAddOrder for every resting
    // order oldest first, SnapshotEnd. Returns the bytes written, which is
    // snapshot_bytes(orders()), or 0 if `out` is too small or the image is
    // not consistent. Nothing is written in that case.
    [[nodiscard]] std::size_t snapshot(std::uint16_t stream_id,
                                       std::span<std::byte> out) const noexcept;

private:
    static constexpr std::uint32_t kNone = 0xFFFF'FFFF;

    struct Slot {
        std::uint64_t order_id = 0;
        std::uint64_t timestamp = 0;
        std::int32_t price = 0;
        std::uint32_t qty = 0;
        // Neighbours in arrival order, or the next free slot.
        std::uint32_t next = kNone;
        std::uint32_t prev = kNone;
        std::uint16_t symbol_id = 0;
        std::uint8_t side = 0;
        std::uint8_t reserved = 0;
    };

    [[nodiscard]] std::size_t home(std::uint64_t order_id) const noexcept;
    // The slot holding an order, or kNone.
    [[nodiscard]] std::uint32_t find(std::uint64_t order_id) const noexcept;
    [[nodiscard]] core::Status add(const wire::MdAddOrder& order) noexcept;
    [[nodiscard]] core::Status execute(const wire::MdExecuted& fill) noexcept;
    void remove(std::uint32_t slot) noexcept;
    [[nodiscard]] core::Status broken(core::Status status) noexcept;

    mem::Arena arena_{};
    std::span<Slot> slots_{};
    // Open addressing, linear probing. Holds slot + 1, and 0 for empty.
    std::span<std::uint32_t> index_{};
    std::size_t index_mask_ = 0;
    std::uint32_t capacity_ = 0;
    std::uint32_t orders_ = 0;
    std::uint32_t free_ = kNone;
    std::uint32_t oldest_ = kNone;
    std::uint32_t newest_ = kNone;
    std::uint64_t last_sequence_ = 0;
    bool consistent_ = false;
};

}  // namespace planck::recovery

#endif  // PLANCK_RECOVERY_BOOK_IMAGE_HPP
