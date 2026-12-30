#include "planck/feed/receiver.hpp"

#include <algorithm>
#include <utility>

#include "planck/sys/clock.hpp"

namespace planck::feed {

using core::ok;
using core::Status;

Status Receiver::init(const ReceiverConfig& config) noexcept {
    if (initialised()) {
        return Status::Duplicate;
    }
    net::Socket live;
    if (const Status status = net::udp_open_receiver(config.listen, live); !ok(status)) {
        return status;
    }
    if (config.retransmit_server.port != 0) {
        // Requests go out of this socket and the replies come back to it.
        if (const Status status =
                net::udp_open_receiver(net::Endpoint{net::kAnyAddress, 0}, replies_);
            !ok(status)) {
            return status;
        }
    }
    server_ = config.retransmit_server;
    recovery_server_ = config.recovery_server;
    stream_id_ = config.stream_id;
    from_start_ = config.from_start;
    follows_ = config.follows;
    expected_ = config.from_start ? 1 : 0;
    gap_end_ = 0;
    live_ = std::move(live);
    if (recovery_server_.port != 0 && !config.from_start) {
        // Books first. The live stream is only watched until they are in.
        become_stale();
    }
    return Status::Ok;
}

bool Receiver::accept(std::span<const std::byte> datagram, wire::PacketHeader& header) noexcept {
    if (datagram.size() < sizeof(header)) {
        ++stats_.ignored;
        return false;
    }
    std::memcpy(&header, datagram.data(), sizeof(header));
    // A datagram in a version this code does not speak is not read at all:
    // nothing after the version can be trusted to mean what it means here.
    if (header.version != wire::kProtocolVersion || header.stream_id != stream_id_ ||
        header.reserved != 0 || header.sequence == 0) {
        ++stats_.ignored;
        return false;
    }
    // Before anything in it is believed, the sequence numbers included: a
    // venue that is not the one followed must not be able to open a gap.
    if (!believes(header.venue, header.epoch)) {
        return false;
    }
    ++stats_.datagrams;

    if (stale_) {
        // Not delivered: the recovery service will supply it in its turn.
        // Only note how far the stream has got.
        gap_end_ = std::max(gap_end_, header.sequence + header.count);
        return false;
    }
    if (expected_ == 0) {
        // First contact. Start wherever the stream is now.
        expected_ = header.sequence;
    }
    // One past the last sequence this datagram proves to exist. A heartbeat
    // has no messages and its sequence is the next one to be used.
    const std::uint64_t proven_end = header.sequence + header.count;

    if (header.sequence > expected_) {
        // Something before this never arrived.
        if (gap_end_ == 0) {
            ++stats_.gaps;
            requests_unanswered_ = 0;
            last_request_ns_ = 0;
        }
        gap_end_ = std::max(gap_end_, proven_end);
        return false;
    }
    if (proven_end <= expected_) {
        if (header.count != 0) {
            ++stats_.ignored;  // nothing new in it
        }
        return false;
    }
    return true;
}

bool Receiver::refused_venue(wire::Verdict verdict) noexcept {
    switch (verdict) {
        case wire::Verdict::Same:
        case wire::Verdict::First:
        case wire::Verdict::Newer:
            return false;
        case wire::Verdict::WrongHistory:
            ++stats_.wrong_venue;
            break;
        case wire::Verdict::Stale:
            ++stats_.stale_venue;
            break;
        case wire::Verdict::Twin:
            ++stats_.twin_venue;
            break;
        case wire::Verdict::Unmanaged:
            ++stats_.unmanaged_venue;
            break;
    }
    return true;
}

bool Receiver::believes(const wire::VenueId& venue, std::uint64_t epoch) noexcept {
    const wire::Verdict verdict = follows_.take(venue, epoch);
    if (refused_venue(verdict)) {
        return false;
    }
    if (verdict == wire::Verdict::Newer) {
        begin_again();
    }
    return true;
}

void Receiver::begin_again() noexcept {
    ++stats_.venue_restarts;
    // Whatever the recovery service was saying, it was about the stream of
    // the generation before. So was the place kept in that stream.
    tcp_.close();
    link_ = Link::Down;
    part_ = Part::Begin;
    replay_messages_ = kReplayMessages;
    retry_at_ns_ = 0;
    gap_end_ = 0;
    requests_unanswered_ = 0;
    last_request_ns_ = 0;
    if (recovery_server_.port == 0) {
        // Nobody to ask for the new books, and no way to tell the handler
        // that its own are those of a venue that is gone. Carry on from the
        // new stream and say so for good.
        expected_ = from_start_ ? 1 : 0;
        broken_ = true;
        return;
    }
    // Begin as a late subscriber does: with a snapshot.
    expected_ = 0;
    if (!stale_) {
        stale_ = true;
        ++stats_.stale_periods;
    }
}

void Receiver::made_progress() noexcept {
    requests_unanswered_ = 0;
    if (gap_end_ != 0 && expected_ >= gap_end_) {
        gap_end_ = 0;  // hole filled
    } else if (gap_end_ != 0) {
        // Part of the hole is filled. Ask for the next part without waiting
        // out the retry interval.
        last_request_ns_ = 0;
    }
}

void Receiver::chase_gap() noexcept {
    if (gap_end_ == 0 || stale_) {
        return;
    }
    PLANCK_ASSERT(expected_ != 0 && expected_ < gap_end_);

    const bool have_service = recovery_server_.port != 0;
    const bool too_big = have_service && (gap_end_ - expected_) > kMaxRetransmitGap;
    const bool can_ask = replies_.valid() && (requests_unanswered_ < kMaxRequests) && !too_big;
    if (!can_ask && have_service) {
        become_stale();
        return;
    }
    if (!can_ask) {
        // No publisher to ask, or it has stopped answering. Skip the hole and
        // carry on from the live stream. The caller's books are now wrong.
        broken_ = true;
        stats_.lost += gap_end_ - expected_;
        expected_ = gap_end_;
        gap_end_ = 0;
        requests_unanswered_ = 0;
        return;
    }

    const std::uint64_t now = sys::monotonic_now().raw();
    if (last_request_ns_ == 0 || (now - last_request_ns_) >= kRequestInterval.raw()) {
        send_request();
        last_request_ns_ = now;
        ++requests_unanswered_;
    }
}

void Receiver::send_request() noexcept {
    const std::uint64_t missing = gap_end_ - expected_;
    const wire::PacketHeader request{
        .sequence = expected_,
        .count = static_cast<std::uint16_t>(std::min<std::uint64_t>(missing, 0xFFFF)),
        .stream_id = stream_id_,
        .reserved = 0};
    std::array<std::byte, sizeof(request)> bytes{};
    std::memcpy(bytes.data(), &request, sizeof(request));
    // If this is lost too, the retry timer sends another.
    static_cast<void>(replies_.send_to(bytes, server_));
    ++stats_.requests;
}

// ---- the recovery service ----

void Receiver::become_stale() noexcept {
    PLANCK_EXPECT(!stale_ && link_ == Link::Down);
    stale_ = true;
    retry_at_ns_ = 0;
    ++stats_.stale_periods;
}

bool Receiver::believes_answer(const wire::VenueId& venue, std::uint64_t epoch) noexcept {
    const wire::Verdict verdict = follows_.take(venue, epoch);
    if (refused_venue(verdict)) {
        // Asking again at once will not help: only a service that is put
        // right, or the venue it belongs to going away, changes the answer.
        recovery_failed(kRecoveryOtherVenue);
        return false;
    }
    if (verdict == wire::Verdict::Newer) {
        // The service is of a later generation than the stream heard so
        // far. What was asked of it was asked about the old stream, so this
        // answer is not the one wanted. Hang up and begin again: the next
        // thing asked for is a snapshot, and its venue is then the one
        // followed.
        begin_again();
        return false;
    }
    return true;
}

void Receiver::recovery_failed(core::Nanos retry_in) noexcept {
    tcp_.close();
    link_ = Link::Down;
    retry_at_ns_ = sys::monotonic_now().raw() + retry_in.raw();
    ++stats_.recovery_failures;
}

void Receiver::heard_from_service() noexcept {
    deadline_ns_ = sys::monotonic_now().raw() + kRecoveryTimeout.raw();
}

void Receiver::drive_recovery() noexcept {
    if (!stale_) {
        return;
    }
    const std::uint64_t now = sys::monotonic_now().raw();
    switch (link_) {
        case Link::Down:
            if (now < retry_at_ns_) {
                return;
            }
            if (!ok(net::tcp_connect_start(recovery_server_, tcp_))) {
                recovery_failed(kRecoveryRetry);
                return;
            }
            link_ = Link::Connecting;
            rx_length_ = 0;
            deadline_ns_ = now + kRecoveryTimeout.raw();
            return;
        case Link::Connecting: {
            const Status status = tcp_.connect_status();
            if (ok(status)) {
                // With no place in the stream there is nothing to replay from.
                ask((expected_ == 0) ? Ask::Snapshot : Ask::Replay);
            } else if (status != Status::WouldBlock || now > deadline_ns_) {
                recovery_failed(kRecoveryRetry);
            }
            return;
        }
        case Link::Waiting:
            if (now >= retry_at_ns_) {
                ask(asked_);
            }
            return;
        case Link::Asked:
            if (now > deadline_ns_) {
                recovery_failed(kRecoveryRetry);
            }
            return;
    }
}

void Receiver::ask(Ask what) noexcept {
    std::array<std::byte, sizeof(wire::ReplayRequest)> bytes{};
    std::size_t length = 0;
    if (what == Ask::Snapshot) {
        wire::SnapshotRequest request;
        request.stream_id = stream_id_;
        std::memcpy(bytes.data(), &request, sizeof(request));
        length = sizeof(request);
    } else {
        PLANCK_ASSERT(expected_ != 0);
        wire::ReplayRequest request;
        request.stream_id = stream_id_;
        request.first_sequence = expected_;
        request.count = replay_messages_;
        std::memcpy(bytes.data(), &request, sizeof(request));
        length = sizeof(request);
        ++stats_.replays;
    }
    const net::IoResult result = tcp_.send({bytes.data(), length});
    if (!ok(result.status) || result.bytes != length) {
        recovery_failed(kRecoveryRetry);
        return;
    }
    asked_ = what;
    part_ = Part::Begin;
    link_ = Link::Asked;
    heard_from_service();
}

Receiver::Take Receiver::take(const wire::Frame& frame, std::uint64_t& sequence) noexcept {
    if (part_ == Part::Begin) {
        return take_begin(frame, sequence);
    }
    if (asked_ == Ask::Snapshot && part_ == Part::Body) {
        if (frame.type != wire::MsgType::MdAddOrder) {
            recovery_failed(kRecoveryRetry);
            return Take::Stop;
        }
        sequence = answer_sequence_;
        if (--answer_left_ == 0) {
            part_ = Part::End;
        }
        return Take::Deliver;
    }
    if (asked_ == Ask::Snapshot) {
        wire::SnapshotEnd end;
        if (!ok(wire::decode(frame.bytes, end)) || end.stream_id != stream_id_ ||
            end.last_sequence != answer_sequence_) {
            recovery_failed(kRecoveryRetry);
            return Take::Stop;
        }
        // The handler's books are now those of the stream after this
        // message, wherever the receiver was before.
        sequence = answer_sequence_;
        expected_ = answer_sequence_ + 1;
        ++stats_.snapshots;
        answer_complete();
        return Take::Deliver;
    }

    // A replayed message. They come in order from the one asked for.
    if (wire::is_recovery(frame.type) || answer_sequence_ != expected_) {
        recovery_failed(kRecoveryRetry);
        return Take::Stop;
    }
    sequence = expected_;
    ++expected_;
    ++answer_sequence_;
    ++stats_.messages;
    ++stats_.replayed;
    if (--answer_left_ == 0) {
        answer_complete();
    }
    return Take::Deliver;
}

Receiver::Take Receiver::take_begin(const wire::Frame& frame, std::uint64_t& sequence) noexcept {
    wire::RecoveryRejected rejected;
    if (ok(wire::decode(frame.bytes, rejected))) {
        refused(rejected.reason);
        return Take::Stop;
    }
    if (asked_ == Ask::Snapshot) {
        wire::SnapshotBegin begin;
        if (!ok(wire::decode(frame.bytes, begin)) || begin.stream_id != stream_id_) {
            recovery_failed(kRecoveryRetry);
            return Take::Stop;
        }
        if (!believes_answer(begin.venue, begin.epoch)) {
            return Take::Stop;
        }
        answer_sequence_ = begin.last_sequence;
        answer_left_ = begin.orders;
        part_ = (begin.orders == 0) ? Part::End : Part::Body;
        sequence = begin.last_sequence;
        return Take::Deliver;
    }
    wire::ReplayBegin begin;
    if (!ok(wire::decode(frame.bytes, begin)) || begin.stream_id != stream_id_) {
        recovery_failed(kRecoveryRetry);
        return Take::Stop;
    }
    if (!believes_answer(begin.venue, begin.epoch)) {
        return Take::Stop;
    }
    if (begin.first_sequence != expected_ || begin.count == 0) {
        recovery_failed(kRecoveryRetry);
        return Take::Stop;
    }
    answer_sequence_ = begin.first_sequence;
    answer_left_ = begin.count;
    part_ = Part::Body;
    return Take::Skip;
}

void Receiver::refused(wire::RecoveryRejectReason reason) noexcept {
    using wire::RecoveryRejectReason;
    switch (reason) {
        case RecoveryRejectReason::TooOld:
            // What was missed is gone. The books as they stand are not.
            ask(Ask::Snapshot);
            return;
        case RecoveryRejectReason::TooMany:
            replay_messages_ = std::max<std::uint32_t>(replay_messages_ / 2, 1);
            ask(asked_);
            return;
        case RecoveryRejectReason::Busy:
        case RecoveryRejectReason::NotYet:
            // Both pass. Keep the connection and ask again shortly.
            link_ = Link::Waiting;
            retry_at_ns_ = sys::monotonic_now().raw() + kRecoveryAskAgain.raw();
            return;
        case RecoveryRejectReason::UnsupportedVersion:
        case RecoveryRejectReason::UnknownStream:
        case RecoveryRejectReason::NotReady:
            break;
    }
    // Asking again at once will not help. Stay stale and try now and then:
    // only a venue that restarts or is put right changes the answer.
    recovery_failed(core::Nanos{4 * kRecoveryRetry.raw()});
}

void Receiver::answer_complete() noexcept {
    part_ = Part::Begin;
    const std::uint64_t behind = (gap_end_ > expected_) ? (gap_end_ - expected_) : 0;
    if (behind > kMaxRetransmitGap || (behind != 0 && !replies_.valid())) {
        // The stream moved on while the answer came. Ask for that too.
        ask(Ask::Replay);
        return;
    }
    // Whole, or near enough for the retransmit port to finish.
    tcp_.close();
    link_ = Link::Down;
    stale_ = false;
    requests_unanswered_ = 0;
    last_request_ns_ = 0;
    if (behind == 0) {
        gap_end_ = 0;
    }
}

}  // namespace planck::feed
