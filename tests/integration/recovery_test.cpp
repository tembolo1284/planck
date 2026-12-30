#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "planck/engine/shard.hpp"
#include "planck/feed/publisher.hpp"
#include "planck/net/socket.hpp"
#include "planck/recovery/book_image.hpp"
#include "planck/recovery/service.hpp"
#include "planck/wire/codec.hpp"
#include "support/fixtures.hpp"
#include "support/shard_harness.hpp"

namespace planck::recovery {
namespace {

using core::Status;
using wire::RecoveryRejectReason;
using Bytes = std::vector<std::byte>;

constexpr std::uint16_t kStream = 2;
constexpr std::uint64_t kSecond = 1'000'000'000;

// The service's clock. A test moves it.
std::uint64_t g_now = 0;
std::uint64_t test_clock() noexcept {
    return g_now;
}

template <typename T>
Bytes bytes_of(const T& message) {
    const auto* const first = reinterpret_cast<const std::byte*>(&message);
    return {first, first + sizeof(T)};
}

class RecoveryTest : public ::testing::Test {
protected:
    void start(ServiceConfig config = {}, std::uint32_t orders = 4096) {
        g_now = 100 * kSecond;
        streams_ = {StreamConfig{kStream, orders}};
        config.streams = streams_;
        config.listen = {net::kLoopback, 0};
        config.clock = test_clock;
        service_ = std::make_unique<Service>();
        ASSERT_EQ(service_->init(config), Status::Ok);
        ASSERT_EQ(service_->local_endpoint(server_), Status::Ok);
        sequence_ = 0;
        fed_.clear();
    }

    // ---- the feed, as the publisher would hand it over ----

    template <typename T>
    void publish(const T& message) {
        feed::FeedRecord record;
        record.sequence = ++sequence_;
        record.event.length = sizeof(T);
        std::memcpy(record.event.bytes.data(), &message, sizeof(T));
        if (!service_->tee(0)->try_push(record)) {
            static_cast<void>(service_->poll());
            ASSERT_TRUE(service_->tee(0)->try_push(record));
        }
        fed_.push_back(bytes_of(message));
    }
    void add(std::uint64_t order_id, std::int32_t price = 1000, std::uint32_t qty = 5) {
        wire::MdAddOrder message;
        message.symbol_id = 3;
        message.side = 1;
        message.order_id = order_id;
        message.price = price;
        message.qty = qty;
        message.timestamp = 7000 + order_id;
        publish(message);
    }
    void fill(std::uint64_t order_id, std::uint32_t qty) {
        wire::MdExecuted message;
        message.symbol_id = 3;
        message.order_id = order_id;
        message.match_id = sequence_;
        message.qty = qty;
        message.price = 1000;
        publish(message);
    }
    void remove(std::uint64_t order_id) {
        wire::MdDeleted message;
        message.symbol_id = 3;
        message.order_id = order_id;
        publish(message);
    }
    void settle() {
        for (int i = 0; i < 64 && service_->poll() != 0; ++i) {
        }
    }

    // ---- a subscriber ----

    net::Socket connect() {
        net::Socket socket;
        EXPECT_EQ(net::tcp_connect(server_, socket), Status::Ok);
        return socket;
    }
    template <typename T>
    void send(net::Socket& socket, const T& message) {
        const Bytes bytes = bytes_of(message);
        const net::IoResult result = socket.send(bytes);
        ASSERT_EQ(result.status, Status::Ok);
        ASSERT_EQ(result.bytes, bytes.size());
    }
    void ask_snapshot(net::Socket& socket, std::uint16_t stream = kStream) {
        wire::SnapshotRequest request;
        request.stream_id = stream;
        send(socket, request);
    }
    void ask_replay(net::Socket& socket, std::uint64_t first, std::uint32_t count,
                    std::uint16_t stream = kStream) {
        wire::ReplayRequest request;
        request.stream_id = stream;
        request.first_sequence = first;
        request.count = count;
        send(socket, request);
    }

