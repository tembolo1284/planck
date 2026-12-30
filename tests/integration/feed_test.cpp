#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include <unistd.h>

#include "planck/engine/shard.hpp"
#include "planck/feed/publisher.hpp"
#include "planck/feed/receiver.hpp"
#include "planck/recovery/book_image.hpp"
#include "planck/recovery/service.hpp"
#include "support/feed_auditor.hpp"
#include "support/fixtures.hpp"
#include "support/shard_harness.hpp"

namespace planck::feed {
namespace {

using core::Side;
using core::Status;
using test::new_order;

// What a subscriber was handed, in the order it was handed.
struct Delivered {
    std::vector<std::uint64_t> sequences;
    std::vector<wire::MsgType> types;

    void operator()(std::uint64_t sequence, std::span<const std::byte> message) noexcept {
        sequences.push_back(sequence);
        types.push_back(wire::next_frame(message).type);
    }

    // True if the sequences are exactly first, first+1, ... with none
    // missing, repeated or out of order.
    [[nodiscard]] bool contiguous_from(std::uint64_t first) const {
        for (std::size_t i = 0; i < sequences.size(); ++i) {
            if (sequences[i] != first + i) {
                return false;
            }
        }
        return true;
    }
};

// One shard and a publisher on the test's own thread. The stream is sent to
// `tap_`, a plain UDP socket the test reads itself. That puts the test in
// the position of the network: it decides which datagrams a Receiver gets to
// see, which is how packet loss is simulated without any test hooks in the
// production code.
class FeedTest : public ::testing::Test {
protected:
    void SetUp() override { start({}); }

    void start(PublisherConfig config) {
        shard_ = std::make_unique<engine::Shard>();
        engine::ShardConfig shard_config = test::small_shard();
        shard_config.journal_ring_capacity = journal_ring_;
        ASSERT_EQ(shard_->init(shard_config), Status::Ok);
        pointers_ = {shard_.get()};

        tap_ = net::Socket{};
        ASSERT_EQ(net::udp_open_receiver({net::kLoopback, 0}, tap_), Status::Ok);
        ASSERT_EQ(tap_.local_endpoint(tap_endpoint_), Status::Ok);

        destinations_ = {tap_endpoint_};
        config.shards = pointers_;
        config.destinations = destinations_;
        config.retransmit_listen = {net::kLoopback, 0};
        config.idle = engine::IdlePolicy::Yield;
        publisher_ = std::make_unique<Publisher>();
        ASSERT_EQ(publisher_->init(config), Status::Ok);
        ASSERT_EQ(publisher_->retransmit_endpoint(server_), Status::Ok);
        tap_messages_ = 0;
        tap_heartbeats_ = 0;
    }

    // Enter `count` resting orders, which produces `count` MdAddOrder events,
    // and publish them.
    void publish_adds(std::uint32_t count) {
        for (std::uint32_t i = 0; i < count; ++i) {
            ASSERT_TRUE(shard_->commands().try_push(
                new_order(1, 3, Side::Buy, 950 - static_cast<std::int32_t>(i % 20), 1, next_id_++)));
        }
        while (shard_->poll() != 0) {
        }
        // One pass publishes a bounded number of events, so keep going until
        // the ring is empty.
        while (publisher_->poll() != 0) {
        }
    }

    // Replay more market events than the shard's market ring holds, the way
    // a restart does: on this thread, with no recorder and no replication
    // sender running, and with the publisher given a turn whenever the
    // shard has to wait for room. Orders cross in pairs, so the book stays
    // small however long the replay is.
    void replay_past_the_market_ring() {
        const std::uint64_t ring = test::small_shard().market_ring_capacity;
        const std::uint64_t commands = ring + (ring / 2);
        // A wait the publisher cannot end in this many turns never ends.
        const std::uint32_t patience = 1000;
        for (std::uint64_t i = 0; i < commands; ++i) {
            const bool buy = (i % 2) == 0;
            const std::uint16_t session = buy ? 1 : 2;
            const Side side = buy ? Side::Buy : Side::Sell;
            const engine::Command command = new_order(session, 3, side, 950, 1, next_id_++);
            std::uint32_t waited = 0;
            while (!shard_->try_replay(command, 1000 + i)) {
                static_cast<void>(publisher_->poll());
                ++waited;
                ASSERT_LT(waited, patience)
                    << "replay stuck at command " << i
                    << ": its events are held for a commit mark that nothing moves";
            }
        }
        std::uint32_t waited = 0;
        while (!shard_->try_finish()) {
            static_cast<void>(publisher_->poll());
            ++waited;
            ASSERT_LT(waited, patience);
        }
        while (publisher_->poll() != 0) {
        }
        EXPECT_EQ(shard_->sequence(), commands);
        EXPECT_GE(publisher_->stats().messages, commands)
            << "replayed events were held back";
        std::uint64_t left = 0;
        shard_->market().drain(1U << 20,
                               [&left](const engine::MarketEvent&) noexcept { ++left; });
        EXPECT_EQ(left, 0U) << "replayed events were left in the ring";
    }

    // Every datagram the publisher has put on the live stream since the last
    // call. Loopback delivery is quick but not instant, and on a busy machine
    // it can trail the send by milliseconds. So this does not guess how long
    // to wait: it reads until the tap has seen every message and heartbeat
    // the publisher says it has sent.
    std::vector<std::vector<std::byte>> captured() {
        const auto all_here = [this] {
            return tap_messages_ == (publisher_->next_sequence(0) - 1) &&
                   tap_heartbeats_ == publisher_->stats().heartbeats;
        };
        std::vector<std::vector<std::byte>> datagrams;
        std::array<std::byte, wire::kMaxDatagramSize> buffer{};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!all_here() && std::chrono::steady_clock::now() < deadline) {
            net::Endpoint from;
            const net::IoResult result = tap_.receive_from(buffer, from);
            if (result.status != Status::Ok) {
                ::usleep(50);
                continue;
            }
            datagrams.emplace_back(buffer.begin(), buffer.begin() + static_cast<long>(result.bytes));
            const wire::PacketHeader header = header_of(datagrams.back());
            tap_messages_ += header.count;
            tap_heartbeats_ += (header.count == 0) ? 1U : 0U;
        }
        EXPECT_TRUE(all_here()) << "the tap saw " << tap_messages_ << " messages and "
                                << tap_heartbeats_ << " heartbeats, fewer than were sent";
        return datagrams;
    }

    // The header of a datagram, or one that says nothing if the datagram is
    // too short to have one.
    static wire::PacketHeader header_of(const std::vector<std::byte>& datagram) {
        wire::PacketHeader header;
        if (datagram.size() >= sizeof(header)) {
            std::memcpy(&header, datagram.data(), sizeof(header));
        }
        return header;
    }

    // One history at generation `n`, and the publisher's settings for a
    // venue that is that start.
    static wire::VenueId generation(std::uint64_t n) {
        return {.history_high = 0xA1A2'A3A4'A5A6'A7A8, .history_low = 0xB1B2'B3B4'B5B6'B7B8,
                .generation = n};
    }
    static PublisherConfig venue_at(std::uint64_t n, std::uint64_t epoch) {
        PublisherConfig config;
        config.venue = generation(n);
        config.epoch = epoch;
        return config;
    }

    // The datagram as another venue, or another start of this one, would
    // have sent it. `sequence` of 0 leaves its place in the stream alone.
    static std::vector<std::byte> stamped(std::vector<std::byte> datagram,
                                          const wire::VenueId& venue, std::uint64_t epoch,
                                          std::uint64_t sequence = 0) {
        wire::PacketHeader header = header_of(datagram);
        header.venue = venue;
        header.epoch = epoch;
        if (sequence != 0) {
            header.sequence = sequence;
        }
        std::memcpy(datagram.data(), &header, sizeof(header));
        return datagram;
    }

    // A receiver that listens on a port nobody sends to. The test feeds it
    // datagrams by hand, and it talks to the real publisher for recovery.
    void init_receiver(Receiver& receiver, bool from_start = false, bool with_server = true) {
        ReceiverConfig config;
        config.listen = {net::kLoopback, 0};
        config.stream_id = 2;  // small_shard() is shard 2
        config.from_start = from_start;
        config.follows = follows_;
        if (with_server) {
            config.retransmit_server = server_;
        }
        ASSERT_EQ(receiver.init(config), Status::Ok);
    }

    // Let the receiver and publisher talk until the receiver has caught up
    // to `target` or stops making progress.
    void recover(Receiver& receiver, Delivered& delivered, std::uint64_t target) {
        for (int round = 0; round < 20'000 && receiver.next_sequence() < target; ++round) {
            static_cast<void>(receiver.poll(delivered));
            static_cast<void>(publisher_->poll());
            ::usleep(20);
        }
    }

