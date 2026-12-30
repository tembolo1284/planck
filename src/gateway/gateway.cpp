#include "planck/gateway/gateway.hpp"

#include <cstring>
#include <utility>

#include <sched.h>

#include "planck/book/order_store.hpp"
#include "planck/core/contract.hpp"
#include "planck/core/hint.hpp"
#include "planck/sys/clock.hpp"
#include "planck/sys/cpu.hpp"

namespace planck::gateway {

namespace {

using core::ok;
using core::Status;

constexpr std::uint64_t kNanosPerMilli = 1'000'000;

Status validate(const GatewayConfig& config) noexcept {
    if (config.shards.empty() || config.shards.size() > core::kMaxShards) {
        return Status::InvalidArgument;
    }
    if (config.max_sessions == 0 || config.max_sessions > core::kMaxSessions) {
        return Status::InvalidArgument;
    }
    // A connection must at least be able to hold one of every message.
    if (config.tx_buffer_bytes < wire::kMaxMessageSize || config.tx_buffer_bytes > (16U << 20)) {
        return Status::InvalidArgument;
    }
    if (config.idle_timeout_ms > Gateway::kMaxIdleTimeoutMs ||
        config.heartbeat_interval_ms > Gateway::kMaxIdleTimeoutMs) {
        return Status::OutOfRange;
    }
    // A venue that drops silent clients must not be silent itself, or a
    // client could not tell a quiet venue from a dead one. And it must give
    // a client longer than it takes itself.
    if (config.idle_timeout_ms != 0 && (config.heartbeat_interval_ms == 0 ||
                                        config.idle_timeout_ms <= config.heartbeat_interval_ms)) {
        return Status::InvalidArgument;
    }
    // Reports are held in rings, so a power of two, and all or nothing.
    if ((config.retain_reports == 0) != (config.retain_sessions == 0) ||
        (config.retain_reports & (config.retain_reports - 1)) != 0) {
        return Status::InvalidArgument;
    }
    if (config.retain_sessions > Gateway::kMaxSessionId ||
        std::uint64_t{config.retain_reports} * config.retain_sessions >
            Gateway::kMaxRetainedReports) {
        return Status::OutOfRange;
    }
    if (!config.replayed.empty() && config.replayed.size() != config.shards.size()) {
        return Status::InvalidArgument;
    }
    for (const engine::ReplayedReports* const replayed : config.replayed) {
        if (replayed == nullptr) {
            return Status::InvalidArgument;
        }
    }
    if (!config.last_order_ids.empty() &&
        config.last_order_ids.size() != std::size_t{Gateway::kMaxSessionId} + 1) {
        return Status::InvalidArgument;
    }
    if (config.hold_until_durable) {
        // A shard with no journal never says that anything is durable.
        for (const engine::Shard* const shard : config.shards) {
            if (shard != nullptr && shard->initialised() && !shard->journaling()) {
                return Status::InvalidArgument;
            }
        }
    }
    return Status::Ok;
}

}  // namespace

Status Gateway::init(const GatewayConfig& config) noexcept {
    if (initialised()) {
        return Status::Duplicate;
    }
    if (const Status status = validate(config); !ok(status)) {
        return status;
    }

    shard_by_symbol_.fill(kNoShard);
    shard_by_id_.fill(kNoShard);
    for (std::size_t i = 0; i < config.shards.size(); ++i) {
        const engine::Shard* const shard = config.shards[i];
        if (shard == nullptr || !shard->initialised()) {
            return Status::InvalidArgument;
        }
        const std::uint8_t id = shard->id().raw();
        if (id >= core::kMaxShards || shard_by_id_[id] != kNoShard) {
            return Status::Duplicate;
        }
        shard_by_id_[id] = static_cast<std::uint8_t>(i);
    }
    for (const Route& route : config.routes) {
        if (route.symbol.raw() >= core::kMaxSymbols || route.shard_index >= config.shards.size()) {
            return Status::OutOfRange;
        }
        // The gateway and the shard must agree on who trades what.
        if (config.shards[route.shard_index]->book(route.symbol) == nullptr) {
            return Status::NotFound;
        }
        shard_by_symbol_[route.symbol.raw()] = route.shard_index;
    }

    if (config.pin) {
        sys::HotThreadReport report;
        const sys::HotThreadConfig thread{.cpu = config.cpu, .name = "planck-gateway"};
        if (const Status status = sys::configure_hot_thread(thread, report); !ok(status)) {
            return status;
        }
    }

    // One receive and one transmit buffer per slot, touched now so the first
    // message on a new connection does not take a page fault.
    // Every allocation starts on a cache line, so each takes whole ones.
    const auto whole_lines = [](std::size_t bytes) noexcept {
        return (bytes + core::kCacheLine - 1) / core::kCacheLine * core::kCacheLine;
    };
    const std::size_t per_slot = whole_lines(kRxBufferBytes) + whole_lines(config.tx_buffer_bytes);
    const std::size_t history_bytes =
        std::size_t{config.retain_reports} * config.retain_sessions * wire::kMaxReportSize;
    if (const Status status =
            arena_.init(kSlots * per_slot + whole_lines(history_bytes), sys::HugePages::Try);
        !ok(status)) {
        return status;
    }
    for (Connection& connection : connections_) {
        connection.rx = arena_.allocate(kRxBufferBytes, core::kCacheLine);
        connection.tx = arena_.allocate(config.tx_buffer_bytes, core::kCacheLine);
        if (connection.rx == nullptr || connection.tx == nullptr) {
            return Status::Capacity;
        }
    }
    if (history_bytes != 0) {
        history_ = arena_.allocate(history_bytes, core::kCacheLine);
        if (history_ == nullptr) {
            return Status::Capacity;
        }
    }
    arena_.prefault();
    slot_by_session_.fill(kNoConnection);
    history_of_.fill(kNoHistory);
    next_report_.fill(1);
    if (!config.last_order_ids.empty()) {
        std::memcpy(last_order_id_.data(), config.last_order_ids.data(),
                    last_order_id_.size() * sizeof(std::uint64_t));
    }
    hold_until_durable_ = config.hold_until_durable;
    retain_reports_ = config.retain_reports;
    retain_sessions_ = config.retain_sessions;
    // Never zero, which a client sends to mean "no earlier connection".
    epoch_ = (config.epoch != 0) ? config.epoch : (sys::wall_now().raw() | 1U);
    venue_ = config.venue;
    rebuild(config.replayed);

    if (const Status status = poller_.init(); !ok(status)) {
        return status;
    }
    net::Socket listener;
    if (const Status status = net::tcp_listen(config.listen, listener); !ok(status)) {
        return status;
    }
    if (const Status status = poller_.add(listener, kListenerToken); !ok(status)) {
        return status;
    }

    // Nobody is connected yet, whatever the shards remember from before a
    // restart. The rings are empty and this is their only producer, so
    // there is room.
    for (engine::Shard* const shard : config.shards) {
        if (!shard->commands().try_push(engine::make_all_sessions_closed())) {
            return Status::Capacity;
        }
    }

    shards_ = config.shards;
    max_sessions_ = config.max_sessions;
    credentials_ = config.credentials;
    clock_ = config.clock;
    heartbeat_ns_ = std::uint64_t{config.heartbeat_interval_ms} * kNanosPerMilli;
    idle_timeout_ns_ = std::uint64_t{config.idle_timeout_ms} * kNanosPerMilli;
    idle_timeout_ms_ = static_cast<std::uint16_t>(config.idle_timeout_ms);
    // Look often enough that nothing is more than an eighth late, and no
    // more often than every millisecond.
    const std::uint64_t shorter = (heartbeat_ns_ != 0 && heartbeat_ns_ < idle_timeout_ns_)
                                      ? heartbeat_ns_
                                      : ((idle_timeout_ns_ != 0) ? idle_timeout_ns_ : heartbeat_ns_);
    check_every_ns_ = (shorter / 8 > kNanosPerMilli) ? shorter / 8 : kNanosPerMilli;
    if (heartbeat_ns_ != 0 || idle_timeout_ns_ != 0) {
        now_ns_ = (clock_ != nullptr) ? clock_() : sys::monotonic_now().raw();
        next_check_ns_ = now_ns_ + check_every_ns_;
    }
    latency_ = config.latency;
    tx_capacity_ = config.tx_buffer_bytes;
    idle_ = config.idle;
    listener_ = std::move(listener);
    return Status::Ok;
}

std::size_t Gateway::poll() noexcept {
    PLANCK_EXPECT(initialised());

    std::size_t work = 0;
    const bool timed = (heartbeat_ns_ != 0) || (idle_timeout_ns_ != 0);
    if (timed) {
        keep_time();
    }
    std::array<net::Event, net::Poller::kMaxEvents> events{};
    const std::size_t ready = poller_.wait(events, 0);
    for (std::size_t i = 0; i < ready; ++i) {
        const net::Event& event = events[i];
        if (event.token == kListenerToken) {
            work += accept_clients();
            continue;
        }
        Connection& connection = connections_[event.token & (kSlots - 1)];
        if (!connection.open) {
            continue;  // disconnected earlier in this same pass
        }
        if (event.readable) {
            work += read_connection(connection);
        }
        if (event.closed && connection.open) {
            disconnect(connection);
        }
    }

    if (owed_count_ != 0) [[unlikely]] {
        send_owed_closes();
    }
    // After the reads, so that what arrived just now counts as heard.
    if (timed && now_ns_ >= next_check_ns_) {
        next_check_ns_ = now_ns_ + check_every_ns_;
        check_connections();
    }
    work += route_reports();
    if (behind_count_ != 0) [[unlikely]] {
        work += send_held();
    }
    flush_dirty();
    return work;
}

void Gateway::run(const std::atomic<bool>& stop) noexcept {
    PLANCK_EXPECT(initialised());
    while (!stop.load(std::memory_order_relaxed)) {
        if (poll() == 0) {
            idle();
        }
    }
}

Gateway::Connection* Gateway::free_slot() noexcept {
    if (active_ >= max_sessions_) {
        return nullptr;
    }
    // Start after the slot handed out last, so a slot just vacated rests a
    // while before it is used again.
    for (std::size_t tries = 0; tries < kSlots; ++tries) {
        Connection& candidate = connections_[next_slot_];
        next_slot_ = (next_slot_ + 1) & (kSlots - 1);
        if (!candidate.open) {
            return &candidate;
        }
    }
    return nullptr;
}

std::size_t Gateway::accept_clients() noexcept {
    std::size_t accepted = 0;
    for (std::size_t i = 0; i < kMaxAcceptsPerPoll; ++i) {
        net::Socket socket;
        net::Endpoint peer;
        if (!ok(net::tcp_accept(listener_, socket, peer))) {
            break;
        }
        ++accepted;
        ++stats_.connections;

        Connection* const connection = free_slot();
        if (connection == nullptr) {
            continue;  // full: the socket closes as it goes out of scope
        }
        if (!ok(poller_.add(socket, slot_of(*connection)))) {
            continue;
        }
        connection->socket = std::move(socket);
        connection->session = core::SessionId{};
        connection->open = true;
        connection->closing = false;
        connection->dirty = false;
        connection->behind = false;
        connection->next_send = 0;
        connection->rx_length = 0;
        connection->tx_length = 0;
        connection->opened_ns = now_ns_;
        connection->heard_ns = now_ns_;
        connection->sent_ns = now_ns_;
        ++active_;
    }
    return accepted;
}

std::size_t Gateway::read_connection(Connection& connection) noexcept {
    PLANCK_EXPECT(connection.open);

    std::size_t reads = 0;
    for (std::size_t i = 0; i < kMaxReadsPerEvent; ++i) {
        PLANCK_ASSERT(connection.rx_length < kRxBufferBytes);
        const std::span<std::byte> space{connection.rx + connection.rx_length,
                                         kRxBufferBytes - connection.rx_length};
        const net::IoResult result = connection.socket.receive(space);
        if (result.status == Status::WouldBlock) {
            break;
        }
        if (!ok(result.status)) {
            disconnect(connection);
            break;
        }
        ++reads;
        connection.heard_ns = now_ns_;
        if (connection.closing) {
            continue;  // on its way out: whatever it says now is not heard
        }
        connection.rx_length += static_cast<std::uint32_t>(result.bytes);
        if (!consume(connection)) {
            break;
        }
    }
    return reads;
}

bool Gateway::consume(Connection& connection) noexcept {
    // Stamp once per read. Every message in this batch arrived together.
    const std::uint64_t ingress_tsc = sys::tsc_now();
    std::uint32_t offset = 0;

    // Each pass consumes at least a header, so the buffer size bounds this.
    while (offset < connection.rx_length) {
        const wire::Frame frame =
            wire::next_frame({connection.rx + offset, connection.rx_length - offset});
        if (frame.status == Status::WouldBlock) {
            break;
        }
        if (!ok(frame.status) || !dispatch(connection, frame, ingress_tsc)) {
            ++stats_.protocol_errors;
            disconnect(connection);
            return false;
        }
        if (!connection.open || connection.closing) {
            return false;  // the message itself ended the connection
        }
        ++stats_.messages_in;
        offset += static_cast<std::uint32_t>(frame.bytes.size());
    }

    // Keep any partial message for the next read.
    connection.rx_length -= offset;
    if (connection.rx_length != 0 && offset != 0) {
        std::memmove(connection.rx, connection.rx + offset, connection.rx_length);
    }
    return true;
}

bool Gateway::dispatch(Connection& connection, const wire::Frame& frame,
                       std::uint64_t ingress_tsc) noexcept {
    switch (frame.type) {
        case wire::MsgType::LoginRequest: {
            wire::LoginRequest request;
            if (!ok(wire::decode(frame.bytes, request)) || connection.session.raw() != 0) {
                return false;
            }
            on_login(connection, request);
            return true;
        }
        case wire::MsgType::NewOrder: {
            wire::NewOrder order;
            if (!ok(wire::decode(frame.bytes, order))) {
                return false;
            }
            on_new_order(connection, order, ingress_tsc);
            return true;
        }
        case wire::MsgType::CancelOrder: {
            wire::CancelOrder cancel;
            if (!ok(wire::decode(frame.bytes, cancel))) {
                return false;
            }
            on_cancel(connection, cancel, ingress_tsc);
            return true;
        }
        case wire::MsgType::Heartbeat:
            // Its arrival is the whole message. Nobody answers a heartbeat,
            // or two ends that both did would never stop.
            ++stats_.heartbeats_in;
            return true;
        case wire::MsgType::Logout:
            disconnect(connection);
            return true;
        default:
            // A well-formed message that a client has no business sending.
            return false;
    }
}

bool Gateway::refuses_venue(const wire::LoginRequest& request,
                            wire::LoginRejectReason& reason) noexcept {
    const wire::VenueId& known = request.known;
    if (!known.managed()) {
        // It expects no venue in particular.
        return false;
    }
    if (!known.same_history(venue_)) {
        // Another history, or this venue has none to be.
        reason = wire::LoginRejectReason::WrongVenue;
        ++stats_.wrong_venue;
        return true;
    }
    if (known.generation > venue_.generation) {
        // If the client is right this venue has been replaced. It does not
        // stop on a client's word: it refuses, and counts, so that whoever
        // runs it can be told.
        reason = wire::LoginRejectReason::StaleVenue;
        ++stats_.stale_venue;
        if (known.generation > stats_.stale_venue_generation) {
            stats_.stale_venue_generation = known.generation;
        }
        return true;
    }
    if (known.generation == venue_.generation && request.epoch != 0 && request.epoch != epoch_) {
        // One history and one generation started twice. A start commits a
        // new generation, so this is two venues made from one copy of the
        // files, and the client follows the other one.
        reason = wire::LoginRejectReason::TwinVenue;
        ++stats_.twin_venue;
        return true;
    }
    return false;
}

void Gateway::on_login(Connection& connection, const wire::LoginRequest& request) noexcept {
    wire::LoginRejected rejected{};
    bool refused = false;
    if (!wire::well_formed(request) || request.protocol_version != wire::kProtocolVersion) {
        rejected.reason = wire::LoginRejectReason::UnsupportedVersion;
        refused = true;
    } else if (request.client_id == 0 || request.client_id > kMaxSessionId ||
               (credentials_ != nullptr &&
                !credentials_->permits(request.client_id, request.token))) {
        // One answer for "no such client" and "wrong token", so a stranger
        // cannot learn which client ids exist.
        rejected.reason = wire::LoginRejectReason::BadCredentials;
        ++stats_.bad_credentials;
        refused = true;
    } else if (refuses_venue(request, rejected.reason)) {
        // After the token, so that a stranger learns nothing about which
        // venue this is from the answer.
        refused = true;
    } else if (slot_by_session_[request.client_id] != kNoConnection ||
               close_owed_[request.client_id] != 0) {
        // Either it is connected, or the shards have not all heard that its
        // last connection ended.
        rejected.reason = wire::LoginRejectReason::AlreadyLoggedIn;
        refused = true;
    } else if (request.next_report != 0 && request.epoch == epoch_ &&
               request.next_report > next_report_[request.client_id]) {
        // It claims to have seen reports that were never sent. Whatever it
        // has been counting, it was not this session in this run.
        rejected.reason = wire::LoginRejectReason::BadSequence;
        refused = true;
    }
    if (refused) {
        // Told why, then dropped. Another try needs another connection.
        ++stats_.rejected;
        queue_message(connection, rejected);
        if (connection.open) {
            connection.closing = true;
        }
        return;
    }

    connection.session = core::SessionId{static_cast<std::uint16_t>(request.client_id)};
    slot_by_session_[connection.session.raw()] = slot_of(connection);
    ++stats_.logins;
    wire::LoginAccepted accepted{};
    accepted.session_id = connection.session.raw();
    accepted.idle_timeout_ms = idle_timeout_ms_;

    // Where this connection takes up the session's reports.
    const std::uint64_t live = next_report_[connection.session.raw()];
    const std::uint64_t oldest = oldest_held(connection.session);
    std::uint64_t start = live;
    if (request.next_report != 0) {
        // Numbers from another run mean nothing here: everything held.
        const std::uint64_t wanted = (request.epoch == epoch_) ? request.next_report : 1;
        start = (wanted > oldest) ? wanted : oldest;
        if (request.epoch == epoch_ && start > wanted) {
            ++stats_.recovery_gaps;
        }
    }
    accepted.epoch = epoch_;
    accepted.venue = venue_;
    accepted.next_report = start;
    accepted.live_from = live;
    accepted.last_client_order_id = last_order_id_[connection.session.raw()];
    connection.next_send = start;
    queue_message(connection, accepted);
    if (connection.open && start < live) {
        connection.behind = true;
        ++behind_count_;
        ++stats_.recoveries;
    }
}

void Gateway::on_new_order(Connection& connection, const wire::NewOrder& order,
                           std::uint64_t ingress_tsc) noexcept {
    if (connection.session.raw() == 0) {
        reject_order(connection, order.client_order_id, wire::RejectCode::NotLoggedIn);
        return;
    }
    // At most once. An id the session has already used is a repeat of an
    // order the venue already has, and what became of that one is in the
    // session's reports. From here on this id is used, whatever happens.
    std::uint64_t& last_order_id = last_order_id_[connection.session.raw()];
    if (order.client_order_id <= last_order_id) {
        ++stats_.duplicate_orders;
        return;
    }
    last_order_id = order.client_order_id;
    // The trust boundary. Nothing past this line re-checks these fields.
    if (!wire::well_formed(order)) {
        reject_order(connection, order.client_order_id, wire::RejectCode::Malformed);
        return;
    }
    const std::uint8_t index =
        (order.symbol_id < core::kMaxSymbols) ? shard_by_symbol_[order.symbol_id] : kNoShard;
    if (index == kNoShard) {
        reject_order(connection, order.client_order_id, wire::RejectCode::UnknownSymbol);
        return;
    }
    if (!shards_[index]->commands().try_push(engine::make_command(order, connection.session, ingress_tsc))) {
        ++stats_.busy;
        reject_order(connection, order.client_order_id, wire::RejectCode::Busy);
        return;
    }
    ++stats_.commands_out;
}

void Gateway::on_cancel(Connection& connection, const wire::CancelOrder& cancel,
                        std::uint64_t ingress_tsc) noexcept {
    if (connection.session.raw() == 0) {
        reject_cancel(connection, cancel.order_id, wire::RejectCode::NotLoggedIn);
        return;
    }
    if (!wire::well_formed(cancel)) {
        reject_cancel(connection, cancel.order_id, wire::RejectCode::Malformed);
        return;
    }
    // The order id names the shard that issued it, so no lookup is needed.
    const std::uint8_t shard_id =
        book::OrderStore::shard_of(core::OrderId{cancel.order_id}).raw();
    const std::uint8_t index = (shard_id < core::kMaxShards) ? shard_by_id_[shard_id] : kNoShard;
    if (index == kNoShard) {
        reject_cancel(connection, cancel.order_id, wire::RejectCode::UnknownOrder);
        return;
    }
    if (!shards_[index]->commands().try_push(engine::make_command(cancel, connection.session, ingress_tsc))) {
        ++stats_.busy;
        reject_cancel(connection, cancel.order_id, wire::RejectCode::Busy);
        return;
    }
    ++stats_.commands_out;
}

void Gateway::reject_order(Connection& connection, std::uint64_t client_order_id,
                           wire::RejectCode reason) noexcept {
    wire::OrderRejected message{};
    message.reason = reason;
    message.client_order_id = client_order_id;
    ++stats_.rejected;
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(&message),
                                           sizeof(message)};
    if (connection.session.raw() == 0) {
        queue(connection, bytes);
    } else {
        deliver(connection.session, bytes);
    }
}