    // Exactly `count` bytes, driving the service meanwhile. Fewer if the
    // connection closes or five seconds pass.
    Bytes read(net::Socket& socket, std::size_t count) {
        Bytes out(count);
        std::size_t have = 0;
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (have < count && std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(service_->poll());
            const net::IoResult result = socket.receive(std::span<std::byte>{out}.subspan(have));
            if (result.status == Status::Ok) {
                have += result.bytes;
            } else if (result.status != Status::WouldBlock) {
                break;
            }
        }
        out.resize(have);
        return out;
    }
    template <typename T>
    T read_message(net::Socket& socket) {
        T message;
        const Bytes bytes = read(socket, sizeof(T));
        EXPECT_EQ(bytes.size(), sizeof(T)) << "the answer did not come";
        EXPECT_EQ(wire::decode(bytes, message), Status::Ok) << "not the message expected";
        return message;
    }
    RecoveryRejectReason read_reject(net::Socket& socket) {
        return read_message<wire::RecoveryRejected>(socket).reason;
    }
    // True once the service has closed the connection.
    bool closed(net::Socket& socket) {
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        std::array<std::byte, 4096> sink{};
        while (std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(service_->poll());
            const net::IoResult result = socket.receive(sink);
            if (result.status != Status::Ok && result.status != Status::WouldBlock) {
                return true;
            }
        }
        return false;
    }
    // Everything the service sends until it closes the connection.
    Bytes read_to_the_end(net::Socket& socket) {
        Bytes out;
        std::vector<std::byte> chunk(std::size_t{256} << 10);
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < give_up) {
            static_cast<void>(service_->poll());
            const net::IoResult result = socket.receive(chunk);
            if (result.status == Status::Ok) {
                out.insert(out.end(), chunk.begin(),
                           chunk.begin() + static_cast<long>(result.bytes));
            } else if (result.status != Status::WouldBlock) {
                return out;
            }
        }
        ADD_FAILURE() << "the connection was never closed";
        return out;
    }
    // A whole snapshot answer, as bytes.
    Bytes read_snapshot(net::Socket& socket) {
        Bytes out = read(socket, sizeof(wire::SnapshotBegin));
        wire::SnapshotBegin begin;
        if (wire::decode(out, begin) != Status::Ok) {
            ADD_FAILURE() << "no SnapshotBegin";
            return out;
        }
        const Bytes rest =
            read(socket, begin.orders * sizeof(wire::MdAddOrder) + sizeof(wire::SnapshotEnd));
        out.insert(out.end(), rest.begin(), rest.end());
        return out;
    }
    // What a BookImage that heard the first `messages` of the feed says.
    Bytes expected_snapshot(std::size_t messages) {
        BookImage image;
        EXPECT_EQ(image.init(streams_[0].order_capacity), Status::Ok);
        for (std::size_t i = 0; i < messages; ++i) {
            EXPECT_EQ(image.apply(i + 1, fed_[i]), Status::Ok);
        }
        Bytes out(BookImage::snapshot_bytes(image.orders()));
        EXPECT_EQ(image.snapshot(kStream, out), out.size());
        return out;
    }

    std::array<StreamConfig, 1> streams_{};
    std::unique_ptr<Service> service_;
    net::Endpoint server_{};
    std::uint64_t sequence_ = 0;
    std::vector<Bytes> fed_;
};

TEST(RecoveryConfigTest, RejectsBadConfigurations) {
    const std::array<StreamConfig, 1> one{StreamConfig{kStream, 64}};
    const std::array<StreamConfig, 2> twice{StreamConfig{kStream, 64}, StreamConfig{kStream, 64}};
    const auto init_with = [&one](auto&& change) {
        ServiceConfig config;
        config.streams = one;
        config.listen = {net::kLoopback, 0};
        change(config);
        return std::make_unique<Service>()->init(config);
    };
    EXPECT_EQ(init_with([](ServiceConfig&) {}), Status::Ok);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.streams = {}; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([&](ServiceConfig& c) { c.streams = twice; }), Status::Duplicate);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.tee_capacity = 1000; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.history_messages = 1000; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.history_messages = 16; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.max_connections = 0; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.max_connections = 257; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.max_per_address = 0; }), Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.max_replay_messages = 0; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.max_replay_messages = (1U << 16) + 1; }),
              Status::InvalidArgument)
        << "a replay cannot be longer than the history";
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.requests_per_second = 0; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.send_buffer_bytes = 100; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.idle_timeout = core::Nanos{0}; }),
              Status::InvalidArgument);
    EXPECT_EQ(init_with([](ServiceConfig& c) { c.answer_timeout = core::Nanos{0}; }),
              Status::InvalidArgument);
}

TEST_F(RecoveryTest, AStreamThatHasSaidNothingHasAnEmptySnapshot) {
    start();
    net::Socket client = connect();
    ask_snapshot(client);
    const auto begin = read_message<wire::SnapshotBegin>(client);
    EXPECT_EQ(begin.stream_id, kStream);
    EXPECT_EQ(begin.last_sequence, 0U);
    EXPECT_EQ(begin.orders, 0U);
    EXPECT_EQ(begin.venue, wire::VenueId{}) << "a service given no identity names none";
    EXPECT_EQ(begin.epoch, 0U);
    const auto end = read_message<wire::SnapshotEnd>(client);
    EXPECT_EQ(end.stream_id, kStream);
    EXPECT_EQ(end.last_sequence, 0U);
}

