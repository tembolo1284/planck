#include "planck/recovery/book_image.hpp"

#include <bit>
#include <cstring>

#include "planck/core/contract.hpp"
#include "planck/sys/memory.hpp"
#include "planck/wire/codec.hpp"

namespace planck::recovery {

using core::Status;

namespace {

constexpr std::uint32_t kMaxOrders = std::uint32_t{1} << 30;

}  // namespace

Status BookImage::init(std::uint32_t order_capacity) noexcept {
    PLANCK_EXPECT(!initialised());
    if (order_capacity == 0 || order_capacity > kMaxOrders) {
        return Status::InvalidArgument;
    }
    // At most half full, so a probe is short.
    const std::size_t index_size = std::bit_ceil(std::size_t{order_capacity} * 2);
    const std::size_t bytes = std::size_t{order_capacity} * sizeof(Slot) +
                              index_size * sizeof(std::uint32_t) + 2 * core::kCacheLine;
    if (const Status status = arena_.init(bytes, sys::HugePages::Try); !ok(status)) {
        return status;
    }
    slots_ = arena_.allocate_array<Slot>(order_capacity);
    index_ = arena_.allocate_array<std::uint32_t>(index_size);
    if (slots_.empty() || index_.empty()) {
        return Status::Capacity;
    }
    index_mask_ = index_size - 1;
    capacity_ = order_capacity;
    reset(0);
    return Status::Ok;
}

void BookImage::reset(std::uint64_t last_sequence) noexcept {
    PLANCK_EXPECT(initialised());
    std::memset(index_.data(), 0, index_.size_bytes());
    for (std::uint32_t i = 0; i < capacity_; ++i) {
        slots_[i] = Slot{};
        slots_[i].next = (i + 1 < capacity_) ? i + 1 : kNone;
    }
    free_ = 0;
    oldest_ = kNone;
    newest_ = kNone;
    orders_ = 0;
    last_sequence_ = last_sequence;
    consistent_ = true;
}

std::size_t BookImage::home(std::uint64_t order_id) const noexcept {
    // Order ids count up from a shard's base, so their low bits alone would
    // do. Multiplying spreads them whatever a venue's ids look like.
    return static_cast<std::size_t>((order_id * 0x9E37'79B9'7F4A'7C15ULL) >> 20) & index_mask_;
}

std::uint32_t BookImage::find(std::uint64_t order_id) const noexcept {
    std::size_t at = home(order_id);
    // Never more than half full, so an empty entry always ends the probe.
    for (std::size_t probes = 0; probes <= index_mask_; ++probes) {
        const std::uint32_t entry = index_[at];
        if (entry == 0) {
            return kNone;
        }
        if (slots_[entry - 1].order_id == order_id) {
            return entry - 1;
        }
        at = (at + 1) & index_mask_;
    }
    return kNone;
}

Status BookImage::broken(Status status) noexcept {
    consistent_ = false;
    return status;
}

Status BookImage::add(const wire::MdAddOrder& order) noexcept {
    if (order.qty == 0 || order.side > 1 || order.reserved != 0) {
        return broken(Status::Protocol);
    }
    if (find(order.order_id) != kNone) {
        return broken(Status::Protocol);
    }
    if (free_ == kNone) {
        return broken(Status::Capacity);
    }
    const std::uint32_t slot = free_;
    Slot& entry = slots_[slot];
    free_ = entry.next;
    entry.order_id = order.order_id;
    entry.timestamp = order.timestamp;
    entry.price = order.price;
    entry.qty = order.qty;
    entry.symbol_id = order.symbol_id;
    entry.side = order.side;
    entry.next = kNone;
    entry.prev = newest_;
    if (newest_ != kNone) {
        slots_[newest_].next = slot;
    } else {
        oldest_ = slot;
    }
    newest_ = slot;

    std::size_t at = home(order.order_id);
    while (index_[at] != 0) {
        at = (at + 1) & index_mask_;
    }
    index_[at] = slot + 1;
    ++orders_;
    return Status::Ok;
}

void BookImage::remove(std::uint32_t slot) noexcept {
    PLANCK_EXPECT(slot < capacity_ && orders_ != 0);
    Slot& entry = slots_[slot];

    // Out of the index. Entries that were pushed past this one by a
    // collision are moved back, so that a probe never meets a hole before
    // the entry it is looking for.
    std::size_t hole = home(entry.order_id);
    while (index_[hole] != slot + 1) {
        hole = (hole + 1) & index_mask_;
    }
    std::size_t at = (hole + 1) & index_mask_;
    for (std::size_t probes = 0; probes <= index_mask_ && index_[at] != 0; ++probes) {
        const std::size_t wanted = home(slots_[index_[at] - 1].order_id);
        // Movable if the hole lies on the way from where it wants to be to
        // where it is.
        const std::size_t to_hole = (hole - wanted) & index_mask_;
        const std::size_t to_here = (at - wanted) & index_mask_;
        if (to_hole < to_here) {
            index_[hole] = index_[at];
            hole = at;
        }
        at = (at + 1) & index_mask_;
    }
    index_[hole] = 0;

    // Out of the list.
    if (entry.prev != kNone) {
        slots_[entry.prev].next = entry.next;
    } else {
        oldest_ = entry.next;
    }
    if (entry.next != kNone) {
        slots_[entry.next].prev = entry.prev;
    } else {
        newest_ = entry.prev;
    }
    entry = Slot{};
    entry.next = free_;
    free_ = slot;
    --orders_;
}

Status BookImage::execute(const wire::MdExecuted& fill) noexcept {
    const std::uint32_t slot = find(fill.order_id);
    if (slot == kNone || fill.reserved != 0) {
        return broken(Status::Protocol);
    }
    Slot& entry = slots_[slot];
    if (fill.qty == 0 || fill.qty > entry.qty || fill.symbol_id != entry.symbol_id) {
        return broken(Status::Protocol);
    }
    entry.qty -= fill.qty;
    if (entry.qty == 0) {
        remove(slot);  // filled: it is gone, and no MdDeleted follows
    }
    return Status::Ok;
}

Status BookImage::apply(std::uint64_t sequence, std::span<const std::byte> message) noexcept {
    PLANCK_EXPECT(initialised());
    if (!consistent_) {
        return Status::Protocol;
    }
    if (sequence != last_sequence_ + 1 || message.size() < sizeof(wire::MsgHeader)) {
        return broken(Status::Protocol);
    }
    wire::MsgHeader header;
    std::memcpy(&header, message.data(), sizeof(header));
    Status status = Status::Protocol;
    switch (header.type) {
        case wire::MsgType::MdAddOrder: {
            wire::MdAddOrder order;
            status = wire::decode(message, order);
            status = ok(status) ? add(order) : status;
            break;
        }
        case wire::MsgType::MdExecuted: {
            wire::MdExecuted fill;
            status = wire::decode(message, fill);
            status = ok(status) ? execute(fill) : status;
            break;
        }
        case wire::MsgType::MdDeleted: {
            wire::MdDeleted deleted;
            status = wire::decode(message, deleted);
            if (ok(status)) {
                const std::uint32_t slot = find(deleted.order_id);
                if (slot == kNone || deleted.reserved != 0 ||
                    deleted.symbol_id != slots_[slot].symbol_id) {
                    status = Status::Protocol;
                } else {
                    remove(slot);
                }
            }
            break;
        }
        default:
            break;
    }
    if (!ok(status)) {
        // Whatever the codec called it, to the image it is a message that
        // cannot be applied.
        return broken((status == Status::Capacity) ? Status::Capacity : Status::Protocol);
    }
    last_sequence_ = sequence;
    return Status::Ok;
}

Status BookImage::restore(const wire::MdAddOrder& order) noexcept {
    PLANCK_EXPECT(initialised());
    if (!consistent_) {
        return Status::Protocol;
    }
    return add(order);
}

std::size_t BookImage::snapshot(std::uint16_t stream_id, std::span<std::byte> out) const noexcept {
    PLANCK_EXPECT(initialised());
    const std::size_t bytes = snapshot_bytes(orders_);
    if (!consistent_ || out.size() < bytes) {
        return 0;
    }
    std::byte* to = out.data();
    const auto put = [&to](const auto& message) noexcept {
        std::memcpy(to, &message, sizeof(message));
        to += sizeof(message);
    };

    wire::SnapshotBegin begin{};
    begin.stream_id = stream_id;
    begin.last_sequence = last_sequence_;
    begin.orders = orders_;
    put(begin);

    std::uint32_t written = 0;
    for (std::uint32_t slot = oldest_; slot != kNone && written < orders_; slot = slots_[slot].next) {
        const Slot& entry = slots_[slot];
        wire::MdAddOrder order{};
        order.symbol_id = entry.symbol_id;
        order.side = entry.side;
        order.order_id = entry.order_id;
        order.price = entry.price;
        order.qty = entry.qty;
        order.timestamp = entry.timestamp;
        put(order);
        ++written;
    }
    PLANCK_ASSERT(written == orders_);

    wire::SnapshotEnd end{};
    end.stream_id = stream_id;
    end.last_sequence = last_sequence_;
    put(end);
    PLANCK_ENSURE(static_cast<std::size_t>(to - out.data()) == bytes);
    return bytes;
}

}  // namespace planck::recovery