void Gateway::reject_cancel(Connection& connection, std::uint64_t order_id,
                            wire::RejectCode reason) noexcept {
    wire::CancelRejected message{};
    message.reason = reason;
    message.order_id = order_id;
    ++stats_.rejected;
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(&message),
                                           sizeof(message)};
    if (connection.session.raw() == 0) {
        queue(connection, bytes);
    } else {
        deliver(connection.session, bytes);
    }
}

std::size_t Gateway::route_reports() noexcept {
    std::size_t routed = 0;
    for (engine::Shard* const shard : shards_) {
        // One counter read per batch. Every report in it is picked up now.
        const std::uint64_t now_tsc = (latency_ != nullptr) ? sys::tsc_now() : 0;
        // Read once: what was committed when this pass began. A report
        // whose command came later waits, and so does everything behind it.
        const std::uint64_t durable = hold_until_durable_ ? shard->committed() : 0;
        bool waiting = false;
        routed += shard->reports().drain_while(
            kMaxReportsPerShard,
            [this, durable, &waiting](const engine::Report& r) noexcept {
                if (hold_until_durable_ && !engine::durable_by(r.commit, durable)) {
                    waiting = true;
                    return false;
                }
                return true;
            },
            [this, now_tsc](const engine::Report& r) noexcept {
                if (latency_ != nullptr && r.ingress_tsc != 0 && now_tsc >= r.ingress_tsc) {
                    latency_->record(now_tsc - r.ingress_tsc);
                }
                deliver(r.session, {r.bytes.data(), r.length});
            });
        stats_.durable_waits += waiting ? 1U : 0U;
    }
    return routed;
}

