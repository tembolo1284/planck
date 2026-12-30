#include <chrono>
#include <thread>
#include <atomic>
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "planck/engine/shard.hpp"
#include "support/shard_harness.hpp"

namespace planck::engine {
namespace {

using core::Side;
using core::Status;
using core::TimeInForce;
using test::as;
using test::cancel_order;
using test::new_order;
using test::small_shard;
using test::type_of;

// A shard driven by hand on the test's own thread: push one command, poll
// once, collect what came out.
class ShardTest : public ::testing::Test {
protected:
    void SetUp() override { start(small_shard()); }

    void start(const ShardConfig& config) {
        shard_ = std::make_unique<Shard>();
        ASSERT_EQ(shard_->init(config), Status::Ok);
    }

    void collect() {
        shard_->reports().drain(1U << 20, [this](const Report& r) noexcept { reports_.push_back(r); });
        shard_->market().drain(1U << 20, [this](const MarketEvent& e) noexcept { market_.push_back(e); });
    }

    void submit(const Command& command) {
        reports_.clear();
        market_.clear();
        ASSERT_TRUE(shard_->commands().try_push(command));
        ASSERT_EQ(shard_->poll(), 1U);
        collect();
    }

    // Rest an order and return the venue's id for it.
    std::uint64_t rest(std::uint16_t session, Side side, std::int32_t price, std::uint32_t qty,
                       std::uint16_t symbol = 3) {
        submit(new_order(session, symbol, side, price, qty, next_client_id_++));
        EXPECT_EQ(reports_.size(), 1U);
        EXPECT_EQ(market_.size(), 1U);
        return reports_.empty() ? 0 : as<wire::OrderAccepted>(reports_[0]).order_id;
    }