TEST_F(RecoveryTest, ASnapshotIsTheBooksAsTheFeedLeftThem) {
    start();
    add(1);
    add(2, 1001, 9);
    add(3);
    fill(2, 4);
    remove(1);
    settle();
    EXPECT_EQ(service_->last_sequence(0), 5U);

    net::Socket client = connect();
    ask_snapshot(client);
    const Bytes snapshot = read_snapshot(client);
    EXPECT_EQ(snapshot, expected_snapshot(5));

    wire::SnapshotBegin begin;
    ASSERT_EQ(wire::decode(snapshot, begin), Status::Ok);
    EXPECT_EQ(begin.last_sequence, 5U);
    EXPECT_EQ(begin.orders, 2U);
    wire::MdAddOrder first;
    ASSERT_EQ(wire::decode(std::span{snapshot}.subspan(sizeof(begin)), first), Status::Ok);
    EXPECT_EQ(first.order_id, 2U) << "oldest first";
    EXPECT_EQ(first.qty, 5U) << "what is still open";
    EXPECT_EQ(service_->stats().snapshots_made, 1U);
    EXPECT_EQ(service_->stats().messages, 5U);
}

// Wire version 5: a snapshot and a replay both begin by naming the venue
// whose feed they stand in for, and which start of it.
TEST_F(RecoveryTest, EveryAnswerNamesTheVenueAndItsStart) {
    const wire::VenueId venue{.history_high = 0x2122'2324'2526'2728,
                              .history_low = 0x3132'3334'3536'3738,
                              .generation = 4};
    const std::uint64_t epoch = 0x0BAD'5EED'0000'0007;
    ServiceConfig config;
    config.venue = venue;
    config.epoch = epoch;
    start(config);
    add(1);
    add(2, 1001, 9);
    settle();

    // The books are the image's. Only the two names are the service's.
    wire::SnapshotBegin expected_begin;
    Bytes expected = expected_snapshot(2);
    ASSERT_EQ(wire::decode(expected, expected_begin), Status::Ok);
    expected_begin.venue = venue;
    expected_begin.epoch = epoch;
    std::memcpy(expected.data(), &expected_begin, sizeof(expected_begin));

    net::Socket client = connect();
    ask_snapshot(client);
    const Bytes snapshot = read_snapshot(client);
    EXPECT_EQ(snapshot, expected);
    wire::SnapshotBegin begin;
    ASSERT_EQ(wire::decode(snapshot, begin), Status::Ok);
    EXPECT_EQ(begin.venue, venue);
    EXPECT_EQ(begin.epoch, epoch);
    EXPECT_EQ(begin.orders, 2U);

    // Asked again at once, the service sends the snapshot it has already
    // made. That one is named as well.
    ask_snapshot(client);
    EXPECT_EQ(read_snapshot(client), expected);
    EXPECT_EQ(service_->stats().snapshots_made, 1U);

    ask_replay(client, 1, 2);
    const auto replay = read_message<wire::ReplayBegin>(client);
    EXPECT_EQ(replay.venue, venue);
    EXPECT_EQ(replay.epoch, epoch);
    ASSERT_EQ(replay.count, 2U);
    EXPECT_EQ(read(client, fed_[0].size()), fed_[0]);
    EXPECT_EQ(read(client, fed_[1].size()), fed_[1]);
}

TEST_F(RecoveryTest, AReplayIsTheMessagesAsTheyWerePublished) {
    start();
    for (std::uint64_t id = 1; id <= 10; ++id) {
        add(id);
    }
    settle();
    net::Socket client = connect();
    ask_replay(client, 4, 3);
    const auto begin = read_message<wire::ReplayBegin>(client);
    EXPECT_EQ(begin.stream_id, kStream);
    EXPECT_EQ(begin.first_sequence, 4U);
    ASSERT_EQ(begin.count, 3U);
    for (std::size_t i = 3; i < 6; ++i) {
        EXPECT_EQ(read(client, fed_[i].size()), fed_[i]) << "message " << i + 1;
    }
    EXPECT_EQ(service_->stats().replayed_messages, 3U);

    // Asked for more than there is: told how many are coming, and sent those.
    ask_replay(client, 9, 100);
    const auto short_begin = read_message<wire::ReplayBegin>(client);
    EXPECT_EQ(short_begin.first_sequence, 9U);
    ASSERT_EQ(short_begin.count, 2U);
    EXPECT_EQ(read(client, 32), fed_[8]);
    EXPECT_EQ(read(client, 32), fed_[9]);
}

