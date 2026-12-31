#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "planck/engine/shard.hpp"
#include "planck/journal/format.hpp"
#include "planck/journal/identity.hpp"
#include "planck/journal/recorder.hpp"
#include "planck/journal/replay.hpp"
#include "planck/net/socket.hpp"
#include "planck/replication/link.hpp"
#include "planck/replication/receiver.hpp"
#include "planck/replication/sender.hpp"
#include "support/fixtures.hpp"
#include "support/shard_harness.hpp"
#include "support/temp_dir.hpp"
#include <thread>

namespace planck::replication {
namespace {

using core::Status;
using Bytes = std::vector<char>;

constexpr std::uint64_t kSecond = 1'000'000'000;

// The clock both ends run by. A test moves it.
std::uint64_t g_now = 0;
std::uint64_t test_clock() noexcept {
    return g_now;
}

Bytes file_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A venue as far as its journal is concerned: two shards, a recorder
// writing their journals to a directory, and a sender offering them to a
// standby. Driven by hand, one pass at a time.
struct Primary {
    static constexpr std::array<std::uint8_t, 2> kIds{2, 5};

    std::array<std::unique_ptr<engine::Shard>, 2> shards;
    std::array<engine::Shard*, 2> pointers{};
    std::array<std::uint64_t, 2> fingerprints{};
    std::array<core::ShardId, 2> ids{core::ShardId{2}, core::ShardId{5}};
    std::unique_ptr<journal::Recorder> recorder;
    std::unique_ptr<Sender> sender;
    net::Endpoint endpoint{};
    std::string directory;
    std::mt19937_64 rng{3};
    std::uint64_t next_id = 1;
    // Whether answers wait for the standby, and for how long. Set before
    // start().
    WaitFor wait_for = WaitFor::Nothing;
    core::Nanos patience{0};
    // Which venue it is and which start of it. All zero: one started
    // without an identity. Set before start().
    wire::VenueId venue{};
    std::uint64_t epoch = 0;

    static engine::ShardConfig config(std::uint8_t id) {
        engine::ShardConfig made = test::small_shard();
        made.shard = core::ShardId{id};
        made.journal_ring_capacity = 1U << 12;
        return made;
    }

    // Bring the shards up from whatever journals the directory holds.
    Status start(const std::string& where, net::Endpoint listen = {net::kLoopback, 0}) {
        directory = where;
        for (std::size_t i = 0; i < 2; ++i) {
            const engine::ShardConfig made = config(kIds[i]);
            shards[i] = std::make_unique<engine::Shard>();
            if (const Status status = shards[i]->init(made); status != Status::Ok) {
                return status;
            }
            pointers[i] = shards[i].get();
            if (wait_for != WaitFor::Nothing) {
                shards[i]->set_commit_rule(true, true);
            }
            fingerprints[i] = journal::fingerprint(made);
            journal::Path path;
            if (const Status status = journal::shard_path(where, ids[i], path);
                status != Status::Ok) {
                return status;
            }
            journal::ReplayResult replayed;
            const Status status =
                journal::replay(path.c_str(), *shards[i], fingerprints[i], replayed,
                                [this, i]() noexcept { drain(i); });
            if (status != Status::Ok) {
                return status;
            }
            drain(i);
        }
        journal::RecorderConfig recorder_config;
        recorder_config.shards = pointers;
        recorder_config.fingerprints = fingerprints;
        recorder_config.directory = directory;
        recorder_config.sync_interval = core::Nanos{0};
        recorder = std::make_unique<journal::Recorder>();
        if (const Status status = recorder->init(recorder_config); status != Status::Ok) {
            return status;
        }
        SenderConfig sender_config;
        sender_config.listen = listen;
        sender_config.directory = directory;
        sender_config.shards = ids;
        sender_config.recorder = recorder.get();
        sender_config.clock = test_clock;
        sender_config.wait_for = wait_for;
        sender_config.patience = patience;
        sender_config.venue = venue;
        sender_config.epoch = epoch;
        if (wait_for != WaitFor::Nothing) {
            sender_config.commit = pointers;
        }
        sender = std::make_unique<Sender>();
        if (const Status status = sender->init(sender_config); status != Status::Ok) {
            return status;
        }
        return sender->local_endpoint(endpoint);
    }

    void drain(std::size_t i) noexcept {
        shards[i]->reports().drain(1U << 20, [](const engine::Report&) noexcept {});
        shards[i]->market().drain(1U << 20, [](const engine::MarketEvent&) noexcept {});
    }

    // Orders that rest, cross and are refused, on both shards.
    void trade(std::size_t commands) {
        for (std::size_t sent = 0; sent < commands; ++sent) {
            const std::size_t i = rng() % 2;
            const auto session = static_cast<std::uint16_t>(1 + rng() % 4);
            const core::Side side = (rng() % 2 == 0) ? core::Side::Buy : core::Side::Sell;
            const auto price = static_cast<std::int32_t>(995 + rng() % 11);
            const auto qty = static_cast<std::uint32_t>(1 + rng() % 5);
            ASSERT_TRUE(shards[i]->commands().try_push(
                test::new_order(session, 3, side, price, qty, next_id++)));
            static_cast<void>(shards[i]->poll());
            drain(i);
            if (sent % 64 == 0) {
                static_cast<void>(recorder->poll());
            }
        }
        static_cast<void>(recorder->poll());
    }

    [[nodiscard]] std::string file(std::size_t i) const {
        journal::Path path;
        EXPECT_EQ(journal::shard_path(directory, ids[i], path), Status::Ok);
        return path.c_str();
    }
};

class ReplicationTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_now = 1000 * kSecond;
        ASSERT_TRUE(primary_dir_.ok() && standby_dir_.ok());
        ASSERT_EQ(primary_.start(primary_dir_.path()), Status::Ok);
    }

    std::unique_ptr<Receiver> standby(net::Endpoint primary = {},
                                      core::Nanos sync_interval = core::Nanos{0}) {
        ReceiverConfig config;
        config.primary = (primary.port != 0) ? primary : primary_.endpoint;
        config.directory = standby_dir_.path();
        config.sync_interval = sync_interval;
        config.clock = test_clock;
        // The venue here has no identity. Those that have one are below.
        config.allow_unmanaged = true;
        auto made = std::make_unique<Receiver>();
        EXPECT_EQ(made->init(config), Status::Ok);
        return made;
    }

    // Let the two talk until the standby has, on disk, everything the
    // primary has written, or five seconds pass.
    void converse(Primary& primary, Receiver& receiver) {
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const auto level = [&] {
            if (receiver.shards() != 2) {
                return false;
            }
            for (std::size_t i = 0; i < 2; ++i) {
                if (receiver.synced(i) != primary.recorder->written(i) ||
                    primary.sender->standby_synced(i) != primary.recorder->written(i)) {
                    return false;
                }
            }
            return true;
        };
        while (!level() && !receiver.refused() &&
               std::chrono::steady_clock::now() < give_up) {
            talk(primary, receiver);
        }
    }
    static void talk(Primary& primary, Receiver& receiver) {
        static_cast<void>(primary.recorder->poll());
        static_cast<void>(primary.sender->poll());
        static_cast<void>(receiver.poll());
    }
    void talk_for(Primary& primary, Receiver& receiver, int passes) {
        for (int i = 0; i < passes; ++i) {
            talk(primary, receiver);
            std::this_thread::yield();
        }
    }

    [[nodiscard]] std::string standby_file(std::size_t i) const {
        journal::Path path;
        EXPECT_EQ(journal::shard_path(standby_dir_.path(), primary_.ids[i], path), Status::Ok);
        return path.c_str();
    }
    void expect_same_files() {
        for (std::size_t i = 0; i < 2; ++i) {
            const Bytes theirs = file_bytes(primary_.file(i));
            EXPECT_GT(theirs.size(), sizeof(journal::FileHeader));
            EXPECT_EQ(file_bytes(standby_file(i)), theirs) << "shard " << i;
        }
    }

    test::TempDir primary_dir_;
    test::TempDir standby_dir_;
    Primary primary_;
};

TEST_F(ReplicationTest, AStandbyEndsWithThePrimarysFilesByteForByte) {
    const auto receiver = standby();
    primary_.trade(test::scaled(6000));
    converse(primary_, *receiver);

    ASSERT_TRUE(receiver->following());
    EXPECT_TRUE(primary_.sender->following());
    expect_same_files();
    std::uint64_t records = 0;
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(receiver->written(i), primary_.recorder->written(i));
        EXPECT_EQ(primary_.sender->standby_written(i), primary_.recorder->written(i));
        EXPECT_EQ(primary_.sender->standby_synced(i), primary_.recorder->written(i));
        records += primary_.recorder->written(i);
    }
    EXPECT_EQ(receiver->stats().records, records);
    EXPECT_EQ(primary_.sender->stats().records, records);
    EXPECT_EQ(receiver->stats().failures, 0U);
    EXPECT_EQ(receiver->stats().attached, 1U);

    // And it keeps up as the primary goes on.
    primary_.trade(500);
    converse(primary_, *receiver);
    expect_same_files();
}

TEST_F(ReplicationTest, TheRecorderSaysHowFarEachFileGoes) {
    primary_.trade(500);
    for (std::size_t i = 0; i < 2; ++i) {
        const std::uint64_t records =
            (file_bytes(primary_.file(i)).size() - sizeof(journal::FileHeader)) /
            sizeof(journal::Record);
        EXPECT_GT(records, 100U);
        EXPECT_EQ(primary_.recorder->written(i), records);
        EXPECT_EQ(primary_.recorder->written(i), primary_.shards[i]->sequence());
    }
    // And says the same of a file it finds already there.
    const std::uint64_t before = primary_.recorder->written(0);
    primary_ = Primary{};
    ASSERT_EQ(primary_.start(primary_dir_.path()), Status::Ok);
    EXPECT_EQ(primary_.recorder->written(0), before);
}

