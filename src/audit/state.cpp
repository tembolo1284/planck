#include "planck/audit/state.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <new>
#include <tuple>
#include <utility>

namespace planck::audit {
namespace {

using core::Status;
using core::ok;

auto key(const book::Order& order) noexcept {
    return std::tuple{
        order.symbol.raw(),
        order.price.raw(),
        order.id.raw()
    };
}

void add_quote(
    Digest& hash,
    const book::Quote& quote
) noexcept {
    hash.number(quote.valid ? 1U : 0U);
    hash.number(static_cast<std::uint32_t>(quote.price.raw()));
    hash.number(quote.qty);
}

bool same_quote(
    const book::Quote& a,
    const book::Quote& b
) noexcept {
    return a.valid == b.valid &&
           (!a.valid ||
            (a.price == b.price && a.qty == b.qty));
}

}  // namespace

Status inspect_state(
    const engine::Shard& shard,
    const recovery::BookImage& image,
    StateResult& out
) noexcept {
    if (!shard.initialised() ||
        !image.initialised() ||
        !image.consistent()) {
        return Status::InvalidArgument;
    }

    const auto& store = shard.store();

    const std::uint32_t count = image.orders();

    std::uint32_t live = 0;

    for (mem::Index i = 0; i < store.capacity(); ++i) {
        if (store[i].id != core::kNoOrderId) {
            ++live;
        }
    }

    if (count != store.in_use() || count != live) {
        return Status::Protocol;
    }

    const std::size_t size =
        recovery::BookImage::snapshot_bytes(count);

    const std::unique_ptr<std::byte[]> storage{
        new (std::nothrow) std::byte[size]
    };

    const std::unique_ptr<mem::Index[]> slots{
        new (std::nothrow) mem::Index[std::max(count, 1U)]
    };

    if (!storage || !slots) {
        return Status::Capacity;
    }

    const std::span<std::byte> snapshot{
        storage.get(),
        size
    };

    if (image.snapshot(shard.id().raw(), snapshot) != size) {
        return Status::Protocol;
    }

    std::uint64_t previous = 0;
    std::size_t offset = sizeof(wire::SnapshotBegin);

    for (std::uint32_t i = 0; i < count; ++i) {
        wire::MdAddOrder md;

        if (!ok(wire::decode(snapshot.subspan(offset), md)) ||
            md.order_id <= previous) {
            return Status::Protocol;
        }

        previous = md.order_id;
        offset += sizeof(md);

        const mem::Index slot =
            store.find(core::OrderId{md.order_id});

        if (slot == mem::kNullIndex) {
            return Status::Protocol;
        }

        const auto& order = store[slot];

        if (md.symbol_id != order.symbol.raw() ||
            md.price != order.price.raw() ||
            md.qty != order.qty.raw() ||
            md.side != std::to_underlying(order.side) ||
            md.qty == 0 ||
            !core::is_valid(order.side)) {
            return Status::Protocol;
        }

        slots[i] = slot;
    }

    // Exchange ids increase with arrival.
    // Independently predict FIFO order within each price level.
    std::sort(
        slots.get(),
        slots.get() + count,
        [&store](mem::Index a, mem::Index b) noexcept {
            return key(store[a]) < key(store[b]);
        }
    );

    std::array<
        std::array<book::Quote, 2>,
        core::kMaxSymbols
    > best{};

    Digest hash;

    hash.number(kAuditVersion);
    hash.number(shard.id().raw());
    hash.number(count);

    std::uint32_t begin = 0;

    while (begin < count) {
        const auto& first = store[slots[begin]];

        const auto* book = shard.book(first.symbol);

        if (book == nullptr ||
            !book->in_band(first.price)) {
            return Status::Protocol;
        }

        std::uint32_t end = begin + 1;

        while (end < count) {
            const auto& next = store[slots[end]];

            if (next.symbol != first.symbol ||
                next.price != first.price) {
                break;
            }

            ++end;
        }

        std::uint64_t total = 0;

        for (std::uint32_t i = begin; i < end; ++i) {
            const auto& order = store[slots[i]];

            const mem::Index prev =
                i == begin
                    ? mem::kNullIndex
                    : slots[i - 1];

            const mem::Index next =
                i + 1 == end
                    ? mem::kNullIndex
                    : slots[i + 1];

            if (order.side != first.side ||
                order.prev != prev ||
                order.next != next) {
                return Status::Protocol;
            }

            total += order.qty.raw();

            hash.number(order.symbol.raw());

            hash.number(
                static_cast<std::uint32_t>(order.price.raw())
            );

            hash.number(order.id.raw());
            hash.number(order.owner);
            hash.number(order.qty.raw());
            hash.number(std::to_underlying(order.side));
        }

        if (book->quantity_at(first.price) != total) {
            return Status::Protocol;
        }

        auto& quote =
            best[first.symbol.raw()][core::index_of(first.side)];

        const bool better =
            !quote.valid ||
            (first.side == core::Side::Buy
                ? first.price > quote.price
                : first.price < quote.price);

        if (better) {
            quote = book::Quote{
                .price = first.price,
                .qty = total,
                .valid = true
            };
        }

        begin = end;
    }

    for (std::size_t i = 0; i < core::kMaxSymbols; ++i) {
        const auto* book = shard.book(
            core::SymbolId{static_cast<std::uint16_t>(i)}
        );

        if (book == nullptr) {
            continue;
        }

        const auto bid = book->best(core::Side::Buy);
        const auto ask = book->best(core::Side::Sell);

        if (!same_quote(bid, best[i][0]) ||
            !same_quote(ask, best[i][1]) ||
            (bid.valid && ask.valid &&
             bid.price >= ask.price)) {
            return Status::Protocol;
        }

        hash.number(i);

        hash.number(
            static_cast<std::uint32_t>(book->band_low().raw())
        );

        hash.number(book->band_ticks());

        add_quote(hash, bid);
        add_quote(hash, ask);
    }

    out = StateResult{
        hash.value,
        count
    };

    return Status::Ok;
}

}  // namespace planck::audit
