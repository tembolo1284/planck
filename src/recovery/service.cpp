#include "planck/recovery/service.hpp"

#include <algorithm>
#include <cstring>

#include <sched.h>

#include "planck/core/bits.hpp"
#include "planck/core/contract.hpp"
#include "planck/sys/clock.hpp"

namespace planck::recovery {

namespace {

using core::ok;
using core::Status;
using wire::RecoveryRejectReason;

constexpr std::uint32_t kMinHistory = 1024;
constexpr std::uint32_t kMaxHistory = 1U << 24;
constexpr std::uint32_t kMaxRequestsPerSecond = 1'000'000;
// One request, in the units of Connection::allowance.
constexpr std::uint64_t kOneRequest = 1'000'000'000;

Status validate(const ServiceConfig& config) noexcept {
    if (config.streams.empty() || config.streams.size() > core::kMaxShards) {
        return Status::InvalidArgument;
    }
    if (!core::is_pow2(config.tee_capacity) || config.tee_capacity < 2 ||
        config.tee_capacity > kMaxHistory) {
        return Status::InvalidArgument;
    }
    if (!core::is_pow2(config.history_messages) || config.history_messages < kMinHistory ||
        config.history_messages > kMaxHistory) {
        return Status::InvalidArgument;
    }
    if (config.max_connections == 0 || config.max_connections > Service::kMaxConnections ||
        config.max_per_address == 0) {
        return Status::InvalidArgument;
    }
    if (config.max_replay_messages == 0 ||
        config.max_replay_messages > config.history_messages) {
        return Status::InvalidArgument;
    }
    if (config.requests_per_second == 0 ||
        config.requests_per_second > kMaxRequestsPerSecond) {
        return Status::InvalidArgument;
    }
    if (config.send_buffer_bytes < 4096 || config.send_buffer_bytes > (64U << 20)) {
        return Status::InvalidArgument;
    }
    if (config.idle_timeout.raw() == 0 || config.answer_timeout.raw() == 0) {
        return Status::InvalidArgument;
    }
    for (std::size_t i = 0; i < config.streams.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            if (config.streams[i].stream_id == config.streams[j].stream_id) {
                return Status::Duplicate;
            }
        }
    }
    return Status::Ok;
}

}  // namespace

Status Service::init(const ServiceConfig& config) noexcept {
    if (initialised()) {
        return Status::Duplicate;
    }
    if (const Status status = validate(config); !ok(status)) {
        return status;
    }

    std::size_t bytes = config.max_connections * kTxBytes + (std::size_t{64} << 10);
    for (const StreamConfig& stream : config.streams) {
        bytes += config.tee_capacity * sizeof(feed::FeedRecord) +
                 config.history_messages * sizeof(engine::MarketEvent) +
                 BookImage::snapshot_bytes(stream.order_capacity) + 3 * core::kCacheLine;
    }
    if (const Status status = arena_.init(bytes, sys::HugePages::Try); !ok(status)) {
        return status;
    }

    for (std::size_t i = 0; i < config.streams.size(); ++i) {
        Stream& stream = streams_[i];
        if (const Status status = stream.image.init(config.streams[i].order_capacity);
            !ok(status)) {
            return status;
        }
        const auto ring = arena_.allocate_array<feed::FeedRecord>(config.tee_capacity);
        stream.history = arena_.allocate_array<engine::MarketEvent>(config.history_messages);
        stream.snapshot = arena_.allocate_array<std::byte>(
            BookImage::snapshot_bytes(config.streams[i].order_capacity));
        if (ring.empty() || stream.history.empty() || stream.snapshot.empty()) {
            return Status::Capacity;
        }
        if (const Status status = stream.tee.init(ring); !ok(status)) {
            return status;
        }
        stream.stream_id = config.streams[i].stream_id;
    }
    for (std::size_t i = 0; i < config.max_connections; ++i) {
        connections_[i].tx = arena_.allocate_array<std::byte>(kTxBytes);
        if (connections_[i].tx.empty()) {
            return Status::Capacity;
        }
    }
    arena_.prefault();

    if (const Status status = poller_.init(); !ok(status)) {
        return status;
    }
    if (const Status status = net::tcp_listen(config.listen, listener_); !ok(status)) {
        return status;
    }
    if (const Status status = poller_.add(listener_, kListenerToken); !ok(status)) {
        return status;
    }

    history_mask_ = config.history_messages - 1;
    max_connections_ = config.max_connections;
    max_per_address_ = config.max_per_address;
    max_replay_messages_ = config.max_replay_messages;
    venue_ = config.venue;
    epoch_ = config.epoch;
    send_buffer_bytes_ = config.send_buffer_bytes;
    requests_per_second_ = config.requests_per_second;
    snapshot_interval_ns_ = config.snapshot_interval.raw();
    idle_timeout_ns_ = config.idle_timeout.raw();
    answer_timeout_ns_ = config.answer_timeout.raw();
    clock_ = config.clock;
    stream_count_ = config.streams.size();
    return Status::Ok;
}