std::byte* Gateway::held(core::SessionId session, std::uint64_t number) noexcept {
    PLANCK_EXPECT(number != 0);
    if (retain_reports_ == 0) {
        return nullptr;
    }
    std::uint16_t history = history_of_[session.raw()];
    if (history == kNoHistory) {
        if (histories_ == retain_sessions_) {
            return nullptr;  // every block is taken
        }
        history = static_cast<std::uint16_t>(histories_);
        history_of_[session.raw()] = history;
        ++histories_;
    }
    const std::size_t index = std::size_t{history} * retain_reports_ +
                              static_cast<std::size_t>((number - 1) & (retain_reports_ - 1));
    return history_ + index * wire::kMaxReportSize;
}

void Gateway::rebuild(std::span<const engine::ReplayedReports* const> replayed) noexcept {
    if (replayed.empty() || retain_reports_ == 0) {
        return;
    }
    PLANCK_EXPECT(replayed.size() <= core::kMaxShards);
    for (std::size_t id = 1; id < kSessionIds; ++id) {
        const core::SessionId session{static_cast<std::uint16_t>(id)};
        std::array<std::uint32_t, core::kMaxShards> next{};
        std::uint64_t total = 0;
        for (const engine::ReplayedReports* const shard : replayed) {
            total += shard->kept(session);
        }
        // Only the latest are held, as with reports that arrive live.
        std::uint64_t skip = (total > retain_reports_) ? (total - retain_reports_) : 0;
        for (std::uint64_t taken = 0; taken < total; ++taken) {
            // The earliest report not yet taken. Two shards cannot say
            // which of them spoke first within one nanosecond, and then the
            // lower shard goes first, so that every restart agrees.
            std::size_t from = replayed.size();
            for (std::size_t shard = 0; shard < replayed.size(); ++shard) {
                if (next[shard] == replayed[shard]->kept(session)) {
                    continue;
                }
                if (from == replayed.size() ||
                    replayed[shard]->at(session, next[shard]).timestamp_ns <
                        replayed[from]->at(session, next[from]).timestamp_ns) {
                    from = shard;
                }
            }
            PLANCK_ASSERT(from != replayed.size());
            const engine::ReplayedReports::Entry& entry = replayed[from]->at(session, next[from]);
            ++next[from];
            if (skip != 0) {
                --skip;
                continue;
            }
            const std::uint64_t number = next_report_[id];
            std::byte* const slot = held(session, number);
            if (slot == nullptr) {
                break;  // more sessions than there is room to hold reports for
            }
            std::memcpy(slot, entry.bytes.data(), entry.length);
            next_report_[id] = number + 1;
            ++stats_.reports_rebuilt;
        }
    }
}