TEST_F(ReplicationTest, AVenueStartedOnTheStandbysFilesIsThePrimary) {
    const auto receiver = standby();
    primary_.trade(test::scaled(4000));
    converse(primary_, *receiver);
    receiver->finish();

    // Promotion, as it is done: stop the standby, start a venue on its
    // directory.
    Primary promoted;
    ASSERT_EQ(promoted.start(standby_dir_.path()), Status::Ok);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(promoted.shards[i]->sequence(), primary_.shards[i]->sequence());
        EXPECT_EQ(promoted.shards[i]->store().in_use(), primary_.shards[i]->store().in_use());
        EXPECT_EQ(promoted.shards[i]->stats().trades, primary_.shards[i]->stats().trades);
        EXPECT_GT(promoted.shards[i]->store().in_use(), 0U);
    }
}

TEST_F(ReplicationTest, AStandbySaysARecordIsOnItsDiskOnlyOnceItIs) {
    // It syncs once a second, and the clock stands still after the first.
    const auto receiver = standby({}, core::Nanos{kSecond});
    primary_.trade(100);
    talk_for(primary_, *receiver, 400);
    const std::uint64_t first = primary_.recorder->written(0);
    ASSERT_EQ(receiver->synced(0), first);

    primary_.trade(300);
    talk_for(primary_, *receiver, 400);
    const std::uint64_t written = primary_.recorder->written(0);
    ASSERT_GT(written, first + 50);
    ASSERT_EQ(receiver->written(0), written);
    EXPECT_EQ(primary_.sender->standby_written(0), written);
    EXPECT_EQ(receiver->synced(0), first);
    EXPECT_EQ(primary_.sender->standby_synced(0), first)
        << "the primary was told of records on a disk they had not reached";

    g_now += kSecond;
    talk_for(primary_, *receiver, 50);
    EXPECT_EQ(receiver->synced(0), written);
    EXPECT_EQ(primary_.sender->standby_synced(0), written);
}

TEST_F(ReplicationTest, AStandbyThatConnectsLateIsSentWhatItMissed) {
    primary_.trade(3000);
    const auto receiver = standby();
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->following());
    expect_same_files();
}

TEST_F(ReplicationTest, AStandbyThatComesBackCarriesOnFromWhereItWas) {
    auto receiver = standby();
    primary_.trade(1000);
    converse(primary_, *receiver);
    const std::uint64_t had = receiver->written(0) + receiver->written(1);
    receiver.reset();  // it stops

    primary_.trade(700);
    g_now += 10 * kSecond;  // long enough for the primary to give up on it
    static_cast<void>(primary_.sender->poll());
    EXPECT_FALSE(primary_.sender->following());

    receiver = standby();
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->following());
    expect_same_files();
    const std::uint64_t has = receiver->written(0) + receiver->written(1);
    EXPECT_EQ(receiver->stats().records, has - had) << "it was sent what it already held";
    EXPECT_EQ(primary_.sender->stats().connections, 2U);
}

TEST_F(ReplicationTest, ARecordCutShortOnTheStandbyIsCutOffAndFetchedAgain) {
    auto receiver = standby();
    primary_.trade(400);
    converse(primary_, *receiver);
    receiver.reset();
    {
        // It died half way through writing a record.
        std::ofstream out(standby_file(0), std::ios::binary | std::ios::app);
        out.write("half a record, no more", 22);
    }
    primary_.trade(100);
    g_now += 10 * kSecond;
    static_cast<void>(primary_.sender->poll());

    receiver = standby();
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->following());
    EXPECT_EQ(receiver->stats().truncated_bytes, 22U);
    expect_same_files();
}

TEST_F(ReplicationTest, OnlyOneStandbyAtATime) {
    const auto first = standby();
    primary_.trade(200);
    converse(primary_, *first);
    ASSERT_TRUE(first->following());

    test::TempDir elsewhere;
    ReceiverConfig config;
    config.primary = primary_.endpoint;
    config.directory = elsewhere.path();
    config.clock = test_clock;
    Receiver second;
    ASSERT_EQ(second.init(config), Status::Ok);
    for (int i = 0; i < 200; ++i) {
        talk(primary_, *first);
        static_cast<void>(second.poll());
    }
    EXPECT_FALSE(second.following());
    EXPECT_FALSE(second.refused()) << "it is not wrong, only second: it may try again later";
    EXPECT_GE(primary_.sender->stats().refused, 1U);
    EXPECT_TRUE(first->following());
    primary_.trade(200);
    converse(primary_, *first);
    expect_same_files();
}

// A primary that crashed and lost the end of its journal, which the
// standby had already been sent.
class ReplicationAfterACrash : public ReplicationTest {
protected:
    // Replicate `records_each` commands or so, stop everything, and bring
    // the primary back with only the first `kept` records of shard 0.
    void crash_keeping(std::uint64_t kept) {
        {
            const auto receiver = standby();
            primary_.trade(600);
            converse(primary_, *receiver);
            receiver->finish();
            ASSERT_GT(receiver->written(0), kept + 20);
            standby_before_ = file_bytes(standby_file(0));
        }
        const std::string path = primary_.file(0);
        primary_ = Primary{};
        std::filesystem::resize_file(
            path, sizeof(journal::FileHeader) + kept * sizeof(journal::Record));
        ASSERT_EQ(primary_.start(primary_dir_.path()), Status::Ok);
        ASSERT_EQ(primary_.recorder->written(0), kept);
    }

    Bytes standby_before_;
};

TEST_F(ReplicationAfterACrash, AStandbyThatHoldsMoreThanThePrimaryIsToldSoAndKeepsIt) {
    crash_keeping(50);
    const auto receiver = standby();
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->refused());
    EXPECT_EQ(receiver->why(), Verdict::Ahead);
    EXPECT_EQ(receiver->refused_shard(), 2);
    EXPECT_FALSE(primary_.sender->following());
    EXPECT_EQ(primary_.sender->stats().verdicts[std::to_underlying(Verdict::Ahead)], 1U);
    EXPECT_EQ(file_bytes(standby_file(0)), standby_before_)
        << "the better copy of the journal was changed";
    // It does not keep knocking.
    const std::uint64_t connections = primary_.sender->stats().connections;
    g_now += 60 * kSecond;
    talk_for(primary_, *receiver, 50);
    EXPECT_EQ(primary_.sender->stats().connections, connections);
}

TEST_F(ReplicationAfterACrash, AStandbyWhoseJournalPartedFromThePrimarysIsToldSoAndKeepsIt) {
    crash_keeping(50);
    // The primary carries on, and writes other records where the lost ones
    // were. Now it holds more than the standby, and not the same.
    primary_.trade(4000);
    ASSERT_GT(primary_.recorder->written(0), 1000U);
    const auto receiver = standby();
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->refused());
    EXPECT_EQ(receiver->why(), Verdict::Diverged);
    EXPECT_EQ(file_bytes(standby_file(0)), standby_before_);
    EXPECT_FALSE(primary_.sender->following());
}

TEST_F(ReplicationTest, AStandbyHoldingAnotherVenuesJournalStopsAndKeepsIt) {
    {
        // Another venue altogether once wrote here.
        Primary other;
        ASSERT_EQ(other.start(standby_dir_.path()), Status::Ok);
        other.trade(50);
    }
    const Bytes before = file_bytes(standby_file(0));
    primary_.trade(50);
    const auto receiver = standby();
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->refused());
    EXPECT_EQ(receiver->why(), Verdict::Diverged);
    EXPECT_EQ(file_bytes(standby_file(0)), before);
}

TEST_F(ReplicationTest, AStandbyThatGoesQuietIsGivenUpOnAndOneThatDoesNotIsKept) {
    const auto receiver = standby();
    primary_.trade(100);
    converse(primary_, *receiver);
    ASSERT_TRUE(primary_.sender->following());

    // An idle link, for a minute, in steps shorter than a heartbeat: both
    // ends keep saying they are there.
    for (int i = 0; i < 150; ++i) {
        g_now += 400'000'000;
        talk(primary_, *receiver);
        talk(primary_, *receiver);
    }
    EXPECT_TRUE(primary_.sender->following());
    EXPECT_TRUE(receiver->following());
    EXPECT_EQ(primary_.sender->stats().timeouts, 0U);
    EXPECT_EQ(receiver->stats().failures, 0U);

    // Then the standby stops answering, without hanging up.
    for (int i = 0; i < 20; ++i) {
        g_now += 400'000'000;
        static_cast<void>(primary_.sender->poll());
    }
    EXPECT_FALSE(primary_.sender->following());
    EXPECT_EQ(primary_.sender->stats().timeouts, 1U);

    // And the standby, finding the link gone, tries again and is taken back.
    g_now += 10 * kSecond;
    for (int i = 0; i < 2000 && !primary_.sender->following(); ++i) {
        g_now += 1'000'000;  // its quarter of a second has to pass
        talk(primary_, *receiver);
    }
    primary_.trade(50);
    converse(primary_, *receiver);
    EXPECT_TRUE(primary_.sender->following());
    EXPECT_TRUE(receiver->following());
    EXPECT_GE(receiver->stats().failures, 1U);
    expect_same_files();
}

TEST_F(ReplicationTest, WithNoPrimaryThereAStandbyKeepsTryingAtItsOwnPace) {
    net::Endpoint nowhere;
    {
        net::Socket once;
        ASSERT_EQ(net::tcp_listen({net::kLoopback, 0}, once), Status::Ok);
        ASSERT_EQ(once.local_endpoint(nowhere), Status::Ok);
    }
    const auto receiver = standby(nowhere);
    for (int step = 0; step < 10; ++step) {
        for (int i = 0; i < 50; ++i) {
            static_cast<void>(receiver->poll());
        }
        g_now += 100'000'000;
    }
    // One second, at one try every quarter of a second.
    EXPECT_GE(receiver->stats().failures, 3U);
    EXPECT_LE(receiver->stats().failures, 5U);
    EXPECT_FALSE(receiver->refused());
    EXPECT_FALSE(receiver->following());
    EXPECT_EQ(receiver->shards(), 0U);
}

