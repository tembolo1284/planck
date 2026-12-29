#ifndef PLANCK_WIRE_RECOVERY_HPP
#define PLANCK_WIRE_RECOVERY_HPP

#include <cstddef>
#include <cstdint>

#include "planck/wire/types.hpp"

namespace planck::wire {

// Market data recovery. A subscriber that starts late, or that has lost more
// of a stream than it can do without, connects to the venue's recovery
// service over TCP and asks. TCP because the answer can be large, and
// because an answer then goes only to whoever really asked.
//
// Two questions, each answered once:
//
//   SnapshotRequest  ->  SnapshotBegin, one MdAddOrder for every resting
//                        order, SnapshotEnd
//   ReplayRequest    ->  ReplayBegin, then `count` market data messages
//
// or, to either, RecoveryRejected. Several requests may follow one another
// on a connection. A subscriber sends nothing else, and a message that is
// not one of the two requests ends the connection.
//
// A snapshot is the books of one stream as they stood after the feed
// message numbered SnapshotBegin::last_sequence, and before the next. Its
// orders are sent oldest first, so applying them in the order they arrive,
// as if each were an MdAddOrder off the feed, gives every book with the
// right order at the front of every price. The subscriber then applies the
// feed from last_sequence + 1 and holds an exact copy again. A stream that
// has published nothing has last_sequence 0 and no orders.
//
// MdAddOrder::timestamp in a snapshot is when the order first rested, and
// its qty is what is still open.

struct SnapshotRequest {
    static constexpr MsgType kType = MsgType::SnapshotRequest;
    MsgHeader header{sizeof(SnapshotRequest), kType, 0};
    std::uint16_t protocol_version = kProtocolVersion;
    std::uint16_t stream_id = 0;
};

struct ReplayRequest {
    static constexpr MsgType kType = MsgType::ReplayRequest;
    MsgHeader header{sizeof(ReplayRequest), kType, 0};
    std::uint16_t protocol_version = kProtocolVersion;
    std::uint16_t stream_id = 0;
    // The feed sequence number of the first message wanted, and how many.
    std::uint64_t first_sequence = 0;
    std::uint32_t count = 0;
    std::uint32_t reserved = 0;
};

struct SnapshotBegin {
    static constexpr MsgType kType = MsgType::SnapshotBegin;
    MsgHeader header{sizeof(SnapshotBegin), kType, 0};
    std::uint16_t stream_id = 0;
    std::uint16_t reserved = 0;
    // The snapshot holds the effect of every feed message up to and
    // including this one.
    std::uint64_t last_sequence = 0;
    // How many MdAddOrder messages follow, before SnapshotEnd.
    std::uint32_t orders = 0;
    std::uint32_t reserved2 = 0;
    // The venue whose books these are, and which start of it: see
    // PacketHeader::epoch.
    VenueId venue{};
    std::uint64_t epoch = 0;
};

// Says again what SnapshotBegin said, so a subscriber can tell that it has
// the whole snapshot and that it is the one it was reading.
struct SnapshotEnd {
    static constexpr MsgType kType = MsgType::SnapshotEnd;
    MsgHeader header{sizeof(SnapshotEnd), kType, 0};
    std::uint16_t stream_id = 0;
    std::uint16_t reserved = 0;
    std::uint64_t last_sequence = 0;
};

// The next `count` messages are the feed messages numbered first_sequence,
// first_sequence + 1 and so on, as they were published. `count` can be
// fewer than were asked for if the stream ends sooner.
struct ReplayBegin {
    static constexpr MsgType kType = MsgType::ReplayBegin;
    MsgHeader header{sizeof(ReplayBegin), kType, 0};
    std::uint16_t stream_id = 0;
    std::uint16_t reserved = 0;
    std::uint64_t first_sequence = 0;
    std::uint32_t count = 0;
    std::uint32_t reserved2 = 0;
    // The venue that kept these messages, and which start of it.
    VenueId venue{};
    std::uint64_t epoch = 0;
};

struct RecoveryRejected {
    static constexpr MsgType kType = MsgType::RecoveryRejected;
    MsgHeader header{sizeof(RecoveryRejected), kType, 0};
    RecoveryRejectReason reason = RecoveryRejectReason::UnsupportedVersion;
    std::uint8_t reserved[3] = {0, 0, 0};
};

static_assert(Message<SnapshotRequest> && sizeof(SnapshotRequest) == 8);
static_assert(offsetof(SnapshotRequest, protocol_version) == 4);
static_assert(offsetof(SnapshotRequest, stream_id) == 6);
static_assert(Message<ReplayRequest> && sizeof(ReplayRequest) == 24);
static_assert(offsetof(ReplayRequest, stream_id) == 6);
static_assert(offsetof(ReplayRequest, first_sequence) == 8 && offsetof(ReplayRequest, count) == 16);
static_assert(Message<SnapshotBegin> && sizeof(SnapshotBegin) == 56);
static_assert(offsetof(SnapshotBegin, stream_id) == 4);
static_assert(offsetof(SnapshotBegin, last_sequence) == 8 && offsetof(SnapshotBegin, orders) == 16);
static_assert(offsetof(SnapshotBegin, venue) == 24 && offsetof(SnapshotBegin, epoch) == 48);
static_assert(Message<SnapshotEnd> && sizeof(SnapshotEnd) == 16);
static_assert(offsetof(SnapshotEnd, stream_id) == 4 && offsetof(SnapshotEnd, last_sequence) == 8);
static_assert(Message<ReplayBegin> && sizeof(ReplayBegin) == 56);
static_assert(offsetof(ReplayBegin, first_sequence) == 8 && offsetof(ReplayBegin, count) == 16);
static_assert(offsetof(ReplayBegin, venue) == 24 && offsetof(ReplayBegin, epoch) == 48);
static_assert(Message<RecoveryRejected> && sizeof(RecoveryRejected) == 8);
static_assert(offsetof(RecoveryRejected, reason) == 4);

}  // namespace planck::wire

#endif  // PLANCK_WIRE_RECOVERY_HPP