    std::unique_ptr<engine::Shard> shard_;
    std::array<engine::Shard*, 1> pointers_{};
    std::array<net::Endpoint, 1> destinations_{};
    std::unique_ptr<Publisher> publisher_;
    net::Socket tap_;
    net::Endpoint tap_endpoint_{};
    net::Endpoint server_{};
    std::uint64_t next_id_ = 1;
    // Not zero: the shard journals. Nothing here records the journal, so a
    // test that wants a command to be durable says so itself.
    std::uint32_t journal_ring_ = 0;
    // What captured() has read off the tap so far.
    std::uint64_t tap_messages_ = 0;
    std::uint64_t tap_heartbeats_ = 0;
    // What a receiver made here is told to believe. The publisher of most
    // tests has no identity, so an unmanaged venue is allowed unless a test
    // says otherwise.
    wire::Following follows_{.allow_unmanaged = true};
};

TEST(PublisherConfigTest, RejectsBadConfigurations) {
    auto shard = std::make_unique<engine::Shard>();
    ASSERT_EQ(shard->init(test::small_shard()), Status::Ok);
    engine::Shard* const shards[] = {shard.get()};
    const net::Endpoint one[] = {{net::kLoopback, 40000}};
    const net::Endpoint two[] = {{net::kLoopback, 40000}, {net::kLoopback, 40001}};

    const auto init_with = [&](auto change) {
        PublisherConfig config;
        config.shards = shards;
        config.destinations = one;
        change(config);
        Publisher publisher;
        const Status status = publisher.init(config);
        EXPECT_FALSE(publisher.initialised());
        return status;
    };
    EXPECT_EQ(init_with([](PublisherConfig& c) { c.shards = {}; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([&](PublisherConfig& c) { c.destinations = two; }), Status::InvalidArgument)
        << "one destination per shard";
    EXPECT_EQ(init_with([](PublisherConfig& c) { c.history_messages = 1000; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](PublisherConfig& c) { c.history_messages = 16; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](PublisherConfig& c) { c.hold_until_durable = true; }),
              Status::InvalidArgument)
        << "waiting for the disk, on a shard that has none";
    EXPECT_EQ(init_with([](PublisherConfig& c) { c.heartbeat_interval = core::Nanos{0}; }),
              Status::InvalidArgument);

    EXPECT_EQ(init_with([](PublisherConfig& c) { c.retransmit_per_address = 0; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](PublisherConfig& c) { c.retransmit_per_second = 0; }),
              Status::InvalidArgument);

    Tee ready;
    std::vector<FeedRecord> storage(64);
    ASSERT_EQ(ready.init(storage), Status::Ok);
    Tee never_set_up;
    Tee* const two_tees[] = {&ready, &ready};
    Tee* const no_tee[] = {nullptr};
    Tee* const raw_tee[] = {&never_set_up};
    EXPECT_EQ(init_with([&](PublisherConfig& c) { c.tee = two_tees; }), Status::InvalidArgument)
        << "one tee per shard, or none";
    EXPECT_EQ(init_with([&](PublisherConfig& c) { c.tee = no_tee; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([&](PublisherConfig& c) { c.tee = raw_tee; }), Status::InvalidArgument)
        << "a ring with no storage";
}

TEST_F(FeedTest, EveryEventGoesOutNumberedFromOne) {
    publish_adds(5);
    const auto datagrams = captured();
    ASSERT_FALSE(datagrams.empty());

    Receiver receiver;
    init_receiver(receiver);
    Delivered delivered;
    for (const auto& datagram : datagrams) {
        static_cast<void>(receiver.ingest(datagram, delivered));
    }
    ASSERT_EQ(delivered.sequences.size(), 5U);
    EXPECT_TRUE(delivered.contiguous_from(1));
    for (const wire::MsgType type : delivered.types) {
        EXPECT_EQ(type, wire::MsgType::MdAddOrder);
    }
    EXPECT_EQ(header_of(datagrams[0]).sequence, 1U);
    EXPECT_EQ(header_of(datagrams[0]).stream_id, 2);
    EXPECT_EQ(publisher_->next_sequence(0), 6U);
    EXPECT_EQ(publisher_->stats().messages, 5U);
}

TEST_F(FeedTest, WithAStandbyToWaitForNothingIsPublishedBeforeTheStandbyHasItsCommand) {
    journal_ring_ = 1U << 10;
    PublisherConfig config;
    config.hold_until_durable = true;
    start(config);
    // The standby alone decides: this venue's disk is not waited for.
    shard_->set_commit_rule(false, true);

    publish_adds(3);
    shard_->note_durable(shard_->sequence());
    while (publisher_->poll() != 0) {
    }
    EXPECT_EQ(publisher_->stats().messages, 0U) << "published before the standby had it";

    shard_->note_replicated(shard_->sequence() - 1);
    while (publisher_->poll() != 0) {
    }
    EXPECT_EQ(publisher_->stats().messages, 2U);

    shard_->note_replicated(shard_->sequence());
    while (publisher_->poll() != 0) {
    }
    EXPECT_EQ(publisher_->stats().messages, 3U);
}

// F-45. A venue started with --durable replays its journal before its
// recorder starts. The replayed stream must not wait for that recorder.
TEST_F(FeedTest, WithHoldingAReplayIsPublishedWithNoRecorderRunning) {
    journal_ring_ = 1U << 10;
    PublisherConfig config;
    config.hold_until_durable = true;
    start(config);

    replay_past_the_market_ring();
}

// F-45, for --wait-for-standby: nor for a replication sender.
TEST_F(FeedTest, WithAStandbyToWaitForAReplayIsPublishedWithNoSenderRunning) {
    journal_ring_ = 1U << 10;
    PublisherConfig config;
    config.hold_until_durable = true;
    start(config);
    shard_->set_commit_rule(false, true);

    replay_past_the_market_ring();
}

TEST_F(FeedTest, WithHoldingNothingIsPublishedBeforeItsCommandIsOnDisk) {
    journal_ring_ = 1U << 10;
    PublisherConfig config;
    config.hold_until_durable = true;
    start(config);

    publish_adds(3);
    EXPECT_EQ(publisher_->stats().messages, 0U) << "published before the disk had it";
    EXPECT_EQ(publisher_->next_sequence(0), 1U);

    // The disk has all but the last command.
    shard_->note_durable(shard_->sequence() - 1);
    while (publisher_->poll() != 0) {
    }
    EXPECT_EQ(publisher_->stats().messages, 2U);

    shard_->note_durable(shard_->sequence());
    while (publisher_->poll() != 0) {
    }
    EXPECT_EQ(publisher_->stats().messages, 3U);

    // Held and then sent is still in order and numbered from one.
    Receiver receiver;
    init_receiver(receiver);
    Delivered delivered;
    for (const auto& datagram : captured()) {
        static_cast<void>(receiver.ingest(datagram, delivered));
    }
    ASSERT_EQ(delivered.sequences.size(), 3U);
    EXPECT_TRUE(delivered.contiguous_from(1));
}

TEST_F(FeedTest, PacksManyMessagesPerDatagramWithoutSplittingAny) {
    publish_adds(200);  // 200 x 32 bytes will not fit in one 1400-byte datagram
    const auto datagrams = captured();
    ASSERT_GT(datagrams.size(), 1U);
    EXPECT_LT(datagrams.size(), 20U) << "barely batching at all";

    std::uint64_t expected = 1;
    for (const auto& datagram : datagrams) {
        const wire::PacketHeader header = header_of(datagram);
        ASSERT_LE(datagram.size(), wire::kMaxDatagramSize);
        ASSERT_EQ(header.sequence, expected);
        ASSERT_EQ(datagram.size(), sizeof(header) + header.count * sizeof(wire::MdAddOrder))
            << "a datagram must hold whole messages only";
        expected += header.count;
    }
    EXPECT_EQ(expected, 201U);
}

TEST_F(FeedTest, QuietStreamSendsHeartbeats) {
    PublisherConfig config;
    config.heartbeat_interval = core::Nanos{100'000'000};
    start(config);
    publish_adds(3);
    static_cast<void>(captured());

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    static_cast<void>(publisher_->poll());
    // An immediate second pass has not been quiet for long enough to send
    // another one.
    static_cast<void>(publisher_->poll());
    EXPECT_EQ(publisher_->stats().heartbeats, 1U);

    const auto datagrams = captured();
    ASSERT_EQ(datagrams.size(), 1U);
    const wire::PacketHeader header = header_of(datagrams[0]);
    EXPECT_EQ(datagrams[0].size(), sizeof(header));
    EXPECT_EQ(header.count, 0);
    EXPECT_EQ(header.sequence, 4U) << "a heartbeat carries the next sequence to be used";
}

// Wire version 5: every datagram names the venue and the start that sent
// it. Data, heartbeats and retransmissions are all written by one function,
// and each is checked here because a subscriber checks each.
TEST_F(FeedTest, EveryDatagramNamesTheVenueAndItsStart) {
    const wire::VenueId venue{.history_high = 0x0102'0304'0506'0708,
                              .history_low = 0x1112'1314'1516'1718,
                              .generation = 9};
    const std::uint64_t epoch = 0x7766'5544'3322'1101;
    PublisherConfig config;
    config.heartbeat_interval = core::Nanos{100'000'000};
    config.venue = venue;
    config.epoch = epoch;
    start(config);

    publish_adds(3);
    auto datagrams = captured();
    ASSERT_FALSE(datagrams.empty());
    for (const auto& datagram : datagrams) {
        const wire::PacketHeader header = header_of(datagram);
        EXPECT_NE(header.count, 0);
        EXPECT_EQ(header.venue, venue);
        EXPECT_EQ(header.epoch, epoch);
        EXPECT_EQ(header.version, wire::kProtocolVersion);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    static_cast<void>(publisher_->poll());
    datagrams = captured();
    ASSERT_EQ(datagrams.size(), 1U);
    const wire::PacketHeader heartbeat = header_of(datagrams[0]);
    EXPECT_EQ(heartbeat.count, 0);
    EXPECT_EQ(heartbeat.venue, venue) << "a heartbeat names the venue too";
    EXPECT_EQ(heartbeat.epoch, epoch);

    net::Socket asker;
    ASSERT_EQ(net::udp_open_receiver({net::kLoopback, 0}, asker), Status::Ok);
    const wire::PacketHeader request{.sequence = 1, .count = 3, .stream_id = 2, .reserved = 0};
    std::array<std::byte, sizeof(request)> bytes{};
    std::memcpy(bytes.data(), &request, sizeof(request));
    ASSERT_EQ(asker.send_to(bytes, server_).status, Status::Ok);
    std::array<std::byte, wire::kMaxDatagramSize> buffer{};
    net::Endpoint from;
    net::IoResult reply;
    for (int round = 0; round < 2000; ++round) {
        static_cast<void>(publisher_->poll());
        reply = asker.receive_from(buffer, from);
        if (reply.status == Status::Ok) {
            break;
        }
        ::usleep(50);
    }
    ASSERT_EQ(reply.status, Status::Ok);
    ASSERT_GE(reply.bytes, sizeof(wire::PacketHeader));
    wire::PacketHeader resent;
    std::memcpy(&resent, buffer.data(), sizeof(resent));
    EXPECT_EQ(resent.sequence, 1U);
    EXPECT_EQ(resent.count, 3);
    EXPECT_EQ(resent.venue, venue) << "a retransmission names the venue too";
    EXPECT_EQ(resent.epoch, epoch);
}

TEST_F(FeedTest, APublisherGivenNoIdentityNamesNone) {
    publish_adds(3);
    const auto datagrams = captured();
    ASSERT_FALSE(datagrams.empty());
    for (const auto& datagram : datagrams) {
        const wire::PacketHeader header = header_of(datagram);
        EXPECT_EQ(header.venue, wire::VenueId{});
        EXPECT_EQ(header.epoch, 0U);
    }
}

// The consumers' rules of wire version 5 (docs/wire_v5.md), as a feed
// subscriber keeps them. The rules themselves are wire::Following and have
// their own tests. These are about what the receiver does with each answer.
TEST_F(FeedTest, AnUnmanagedVenueIsHeardOnlyByAReceiverToldToAllowOne) {
    publish_adds(3);
    const auto datagrams = captured();
    ASSERT_FALSE(datagrams.empty());

    follows_ = {};
    Receiver strict;
    init_receiver(strict);
    Delivered nothing;
    for (const auto& datagram : datagrams) {
        EXPECT_EQ(strict.ingest(datagram, nothing), 0U);
    }
    EXPECT_TRUE(nothing.sequences.empty());
    EXPECT_EQ(strict.stats().unmanaged_venue, datagrams.size());
    EXPECT_EQ(strict.stats().datagrams, 0U);
    EXPECT_EQ(strict.next_sequence(), 0U) << "it has no place in a stream it does not believe";
    EXPECT_FALSE(strict.following().started);

    follows_ = {.allow_unmanaged = true};
    Receiver lab;
    init_receiver(lab);
    Delivered delivered;
    for (const auto& datagram : datagrams) {
        static_cast<void>(lab.ingest(datagram, delivered));
    }
    EXPECT_EQ(delivered.sequences.size(), 3U);
    EXPECT_EQ(lab.stats().unmanaged_venue, 0U);
    EXPECT_TRUE(lab.following().started);
}

TEST_F(FeedTest, TheFirstVenueHeardIsFollowedAndNoOtherIsBelieved) {
    start(venue_at(3, 100));
    publish_adds(3);
    const auto first = captured();
    publish_adds(2);
    const auto second = captured();
    ASSERT_EQ(first.size(), 1U);
    ASSERT_EQ(second.size(), 1U);

    follows_ = {};
    Receiver receiver;
    init_receiver(receiver);
    Delivered delivered;
    EXPECT_EQ(receiver.ingest(first[0], delivered), 3U);
    EXPECT_EQ(receiver.following().venue, generation(3));
    EXPECT_EQ(receiver.following().epoch, 100U);
    const wire::Following followed = receiver.following();

    // The next datagram of the stream, as sent by everyone it might be
    // mistaken for.
    wire::VenueId elsewhere = generation(3);
    elsewhere.history_low ^= 1;
    EXPECT_EQ(receiver.ingest(stamped(second[0], elsewhere, 100), delivered), 0U);
    EXPECT_EQ(receiver.stats().wrong_venue, 1U);
    EXPECT_EQ(receiver.ingest(stamped(second[0], generation(2), 55), delivered), 0U);
    EXPECT_EQ(receiver.stats().stale_venue, 1U) << "the venue that was replaced";
    EXPECT_EQ(receiver.ingest(stamped(second[0], generation(3), 101), delivered), 0U);
    EXPECT_EQ(receiver.stats().twin_venue, 1U) << "a second start from a copy of the files";
    EXPECT_EQ(receiver.ingest(stamped(second[0], wire::VenueId{}, 100), delivered), 0U);
    EXPECT_EQ(receiver.stats().wrong_venue, 2U) << "an unmanaged venue is not this history";
    // One of them far ahead in its own stream. It must not be able to make
    // the receiver think it has missed anything.
    EXPECT_EQ(receiver.ingest(stamped(second[0], generation(3), 101, 9000), delivered), 0U);
    EXPECT_EQ(receiver.stats().twin_venue, 2U);
    EXPECT_FALSE(receiver.recovering()) << "a venue that is not followed opened a gap";

    EXPECT_EQ(delivered.sequences.size(), 3U);
    EXPECT_EQ(receiver.next_sequence(), 4U);
    EXPECT_EQ(receiver.stats().datagrams, 1U);
    EXPECT_EQ(receiver.following(), followed) << "a refusal changed what is followed";

    // And the venue it follows is still heard.
    EXPECT_EQ(receiver.ingest(second[0], delivered), 2U);
    EXPECT_TRUE(delivered.contiguous_from(1));
    EXPECT_EQ(receiver.next_sequence(), 6U);
    EXPECT_EQ(receiver.stats().venue_restarts, 0U);
    EXPECT_FALSE(receiver.stale());
}

TEST_F(FeedTest, AReceiverHeldToAHistoryRefusesTheOthersFromItsFirstDatagram) {
    start(venue_at(4, 100));
    publish_adds(3);
    const auto datagrams = captured();
    ASSERT_EQ(datagrams.size(), 1U);
    wire::VenueId elsewhere = generation(4);
    elsewhere.history_high ^= 1;

    // Told the history and nothing more.
    follows_ = {.venue = generation(0)};
    Receiver told;
    init_receiver(told);
    Delivered delivered;
    EXPECT_EQ(told.ingest(stamped(datagrams[0], elsewhere, 100), delivered), 0U);
    EXPECT_EQ(told.stats().wrong_venue, 1U);
    EXPECT_FALSE(told.following().started);
    EXPECT_EQ(told.ingest(datagrams[0], delivered), 3U);
    EXPECT_EQ(told.following().venue, generation(4));

    // One that kept the start it followed across its own restart (rule 6).
    follows_ = {.venue = generation(4), .epoch = 100};
    Receiver kept;
    init_receiver(kept);
    Delivered again;
    EXPECT_EQ(kept.ingest(stamped(datagrams[0], generation(3), 90), again), 0U);
    EXPECT_EQ(kept.stats().stale_venue, 1U);
    EXPECT_EQ(kept.ingest(stamped(datagrams[0], generation(4), 101), again), 0U);
    EXPECT_EQ(kept.stats().twin_venue, 1U);
    EXPECT_FALSE(kept.following().started);
    EXPECT_EQ(kept.ingest(datagrams[0], again), 3U);
    EXPECT_TRUE(kept.following().started);
    EXPECT_EQ(kept.stats().venue_restarts, 0U) << "the start it kept is not a restart";
}

// Rule 5 with nobody to ask for the new books. The venue's stream begins
// again at 1, and the receiver must begin again with it and not sit deaf
// waiting for a number the new stream will not reach for a long time.
TEST_F(FeedTest, ALaterGenerationBeginsTheStreamAgainAndWithNoServiceTheBooksAreWrong) {
    start(venue_at(3, 100));
    publish_adds(5);
    const auto before = captured();

    follows_ = {};
    Receiver receiver;
    init_receiver(receiver, false, false);
    Delivered delivered;
    for (const auto& datagram : before) {
        static_cast<void>(receiver.ingest(datagram, delivered));
    }
    ASSERT_EQ(receiver.next_sequence(), 6U);
    EXPECT_FALSE(receiver.stale());

    // The venue is started again: one generation on, a new epoch, and a
    // stream numbered from 1.
    start(venue_at(4, 200));
    publish_adds(3);
    const auto after = captured();
    ASSERT_EQ(after.size(), 1U);
    ASSERT_EQ(header_of(after[0]).sequence, 1U);
    EXPECT_EQ(receiver.ingest(after[0], delivered), 3U);

    EXPECT_EQ(receiver.stats().venue_restarts, 1U);
    EXPECT_EQ(receiver.following().venue, generation(4));
    EXPECT_EQ(receiver.following().epoch, 200U);
    EXPECT_EQ(receiver.next_sequence(), 4U);
    ASSERT_EQ(delivered.sequences.size(), 8U);
    EXPECT_EQ(delivered.sequences[5], 1U) << "the new stream was not taken from its first message";
    EXPECT_TRUE(receiver.stale()) << "books kept through a restart, with no snapshot, are wrong";
    EXPECT_EQ(receiver.stats().lost, 0U) << "nothing of either stream was lost";
    EXPECT_FALSE(receiver.recovering());

    // The venue that was replaced is still out there. It is not listened to.
    EXPECT_EQ(receiver.ingest(stamped(before[0], generation(3), 100, 6), delivered), 0U);
    EXPECT_EQ(receiver.stats().stale_venue, 1U);
    EXPECT_EQ(receiver.next_sequence(), 4U);
}

TEST_F(FeedTest, AReceiverThatBeganAtTheStartBeginsALaterGenerationAtItsStartToo) {
    start(venue_at(3, 100));
    publish_adds(4);
    const auto before = captured();
    follows_ = {};
    Receiver receiver;
    init_receiver(receiver, true, false);
    Delivered delivered;
    for (const auto& datagram : before) {
        static_cast<void>(receiver.ingest(datagram, delivered));
    }
    ASSERT_EQ(receiver.next_sequence(), 5U);

    start(venue_at(4, 200));
    publish_adds(3);
    static_cast<void>(captured());
    publish_adds(3);
    const auto later = captured();
    ASSERT_EQ(later.size(), 1U);
    ASSERT_EQ(header_of(later[0]).sequence, 4U);
    // The first datagram of the new stream never arrived.
    EXPECT_EQ(receiver.ingest(later[0], delivered), 0U);
    EXPECT_EQ(receiver.stats().venue_restarts, 1U);
    EXPECT_EQ(receiver.next_sequence(), 1U) << "it still wants the new stream from its start";
    EXPECT_TRUE(receiver.recovering());
}

TEST_F(FeedTest, DuplicateAndForeignDatagramsAreIgnored) {
    publish_adds(4);
    const auto datagrams = captured();
    ASSERT_EQ(datagrams.size(), 1U);

    Receiver receiver;
    init_receiver(receiver);
    Delivered delivered;
    EXPECT_EQ(receiver.ingest(datagrams[0], delivered), 4U);
    EXPECT_EQ(receiver.ingest(datagrams[0], delivered), 0U) << "delivered a datagram twice";

    auto other_stream = datagrams[0];
    wire::PacketHeader header = header_of(other_stream);
    header.stream_id = 9;
    header.sequence = 5;
    std::memcpy(other_stream.data(), &header, sizeof(header));
    EXPECT_EQ(receiver.ingest(other_stream, delivered), 0U);

    // The next four messages, by their number, but in a version this
    // receiver does not speak. It must not read past the version.
    auto other_version = datagrams[0];
    header = header_of(other_version);
    ASSERT_EQ(header.version, wire::kProtocolVersion);
    header.version = static_cast<std::uint16_t>(wire::kProtocolVersion + 1);
    header.sequence = 5;
    std::memcpy(other_version.data(), &header, sizeof(header));
    EXPECT_EQ(receiver.ingest(other_version, delivered), 0U)
        << "read a datagram in another version";

    const std::array<std::byte, 5> runt{};
    EXPECT_EQ(receiver.ingest(runt, delivered), 0U);
    EXPECT_EQ(delivered.sequences.size(), 4U);
    EXPECT_FALSE(receiver.recovering());
}

TEST_F(FeedTest, OverlappingRetransmissionDeliversOnlyTheNewPart) {
    publish_adds(10);
    const auto first = captured();
    ASSERT_EQ(first.size(), 1U);
    publish_adds(5);
    static_cast<void>(captured());  // messages 11..15 are "lost" on the live stream

    Receiver receiver;
    init_receiver(receiver);
    Delivered delivered;
    ASSERT_EQ(receiver.ingest(first[0], delivered), 10U);

    // Ask the publisher for 6..15 by hand. Half of that the receiver already
    // has, which is what a real retransmission often looks like.
    net::Socket asker;
    ASSERT_EQ(net::udp_open_receiver({net::kLoopback, 0}, asker), Status::Ok);
    const wire::PacketHeader request{.sequence = 6, .count = 10, .stream_id = 2, .reserved = 0};
    std::array<std::byte, sizeof(request)> bytes{};
    std::memcpy(bytes.data(), &request, sizeof(request));
    ASSERT_EQ(asker.send_to(bytes, server_).status, Status::Ok);

    std::array<std::byte, wire::kMaxDatagramSize> buffer{};
    net::IoResult reply;
    for (int round = 0; round < 5000; ++round) {
        static_cast<void>(publisher_->poll());
        net::Endpoint from;
        reply = asker.receive_from(buffer, from);
        if (reply.status == Status::Ok) {
            break;
        }
        ::usleep(50);
    }
    ASSERT_EQ(reply.status, Status::Ok);

    EXPECT_EQ(receiver.ingest({buffer.data(), reply.bytes}, delivered), 5U)
        << "must deliver 11..15 and skip 6..10";
    EXPECT_EQ(delivered.sequences.size(), 15U);
    EXPECT_TRUE(delivered.contiguous_from(1)) << "a message was delivered twice";
    EXPECT_EQ(receiver.next_sequence(), 16U);
}

TEST_F(FeedTest, RecoversADatagramLostInTheMiddle) {
    publish_adds(40);
    publish_adds(40);
    publish_adds(40);
    const auto datagrams = captured();
    ASSERT_EQ(datagrams.size(), 3U);

    Receiver receiver;
    init_receiver(receiver);
    Delivered delivered;
    EXPECT_EQ(receiver.ingest(datagrams[0], delivered), 40U);
    // The second datagram is "lost". The third reveals the hole.
    EXPECT_EQ(receiver.ingest(datagrams[2], delivered), 0U) << "delivered past a gap";
    EXPECT_TRUE(receiver.recovering());
    EXPECT_EQ(receiver.next_sequence(), 41U);

    recover(receiver, delivered, 121);
    EXPECT_EQ(delivered.sequences.size(), 120U);
    EXPECT_TRUE(delivered.contiguous_from(1)) << "messages out of order, repeated or missing";
    EXPECT_FALSE(receiver.recovering());
    EXPECT_EQ(receiver.stats().gaps, 1U);
    EXPECT_EQ(receiver.stats().lost, 0U);
    EXPECT_GE(publisher_->stats().retransmitted_messages, 80U);
}

TEST_F(FeedTest, HeartbeatRevealsALostFinalDatagram) {
    PublisherConfig config;
    config.heartbeat_interval = core::Nanos{100'000'000};
    start(config);
    publish_adds(10);
    publish_adds(10);
    const auto data = captured();
    ASSERT_EQ(data.size(), 2U);

    Receiver receiver;
    init_receiver(receiver);
    Delivered delivered;
    EXPECT_EQ(receiver.ingest(data[0], delivered), 10U);
    // The last datagram is lost. With no later data, only a heartbeat can
    // tell the subscriber that it is behind.
    EXPECT_FALSE(receiver.recovering());

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    static_cast<void>(publisher_->poll());
    const auto heartbeat = captured();
    ASSERT_EQ(heartbeat.size(), 1U);
    EXPECT_EQ(receiver.ingest(heartbeat[0], delivered), 0U);
    EXPECT_TRUE(receiver.recovering());

    recover(receiver, delivered, 21);
    EXPECT_EQ(delivered.sequences.size(), 20U);
    EXPECT_TRUE(delivered.contiguous_from(1));
}

TEST_F(FeedTest, LateSubscriberCanReplayFromTheStart) {
    publish_adds(1200);
    static_cast<void>(captured());  // all of it happened before the subscriber existed
    publish_adds(5);
    const auto live = captured();
    ASSERT_EQ(live.size(), 1U);

    Receiver receiver;
    init_receiver(receiver, true);
    Delivered delivered;
    EXPECT_EQ(receiver.ingest(live[0], delivered), 0U);
    recover(receiver, delivered, 1206);
    EXPECT_EQ(delivered.sequences.size(), 1205U);
    EXPECT_TRUE(delivered.contiguous_from(1));
    EXPECT_GE(receiver.stats().requests, 3U)
        << "one request returns at most " << Publisher::kMaxRetransmitMessages << " messages";
    EXPECT_EQ(receiver.stats().lost, 0U);
}

TEST_F(FeedTest, WithoutAPublisherToAskAGapIsLostAtOnce) {
    publish_adds(10);
    publish_adds(10);
    publish_adds(10);
    const auto datagrams = captured();
    ASSERT_EQ(datagrams.size(), 3U);

    Receiver receiver;
    init_receiver(receiver, false, false);
    Delivered delivered;
    static_cast<void>(receiver.ingest(datagrams[0], delivered));
    static_cast<void>(receiver.ingest(datagrams[2], delivered));
    static_cast<void>(receiver.poll(delivered));

    // Messages 11..20 were never seen. 21..30 were seen but arrived while the
    // hole was open, so they were discarded and are gone too.
    EXPECT_EQ(receiver.stats().lost, 20U);
    EXPECT_FALSE(receiver.recovering());
    EXPECT_TRUE(receiver.stale()) << "with nowhere to recover from, the books stay wrong";
    EXPECT_EQ(receiver.next_sequence(), 31U);
    EXPECT_EQ(delivered.sequences.size(), 10U);

    // The stream carries on from there.
    publish_adds(4);
    for (const auto& datagram : captured()) {
        static_cast<void>(receiver.ingest(datagram, delivered));
    }
    EXPECT_EQ(delivered.sequences.back(), 34U);
}

TEST_F(FeedTest, GivesUpOnAPublisherThatNeverAnswers) {
    publish_adds(10);
    publish_adds(10);
    const auto datagrams = captured();
    ASSERT_EQ(datagrams.size(), 2U);

    // Point the receiver at a port where nothing is listening.
    net::Endpoint dead;
    {
        net::Socket closed_soon;
        ASSERT_EQ(net::udp_open_receiver({net::kLoopback, 0}, closed_soon), Status::Ok);
        ASSERT_EQ(closed_soon.local_endpoint(dead), Status::Ok);
    }
    server_ = dead;
    Receiver receiver;
    init_receiver(receiver, true);
    Delivered delivered;
    static_cast<void>(receiver.ingest(datagrams[1], delivered));
    ASSERT_TRUE(receiver.recovering());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (receiver.recovering() && std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(receiver.poll(delivered));
        ::usleep(200);
    }
    EXPECT_FALSE(receiver.recovering()) << "still waiting on a publisher that is not there";
    EXPECT_EQ(receiver.stats().requests, Receiver::kMaxRequests);
    EXPECT_EQ(receiver.stats().lost, 20U);
    EXPECT_TRUE(delivered.sequences.empty());
}

TEST_F(FeedTest, ListenerThatArrivesLateGetsTheVeryNextDatagram) {
    // Find a free port, then leave it with nobody listening.
    net::Endpoint where;
    {
        net::Socket probe;
        ASSERT_EQ(net::udp_open_receiver({net::kLoopback, 0}, probe), Status::Ok);
        ASSERT_EQ(probe.local_endpoint(where), Status::Ok);
    }
    destinations_ = {where};
    PublisherConfig config;
    config.shards = pointers_;
    config.destinations = destinations_;
    config.retransmit_listen = {net::kLoopback, 0};
    publisher_ = std::make_unique<Publisher>();
    ASSERT_EQ(publisher_->init(config), Status::Ok);

    // Three messages go to nobody. The kernel notes, against the publisher's
    // socket, that the destination refused them.
    for (std::uint32_t i = 0; i < 3; ++i) {
        ASSERT_TRUE(shard_->commands().try_push(new_order(1, 3, Side::Buy, 950, 1, next_id_++)));
    }
    while (shard_->poll() != 0) {
    }
    while (publisher_->poll() != 0) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Now someone listens. The next datagram must reach them, even though
    // the socket has an error waiting from before.
    net::Socket listener;
    ASSERT_EQ(net::udp_open_receiver(where, listener), Status::Ok);
    for (std::uint32_t i = 0; i < 2; ++i) {
        ASSERT_TRUE(shard_->commands().try_push(new_order(1, 3, Side::Buy, 950, 1, next_id_++)));
    }
    while (shard_->poll() != 0) {
    }
    while (publisher_->poll() != 0) {
    }

    std::array<std::byte, wire::kMaxDatagramSize> buffer{};
    net::IoResult got;
    for (int round = 0; round < 20'000; ++round) {
        net::Endpoint from;
        got = listener.receive_from(buffer, from);
        if (got.status == Status::Ok) {
            break;
        }
        ::usleep(100);
    }
    ASSERT_EQ(got.status, Status::Ok) << "the first datagram after the listener arrived was lost";
    wire::PacketHeader header;
    std::memcpy(&header, buffer.data(), sizeof(header));
    EXPECT_EQ(header.sequence, 4U);
    EXPECT_EQ(header.count, 2);
}

TEST_F(FeedTest, RetransmitPortRefusesNonsense) {
    PublisherConfig config;
    config.history_messages = 1024;
    start(config);
    for (int batch = 0; batch < 30; ++batch) {
        publish_adds(100);  // 3000 messages: the first ones fall out of history
        static_cast<void>(captured());
    }

    net::Socket asker;
    ASSERT_EQ(net::udp_open_receiver({net::kLoopback, 0}, asker), Status::Ok);
    const auto ask = [&](const wire::PacketHeader& request) {
        std::array<std::byte, sizeof(request)> bytes{};
        std::memcpy(bytes.data(), &request, sizeof(request));
        ASSERT_EQ(asker.send_to(bytes, server_).status, Status::Ok);
    };
    const std::array<std::byte, 3> runt{};
    ASSERT_EQ(asker.send_to(runt, server_).status, Status::Ok);
    ask({.sequence = 1, .count = 10, .stream_id = 2, .reserved = 0});       // too old
    ask({.sequence = 3001, .count = 10, .stream_id = 2, .reserved = 0});    // not published yet
    ask({.sequence = 2990, .count = 0, .stream_id = 2, .reserved = 0});     // asks for nothing
    ask({.sequence = 2990, .count = 5, .stream_id = 7, .reserved = 0});     // no such stream
    ask({.sequence = 2990, .count = 5, .stream_id = 2, .reserved = 1});     // reserved must be zero
    ask({.sequence = 2990, .count = 5, .stream_id = 2, .version = 4});      // not this version
    ask({.sequence = 2990, .count = 5, .stream_id = 2, .reserved = 0});     // fine

    for (int round = 0; round < 2000 && publisher_->stats().retransmit_requests < 8; ++round) {
        static_cast<void>(publisher_->poll());
        ::usleep(50);
    }
    EXPECT_EQ(publisher_->stats().retransmit_requests, 8U);
    EXPECT_EQ(publisher_->stats().retransmit_refused, 7U);
    EXPECT_EQ(publisher_->stats().retransmitted_messages, 5U);

    // The one good request is answered to the asker, in the live format.
    std::array<std::byte, wire::kMaxDatagramSize> buffer{};
    net::Endpoint from;
    net::IoResult reply;
    for (int round = 0; round < 2000; ++round) {
        reply = asker.receive_from(buffer, from);
        if (reply.status == Status::Ok) {
            break;
        }
        ::usleep(50);
    }
    ASSERT_EQ(reply.status, Status::Ok);
    wire::PacketHeader header;
    std::memcpy(&header, buffer.data(), sizeof(header));
    EXPECT_EQ(header.sequence, 2990U);
    EXPECT_EQ(header.count, 5);
    EXPECT_EQ(reply.bytes, sizeof(header) + 5 * sizeof(wire::MdAddOrder));
}

// The whole path over real sockets: random order flow into a shard, its
// market events through the publisher and a UDP socket to a receiver, and a
// FeedAuditor rebuilding the books from what the receiver delivers.
TEST_F(FeedTest, BooksRebuiltOverTheNetworkMatchTheEngine) {
    ReceiverConfig receiver_config;
    receiver_config.listen = {net::kLoopback, 0};
    receiver_config.stream_id = 2;
    receiver_config.retransmit_server = server_;
    receiver_config.follows = follows_;
    Receiver receiver;
    ASSERT_EQ(receiver.init(receiver_config), Status::Ok);
    net::Endpoint where;
    ASSERT_EQ(receiver.local_endpoint(where), Status::Ok);

    // Rebuild the publisher so the stream goes to the receiver's own socket.
    shard_ = std::make_unique<engine::Shard>();
    ASSERT_EQ(shard_->init(test::small_shard(3000, 1U << 12)), Status::Ok);
    pointers_ = {shard_.get()};
    destinations_ = {where};
    PublisherConfig config;
    config.shards = pointers_;
    config.destinations = destinations_;
    config.retransmit_listen = {net::kLoopback, 0};
    publisher_ = std::make_unique<Publisher>();
    ASSERT_EQ(publisher_->init(config), Status::Ok);
    ASSERT_EQ(publisher_->retransmit_endpoint(server_), Status::Ok);

    test::FeedAuditor auditor;
    test::RandomFlow flow(21);
    std::uint64_t delivered = 0;
    const auto on_message = [&](std::uint64_t sequence, std::span<const std::byte> message) noexcept {
        EXPECT_EQ(sequence, delivered + 1);
        ++delivered;
        engine::MarketEvent event{};
        event.length = static_cast<std::uint16_t>(message.size());
        std::memcpy(event.bytes.data(), message.data(), message.size());
        auditor.on_market(event);
    };
    const auto pump = [&] {
        static_cast<void>(shard_->poll());
        shard_->reports().drain(4096, [&](const engine::Report& r) noexcept { auditor.on_report(r); });
        static_cast<void>(publisher_->poll());
        static_cast<void>(receiver.poll(on_message));
    };

    const std::size_t commands = test::scaled(20'000);
    for (std::size_t sent = 0; sent < commands && !::testing::Test::HasFailure(); ++sent) {
        const engine::Command command = flow.next(auditor);
        while (!shard_->commands().try_push(command)) {
            pump();
        }
        if (sent % 5 == 0) {
            pump();
        }
    }
    for (int round = 0; round < 20'000 && delivered + 1 < publisher_->next_sequence(0); ++round) {
        pump();
        ::usleep(20);
    }
    pump();

    EXPECT_EQ(delivered + 1, publisher_->next_sequence(0)) << "the subscriber never caught up";
    EXPECT_EQ(receiver.stats().lost, 0U);
    EXPECT_EQ(auditor.unanswered(), 0U);
    auditor.expect_views_agree();
    auditor.expect_matches(*shard_, test::kSymbols);
    RecordProperty("datagrams", static_cast<int>(publisher_->stats().datagrams));
    RecordProperty("gaps_recovered", static_cast<int>(receiver.stats().gaps));
}

// ---- what the retransmit port will do for strangers ----

std::uint64_t g_feed_now = 0;
std::uint64_t feed_clock() noexcept {
    return g_feed_now;
}

class RetransmitLimitTest : public FeedTest {
protected:
    void SetUp() override {}

    void start_limited(std::uint32_t per_address, std::uint32_t per_second) {
        g_feed_now = 50'000'000'000;
        PublisherConfig config;
        config.retransmit_per_address = per_address;
        config.retransmit_per_second = per_second;
        config.clock = feed_clock;
        start(config);
        for (int batch = 0; batch < 20; ++batch) {
            publish_adds(100);
            static_cast<void>(captured());
        }
    }

    // Ask for `count` messages from `first`, from a socket bound to
    // `address`, and say how many came back.
    std::uint32_t ask(std::uint32_t address, std::uint64_t first, std::uint16_t count) {
        net::Socket asker;
        EXPECT_EQ(net::udp_open_receiver({address, 0}, asker), Status::Ok);
        const wire::PacketHeader request{
            .sequence = first, .count = count, .stream_id = 2, .reserved = 0};
        std::array<std::byte, sizeof(request)> bytes{};
        std::memcpy(bytes.data(), &request, sizeof(request));
        EXPECT_EQ(asker.send_to(bytes, server_).status, Status::Ok);
        const std::uint64_t before = publisher_->stats().retransmit_requests;
        for (int round = 0; round < 4000 && publisher_->stats().retransmit_requests == before;
             ++round) {
            static_cast<void>(publisher_->poll());
            ::usleep(50);
        }
        std::uint32_t messages = 0;
        std::array<std::byte, wire::kMaxDatagramSize> buffer{};
        int quiet = 0;
        while (quiet < 200) {
            net::Endpoint from;
            const net::IoResult reply = asker.receive_from(buffer, from);
            if (reply.status != Status::Ok) {
                ++quiet;
                ::usleep(50);
                continue;
            }
            wire::PacketHeader header;
            std::memcpy(&header, buffer.data(), sizeof(header));
            messages += header.count;
        }
        return messages;
    }

    static constexpr std::uint32_t kOther = net::kLoopback + 1;  // 127.0.0.2
};

TEST_F(RetransmitLimitTest, OneAddressIsResentOnlySoMuchASecond) {
    start_limited(600, 100'000);
    EXPECT_EQ(ask(net::kLoopback, 1, 512), 512U);
    EXPECT_EQ(ask(net::kLoopback, 513, 512), 88U) << "what was left of its second";
    EXPECT_EQ(ask(net::kLoopback, 601, 512), 0U);
    EXPECT_EQ(publisher_->stats().retransmit_limited, 2U);
    EXPECT_EQ(publisher_->stats().retransmitted_messages, 600U);

    // Somebody else is not made to pay for it.
    EXPECT_EQ(ask(kOther, 1, 512), 512U);

    // Half a second earns half a second's worth, and a long silence earns
    // one second's worth and no more.
    g_feed_now += 500'000'000;
    EXPECT_EQ(ask(net::kLoopback, 601, 512), 300U);
    g_feed_now += 500'000'000;
    EXPECT_EQ(ask(net::kLoopback, 901, 100), 100U) << "and leaves 200 unspent";
    g_feed_now += 3'600'000'000'000;
    EXPECT_EQ(ask(net::kLoopback, 1001, 512), 512U);
    EXPECT_EQ(ask(net::kLoopback, 1513, 512), 88U) << "what was unspent was not hoarded";
}

TEST_F(RetransmitLimitTest, ThePortAsAWholeIsResentOnlySoMuchASecond) {
    start_limited(100'000, 700);
    EXPECT_EQ(ask(net::kLoopback, 1, 512), 512U);
    EXPECT_EQ(ask(kOther, 1, 512), 188U) << "a second address does not get a second budget";
    EXPECT_EQ(ask(net::kLoopback + 2, 1, 512), 0U);
    EXPECT_EQ(publisher_->stats().retransmit_limited, 2U);
    g_feed_now += 1'000'000'000;
    EXPECT_EQ(ask(net::kLoopback + 2, 1, 512), 512U);
}

TEST_F(RetransmitLimitTest, ManyAddressesDoNotWearTheLimitOut) {
    // More addresses than the publisher keeps count of, each asking once
    // and then again: the port's own budget is what holds.
    start_limited(512, 5000);
    std::uint32_t resent = 0;
    for (std::uint32_t i = 0; i < 100; ++i) {
        resent += ask(net::kLoopback + 10 + i, 1, 512);
    }
    EXPECT_EQ(resent, 5000U);
}

// ---- a receiver with a recovery service to turn to ----

// Books kept the way a real subscriber would keep them: thrown away at a
// SnapshotBegin, rebuilt from what follows, kept up from the feed.
struct Books {
    recovery::BookImage image;
    std::vector<std::uint64_t> feed_sequences;
    std::uint64_t snapshots = 0;
    std::uint64_t misfits = 0;
    bool in_snapshot = false;

    Books() { EXPECT_EQ(image.init(8192), Status::Ok); }

    void operator()(std::uint64_t sequence, std::span<const std::byte> message) noexcept {
        const wire::Frame frame = wire::next_frame(message);
        wire::MdAddOrder order;
        if (frame.type == wire::MsgType::SnapshotBegin) {
            image.reset(sequence);
            in_snapshot = true;
            ++snapshots;
        } else if (frame.type == wire::MsgType::SnapshotEnd) {
            in_snapshot = false;
        } else if (in_snapshot) {
            misfits += (wire::decode(message, order) == Status::Ok &&
                        image.restore(order) == Status::Ok)
                           ? 0U
                           : 1U;
        } else {
            misfits += (image.apply(sequence, message) == Status::Ok) ? 0U : 1U;
            feed_sequences.push_back(sequence);
        }
    }

    [[nodiscard]] std::vector<std::byte> snapshot() const {
        std::vector<std::byte> out(recovery::BookImage::snapshot_bytes(image.orders()));
        EXPECT_EQ(image.snapshot(2, out), out.size());
        return out;
    }
};

class FeedRecoveryTest : public FeedTest {
protected:
    void SetUp() override {}

    void start_venue(recovery::ServiceConfig service = {}, PublisherConfig publisher = {}) {
        streams_ = {recovery::StreamConfig{2, 8192}};
        service.streams = streams_;
        service.listen = {net::kLoopback, 0};
        service_ = std::make_unique<recovery::Service>();
        ASSERT_EQ(service_->init(service), Status::Ok);
        ASSERT_EQ(service_->local_endpoint(recovery_), Status::Ok);
        tees_ = {service_->tee(0)};
        publisher.tee = tees_;
        start(publisher);
    }

    // Publish, and give the test the datagrams. The service hears them too,
    // and so does `truth_`, which is what a subscriber that missed nothing
    // would hold.
    std::vector<std::vector<std::byte>> publish(std::uint32_t adds) {
        publish_adds(adds);
        while (service_ && service_->poll() != 0) {
        }
        auto datagrams = captured();
        for (const auto& datagram : datagrams) {
            const wire::PacketHeader header = header_of(datagram);
            std::size_t offset = sizeof(header);
            for (std::uint16_t i = 0; i < header.count; ++i) {
                const wire::Frame frame =
                    wire::next_frame(std::span<const std::byte>{datagram}.subspan(offset));
                EXPECT_EQ(truth_.image.apply(header.sequence + i, frame.bytes), Status::Ok);
                offset += frame.bytes.size();
            }
        }
        return datagrams;
    }

    void init(Receiver& receiver, bool from_start, bool with_retransmit,
              net::Endpoint recovery_server) {
        ReceiverConfig config;
        config.listen = {net::kLoopback, 0};
        config.stream_id = 2;
        config.from_start = from_start;
        config.follows = follows_;
        config.recovery_server = recovery_server;
        if (with_retransmit) {
            config.retransmit_server = server_;
        }
        ASSERT_EQ(receiver.init(config), Status::Ok);
    }

    // Let everyone talk until the receiver is whole and has everything
    // published, or five seconds pass.
    void converse(Receiver& receiver, Books& books) {
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const auto done = [&] {
            return !receiver.stale() && !receiver.recovering() &&
                   receiver.next_sequence() == publisher_->next_sequence(0);
        };
        while (!done() && std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(receiver.poll(books));
            static_cast<void>(publisher_->poll());
            static_cast<void>(service_->poll());
            ::usleep(20);
        }
    }
    void talk_for(Receiver& receiver, Books& books, std::chrono::milliseconds how_long) {
        const auto until = std::chrono::steady_clock::now() + how_long;
        while (std::chrono::steady_clock::now() < until) {
            static_cast<void>(receiver.poll(books));
            static_cast<void>(publisher_->poll());
            static_cast<void>(service_->poll());
            ::usleep(50);
        }
    }

    // Let everyone talk until `done` says so, or five seconds pass. Says
    // whether it did. For waiting on something that must happen, where
    // talk_for() is for giving something time that must not.
    template <typename Done>
    bool talk_until(Receiver& receiver, Books& books, Done done) {
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!done() && std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(receiver.poll(books));
            static_cast<void>(publisher_->poll());
            static_cast<void>(service_->poll());
            ::usleep(50);
        }
        return done();
    }

    static bool in_order(const std::vector<std::uint64_t>& sequences) {
        for (std::size_t i = 1; i < sequences.size(); ++i) {
            if (sequences[i] <= sequences[i - 1]) {
                return false;
            }
        }
        return true;
    }

    std::array<recovery::StreamConfig, 1> streams_{};
    std::array<Tee*, 1> tees_{};
    std::unique_ptr<recovery::Service> service_;
    net::Endpoint recovery_{};
    Books truth_;
};

TEST_F(FeedRecoveryTest, ALateReceiverBeginsWithTheBooks) {
    start_venue();
    static_cast<void>(publish(300));

    Receiver receiver;
    init(receiver, false, true, recovery_);
    Books books;
    EXPECT_TRUE(receiver.stale()) << "it has no books yet, and should say so";
    converse(receiver, books);

    ASSERT_FALSE(receiver.stale());
    EXPECT_EQ(receiver.next_sequence(), 301U);
    EXPECT_EQ(books.snapshots, 1U);
    EXPECT_EQ(books.image.orders(), 300U);
    EXPECT_TRUE(books.feed_sequences.empty()) << "nothing of the feed was needed yet";
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
    EXPECT_EQ(receiver.stats().snapshots, 1U);
    EXPECT_EQ(receiver.stats().stale_periods, 1U);
    EXPECT_EQ(receiver.stats().replays, 0U);
    EXPECT_EQ(receiver.stats().recovery_failures, 0U);

    // And from there it is an ordinary subscriber.
    for (const auto& datagram : publish(40)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    EXPECT_EQ(books.feed_sequences.size(), 40U);
    EXPECT_EQ(books.feed_sequences.front(), 301U);
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
    EXPECT_EQ(books.misfits, 0U);
    EXPECT_EQ(receiver.stats().lost, 0U);
    EXPECT_EQ(service_->connections(), 0U) << "it hung up when it was whole";
}

TEST_F(FeedRecoveryTest, TheLiveStreamIsHeldBackUntilTheBooksAreIn) {
    start_venue();
    static_cast<void>(publish(50));
    Receiver receiver;
    init(receiver, false, true, recovery_);
    Books books;
    // The feed arrives before the snapshot has been asked for.
    for (const auto& datagram : publish(30)) {
        EXPECT_EQ(receiver.ingest(datagram, books), 0U);
    }
    EXPECT_TRUE(books.feed_sequences.empty());
    converse(receiver, books);
    ASSERT_FALSE(receiver.stale());
    EXPECT_EQ(receiver.next_sequence(), 81U);
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
    EXPECT_EQ(books.misfits, 0U);
}

TEST_F(FeedRecoveryTest, ABigGapIsFetchedFromTheServiceNotSkipped) {
    start_venue();
    Receiver receiver;
    init(receiver, true, true, recovery_);
    Books books;
    for (const auto& datagram : publish(100)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    ASSERT_EQ(books.feed_sequences.size(), 100U);

    static_cast<void>(publish(2000));  // none of it reaches the receiver
    for (const auto& datagram : publish(10)) {
        EXPECT_EQ(receiver.ingest(datagram, books), 0U);
    }
    static_cast<void>(receiver.poll(books));
    EXPECT_TRUE(receiver.stale()) << "2000 messages behind and not saying so";
    EXPECT_EQ(receiver.stats().requests, 0U) << "too big for the retransmit port: not asked";

    converse(receiver, books);
    ASSERT_FALSE(receiver.stale());
    EXPECT_EQ(books.feed_sequences.size(), 2110U);
    EXPECT_TRUE(in_order(books.feed_sequences));
    EXPECT_EQ(books.snapshots, 0U) << "the messages were still held, so no snapshot was needed";
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
    EXPECT_EQ(books.misfits, 0U);
    EXPECT_EQ(receiver.stats().lost, 0U);
    EXPECT_EQ(receiver.stats().replayed, 2010U);
    EXPECT_EQ(receiver.stats().stale_periods, 1U);
    EXPECT_EQ(receiver.stats().recovery_failures, 0U);
}

TEST_F(FeedRecoveryTest, AGapTooOldToReplayIsMadeGoodWithASnapshot) {
    recovery::ServiceConfig service;
    service.history_messages = 1024;
    service.max_replay_messages = 1024;
    start_venue(service);
    Receiver receiver;
    init(receiver, true, true, recovery_);
    Books books;
    for (const auto& datagram : publish(100)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    static_cast<void>(publish(2000));
    for (const auto& datagram : publish(10)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    converse(receiver, books);

    ASSERT_FALSE(receiver.stale());
    EXPECT_EQ(books.snapshots, 1U);
    EXPECT_EQ(receiver.next_sequence(), 2111U);
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
    EXPECT_EQ(books.misfits, 0U);
    EXPECT_EQ(receiver.stats().lost, 0U);
    const auto too_old = std::to_underlying(wire::RecoveryRejectReason::TooOld);
    EXPECT_EQ(service_->stats().rejected[too_old], 1U);
    EXPECT_TRUE(in_order(books.feed_sequences));
}

TEST_F(FeedRecoveryTest, ASmallGapStillGoesToTheRetransmitPort) {
    start_venue();
    Receiver receiver;
    init(receiver, true, true, recovery_);
    Books books;
    const auto first = publish(10);
    const auto second = publish(10);
    const auto third = publish(10);
    static_cast<void>(receiver.ingest(first[0], books));
    static_cast<void>(receiver.ingest(third[0], books));
    converse(receiver, books);

    EXPECT_EQ(books.feed_sequences.size(), 30U);
    EXPECT_EQ(receiver.stats().stale_periods, 0U);
    EXPECT_GT(receiver.stats().requests, 0U);
    EXPECT_EQ(service_->stats().connections, 0U);
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
}

TEST_F(FeedRecoveryTest, WithNoRetransmitPortEvenASmallGapGoesToTheService) {
    start_venue();
    Receiver receiver;
    init(receiver, true, false, recovery_);
    Books books;
    const auto first = publish(10);
    const auto second = publish(10);
    const auto third = publish(10);
    static_cast<void>(receiver.ingest(first[0], books));
    static_cast<void>(receiver.ingest(third[0], books));
    converse(receiver, books);

    ASSERT_FALSE(receiver.stale());
    EXPECT_EQ(books.feed_sequences.size(), 30U);
    EXPECT_TRUE(in_order(books.feed_sequences));
    EXPECT_EQ(receiver.stats().requests, 0U);
    EXPECT_EQ(receiver.stats().replayed, 20U);
    EXPECT_EQ(receiver.stats().lost, 0U);
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
}

TEST_F(FeedRecoveryTest, AReplayTheServiceCallsTooManyOrTooOftenStillArrives) {
    recovery::ServiceConfig service;
    service.history_messages = 4096;
    service.max_replay_messages = 4096;
    service.requests_per_second = 2;
    start_venue(service);
    Receiver receiver;
    init(receiver, true, false, recovery_);
    Books books;
    for (const auto& datagram : publish(100)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    static_cast<void>(publish(900));
    for (const auto& datagram : publish(10)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    converse(receiver, books);

    // It asked for 16384, then 8192, then 4096. The third request was one
    // more than a connection may make in a second, so it waited its turn.
    ASSERT_FALSE(receiver.stale());
    const auto& rejected = service_->stats().rejected;
    EXPECT_EQ(rejected[std::to_underlying(wire::RecoveryRejectReason::TooMany)], 2U);
    EXPECT_GE(rejected[std::to_underlying(wire::RecoveryRejectReason::Busy)], 1U);
    EXPECT_EQ(books.feed_sequences.size(), 1010U);
    EXPECT_TRUE(in_order(books.feed_sequences));
    EXPECT_EQ(receiver.stats().recovery_failures, 0U) << "being told to wait is not a failure";
    EXPECT_EQ(receiver.stats().lost, 0U);
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
}

TEST_F(FeedRecoveryTest, WithNoServiceThereTheReceiverStaysStaleAndKeepsTrying) {
    start_venue();
    // An address nothing listens on.
    net::Endpoint nowhere;
    {
        net::Socket once;
        ASSERT_EQ(net::tcp_listen({net::kLoopback, 0}, once), Status::Ok);
        ASSERT_EQ(once.local_endpoint(nowhere), Status::Ok);
    }
    Receiver receiver;
    init(receiver, false, true, nowhere);
    Books books;
    for (const auto& datagram : publish(20)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    talk_for(receiver, books, std::chrono::milliseconds(700));

    EXPECT_TRUE(receiver.stale());
    EXPECT_GE(receiver.stats().recovery_failures, 2U) << "it should try again, not once";
    EXPECT_LE(receiver.stats().recovery_failures, 4U) << "and not in a tight loop";
    EXPECT_TRUE(books.feed_sequences.empty()) << "it delivered a stream it cannot vouch for";
    EXPECT_EQ(books.snapshots, 0U);
    EXPECT_EQ(receiver.stats().lost, 0U);
}

TEST_F(FeedRecoveryTest, AServiceThatHasLostTheStreamLeavesTheReceiverStale) {
    recovery::ServiceConfig service;
    service.tee_capacity = 64;
    streams_ = {recovery::StreamConfig{2, 8192}};
    service.streams = streams_;
    service.listen = {net::kLoopback, 0};
    service_ = std::make_unique<recovery::Service>();
    ASSERT_EQ(service_->init(service), Status::Ok);
    ASSERT_EQ(service_->local_endpoint(recovery_), Status::Ok);
    tees_ = {service_->tee(0)};
    PublisherConfig publisher;
    publisher.tee = tees_;
    start(publisher);
    publish_adds(200);  // the service is not run, and its ring holds 64
    static_cast<void>(captured());
    while (service_->poll() != 0) {
    }
    publish_adds(1);
    static_cast<void>(captured());
    while (service_->poll() != 0) {
    }
    ASSERT_TRUE(service_->lost(0));

    Receiver receiver;
    init(receiver, false, true, recovery_);
    Books books;
    talk_for(receiver, books, std::chrono::milliseconds(300));
    EXPECT_TRUE(receiver.stale());
    EXPECT_GE(receiver.stats().recovery_failures, 1U);
    EXPECT_LE(receiver.stats().recovery_failures, 2U) << "waiting does not cure this: ask rarely";
    EXPECT_EQ(books.snapshots, 0U);
    const auto not_ready = std::to_underlying(wire::RecoveryRejectReason::NotReady);
    EXPECT_GE(service_->stats().rejected[not_ready], 1U);
}

// Wire version 5 and the recovery service. The head of every snapshot and
// replay names the venue that made it, and the receiver believes it no more
// readily than it believes a datagram.
TEST_F(FeedRecoveryTest, ALaterGenerationIsBegunWithASnapshotAndAnOldServiceIsNotBelieved) {
    recovery::ServiceConfig service;
    service.venue = generation(3);
    service.epoch = 100;
    start_venue(service, venue_at(3, 100));
    const auto datagrams = publish(40);

    follows_ = {};
    Receiver receiver;
    init(receiver, false, false, recovery_);
    Books books;
    converse(receiver, books);
    ASSERT_FALSE(receiver.stale());
    ASSERT_EQ(books.snapshots, 1U);
    ASSERT_EQ(receiver.following().venue, generation(3));

    // The venue starts again, and its first datagram arrives. The service
    // this receiver knows of is still the old venue's.
    EXPECT_EQ(receiver.ingest(stamped(datagrams[0], generation(4), 200, 1), books), 0U)
        << "the new stream was delivered into books of the old one";
    EXPECT_TRUE(receiver.stale());
    EXPECT_EQ(receiver.stats().venue_restarts, 1U);
    EXPECT_EQ(receiver.stats().stale_periods, 2U);
    EXPECT_EQ(receiver.next_sequence(), 0U) << "it kept its place in a stream that is over";

    ASSERT_TRUE(talk_until(receiver, books, [&] { return receiver.stats().stale_venue != 0; }))
        << "the old service was never asked, or was believed";
    talk_for(receiver, books, std::chrono::milliseconds(150));
    EXPECT_TRUE(receiver.stale()) << "it took its new books from the venue that was replaced";
    EXPECT_EQ(receiver.stats().stale_venue, 1U);
    EXPECT_EQ(books.snapshots, 1U) << "a snapshot of the old venue reached the handler";
    EXPECT_GE(receiver.stats().recovery_failures, 1U);
    EXPECT_EQ(receiver.stats().snapshots, 1U);
    EXPECT_EQ(receiver.following().venue, generation(4));
}

TEST_F(FeedRecoveryTest, AServiceOfALaterGenerationIsFollowedAndAskedAgainForItsBooks) {
    recovery::ServiceConfig service;
    service.venue = generation(4);
    service.epoch = 200;
    start_venue(service, venue_at(4, 200));
    const auto datagrams = publish(300);

    follows_ = {};
    Receiver receiver;
    init(receiver, false, false, recovery_);
    Books books;
    // The last thing heard on the group was the venue before, a long way
    // into a stream that is now over.
    EXPECT_EQ(receiver.ingest(stamped(datagrams[0], generation(3), 100, 5000), books), 0U);
    ASSERT_EQ(receiver.following().venue, generation(3));

    converse(receiver, books);
    ASSERT_FALSE(receiver.stale()) << "it is still waiting for the old stream to catch up";
    EXPECT_EQ(receiver.stats().venue_restarts, 1U);
    EXPECT_EQ(receiver.following().venue, generation(4));
    EXPECT_EQ(receiver.following().epoch, 200U);
    EXPECT_EQ(receiver.next_sequence(), 301U);
    EXPECT_EQ(books.snapshots, 1U) << "the answer that told it of the restart was not the one "
                                      "it had asked the new venue for";
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
    EXPECT_EQ(books.misfits, 0U);
    EXPECT_EQ(receiver.stats().stale_periods, 1U);
    EXPECT_EQ(receiver.stats().stale_venue, 0U);
}

TEST_F(FeedRecoveryTest, AReplayKeptByAVenueThatWasReplacedIsNotBelieved) {
    recovery::ServiceConfig service;
    service.venue = generation(4);
    service.epoch = 200;
    start_venue(service, venue_at(4, 200));
    const auto datagrams = publish(300);
    const std::uint16_t first_count = header_of(datagrams[0]).count;
    ASSERT_LT(first_count, 300);

    // The receiver follows generation 5, which numbers its stream as any
    // generation does. It misses some of it, and the only service it knows
    // of is the one generation 4 left running, which holds messages under
    // the very numbers that are missing.
    follows_ = {};
    Receiver receiver;
    init(receiver, true, false, recovery_);
    Books books;
    EXPECT_EQ(receiver.ingest(stamped(datagrams[0], generation(5), 300), books), first_count);
    EXPECT_EQ(receiver.ingest(stamped(datagrams[0], generation(5), 300, 250), books), 0U);
    ASSERT_TRUE(receiver.recovering());

    ASSERT_TRUE(talk_until(receiver, books, [&] {
        return receiver.stats().stale_venue != 0 || receiver.stats().replayed != 0;
    })) << "the service was never asked, so nothing was put to the test";
    talk_for(receiver, books, std::chrono::milliseconds(150));
    EXPECT_TRUE(receiver.stale());
    EXPECT_EQ(receiver.stats().replays, 1U);
    EXPECT_EQ(receiver.stats().stale_venue, 1U);
    EXPECT_EQ(receiver.stats().replayed, 0U) << "messages of the old venue filled the gap";
    EXPECT_EQ(receiver.next_sequence(), std::uint64_t{first_count} + 1);
    EXPECT_EQ(books.feed_sequences.size(), first_count);
    EXPECT_EQ(receiver.following().venue, generation(5));
}

TEST_F(FeedRecoveryTest, AServiceThatIsATwinOfTheVenueHeardIsNotBelieved) {
    recovery::ServiceConfig service;
    service.venue = generation(4);
    service.epoch = 201;
    start_venue(service, venue_at(4, 200));

    follows_ = {};
    Receiver receiver;
    init(receiver, false, false, recovery_);
    Books books;
    for (const auto& datagram : publish(20)) {
        EXPECT_EQ(receiver.ingest(datagram, books), 0U);
    }
    ASSERT_EQ(receiver.following().epoch, 200U);

    ASSERT_TRUE(talk_until(receiver, books, [&] {
        return receiver.stats().twin_venue != 0 || books.snapshots != 0;
    })) << "the service was never asked, so nothing was put to the test";
    talk_for(receiver, books, std::chrono::milliseconds(150));
    EXPECT_TRUE(receiver.stale());
    EXPECT_EQ(receiver.stats().twin_venue, 1U);
    EXPECT_EQ(books.snapshots, 0U);
    EXPECT_EQ(receiver.stats().snapshots, 0U);
    EXPECT_EQ(receiver.following().epoch, 200U);
}

// The promise of step 5, with the network at its worst: datagrams dropped
// one in five, and twice nothing at all for a long while. Whatever
// happens, the subscriber's books end as the venue's, and it never claimed
// to be whole when it was not.
TEST_F(FeedRecoveryTest, WhateverTheNetworkLosesTheBooksEndRight) {
    recovery::ServiceConfig service;
    service.history_messages = 1024;
    service.max_replay_messages = 1024;
    service.requests_per_second = 10'000;
    service.snapshot_interval = core::Nanos{1};
    start_venue(service);
    Receiver receiver;
    init(receiver, false, true, recovery_);
    Books books;
    std::mt19937_64 rng{7};
    int blackout = 0;
    std::uint64_t dropped = 0;
    for (int round = 0; round < 40 && !HasFailure(); ++round) {
        // One silence longer than the service's history, which takes a
        // snapshot to get over, and one shorter, which a replay covers.
        blackout = (round == 10) ? 9 : (round == 28) ? 5 : blackout;
        const std::uint32_t adds =
            (blackout != 0) ? 150 : 1 + static_cast<std::uint32_t>(rng() % 40);
        for (const auto& datagram : publish(adds)) {
            if (blackout != 0 || rng() % 5 == 0) {
                ++dropped;
                continue;
            }
            static_cast<void>(receiver.ingest(datagram, books));
        }
        blackout -= (blackout != 0) ? 1 : 0;
        talk_for(receiver, books, std::chrono::milliseconds(2));
        if (!receiver.stale() && !receiver.recovering()) {
            // Whenever it says it is whole, its books are the venue's as of
            // the last message it was given.
            ASSERT_EQ(books.misfits, 0U);
        }
    }
    // One last datagram gets through, so it knows how far the stream went.
    for (const auto& datagram : publish(1)) {
        static_cast<void>(receiver.ingest(datagram, books));
    }
    converse(receiver, books);

    ASSERT_GT(dropped, 20U);
    ASSERT_FALSE(receiver.stale());
    EXPECT_EQ(receiver.next_sequence(), publisher_->next_sequence(0));
    EXPECT_EQ(books.snapshot(), truth_.snapshot());
    EXPECT_EQ(books.misfits, 0U);
    EXPECT_EQ(receiver.stats().lost, 0U);
    EXPECT_TRUE(in_order(books.feed_sequences));
    EXPECT_GT(receiver.stats().stale_periods, 1U) << "nothing was bad enough to need the service";
    EXPECT_GT(books.snapshots, 1U) << "no gap outran the history, so snapshots were not tried";
    EXPECT_GT(receiver.stats().replayed, 0U);
    EXPECT_GT(receiver.stats().requests, 0U);
}

TEST(FeedMulticast, RealGroupOnThisHost) {
    auto shard = std::make_unique<engine::Shard>();
    ASSERT_EQ(shard->init(test::small_shard()), Status::Ok);

    // An administratively scoped group, for use within one site.
    const net::Endpoint group{net::ipv4(239, 255, 42, 99), 47321};
    ReceiverConfig receiver_config;
    receiver_config.listen = group;
    receiver_config.stream_id = 2;
    receiver_config.follows.allow_unmanaged = true;
    Receiver receiver;
    if (const Status status = receiver.init(receiver_config); status != Status::Ok) {
        GTEST_SKIP() << "cannot join a multicast group here: " << core::to_string(status);
    }

    engine::Shard* const shards[] = {shard.get()};
    const net::Endpoint destinations[] = {group};
    PublisherConfig config;
    config.shards = shards;
    config.destinations = destinations;
    config.retransmit_listen = {net::kLoopback, 0};
    Publisher publisher;
    if (const Status status = publisher.init(config); status != Status::Ok) {
        GTEST_SKIP() << "cannot send to a multicast group here: " << core::to_string(status);
    }

    for (std::uint64_t i = 0; i < 10; ++i) {
        ASSERT_TRUE(shard->commands().try_push(new_order(1, 3, Side::Buy, 950, 1, i)));
    }
    while (shard->poll() != 0) {
    }
    static_cast<void>(publisher.poll());

    Delivered delivered;
    for (int round = 0; round < 5000 && delivered.sequences.size() < 10; ++round) {
        static_cast<void>(receiver.poll(delivered));
        ::usleep(100);
    }
    if (delivered.sequences.empty()) {
        GTEST_SKIP() << "multicast is not routed on this host (sent "
                     << publisher.stats().datagrams << " datagrams, " << publisher.stats().send_failures
                     << " refused)";
    }
    EXPECT_EQ(delivered.sequences.size(), 10U);
    EXPECT_TRUE(delivered.contiguous_from(1));
}

}  // namespace
}  // namespace planck::feed