// ---- each end against something that is not the other ----

// A socket that speaks for a standby, badly.
class ReplicationStrangers : public ReplicationTest {
protected:
    net::Socket dial() {
        net::Socket socket;
        EXPECT_EQ(net::tcp_connect(primary_.endpoint, socket), Status::Ok);
        return socket;
    }
    template <typename T>
    static void send(net::Socket& socket, const T& message) {
        const auto* const first = reinterpret_cast<const std::byte*>(&message);
        ASSERT_EQ(socket.send({first, sizeof(T)}).bytes, sizeof(T));
    }
    // True once the primary has hung up.
    bool hung_up(net::Socket& socket) {
        std::array<std::byte, 4096> sink{};
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(primary_.sender->poll());
            const net::IoResult result = socket.receive(sink);
            if (result.status != Status::Ok && result.status != Status::WouldBlock) {
                return true;
            }
        }
        return false;
    }
    // What the primary said last before it hung up.
    Verdict last_verdict(net::Socket& socket) {
        Verdict verdict = Verdict::Go;
        std::array<std::byte, 8192> buffer{};
        std::size_t have = 0;
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(primary_.sender->poll());
            const net::IoResult result = socket.receive(std::span{buffer}.subspan(have));
            if (result.status == Status::Ok) {
                have += result.bytes;
            } else if (result.status != Status::WouldBlock) {
                break;
            }
        }
        // Whatever came, the verdict is the last sixteen bytes of it.
        VerdictMessage message;
        if (have >= sizeof(message)) {
            std::memcpy(&message, buffer.data() + have - sizeof(message), sizeof(message));
            verdict = message.verdict;
        }
        return verdict;
    }
    // Get as far as being sent records, as a real standby with nothing.
    void attach(net::Socket& socket) {
        send(socket, Hello{});
        for (const std::uint16_t shard : {std::uint16_t{2}, std::uint16_t{5}}) {
            Position position;
            position.shard = shard;
            send(socket, position);
        }
        for (int i = 0; i < 200 && !primary_.sender->following(); ++i) {
            static_cast<void>(primary_.sender->poll());
        }
        ASSERT_TRUE(primary_.sender->following());
    }
};

TEST_F(ReplicationStrangers, ThePrimaryHangsUpOnWhatIsNotAStandby) {
    {
        net::Socket socket = dial();
        const std::array<std::byte, 16> junk{std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
                                             std::byte{0xFF}, std::byte{0xFF}};
        ASSERT_EQ(socket.send(junk).status, Status::Ok);
        EXPECT_TRUE(hung_up(socket)) << "bytes that are no message";
    }
    {
        net::Socket socket = dial();
        Hello hello;
        hello.magic = 0x12345678;
        send(socket, hello);
        EXPECT_TRUE(hung_up(socket)) << "some other protocol";
    }
    {
        net::Socket socket = dial();
        send(socket, Ack{});
        EXPECT_TRUE(hung_up(socket)) << "an ack before a greeting";
    }
    EXPECT_EQ(primary_.sender->stats().protocol_errors, 3U);
    EXPECT_FALSE(primary_.sender->following());
}

TEST_F(ReplicationStrangers, ThePrimarySaysWhyBeforeItHangsUp) {
    primary_.trade(50);
    const auto verdict_for = [this](auto&& change) {
        net::Socket socket = dial();
        Hello hello;
        Position position;
        position.shard = 2;
        change(hello, position);
        send(socket, hello);
        send(socket, position);
        return last_verdict(socket);
    };
    EXPECT_EQ(verdict_for([](Hello& hello, Position&) { hello.version = 9; }),
              Verdict::BadVersion);
    EXPECT_EQ(verdict_for([](Hello&, Position& position) { position.shard = 9; }),
              Verdict::UnknownShard);
    EXPECT_EQ(verdict_for([](Hello&, Position& position) { position.records = 1'000'000; }),
              Verdict::Ahead);
    EXPECT_EQ(verdict_for([](Hello&, Position& position) {
                  position.records = 3;
                  position.last_checksum = 0xDEADBEEF;
              }),
              Verdict::Diverged);
    EXPECT_FALSE(primary_.sender->following());
}

TEST_F(ReplicationStrangers, AStandbyOfTheFirstLinkVersionIsToldSo) {
    // All a version 1 standby ever said: sixteen bytes.
    net::Socket socket = dial();
    Preamble old;
    old.head = Head{sizeof(Preamble), Type::Hello, {}};
    old.magic = kMagic;
    old.version = 1;
    send(socket, old);
    EXPECT_EQ(last_verdict(socket), Verdict::BadVersion);
    EXPECT_EQ(primary_.sender->stats().protocol_errors, 0U);
    EXPECT_FALSE(primary_.sender->following());

    // A Hello of this version that is cut short is no Hello.
    net::Socket cut = dial();
    Preamble half;
    half.head = Head{sizeof(Preamble), Type::Hello, {}};
    half.magic = kMagic;
    half.version = kVersion;
    send(cut, half);
    EXPECT_TRUE(hung_up(cut));
    EXPECT_EQ(primary_.sender->stats().protocol_errors, 1U);
}

TEST_F(ReplicationStrangers, AnAckForMoreThanWasSentEndsTheLink) {
    primary_.trade(50);
    net::Socket socket = dial();
    attach(socket);
    Ack ack;
    ack.shard = 2;
    ack.written = 1'000'000;
    ack.synced = 1'000'000;
    send(socket, ack);
    EXPECT_TRUE(hung_up(socket));
    EXPECT_FALSE(primary_.sender->following());
    EXPECT_EQ(primary_.sender->stats().protocol_errors, 1U);
}

TEST_F(ReplicationStrangers, AnAckThatGoesBackwardsEndsTheLink) {
    primary_.trade(200);
    net::Socket socket = dial();
    attach(socket);
    for (int i = 0; i < 50; ++i) {
        static_cast<void>(primary_.sender->poll());
    }
    Ack ack;
    ack.shard = 2;
    ack.written = 5;
    ack.synced = 5;
    send(socket, ack);
    for (int i = 0; i < 50; ++i) {
        static_cast<void>(primary_.sender->poll());
    }
    ASSERT_EQ(primary_.sender->standby_synced(0), 5U);
    ack.written = 4;
    ack.synced = 4;
    send(socket, ack);
    EXPECT_TRUE(hung_up(socket));
}

// A socket that speaks for a primary, badly.
class ReplicationImpostor : public ReplicationTest {
protected:
    void SetUp() override {
        ReplicationTest::SetUp();
        ASSERT_EQ(net::tcp_listen({net::kLoopback, 0}, listener_), Status::Ok);
        ASSERT_EQ(listener_.local_endpoint(impostor_), Status::Ok);
        primary_.trade(40);
        // A real header and real records to misuse.
        const Bytes real = file_bytes(primary_.file(0));
        std::memcpy(&header_, real.data(), sizeof(header_));
        for (std::size_t i = 0; i < 3; ++i) {
            std::memcpy(&records_[i],
                        real.data() + sizeof(header_) + i * sizeof(journal::Record),
                        sizeof(journal::Record));
        }
    }

    // Take the standby's connection and greet it as a primary with one
    // shard would. Leaves it expecting records.
    void lead_on(Receiver& receiver) {
        for (int i = 0; i < 2000 && !link_.valid(); ++i) {
            static_cast<void>(receiver.poll());
            net::Endpoint peer;
            static_cast<void>(net::tcp_accept(listener_, link_, peer));
        }
        ASSERT_TRUE(link_.valid());
        say(Hello{});
        Bytes layout(sizeof(Layout) + sizeof(header_));
        Layout head;
        head.shards = 1;
        head.head.length = static_cast<std::uint32_t>(layout.size());
        std::memcpy(layout.data(), &head, sizeof(head));
        std::memcpy(layout.data() + sizeof(head), &header_, sizeof(header_));
        say(layout);
        say(VerdictMessage{});
        for (int i = 0; i < 2000 && !receiver.following(); ++i) {
            static_cast<void>(receiver.poll());
        }
        ASSERT_TRUE(receiver.following());
    }
    void say(const Bytes& bytes) {
        ASSERT_EQ(link_.send({reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()}).bytes,
                  bytes.size());
    }
    template <typename T>
    void say(const T& message) {
        Bytes bytes(sizeof(T));
        std::memcpy(bytes.data(), &message, sizeof(T));
        say(bytes);
    }
    void say_records(std::uint64_t first, const std::vector<journal::Record>& records) {
        Data data;
        data.shard = header_.shard;
        data.count = static_cast<std::uint32_t>(records.size());
        data.first_sequence = first;
        Bytes bytes(sizeof(Data) + records.size() * sizeof(journal::Record));
        data.head.length = static_cast<std::uint32_t>(bytes.size());
        std::memcpy(bytes.data(), &data, sizeof(data));
        std::memcpy(bytes.data() + sizeof(data), records.data(),
                    records.size() * sizeof(journal::Record));
        say(bytes);
    }
    void settle(Receiver& receiver) {
        for (int i = 0; i < 500; ++i) {
            static_cast<void>(receiver.poll());
        }
    }

    net::Socket listener_;
    net::Socket link_;
    net::Endpoint impostor_{};
    journal::FileHeader header_{};
    std::array<journal::Record, 3> records_{};
};

