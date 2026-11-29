#include <gtest/gtest.h>

#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "planck/engine/shard.hpp"
#include "planck/journal/recorder.hpp"
#include "planck/journal/replay.hpp"
#include "support/feed_auditor.hpp"
#include "support/fixtures.hpp"
#include "support/shard_harness.hpp"
#include "support/temp_dir.hpp"

namespace planck::journal {
namespace {

using core::Status;

engine::ShardConfig journaling_shard(std::uint32_t orders = 3000) {
    engine::ShardConfig config = test::small_shard(orders, 1U << 12);
    config.journal_ring_capacity = 1U << 12;
    return config;
}

bool same_bytes(const engine::MarketEvent& a, const engine::MarketEvent& b) {
    return a.length == b.length && std::memcmp(a.bytes.data(), b.bytes.data(), a.length) == 0;
}

// One life of the venue's matching side, on the test's own thread: a shard,
// the recorder writing its journal, and everything the shard published.
struct Session {
    std::unique_ptr<engine::Shard> shard = std::make_unique<engine::Shard>();
    std::unique_ptr<Recorder> recorder = std::make_unique<Recorder>();
    std::array<engine::Shard*, 1> shards{};
    std::array<std::uint64_t, 1> fingerprints{};
    std::vector<engine::MarketEvent> market;
    test::FeedAuditor auditor;
    ReplayResult replayed;
    // The auditor also checks what sessions are told against what they
    // asked for. That only works in a first life: after a restart, fills
    // arrive for orders that were sent before the auditor existed.
    bool audit_reports = true;
    // What replay showed of the commands: how many, and by session id the
    // highest client order id among them.
    std::uint64_t commands_shown = 0;
    std::vector<std::uint64_t> order_ids = std::vector<std::uint64_t>(65'536);
    // Where the recorder reads the time. Null: the real clock.
    std::uint64_t (*clock)() noexcept = nullptr;

    // Start a shard and bring it up to date from whatever journal is there.
    Status start(const std::string& directory, const engine::ShardConfig& config,
                 core::Nanos sync_interval = core::Nanos{10'000'000}) {
        if (const Status status = shard->init(config); status != Status::Ok) {
            return status;
        }
        Path path;
        if (const Status status = shard_path(directory, shard->id(), path); status != Status::Ok) {
            return status;
        }
        fingerprints[0] = fingerprint(config);
        const Status status = replay(path.c_str(), *shard, fingerprints[0], replayed,
                                     [this]() noexcept { collect(); },
                                     [this](const engine::Command& command) noexcept {
                                         ++commands_shown;
                                         note_order_id(command, order_ids);
                                     });
        if (status != Status::Ok) {
            return status;
        }
        audit_reports = (replayed.records == 0);
        collect();
        shards[0] = shard.get();
        RecorderConfig recorder_config;
        recorder_config.shards = shards;
        recorder_config.fingerprints = fingerprints;
        recorder_config.directory = directory;
        recorder_config.sync_interval = sync_interval;
        recorder_config.clock = clock;
        return recorder->init(recorder_config);
    }

    void collect() noexcept {
        shard->market().drain(1U << 20, [this](const engine::MarketEvent& e) noexcept {
            market.push_back(e);
            auditor.on_market(e);
        });
        shard->reports().drain(1U << 20, [this](const engine::Report& r) noexcept {
            if (audit_reports) {
                auditor.on_report(r);
            }
        });
    }

    void pump() {
        static_cast<void>(shard->poll());
        collect();
        static_cast<void>(recorder->poll());
    }

    // Drive random order flow through the shard.
    void trade(test::RandomFlow& flow, std::size_t commands) {
        for (std::size_t sent = 0; sent < commands && !::testing::Test::HasFailure(); ++sent) {
            const engine::Command command = flow.next(auditor);
            while (!shard->commands().try_push(command)) {
                pump();
            }
            if (sent % 7 == 0) {
                pump();
            }
        }
        while (shard->poll() != 0) {
            collect();
        }
        collect();
    }

    // A clean shutdown: everything on disk.
    void stop() {
        pump();
        recorder->finish();
    }
};

class JournalReplay : public ::testing::TestWithParam<std::uint64_t> {
protected:
    void SetUp() override { ASSERT_TRUE(dir_.ok()); }
    test::TempDir dir_;
};

TEST_P(JournalReplay, RestartRebuildsBooksAndStreamExactly) {
    const engine::ShardConfig config = journaling_shard();
    test::RandomFlow flow(GetParam());
    const std::size_t commands = test::scaled(6000);

    Session first;
    ASSERT_EQ(first.start(dir_.path(), config), Status::Ok);
    EXPECT_EQ(first.replayed.records, 0U) << "nothing to replay on a first run";
    first.trade(flow, commands);
    first.stop();
    ASSERT_FALSE(first.recorder->failed());
    ASSERT_EQ(first.recorder->stats().records, first.shard->sequence());
    ASSERT_GT(first.shard->stats().trades, 0U);

    // The process "dies" and a new one starts from the same directory.
    Session second;
    ASSERT_EQ(second.start(dir_.path(), config), Status::Ok);
    EXPECT_EQ(second.replayed.records, first.shard->sequence());
    EXPECT_FALSE(second.replayed.torn_tail);
    EXPECT_EQ(second.shard->sequence(), first.shard->sequence());
    EXPECT_EQ(second.shard->store().in_use(), first.shard->store().in_use());
    EXPECT_EQ(second.shard->stats().trades, first.shard->stats().trades);
    EXPECT_EQ(second.shard->stats().rejected, first.shard->stats().rejected);

    // The replayed market data is the first run's, byte for byte. A feed
    // subscriber cannot tell that there was a restart.
    ASSERT_EQ(second.market.size(), first.market.size());
    for (std::size_t i = 0; i < first.market.size(); ++i) {
        ASSERT_TRUE(same_bytes(second.market[i], first.market[i])) << "market message " << i;
    }
    // And the books rebuilt from that stream are the books the shard holds.
    second.auditor.expect_matches(*second.shard, test::kSymbols);

    // Life goes on after the restart, and a second restart rebuilds that too.
    test::RandomFlow more(GetParam() + 1000);
    second.trade(more, commands / 2);
    second.stop();
    ASSERT_FALSE(second.recorder->failed());

    Session third;
    ASSERT_EQ(third.start(dir_.path(), config), Status::Ok);
    EXPECT_EQ(third.replayed.records, second.shard->sequence());
    ASSERT_EQ(third.market.size(), second.market.size());
    for (std::size_t i = 0; i < second.market.size(); ++i) {
        ASSERT_TRUE(same_bytes(third.market[i], second.market[i])) << "market message " << i;
    }
    third.auditor.expect_matches(*third.shard, test::kSymbols);
    RecordProperty("commands", static_cast<int>(third.replayed.records));
    RecordProperty("journal_bytes", static_cast<int>(third.recorder->stats().bytes));
}

INSTANTIATE_TEST_SUITE_P(Seeds, JournalReplay, ::testing::Values(11, 12, 13));

class JournalRecovery : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(dir_.ok());
        ASSERT_EQ(shard_path(dir_.path(), core::ShardId{2}, path_), Status::Ok);
    }