    std::unique_ptr<Shard> shard_;
    std::vector<Report> reports_;
    std::vector<MarketEvent> market_;
    std::uint64_t next_client_id_ = 1000;
};

TEST(ShardConfigTest, RejectsBadConfigurations) {
    const auto init_with = [](auto change) {
        ShardConfig config = small_shard();
        change(config);
        const auto shard = std::make_unique<Shard>();
        const Status status = shard->init(config);
        EXPECT_FALSE(shard->initialised());
        return status;
    };
    static constexpr SymbolConfig kDuplicate[] = {{core::SymbolId{3}, core::Price{0}, 64},
                                                  {core::SymbolId{3}, core::Price{0}, 64}};
    static constexpr SymbolConfig kBadId[] = {{core::SymbolId{5000}, core::Price{0}, 64}};
    static constexpr SymbolConfig kBadBand[] = {{core::SymbolId{5}, core::Price{0}, 100}};

    EXPECT_EQ(init_with([](ShardConfig& c) { c.symbols = {}; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ShardConfig& c) { c.order_capacity = 0; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ShardConfig& c) { c.command_ring_capacity = 1000; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ShardConfig& c) { c.report_ring_capacity = 64; }), Status::InvalidArgument)
        << "report ring smaller than the stage";
    EXPECT_EQ(init_with([](ShardConfig& c) { c.shard = core::ShardId{16}; }), Status::OutOfRange);
    EXPECT_EQ(init_with([](ShardConfig& c) { c.symbols = kDuplicate; }), Status::Duplicate);
    EXPECT_EQ(init_with([](ShardConfig& c) { c.symbols = kBadId; }), Status::OutOfRange);
    EXPECT_EQ(init_with([](ShardConfig& c) { c.symbols = kBadBand; }), Status::InvalidArgument);
}

TEST_F(ShardTest, StartsIdleWithItsBooks) {
    EXPECT_TRUE(shard_->initialised());
    EXPECT_EQ(shard_->id(), core::ShardId{2});
    EXPECT_EQ(shard_->init(small_shard()), Status::Duplicate);
    EXPECT_NE(shard_->book(core::SymbolId{3}), nullptr);
    EXPECT_NE(shard_->book(core::SymbolId{700}), nullptr);
    EXPECT_EQ(shard_->book(core::SymbolId{4}), nullptr);
    EXPECT_EQ(shard_->book(core::SymbolId{9999}), nullptr);
    EXPECT_EQ(shard_->poll(), 0U);
}

TEST_F(ShardTest, UnknownSymbolIsRejectedToTheSender) {
    submit(new_order(1, 99, Side::Buy, 1000, 5, 11, TimeInForce::Day, core::OrderType::Limit, 12345));
    ASSERT_EQ(reports_.size(), 1U);
    EXPECT_TRUE(market_.empty());
    EXPECT_EQ(reports_[0].session, core::SessionId{1});
    EXPECT_EQ(reports_[0].ingress_tsc, 12345U) << "ingress time must ride along for latency measurement";
    const auto rejected = as<wire::OrderRejected>(reports_[0]);
    EXPECT_EQ(rejected.reason, wire::RejectCode::UnknownSymbol);
    EXPECT_EQ(rejected.client_order_id, 11U);
}

TEST_F(ShardTest, BookRejectionsBecomeWireCodes) {
    submit(new_order(1, 3, Side::Buy, 5000, 5, 1));
    EXPECT_EQ(as<wire::OrderRejected>(reports_.at(0)).reason, wire::RejectCode::PriceOutOfBand);
    submit(new_order(1, 3, Side::Buy, 1000, 0, 2));
    EXPECT_EQ(as<wire::OrderRejected>(reports_.at(0)).reason, wire::RejectCode::InvalidQuantity);
    submit(new_order(1, 3, Side::Sell, 1000, 9, 3, TimeInForce::FillOrKill));
    EXPECT_EQ(as<wire::OrderRejected>(reports_.at(0)).reason, wire::RejectCode::NotFillable);
    EXPECT_TRUE(market_.empty());
    EXPECT_EQ(shard_->stats().rejected, 3U);
}

TEST_F(ShardTest, RestingOrderIsAcknowledgedAndPublished) {
    submit(new_order(1, 3, Side::Buy, 1000, 10, 15));
    ASSERT_EQ(reports_.size(), 1U);
    ASSERT_EQ(market_.size(), 1U);

    const auto accepted = as<wire::OrderAccepted>(reports_[0]);
    EXPECT_EQ(accepted.client_order_id, 15U);
    EXPECT_NE(accepted.order_id, 0U);
    EXPECT_EQ(accepted.order_id >> 60, 2U) << "order id carries the shard";
    EXPECT_GT(accepted.timestamp, 1'600'000'000ULL * 1'000'000'000ULL) << "timestamp is wall-clock ns";

    const auto added = as<wire::MdAddOrder>(market_[0]);
    EXPECT_EQ(added.order_id, accepted.order_id);
    EXPECT_EQ(added.symbol_id, 3);
    EXPECT_EQ(added.side, 0);
    EXPECT_EQ(added.price, 1000);
    EXPECT_EQ(added.qty, 10U);
    EXPECT_EQ(added.timestamp, accepted.timestamp) << "one clock read per command";
}

TEST_F(ShardTest, TradeIsReportedToBothSidesAndPrintedOnce) {
    const std::uint64_t first = rest(1, Side::Buy, 1000, 10);
    const std::uint64_t second = rest(2, Side::Buy, 1000, 4);

    // Session 3 sells 12: all of the first order and half of the second.
    submit(new_order(3, 3, Side::Sell, 999, 12, 17));
    ASSERT_EQ(reports_.size(), 5U);
    ASSERT_EQ(market_.size(), 2U);

    const auto accepted = as<wire::OrderAccepted>(reports_[0]);
    EXPECT_EQ(reports_[0].session, core::SessionId{3}) << "acceptance comes before any fill";

    const auto taker1 = as<wire::Executed>(reports_[1]);
    const auto maker1 = as<wire::Executed>(reports_[2]);
    const auto taker2 = as<wire::Executed>(reports_[3]);
    const auto maker2 = as<wire::Executed>(reports_[4]);
    EXPECT_EQ(reports_[1].session, core::SessionId{3});
    EXPECT_EQ(reports_[2].session, core::SessionId{1});
    EXPECT_EQ(reports_[3].session, core::SessionId{3});
    EXPECT_EQ(reports_[4].session, core::SessionId{2});

    EXPECT_EQ(taker1.liquidity, wire::Liquidity::Taker);
    EXPECT_EQ(taker1.order_id, accepted.order_id);
    EXPECT_EQ(taker1.qty, 10U);
    EXPECT_EQ(taker1.price, 1000) << "trade at the resting price, not the taker's 999";
    EXPECT_EQ(taker1.leaves, 2U);
    EXPECT_EQ(maker1.liquidity, wire::Liquidity::Maker);
    EXPECT_EQ(maker1.order_id, first);
    EXPECT_EQ(maker1.leaves, 0U);
    EXPECT_EQ(maker1.match_id, taker1.match_id);
    EXPECT_EQ(maker1.match_id >> 60, 2U);

    EXPECT_EQ(taker2.qty, 2U);
    EXPECT_EQ(taker2.leaves, 0U);
    EXPECT_EQ(maker2.order_id, second);
    EXPECT_EQ(maker2.leaves, 2U);
    EXPECT_EQ(taker2.match_id, taker1.match_id + 1);

    const auto print1 = as<wire::MdExecuted>(market_[0]);
    const auto print2 = as<wire::MdExecuted>(market_[1]);
    EXPECT_EQ(print1.order_id, first);
    EXPECT_EQ(print1.qty, 10U);
    EXPECT_EQ(print1.price, 1000);
    EXPECT_EQ(print1.match_id, taker1.match_id);
    EXPECT_EQ(print2.order_id, second);
    EXPECT_EQ(print2.qty, 2U);
    EXPECT_EQ(shard_->stats().trades, 2U);
}

TEST_F(ShardTest, OwnerCanCancel) {
    const std::uint64_t id = rest(5, Side::Sell, -100, 3, 700);
    submit(cancel_order(5, id));
    ASSERT_EQ(reports_.size(), 1U);
    ASSERT_EQ(market_.size(), 1U);

    const auto canceled = as<wire::Canceled>(reports_[0]);
    EXPECT_EQ(canceled.reason, wire::CancelReason::UserRequested);
    EXPECT_EQ(canceled.order_id, id);
    EXPECT_EQ(canceled.qty, 3U);
    const auto deleted = as<wire::MdDeleted>(market_[0]);
    EXPECT_EQ(deleted.order_id, id);
    EXPECT_EQ(deleted.symbol_id, 700);
    EXPECT_EQ(shard_->store().in_use(), 0U);
}

TEST_F(ShardTest, NobodyElseCanCancel) {
    const std::uint64_t id = rest(1, Side::Buy, 1000, 10);

    submit(cancel_order(2, id));
    ASSERT_EQ(reports_.size(), 1U);
    EXPECT_TRUE(market_.empty());
    const auto refused = as<wire::CancelRejected>(reports_[0]);
    // Deliberately the same answer as for an id that never existed.
    EXPECT_EQ(refused.reason, wire::RejectCode::UnknownOrder);
    EXPECT_EQ(refused.order_id, id);
    EXPECT_EQ(shard_->store().in_use(), 1U) << "the order must still be resting";

    submit(cancel_order(2, 123456));
    EXPECT_EQ(as<wire::CancelRejected>(reports_.at(0)).reason, wire::RejectCode::UnknownOrder);
}

TEST_F(ShardTest, FilledOrderCannotBeCancelled) {
    const std::uint64_t id = rest(1, Side::Buy, 1000, 10);
    submit(new_order(2, 3, Side::Sell, 1000, 10, 50));
    submit(cancel_order(1, id));
    ASSERT_EQ(reports_.size(), 1U);
    EXPECT_EQ(type_of(reports_[0]), wire::MsgType::CancelRejected);
}

TEST_F(ShardTest, UnfilledRemainderOfAnIocIsCancelled) {
    rest(1, Side::Buy, 1000, 2);
    submit(new_order(4, 3, Side::Sell, 990, 50, 18, TimeInForce::ImmediateOrCancel));
    ASSERT_EQ(reports_.size(), 4U);
    EXPECT_EQ(type_of(reports_[0]), wire::MsgType::OrderAccepted);
    EXPECT_EQ(type_of(reports_[1]), wire::MsgType::Executed);
    EXPECT_EQ(type_of(reports_[2]), wire::MsgType::Executed);

    const auto canceled = as<wire::Canceled>(reports_[3]);
    EXPECT_EQ(reports_[3].session, core::SessionId{4});
    EXPECT_EQ(canceled.reason, wire::CancelReason::Unfilled);
    EXPECT_EQ(canceled.qty, 48U);
    EXPECT_EQ(canceled.order_id, as<wire::OrderAccepted>(reports_[0]).order_id);
    ASSERT_EQ(market_.size(), 1U) << "the remainder never rested, so no add";
    EXPECT_EQ(type_of(market_[0]), wire::MsgType::MdExecuted);
}

TEST_F(ShardTest, MarketOrderIntoAnEmptyBookIsAcceptedThenCancelled) {
    submit(new_order(4, 3, Side::Buy, 0, 7, 19, TimeInForce::Day, core::OrderType::Market));
    ASSERT_EQ(reports_.size(), 2U);
    EXPECT_TRUE(market_.empty());
    EXPECT_EQ(type_of(reports_[0]), wire::MsgType::OrderAccepted);
    EXPECT_EQ(as<wire::Canceled>(reports_[1]).qty, 7U);
}

TEST_F(ShardTest, SweepLargerThanTheStageLosesNothing) {
    // 300 fills make 601 reports, well past the 128-entry stage.
    constexpr std::uint32_t kMakers = 300;
    for (std::uint32_t i = 0; i < kMakers; ++i) {
        rest(static_cast<std::uint16_t>(10 + i % 7), Side::Sell, static_cast<std::int32_t>(1010 + i % 3), 1);
    }
    submit(new_order(9, 3, Side::Buy, 1100, kMakers, 5000));
    ASSERT_EQ(reports_.size(), 1U + 2U * kMakers);
    ASSERT_EQ(market_.size(), kMakers);
    EXPECT_EQ(type_of(reports_[0]), wire::MsgType::OrderAccepted);

    std::uint32_t left = kMakers;
    std::int32_t last_price = 0;
    for (std::uint32_t i = 0; i < kMakers; ++i) {
        const auto taker = as<wire::Executed>(reports_[1 + 2 * i]);
        const auto maker = as<wire::Executed>(reports_[2 + 2 * i]);
        --left;
        ASSERT_EQ(taker.leaves, left);
        ASSERT_EQ(taker.liquidity, wire::Liquidity::Taker);
        ASSERT_EQ(maker.liquidity, wire::Liquidity::Maker);
        ASSERT_EQ(maker.match_id, taker.match_id);
        ASSERT_GE(taker.price, last_price) << "a buy sweeps from the lowest ask upward";
        last_price = taker.price;
    }
    EXPECT_EQ(shard_->store().in_use(), 0U);
}

TEST_F(ShardTest, SlowConsumerStallsMatchingAndLosesNothing) {
    ShardConfig config = small_shard();
    config.report_ring_capacity = 128;
    config.market_ring_capacity = 128;
    start(config);

    constexpr std::uint64_t kOrders = 2000;
    for (std::uint64_t i = 0; i < kOrders; ++i) {
        const bool buy = (i % 2 == 1);
        ASSERT_TRUE(shard_->commands().try_push(
            new_order(1, 3, buy ? Side::Buy : Side::Sell, buy ? 950 : 1050, 1, i)));
    }

    // Nobody is reading the reports, so the shard must stop after the ring
    // fills and stay stopped.
    std::size_t handled = 0;
    for (std::size_t n = shard_->poll(); n != 0; n = shard_->poll()) {
        handled += n;
    }
    EXPECT_GE(handled, 128U);
    EXPECT_LE(handled, 130U);
    EXPECT_EQ(shard_->reports().size_approx(), 128U);
    EXPECT_GE(shard_->stats().stalls, 1U);
    EXPECT_EQ(shard_->poll(), 0U);

    // Start reading. Everything arrives, in order.
    for (int round = 0; round < 100'000 && handled < kOrders; ++round) {
        collect();
        handled += shard_->poll();
    }
    collect();
    static_cast<void>(shard_->poll());
    collect();
    ASSERT_EQ(handled, kOrders);
    ASSERT_EQ(reports_.size(), kOrders);
    ASSERT_EQ(market_.size(), kOrders);
    for (std::uint64_t i = 0; i < kOrders; ++i) {
        ASSERT_EQ(as<wire::OrderAccepted>(reports_[i]).client_order_id, i);
    }
}

TEST_F(ShardTest, TimestampsNeverGoBackwards) {
    // The shard re-anchors its clock to the wall clock when idle, and the
    // wall clock can be steered backwards. Message timestamps must not follow.
    std::uint64_t previous = 0;
    for (int round = 0; round < 200; ++round) {
        submit(new_order(1, 3, Side::Buy, 950, 1, next_client_id_++, TimeInForce::ImmediateOrCancel));
        const std::uint64_t timestamp = as<wire::OrderAccepted>(reports_.at(0)).timestamp;
        ASSERT_GE(timestamp, previous);
        previous = timestamp;
        static_cast<void>(shard_->poll());  // an idle pass, which may re-anchor
    }
}

// ---- Journal and replay ----

bool same_bytes(const MarketEvent& a, const MarketEvent& b) {
    return a.length == b.length && std::memcmp(a.bytes.data(), b.bytes.data(), a.length) == 0;
}

std::vector<JournalEntry> drain_journal(Shard& shard) {
    std::vector<JournalEntry> entries;
    shard.journal().drain(1U << 20, [&](const JournalEntry& e) noexcept { entries.push_back(e); });
    return entries;
}

ShardConfig journaling_shard() {
    ShardConfig config = small_shard();
    config.journal_ring_capacity = 1U << 10;
    return config;
}

TEST_F(ShardTest, JournalingIsOffUnlessAskedFor) {
    EXPECT_FALSE(shard_->journaling());
    submit(new_order(1, 3, Side::Buy, 950, 1, 1));
    EXPECT_EQ(shard_->sequence(), 1U) << "commands are counted either way";

    ShardConfig bad = small_shard();
    bad.journal_ring_capacity = 1000;  // not a power of two
    Shard shard;
    EXPECT_EQ(shard.init(bad), Status::InvalidArgument);
}

TEST_F(ShardTest, JournalsEveryCommandExactlyAsHandled) {
    start(journaling_shard());
    ASSERT_TRUE(shard_->journaling());

    const Command first = new_order(1, 3, Side::Sell, 1000, 5, 11);
    const Command second = new_order(2, 9, Side::Buy, 1000, 5, 12);  // unknown symbol: rejected
    submit(first);
    const std::uint64_t accepted_at = as<wire::OrderAccepted>(reports_.at(0)).timestamp;
    const std::uint64_t order_id = as<wire::OrderAccepted>(reports_.at(0)).order_id;
    submit(second);
    const Command third = cancel_order(1, order_id);
    submit(third);
    const std::uint64_t canceled_at = as<wire::Canceled>(reports_.at(0)).timestamp;

    const std::vector<JournalEntry> entries = drain_journal(*shard_);
    ASSERT_EQ(entries.size(), 3U) << "rejected commands are journaled too: replay must reject them again";
    const Command* const expected[] = {&first, &second, &third};
    for (std::size_t i = 0; i < entries.size(); ++i) {
        EXPECT_EQ(entries[i].sequence, i + 1);
        EXPECT_EQ(std::memcmp(&entries[i].command, expected[i], sizeof(Command)), 0) << "entry " << i;
    }
    EXPECT_EQ(entries[0].timestamp_ns, accepted_at) << "the journal must hold the time the reports carried";
    EXPECT_EQ(entries[2].timestamp_ns, canceled_at);
    EXPECT_LE(entries[0].timestamp_ns, entries[1].timestamp_ns);
    EXPECT_EQ(shard_->sequence(), 3U);
}

TEST_F(ShardTest, ReplayRebuildsTheSameStreamAndSaysNothingToSessions) {
    start(journaling_shard());

    // A session that rests, trades, sweeps, cancels and is refused.
    std::vector<MarketEvent> original;
    std::vector<std::uint64_t> resting;
    for (std::uint32_t round = 0; round < 120; ++round) {
        const auto price = static_cast<std::int32_t>(1000 + (round % 7));
        submit(new_order(1, 3, Side::Sell, price, 3 + (round % 4), next_client_id_++));
        resting.push_back(as<wire::OrderAccepted>(reports_.at(0)).order_id);
        original.insert(original.end(), market_.begin(), market_.end());
        if (round % 3 == 0) {
            submit(new_order(2, 3, Side::Buy, 1003, 5, next_client_id_++, TimeInForce::ImmediateOrCancel));
            original.insert(original.end(), market_.begin(), market_.end());
        }
        if (round % 5 == 0) {
            submit(cancel_order(1, resting[round / 2]));  // some live, some long gone
            original.insert(original.end(), market_.begin(), market_.end());
        }
        if (round % 11 == 0) {
            submit(new_order(3, 3, Side::Buy, 5000, 1, next_client_id_++));  // outside the band
        }
    }
    const std::vector<JournalEntry> entries = drain_journal(*shard_);
    ASSERT_EQ(entries.size(), shard_->sequence());
    ASSERT_GT(shard_->stats().trades, 10U);
    ASSERT_GT(shard_->stats().cancels, 5U);
    ASSERT_GT(shard_->store().in_use(), 10U);

    auto rebuilt = std::make_unique<Shard>();
    ASSERT_EQ(rebuilt->init(journaling_shard()), Status::Ok);
    std::vector<MarketEvent> replayed;
    for (const JournalEntry& entry : entries) {
        ASSERT_TRUE(rebuilt->try_replay(entry.command, entry.timestamp_ns));
        rebuilt->market().drain(1U << 20, [&](const MarketEvent& e) noexcept { replayed.push_back(e); });
    }

    ASSERT_EQ(replayed.size(), original.size());
    for (std::size_t i = 0; i < original.size(); ++i) {
        ASSERT_TRUE(same_bytes(replayed[i], original[i]))
            << "market message " << i << " differs: ids, prices or times did not come out the same";
    }
    Report unwanted;
    EXPECT_FALSE(rebuilt->reports().try_pop(unwanted)) << "replay reported to a session that is gone";
    EXPECT_TRUE(drain_journal(*rebuilt).empty()) << "replay journaled what it was reading";
    EXPECT_EQ(rebuilt->sequence(), shard_->sequence());
    EXPECT_EQ(rebuilt->store().in_use(), shard_->store().in_use());
    EXPECT_EQ(rebuilt->stats().trades, shard_->stats().trades);
    EXPECT_EQ(rebuilt->stats().rejected, shard_->stats().rejected);

    // Going live afterwards carries straight on: the next sequence number,
    // a time no earlier than the last replayed one, and reports again.
    ASSERT_TRUE(rebuilt->commands().try_push(new_order(9, 3, Side::Buy, 950, 1, 1)));
    ASSERT_EQ(rebuilt->poll(), 1U);
    const std::vector<JournalEntry> live = drain_journal(*rebuilt);
    ASSERT_EQ(live.size(), 1U);
    EXPECT_EQ(live[0].sequence, entries.back().sequence + 1);
    EXPECT_GE(live[0].timestamp_ns, entries.back().timestamp_ns);
    EXPECT_TRUE(rebuilt->reports().try_pop(unwanted));
}

TEST_F(ShardTest, ReplayWaitsForRoomAndLosesNothing) {
    ShardConfig config = small_shard();
    config.market_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);  // the smallest allowed
    start(config);