TEST_F(ReplicationImpostor, GoodRecordsAreWrittenAndBadOnesAreNot) {
    const auto receiver = standby(impostor_);
    lead_on(*receiver);
    say_records(1, {records_[0], records_[1]});
    settle(*receiver);
    ASSERT_EQ(receiver->written(0), 2U);
    const Bytes good = file_bytes(standby_file(0));
    ASSERT_EQ(good.size(), sizeof(header_) + 2 * sizeof(journal::Record));

    // A record whose bytes are not the ones that were written.
    journal::Record damaged = records_[2];
    damaged.qty += 1;
    say_records(3, {damaged});
    settle(*receiver);
    EXPECT_FALSE(receiver->following()) << "it went on listening to a primary that sent damage";
    EXPECT_EQ(receiver->written(0), 2U);
    EXPECT_EQ(file_bytes(standby_file(0)), good);
    EXPECT_GE(receiver->stats().failures, 1U);
}

TEST_F(ReplicationImpostor, RecordsOutOfTurnAreNotWritten) {
    const auto receiver = standby(impostor_);
    lead_on(*receiver);
    say_records(1, {records_[0]});
    settle(*receiver);
    const Bytes good = file_bytes(standby_file(0));

    say_records(3, {records_[2]});  // record 2 never came
    settle(*receiver);
    EXPECT_FALSE(receiver->following());
    EXPECT_EQ(file_bytes(standby_file(0)), good);
}

TEST_F(ReplicationImpostor, ARecordSentUnderAnotherNumberIsNotWritten) {
    const auto receiver = standby(impostor_);
    lead_on(*receiver);
    say_records(1, {records_[1]});  // a true record, and it is record 2
    settle(*receiver);
    EXPECT_FALSE(receiver->following());
    EXPECT_EQ(receiver->written(0), 0U);
}

TEST_F(ReplicationImpostor, AnythingElseEndsTheLinkAndTheStandbyTriesAgain) {
    const auto receiver = standby(impostor_);
    lead_on(*receiver);
    say(Ack{});  // what a standby says, not a primary
    settle(*receiver);
    EXPECT_FALSE(receiver->following());
    EXPECT_FALSE(receiver->refused());
    EXPECT_EQ(receiver->stats().failures, 1U);
}

// ---- which venue a standby follows (wire version 5, step V3) ----

constexpr wire::VenueId kVenue{.history_high = 0xA1A1, .history_low = 0xB2B2, .generation = 5};
constexpr std::uint64_t kEpoch = 0xE5E5;

journal::RunIdentity start_of(const wire::VenueId& venue, std::uint64_t epoch) {
    return journal::RunIdentity{journal::HistoryId{venue.history_high, venue.history_low},
                                venue.generation, epoch};
}
wire::VenueId generation(std::uint64_t number) {
    wire::VenueId venue = kVenue;
    venue.generation = number;
    return venue;
}

// A venue with an identity, and a standby whose directory has a store to
// keep one in.
class ReplicationIdentity : public ReplicationTest {
protected:
    void SetUp() override {
        g_now = 1000 * kSecond;
        ASSERT_TRUE(primary_dir_.ok() && standby_dir_.ok());
        primary_.venue = kVenue;
        primary_.epoch = kEpoch;
        ASSERT_EQ(primary_.start(primary_dir_.path()), Status::Ok);
        ASSERT_EQ(store_.begin(standby_dir_.path().c_str(), journal::IdentityMode::Standby),
                  Status::Ok);
    }

    // The venue stops and starts again on its journal and where it was
    // listening, as the start it is told to be.
    void restart(const wire::VenueId& venue, std::uint64_t epoch) {
        const net::Endpoint where = primary_.endpoint;
        primary_ = Primary{};
        primary_.venue = venue;
        primary_.epoch = epoch;
        ASSERT_EQ(primary_.start(primary_dir_.path(), where), Status::Ok);
    }

    std::unique_ptr<Receiver> keeper(journal::IdentityStore* store, bool allow_unmanaged = false,
                                     net::Endpoint primary = {}) {
        ReceiverConfig config;
        config.primary = (primary.port != 0) ? primary : primary_.endpoint;
        config.directory = standby_dir_.path();
        config.sync_interval = core::Nanos{0};
        config.clock = test_clock;
        config.identity = store;
        config.allow_unmanaged = allow_unmanaged;
        auto made = std::make_unique<Receiver>();
        EXPECT_EQ(made->init(config), Status::Ok);
        return made;
    }
    std::unique_ptr<Receiver> keeper() { return keeper(&store_); }

    // A standby that followed the fixture's venue for a while and stopped.
    void follow_and_stop() {
        const auto receiver = keeper();
        primary_.trade(200);
        converse(primary_, *receiver);
        ASSERT_TRUE(receiver->following());
        receiver->finish();
        ASSERT_EQ(store_.identity(), start_of(kVenue, kEpoch));
        before_ = file_bytes(standby_file(0));
    }
    // Let a standby meet the venue, which it must refuse for `why`,
    // changing nothing it holds.
    void expect_refused(Verdict why) {
        const journal::RunIdentity held = store_.identity();
        const auto receiver = keeper();
        primary_.trade(50);
        converse(primary_, *receiver);
        ASSERT_TRUE(receiver->refused());
        EXPECT_EQ(receiver->why(), why);
        EXPECT_FALSE(receiver->following());
        EXPECT_EQ(store_.identity(), held);
        EXPECT_EQ(file_bytes(standby_file(0)), before_);
        EXPECT_EQ(receiver->stats().records, 0U);
    }

    // What a venue says first to a standby that names the start its copy
    // followed: its own Hello, a verdict, or nothing before it hangs up.
    struct Answer {
        bool hello = false;
        bool hung_up = false;
        Verdict verdict = Verdict::Go;
    };
    Answer greet_as(const wire::VenueId& venue, std::uint64_t epoch) {
        Answer answer;
        net::Socket socket;
        EXPECT_EQ(net::tcp_connect(primary_.endpoint, socket), Status::Ok);
        Hello mine;
        mine.venue = venue;
        mine.epoch = epoch;
        EXPECT_EQ(socket.send({reinterpret_cast<const std::byte*>(&mine), sizeof(mine)}).bytes,
                  sizeof(mine));
        std::array<std::byte, 4096> buffer{};
        std::size_t have = 0;
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (have < sizeof(VerdictMessage) && std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(primary_.sender->poll());
            const net::IoResult result = socket.receive(std::span{buffer}.subspan(have));
            if (result.status == Status::Ok) {
                have += result.bytes;
            } else if (result.status != Status::WouldBlock) {
                answer.hung_up = true;
                break;
            }
        }
        const Frame first = next_frame({buffer.data(), have});
        if (first.state != Frame::State::Bad && have >= sizeof(Head)) {
            answer.hello = (first.head.type == Type::Hello);
            VerdictMessage message;
            if (first.head.type == Type::Verdict && unpack(first, message)) {
                answer.verdict = message.verdict;
            }
        }
        // Gone, and the venue has had time to see it go, before the next
        // one comes: it takes one standby at a time.
        socket.close();
        for (int i = 0; i < 500; ++i) {
            static_cast<void>(primary_.sender->poll());
        }
        return answer;
    }
    std::uint64_t turned_away(Verdict why) const {
        return primary_.sender->stats().verdicts[std::to_underlying(why)];
    }

    journal::IdentityStore store_;
    Bytes before_;
};

TEST_F(ReplicationIdentity, AStandbyKeepsThePrimarysIdentityBeforeItSaysARecordHasCome) {
    const auto receiver = keeper();
    EXPECT_EQ(store_.identity(), journal::RunIdentity{});
    EXPECT_FALSE(receiver->follows().started);
    primary_.trade(300);
    for (int i = 0; i < 20'000 && !receiver->following(); ++i) {
        talk(primary_, *receiver);
        if (receiver->shards() != 0 || primary_.sender->standby_written(0) != 0) {
            ASSERT_EQ(store_.identity(), start_of(kVenue, kEpoch))
                << "it took the primary's journal before it had kept the primary's identity";
        }
    }
    ASSERT_TRUE(receiver->following());
    EXPECT_EQ(store_.identity(), start_of(kVenue, kEpoch));
    EXPECT_TRUE(receiver->follows().started);
    EXPECT_EQ(receiver->follows().venue, kVenue);
    EXPECT_EQ(receiver->follows().epoch, kEpoch);
    converse(primary_, *receiver);
    expect_same_files();
    EXPECT_TRUE(std::filesystem::exists(standby_dir_.file(journal::kIdentityFile)));
}

TEST_F(ReplicationIdentity, AVenueStartedOnTheCopyIsTheNextGenerationOfTheSameHistory) {
    follow_and_stop();
    store_.close();
    ASSERT_EQ(store_.begin(standby_dir_.path().c_str(), journal::IdentityMode::Legacy),
              Status::InvalidArgument)
        << "the copy was taken for a venue with no identity";
    ASSERT_EQ(store_.begin(standby_dir_.path().c_str(), journal::IdentityMode::ResumeExisting),
              Status::Ok);
    EXPECT_EQ(store_.identity().history, start_of(kVenue, kEpoch).history);
    EXPECT_EQ(store_.identity().generation, kVenue.generation + 1);
    EXPECT_NE(store_.identity().epoch, kEpoch);
}

TEST_F(ReplicationIdentity, TheSameStartIsFollowedAgain) {
    follow_and_stop();
    const auto receiver = keeper();
    primary_.trade(100);
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->following());
    EXPECT_FALSE(receiver->refused());
    EXPECT_EQ(store_.identity(), start_of(kVenue, kEpoch));
    expect_same_files();
}

TEST_F(ReplicationIdentity, ALaterGenerationIsFollowedAndIsTheOneKept) {
    const auto receiver = keeper();
    primary_.trade(200);
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->following());

    // The venue starts again on its journal: the next generation.
    restart(generation(6), 0xE6E6);
    primary_.trade(100);
    for (int i = 0; i < 50 && store_.identity().generation != 6; ++i) {
        g_now += kSecond;  // long enough for the standby to try again
        converse(primary_, *receiver);
    }
    ASSERT_FALSE(receiver->refused());
    ASSERT_TRUE(receiver->following());
    EXPECT_EQ(store_.identity(), start_of(generation(6), 0xE6E6));
    EXPECT_EQ(receiver->follows().venue, generation(6));
    EXPECT_EQ(receiver->follows().epoch, 0xE6E6U);
    expect_same_files();

    // And a standby that starts on that copy holds it to generation 6.
    receiver->finish();
    before_ = file_bytes(standby_file(0));
    restart(kVenue, kEpoch);
    expect_refused(Verdict::Stale);
}