std::uint64_t Service::now() const noexcept {
    return (clock_ != nullptr) ? clock_() : sys::monotonic_now().raw();
}

std::size_t Service::poll() noexcept {
    PLANCK_EXPECT(initialised());
    std::size_t work = 0;
    for (std::size_t i = 0; i < stream_count_; ++i) {
        work += drain(streams_[i]);
    }

    std::array<net::Event, net::Poller::kMaxEvents> events;
    const std::size_t ready = poller_.wait(events, 0);
    bool arrivals = false;
    for (std::size_t i = 0; i < ready; ++i) {
        if (events[i].token == kListenerToken) {
            arrivals = true;
        } else if (events[i].token < max_connections_) {
            // A hang-up is found by reading too.
            connections_[events[i].token].readable = true;
        }
    }
    if (arrivals) {
        work += accept();
    }

    const std::uint64_t time = now();
    for (std::size_t i = 0; i < max_connections_; ++i) {
        if (connections_[i].live) {
            work += serve(connections_[i], time);
        }
    }
    return work;
}

void Service::run(const std::atomic<bool>& stop) noexcept {
    PLANCK_EXPECT(initialised());
    while (!stop.load(std::memory_order_relaxed)) {
        if (poll() == 0) {
            static_cast<void>(::sched_yield());
        }
    }
}

// ---- the feed ----

std::size_t Service::drain(Stream& stream) noexcept {
    const auto take = [this, &stream](const feed::FeedRecord& record) noexcept {
        if (stream.lost) {
            return;
        }
        // The publisher drops what does not fit in the ring. The numbers
        // are how that shows.
        if (record.sequence != stream.last + 1) {
            lose(stream);
            return;
        }
        const engine::MarketEvent& event = record.event;
        const std::span<const std::byte> message{event.bytes.data(), event.length};
        if (!ok(stream.image.apply(record.sequence, message))) {
            lose(stream);
            return;
        }
        stream.history[record.sequence & history_mask_] = event;
        stream.last = record.sequence;
        ++stats_.messages;
    };
    return stream.tee.drain(kMaxRecordsPerPoll, take);
}

void Service::lose(Stream& stream) noexcept {
    stream.lost = true;
    ++stats_.streams_lost;
}

std::uint64_t Service::oldest(const Stream& stream) const noexcept {
    const std::uint64_t capacity = history_mask_ + 1;
    return (stream.last >= capacity) ? (stream.last - capacity + 1) : 1;
}

Service::Stream* Service::find(std::uint16_t stream_id) noexcept {
    for (std::size_t i = 0; i < stream_count_; ++i) {
        if (streams_[i].stream_id == stream_id) {
            return &streams_[i];
        }
    }
    return nullptr;
}

// ---- connections ----