TEST_F(RecoveryTest, ALongReplayComesWholeAndInOrder) {
    ServiceConfig config;
    config.history_messages = 1U << 12;
    config.max_replay_messages = 1U << 12;
    start(config);
    // Adds and deletes in turn, so messages differ in length and the books
    // stay small.
    for (std::uint64_t id = 1; id <= 2000; ++id) {
        add(id);
        if (id % 3 != 0) {
            remove(id);
        }
    }
    settle();
    net::Socket client = connect();
    ask_replay(client, 1, 1U << 12);
    const auto begin = read_message<wire::ReplayBegin>(client);
    ASSERT_EQ(begin.count, fed_.size());
    for (std::size_t i = 0; i < fed_.size(); ++i) {
        ASSERT_EQ(read(client, fed_[i].size()), fed_[i]) << "message " << i + 1;
    }
}

TEST_F(RecoveryTest, WhatCannotBeAnsweredIsRefusedWithTheReason) {
    ServiceConfig config;
    config.history_messages = 1024;
    config.max_replay_messages = 100;
    config.requests_per_second = 1000;
    start(config);
    for (std::uint64_t id = 1; id <= 1030; ++id) {
        add(id);
        remove(id);
    }
    settle();
    const std::uint64_t last = service_->last_sequence(0);
    ASSERT_EQ(last, 2060U);
    net::Socket client = connect();

    ask_replay(client, last - 1024, 10);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::TooOld);
    ask_replay(client, 0, 10);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::TooOld) << "there is no message 0";
    ask_replay(client, last - 1023, 1);
    EXPECT_EQ(read_message<wire::ReplayBegin>(client).count, 1U) << "the oldest one still held";
    EXPECT_EQ(read(client, fed_[last - 1024].size()), fed_[last - 1024]);

    ask_replay(client, last + 1, 10);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::NotYet);
    ask_replay(client, last, 101);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::TooMany);
    ask_replay(client, last, 1, 9);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::UnknownStream);
    ask_snapshot(client, 9);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::UnknownStream);

    wire::SnapshotRequest old_snapshot;
    old_snapshot.protocol_version = 3;
    old_snapshot.stream_id = kStream;
    send(client, old_snapshot);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::UnsupportedVersion);
    wire::ReplayRequest old_replay;
    old_replay.protocol_version = 6;
    old_replay.stream_id = kStream;
    old_replay.first_sequence = last;
    old_replay.count = 1;
    send(client, old_replay);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::UnsupportedVersion);

    const ServiceStats& stats = service_->stats();
    EXPECT_EQ(stats.rejected[std::to_underlying(RecoveryRejectReason::TooOld)], 2U);
    EXPECT_EQ(stats.rejected[std::to_underlying(RecoveryRejectReason::UnknownStream)], 2U);
    EXPECT_EQ(stats.rejected[std::to_underlying(RecoveryRejectReason::UnsupportedVersion)], 2U);
    EXPECT_EQ(service_->connections(), 1U) << "a refusal is an answer, not a hang-up";
}

TEST_F(RecoveryTest, RequestsSentTogetherAreAnsweredInTurn) {
    start();
    add(1);
    add(2);
    settle();
    net::Socket client = connect();
    Bytes both = bytes_of([] {
        wire::ReplayRequest request;
        request.stream_id = kStream;
        request.first_sequence = 2;
        request.count = 1;
        return request;
    }());
    wire::SnapshotRequest second;
    second.stream_id = kStream;
    const Bytes tail = bytes_of(second);
    both.insert(both.end(), tail.begin(), tail.end());
    ASSERT_EQ(client.send(both).bytes, both.size());

    EXPECT_EQ(read_message<wire::ReplayBegin>(client).count, 1U);
    EXPECT_EQ(read(client, 32), fed_[1]);
    EXPECT_EQ(read_snapshot(client), expected_snapshot(2));
}

TEST_F(RecoveryTest, AnythingThatIsNotARequestEndsTheConnection) {
    start();
    {
        net::Socket client = connect();
        send(client, wire::Heartbeat{});
        EXPECT_TRUE(closed(client)) << "a message of the order entry protocol";
    }
    {
        net::Socket client = connect();
        send(client, wire::SnapshotBegin{});
        EXPECT_TRUE(closed(client)) << "an answer sent as a question";
    }
    {
        net::Socket client = connect();
        const std::array<std::byte, 8> junk{std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
                                            std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
                                            std::byte{0xFF}, std::byte{0xFF}};
        ASSERT_EQ(client.send(junk).status, Status::Ok);
        EXPECT_TRUE(closed(client)) << "bytes that are no message";
    }
    {
        net::Socket client = connect();
        wire::ReplayRequest request;
        request.stream_id = kStream;
        request.first_sequence = 1;
        request.count = 1;
        request.reserved = 1;
        send(client, request);
        EXPECT_TRUE(closed(client)) << "a reserved field that is not zero";
    }
    EXPECT_EQ(service_->stats().protocol_errors, 4U);
    EXPECT_EQ(service_->connections(), 0U);
}