    // Nobody drains the market ring. Each replayed order adds one event.
    std::uint64_t accepted = 0;
    bool stalled = false;
    for (std::uint64_t i = 1; i <= 200 && !stalled; ++i) {
        if (shard_->try_replay(new_order(1, 3, Side::Buy, 950, 1, i), 1000 + i)) {
            ++accepted;
        } else {
            stalled = true;
        }
    }
    ASSERT_TRUE(stalled) << "replay ran on with nowhere to put its output";
    EXPECT_EQ(shard_->sequence(), accepted) << "a refused replay must not have handled the command";
    EXPECT_GE(shard_->stats().stalls, 1U);

    // Once a consumer runs, it goes through, and every event is there.
    std::uint64_t events = 0;
    shard_->market().drain(1U << 20, [&](const MarketEvent&) noexcept { ++events; });
    ASSERT_TRUE(shard_->try_replay(new_order(1, 3, Side::Buy, 950, 1, 999), 5000));
    shard_->market().drain(1U << 20, [&](const MarketEvent&) noexcept { ++events; });
    EXPECT_EQ(events, accepted + 1);
}

// F-45. A restart replays the journal before any recorder or replication
// sender runs, so the replay itself has to say its commands are committed.
TEST_F(ShardTest, AReplayedCommandIsCommittedBeforeItsOutputIsStaged) {
    ShardConfig config = small_shard();
    config.journal_ring_capacity = 1U << 10;
    start(config);
    // The strictest rule: the disk and a standby must both have a command.
    shard_->set_commit_rule(true, true);
    ASSERT_EQ(shard_->durable(), 0U);
    ASSERT_EQ(shard_->replicated(), 0U);

    for (std::uint64_t i = 1; i <= 50; ++i) {
        const Side side = ((i % 2) == 0) ? Side::Sell : Side::Buy;
        ASSERT_TRUE(shard_->try_replay(new_order(1, 3, side, 950, 1, i), 1000 + i));
        ASSERT_EQ(shard_->sequence(), i);
        EXPECT_EQ(shard_->durable(), i);
        EXPECT_EQ(shard_->replicated(), i);
        EXPECT_EQ(shard_->committed(), i);
        market_.clear();
        collect();
        ASSERT_FALSE(market_.empty());
        for (const MarketEvent& event : market_) {
            EXPECT_TRUE(engine::durable_by(event.commit, shard_->committed()))
                << "a replayed event would be held back from the feed";
        }
    }
}

TEST_F(ShardTest, AReplayThatHasToWaitCommitsNothing) {
    ShardConfig config = small_shard();
    config.market_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    config.journal_ring_capacity = 1U << 10;
    start(config);

    // Nobody drains the market ring, so the replay stops when it is full.
    std::uint64_t accepted = 0;
    for (std::uint64_t i = 1; i <= 200; ++i) {
        if (!shard_->try_replay(new_order(1, 3, Side::Buy, 950, 1, i), 1000 + i)) {
            break;
        }
        ++accepted;
    }
    ASSERT_LT(accepted, 200U) << "replay ran on with nowhere to put its output";
    EXPECT_EQ(shard_->sequence(), accepted);
    EXPECT_EQ(shard_->durable(), accepted) << "a refused command was called committed";
    EXPECT_EQ(shard_->replicated(), accepted);
}

TEST_F(ShardTest, CountsWhatItDid) {
    const std::uint64_t id = rest(1, Side::Buy, 1000, 10);
    submit(new_order(2, 3, Side::Sell, 1000, 4, 1));
    submit(new_order(2, 99, Side::Sell, 1000, 4, 2));
    submit(cancel_order(1, id));
    submit(cancel_order(1, id));

    const ShardStats& stats = shard_->stats();
    EXPECT_EQ(stats.commands, 5U);
    EXPECT_EQ(stats.accepted, 2U);
    EXPECT_EQ(stats.rejected, 1U);
    EXPECT_EQ(stats.trades, 1U);
    EXPECT_EQ(stats.cancels, 1U);
    EXPECT_EQ(stats.cancel_rejects, 1U);
    EXPECT_EQ(stats.stalls, 0U);
}

TEST_F(ShardTest, AClosedSessionLosesExactlyItsRestingOrders) {
    const std::uint64_t first = rest(1, Side::Buy, 1000, 10);
    const std::uint64_t other = rest(2, Side::Buy, 1000, 7);
    const std::uint64_t second = rest(1, Side::Sell, 20, 5, 700);
    const std::uint64_t third = rest(1, Side::Sell, 1010, 3);

    submit(test::session_closed(1));

    // Newest first, each told to its owner and taken off the feed.
    const std::uint64_t expected[] = {third, second, first};
    const std::uint32_t quantities[] = {3, 5, 10};
    const std::uint16_t symbols[] = {3, 700, 3};
    ASSERT_EQ(reports_.size(), 3U);
    ASSERT_EQ(market_.size(), 3U);
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(reports_[i].session, core::SessionId{1});
        const auto canceled = as<wire::Canceled>(reports_[i]);
        EXPECT_EQ(canceled.order_id, expected[i]);
        EXPECT_EQ(canceled.qty, quantities[i]);
        EXPECT_EQ(canceled.reason, wire::CancelReason::Disconnected);
        const auto deleted = as<wire::MdDeleted>(market_[i]);
        EXPECT_EQ(deleted.order_id, expected[i]);
        EXPECT_EQ(deleted.symbol_id, symbols[i]);
        EXPECT_EQ(deleted.timestamp, canceled.timestamp);
    }