TEST_F(ReplicationIdentity, AnEarlierGenerationThanTheOneFollowedIsRefused) {
    follow_and_stop();
    restart(generation(4), 0xE4E4);
    expect_refused(Verdict::Stale);
    // Each end came to it by itself, and the venue knows it was replaced.
    EXPECT_EQ(turned_away(Verdict::Stale), 1U);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 5U);
}

TEST_F(ReplicationIdentity, TheGenerationFollowedUnderAnotherEpochIsRefused) {
    follow_and_stop();
    restart(kVenue, kEpoch + 1);
    expect_refused(Verdict::Twin);
    EXPECT_EQ(turned_away(Verdict::Twin), 1U);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 0U) << "a twin is not a later generation";
}

TEST_F(ReplicationIdentity, AnotherHistoryIsRefused) {
    follow_and_stop();
    wire::VenueId other = generation(9);
    other.history_low += 1;
    restart(other, kEpoch);
    expect_refused(Verdict::WrongHistory);
    EXPECT_EQ(turned_away(Verdict::WrongHistory), 1U);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 0U);
}

// ---- and what the venue makes of the standby ----

TEST_F(ReplicationIdentity, AVenueAnswersACopyOfNothingOfAnEarlierStartAndOfItsOwn) {
    EXPECT_TRUE(greet_as(wire::VenueId{}, 0).hello);
    EXPECT_TRUE(greet_as(generation(4), 0xE4E4).hello);
    EXPECT_TRUE(greet_as(kVenue, kEpoch).hello);
    const SenderStats& stats = primary_.sender->stats();
    for (std::size_t i = 0; i < stats.verdicts.size(); ++i) {
        EXPECT_EQ(stats.verdicts[i], 0U) << "verdict " << i;
    }
    EXPECT_EQ(stats.outranked_by, 0U);
    EXPECT_EQ(stats.protocol_errors, 0U);
}

TEST_F(ReplicationIdentity, AVenueThatMeetsACopyOfALaterGenerationHasBeenReplaced) {
    // The very next generation is enough.
    const Answer answer = greet_as(generation(6), 0xE6E6);
    EXPECT_FALSE(answer.hello);
    EXPECT_EQ(answer.verdict, Verdict::Stale);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 6U);
    EXPECT_EQ(turned_away(Verdict::Stale), 1U);

    // It keeps the highest it has been told of.
    EXPECT_EQ(greet_as(generation(9), 0xE9E9).verdict, Verdict::Stale);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 9U);
    EXPECT_EQ(greet_as(generation(8), 0xE8E8).verdict, Verdict::Stale);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 9U);
    EXPECT_EQ(turned_away(Verdict::Stale), 3U);
}

TEST_F(ReplicationIdentity, AVenueTurnsAwayACopyOfItsGenerationUnderAnotherEpoch) {
    const Answer answer = greet_as(kVenue, kEpoch + 1);
    EXPECT_FALSE(answer.hello);
    EXPECT_EQ(answer.verdict, Verdict::Twin);
    EXPECT_EQ(turned_away(Verdict::Twin), 1U);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 0U);
}

TEST_F(ReplicationIdentity, AVenueTurnsAwayACopyOfAnotherHistory) {
    wire::VenueId other = generation(9);
    other.history_high += 1;
    const Answer answer = greet_as(other, kEpoch);
    EXPECT_FALSE(answer.hello);
    EXPECT_EQ(answer.verdict, Verdict::WrongHistory);
    EXPECT_EQ(turned_away(Verdict::WrongHistory), 1U);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 0U)
        << "a later generation of another history replaces nothing here";

    // A venue with no identity is no history, so it is not that copy's.
    restart(wire::VenueId{}, 77);
    EXPECT_EQ(greet_as(kVenue, kEpoch).verdict, Verdict::WrongHistory);
    EXPECT_TRUE(greet_as(wire::VenueId{}, 0).hello);
}

TEST_F(ReplicationIdentity, ACopyThatNamesHalfAStartIsNotAnswered) {
    Answer answer = greet_as(kVenue, 0);  // no epoch
    EXPECT_TRUE(answer.hung_up);
    EXPECT_FALSE(answer.hello);
    EXPECT_EQ(answer.verdict, Verdict::Go);
    EXPECT_EQ(primary_.sender->stats().protocol_errors, 1U);

    wire::VenueId unowned;
    unowned.generation = 9;  // a generation of no history
    answer = greet_as(unowned, kEpoch);
    EXPECT_TRUE(answer.hung_up);
    EXPECT_EQ(primary_.sender->stats().protocol_errors, 2U);
    EXPECT_EQ(primary_.sender->stats().outranked_by, 0U);
}

TEST_F(ReplicationIdentity, ACopyWithAnIdentityDoesNotFollowAVenueWithNone) {
    follow_and_stop();
    restart(wire::VenueId{}, 77);
    expect_refused(Verdict::WrongHistory);

    // Not even when it is told that a venue with no identity will do.
    const auto receiver = keeper(&store_, true);
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->refused());
    EXPECT_EQ(receiver->why(), Verdict::WrongHistory);
    EXPECT_EQ(file_bytes(standby_file(0)), before_);
}

TEST_F(ReplicationIdentity, AVenueWithNoIdentityIsFollowedOnlyByAStandbyToldToAllowOne) {
    restart(wire::VenueId{}, 77);
    primary_.trade(50);
    {
        const auto receiver = keeper();
        converse(primary_, *receiver);
        ASSERT_TRUE(receiver->refused());
        EXPECT_EQ(receiver->why(), Verdict::Unmanaged);
        EXPECT_EQ(receiver->shards(), 0U);
        EXPECT_FALSE(std::filesystem::exists(standby_file(0))) << "it began a copy all the same";
    }
    const auto receiver = keeper(&store_, true);
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->following());
    expect_same_files();
    EXPECT_EQ(store_.identity(), journal::RunIdentity{}) << "it made up an identity";
    EXPECT_FALSE(std::filesystem::exists(standby_dir_.file(journal::kIdentityFile)));
    EXPECT_TRUE(receiver->follows().started);
}

TEST_F(ReplicationIdentity, FilesThatNoHistoryOwnsAreNotGivenOne) {
    // The copy was made from a venue with no identity.
    {
        Primary plain;
        test::TempDir elsewhere;
        ASSERT_TRUE(elsewhere.ok());
        ASSERT_EQ(plain.start(elsewhere.path()), Status::Ok);
        plain.trade(50);
        const auto receiver = keeper(&store_, true, plain.endpoint);
        converse(plain, *receiver);
        ASSERT_TRUE(receiver->following());
        receiver->finish();
    }
    before_ = file_bytes(standby_file(0));
    ASSERT_GT(before_.size(), sizeof(journal::FileHeader));
    expect_refused(Verdict::WrongHistory);
    EXPECT_FALSE(std::filesystem::exists(standby_dir_.file(journal::kIdentityFile)));
}

TEST_F(ReplicationIdentity, AStandbyThatKeepsNoIdentityFollowsOnlyAVenueWithNone) {
    const auto receiver = keeper(nullptr, true);
    primary_.trade(50);
    converse(primary_, *receiver);
    ASSERT_TRUE(receiver->refused());
    EXPECT_EQ(receiver->why(), Verdict::WrongHistory);
    EXPECT_EQ(receiver->shards(), 0U);
}

TEST_F(ReplicationIdentity, ThePrimarySaysWhoItIsBeforeAnythingElse) {
    net::Socket socket;
    ASSERT_EQ(net::tcp_connect(primary_.endpoint, socket), Status::Ok);
    const Hello mine;
    ASSERT_EQ(socket.send({reinterpret_cast<const std::byte*>(&mine), sizeof(mine)}).bytes,
              sizeof(mine));
    std::array<std::byte, 4096> buffer{};
    std::size_t have = 0;
    for (int i = 0; i < 20'000 && have < sizeof(Hello) + sizeof(Layout); ++i) {
        static_cast<void>(primary_.sender->poll());
        const net::IoResult result = socket.receive(std::span{buffer}.subspan(have));
        if (result.status == Status::Ok) {
            have += result.bytes;
        }
    }
    const Frame first = next_frame({buffer.data(), have});
    ASSERT_EQ(first.state, Frame::State::Whole);
    ASSERT_EQ(first.head.type, Type::Hello);
    Hello theirs;
    ASSERT_TRUE(unpack(first, theirs));
    EXPECT_EQ(theirs.magic, kMagic);
    EXPECT_EQ(theirs.version, kVersion);
    EXPECT_EQ(theirs.venue, kVenue);
    EXPECT_EQ(theirs.epoch, kEpoch);
    const Frame second = next_frame({buffer.data() + sizeof(Hello), have - sizeof(Hello)});
    EXPECT_EQ(second.head.type, Type::Layout);
}