TEST_F(RecoveryTest, ARequestThatArrivesInPiecesIsStillOne) {
    start();
    add(1);
    settle();
    net::Socket client = connect();
    wire::SnapshotRequest request;
    request.stream_id = kStream;
    const Bytes bytes = bytes_of(request);
    for (const std::byte byte : bytes) {
        ASSERT_EQ(client.send(std::span{&byte, 1}).status, Status::Ok);
        settle();
    }
    EXPECT_EQ(read_snapshot(client), expected_snapshot(1));
}

TEST_F(RecoveryTest, OneAddressGetsOnlySoManyConnections) {
    ServiceConfig config;
    config.max_per_address = 2;
    start(config);
    net::Socket first = connect();
    net::Socket second = connect();
    settle();
    net::Socket third = connect();
    EXPECT_TRUE(closed(third));
    EXPECT_EQ(service_->connections(), 2U);
    EXPECT_EQ(service_->stats().connections_refused, 1U);

    // The ones that were let in still work, and a place freed is a place.
    ask_snapshot(first);
    EXPECT_EQ(read_snapshot(first), expected_snapshot(0));
    second.close();
    settle();
    g_now += kSecond;
    settle();
    net::Socket fourth = connect();
    ask_snapshot(fourth);
    EXPECT_EQ(read_snapshot(fourth), expected_snapshot(0));
}

TEST_F(RecoveryTest, TheServiceTakesOnlySoManyConnectionsInAll) {
    ServiceConfig config;
    config.max_connections = 3;
    config.max_per_address = 100;
    start(config);
    std::vector<net::Socket> held;
    for (int i = 0; i < 3; ++i) {
        held.push_back(connect());
    }
    settle();
    net::Socket extra = connect();
    EXPECT_TRUE(closed(extra));
    EXPECT_EQ(service_->connections(), 3U);
    EXPECT_EQ(service_->stats().connections_refused, 1U);
}

TEST_F(RecoveryTest, AConnectionThatAsksTooOftenIsToldBusy) {
    ServiceConfig config;
    config.requests_per_second = 3;
    start(config);
    add(1);
    settle();
    net::Socket client = connect();
    for (int i = 0; i < 3; ++i) {
        ask_replay(client, 1, 1);
        EXPECT_EQ(read_message<wire::ReplayBegin>(client).count, 1U) << "request " << i;
        EXPECT_EQ(read(client, 32), fed_[0]);
    }
    ask_replay(client, 1, 1);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::Busy);
    ask_snapshot(client);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::Busy);

    // A third of a second buys one request, and no more.
    g_now += kSecond / 3 + 1;
    ask_replay(client, 1, 1);
    EXPECT_EQ(read_message<wire::ReplayBegin>(client).count, 1U);
    EXPECT_EQ(read(client, 32), fed_[0]);
    ask_replay(client, 1, 1);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::Busy);

    // A long silence buys one burst, not a hoard.
    g_now += 3600 * kSecond;
    net::Socket fresh = connect();  // keeps the idle rule out of this
    for (int i = 0; i < 3; ++i) {
        ask_replay(fresh, 1, 1);
        EXPECT_EQ(read_message<wire::ReplayBegin>(fresh).count, 1U);
        EXPECT_EQ(read(fresh, 32), fed_[0]);
    }
    ask_replay(fresh, 1, 1);
    EXPECT_EQ(read_reject(fresh), RecoveryRejectReason::Busy);
    EXPECT_EQ(service_->stats().rejected[std::to_underlying(RecoveryRejectReason::Busy)], 4U);
}

TEST_F(RecoveryTest, SnapshotsAskedForTogetherAreOneSnapshot) {
    ServiceConfig config;
    config.snapshot_interval = core::Nanos{kSecond};
    start(config);
    add(1);
    settle();
    net::Socket first = connect();
    net::Socket second = connect();
    ask_snapshot(first);
    EXPECT_EQ(read_snapshot(first), expected_snapshot(1));

    // The feed moves on. Inside the interval the second asker still gets
    // the snapshot already made: older, and exactly as usable.
    add(2);
    settle();
    g_now += kSecond / 2;
    ask_snapshot(second);
    EXPECT_EQ(read_snapshot(second), expected_snapshot(1));
    EXPECT_EQ(service_->stats().snapshots_made, 1U);
    EXPECT_EQ(service_->stats().snapshot_requests, 2U);

    g_now += kSecond;
    ask_snapshot(second);
    EXPECT_EQ(read_snapshot(second), expected_snapshot(2));
    EXPECT_EQ(service_->stats().snapshots_made, 2U);
}