std::size_t Service::accept() noexcept {
    std::size_t accepted = 0;
    for (std::size_t i = 0; i < kMaxAcceptsPerPoll; ++i) {
        net::Socket socket;
        net::Endpoint peer;
        if (!ok(net::tcp_accept(listener_, socket, peer))) {
            break;
        }
        ++accepted;

        Connection* free = nullptr;
        std::uint32_t from_address = 0;
        for (std::size_t c = 0; c < max_connections_; ++c) {
            Connection& connection = connections_[c];
            if (!connection.live) {
                free = (free == nullptr) ? &connection : free;
            } else if (connection.peer.address == peer.address) {
                ++from_address;
            }
        }
        const bool room = free != nullptr && from_address < max_per_address_;
        if (!room || !ok(socket.set_send_buffer(send_buffer_bytes_)) ||
            !ok(poller_.add(socket, static_cast<std::uint64_t>(free - connections_.data())))) {
            // Closing is the whole answer: it costs nothing to give.
            ++stats_.connections_refused;
            continue;
        }

        const std::uint64_t time = now();
        Connection& connection = *free;
        connection.socket = std::move(socket);
        connection.peer = peer;
        connection.tx_length = 0;
        connection.tx_sent = 0;
        connection.rx_length = 0;
        connection.stream = nullptr;
        connection.allowance = requests_per_second_ * kOneRequest;
        connection.allowance_ns = time;
        connection.active_ns = time;
        connection.answer = Answer::None;
        connection.readable = false;
        connection.live = true;
        ++live_;
        ++stats_.connections;
    }
    return accepted;
}

void Service::drop(Connection& connection) noexcept {
    PLANCK_EXPECT(connection.live);
    if (connection.answer == Answer::Snapshot) {
        PLANCK_ASSERT(connection.stream->snapshot_users != 0);
        --connection.stream->snapshot_users;
    }
    static_cast<void>(poller_.remove(connection.socket));
    connection.socket.close();
    connection.answer = Answer::None;
    connection.stream = nullptr;
    connection.live = false;
    --live_;
}

std::size_t Service::serve(Connection& connection, std::uint64_t now) noexcept {
    std::size_t work = 0;
    // Nothing is read while an answer is going out, so a subscriber cannot
    // queue work here faster than it takes what it asked for.
    if (connection.answer == Answer::None) {
        work += read(connection, now);
    }
    if (connection.live && connection.answer != Answer::None) {
        work += pump(connection, now);
    }
    if (!connection.live) {
        return work;
    }
    const bool late = (connection.answer == Answer::None)
                          ? (now - connection.active_ns) > idle_timeout_ns_
                          : (now - connection.answer_started_ns) > answer_timeout_ns_;
    if (late && now >= connection.active_ns) {
        ++stats_.timeouts;
        drop(connection);
        ++work;
    }
    return work;
}

std::size_t Service::read(Connection& connection, std::uint64_t now) noexcept {
    std::size_t work = 0;
    if (connection.readable && connection.rx_length < connection.rx.size()) {
        connection.readable = false;
        const net::IoResult result = connection.socket.receive(
            std::span<std::byte>{connection.rx}.subspan(connection.rx_length));
        if (ok(result.status)) {
            connection.rx_length += result.bytes;
            ++work;
        } else if (result.status != Status::WouldBlock) {
            drop(connection);
            return work + 1;
        }
    }

    const std::span<const std::byte> have{connection.rx.data(), connection.rx_length};
    const wire::Frame frame = wire::next_frame(have);
    if (frame.status == Status::WouldBlock) {
        return work;
    }
    const bool is_request =
        frame.type == wire::MsgType::SnapshotRequest || frame.type == wire::MsgType::ReplayRequest;
    if (frame.status != Status::Ok || !is_request) {
        ++stats_.protocol_errors;
        drop(connection);
        return work + 1;
    }
    const std::size_t used = frame.bytes.size();
    request(connection, frame, now);
    if (connection.live) {
        std::memmove(connection.rx.data(), connection.rx.data() + used,
                     connection.rx_length - used);
        connection.rx_length -= used;
    }
    return work + 1;
}