// A socket that speaks for a primary, to a standby that keeps an identity.
class ReplicationGreeting : public ReplicationImpostor {
protected:
    void SetUp() override {
        ReplicationImpostor::SetUp();
        ASSERT_EQ(store_.begin(standby_dir_.path().c_str(), journal::IdentityMode::Standby),
                  Status::Ok);
    }
    std::unique_ptr<Receiver> keeper() {
        ReceiverConfig config;
        config.primary = impostor_;
        config.directory = standby_dir_.path();
        config.sync_interval = core::Nanos{0};
        config.clock = test_clock;
        config.identity = &store_;
        auto made = std::make_unique<Receiver>();
        EXPECT_EQ(made->init(config), Status::Ok);
        return made;
    }
    // Take the standby's connection and read what it says first.
    Hello greeted_by(Receiver& receiver) {
        Hello hello;
        hello.magic = 0;
        for (int i = 0; i < 2000 && !link_.valid(); ++i) {
            static_cast<void>(receiver.poll());
            net::Endpoint peer;
            static_cast<void>(net::tcp_accept(listener_, link_, peer));
        }
        EXPECT_TRUE(link_.valid());
        std::array<std::byte, sizeof(Hello)> bytes{};
        std::size_t have = 0;
        for (int i = 0; i < 20'000 && have < bytes.size(); ++i) {
            static_cast<void>(receiver.poll());
            const net::IoResult result = link_.receive(std::span{bytes}.subspan(have));
            if (result.status == Status::Ok) {
                have += result.bytes;
            }
        }
        EXPECT_EQ(have, bytes.size());
        if (have == bytes.size()) {
            std::memcpy(&hello, bytes.data(), sizeof(hello));
        }
        return hello;
    }
    Hello as(const wire::VenueId& venue, std::uint64_t epoch) {
        Hello hello;
        hello.venue = venue;
        hello.epoch = epoch;
        return hello;
    }
    void say_layout() {
        Bytes layout(sizeof(Layout) + sizeof(header_));
        Layout head;
        head.shards = 1;
        head.head.length = static_cast<std::uint32_t>(layout.size());
        std::memcpy(layout.data(), &head, sizeof(head));
        std::memcpy(layout.data() + sizeof(head), &header_, sizeof(header_));
        say(layout);
    }

    journal::IdentityStore store_;
};

TEST_F(ReplicationGreeting, AStandbySaysWhichStartItsCopyFollows) {
    {
        // A copy that has followed nothing names nothing.
        const auto receiver = keeper();
        const Hello hello = greeted_by(*receiver);
        EXPECT_EQ(hello.head.length, sizeof(Hello));
        EXPECT_EQ(hello.head.type, Type::Hello);
        EXPECT_EQ(hello.magic, kMagic);
        EXPECT_EQ(hello.version, kVersion);
        EXPECT_EQ(hello.venue, wire::VenueId{});
        EXPECT_EQ(hello.epoch, 0U);
    }
    link_.close();
    ASSERT_EQ(store_.keep(start_of(kVenue, kEpoch)), Status::Ok);
    const auto receiver = keeper();
    const Hello hello = greeted_by(*receiver);
    EXPECT_EQ(hello.venue, kVenue);
    EXPECT_EQ(hello.epoch, kEpoch);
}

TEST_F(ReplicationGreeting, APrimaryOfAnotherLinkVersionIsRefused) {
    const auto receiver = keeper();
    static_cast<void>(greeted_by(*receiver));
    Hello hello = as(kVenue, kEpoch);
    hello.version = kVersion + 1;
    say(hello);
    settle(*receiver);
    ASSERT_TRUE(receiver->refused());
    EXPECT_EQ(receiver->why(), Verdict::BadVersion);
    EXPECT_EQ(store_.identity(), journal::RunIdentity{});
}

TEST_F(ReplicationGreeting, APrimaryThatNamesNoStartIsNotFollowed) {
    const auto receiver = keeper();
    static_cast<void>(greeted_by(*receiver));
    say(as(kVenue, 0));  // a history and a generation, and no epoch
    say_layout();
    settle(*receiver);
    EXPECT_FALSE(receiver->refused()) << "it is senseless, not another venue";
    EXPECT_FALSE(receiver->following());
    EXPECT_EQ(receiver->stats().failures, 1U);
    EXPECT_EQ(receiver->shards(), 0U);
    EXPECT_EQ(store_.identity(), journal::RunIdentity{});
}

TEST_F(ReplicationGreeting, ALayoutBeforeThePrimarySaysWhoItIsEndsTheLink) {
    const auto receiver = keeper();
    static_cast<void>(greeted_by(*receiver));
    say_layout();
    settle(*receiver);
    EXPECT_FALSE(receiver->refused());
    EXPECT_FALSE(receiver->following());
    EXPECT_EQ(receiver->stats().failures, 1U);
    EXPECT_EQ(receiver->shards(), 0U);
    EXPECT_FALSE(std::filesystem::exists(standby_file(0)));
}

TEST_F(ReplicationGreeting, WhatThePrimarySaysItIsIsKeptBeforeItsLayoutIsTaken) {
    const auto receiver = keeper();
    static_cast<void>(greeted_by(*receiver));
    say(as(kVenue, kEpoch));
    settle(*receiver);
    EXPECT_EQ(store_.identity(), start_of(kVenue, kEpoch));
    EXPECT_EQ(receiver->shards(), 0U);
    EXPECT_FALSE(std::filesystem::exists(standby_file(0)));
    say_layout();
    settle(*receiver);
    EXPECT_EQ(receiver->shards(), 1U);
    EXPECT_FALSE(receiver->refused());
}

// ---- the two ends, each as it starts ----

// ---- answers that wait for the standby (S-44) ----

TEST(ReplicationCommit, TheBoundaryIsWhicheverOfThoseWhoMustHaveItIsBehind) {
    engine::Shard shard;
    ASSERT_EQ(shard.init(Primary::config(1)), Status::Ok);
    // The disk alone, unless told.
    EXPECT_TRUE(shard.commit_needs_disk());
    EXPECT_FALSE(shard.commit_needs_standby());
    shard.note_durable(5);
    shard.note_replicated(3);
    EXPECT_EQ(shard.durable(), 5U);
    EXPECT_EQ(shard.replicated(), 3U);
    EXPECT_EQ(shard.committed(), 5U);

    shard.set_commit_rule(true, true);
    EXPECT_EQ(shard.committed(), 3U);
    shard.note_replicated(9);
    EXPECT_EQ(shard.committed(), 5U);

    shard.set_commit_rule(false, true);
    EXPECT_FALSE(shard.commit_needs_disk());
    EXPECT_TRUE(shard.commit_needs_standby());
    EXPECT_EQ(shard.committed(), 9U);

    shard.set_commit_rule(true, false);
    EXPECT_EQ(shard.committed(), 5U);
}

class ReplicationWaiting : public ReplicationTest {
protected:
    // The primary again, from whatever its directory holds, with answers
    // waiting for the standby.
    void wait_for(WaitFor what, core::Nanos patience = core::Nanos{0}) {
        primary_ = Primary{};
        primary_.wait_for = what;
        primary_.patience = patience;
        ASSERT_EQ(primary_.start(primary_dir_.path()), Status::Ok);
    }
    void expect_committed_is_written() {
        for (std::size_t i = 0; i < 2; ++i) {
            EXPECT_GT(primary_.recorder->written(i), 0U);
            EXPECT_EQ(primary_.shards[i]->replicated(), primary_.recorder->written(i));
            EXPECT_EQ(primary_.shards[i]->committed(), primary_.recorder->written(i));
        }
    }
    void poll_primary(int passes = 3) {
        for (int i = 0; i < passes; ++i) {
            static_cast<void>(primary_.recorder->poll());
            static_cast<void>(primary_.sender->poll());
        }
    }
};

TEST_F(ReplicationWaiting, NothingIsCommittedUntilTheStandbyHasIt) {
    wait_for(WaitFor::Received);
    primary_.trade(300);
    poll_primary();
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(primary_.shards[i]->durable(), primary_.recorder->written(i));
        EXPECT_EQ(primary_.shards[i]->replicated(), 0U);
        EXPECT_EQ(primary_.shards[i]->committed(), 0U) << "on disk here, and nowhere else";
    }
    const auto receiver = standby();
    converse(primary_, *receiver);
    poll_primary();
    expect_committed_is_written();

    // And each further command only once the standby has that one.
    primary_.trade(40);
    const std::uint64_t written = primary_.recorder->written(0);
    poll_primary();
    EXPECT_LT(primary_.shards[0]->committed(), written);
    converse(primary_, *receiver);
    poll_primary();
    expect_committed_is_written();
    EXPECT_FALSE(primary_.sender->alone());
    EXPECT_EQ(primary_.sender->stats().went_alone, 0U);
}

TEST_F(ReplicationWaiting, WithoutTheFlagTheStandbyMarkIsLeftAlone) {
    const auto receiver = standby();
    primary_.trade(200);
    converse(primary_, *receiver);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(primary_.shards[i]->replicated(), 0U);
        EXPECT_EQ(primary_.shards[i]->committed(), primary_.recorder->written(i));
    }
    EXPECT_EQ(primary_.sender->waiting_since(), 0U);
}

TEST_F(ReplicationWaiting, WhatAVenueWasRebuiltFromIsNotWaitedFor) {
    primary_.trade(200);
    wait_for(WaitFor::Disk);
    poll_primary();
    expect_committed_is_written();
    EXPECT_EQ(primary_.sender->waiting_since(), 0U);
}

TEST_F(ReplicationWaiting, WaitingForTheStandbysDiskMeansItsDiskAndReceivedMeansItsFile) {
    for (const WaitFor what : {WaitFor::Disk, WaitFor::Received}) {
        SCOPED_TRACE(what == WaitFor::Disk ? "disk" : "received");
        wait_for(what);
        // The standby syncs once a second, and the clock stands still.
        auto receiver = standby({}, core::Nanos{kSecond});
        primary_.trade(100);
        talk_for(primary_, *receiver, 400);
        const std::uint64_t first = primary_.recorder->written(0);
        ASSERT_EQ(receiver->synced(0), first);
        ASSERT_EQ(primary_.shards[0]->replicated(), first);

        primary_.trade(300);
        talk_for(primary_, *receiver, 400);
        const std::uint64_t written = primary_.recorder->written(0);
        ASSERT_GT(written, first + 50);
        ASSERT_EQ(receiver->written(0), written);
        ASSERT_EQ(receiver->synced(0), first);
        EXPECT_EQ(primary_.shards[0]->replicated(), (what == WaitFor::Disk) ? first : written);

        g_now += kSecond;
        talk_for(primary_, *receiver, 50);
        EXPECT_EQ(primary_.shards[0]->replicated(), written);
        receiver->finish();
    }
}