    // The other session is untouched, and can still cancel its own.
    EXPECT_EQ(shard_->store().in_use(), 1U);
    EXPECT_EQ(shard_->book(core::SymbolId{3})->quantity_at(core::Price{1000}), 7U);
    EXPECT_EQ(shard_->book(core::SymbolId{3})->quantity_at(core::Price{1010}), 0U);
    EXPECT_EQ(shard_->book(core::SymbolId{700})->quantity_at(core::Price{20}), 0U);
    submit(cancel_order(2, other));
    EXPECT_EQ(as<wire::Canceled>(reports_.at(0)).reason, wire::CancelReason::UserRequested);

    // Closing again finds nothing. So does cancelling what the close took.
    submit(test::session_closed(1));
    EXPECT_TRUE(reports_.empty());
    EXPECT_TRUE(market_.empty());
    submit(cancel_order(1, first));
    EXPECT_EQ(as<wire::CancelRejected>(reports_.at(0)).reason, wire::RejectCode::UnknownOrder);

    EXPECT_EQ(shard_->stats().session_closes, 2U);
    EXPECT_EQ(shard_->stats().disconnect_cancels, 3U);
    EXPECT_EQ(shard_->stats().cancels, 1U) << "a disconnect is not a cancel request";
}

TEST_F(ShardTest, AClosedSessionKeepsNothingThatHadAlreadyLeftTheBook) {
    const std::uint64_t filled = rest(1, Side::Sell, 1000, 4);
    const std::uint64_t part_filled = rest(1, Side::Sell, 1001, 10);
    const std::uint64_t cancelled = rest(1, Side::Sell, 1002, 6);
    const std::uint64_t untouched = rest(1, Side::Sell, 1003, 8);
    submit(new_order(2, 3, Side::Buy, 1001, 7, 1, TimeInForce::ImmediateOrCancel));
    ASSERT_EQ(shard_->stats().trades, 2U);
    submit(cancel_order(1, cancelled));
    static_cast<void>(filled);

    submit(test::session_closed(1));
    ASSERT_EQ(reports_.size(), 2U) << "an order that had traded away or been cancelled came back";
    ASSERT_EQ(market_.size(), 2U);
    EXPECT_EQ(as<wire::Canceled>(reports_[0]).order_id, untouched);
    EXPECT_EQ(as<wire::Canceled>(reports_[0]).qty, 8U);
    EXPECT_EQ(as<wire::Canceled>(reports_[1]).order_id, part_filled);
    EXPECT_EQ(as<wire::Canceled>(reports_[1]).qty, 7U) << "only what was still open";
    EXPECT_EQ(shard_->store().in_use(), 0U);
}

