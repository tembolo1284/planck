#ifndef PLANCK_FEED_RECEIVER_HPP
#define PLANCK_FEED_RECEIVER_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

#include "planck/core/contract.hpp"
#include "planck/core/status.hpp"
#include "planck/core/types.hpp"
#include "planck/net/socket.hpp"
#include "planck/wire/codec.hpp"
#include "planck/wire/following.hpp"
#include "planck/wire/market_data.hpp"
#include "planck/wire/recovery.hpp"

namespace planck::feed {

struct ReceiverConfig {
    // Where the stream arrives: a multicast group and port, or a plain local
    // address and port. Port 0 lets the kernel choose.
    net::Endpoint listen{};
    // Which shard's stream to accept. Datagrams for any other are ignored.
    std::uint16_t stream_id = 0;
    // The publisher's retransmit port. Port 0 means there is none, and any
    // gap is reported as lost straight away.
    net::Endpoint retransmit_server{};
    // True: begin at sequence 1 and ask the publisher for everything missed
    // so far. False: begin at whatever arrives first.
    bool from_start = false;
    // The venue's recovery service (TCP). Port 0 means there is none.
    //
    // With one, a receiver that is not told to begin at sequence 1 begins
    // with a snapshot, so its books are whole from the first message it
    // delivers. And a gap the retransmit port cannot fill is never skipped:
    // the receiver goes stale, gets the messages or a snapshot from the
    // service, and says when it is whole again. See Receiver::stale().
    net::Endpoint recovery_server{};
    // Which venue to believe (wire version 5, wire/following.hpp). As it
    // stands here no history is expected, so the first venue heard becomes
    // the one followed, and an unmanaged venue is refused. Name a history
    // in `venue` to hold the receiver to it from the start, with the highest
    // generation seen and its epoch if they were kept from an earlier run.
    wire::Following follows{};
};

struct ReceiverStats {
    std::uint64_t datagrams = 0;
    std::uint64_t messages = 0;
    // Datagrams or messages already seen, or not for this stream.
    std::uint64_t ignored = 0;
    std::uint64_t gaps = 0;
    std::uint64_t requests = 0;
    // Messages given up on. Nonzero means the subscriber's books are wrong.
    // Always zero with a recovery service to turn to.
    std::uint64_t lost = 0;
    // Times the receiver went stale, snapshots it then loaded, replay
    // requests it made, and messages it was replayed.
    std::uint64_t stale_periods = 0;
    std::uint64_t snapshots = 0;
    std::uint64_t replays = 0;
    std::uint64_t replayed = 0;
    // Attempts on the recovery service that came to nothing: it could not
    // be reached, went quiet, said something senseless, or refused for a
    // reason that waiting does not cure. The receiver tries again.
    std::uint64_t recovery_failures = 0;
    // Datagrams, and answers of the recovery service, refused for the venue
    // that sent them: another history, a generation below the one followed,
    // the generation followed under another epoch, and an unmanaged venue
    // where none is allowed. Nothing in them was delivered or believed. Any
    // of the first three going up means a second venue is speaking where
    // this receiver listens.
    std::uint64_t wrong_venue = 0;
    std::uint64_t stale_venue = 0;
    std::uint64_t twin_venue = 0;
    std::uint64_t unmanaged_venue = 0;
    // Times the venue followed came back as a later generation. Each one
    // begins the stream again: see Receiver.
    std::uint64_t venue_restarts = 0;
};

// The subscriber's side of the feed. Takes datagrams as they arrive, in
// whatever order and with whatever missing, and hands the messages inside to
// a handler exactly once each and strictly in sequence.
//
// On a gap it stops delivering, asks the publisher to resend from the first
// missing message, and discards anything newer until the hole is filled.
// That is simple and always correct, at the cost of re-requesting messages it
// had already received. If the publisher never answers, the gap is declared
// lost and delivery resumes from the live stream. A subscriber that sees
// stats().lost go up no longer has complete books.
//
// With a recovery service configured that last part never happens (S-40).
// A gap that is too big for the retransmit port, or that it will not fill,
// makes the receiver stale. While stale it delivers nothing from the live
// stream. It connects to the service and asks for the messages it missed.
// If those are too old it asks for a snapshot, and the handler is then
// given, in order:
//
//     a SnapshotBegin                  throw your books away
//     one MdAddOrder per resting order rebuild them, oldest first
//     a SnapshotEnd                    they are whole as of its last_sequence
//
// each with the snapshot's last_sequence as its sequence number. After
// that come the feed's own messages, numbered as ever. A handler that
// keeps books needs to know SnapshotBegin and nothing else new.
//
// Every datagram, and the head of every answer from the recovery service,
// names the venue and the start that sent it, and the receiver follows one
// (wire::Following, docs/wire_v5.md). What another history, an earlier
// generation, a twin or an unwanted unmanaged venue sends is counted and
// otherwise ignored: it is not delivered, and it does not open a gap.
//
// A later generation of the history followed is the venue started again.
// Its stream is numbered from 1 once more, and nothing held from the
// generation before carries on. With a recovery service the receiver goes
// stale and begins with a snapshot, so the handler is told to throw its
// books away. With none it carries on from the new stream and stale() stays
// true: the handler's books are those of a venue that is gone. Either way
// stats().venue_restarts goes up. An unmanaged venue names no generation,
// so its restart is not seen at all.
class Receiver {
public:
    // How long to wait for a retransmission before asking again, and how
    // many times to ask before giving up.
    static constexpr core::Nanos kRequestInterval{2'000'000};
    static constexpr std::uint32_t kMaxRequests = 100;
    // With a recovery service: a gap of more messages than this goes to it
    // and not to the retransmit port. It is what one retransmit request
    // returns.
    static constexpr std::uint64_t kMaxRetransmitGap = 512;
    // How long the recovery service has to say something, how soon to try
    // it again after a failure, or after it said Busy or NotYet.
    static constexpr core::Nanos kRecoveryTimeout{5'000'000'000};
    static constexpr core::Nanos kRecoveryRetry{250'000'000};
    static constexpr core::Nanos kRecoveryAskAgain{20'000'000};
    // How soon to try a service again that answered as a venue this
    // receiver does not follow.
    static constexpr core::Nanos kRecoveryOtherVenue{1'000'000'000};
    // Messages asked for in one replay. Halved if the service says TooMany.
    static constexpr std::uint32_t kReplayMessages = 16384;

    Receiver() noexcept = default;
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    [[nodiscard]] core::Status init(const ReceiverConfig& config) noexcept;

    // Read what has arrived and deliver it. handler is called as
    //     handler(std::uint64_t sequence, std::span<const std::byte> message)
    // where message is one complete wire message. Never blocks. Returns how
    // many messages were delivered.
    template <typename H>
        requires std::is_nothrow_invocable_v<H&, std::uint64_t, std::span<const std::byte>>
    std::size_t poll(H&& handler) noexcept {
        PLANCK_EXPECT(initialised());
        std::size_t delivered = 0;
        std::array<std::byte, wire::kMaxDatagramSize> buffer{};
        for (net::Socket* const socket : {&live_, &replies_}) {
            for (std::size_t i = 0; i < kMaxDatagramsPerPoll && socket->valid(); ++i) {
                net::Endpoint from;
                const net::IoResult result = socket->receive_from(buffer, from);
                if (!core::ok(result.status)) {
                    break;
                }
                delivered += ingest({buffer.data(), result.bytes}, handler);
            }
        }
        chase_gap();
        drive_recovery();
        delivered += read_recovery(handler);
        return delivered;
    }

    // Process one datagram. poll() calls this for each one it reads. It is
    // public so a test, or a capture replay, can feed datagrams by hand.
    template <typename H>
        requires std::is_nothrow_invocable_v<H&, std::uint64_t, std::span<const std::byte>>
    std::size_t ingest(std::span<const std::byte> datagram, H&& handler) noexcept {
        wire::PacketHeader header;
        if (!accept(datagram, header)) {
            return 0;
        }

        std::size_t delivered = 0;
        std::size_t offset = sizeof(header);
        for (std::uint16_t i = 0; i < header.count; ++i) {
            const wire::Frame frame = wire::next_frame(datagram.subspan(offset));
            if (!core::ok(frame.status)) {
                // Damaged past this point. The rest will show up as a gap.
                break;
            }
            offset += frame.bytes.size();
            const std::uint64_t sequence = header.sequence + i;
            if (sequence < expected_) {
                ++stats_.ignored;
                continue;
            }
            PLANCK_ASSERT(sequence == expected_);
            handler(sequence, frame.bytes);
            ++expected_;
            ++delivered;
        }
        stats_.messages += delivered;
        if (delivered != 0) {
            made_progress();
        }
        return delivered;
    }

    [[nodiscard]] bool initialised() const noexcept { return live_.valid(); }
    // Sequence number of the next message to be delivered. Zero until the
    // first datagram arrives.
    [[nodiscard]] std::uint64_t next_sequence() const noexcept { return expected_; }
    // True while a hole is waiting to be filled.
    [[nodiscard]] bool recovering() const noexcept { return gap_end_ != 0; }
    // True while books built from what this receiver has delivered cannot
    // be trusted: it is waiting on the recovery service, or, with none to
    // turn to, it has lost messages for good. Nothing is delivered from
    // the live stream while this is true for the first reason.
    [[nodiscard]] bool stale() const noexcept { return stale_ || broken_; }
    [[nodiscard]] core::Status local_endpoint(net::Endpoint& out) const noexcept {
        return live_.local_endpoint(out);
    }
    [[nodiscard]] const ReceiverStats& stats() const noexcept { return stats_; }
    // Which venue is followed, and which start of it. A subscriber that
    // keeps anything across its own restart keeps this, and hands it back
    // in ReceiverConfig::follows.
    [[nodiscard]] const wire::Following& following() const noexcept { return follows_; }

private:
    static constexpr std::size_t kMaxDatagramsPerPoll = 64;

    // Decide whether a datagram's messages should be walked at all, and note
    // any gap it reveals. Fills header on true.
    [[nodiscard]] bool accept(std::span<const std::byte> datagram,
                              wire::PacketHeader& header) noexcept;
    // Whether the venue that sent a datagram is the one followed. Follows
    // it if this is the first, or a later generation. Counts it if not.
    [[nodiscard]] bool believes(const wire::VenueId& venue, std::uint64_t epoch) noexcept;
    // The same question of the head of a snapshot or a replay. On false the
    // answer is not to be read any further.
    [[nodiscard]] bool believes_answer(const wire::VenueId& venue, std::uint64_t epoch) noexcept;
    [[nodiscard]] bool refused_venue(wire::Verdict verdict) noexcept;
    // The venue has started again. Forget the place in its old stream.
    void begin_again() noexcept;
    void made_progress() noexcept;
    void chase_gap() noexcept;
    void send_request() noexcept;

    // ---- the recovery service ----
    enum class Link : std::uint8_t { Down, Connecting, Asked, Waiting };
    enum class Ask : std::uint8_t { Replay, Snapshot };
    enum class Part : std::uint8_t { Begin, Body, End };
    enum class Take : std::uint8_t { Deliver, Skip, Stop };

    static constexpr std::size_t kMaxRecoveryReadsPerPoll = 8;

    // Read the service's answer and deliver what belongs to the handler.
    template <typename H>
    std::size_t read_recovery(H& handler) noexcept {
        std::size_t delivered = 0;
        for (std::size_t i = 0; i < kMaxRecoveryReadsPerPoll && link_ == Link::Asked; ++i) {
            const net::IoResult result =
                tcp_.receive(std::span<std::byte>{rx_}.subspan(rx_length_));
            if (result.status == core::Status::WouldBlock) {
                break;
            }
            if (!core::ok(result.status)) {
                recovery_failed(kRecoveryRetry);
                break;
            }
            heard_from_service();
            rx_length_ += result.bytes;
            std::size_t offset = 0;
            while (link_ == Link::Asked) {
                const wire::Frame frame =
                    wire::next_frame({rx_.data() + offset, rx_length_ - offset});
                if (frame.status == core::Status::WouldBlock) {
                    break;
                }
                if (!core::ok(frame.status)) {
                    recovery_failed(kRecoveryRetry);
                    break;
                }
                offset += frame.bytes.size();
                std::uint64_t sequence = 0;
                const Take what = take(frame, sequence);
                if (what == Take::Deliver) {
                    handler(sequence, frame.bytes);
                    ++delivered;
                }
            }
            std::memmove(rx_.data(), rx_.data() + offset, rx_length_ - offset);
            rx_length_ -= offset;
        }
        return delivered;
    }
    void become_stale() noexcept;
    // Connect, ask, wait, time out: everything but reading the answer.
    void drive_recovery() noexcept;
    void ask(Ask what) noexcept;
    // One message of the answer. Says whether the handler should see it,
    // and under which sequence number.
    [[nodiscard]] Take take(const wire::Frame& frame, std::uint64_t& sequence) noexcept;
    [[nodiscard]] Take take_begin(const wire::Frame& frame, std::uint64_t& sequence) noexcept;
    void refused(wire::RecoveryRejectReason reason) noexcept;
    // An answer has been read to its end. Ask for more, or stop being stale.
    void answer_complete() noexcept;
    void recovery_failed(core::Nanos retry_in) noexcept;
    void heard_from_service() noexcept;

    net::Socket tcp_{};
    net::Endpoint recovery_server_{};
    std::array<std::byte, 16384> rx_{};
    std::size_t rx_length_ = 0;
    std::uint64_t deadline_ns_ = 0;
    std::uint64_t retry_at_ns_ = 0;
    // Of the answer being read: the snapshot's last_sequence, or the number
    // of the next replayed message, and how many messages are still to come.
    std::uint64_t answer_sequence_ = 0;
    std::uint32_t answer_left_ = 0;
    std::uint32_t replay_messages_ = kReplayMessages;
    Link link_ = Link::Down;
    Ask asked_ = Ask::Replay;
    Part part_ = Part::Begin;
    bool stale_ = false;
    bool broken_ = false;

    net::Socket live_{};
    net::Socket replies_{};
    net::Endpoint server_{};
    std::uint64_t expected_ = 0;
    // One past the newest sequence known to exist while recovering. Zero
    // when there is no gap.
    std::uint64_t gap_end_ = 0;
    std::uint64_t last_request_ns_ = 0;
    std::uint32_t requests_unanswered_ = 0;
    std::uint16_t stream_id_ = 0;
    bool from_start_ = false;
    wire::Following follows_{};
    ReceiverStats stats_{};
};

}  // namespace planck::feed

#endif  // PLANCK_FEED_RECEIVER_HPP