TEST_F(RecoveryTest, AConnectionThatAsksNothingIsClosed) {
    ServiceConfig config;
    config.idle_timeout = core::Nanos{5 * kSecond};
    start(config);
    net::Socket quiet = connect();
    net::Socket busy = connect();
    settle();
    g_now += 4 * kSecond;
    ask_snapshot(busy);
    EXPECT_EQ(read_snapshot(busy), expected_snapshot(0));
    g_now += 2 * kSecond;
    EXPECT_TRUE(closed(quiet));
    EXPECT_EQ(service_->connections(), 1U) << "the one that asked is still there";
    EXPECT_EQ(service_->stats().timeouts, 1U);
}

// A subscriber that asks for a great deal and then does not read it.
class RecoveryStallTest : public RecoveryTest {
protected:
    static constexpr std::uint32_t kOrders = 250'000;  // a 10 MB snapshot

    void fill_books() {
        for (std::uint64_t id = 1; id <= kOrders; ++id) {
            add(id);
            if (id % 4096 == 0) {
                settle();
            }
        }
        settle();
        ASSERT_EQ(service_->last_sequence(0), kOrders);
    }
};

TEST_F(RecoveryStallTest, AnAnswerNobodyReadsIsGivenUpOn) {
    ServiceConfig config;
    config.answer_timeout = core::Nanos{2 * kSecond};
    config.snapshot_interval = core::Nanos{kSecond / 10};
    start(config, kOrders);
    fill_books();

    net::Socket deaf = connect();
    ask_snapshot(deaf);
    settle();
    ASSERT_EQ(service_->connections(), 1U);
    ASSERT_LT(service_->stats().bytes_out, BookImage::snapshot_bytes(kOrders))
        << "the whole snapshot fitted in the kernel's buffers, so this shows nothing";

    // While it is held up, its snapshot is too old to share and cannot be
    // written over. Others are told so, at once, and can ask again.
    g_now += kSecond;
    net::Socket other = connect();
    ask_snapshot(other);
    EXPECT_EQ(read_reject(other), RecoveryRejectReason::Busy);

    g_now += kSecond + 1;
    settle();
    EXPECT_EQ(service_->connections(), 1U) << "the deaf one is gone";
    EXPECT_EQ(service_->stats().timeouts, 1U);
    ask_snapshot(other);
    const Bytes snapshot = read_snapshot(other);
    EXPECT_EQ(snapshot.size(), BookImage::snapshot_bytes(kOrders));
    EXPECT_EQ(snapshot, expected_snapshot(kOrders));
    EXPECT_EQ(service_->stats().snapshots_made, 2U);
}

TEST_F(RecoveryStallTest, AReplayOvertakenByTheFeedIsCutShortNotMadeUp) {
    ServiceConfig config;
    config.history_messages = 1U << 18;
    config.max_replay_messages = 1U << 18;
    config.answer_timeout = core::Nanos{3600 * kSecond};
    start(config, 64);
    const std::uint64_t history = 1U << 18;
    for (std::uint64_t i = 0; i < history / 2; ++i) {
        add(1);
        remove(1);
        if (i % 4096 == 0) {
            settle();
        }
    }
    settle();
    ASSERT_EQ(service_->last_sequence(0), history);

    net::Socket deaf = connect();
    ask_replay(deaf, 1, 1U << 18);
    settle();
    ASSERT_EQ(service_->connections(), 1U);
    const std::uint64_t sent = service_->stats().replayed_messages;
    ASSERT_LT(sent, history) << "the whole replay fitted in the kernel's buffers";

    // The feed laps the history while the answer is stuck.
    for (std::uint64_t i = 0; i < history / 2; ++i) {
        add(1);
        remove(1);
        if (i % 4096 == 0) {
            settle();
        }
    }
    settle();

    // Now it reads. It gets what was already on its way, true to the feed,
    // and then the connection ends: never a message from the wrong place.
    const Bytes all = read_to_the_end(deaf);
    wire::ReplayBegin begin;
    ASSERT_EQ(wire::decode(all, begin), Status::Ok);
    ASSERT_EQ(begin.count, history);
    std::span<const std::byte> rest = std::span{all}.subspan(sizeof(begin));
    std::uint64_t got = 0;
    for (; got < history && rest.size() >= fed_[got].size(); ++got) {
        const Bytes message{rest.begin(), rest.begin() + static_cast<long>(fed_[got].size())};
        ASSERT_EQ(message, fed_[got]) << "message " << got + 1;
        rest = rest.subspan(fed_[got].size());
    }
    EXPECT_TRUE(rest.empty()) << "the answer was cut in the middle of a message";
    EXPECT_LT(got, history);
    EXPECT_GE(got, sent - 512) << "what had been sent should arrive";
    EXPECT_EQ(service_->stats().replay_overruns, 1U);
    EXPECT_EQ(service_->connections(), 0U);
}