TEST_F(ShardTest, ASlotUsedAgainBelongsToItsNewOwnerOnly) {
    // The store hands the slot just freed to the next order. Free one of
    // session 1's by a cancel and one by a fill, and let session 2 take both.
    const std::uint64_t by_cancel = rest(1, Side::Buy, 1000, 5);
    submit(cancel_order(1, by_cancel));
    const std::uint64_t reused = rest(2, Side::Buy, 1000, 5);
    ASSERT_EQ(reused & 0xFFFFFF, by_cancel & 0xFFFFFF) << "the test needs the slot to be reused";

    const std::uint64_t by_fill = rest(1, Side::Sell, 1010, 2);
    submit(new_order(3, 3, Side::Buy, 1010, 2, 1, TimeInForce::ImmediateOrCancel));
    const std::uint64_t reused_too = rest(2, Side::Sell, 1010, 2);
    ASSERT_EQ(reused_too & 0xFFFFFF, by_fill & 0xFFFFFF);
    const std::uint64_t kept = rest(1, Side::Buy, 990, 1);

    submit(test::session_closed(1));
    ASSERT_EQ(reports_.size(), 1U) << "session 1 owned one order and lost " << reports_.size();
    EXPECT_EQ(as<wire::Canceled>(reports_[0]).order_id, kept);
    EXPECT_EQ(shard_->store().in_use(), 2U);

    submit(test::session_closed(2));
    ASSERT_EQ(reports_.size(), 2U);
    EXPECT_EQ(as<wire::Canceled>(reports_[0]).order_id, reused_too);
    EXPECT_EQ(as<wire::Canceled>(reports_[1]).order_id, reused);
    EXPECT_EQ(shard_->store().in_use(), 0U);
}

TEST_F(ShardTest, AnOrderFilledByItsOwnSessionIsNotCancelledLater) {
    const std::uint64_t maker = rest(1, Side::Sell, 1000, 5);
    // The same session takes its own order and rests the remainder.
    submit(new_order(1, 3, Side::Buy, 1000, 8, 1));
    ASSERT_EQ(shard_->stats().trades, 1U);
    const std::uint64_t remainder = as<wire::OrderAccepted>(reports_.at(0)).order_id;
    static_cast<void>(maker);

    submit(test::session_closed(1));
    ASSERT_EQ(reports_.size(), 1U);
    EXPECT_EQ(as<wire::Canceled>(reports_[0]).order_id, remainder);
    EXPECT_EQ(as<wire::Canceled>(reports_[0]).qty, 3U);
    EXPECT_EQ(shard_->store().in_use(), 0U);
}

TEST_F(ShardTest, ClosingASessionWithMoreOrdersThanTheStageLosesNothing) {
    const std::size_t orders = (2 * Shard::kStageCapacity) + 37;
    std::vector<std::uint64_t> ids;
    for (std::size_t i = 0; i < orders; ++i) {
        ids.push_back(rest(1, Side::Buy, 950 + static_cast<std::int32_t>(i % 40), 1));
    }
    const std::uint64_t bystander = rest(2, Side::Buy, 960, 9);

    submit(test::session_closed(1));
    ASSERT_EQ(reports_.size(), orders);
    ASSERT_EQ(market_.size(), orders);
    for (std::size_t i = 0; i < orders; ++i) {
        ASSERT_EQ(as<wire::Canceled>(reports_[i]).order_id, ids[orders - 1 - i]) << i;
        ASSERT_EQ(as<wire::MdDeleted>(market_[i]).order_id, ids[orders - 1 - i]) << i;
    }
    EXPECT_EQ(shard_->store().in_use(), 1U);
    submit(cancel_order(2, bystander));
    EXPECT_EQ(as<wire::Canceled>(reports_.at(0)).qty, 9U);
}

TEST_F(ShardTest, ACloseLargerThanTheRingsResumesAndNothingOvertakesIt) {
    // Rings that hold one stage and no more, and nobody reading them while
    // the shard works. The close cannot finish in one go, and must not wait.
    ShardConfig config = small_shard();
    config.report_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    config.market_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    start(config);
    const std::size_t orders = (5 * Shard::kStageCapacity) + 11;
    std::vector<std::uint64_t> ids;
    for (std::size_t i = 0; i < orders; ++i) {
        ids.push_back(rest(1, Side::Buy, 950 + static_cast<std::int32_t>(i % 40), 1));
    }
    reports_.clear();
    market_.clear();

    // The close, and right behind it an order from the session's next
    // connection, which the close must not touch.
    ASSERT_TRUE(shard_->commands().try_push(test::session_closed(1)));
    ASSERT_TRUE(shard_->commands().try_push(new_order(1, 3, Side::Buy, 940, 7, 5)));
    std::size_t polls = 0;
    while (shard_->stats().accepted != orders + 1) {
        static_cast<void>(shard_->poll());
        collect();
        ++polls;
        ASSERT_LT(polls, 100U) << "the close made no progress";
    }
    EXPECT_GT(polls, 3U) << "the test meant the close to be interrupted";
    EXPECT_GT(shard_->stats().stalls, 0U);

    ASSERT_EQ(reports_.size(), orders + 1);
    ASSERT_EQ(market_.size(), orders + 1);
    for (std::size_t i = 0; i < orders; ++i) {
        ASSERT_EQ(as<wire::Canceled>(reports_[i]).order_id, ids[orders - 1 - i]) << i;
        ASSERT_EQ(as<wire::MdDeleted>(market_[i]).order_id, ids[orders - 1 - i]) << i;
    }
    // Every cancel carries the time of the one command that caused them.
    EXPECT_EQ(as<wire::Canceled>(reports_[0]).timestamp,
              as<wire::Canceled>(reports_[orders - 1]).timestamp);
    EXPECT_EQ(as<wire::OrderAccepted>(reports_[orders]).client_order_id, 5U)
        << "the next command was taken before the close was finished";
    EXPECT_EQ(shard_->store().in_use(), 1U);
    EXPECT_EQ(shard_->stats().disconnect_cancels, orders);
    EXPECT_EQ(shard_->stats().commands, orders + 2);
}

// What a replaying shard hands to whoever asked for its reports.
struct Kept {
    std::vector<Report> reports;
    std::vector<std::uint64_t> times;

    static void take(void* self, const Report& report, std::uint64_t timestamp_ns) noexcept {
        auto* const kept = static_cast<Kept*>(self);
        kept->reports.push_back(report);
        kept->times.push_back(timestamp_ns);
    }
};