TEST_F(ReplicationWaiting, AVenueSaysSinceWhenItsCommandsHaveWaited) {
    wait_for(WaitFor::Received);
    poll_primary();
    EXPECT_EQ(primary_.sender->waiting_since(), 0U) << "nothing has been asked of it";

    primary_.trade(50);
    poll_primary();
    const std::uint64_t began = g_now;
    EXPECT_EQ(primary_.sender->waiting_since(), began);

    // More commands, later: the wait is still that of the first.
    g_now += 3 * kSecond;
    primary_.trade(50);
    poll_primary();
    EXPECT_EQ(primary_.sender->waiting_since(), began);

    // With no patience it waits for as long as it takes.
    g_now += 3600 * kSecond;
    poll_primary();
    EXPECT_FALSE(primary_.sender->alone());
    EXPECT_EQ(primary_.shards[0]->committed(), 0U);
    EXPECT_EQ(primary_.sender->waiting_since(), began);

    const auto receiver = standby();
    converse(primary_, *receiver);
    poll_primary();
    EXPECT_EQ(primary_.sender->waiting_since(), 0U);
    expect_committed_is_written();
}

TEST_F(ReplicationWaiting, WithPatienceAVenueGoesOnAloneAndWaitsAgainOnceTheStandbyIsBack) {
    wait_for(WaitFor::Received, core::Nanos{kSecond});
    primary_.trade(100);
    poll_primary();
    g_now += kSecond;  // exactly its patience is not more than its patience
    poll_primary();
    EXPECT_FALSE(primary_.sender->alone());
    EXPECT_EQ(primary_.shards[0]->committed(), 0U);
    EXPECT_NE(primary_.sender->waiting_since(), 0U);

    g_now += 1;
    poll_primary();
    EXPECT_TRUE(primary_.sender->alone());
    EXPECT_EQ(primary_.sender->stats().went_alone, 1U);
    EXPECT_EQ(primary_.sender->waiting_since(), 0U) << "alone, it waits for nobody";
    expect_committed_is_written();

    // Alone, whatever is written may be told at once.
    primary_.trade(100);
    poll_primary();
    expect_committed_is_written();
    g_now += 100 * kSecond;
    poll_primary();
    EXPECT_EQ(primary_.sender->stats().went_alone, 1U);

    // The standby arrives and catches up. From then on it is waited for.
    const auto receiver = standby();
    converse(primary_, *receiver);
    poll_primary();
    EXPECT_FALSE(primary_.sender->alone());
    EXPECT_EQ(primary_.sender->stats().rejoined, 1U);
    expect_same_files();

    primary_.trade(40);
    const std::uint64_t written = primary_.recorder->written(0);
    poll_primary();
    EXPECT_LT(primary_.shards[0]->committed(), written) << "it went on without waiting";
    EXPECT_NE(primary_.sender->waiting_since(), 0U);
    converse(primary_, *receiver);
    poll_primary();
    expect_committed_is_written();
    EXPECT_EQ(primary_.sender->stats().went_alone, 1U);
}

TEST_F(ReplicationWaiting, AStandbyThatIsAttachedButFarBehindIsNotWaitedForYet) {
    wait_for(WaitFor::Received, core::Nanos{kSecond});
    primary_.trade(3 * kMaxDataRecords + 500);
    poll_primary();
    g_now += 2 * kSecond;
    poll_primary();
    ASSERT_TRUE(primary_.sender->alone());

    // Attached, and told to go, but with almost none of it yet.
    const auto receiver = standby();
    for (int i = 0; i < 4000 && !primary_.sender->following(); ++i) {
        talk(primary_, *receiver);
    }
    ASSERT_TRUE(primary_.sender->following());
    ASSERT_LT(primary_.sender->standby_written(0) + primary_.sender->standby_written(1),
              kMaxDataRecords);
    EXPECT_TRUE(primary_.sender->alone());
    primary_.trade(10);
    poll_primary(1);
    EXPECT_EQ(primary_.shards[0]->committed(), primary_.recorder->written(0));

    converse(primary_, *receiver);
    poll_primary();
    EXPECT_FALSE(primary_.sender->alone());
    expect_same_files();
}

TEST_F(ReplicationWaiting, AStandbyThatTookTooLongToCatchUpIsAskedAgain) {
    wait_for(WaitFor::Received, core::Nanos{kSecond});
    primary_.trade(500);
    poll_primary();
    g_now += 2 * kSecond;
    poll_primary();
    ASSERT_TRUE(primary_.sender->alone());

    // It attaches, and is asked to show that it has what there is now.
    const auto receiver = standby();
    for (int i = 0; i < 4000 && !primary_.sender->following(); ++i) {
        talk(primary_, *receiver);
    }
    ASSERT_TRUE(primary_.sender->following());
    // Then it does nothing for two seconds, while the venue trades on:
    // several messages' worth for each shard.
    g_now += 2 * kSecond;
    primary_.trade(6 * kMaxDataRecords);
    poll_primary(1);
    ASSERT_TRUE(primary_.sender->alone());

    // Having what there was two seconds ago is not keeping up. It is
    // waited for again only once it has what there is.
    for (int i = 0; i < 100000 && primary_.sender->alone(); ++i) {
        talk(primary_, *receiver);
    }
    ASSERT_FALSE(primary_.sender->alone());
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(primary_.sender->standby_written(i), primary_.recorder->written(i))
            << "taken back while still behind, shard " << i;
    }
}

TEST_F(ReplicationWaiting, AStandbyThatKeepsUpNeverTriesThePatience) {
    wait_for(WaitFor::Received, core::Nanos{kSecond});
    const auto receiver = standby();
    // Twenty seconds of trading, in steps of a third of a second.
    for (int i = 0; i < 60; ++i) {
        primary_.trade(10);
        poll_primary(1);
        g_now += 300'000'000;
        converse(primary_, *receiver);
        poll_primary(1);
    }
    EXPECT_EQ(primary_.sender->stats().went_alone, 0U);
    EXPECT_FALSE(primary_.sender->alone());
    EXPECT_EQ(primary_.sender->stats().timeouts, 0U);
    expect_committed_is_written();
}

TEST_F(ReplicationWaiting, AStandbyThatAnswersButDoesNotKeepUpTriesThePatienceToo) {
    wait_for(WaitFor::Disk, core::Nanos{kSecond});
    // It takes everything and says so, and after the first batch gets
    // none of it to its disk for a minute.
    const auto receiver = standby({}, core::Nanos{60 * kSecond});
    primary_.trade(20);
    talk_for(primary_, *receiver, 400);
    ASSERT_EQ(receiver->synced(0), primary_.recorder->written(0));

    primary_.trade(100);
    const auto pass = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            g_now += 300'000'000;
            talk_for(primary_, *receiver, 20);
        }
    };
    pass(8);
    EXPECT_TRUE(primary_.sender->following()) << "it never stopped answering";
    EXPECT_EQ(primary_.sender->standby_written(0), primary_.recorder->written(0));
    EXPECT_LT(primary_.sender->standby_synced(0), primary_.recorder->written(0));
    EXPECT_EQ(primary_.sender->stats().went_alone, 1U);
    EXPECT_TRUE(primary_.sender->alone());
    expect_committed_is_written();

    // Attached all along, and still not waited for: it has not shown that
    // it can get anything to its disk in time.
    pass(20);
    EXPECT_TRUE(primary_.sender->alone());
    EXPECT_EQ(primary_.sender->stats().rejoined, 0U);

    // Its minute comes round, and it is level again.
    pass(190);
    EXPECT_EQ(primary_.sender->standby_synced(0), primary_.recorder->written(0));
    EXPECT_FALSE(primary_.sender->alone());
    EXPECT_EQ(primary_.sender->stats().rejoined, 1U);
    EXPECT_EQ(primary_.sender->stats().went_alone, 1U);
    EXPECT_EQ(primary_.sender->stats().timeouts, 0U);
}

TEST_F(ReplicationWaiting, AStandbyThatComesBackWithLessDoesNotTakeTheMarkBack) {
    wait_for(WaitFor::Received);
    auto receiver = standby();
    primary_.trade(600);
    converse(primary_, *receiver);
    poll_primary();
    expect_committed_is_written();
    const std::uint64_t told = primary_.shards[0]->committed();
    receiver.reset();
    g_now += 10 * kSecond;
    poll_primary();
    ASSERT_FALSE(primary_.sender->following());
    EXPECT_EQ(primary_.shards[0]->committed(), told);

    // Another standby, with an empty disk. Everyone has already been told
    // about `told` commands, and that cannot be taken back.
    test::TempDir empty;
    ASSERT_TRUE(empty.ok());
    ReceiverConfig config;
    config.primary = primary_.endpoint;
    config.directory = empty.path();
    config.sync_interval = core::Nanos{0};
    config.clock = test_clock;
    config.allow_unmanaged = true;
    Receiver second;
    ASSERT_EQ(second.init(config), Status::Ok);
    for (int i = 0; i < 4000 && !primary_.sender->following(); ++i) {
        talk(primary_, second);
        EXPECT_EQ(primary_.shards[0]->committed(), told);
    }
    ASSERT_TRUE(primary_.sender->following());
    primary_.trade(30);
    converse(primary_, second);
    poll_primary();
    expect_committed_is_written();
    EXPECT_GT(primary_.shards[0]->committed(), told);
}