std::uint64_t Gateway::oldest_held(core::SessionId session) const noexcept {
    const std::uint64_t next = next_report_[session.raw()];
    if (history_of_[session.raw()] == kNoHistory) {
        return next;
    }
    return (next > retain_reports_) ? next - retain_reports_ : 1;
}

void Gateway::deliver(core::SessionId session, std::span<const std::byte> bytes) noexcept {
    PLANCK_EXPECT(session.raw() != 0);
    PLANCK_EXPECT(bytes.size() >= sizeof(wire::MsgHeader) && bytes.size() <= wire::kMaxReportSize);
    const std::uint64_t number = next_report_[session.raw()];
    if (std::byte* const slot = held(session, number); slot != nullptr) {
        std::memcpy(slot, bytes.data(), bytes.size());
    }
    next_report_[session.raw()] = number + 1;

    Connection* const connection = find(session);
    if (connection == nullptr) {
        // Its owner has no connection just now.
        ++stats_.reports_unsent;
        return;
    }
    if (connection->behind) {
        return;  // it gets this one in its turn, after the ones before it
    }
    PLANCK_ASSERT(connection->next_send == number);
    connection->next_send = number + 1;
    ++stats_.reports_out;
    queue(*connection, bytes);
}

std::size_t Gateway::send_held() noexcept {
    std::size_t sent = 0;
    for (Connection& connection : connections_) {
        if (!connection.open || !connection.behind) {
            continue;
        }
        const core::SessionId session = connection.session;
        const std::uint64_t live = next_report_[session.raw()];
        // Each pass sends one report, and no more are held than this.
        for (std::uint64_t i = 0; i < retain_reports_ && connection.next_send < live; ++i) {
            if (connection.next_send < oldest_held(session)) {
                // New reports have overwritten the ones it was waiting for.
                ++stats_.slow_consumers;
                disconnect(connection);
                break;
            }
            const std::byte* const slot = held(session, connection.next_send);
            PLANCK_ASSERT(slot != nullptr);
            wire::MsgHeader header;
            std::memcpy(&header, slot, sizeof(header));
            PLANCK_ASSERT(header.length >= sizeof(header) && header.length <= wire::kMaxReportSize);
            if (header.length > tx_capacity_ - connection.tx_length) {
                break;  // the rest on a later pass, once this much has gone
            }
            ++connection.next_send;
            ++stats_.reports_recovered;
            ++sent;
            queue(connection, {slot, header.length});
        }
        if (connection.open && connection.behind && connection.next_send == live) {
            connection.behind = false;
            --behind_count_;
        }
    }
    return sent;
}

