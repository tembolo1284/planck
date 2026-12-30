#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "planck/wire/following.hpp"

// The consumers' rules as cases, in a file that rust/planck-wire reads as
// well: tests/fixtures/wire/following_cases.txt. A case is what a consumer
// follows, the venue that speaks, and the verdict with what the consumer
// follows afterwards. Both codecs must agree with every line, so a consumer
// written in either language refuses the same venues.

#ifndef PLANCK_WIRE_FIXTURE_DIR
#error "PLANCK_WIRE_FIXTURE_DIR must name the directory that holds the wire fixtures"
#endif

namespace planck::wire {
namespace {

struct Case {
    int line = 0;
    Following before{};
    VenueId seen{};
    std::uint64_t seen_epoch = 0;
    std::string verdict;
    Following after{};
};

// The file sits one directory above the versioned fixtures: the rules are
// not part of any one wire version's bytes.
std::string cases_path() {
    return std::string{PLANCK_WIRE_FIXTURE_DIR} + "/../following_cases.txt";
}

std::vector<Case> read_cases() {
    std::vector<Case> cases;
    std::ifstream file(cases_path());
    EXPECT_TRUE(file.is_open()) << "cannot open " << cases_path();
    std::string text;
    int number = 0;
    while (std::getline(file, text)) {
        ++number;
        if (text.empty() || text[0] == '#') {
            continue;
        }
        std::istringstream in(text);
        Case c;
        c.line = number;
        char bar1 = 0;
        char bar2 = 0;
        int started = 0;
        int allow = 0;
        int started_after = 0;
        in >> started >> c.before.venue.history_high >> c.before.venue.history_low >>
            c.before.venue.generation >> c.before.epoch >> allow >> bar1 >>
            c.seen.history_high >> c.seen.history_low >> c.seen.generation >> c.seen_epoch >>
            bar2 >> c.verdict >> started_after >> c.after.venue.history_high >>
            c.after.venue.history_low >> c.after.venue.generation >> c.after.epoch;
        std::string extra;
        const bool whole = !in.fail() && bar1 == '|' && bar2 == '|' && !(in >> extra);
        EXPECT_TRUE(whole) << "line " << number << " is not a case: " << text;
        if (!whole) {
            continue;
        }
        c.before.started = started != 0;
        c.before.allow_unmanaged = allow != 0;
        c.after.started = started_after != 0;
        c.after.allow_unmanaged = c.before.allow_unmanaged;
        cases.push_back(c);
    }
    return cases;
}

TEST(Following, AgreesWithEveryCaseInTheSharedFile) {
    const std::vector<Case> cases = read_cases();
    ASSERT_GE(cases.size(), 30U) << "the file is missing or cut short";
    std::array<int, kVerdictCount> seen{};
    for (const Case& c : cases) {
        const Verdict verdict = c.before.judge(c.seen, c.seen_epoch);
        EXPECT_EQ(to_string(verdict), c.verdict) << "line " << c.line;
        ++seen[static_cast<std::size_t>(verdict)];

        Following follows = c.before;
        EXPECT_EQ(follows.take(c.seen, c.seen_epoch), verdict) << "line " << c.line;
        EXPECT_EQ(follows, c.after) << "line " << c.line << ": what is followed afterwards";
        if (!accepted(verdict)) {
            EXPECT_EQ(follows, c.before) << "line " << c.line << ": a refusal changed something";
        }
    }
    for (std::size_t v = 0; v < kVerdictCount; ++v) {
        EXPECT_GT(seen[v], 0) << "no case for " << to_string(static_cast<Verdict>(v));
    }
}

TEST(Following, JudgingChangesNothingAndTakingARefusalChangesNothing) {
    const VenueId venue{.history_high = 7, .history_low = 9, .generation = 3};
    Following follows{.venue = venue, .epoch = 100, .started = true, .allow_unmanaged = false};
    const Following before = follows;

    EXPECT_EQ(follows.judge({.history_high = 7, .history_low = 9, .generation = 4}, 200),
              Verdict::Newer);
    EXPECT_EQ(follows, before) << "judge() is a question";

    EXPECT_EQ(follows.take({.history_high = 7, .history_low = 9, .generation = 2}, 50),
              Verdict::Stale);
    EXPECT_EQ(follows.take({.history_high = 7, .history_low = 9, .generation = 3}, 101),
              Verdict::Twin);
    EXPECT_EQ(follows.take({.history_high = 8, .history_low = 9, .generation = 9}, 100),
              Verdict::WrongHistory);
    EXPECT_EQ(follows.take(VenueId{}, 100), Verdict::WrongHistory);
    EXPECT_EQ(follows, before);
}

// A consumer through a venue's life: first contact, a restart, the old
// venue coming back, and a copy of the new one.
TEST(Following, AConsumerThroughARestartAnOldVenueAndATwin) {
    Following follows;
    const VenueId first{.history_high = 1, .history_low = 2, .generation = 1};
    const VenueId second{.history_high = 1, .history_low = 2, .generation = 2};

    EXPECT_EQ(follows.take(first, 11), Verdict::First);
    EXPECT_EQ(follows.take(first, 11), Verdict::Same);
    EXPECT_EQ(follows.take(second, 22), Verdict::Newer);
    EXPECT_EQ(follows.venue, second);
    EXPECT_EQ(follows.epoch, 22U);

    // The venue that was replaced is still running somewhere.
    EXPECT_EQ(follows.take(first, 11), Verdict::Stale);
    // Somebody started a copy of the new one.
    EXPECT_EQ(follows.take(second, 33), Verdict::Twin);
    // The one it follows is still the one it follows.
    EXPECT_EQ(follows.take(second, 22), Verdict::Same);
    EXPECT_EQ(follows.epoch, 22U);
}

TEST(Following, VerdictsHaveNamesAndThreeOfThemAreYes) {
    EXPECT_EQ(to_string(Verdict::Same), "Same");
    EXPECT_EQ(to_string(Verdict::First), "First");
    EXPECT_EQ(to_string(Verdict::Newer), "Newer");
    EXPECT_EQ(to_string(Verdict::WrongHistory), "WrongHistory");
    EXPECT_EQ(to_string(Verdict::Stale), "Stale");
    EXPECT_EQ(to_string(Verdict::Twin), "Twin");
    EXPECT_EQ(to_string(Verdict::Unmanaged), "Unmanaged");
    int yes = 0;
    for (std::size_t v = 0; v < kVerdictCount; ++v) {
        yes += accepted(static_cast<Verdict>(v)) ? 1 : 0;
    }
    EXPECT_EQ(yes, 3);
}

// The rule is usable where there is no run time to speak of.
static_assert(Following{}.judge(VenueId{.history_high = 1, .history_low = 0, .generation = 1},
                                5) == Verdict::First);
static_assert(Following{}.judge(VenueId{}, 5) == Verdict::Unmanaged);

}  // namespace
}  // namespace planck::wire