TEST_F(ReplicationWaiting, AStandbySaysWhatIsOnItsDiskAsSoonAsItIsToldToGo) {
    wait_for(WaitFor::Disk);
    auto receiver = standby();
    primary_.trade(300);
    converse(primary_, *receiver);
    receiver->finish();
    receiver.reset();
    // The primary stops and starts again. Nothing new is written, so the
    // standby has no news: but the primary must still hear where it is.
    wait_for(WaitFor::Disk);
    receiver = standby();
    talk_for(primary_, *receiver, 400);
    ASSERT_TRUE(primary_.sender->following());
    EXPECT_EQ(receiver->stats().syncs, 2U) << "what it found, it must make sure of, once";
    EXPECT_EQ(receiver->stats().records, 0U);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(primary_.sender->standby_synced(i), primary_.recorder->written(i));
        EXPECT_EQ(primary_.sender->standby_written(i), primary_.recorder->written(i));
    }
}

TEST(ReplicationConfig, ASenderRejectsWhatItCannotWorkWith) {
    test::TempDir dir;
    Primary primary;
    ASSERT_EQ(primary.start(dir.path()), Status::Ok);
    const auto init_with = [&primary, &dir](auto&& change) {
        SenderConfig config;
        config.listen = {net::kLoopback, 0};
        config.directory = dir.path();
        config.shards = primary.ids;
        config.recorder = primary.recorder.get();
        change(config);
        return std::make_unique<Sender>()->init(config);
    };
    const std::array<core::ShardId, 1> one{core::ShardId{2}};
    const std::array<core::ShardId, 2> others{core::ShardId{2}, core::ShardId{9}};
    EXPECT_EQ(init_with([](SenderConfig&) {}), Status::Ok);
    EXPECT_EQ(init_with([](SenderConfig& c) { c.recorder = nullptr; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](SenderConfig& c) { c.shards = {}; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([&](SenderConfig& c) { c.shards = one; }), Status::InvalidArgument)
        << "not the recorder's shards";
    EXPECT_NE(init_with([&](SenderConfig& c) { c.shards = others; }), Status::Ok)
        << "a shard with no journal";
    EXPECT_NE(init_with([](SenderConfig& c) { c.directory = "/no/such/place"; }), Status::Ok);
    EXPECT_EQ(init_with([](SenderConfig& c) { c.timeout = c.heartbeat; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](SenderConfig& c) { c.heartbeat = core::Nanos{0}; }),
              Status::InvalidArgument);
    // A venue with an identity names a start: a generation and an epoch.
    const wire::VenueId venue{.history_high = 1, .history_low = 2, .generation = 3};
    EXPECT_EQ(init_with([&](SenderConfig& c) {
                  c.venue = venue;
                  c.epoch = 9;
              }),
              Status::Ok);
    EXPECT_EQ(init_with([&](SenderConfig& c) { c.venue = venue; }), Status::InvalidArgument)
        << "no epoch";
    EXPECT_EQ(init_with([&](SenderConfig& c) {
                  c.venue = venue;
                  c.venue.generation = 0;
                  c.epoch = 9;
              }),
              Status::InvalidArgument)
        << "no generation";
    EXPECT_EQ(init_with([](SenderConfig& c) { c.venue.generation = 3; }),
              Status::InvalidArgument)
        << "a generation of no history";
    EXPECT_EQ(init_with([](SenderConfig& c) { c.epoch = 9; }), Status::Ok)
        << "a venue with no identity still has an epoch";
}

TEST(ReplicationConfig, ASenderThatAnswersWaitForNeedsTheShardsAndTheirSayso) {
    test::TempDir dir;
    Primary primary;
    primary.wait_for = WaitFor::Received;
    ASSERT_EQ(primary.start(dir.path()), Status::Ok);
    // A shard that does not wait for a standby, among those that do.
    engine::Shard other;
    ASSERT_EQ(other.init(Primary::config(7)), Status::Ok);
    const std::array<engine::Shard*, 2> mixed{primary.pointers[0], &other};
    const std::array<engine::Shard*, 2> missing{primary.pointers[0], nullptr};
    const auto init_with = [&primary, &dir](auto&& change) {
        SenderConfig config;
        config.listen = {net::kLoopback, 0};
        config.directory = dir.path();
        config.shards = primary.ids;
        config.recorder = primary.recorder.get();
        config.wait_for = WaitFor::Disk;
        config.commit = primary.pointers;
        change(config);
        return std::make_unique<Sender>()->init(config);
    };
    EXPECT_EQ(init_with([](SenderConfig&) {}), Status::Ok);
    EXPECT_EQ(init_with([](SenderConfig& c) { c.commit = {}; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](SenderConfig& c) { c.commit = c.commit.first(1); }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([&](SenderConfig& c) { c.commit = missing; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([&](SenderConfig& c) { c.commit = mixed; }), Status::InvalidArgument)
        << "nothing would hold that shard's answers back";
    // And one that waits for nothing does not look at them.
    EXPECT_EQ(init_with([](SenderConfig& c) {
                  c.wait_for = WaitFor::Nothing;
                  c.commit = {};
              }),
              Status::Ok);
}

TEST(ReplicationConfig, AReceiverRejectsWhatItCannotWorkWith) {
    test::TempDir dir;
    const auto init_with = [&dir](auto&& change) {
        ReceiverConfig config;
        config.primary = {net::kLoopback, 9};
        config.directory = dir.path();
        change(config);
        return std::make_unique<Receiver>()->init(config);
    };
    EXPECT_EQ(init_with([](ReceiverConfig&) {}), Status::Ok);
    EXPECT_EQ(init_with([](ReceiverConfig& c) { c.primary.port = 0; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ReceiverConfig& c) { c.directory = {}; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ReceiverConfig& c) { c.directory = "/no/such/place"; }),
              Status::NotFound);
    EXPECT_EQ(init_with([](ReceiverConfig& c) { c.retry = core::Nanos{0}; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ReceiverConfig& c) { c.timeout = c.heartbeat; }),
              Status::InvalidArgument);
    // A store that owns nothing cannot keep anything.
    journal::IdentityStore store;
    EXPECT_EQ(init_with([&](ReceiverConfig& c) { c.identity = &store; }),
              Status::InvalidArgument);
    ASSERT_EQ(store.begin(dir.path().c_str(), journal::IdentityMode::Standby), Status::Ok);
    EXPECT_EQ(init_with([&](ReceiverConfig& c) { c.identity = &store; }), Status::Ok);
}

TEST(ReplicationLink, AMessageIsCutOutOnlyWhenAllOfItIsThere) {
    Ack ack;
    ack.written = 7;
    std::array<std::byte, 64> bytes{};
    std::memcpy(bytes.data(), &ack, sizeof(ack));
    EXPECT_EQ(next_frame(std::span{bytes}.first(4)).state, Frame::State::Partial);
    EXPECT_EQ(next_frame(std::span{bytes}.first(sizeof(ack) - 1)).state, Frame::State::Partial);
    const Frame whole = next_frame(bytes);
    ASSERT_EQ(whole.state, Frame::State::Whole);
    EXPECT_EQ(whole.bytes.size(), sizeof(ack));
    Ack back;
    ASSERT_TRUE(unpack(whole, back));
    EXPECT_EQ(back.written, 7U);
    Data too_long;
    EXPECT_FALSE(unpack(whole, too_long) && sizeof(Data) > sizeof(Ack));

    Head head;
    head.length = 4;  // shorter than itself
    std::memcpy(bytes.data(), &head, sizeof(head));
    EXPECT_EQ(next_frame(bytes).state, Frame::State::Bad);
    head.length = static_cast<std::uint32_t>(kMaxMessageBytes + 1);
    std::memcpy(bytes.data(), &head, sizeof(head));
    EXPECT_EQ(next_frame(bytes).state, Frame::State::Bad);
    head.length = 8;
    head.type = static_cast<Type>(0);
    std::memcpy(bytes.data(), &head, sizeof(head));
    EXPECT_EQ(next_frame(bytes).state, Frame::State::Bad);
    head.type = static_cast<Type>(8);
    std::memcpy(bytes.data(), &head, sizeof(head));
    EXPECT_EQ(next_frame(bytes).state, Frame::State::Bad);
}

TEST(ReplicationLink, AHelloNamesAVenueAndAStartOfIt) {
    // Link version 2. The first sixteen bytes are those of version 1.
    EXPECT_EQ(kVersion, 2U);
    EXPECT_EQ(sizeof(Preamble), 16U);
    EXPECT_EQ(sizeof(Hello), 48U);
    EXPECT_EQ(offsetof(Hello, magic), offsetof(Preamble, magic));
    EXPECT_EQ(offsetof(Hello, version), offsetof(Preamble, version));
    EXPECT_EQ(offsetof(Hello, venue), 16U);
    EXPECT_EQ(offsetof(Hello, epoch), 40U);
    EXPECT_EQ(kVerdictCount, 9U);
    EXPECT_EQ(std::to_underlying(Verdict::WrongHistory), 5);
    EXPECT_EQ(std::to_underlying(Verdict::Stale), 6);
    EXPECT_EQ(std::to_underlying(Verdict::Twin), 7);
}

TEST(ReplicationLink, VerdictsHaveNames) {
    EXPECT_EQ(to_string(Verdict::Go), "Go");
    EXPECT_EQ(to_string(Verdict::BadVersion), "BadVersion");
    EXPECT_EQ(to_string(Verdict::Diverged), "Diverged");
    EXPECT_EQ(to_string(Verdict::Ahead), "Ahead");
    EXPECT_EQ(to_string(Verdict::UnknownShard), "UnknownShard");
    EXPECT_EQ(to_string(Verdict::WrongHistory), "WrongHistory");
    EXPECT_EQ(to_string(Verdict::Stale), "Stale");
    EXPECT_EQ(to_string(Verdict::Twin), "Twin");
    EXPECT_EQ(to_string(Verdict::Unmanaged), "Unmanaged");
    EXPECT_EQ(to_string(static_cast<Verdict>(77)), "Unknown");
}

}  // namespace
}  // namespace planck::replication