TEST_F(RecoveryTest, AFeedWithAHoleInItIsNotVouchedFor) {
    start();
    add(1);
    add(2);
    settle();
    net::Socket client = connect();
    ask_snapshot(client);
    EXPECT_EQ(read_snapshot(client), expected_snapshot(2));

    // The publisher found the ring full once: message 3 never came.
    ++sequence_;
    fed_.emplace_back();
    add(4);
    add(5);
    settle();
    EXPECT_TRUE(service_->lost(0));
    EXPECT_EQ(service_->last_sequence(0), 2U);
    EXPECT_EQ(service_->stats().streams_lost, 1U) << "lost once, however much follows";

    g_now += kSecond;
    ask_snapshot(client);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::NotReady);
    ask_replay(client, 1, 2);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::NotReady);
}

TEST_F(RecoveryTest, AFeedThatDoesNotFitTheBooksIsNotVouchedFor) {
    start();
    add(1);
    remove(7);  // an order nobody added
    add(2);
    settle();
    EXPECT_TRUE(service_->lost(0));
    net::Socket client = connect();
    ask_snapshot(client);
    EXPECT_EQ(read_reject(client), RecoveryRejectReason::NotReady);
}

// ---- with a real shard and the real publisher ----

Bytes snapshot_of(const BookImage& image) {
    Bytes out(BookImage::snapshot_bytes(image.orders()));
    EXPECT_EQ(image.snapshot(kStream, out), out.size());
    return out;
}

class RecoveryVenueTest : public RecoveryTest {
protected:
    void start_venue(std::uint32_t tee_capacity) {
        ServiceConfig config;
        config.tee_capacity = tee_capacity;
        config.requests_per_second = 100'000;
        config.snapshot_interval = core::Nanos{1};
        start(config);

        shard_ = std::make_unique<engine::Shard>();
        ASSERT_EQ(shard_->init(test::small_shard()), Status::Ok);
        pointers_ = {shard_.get()};
        tees_ = {service_->tee(0)};
        destinations_ = {net::Endpoint{net::kLoopback, 9}};
        feed::PublisherConfig publisher;
        publisher.shards = pointers_;
        publisher.destinations = destinations_;
        publisher.retransmit_listen = {net::kLoopback, 0};
        publisher.tee = tees_;
        publisher_ = std::make_unique<feed::Publisher>();
        ASSERT_EQ(publisher_->init(publisher), Status::Ok);
    }

    void command(bool serve) {
        engine::Command next;
        if (!known_.empty() && rng_() % 10 < 3) {
            const auto& victim = known_[rng_() % known_.size()];
            next = test::cancel_order(victim.first, victim.second);
        } else {
            const auto session = static_cast<std::uint16_t>(1 + rng_() % 4);
            const core::Side side = (rng_() % 2 == 0) ? core::Side::Buy : core::Side::Sell;
            const auto price = static_cast<std::int32_t>(995 + rng_() % 11);
            const auto qty = static_cast<std::uint32_t>(1 + rng_() % 5);
            next = test::new_order(session, 3, side, price, qty, next_client_id_++);
        }
        ASSERT_TRUE(shard_->commands().try_push(next));
        static_cast<void>(shard_->poll());
        engine::Report report;
        while (shard_->reports().try_pop(report)) {
            wire::OrderAccepted accepted;
            if (ok(wire::decode({report.bytes.data(), report.length}, accepted))) {
                known_.emplace_back(report.session.raw(), accepted.order_id);
            }
        }
        static_cast<void>(publisher_->poll());
        if (serve) {
            settle();
        }
    }