TEST_F(ShardTest, AReplayHandsWhoeverAsksTheReportsOfTheFirstRun) {
    start(journaling_shard());
    std::vector<Report> original;
    std::vector<std::uint64_t> command_of;  // which command each report came from
    std::vector<std::uint64_t> resting;
    const auto run = [&](const Command& command) {
        submit(command);
        original.insert(original.end(), reports_.begin(), reports_.end());
        command_of.insert(command_of.end(), reports_.size(), shard_->sequence());
    };
    for (std::uint32_t round = 0; round < 120; ++round) {
        const auto price = static_cast<std::int32_t>(1000 + (round % 7));
        run(new_order(1, 3, Side::Sell, price, 3 + (round % 4), next_client_id_++));
        resting.push_back(as<wire::OrderAccepted>(reports_.at(0)).order_id);
        if (round % 3 == 0) {
            run(new_order(2, 3, Side::Buy, 1003, 5, next_client_id_++, TimeInForce::ImmediateOrCancel));
        }
        if (round % 5 == 0) {
            run(cancel_order(1, resting[round / 2]));
        }
        if (round % 11 == 0) {
            run(new_order(3, 3, Side::Buy, 5000, 1, next_client_id_++));
        }
    }
    run(test::session_closed(1));
    const std::vector<JournalEntry> entries = drain_journal(*shard_);
    ASSERT_GT(original.size(), 300U);
    ASSERT_GT(shard_->stats().disconnect_cancels, 10U);

    auto rebuilt = std::make_unique<Shard>();
    ASSERT_EQ(rebuilt->init(journaling_shard()), Status::Ok);
    Kept kept;
    rebuilt->replay_reports_to(&Kept::take, &kept);
    for (const JournalEntry& entry : entries) {
        ASSERT_TRUE(rebuilt->try_replay(entry.command, entry.timestamp_ns));
        rebuilt->market().drain(1U << 20, [](const MarketEvent&) noexcept {});
    }

    ASSERT_EQ(kept.reports.size(), original.size());
    for (std::size_t i = 0; i < original.size(); ++i) {
        ASSERT_EQ(kept.reports[i].session, original[i].session) << "report " << i;
        ASSERT_EQ(kept.reports[i].length, original[i].length) << "report " << i;
        ASSERT_EQ(std::memcmp(kept.reports[i].bytes.data(), original[i].bytes.data(),
                              original[i].length),
                  0)
            << "report " << i << " is not what the session was told the first time";
        ASSERT_EQ(kept.times[i], entries[command_of[i] - 1].timestamp_ns)
            << "report " << i << " does not carry the time of its command";
    }
    Report unwanted;
    EXPECT_FALSE(rebuilt->reports().try_pop(unwanted)) << "a replayed report went on the ring too";

    // Once nobody is asking, nobody is told. And live reports never go
    // that way at all.
    rebuilt->replay_reports_to(nullptr, nullptr);
    const std::size_t before = kept.reports.size();
    ASSERT_TRUE(rebuilt->try_replay(new_order(4, 3, Side::Buy, 950, 1, 1), entries.back().timestamp_ns + 1));
    rebuilt->replay_reports_to(&Kept::take, &kept);
    ASSERT_TRUE(rebuilt->commands().try_push(new_order(4, 3, Side::Buy, 950, 1, 2)));
    ASSERT_EQ(rebuilt->poll(), 1U);
    EXPECT_EQ(kept.reports.size(), before);
    EXPECT_TRUE(rebuilt->reports().try_pop(unwanted)) << "the live report did not reach its ring";
}

TEST_F(ShardTest, AReplayedCloseLargerThanTheStageIsHandedOverWhole) {
    ShardConfig config = small_shard();
    config.market_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    start(config);
    Kept kept;
    shard_->replay_reports_to(&Kept::take, &kept);
    const std::size_t orders = (3 * Shard::kStageCapacity) + 5;
    std::uint64_t now = 1'000;
    const auto replay = [&](const Command& command) {
        std::size_t tries = 0;
        while (!shard_->try_replay(command, now)) {
            collect();
            ASSERT_LT(++tries, 100U);
        }
        ++now;
    };
    for (std::size_t i = 0; i < orders; ++i) {
        replay(new_order(1, 3, Side::Buy, 950, 1, i));
    }
    collect();
    ASSERT_EQ(kept.reports.size(), orders);
    const std::uint64_t closed_at = now;
    replay(test::session_closed(1));
    std::size_t tries = 0;
    while (!shard_->try_finish()) {
        collect();
        ASSERT_LT(++tries, 100U);
    }
    collect();
    EXPECT_GT(tries, 0U) << "the test meant the close to be interrupted";
    ASSERT_EQ(kept.reports.size(), 2 * orders);
    for (std::size_t i = orders; i < 2 * orders; ++i) {
        ASSERT_EQ(as<wire::Canceled>(kept.reports[i]).reason, wire::CancelReason::Disconnected) << i;
        ASSERT_EQ(kept.times[i], closed_at) << "cancel " << i << " lost the time of the close";
    }
    EXPECT_TRUE(reports_.empty());
}

TEST_F(ShardTest, AReplayedCloseLargerThanTheStageStillTellsNobody) {
    ShardConfig config = small_shard();
    config.market_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    start(config);
    const std::size_t orders = (3 * Shard::kStageCapacity) + 5;
    std::uint64_t now = 1'000;
    const auto replay = [&](const Command& command) {
        std::size_t tries = 0;
        while (!shard_->try_replay(command, now)) {
            collect();
            ASSERT_LT(++tries, 100U);
        }
        ++now;
    };
    for (std::size_t i = 0; i < orders; ++i) {
        replay(new_order(1, 3, Side::Buy, 950, 1, i));
    }
    collect();
    market_.clear();

    replay(test::session_closed(1));
    // try_replay() may return with the close part way through.
    std::size_t tries = 0;
    while (!shard_->try_finish()) {
        collect();
        ASSERT_LT(++tries, 100U);
    }
    collect();
    EXPECT_GT(tries, 0U) << "the test meant the close to be interrupted";
    EXPECT_TRUE(reports_.empty()) << "part of a replayed close was reported to a session";
    EXPECT_EQ(market_.size(), orders);
    EXPECT_EQ(shard_->store().in_use(), 0U);

    // What comes after the replay is live, and is reported as usual.
    submit(new_order(1, 3, Side::Buy, 950, 1, 9));
    EXPECT_EQ(reports_.size(), 1U);
}

