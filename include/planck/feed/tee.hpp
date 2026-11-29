#ifndef PLANCK_FEED_TEE_HPP
#define PLANCK_FEED_TEE_HPP

#include <cstdint>
#include <type_traits>

#include "planck/engine/messages.hpp"
#include "planck/ring/spsc.hpp"

namespace planck::feed {

// One published feed message with the sequence number it went out under.
// The publisher hands a copy of everything it publishes on a stream to
// whoever keeps that stream's books for recovery.
struct FeedRecord {
    std::uint64_t sequence = 0;
    engine::MarketEvent event{};
    std::uint64_t reserved = 0;
};

static_assert(sizeof(FeedRecord) == 64);
static_assert(std::is_trivially_copyable_v<FeedRecord>);

// The publisher is the only producer, the recovery service the only
// consumer. The publisher never waits for it: if the ring is full the
// record is dropped, and the gap in the sequence numbers says so.
using Tee = ring::SpscRing<FeedRecord>;

}  // namespace planck::feed

#endif  // PLANCK_FEED_TEE_HPP
