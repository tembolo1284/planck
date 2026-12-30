#ifndef PLANCK_WIRE_FOLLOWING_HPP
#define PLANCK_WIRE_FOLLOWING_HPP

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "planck/wire/types.hpp"

namespace planck::wire {

// What a consumer makes of the venue that has just spoken to it. A consumer
// is anything that accepts what a venue says: a client, a feed subscriber,
// a standby. These are rules 1 to 7 of "What a consumer does" in
// docs/wire_v5.md, as one function, so that every consumer gives the same
// answer. rust/planck-wire has the same function, and both are tested
// against tests/fixtures/wire/following_cases.txt.
//
// The first three are yes. The rest are no, and say why.
enum class Verdict : std::uint8_t {
    // The start already followed. Carry on.
    Same = 0,
    // Nothing was followed yet, and this is now it (rule 1).
    First = 1,
    // A later generation of the history followed (rule 5). It is the new
    // floor, and nothing held from the generation before carries over: a
    // subscriber goes stale and takes a snapshot, a client reconciles.
    Newer = 2,
    // Another history, or no history where one was expected (rule 2).
    WrongHistory = 3,
    // A generation below the highest seen: the venue that was replaced
    // (rule 3).
    Stale = 4,
    // The generation followed, under another epoch: a second venue started
    // from a copy of the first one's files (rule 4). Nothing on the wire
    // says which of the two is the rightful one. Stay, and say so loudly.
    Twin = 5,
    // An unmanaged venue, and this consumer was not told to allow one
    // (rule 7).
    Unmanaged = 6,
};
inline constexpr std::size_t kVerdictCount = 7;

[[nodiscard]] constexpr bool accepted(Verdict verdict) noexcept {
    return verdict == Verdict::Same || verdict == Verdict::First || verdict == Verdict::Newer;
}

[[nodiscard]] constexpr std::string_view to_string(Verdict verdict) noexcept {
    switch (verdict) {
        case Verdict::Same:
            return "Same";
        case Verdict::First:
            return "First";
        case Verdict::Newer:
            return "Newer";
        case Verdict::WrongHistory:
            return "WrongHistory";
        case Verdict::Stale:
            return "Stale";
        case Verdict::Twin:
            return "Twin";
        case Verdict::Unmanaged:
            return "Unmanaged";
    }
    return "?";
}

// Which venue a consumer follows, and which start of it. This is all the
// state the rules need. A consumer that keeps anything across its own
// restart keeps this with it (rule 6).
struct Following {
    // The history expected, and the highest generation of it seen. All
    // zero: no history is expected. A history with generation 0 is one
    // that is configured and has not been seen yet.
    VenueId venue{};
    // The epoch of that generation: with `venue`, one start and no other.
    // Zero: not known.
    std::uint64_t epoch = 0;
    // Whether any start has been accepted. Until one has, a consumer with
    // no history configured takes the first venue it accepts as its own.
    bool started = false;
    // Rule 7. Tests, benchmarks and a closed lab set it.
    bool allow_unmanaged = false;

    // What to make of a venue that names itself `seen` under `seen_epoch`.
    // Changes nothing. An epoch of zero names no start and is never taken
    // for a twin. Epochs of an unmanaged venue are not compared at all:
    // nothing orders them, and no fencing is promised there.
    [[nodiscard]] constexpr Verdict judge(const VenueId& seen,
                                          std::uint64_t seen_epoch) const noexcept {
        if (!seen.managed()) {
            if (venue.managed()) {
                return Verdict::WrongHistory;
            }
            if (!allow_unmanaged) {
                return Verdict::Unmanaged;
            }
            return started ? Verdict::Same : Verdict::First;
        }
        if (!venue.managed()) {
            // With no history expected, the first venue accepted is the one
            // followed. If that was an unmanaged one, this is another venue.
            return started ? Verdict::WrongHistory : Verdict::First;
        }
        if (!seen.same_history(venue)) {
            return Verdict::WrongHistory;
        }
        if (seen.generation < venue.generation) {
            return Verdict::Stale;
        }
        if (seen.generation > venue.generation) {
            return started ? Verdict::Newer : Verdict::First;
        }
        if (epoch != 0 && seen_epoch != 0 && seen_epoch != epoch) {
            return Verdict::Twin;
        }
        return started ? Verdict::Same : Verdict::First;
    }

    // judge(), and follow the start if the answer is yes. A refusal
    // changes nothing.
    constexpr Verdict take(const VenueId& seen, std::uint64_t seen_epoch) noexcept {
        const Verdict verdict = judge(seen, seen_epoch);
        if (!accepted(verdict)) {
            return verdict;
        }
        if (verdict == Verdict::Same) {
            // The same start. Learn its epoch if it was not known.
            if (epoch == 0) {
                epoch = seen_epoch;
            }
        } else {
            venue = seen;
            epoch = seen_epoch;
        }
        started = true;
        return verdict;
    }

    friend constexpr bool operator==(const Following&, const Following&) noexcept = default;
};

}  // namespace planck::wire

#endif  // PLANCK_WIRE_FOLLOWING_HPP