TEST_F(ShardTest, ClosingAllSessionsEmptiesEveryBook) {
    // Session ids at both ends of the range, and the one in the middle that
    // a 15-bit counter would miss.
    const std::uint64_t low = rest(0, Side::Buy, 1000, 1);
    const std::uint64_t mid = rest(32'768, Side::Buy, 1001, 2);
    const std::uint64_t high = rest(65'535, Side::Sell, 30, 3, 700);
    const std::uint64_t one = rest(1, Side::Sell, 1010, 4);

    submit(make_all_sessions_closed());
    ASSERT_EQ(reports_.size(), 4U);
    ASSERT_EQ(market_.size(), 4U);
    // In order of session id, so that a replay does the same.
    const std::uint64_t expected[] = {low, one, mid, high};
    const std::uint16_t owners[] = {0, 1, 32'768, 65'535};
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(as<wire::Canceled>(reports_[i]).order_id, expected[i]);
        EXPECT_EQ(as<wire::Canceled>(reports_[i]).reason, wire::CancelReason::Disconnected);
        EXPECT_EQ(reports_[i].session, core::SessionId{owners[i]});
    }
    EXPECT_EQ(shard_->store().in_use(), 0U);
    EXPECT_EQ(shard_->stats().disconnect_cancels, 4U);

    // And the shard carries on as before.
    const std::uint64_t again = rest(1, Side::Buy, 1000, 5);
    submit(test::session_closed(1));
    EXPECT_EQ(as<wire::Canceled>(reports_.at(0)).order_id, again);
}

TEST_F(ShardTest, WithoutCancelOnDisconnectAClosedSessionKeepsItsOrders) {
    ShardConfig config = small_shard();
    config.cancel_on_disconnect = false;
    config.journal_ring_capacity = 64;
    start(config);
    EXPECT_FALSE(shard_->cancels_on_disconnect());
    const std::uint64_t id = rest(1, Side::Buy, 1000, 10);

    submit(test::session_closed(1));
    submit(make_all_sessions_closed());
    EXPECT_TRUE(reports_.empty());
    EXPECT_TRUE(market_.empty());
    EXPECT_EQ(shard_->store().in_use(), 1U);
    EXPECT_EQ(shard_->stats().session_closes, 2U);
    EXPECT_EQ(shard_->stats().disconnect_cancels, 0U);

    // They are commands like any other all the same: counted and journaled.
    EXPECT_EQ(shard_->sequence(), 3U);
    std::vector<JournalEntry> entries;
    shard_->journal().drain(64, [&](const JournalEntry& e) noexcept { entries.push_back(e); });
    ASSERT_EQ(entries.size(), 3U);
    EXPECT_EQ(entries[1].command.kind, CommandKind::SessionClosed);
    EXPECT_EQ(entries[1].command.session, core::SessionId{1});
    EXPECT_EQ(entries[2].command.kind, CommandKind::AllSessionsClosed);

    submit(cancel_order(1, id));
    EXPECT_EQ(as<wire::Canceled>(reports_.at(0)).qty, 10U);
}

TEST_F(ShardTest, AReplayedCloseCancelsTheSameOrdersAndTellsNobody) {
    ASSERT_TRUE(small_shard().cancel_on_disconnect);
    ASSERT_TRUE(shard_->cancels_on_disconnect());
    std::uint64_t now = 1'000;
    const auto replay = [&](const Command& command) {
        ASSERT_TRUE(shard_->try_replay(command, ++now));
        collect();
    };
    replay(new_order(1, 3, Side::Buy, 1000, 10, 1));
    replay(new_order(2, 3, Side::Buy, 999, 4, 2));
    replay(new_order(1, 700, Side::Sell, 10, 6, 3));
    market_.clear();
    reports_.clear();

    replay(test::session_closed(1));
    EXPECT_TRUE(reports_.empty()) << "a replay reports to nobody";
    ASSERT_EQ(market_.size(), 2U);
    EXPECT_EQ(as<wire::MdDeleted>(market_[0]).symbol_id, 700);
    EXPECT_EQ(as<wire::MdDeleted>(market_[0]).timestamp, now);
    EXPECT_EQ(as<wire::MdDeleted>(market_[1]).symbol_id, 3);
    EXPECT_EQ(shard_->store().in_use(), 1U);

    replay(make_all_sessions_closed());
    EXPECT_EQ(shard_->store().in_use(), 0U);
}

// ---- a shard that cannot hand over its output ----

// Send orders with nobody taking one kind of output until the shard stops
// taking commands. Returns how many it handled.
template <typename Drain>
std::size_t fill_until_stuck(Shard& shard, std::uint64_t& next_id, Drain&& drain) {
    std::size_t handled = 0;
    for (int i = 0; i < 100'000; ++i) {
        if (!shard.commands().try_push(new_order(1, 3, Side::Buy, 950, 1, next_id))) {
            break;  // the shard has stopped taking them, and its ring is full
        }
        ++next_id;
        handled += shard.poll();
        drain();
    }
    return handled;
}

TEST_F(ShardTest, AShardThatIsNotWaitingSaysSo) {
    EXPECT_EQ(shard_->stalled_since(), 0U);
    EXPECT_FALSE(shard_->gave_up());
    submit(new_order(1, 3, Side::Buy, 950, 1, 1));
    EXPECT_EQ(shard_->stalled_since(), 0U);
}

TEST_F(ShardTest, AShardThatCannotHandOverItsMarketDataSaysSoAndSinceWhen) {
    ShardConfig config = small_shard();
    config.market_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    config.command_ring_capacity = 16;
    start(config);
    const std::uint64_t before = sys::monotonic_now().raw();
    const std::size_t handled = fill_until_stuck(*shard_, next_client_id_, [this] {
        shard_->reports().drain(1U << 20, [](const Report&) noexcept {});
    });
    EXPECT_GT(handled, Shard::kStageCapacity / 2);
    EXPECT_LT(handled, 10'000U) << "it never stopped taking commands";

    const std::uint64_t since = shard_->stalled_since();
    ASSERT_NE(since, 0U);
    EXPECT_GE(since, before);
    EXPECT_LE(since, sys::monotonic_now().raw() | 1U);
    EXPECT_EQ(shard_->stalled_on(), Shard::Output::Market);
    // Waiting longer does not move the time it began.
    EXPECT_EQ(shard_->poll(), 0U);
    EXPECT_EQ(shard_->stalled_since(), since);

    // Once somebody takes what was waiting, it is over: at once, before
    // anything else has moved.
    collect();
    EXPECT_TRUE(shard_->try_finish());
    EXPECT_EQ(shard_->stalled_since(), 0U) << "market data went out, and that was not progress";
    EXPECT_GT(shard_->poll(), 0U);
    collect();
    static_cast<void>(shard_->poll());
    collect();
    static_cast<void>(shard_->poll());
    EXPECT_EQ(shard_->stalled_since(), 0U);
}

TEST_F(ShardTest, AShardThatCannotHandOverItsReportsSaysWhich) {
    ShardConfig config = small_shard();
    config.report_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    config.command_ring_capacity = 16;
    start(config);
    static_cast<void>(fill_until_stuck(*shard_, next_client_id_, [this] {
        shard_->market().drain(1U << 20, [](const MarketEvent&) noexcept {});
    }));
    ASSERT_NE(shard_->stalled_since(), 0U);
    EXPECT_EQ(shard_->stalled_on(), Shard::Output::Reports);
    collect();
    EXPECT_TRUE(shard_->try_finish());
    EXPECT_EQ(shard_->stalled_since(), 0U) << "reports went out, and that was not progress";
    for (int i = 0; i < 4; ++i) {
        collect();
        static_cast<void>(shard_->poll());
    }
    EXPECT_EQ(shard_->stalled_since(), 0U);
}

TEST_F(ShardTest, AShardThatCannotHandOverItsJournalSaysWhich) {
    ShardConfig config = small_shard();
    config.journal_ring_capacity = 16;
    config.command_ring_capacity = 16;
    start(config);
    static_cast<void>(fill_until_stuck(*shard_, next_client_id_, [this] { collect(); }));
    ASSERT_NE(shard_->stalled_since(), 0U);
    EXPECT_EQ(shard_->stalled_on(), Shard::Output::Journal);
    // The commands that queued up behind it fill the journal's ring again
    // as fast as it is emptied, so keep taking until they are all through.
    for (int i = 0; i < 10; ++i) {
        static_cast<void>(drain_journal(*shard_));
        static_cast<void>(shard_->poll());
        collect();
    }
    EXPECT_EQ(shard_->stalled_since(), 0U);
}

TEST_F(ShardTest, AConsumerThatIsOnlySlowIsNotOneThatHasStopped) {
    ShardConfig config = small_shard();
    config.market_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    config.command_ring_capacity = 16;
    start(config);
    static_cast<void>(fill_until_stuck(*shard_, next_client_id_, [this] {
        shard_->reports().drain(1U << 20, [](const Report&) noexcept {});
    }));
    const std::uint64_t first = shard_->stalled_since();
    ASSERT_NE(first, 0U);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));

    // The consumer takes one message. That is all the shard needs to hand
    // over nothing, but something moved, and the wait is counted from then.
    MarketEvent one;
    ASSERT_TRUE(shard_->market().try_pop(one));
    shard_->reports().drain(1U << 20, [](const Report&) noexcept {});
    static_cast<void>(shard_->poll());
    shard_->market().drain(1U << 20, [](const MarketEvent&) noexcept {});
    shard_->reports().drain(1U << 20, [](const Report&) noexcept {});
    static_cast<void>(fill_until_stuck(*shard_, next_client_id_, [this] {
        shard_->reports().drain(1U << 20, [](const Report&) noexcept {});
    }));
    const std::uint64_t second = shard_->stalled_since();
    ASSERT_NE(second, 0U);
    EXPECT_GT(second, first + 2'000'000) << "the wait was not counted afresh after progress";
}