template <wire::Message T>
void Gateway::queue_message(Connection& connection, const T& message) noexcept {
    queue(connection, {reinterpret_cast<const std::byte*>(&message), sizeof(T)});
}

void Gateway::queue(Connection& connection, std::span<const std::byte> bytes) noexcept {
    PLANCK_EXPECT(connection.open);
    PLANCK_EXPECT(!bytes.empty() && bytes.size() <= wire::kMaxMessageSize);

    if (bytes.size() > (tx_capacity_ - connection.tx_length)) {
        // The client is not reading. Holding its backlog would mean either
        // unbounded memory or stalling everyone else, so it goes.
        ++stats_.slow_consumers;
        disconnect(connection);
        return;
    }
    std::memcpy(connection.tx + connection.tx_length, bytes.data(), bytes.size());
    connection.tx_length += static_cast<std::uint32_t>(bytes.size());
    connection.sent_ns = now_ns_;
    if (!connection.dirty) {
        connection.dirty = true;
        PLANCK_ASSERT(dirty_count_ < dirty_slots_.size());
        dirty_slots_[dirty_count_] = slot_of(connection);
        ++dirty_count_;
    }
}

void Gateway::flush_dirty() noexcept {
    // One send per connection per pass, however many messages were queued.
    std::size_t still_dirty = 0;
    for (std::size_t i = 0; i < dirty_count_; ++i) {
        Connection& connection = connections_[dirty_slots_[i]];
        if (!connection.open || !connection.dirty) {
            continue;  // disconnected since it was queued
        }
        if (connection.tx_length != 0) {
            const net::IoResult result = connection.socket.send({connection.tx, connection.tx_length});
            if (ok(result.status)) {
                const auto sent = static_cast<std::uint32_t>(result.bytes);
                connection.tx_length -= sent;
                if (connection.tx_length != 0) {
                    std::memmove(connection.tx, connection.tx + sent, connection.tx_length);
                }
            } else if (result.status != Status::WouldBlock) {
                disconnect(connection);
                continue;
            }
        }
        if (connection.tx_length == 0) {
            connection.dirty = false;
            if (connection.closing) {
                disconnect(connection);  // it has been told why
            }
        } else {
            // The socket would not take it all. Try again next pass.
            dirty_slots_[still_dirty] = dirty_slots_[i];
            ++still_dirty;
        }
    }
    dirty_count_ = still_dirty;
}