    // A first run that leaves `commands` commands in the journal.
    void first_run(std::size_t commands) {
        Session run;
        ASSERT_EQ(run.start(dir_.path(), journaling_shard()), Status::Ok);
        test::RandomFlow flow(5);
        run.trade(flow, commands);
        run.stop();
        sequence_ = run.shard->sequence();
        resting_ = run.shard->store().in_use();
    }

    test::TempDir dir_;
    Path path_;
    std::uint64_t sequence_ = 0;
    std::uint64_t resting_ = 0;
};

TEST_F(JournalRecovery, TornTailIsDroppedAndTheRestIsKept) {
    first_run(500);
    const auto full = std::filesystem::file_size(path_.c_str());
    std::filesystem::resize_file(path_.c_str(), full - 20);  // the last record is torn

    Session run;
    ASSERT_EQ(run.start(dir_.path(), journaling_shard()), Status::Ok);
    EXPECT_TRUE(run.replayed.torn_tail);
    EXPECT_EQ(run.replayed.records, sequence_ - 1) << "everything but the torn record";
    EXPECT_EQ(run.replayed.ignored_bytes, sizeof(Record) - 20);
    EXPECT_EQ(run.recorder->stats().truncated_bytes, sizeof(Record) - 20);
    EXPECT_EQ(std::filesystem::file_size(path_.c_str()), full - sizeof(Record));

    // The journal is whole again and takes new records.
    test::RandomFlow flow(6);
    run.trade(flow, 50);
    run.stop();
    Session again;
    ASSERT_EQ(again.start(dir_.path(), journaling_shard()), Status::Ok);
    EXPECT_FALSE(again.replayed.torn_tail);
    EXPECT_EQ(again.replayed.records, run.shard->sequence());
}

TEST_F(JournalRecovery, AJournalThatEndsInALargeCloseIsReplayedToTheEnd) {
    // A market ring that holds one stage, so that cancelling this many
    // orders has to be done a piece at a time, with the ring emptied in
    // between. The close is the last thing in the journal: nothing comes
    // after it to push it through.
    engine::ShardConfig config = journaling_shard();
    config.market_ring_capacity = static_cast<std::uint32_t>(engine::Shard::kStageCapacity);
    const std::size_t orders = (5 * engine::Shard::kStageCapacity) + 9;
    {
        Session run;
        ASSERT_EQ(run.start(dir_.path(), config), Status::Ok);
        const auto send = [&run](const engine::Command& command) {
            while (!run.shard->commands().try_push(command)) {
                run.pump();
            }
        };
        for (std::size_t i = 0; i < orders; ++i) {
            run.auditor.expect_reply(i, 1, 1);
            send(test::new_order(1, 3, core::Side::Buy, 950, 1, i));
        }
        run.auditor.expect_close(1);
        send(test::session_closed(1));
        for (int i = 0; i < 1000 && run.shard->stats().disconnect_cancels != orders; ++i) {
            run.pump();
        }
        ASSERT_EQ(run.shard->stats().disconnect_cancels, orders);
        run.stop();
        ASSERT_EQ(run.shard->sequence(), orders + 1);
    }

    Session again;
    ASSERT_EQ(again.start(dir_.path(), config), Status::Ok);
    EXPECT_EQ(again.replayed.records, orders + 1);
    EXPECT_EQ(again.shard->store().in_use(), 0U) << "replay returned with the close unfinished";
    EXPECT_EQ(again.shard->stats().disconnect_cancels, orders);
    EXPECT_EQ(again.market.size(), 2 * orders) << "an add and a delete for every order";
    again.auditor.expect_matches(*again.shard, test::kSymbols);
}

TEST_F(JournalRecovery, DamageInTheMiddleStopsTheStart) {
    first_run(500);
    {
        // Flip every bit of one byte of record 101. Writing a fixed value
        // would do nothing on the rare run where the byte already held it.
        const auto where =
            static_cast<std::streamoff>(sizeof(FileHeader) + (100 * sizeof(Record)) + 9);
        std::fstream file(path_.c_str(), std::ios::in | std::ios::out | std::ios::binary);
        file.seekg(where);
        const int original = file.get();
        ASSERT_NE(original, std::char_traits<char>::eof());
        file.seekp(where);
        file.put(static_cast<char>(original ^ 0xFF));
        ASSERT_TRUE(file.good());
    }
    Session run;
    EXPECT_EQ(run.start(dir_.path(), journaling_shard()), Status::Protocol)
        << "started with a third of the history silently missing";
}

TEST_F(JournalRecovery, AJournalFromAnotherConfigurationIsRefused) {
    first_run(100);
    Session bigger;
    EXPECT_EQ(bigger.start(dir_.path(), journaling_shard(6000)), Status::InvalidArgument)
        << "a different order capacity would hand out different order ids";
}

TEST_F(JournalRecovery, RecorderRefusesAShardThatWasNotReplayed) {
    first_run(100);
    auto shard = std::make_unique<engine::Shard>();
    const engine::ShardConfig config = journaling_shard();
    ASSERT_EQ(shard->init(config), Status::Ok);  // fresh, and never brought up to date
    engine::Shard* const shards[] = {shard.get()};
    const std::uint64_t fingerprints[] = {fingerprint(config)};
    RecorderConfig recorder_config;
    recorder_config.shards = shards;
    recorder_config.fingerprints = fingerprints;
    recorder_config.directory = dir_.path();
    auto recorder = std::make_unique<Recorder>();
    EXPECT_EQ(recorder->init(recorder_config), Status::Protocol);
}

TEST_F(JournalRecovery, ReplayRefusesAShardThatHasAlreadyTraded) {
    first_run(100);
    auto shard = std::make_unique<engine::Shard>();
    const engine::ShardConfig config = journaling_shard();
    ASSERT_EQ(shard->init(config), Status::Ok);
    ASSERT_TRUE(shard->commands().try_push(test::new_order(1, 3, core::Side::Buy, 950, 1, 1)));
    ASSERT_EQ(shard->poll(), 1U);
    ReplayResult result;
    EXPECT_EQ(replay(path_.c_str(), *shard, fingerprint(config), result, []() noexcept {}),
              Status::InvalidArgument);
}

TEST_F(JournalRecovery, ReportsTheHighestSessionSeen) {
    Session run;
    ASSERT_EQ(run.start(dir_.path(), journaling_shard()), Status::Ok);
    run.audit_reports = false;  // these orders are pushed by hand, not through the flow
    for (const std::uint16_t session : {std::uint16_t{4}, std::uint16_t{311}, std::uint16_t{17}}) {
        ASSERT_TRUE(run.shard->commands().try_push(
            test::new_order(session, 3, core::Side::Buy, 950, 1, session)));
    }
    run.stop();
    Session again;
    ASSERT_EQ(again.start(dir_.path(), journaling_shard()), Status::Ok);
    EXPECT_EQ(again.replayed.records, 3U);
    EXPECT_EQ(again.replayed.max_session, 311);
}

TEST_F(JournalRecovery, ReplayShowsTheHighestOrderIdOfEachSession) {
    Session run;
    ASSERT_EQ(run.start(dir_.path(), journaling_shard()), Status::Ok);
    run.audit_reports = false;  // these orders are pushed by hand, not through the flow
    EXPECT_EQ(run.commands_shown, 0U);
    const auto push = [&run](const engine::Command& command) {
        ASSERT_TRUE(run.shard->commands().try_push(command));
    };
    push(test::new_order(4, 3, core::Side::Buy, 950, 1, 9));
    push(test::new_order(4, 3, core::Side::Buy, 950, 1, 3));  // lower, and later
    push(test::new_order(311, 3, core::Side::Buy, 950, 1, 12));
    push(test::new_order(65'535, 3, core::Side::Buy, 950, 1, 2));
    // A cancel's id is an order id of the venue's, and no client order id.
    wire::CancelOrder cancel{};
    cancel.order_id = ~std::uint64_t{0};
    push(engine::make_command(cancel, core::SessionId{17}, 0));
    push(test::session_closed(4));
    run.stop();

    Session again;
    ASSERT_EQ(again.start(dir_.path(), journaling_shard()), Status::Ok);
    EXPECT_EQ(again.replayed.records, 6U);
    EXPECT_EQ(again.shard->durable(), 6U) << "what a shard was rebuilt from is on disk";
    EXPECT_EQ(again.commands_shown, 6U);
    EXPECT_EQ(again.order_ids[4], 9U);
    EXPECT_EQ(again.order_ids[311], 12U);
    EXPECT_EQ(again.order_ids[65'535], 2U);
    EXPECT_EQ(again.order_ids[17], 0U) << "a cancel was taken for an order";
    EXPECT_EQ(std::count(again.order_ids.begin(), again.order_ids.end(), 0U), 65'533);

    // A table that does not reach a session is left alone, not overrun:
    // here the table is the first eight of nine.
    std::array<std::uint64_t, 9> room{};
    const std::span<std::uint64_t> small = std::span{room}.first(8);
    note_order_id(test::new_order(8, 3, core::Side::Buy, 950, 1, 5), small);
    note_order_id(test::new_order(7, 3, core::Side::Buy, 950, 1, 5), small);
    EXPECT_EQ(room[7], 5U);
    EXPECT_EQ(room[8], 0U) << "written past the end of the table";
}

// A clock the tests set. Every reading also moves it on by g_step_ns, which
// is how a test makes a sync "take" time: the recorder reads the clock
// before and after.
std::uint64_t g_now_ns = 0;
std::uint64_t g_step_ns = 0;
// If set, each reading also notes whether this recorder says it is in the
// middle of a sync.
const Recorder* g_watched = nullptr;
std::vector<std::uint64_t> g_syncing_seen;
std::uint64_t test_clock() noexcept {
    const std::uint64_t now = g_now_ns;
    if (g_watched != nullptr) {
        g_syncing_seen.push_back(g_watched->syncing_since());
    }
    g_now_ns += g_step_ns;
    return now;
}

constexpr std::uint64_t kMilli = 1'000'000;
// A histogram keeps a value to within one bucket, about 3 percent.
::testing::AssertionResult about(std::uint64_t actual, std::uint64_t expected) {
    const std::uint64_t slack = expected / 30;
    if (actual + slack >= expected && actual <= expected + slack) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << actual << " is not about " << expected;
}

class JournalTimes : public JournalRecovery {
protected:
    void SetUp() override {
        JournalRecovery::SetUp();
        g_now_ns = 1000 * kMilli;
        g_step_ns = 0;
        run_.clock = test_clock;
    }

    // One command through the shard and into the journal ring.
    void command() {
        ASSERT_TRUE(run_.shard->commands().try_push(
            test::new_order(1, 3, core::Side::Buy, 950, 1, ++orders_)));
        ASSERT_EQ(run_.shard->poll(), 1U);
        run_.audit_reports = false;  // pushed by hand, not through the flow
        run_.collect();
    }

    Session run_;
    std::uint64_t orders_ = 0;
};

TEST_F(JournalTimes, ARecordWaitsFromWhenItWasTakenToTheSyncThatCoversIt) {
    ASSERT_EQ(run_.start(dir_.path(), journaling_shard(), core::Nanos{10 * kMilli}), Status::Ok);
    const Recorder& recorder = *run_.recorder;
    for (int i = 0; i < 3; ++i) {
        command();
    }
    ASSERT_EQ(run_.recorder->poll(), 3U);
    EXPECT_TRUE(recorder.durable_times().empty()) << "counted as safe before any sync";

    g_now_ns += 4 * kMilli;
    command();
    command();
    ASSERT_EQ(run_.recorder->poll(), 2U);
    EXPECT_EQ(recorder.stats().syncs, 0U);

    // The interval is up. Three records have waited 10 ms and two 6 ms.
    g_now_ns += 6 * kMilli;
    ASSERT_EQ(run_.recorder->poll(), 0U);
    ASSERT_EQ(recorder.stats().syncs, 1U);
    EXPECT_EQ(recorder.durable_times().count(), 5U) << "one sample for every record";
    EXPECT_EQ(recorder.durable_times().max(), 10 * kMilli);
    EXPECT_EQ(recorder.durable_times().min(), 6 * kMilli);
    EXPECT_TRUE(about(recorder.durable_times().percentile(0.5), 10 * kMilli));
    EXPECT_TRUE(about(recorder.durable_times().percentile(0.2), 6 * kMilli));
    EXPECT_EQ(recorder.sync_times().count(), 1U);

    // Nothing waits twice: the next sync covers only what came after.
    command();
    ASSERT_EQ(run_.recorder->poll(), 1U);
    g_now_ns += 10 * kMilli;
    ASSERT_EQ(run_.recorder->poll(), 0U);
    EXPECT_EQ(recorder.durable_times().count(), 6U);
    EXPECT_EQ(recorder.durable_times().max(), 10 * kMilli);
}

TEST_F(JournalTimes, NothingIsDurableUntilItsSyncHasFinished) {
    ASSERT_EQ(run_.start(dir_.path(), journaling_shard(), core::Nanos{10 * kMilli}), Status::Ok);
    engine::Shard& shard = *run_.shard;
    EXPECT_EQ(shard.durable(), 0U);
    EXPECT_FALSE(shard.journal_failed());
    command();
    command();
    ASSERT_EQ(run_.recorder->poll(), 2U);
    EXPECT_EQ(shard.durable(), 0U) << "written is not synced";

    command();
    g_now_ns += 10 * kMilli;
    ASSERT_EQ(run_.recorder->poll(), 1U);
    EXPECT_EQ(run_.recorder->stats().syncs, 1U);
    EXPECT_EQ(shard.durable(), 3U);
    EXPECT_EQ(shard.sequence(), 3U);

    // A fourth is matched and written, and is not yet safe.
    command();
    ASSERT_EQ(run_.recorder->poll(), 1U);
    EXPECT_EQ(shard.durable(), 3U);
    run_.stop();  // a clean shutdown syncs
    EXPECT_EQ(shard.durable(), 4U);
}

TEST(CommitBoundary, EveryReportAndEventNamesTheCommandThatCausedIt) {
    const auto shard = std::make_unique<engine::Shard>();
    ASSERT_EQ(shard->init(test::small_shard()), Status::Ok);
    // Two orders that rest, then one that trades with the first.
    ASSERT_TRUE(shard->commands().try_push(test::new_order(1, 3, core::Side::Sell, 1000, 1, 1)));
    ASSERT_TRUE(shard->commands().try_push(test::new_order(1, 3, core::Side::Sell, 1001, 1, 2)));
    ASSERT_TRUE(shard->commands().try_push(test::new_order(2, 3, core::Side::Buy, 1000, 1, 1)));
    ASSERT_EQ(shard->poll(), 3U);

    std::vector<std::uint32_t> reports;
    engine::Report report;
    while (shard->reports().try_pop(report)) {
        reports.push_back(report.commit);
    }
    // Accepted, accepted, then the third command's accept and both fills.
    EXPECT_EQ(reports, (std::vector<std::uint32_t>{1, 2, 3, 3, 3}));

    std::vector<std::uint32_t> events;
    engine::MarketEvent event;
    while (shard->market().try_pop(event)) {
        events.push_back(event.commit);
    }
    EXPECT_EQ(events, (std::vector<std::uint32_t>{1, 2, 3}));
}

TEST(CommitBoundary, DurableByComparesAcrossTheWrapOfThirtyTwoBits) {
    using engine::durable_by;
    EXPECT_TRUE(durable_by(5, 5));
    EXPECT_TRUE(durable_by(5, 6));
    EXPECT_FALSE(durable_by(6, 5));
    EXPECT_FALSE(durable_by(1, 0)) << "nothing is durable before anything is";
    // Only the low half of a sequence travels. Command 2^32 + 3:
    const std::uint64_t wrap = std::uint64_t{1} << 32;
    EXPECT_FALSE(durable_by(3, wrap + 2));
    EXPECT_TRUE(durable_by(3, wrap + 3));
    EXPECT_TRUE(durable_by(0xFFFF'FFFF, wrap)) << "the command before the wrap is older";
    EXPECT_FALSE(durable_by(0, wrap - 1)) << "the command at the wrap is newer";
}

TEST_F(JournalTimes, AJournalThatCannotBeWrittenSaysSoToItsShard) {
    ASSERT_EQ(run_.start(dir_.path(), journaling_shard(), core::Nanos{0}), Status::Ok);
    engine::Shard& shard = *run_.shard;
    // A limit on the size of a file stands in for a full disk. With the
    // signal for it ignored, a write past the limit fails as a write to a
    // full disk does.
    struct rlimit before {};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &before), 0);
    const auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
    const struct rlimit small {8192, before.rlim_max};
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &small), 0);
    for (int i = 0; i < 2000 && !run_.recorder->failed(); ++i) {
        command();
        static_cast<void>(run_.recorder->poll());
    }
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &before), 0);
    static_cast<void>(std::signal(SIGXFSZ, old_handler));

    ASSERT_TRUE(run_.recorder->failed()) << "2000 commands fitted in 8 KiB";
    EXPECT_TRUE(shard.journal_failed());
    const std::uint64_t durable = shard.durable();
    EXPECT_GT(durable, 50U);
    EXPECT_LT(durable, shard.sequence()) << "a command that was never written counts as safe";
    // And it stays there, whatever the shard goes on to do.
    command();
    static_cast<void>(run_.recorder->poll());
    EXPECT_EQ(shard.durable(), durable);
    EXPECT_EQ(run_.recorder->poll(), 0U);
}

TEST_F(JournalTimes, TheTimeASyncTakesIsMeasuredAndIsPartOfTheWait) {
    // Synced after every write. Each reading of the clock moves it 1 ms: the
    // recorder reads it as a pass starts, once more to see whether a sync
    // is due, then before the sync and after.
    ASSERT_EQ(run_.start(dir_.path(), journaling_shard(), core::Nanos{0}), Status::Ok);
    const Recorder& recorder = *run_.recorder;
    g_step_ns = kMilli;
    command();
    ASSERT_EQ(run_.recorder->poll(), 1U);
    g_step_ns = 0;
    ASSERT_EQ(recorder.stats().syncs, 1U);
    EXPECT_EQ(recorder.sync_times().count(), 1U);
    EXPECT_EQ(recorder.sync_times().max(), kMilli);
    EXPECT_EQ(recorder.durable_times().count(), 1U);
    EXPECT_EQ(recorder.durable_times().max(), 3 * kMilli)
        << "the wait ends when the sync has finished, not when it starts";
}

TEST_F(JournalTimes, ARecorderInsideASyncSaysSoAndSinceWhen) {
    // A disk that does not answer leaves the recorder inside the call, where
    // it can report nothing. Somebody else has to be able to see it there.
    ASSERT_EQ(run_.start(dir_.path(), journaling_shard(), core::Nanos{0}), Status::Ok);
    const Recorder& recorder = *run_.recorder;
    EXPECT_EQ(recorder.syncing_since(), 0U);
    g_step_ns = kMilli;
    g_syncing_seen.clear();
    g_watched = &recorder;
    command();
    ASSERT_EQ(run_.recorder->poll(), 1U);
    g_watched = nullptr;
    g_step_ns = 0;
    ASSERT_EQ(recorder.stats().syncs, 1U);

    // The clock is read as the pass starts, to see whether a sync is due,
    // before the sync, and when it has come back. Only at the last of those
    // was the recorder inside it, and it had been since the one before.
    ASSERT_EQ(g_syncing_seen.size(), 4U);
    EXPECT_EQ(g_syncing_seen[0], 0U);
    EXPECT_EQ(g_syncing_seen[1], 0U);
    EXPECT_EQ(g_syncing_seen[2], 0U);
    EXPECT_EQ(g_syncing_seen[3], (g_now_ns - 2 * kMilli) | 1U);
    EXPECT_EQ(recorder.syncing_since(), 0U) << "the sync came back, and it still says it is in one";
}

TEST_F(JournalTimes, RecordsTakenCloseTogetherAreTimedFromTheEarliest) {
    // An hour between syncs: a 512th of that is seven seconds, and records
    // taken within it share one time. Never too low, at most that much too
    // high.
    ASSERT_EQ(run_.start(dir_.path(), journaling_shard(), core::Nanos{3'600'000 * kMilli}),
              Status::Ok);
    const Recorder& recorder = *run_.recorder;
    for (int i = 0; i < 3; ++i) {
        command();
        ASSERT_EQ(run_.recorder->poll(), 1U);
        g_now_ns += 1000 * kMilli;
    }
    // Eight seconds after the first: a group of its own.
    g_now_ns += 5000 * kMilli;
    command();
    ASSERT_EQ(run_.recorder->poll(), 1U);
    g_now_ns += 2000 * kMilli;
    EXPECT_TRUE(recorder.durable_times().empty());
    run_.stop();  // a clean shutdown syncs
    EXPECT_EQ(recorder.durable_times().count(), 4U);
    EXPECT_EQ(recorder.durable_times().max(), 10'000 * kMilli);
    EXPECT_EQ(recorder.durable_times().min(), 2000 * kMilli);
    EXPECT_TRUE(about(recorder.durable_times().percentile(0.5), 10'000 * kMilli))
        << "three of the four were taken within seven seconds of the first";
}

TEST_F(JournalTimes, EveryRecordOfARealRunIsTimed) {
    run_.clock = nullptr;  // the real clock
    ASSERT_EQ(run_.start(dir_.path(), journaling_shard(), core::Nanos{0}), Status::Ok);
    test::RandomFlow flow(5);
    run_.trade(flow, 500);
    run_.stop();
    const RecorderStats& stats = run_.recorder->stats();
    ASSERT_GT(stats.records, 400U);
    EXPECT_EQ(run_.recorder->durable_times().count(), stats.records);
    EXPECT_EQ(run_.recorder->sync_times().count(), stats.syncs);
    EXPECT_GE(run_.recorder->durable_times().min(), run_.recorder->sync_times().min())
        << "a record was safe sooner than the sync that made it safe";
    EXPECT_LT(run_.recorder->durable_times().max(), 60'000 * kMilli);
}

TEST_F(JournalRecovery, SyncsAsOftenAsItWasToldTo) {
    // An interval of zero: the disk is forced after every write.
    {
        Session eager;
        ASSERT_EQ(eager.start(dir_.path(), journaling_shard(), core::Nanos{0}), Status::Ok);
        test::RandomFlow flow(8);
        eager.trade(flow, 300);
        eager.pump();
        const RecorderStats& stats = eager.recorder->stats();
        ASSERT_GT(stats.writes, 5U);
        EXPECT_EQ(stats.syncs, stats.writes);
        EXPECT_EQ(stats.bytes, stats.records * sizeof(Record));
    }
    // An interval longer than the test: nothing is forced until shutdown.
    Session lazy;
    ASSERT_EQ(lazy.start(dir_.path(), journaling_shard(), core::Nanos{3'600'000'000'000}), Status::Ok);
    test::RandomFlow flow(9);
    lazy.trade(flow, 300);
    lazy.pump();
    EXPECT_GT(lazy.recorder->stats().writes, 5U);
    EXPECT_EQ(lazy.recorder->stats().syncs, 0U) << "synced before the interval was up";
    lazy.stop();
    EXPECT_EQ(lazy.recorder->stats().syncs, 1U) << "a clean shutdown must leave everything on disk";
}

TEST(RecorderConfigTest, RejectsBadConfigurations) {
    test::TempDir dir;
    ASSERT_TRUE(dir.ok());
    auto journaled = std::make_unique<engine::Shard>();
    auto plain = std::make_unique<engine::Shard>();
    ASSERT_EQ(journaled->init(journaling_shard()), Status::Ok);
    ASSERT_EQ(plain->init(test::small_shard()), Status::Ok);
    engine::Shard* const good[] = {journaled.get()};
    engine::Shard* const no_ring[] = {plain.get()};
    const std::uint64_t one[] = {1};
    const std::uint64_t two[] = {1, 2};

    const auto init_with = [&](auto change) {
        RecorderConfig config;
        config.shards = good;
        config.fingerprints = one;
        config.directory = dir.path();
        change(config);
        const auto recorder = std::make_unique<Recorder>();
        const Status status = recorder->init(config);
        EXPECT_FALSE(recorder->initialised());
        return status;
    };
    EXPECT_EQ(init_with([](RecorderConfig& c) { c.shards = {}; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([&](RecorderConfig& c) { c.fingerprints = two; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([&](RecorderConfig& c) { c.shards = no_ring; }), Status::InvalidArgument)
        << "a shard with no journal ring has nothing to record";
    EXPECT_EQ(init_with([](RecorderConfig& c) { c.directory = ""; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](RecorderConfig& c) { c.directory = "/no/such/directory/anywhere"; }),
              Status::NotFound);
}

}  // namespace
}  // namespace planck::journal
