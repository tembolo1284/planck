#ifndef PLANCK_REPLICATION_LINK_HPP
#define PLANCK_REPLICATION_LINK_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>

#include "planck/core/config.hpp"
#include "planck/journal/format.hpp"
#include "planck/wire/types.hpp"

// What a primary and its standby say to one another (S-43).
//
// The standby connects, over TCP. Then:
//
//   standby                         primary
//   Hello: who it follows ---->
//                       <----       Hello: who it is
//                       <----       Layout: one journal file header a shard
//   Position, a shard   ---->
//                       <----       Verdict
//                       <----       Data: journal records, as written
//   Ack                 ---->
//                       <----       Heartbeat, when there is nothing to send
//
// Every message starts with a Head. Integers are little-endian and structs
// have no padding. This is not the order entry protocol and shares no
// version number with it: only a venue and its own standby speak it.
//
// Version 2 is wire version 5's (docs/wire_v5.md, S-49): each end says
// which venue it is, or follows, and which start of it. Version 1 had a
// sixteen-byte Hello from the standby and none from the primary.
namespace planck::replication {

inline constexpr std::uint32_t kMagic = 0x50524C50;  // "PLRP"
inline constexpr std::uint16_t kVersion = 2;

enum class Type : std::uint8_t {
    Hello = 1,
    Layout = 2,
    Position = 3,
    Verdict = 4,
    Data = 5,
    Ack = 6,
    Heartbeat = 7,
};

struct Head {
    // The whole message, this included.
    std::uint32_t length = 0;
    Type type = Type::Heartbeat;
    std::uint8_t reserved[3] = {};
};

// How a Hello begins in every version of this link: enough to know that
// it is this protocol, and which version of it.
struct Preamble {
    Head head{};
    std::uint32_t magic = 0;
    std::uint16_t version = 0;
    std::uint16_t reserved = 0;
};

// From the standby: the history its copy belongs to, the highest
// generation of it that it has followed and the epoch of that start. All
// zero from a copy that has followed no venue with an identity.
//
// From the primary: the venue it is, and the epoch of this start. The
// venue is all zero if it was started without an identity.
struct Hello {
    Head head{sizeof(Hello), Type::Hello, {}};
    std::uint32_t magic = kMagic;
    std::uint16_t version = kVersion;
    std::uint16_t reserved = 0;
    wire::VenueId venue{};
    std::uint64_t epoch = 0;
};

// Followed by `shards` journal file headers, one for each shard in the
// primary's order. A standby that has no file for a shard begins one with
// exactly these bytes, so the two files are the same from the first.
struct Layout {
    Head head{sizeof(Layout), Type::Layout, {}};
    std::uint16_t shards = 0;
    std::uint16_t reserved = 0;
    std::uint32_t reserved2 = 0;
};

// How much of one shard's journal the standby holds, and the checksum of
// the last record of it, which is how the primary knows that it is the
// same journal as its own and not one that parted from it.
struct Position {
    Head head{sizeof(Position), Type::Position, {}};
    std::uint16_t shard = 0;
    std::uint16_t reserved = 0;
    std::uint32_t last_checksum = 0;
    std::uint64_t records = 0;
};

enum class Verdict : std::uint8_t {
    // Records follow.
    Go = 0,
    BadVersion = 1,
    // The standby holds a record this primary does not: the same number,
    // other contents. One of the two journals is not this venue's history.
    Diverged = 2,
    // The standby holds more than the primary. The primary lost its tail,
    // and the standby is now the better copy.
    Ahead = 3,
    // The standby's shards are not this primary's.
    UnknownShard = 4,
    // The copy belongs to another history than the primary's, or one of
    // the two has an identity and the other has none.
    WrongHistory = 5,
    // The primary is an earlier generation than one the copy has followed:
    // a venue that was replaced.
    Stale = 6,
    // The primary is the generation the copy follows, under another epoch:
    // two venues were started from one copy of the files.
    Twin = 7,
    // Never sent. What a standby concludes of a primary with no identity
    // when it was not told to allow one.
    Unmanaged = 8,
};
inline constexpr std::size_t kVerdictCount = 9;

struct VerdictMessage {
    Head head{sizeof(VerdictMessage), Type::Verdict, {}};
    Verdict verdict = Verdict::Go;
    std::uint8_t reserved = 0;
    std::uint16_t shard = 0;
    std::uint32_t reserved2 = 0;
};

// Followed by `count` journal records, the first of them numbered
// first_sequence, exactly as they are in the primary's file.
struct Data {
    Head head{sizeof(Data), Type::Data, {}};
    std::uint16_t shard = 0;
    std::uint16_t reserved = 0;
    std::uint32_t count = 0;
    std::uint64_t first_sequence = 0;
};

// How far the standby has got with a shard: records handed to its kernel,
// and records known to be on its disk.
struct Ack {
    Head head{sizeof(Ack), Type::Ack, {}};
    std::uint16_t shard = 0;
    std::uint16_t reserved = 0;
    std::uint32_t reserved2 = 0;
    std::uint64_t written = 0;
    std::uint64_t synced = 0;
};

struct Heartbeat {
    Head head{sizeof(Heartbeat), Type::Heartbeat, {}};
};

static_assert(sizeof(Head) == 8);
static_assert(sizeof(Preamble) == 16);
static_assert(sizeof(Hello) == 48);
static_assert(offsetof(Hello, venue) == sizeof(Preamble));
static_assert(sizeof(Layout) == 16);
static_assert(sizeof(Position) == 24);
static_assert(sizeof(VerdictMessage) == 16);
static_assert(sizeof(Data) == 24);
static_assert(sizeof(Ack) == 32);
static_assert(sizeof(Heartbeat) == 8);
static_assert(std::is_trivially_copyable_v<Data> && std::is_trivially_copyable_v<Ack>);

// Most records in one Data message: what the journal writes at a time.
inline constexpr std::uint32_t kMaxDataRecords = 1365;
inline constexpr std::size_t kMaxMessageBytes =
    sizeof(Layout) + core::kMaxShards * sizeof(journal::FileHeader) > sizeof(Data) +
            kMaxDataRecords * sizeof(journal::Record)
        ? sizeof(Layout) + core::kMaxShards * sizeof(journal::FileHeader)
        : sizeof(Data) + kMaxDataRecords * sizeof(journal::Record);

// The message at the front of `bytes`, if all of it is there.
struct Frame {
    enum class State : std::uint8_t { Whole, Partial, Bad };
    State state = State::Partial;
    Head head{};
    std::span<const std::byte> bytes{};
};

[[nodiscard]] inline Frame next_frame(std::span<const std::byte> bytes) noexcept {
    Frame frame;
    if (bytes.size() < sizeof(Head)) {
        return frame;
    }
    std::memcpy(&frame.head, bytes.data(), sizeof(Head));
    const auto type = std::to_underlying(frame.head.type);
    if (frame.head.length < sizeof(Head) || frame.head.length > kMaxMessageBytes || type < 1 ||
        type > 7) {
        frame.state = Frame::State::Bad;
        return frame;
    }
    if (bytes.size() < frame.head.length) {
        return frame;
    }
    frame.state = Frame::State::Whole;
    frame.bytes = bytes.first(frame.head.length);
    return frame;
}

// Read a fixed-size message out of a frame. False if it is not that long.
template <typename T>
[[nodiscard]] bool unpack(const Frame& frame, T& out) noexcept {
    if (frame.bytes.size() < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, frame.bytes.data(), sizeof(T));
    return true;
}

[[nodiscard]] std::string_view to_string(Verdict verdict) noexcept;

}  // namespace planck::replication

#endif  // PLANCK_REPLICATION_LINK_HPP