void Gateway::disconnect(Connection& connection) noexcept {
    PLANCK_EXPECT(connection.open);
    PLANCK_EXPECT(active_ > 0);

    // The session lives on without a connection, and the shards are told.
    const core::SessionId session = connection.session;
    if (session.raw() != 0) {
        PLANCK_ASSERT(slot_by_session_[session.raw()] == slot_of(connection));
        slot_by_session_[session.raw()] = kNoConnection;
        close_session(session);
    }
    // The poller forgets a descriptor when it is closed, but say so anyway.
    static_cast<void>(poller_.remove(connection.socket));
    connection.socket.close();
    connection.session = core::SessionId{};
    connection.open = false;
    connection.closing = false;
    connection.dirty = false;
    if (connection.behind) {
        connection.behind = false;
        PLANCK_ASSERT(behind_count_ > 0);
        --behind_count_;
    }
    connection.next_send = 0;
    connection.rx_length = 0;
    connection.tx_length = 0;
    --active_;
    ++stats_.disconnects;
}

void Gateway::keep_time() noexcept {
    const std::uint64_t before = now_ns_;
    const std::uint64_t read = (clock_ != nullptr) ? clock_() : sys::monotonic_now().raw();
    now_ns_ = (read > before) ? read : before;
    if (now_ns_ - before < kOwnPauseNs) {
        return;
    }
    // The gateway itself was held up: descheduled, stopped in a debugger,
    // or busy. Whatever clients sent meanwhile has not been read yet, so
    // the silence is ours and not theirs. Everyone starts afresh.
    for (Connection& connection : connections_) {
        if (connection.open) {
            connection.heard_ns = now_ns_;
            connection.opened_ns = now_ns_;
        }
    }
    next_check_ns_ = now_ns_ + check_every_ns_;
}