bool Service::allowed(Connection& connection, std::uint64_t now) const noexcept {
    const std::uint64_t elapsed =
        std::min<std::uint64_t>(now - connection.allowance_ns, kOneRequest);
    connection.allowance = std::min(connection.allowance + elapsed * requests_per_second_,
                                    requests_per_second_ * kOneRequest);
    connection.allowance_ns = now;
    if (connection.allowance < kOneRequest) {
        return false;
    }
    connection.allowance -= kOneRequest;
    return true;
}

void Service::request(Connection& connection, const wire::Frame& frame,
                      std::uint64_t now) noexcept {
    PLANCK_EXPECT(connection.answer == Answer::None);
    connection.active_ns = now;
    connection.answer_started_ns = now;
    connection.tx_length = 0;
    connection.tx_sent = 0;

    if (frame.type == wire::MsgType::SnapshotRequest) {
        wire::SnapshotRequest message;
        static_cast<void>(wire::decode(frame.bytes, message));
        ++stats_.snapshot_requests;
        if (!allowed(connection, now)) {
            reject(connection, RecoveryRejectReason::Busy);
        } else {
            snapshot(connection, message, now);
        }
        return;
    }

    wire::ReplayRequest message;
    static_cast<void>(wire::decode(frame.bytes, message));
    if (!wire::well_formed(message)) {
        ++stats_.protocol_errors;
        drop(connection);
        return;
    }
    ++stats_.replay_requests;
    if (!allowed(connection, now)) {
        reject(connection, RecoveryRejectReason::Busy);
    } else {
        replay(connection, message);
    }
}

void Service::reject(Connection& connection, RecoveryRejectReason reason) noexcept {
    wire::RecoveryRejected message;
    message.reason = reason;
    std::memcpy(connection.tx.data(), &message, sizeof(message));
    connection.tx_length = sizeof(message);
    connection.answer = Answer::Short;
    ++stats_.rejected[static_cast<std::size_t>(reason)];
}

void Service::snapshot(Connection& connection, const wire::SnapshotRequest& request,
                       std::uint64_t now) noexcept {
    if (request.protocol_version != wire::kProtocolVersion) {
        reject(connection, RecoveryRejectReason::UnsupportedVersion);
        return;
    }
    Stream* const stream = find(request.stream_id);
    if (stream == nullptr) {
        reject(connection, RecoveryRejectReason::UnknownStream);
        return;
    }
    if (stream->lost) {
        reject(connection, RecoveryRejectReason::NotReady);
        return;
    }

    const bool fresh =
        stream->snapshot_valid && (now - stream->snapshot_made_ns) < snapshot_interval_ns_;
    if (!fresh) {
        // The one in hand is too old to give to anyone new, and it cannot
        // be written over while somebody is still being sent it.
        if (stream->snapshot_users != 0) {
            reject(connection, RecoveryRejectReason::Busy);
            return;
        }
        stream->snapshot_bytes = stream->image.snapshot(stream->stream_id, stream->snapshot);
        PLANCK_ASSERT(stream->snapshot_bytes != 0);
        // The image knows the books and not whose they are. Say so here.
        wire::SnapshotBegin begin;
        std::memcpy(&begin, stream->snapshot.data(), sizeof(begin));
        begin.venue = venue_;
        begin.epoch = epoch_;
        std::memcpy(stream->snapshot.data(), &begin, sizeof(begin));
        stream->snapshot_made_ns = now;
        stream->snapshot_valid = true;
        ++stats_.snapshots_made;
    }
    ++stream->snapshot_users;
    connection.stream = stream;
    connection.snapshot_offset = 0;
    connection.answer = Answer::Snapshot;
}