    // A subscriber: load a snapshot from the service into `image`.
    void take_snapshot(net::Socket& socket, BookImage& image) {
        g_now += 10;
        ask_snapshot(socket);
        const auto begin = read_message<wire::SnapshotBegin>(socket);
        image.reset(begin.last_sequence);
        for (std::uint32_t i = 0; i < begin.orders; ++i) {
            ASSERT_EQ(image.restore(read_message<wire::MdAddOrder>(socket)), Status::Ok);
        }
        const auto end = read_message<wire::SnapshotEnd>(socket);
        ASSERT_EQ(end.last_sequence, begin.last_sequence);
    }
    // And bring it up to date from the service's history.
    void catch_up(net::Socket& socket, BookImage& image) {
        while (image.last_sequence() < service_->last_sequence(0)) {
            ask_replay(socket, image.last_sequence() + 1, 1000);
            const auto begin = read_message<wire::ReplayBegin>(socket);
            ASSERT_EQ(begin.first_sequence, image.last_sequence() + 1);
            ASSERT_GT(begin.count, 0U);
            for (std::uint32_t i = 0; i < begin.count; ++i) {
                const Bytes header = read(socket, sizeof(wire::MsgHeader));
                ASSERT_EQ(header.size(), sizeof(wire::MsgHeader));
                wire::MsgHeader parsed;
                std::memcpy(&parsed, header.data(), sizeof(parsed));
                Bytes message = header;
                const Bytes rest = read(socket, parsed.length - sizeof(parsed));
                message.insert(message.end(), rest.begin(), rest.end());
                ASSERT_EQ(image.apply(image.last_sequence() + 1, message), Status::Ok);
            }
        }
    }

    std::unique_ptr<engine::Shard> shard_;
    std::unique_ptr<feed::Publisher> publisher_;
    std::array<engine::Shard*, 1> pointers_{};
    std::array<feed::Tee*, 1> tees_{};
    std::array<net::Endpoint, 1> destinations_{};
    std::vector<std::pair<std::uint16_t, std::uint64_t>> known_;
    std::mt19937_64 rng_{11};
    std::uint64_t next_client_id_ = 1;
};

// The promise, through the real parts: whenever a subscriber joins, the
// service's snapshot and then its replay leave it with the venue's books.
TEST_F(RecoveryVenueTest, ALateSubscriberEndsWithTheSameBooksAsOneThereFromTheStart) {
    start_venue(1U << 16);
    const std::size_t commands = test::scaled(4000);
    net::Socket early = connect();
    BookImage from_the_start;
    ASSERT_EQ(from_the_start.init(4096), Status::Ok);

    std::vector<std::unique_ptr<BookImage>> late;
    net::Socket joiner = connect();
    bool held_orders = false;
    for (std::size_t i = 0; i < commands && !HasFailure(); ++i) {
        command(true);
        if (rng_() % 400 == 0) {
            late.push_back(std::make_unique<BookImage>());
            ASSERT_EQ(late.back()->init(4096), Status::Ok);
            take_snapshot(joiner, *late.back());
            held_orders = held_orders || late.back()->orders() > 3;
        }
        if (i % 500 == 0) {
            catch_up(early, from_the_start);
        }
    }
    ASSERT_FALSE(service_->lost(0));
    ASSERT_GT(service_->last_sequence(0), commands / 2);
    ASSERT_EQ(service_->last_sequence(0) + 1, publisher_->next_sequence(0));
    ASSERT_GT(late.size(), 3U);
    ASSERT_TRUE(held_orders) << "no snapshot ever held orders, so this showed nothing";
    EXPECT_EQ(publisher_->stats().tee_dropped, 0U);

    catch_up(early, from_the_start);
    const Bytes truth = snapshot_of(from_the_start);
    for (std::size_t i = 0; i < late.size(); ++i) {
        const std::uint64_t joined_at = late[i]->last_sequence();
        catch_up(joiner, *late[i]);
        EXPECT_EQ(snapshot_of(*late[i]), truth)
            << "a subscriber that joined after message " << joined_at << " has other books";
    }
    BookImage last;
    ASSERT_EQ(last.init(4096), Status::Ok);
    take_snapshot(joiner, last);
    EXPECT_EQ(snapshot_of(last), truth);
}

TEST_F(RecoveryVenueTest, APublisherNeverWaitsForAServiceThatIsBehind) {
    start_venue(64);
    for (int i = 0; i < 400 && !HasFailure(); ++i) {
        command(false);  // the service is never run
    }
    const feed::PublisherStats& stats = publisher_->stats();
    ASSERT_GT(stats.messages, 64U);
    EXPECT_EQ(stats.tee_dropped, stats.messages - 64) << "all but what the ring holds";
    EXPECT_EQ(publisher_->next_sequence(0), stats.messages + 1) << "the feed itself is whole";

    settle();
    EXPECT_EQ(service_->last_sequence(0), 64U);
    const std::uint64_t before = stats.messages;
    for (int i = 0; i < 50 && stats.messages == before; ++i) {
        command(true);
    }
    ASSERT_GT(stats.messages, before);
    settle();
    net::Socket client = connect();
    ask_snapshot(client);
    if (service_->lost(0)) {
        EXPECT_EQ(read_reject(client), RecoveryRejectReason::NotReady);
    } else {
        ADD_FAILURE() << "the service did not notice what it had missed";
    }
}

}  // namespace
}  // namespace planck::recovery