void Gateway::check_connections() noexcept {
    for (Connection& connection : connections_) {
        if (!connection.open) {
            continue;
        }
        if (idle_timeout_ns_ != 0) {
            if (now_ns_ - connection.heard_ns >= idle_timeout_ns_) {
                ++stats_.idle_timeouts;
                disconnect(connection);
                continue;
            }
            // Talking is not enough: it has to say who it is.
            if (connection.session.raw() == 0 &&
                now_ns_ - connection.opened_ns >= idle_timeout_ns_) {
                ++stats_.login_timeouts;
                disconnect(connection);
                continue;
            }
        }
        if (heartbeat_ns_ != 0 && connection.session.raw() != 0 && !connection.closing &&
            now_ns_ - connection.sent_ns >= heartbeat_ns_) {
            ++stats_.heartbeats_out;
            queue_message(connection, wire::Heartbeat{});
        }
    }
}

void Gateway::close_session(core::SessionId session) noexcept {
    PLANCK_EXPECT(session.raw() != 0);
    PLANCK_EXPECT(close_owed_[session.raw()] == 0);

    std::uint16_t owed = 0;
    for (std::size_t i = 0; i < shards_.size(); ++i) {
        ++stats_.session_closes;
        if (!shards_[i]->commands().try_push(engine::make_session_closed(session))) {
            owed = static_cast<std::uint16_t>(owed | (1U << i));
            ++stats_.session_closes_delayed;
        }
    }
    if (owed != 0) [[unlikely]] {
        // A session is listed at most once: it cannot log in, and so cannot
        // close again, until this is settled.
        PLANCK_ASSERT(owed_count_ < owed_sessions_.size());
        close_owed_[session.raw()] = owed;
        owed_sessions_[owed_count_] = session.raw();
        ++owed_count_;
    }
}

void Gateway::send_owed_closes() noexcept {
    std::size_t still_owed = 0;
    for (std::size_t i = 0; i < owed_count_; ++i) {
        const std::uint16_t session = owed_sessions_[i];
        std::uint16_t owed = close_owed_[session];
        for (std::size_t shard = 0; shard < shards_.size(); ++shard) {
            const auto bit = static_cast<std::uint16_t>(1U << shard);
            if ((owed & bit) != 0 &&
                shards_[shard]->commands().try_push(
                    engine::make_session_closed(core::SessionId{session}))) {
                owed = static_cast<std::uint16_t>(owed & ~bit);
            }
        }
        close_owed_[session] = owed;
        if (owed != 0) {
            owed_sessions_[still_owed] = session;
            ++still_owed;
        }
    }
    owed_count_ = still_owed;
}

void Gateway::idle() const noexcept {
    if (idle_ == engine::IdlePolicy::Spin) {
        core::cpu_relax();
    } else {
        static_cast<void>(::sched_yield());
    }
}

}  // namespace planck::gateway