void Service::replay(Connection& connection, const wire::ReplayRequest& request) noexcept {
    if (request.protocol_version != wire::kProtocolVersion) {
        reject(connection, RecoveryRejectReason::UnsupportedVersion);
        return;
    }
    Stream* const stream = find(request.stream_id);
    if (stream == nullptr) {
        reject(connection, RecoveryRejectReason::UnknownStream);
        return;
    }
    if (stream->lost) {
        reject(connection, RecoveryRejectReason::NotReady);
        return;
    }
    if (request.first_sequence < oldest(*stream)) {
        reject(connection, RecoveryRejectReason::TooOld);
        return;
    }
    if (request.first_sequence > stream->last) {
        reject(connection, RecoveryRejectReason::NotYet);
        return;
    }
    if (request.count > max_replay_messages_) {
        reject(connection, RecoveryRejectReason::TooMany);
        return;
    }
    const std::uint64_t held = stream->last - request.first_sequence + 1;
    const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(request.count, held));

    wire::ReplayBegin begin;
    begin.stream_id = stream->stream_id;
    begin.first_sequence = request.first_sequence;
    begin.count = count;
    begin.venue = venue_;
    begin.epoch = epoch_;
    std::memcpy(connection.tx.data(), &begin, sizeof(begin));
    connection.tx_length = sizeof(begin);
    connection.stream = stream;
    connection.replay_next = request.first_sequence;
    connection.replay_left = count;
    connection.answer = Answer::Replay;
}

bool Service::refill(Connection& connection) noexcept {
    PLANCK_EXPECT(connection.tx_length == 0 && connection.replay_left != 0);
    const Stream& stream = *connection.stream;
    while (connection.replay_left != 0) {
        // The feed went on while this answer was going out, and may have
        // overwritten what is still owed.
        if (connection.replay_next < oldest(stream)) {
            return false;
        }
        const engine::MarketEvent& event = stream.history[connection.replay_next & history_mask_];
        if (connection.tx_length + event.length > connection.tx.size()) {
            break;
        }
        std::memcpy(connection.tx.data() + connection.tx_length, event.bytes.data(),
                    event.length);
        connection.tx_length += event.length;
        ++connection.replay_next;
        --connection.replay_left;
        ++stats_.replayed_messages;
    }
    return true;
}

std::size_t Service::pump(Connection& connection, std::uint64_t now) noexcept {
    std::size_t work = 0;
    for (std::size_t i = 0; i < kMaxSendsPerPoll; ++i) {
        std::span<const std::byte> next;
        const bool buffered = connection.tx_sent < connection.tx_length;
        if (buffered) {
            next = std::span<const std::byte>{connection.tx}.subspan(
                connection.tx_sent, connection.tx_length - connection.tx_sent);
        } else if (connection.answer == Answer::Snapshot &&
                   connection.snapshot_offset < connection.stream->snapshot_bytes) {
            next = std::span<const std::byte>{connection.stream->snapshot}.subspan(
                connection.snapshot_offset,
                connection.stream->snapshot_bytes - connection.snapshot_offset);
        } else if (connection.answer == Answer::Replay && connection.replay_left != 0) {
            connection.tx_length = 0;
            connection.tx_sent = 0;
            if (!refill(connection)) {
                ++stats_.replay_overruns;
                drop(connection);
                return work + 1;
            }
            continue;
        } else {
            finish(connection, now);
            return work + 1;
        }

        const net::IoResult result = connection.socket.send(next);
        if (result.status == Status::WouldBlock) {
            break;
        }
        if (!ok(result.status)) {
            drop(connection);
            return work + 1;
        }
        if (buffered) {
            connection.tx_sent += result.bytes;
        } else {
            connection.snapshot_offset += result.bytes;
        }
        stats_.bytes_out += result.bytes;
        ++work;
    }
    return work;
}

void Service::finish(Connection& connection, std::uint64_t now) noexcept {
    if (connection.answer == Answer::Snapshot) {
        PLANCK_ASSERT(connection.stream->snapshot_users != 0);
        --connection.stream->snapshot_users;
    }
    connection.answer = Answer::None;
    connection.stream = nullptr;
    connection.tx_length = 0;
    connection.tx_sent = 0;
    connection.active_ns = now;
}

}  // namespace planck::recovery