// One order that sweeps more resting orders than the stage holds, with
// nobody taking the reports: the shard waits inside the command. Only
// being told to give up gets it out.
TEST_F(ShardTest, AShardStuckInsideACommandGivesUpWhenToldTo) {
    ShardConfig config = small_shard();
    config.report_ring_capacity = static_cast<std::uint32_t>(Shard::kStageCapacity);
    start(config);
    const auto resting = static_cast<std::uint32_t>(3 * Shard::kStageCapacity);
    for (std::uint32_t i = 0; i < resting; ++i) {
        submit(new_order(1, 3, Side::Sell, 1000, 1, next_client_id_++));
    }
    ASSERT_EQ(shard_->store().in_use(), resting);
    const std::uint64_t commands_before = shard_->stats().commands;

    std::atomic<bool> returned{false};
    std::thread watcher([this, &returned] {
        // What a venue's main thread does: see that it is stuck, and say so.
        for (int i = 0; i < 20'000 && shard_->stalled_since() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        EXPECT_NE(shard_->stalled_since(), 0U);
        EXPECT_EQ(shard_->stalled_on(), Shard::Output::Reports);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        EXPECT_FALSE(returned.load()) << "it got out by itself: the test shows nothing";
        shard_->abandon();
    });
    ASSERT_TRUE(shard_->commands().try_push(new_order(2, 3, Side::Buy, 1000, resting, 1)));
    static_cast<void>(shard_->poll());
    returned.store(true);
    watcher.join();

    EXPECT_TRUE(shard_->gave_up());
    EXPECT_EQ(shard_->stats().commands, commands_before + 1);
    // And it takes nothing more, whatever room appears.
    collect();
    ASSERT_TRUE(shard_->commands().try_push(new_order(3, 3, Side::Buy, 950, 1, 1)));
    EXPECT_EQ(shard_->poll(), 0U);
    EXPECT_EQ(shard_->stats().commands, commands_before + 1);
}

TEST_F(ShardTest, AShardToldToGiveUpWhileNotStuckCarriesOn) {
    // abandon() is for a shard that is waiting. One that is not never
    // looks, so a venue that stops for another shard's sake loses nothing
    // here that its stop flag would not also lose.
    shard_->abandon();
    submit(new_order(1, 3, Side::Buy, 950, 1, 1));
    EXPECT_EQ(reports_.size(), 1U);
    EXPECT_FALSE(shard_->gave_up());
}

// ---- a shard that is told to stop (F-48) ----

// What planckd's thread does with a shard once it is told to stop: poll
// until a pass handles nothing. A pass handles nothing when a ring is
// full, so the last command can be left with output staged.
void drain_as_planckd_does(Shard& shard) {
    for (int pass = 0; pass < 100'000 && shard.poll() != 0; ++pass) {
    }
}

TEST_F(ShardTest, AShardThatStopsFinishesItsLastCommandFirst) {
    ShardConfig config = small_shard();
    config.journal_ring_capacity = 16;
    config.command_ring_capacity = 16;
    start(config);
    static_cast<void>(fill_until_stuck(*shard_, next_client_id_, [this] { collect(); }));
    drain_as_planckd_does(*shard_);
    collect();
    ASSERT_EQ(shard_->stalled_on(), Shard::Output::Journal);
    const std::uint64_t handled = shard_->sequence();
    const std::size_t queued = shard_->commands().size_approx();
    ASSERT_GT(queued, 0U);

    // The recorder outlives the shard, and gets to its ring late.
    std::vector<JournalEntry> entries;
    std::atomic<bool> stop{false};
    std::thread recorder([this, &entries, &stop] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        while (!stop.load()) {
            shard_->journal().drain(64, [&entries](const JournalEntry& e) noexcept {
                entries.push_back(e);
            });
            std::this_thread::yield();
        }
        shard_->journal().drain(64, [&entries](const JournalEntry& e) noexcept {
            entries.push_back(e);
        });
    });
    const bool finished = shard_->wind_down(core::Nanos{30'000'000'000});
    stop.store(true);
    recorder.join();

    EXPECT_TRUE(finished);
    EXPECT_EQ(shard_->stalled_since(), 0U);
    ASSERT_EQ(entries.size(), handled) << "a command the shard handled is not in the journal";
    EXPECT_EQ(entries.back().sequence, handled);
    // It finishes what it began and begins nothing.
    EXPECT_EQ(shard_->sequence(), handled);
    EXPECT_EQ(shard_->commands().size_approx(), queued);
}

TEST_F(ShardTest, AShardThatStopsDoesNotWaitForEver) {
    ShardConfig config = small_shard();
    config.journal_ring_capacity = 16;
    config.command_ring_capacity = 16;
    start(config);
    static_cast<void>(fill_until_stuck(*shard_, next_client_id_, [this] { collect(); }));
    drain_as_planckd_does(*shard_);
    const std::uint64_t handled = shard_->sequence();

    // Nobody takes the journal. The wait runs out, and says what is left.
    const std::uint64_t before = sys::monotonic_now().raw();
    EXPECT_FALSE(shard_->wind_down(core::Nanos{2'000'000}));
    EXPECT_GE(sys::monotonic_now().raw() - before, 2'000'000U);
    EXPECT_EQ(shard_->stalled_on(), Shard::Output::Journal);
    EXPECT_FALSE(shard_->gave_up());
    EXPECT_EQ(drain_journal(*shard_).size(), handled - 1);

    // Running out of time drops nothing: with room, it still finishes.
    EXPECT_TRUE(shard_->wind_down(core::Nanos{0}));
    const std::vector<JournalEntry> last = drain_journal(*shard_);
    ASSERT_EQ(last.size(), 1U);
    EXPECT_EQ(last[0].sequence, handled);
}

TEST_F(ShardTest, AShardToldToGiveUpDoesNotWaitToStop) {
    ShardConfig config = small_shard();
    config.journal_ring_capacity = 16;
    config.command_ring_capacity = 16;
    start(config);
    static_cast<void>(fill_until_stuck(*shard_, next_client_id_, [this] { collect(); }));
    drain_as_planckd_does(*shard_);

    shard_->abandon();
    const std::uint64_t before = sys::monotonic_now().raw();
    EXPECT_FALSE(shard_->wind_down(core::Nanos{60'000'000'000}));
    EXPECT_LT(sys::monotonic_now().raw() - before, 5'000'000'000U);
    EXPECT_TRUE(shard_->gave_up());
    // And it stays given up.
    static_cast<void>(drain_journal(*shard_));
    EXPECT_FALSE(shard_->wind_down(core::Nanos{0}));
}

TEST_F(ShardTest, AShardWithNothingStagedStopsAtOnce) {
    submit(new_order(1, 3, Side::Buy, 950, 1, 1));
    EXPECT_TRUE(shard_->wind_down(core::Nanos{0}));
    EXPECT_EQ(shard_->stalled_since(), 0U);
}

}  // namespace
}  // namespace planck::engine
