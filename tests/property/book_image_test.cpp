#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include "planck/engine/shard.hpp"
#include "planck/recovery/book_image.hpp"
#include "planck/wire/codec.hpp"
#include "support/fixtures.hpp"
#include "support/shard_harness.hpp"

namespace planck::recovery {
namespace {

using core::Status;
using Bytes = std::vector<std::byte>;

// A real shard under a random load of orders and cancels, and everything it
// puts on its market data ring, in order.
struct Load {
    std::unique_ptr<engine::Shard> shard = std::make_unique<engine::Shard>();
    std::vector<Bytes> feed;
    std::vector<std::pair<std::uint16_t, std::uint64_t>> known;  // session, order id
    std::mt19937_64 rng;
    std::uint64_t next_client_id = 1;

    explicit Load(std::uint64_t seed) : rng(seed) {
        EXPECT_EQ(shard->init(test::small_shard()), Status::Ok);
    }

    void collect() {
        engine::Report report;
        while (shard->reports().try_pop(report)) {
            wire::OrderAccepted accepted;
            if (ok(wire::decode({report.bytes.data(), report.length}, accepted))) {
                known.emplace_back(report.session.raw(), accepted.order_id);
            }
        }
        engine::MarketEvent event;
        while (shard->market().try_pop(event)) {
            feed.emplace_back(event.bytes.data(), event.bytes.data() + event.length);
        }
    }

    void command() {
        engine::Command next;
        if (!known.empty() && rng() % 10 < 3) {
            const auto& victim = known[rng() % known.size()];
            next = test::cancel_order(victim.first, victim.second);
        } else {
            const auto session = static_cast<std::uint16_t>(1 + rng() % 4);
            const core::Side side = (rng() % 2 == 0) ? core::Side::Buy : core::Side::Sell;
            const auto price = static_cast<std::int32_t>(995 + rng() % 11);
            const auto qty = static_cast<std::uint32_t>(1 + rng() % 5);
            next = test::new_order(session, 3, side, price, qty, next_client_id++);
        }
        ASSERT_TRUE(shard->commands().try_push(next));
        static_cast<void>(shard->poll());
        collect();
    }
};

Bytes snapshot_of(const BookImage& image) {
    Bytes out(BookImage::snapshot_bytes(image.orders()));
    EXPECT_EQ(image.snapshot(2, out), out.size());
    return out;
}

// Load a snapshot the way a subscriber does.
void load(BookImage& image, const Bytes& snapshot) {
    std::span<const std::byte> rest{snapshot};
    wire::SnapshotBegin begin;
    ASSERT_EQ(wire::decode(rest, begin), Status::Ok);
    rest = rest.subspan(sizeof(begin));
    image.reset(begin.last_sequence);
    for (std::uint32_t i = 0; i < begin.orders; ++i) {
        wire::MdAddOrder order;
        ASSERT_EQ(wire::decode(rest, order), Status::Ok);
        ASSERT_EQ(image.restore(order), Status::Ok);
        rest = rest.subspan(sizeof(order));
    }
    wire::SnapshotEnd end;
    ASSERT_EQ(wire::decode(rest, end), Status::Ok);
    ASSERT_EQ(end.last_sequence, begin.last_sequence);
    ASSERT_EQ(rest.size(), sizeof(end));
}

// The promise of feed recovery: a subscriber that takes a snapshot at any
// moment and then follows the feed holds exactly what a subscriber holds
// that followed the feed from the first message.
TEST(BookImageProperty, ASnapshotAtAnyMomentPlusTheFeedAfterItIsTheWholeFeed) {
    const std::size_t commands = test::scaled(3000);
    for (const std::uint64_t seed : {1ULL, 2ULL, 3ULL}) {
        Load run(seed);
        for (std::size_t i = 0; i < commands && !::testing::Test::HasFailure(); ++i) {
            run.command();
        }
        ASSERT_GT(run.feed.size(), commands / 2) << "the load produced little market data";

        // One image follows everything, and is photographed along the way.
        BookImage whole;
        ASSERT_EQ(whole.init(4096), Status::Ok);
        std::vector<std::pair<std::size_t, Bytes>> photographs;
        std::mt19937_64 rng(seed + 100);
        bool held_orders = false;
        for (std::size_t i = 0; i < run.feed.size(); ++i) {
            if (i == 0 || rng() % 97 == 0) {
                photographs.emplace_back(i, snapshot_of(whole));
            }
            ASSERT_EQ(whole.apply(i + 1, run.feed[i]), Status::Ok)
                << "seed " << seed << ": message " << i + 1 << " does not fit the books";
            held_orders = held_orders || whole.orders() > 3;
        }
        ASSERT_TRUE(held_orders) << "nothing ever rested, so this showed nothing";
        photographs.emplace_back(run.feed.size(), snapshot_of(whole));
        const Bytes final_books = snapshot_of(whole);

        for (const auto& [taken_after, photograph] : photographs) {
            BookImage late;
            ASSERT_EQ(late.init(4096), Status::Ok);
            load(late, photograph);
            ASSERT_EQ(late.last_sequence(), taken_after);
            for (std::size_t i = taken_after; i < run.feed.size(); ++i) {
                ASSERT_EQ(late.apply(i + 1, run.feed[i]), Status::Ok)
                    << "seed " << seed << ": a snapshot after message " << taken_after
                    << " does not fit message " << i + 1;
            }
            ASSERT_EQ(snapshot_of(late), final_books)
                << "seed " << seed << ": a subscriber that started after message " << taken_after
                << " ended with different books";
        }
    }
}

}  // namespace
}  // namespace planck::recovery
