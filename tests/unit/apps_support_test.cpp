#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

#include "support.hpp"

namespace planck::apps {
namespace {

// Builds an argv the way main() receives it.
struct CommandLine {
    explicit CommandLine(std::vector<const char*> words) : argv(std::move(words)) {
        argv.insert(argv.begin(), "program");
    }
    [[nodiscard]] Args args() const { return Args(static_cast<int>(argv.size()), argv.data()); }
    std::vector<const char*> argv;
};

TEST(ParseNumber, AcceptsOnlyWholeNumbersInRange) {
    std::uint16_t small = 7;
    EXPECT_TRUE(parse_number<std::uint16_t>("0", small, 0, 100));
    EXPECT_EQ(small, 0);
    EXPECT_TRUE(parse_number<std::uint16_t>("100", small, 0, 100));
    EXPECT_EQ(small, 100);

    for (const std::string_view text : {"", " 5", "5 ", "5x", "x5", "101", "-1", "1.5", "0x10", "+5",
                                        "99999999999999999999"}) {
        small = 42;
        EXPECT_FALSE(parse_number<std::uint16_t>(text, small, 0, 100)) << "'" << text << "'";
        EXPECT_EQ(small, 42) << "output touched on failure for '" << text << "'";
    }

    std::int32_t price = 0;
    EXPECT_TRUE(parse_number<std::int32_t>("-250", price, INT32_MIN, INT32_MAX));
    EXPECT_EQ(price, -250);
    std::uint64_t big = 0;
    EXPECT_TRUE(parse_number<std::uint64_t>("18446744073709551615", big, 0, UINT64_MAX));
    EXPECT_EQ(big, UINT64_MAX);
    EXPECT_FALSE(parse_number<std::uint64_t>("18446744073709551616", big, 0, UINT64_MAX));
}

TEST(ParseEndpoint, NeedsAnAddressAndAPort) {
    net::Endpoint endpoint;
    ASSERT_TRUE(parse_endpoint("127.0.0.1:9000", endpoint));
    EXPECT_EQ(endpoint, (net::Endpoint{net::kLoopback, 9000}));
    ASSERT_TRUE(parse_endpoint("239.255.42.1:0", endpoint));
    EXPECT_EQ(endpoint, (net::Endpoint{net::ipv4(239, 255, 42, 1), 0}));

    for (const std::string_view text : {"", "127.0.0.1", "127.0.0.1:", ":9000", "9000",
                                        "127.0.0.1:65536", "127.0.0.1:-1", "localhost:9000",
                                        "127.0.0.1:9000:1", "127.0.0.1 :9000"}) {
        net::Endpoint untouched{1, 2};
        EXPECT_FALSE(parse_endpoint(text, untouched)) << "'" << text << "'";
        EXPECT_EQ(untouched, (net::Endpoint{1, 2}));
    }
}

TEST(SplitWords, SeparatesOnBlanks) {
    std::array<std::string_view, 4> words{};
    EXPECT_EQ(split_words("", words), 0U);
    EXPECT_EQ(split_words("   \t ", words), 0U);

    ASSERT_EQ(split_words("buy 1 10 1000", words), 4U);
    EXPECT_EQ(words[0], "buy");
    EXPECT_EQ(words[3], "1000");

    ASSERT_EQ(split_words("  cancel\t\tlast \r", words), 2U) << "tabs, runs of blanks, a DOS line end";
    EXPECT_EQ(words[0], "cancel");
    EXPECT_EQ(words[1], "last");

    EXPECT_EQ(split_words("a b c d e", words), 5U) << "one more than fits means too many";
}

TEST(ArgsTest, ReadsBothSpellingsAndKeepsDefaults) {
    const CommandLine line({"--shards", "4", "--listen=10.0.0.1:7000", "--quiet", "--name", "abc"});
    Args args = line.args();

    std::uint32_t shards = 1;
    std::uint32_t symbols = 8;
    net::Endpoint listen{};
    std::string_view name = "default";
    std::string_view absent = "default";
    EXPECT_TRUE(args.number<std::uint32_t>("--shards", shards, 1, 16));
    EXPECT_TRUE(args.number<std::uint32_t>("--symbols", symbols, 1, 100));
    EXPECT_TRUE(args.endpoint("--listen", listen));
    EXPECT_TRUE(args.text("--name", name));
    EXPECT_TRUE(args.text("--absent", absent));
    EXPECT_TRUE(args.flag("--quiet"));
    EXPECT_FALSE(args.flag("--verbose"));

    EXPECT_EQ(shards, 4U);
    EXPECT_EQ(symbols, 8U) << "an absent option keeps its default";
    EXPECT_EQ(listen, (net::Endpoint{net::ipv4(10, 0, 0, 1), 7000}));
    EXPECT_EQ(name, "abc");
    EXPECT_EQ(absent, "default");
    EXPECT_TRUE(args.finish());
}

TEST(ArgsTest, ReportsWhatItCannotUse) {
    {
        const CommandLine line({"--shards", "lots"});
        Args args = line.args();
        std::uint32_t shards = 1;
        EXPECT_FALSE(args.number<std::uint32_t>("--shards", shards, 1, 16));
        EXPECT_EQ(shards, 1U);
    }
    {
        const CommandLine line({"--shards", "17"});
        Args args = line.args();
        std::uint32_t shards = 1;
        EXPECT_FALSE(args.number<std::uint32_t>("--shards", shards, 1, 16)) << "out of range";
    }
    {
        const CommandLine line({"--listen", "nowhere"});
        Args args = line.args();
        net::Endpoint listen{};
        EXPECT_FALSE(args.endpoint("--listen", listen));
    }
    {
        const CommandLine line({"--shards"});
        Args args = line.args();
        std::uint32_t shards = 1;
        EXPECT_FALSE(args.number<std::uint32_t>("--shards", shards, 1, 16)) << "no value given";
        EXPECT_FALSE(args.finish());
    }
    {
        const CommandLine line({"--shardz", "4"});
        Args args = line.args();
        std::uint32_t shards = 1;
        EXPECT_TRUE(args.number<std::uint32_t>("--shards", shards, 1, 16));
        EXPECT_FALSE(args.finish()) << "a misspelt option must not pass silently";
    }
    {
        const CommandLine line({"--shards-extra=4"});
        Args args = line.args();
        std::uint32_t shards = 1;
        EXPECT_TRUE(args.number<std::uint32_t>("--shards", shards, 1, 16));
        EXPECT_EQ(shards, 1U) << "a longer option name must not match a shorter one";
        EXPECT_FALSE(args.finish());
    }
}

TEST(ArgsTest, RefusesMoreArgumentsThanItCanHold) {
    std::vector<const char*> many(Args::kMaxArgs + 1, "--flag");
    const CommandLine line(many);
    Args args = line.args();
    EXPECT_FALSE(args.finish());
}

TEST(FormatTime, ShowsTimeOfDayWithNanoseconds) {
    EXPECT_STREQ(format_time(0).c_str(), "00:00:00.000000000");
    // 1 day + 13:05:09 + 7 ns.
    const std::uint64_t seconds = 86'400 + (13 * 3600) + (5 * 60) + 9;
    EXPECT_STREQ(format_time((seconds * 1'000'000'000ULL) + 7).c_str(), "13:05:09.000000007");
    EXPECT_STREQ(format_time((86'399ULL * 1'000'000'000ULL) + 999'999'999).c_str(),
                 "23:59:59.999999999");
}

TEST(FormatEndpoint, IsDottedQuadAndPort) {
    EXPECT_STREQ(format_endpoint({net::kLoopback, 9000}).c_str(), "127.0.0.1:9000");
    EXPECT_STREQ(format_endpoint({net::ipv4(239, 255, 42, 1), 30001}).c_str(), "239.255.42.1:30001");
    // The longest possible result must fit.
    EXPECT_STREQ(format_endpoint({0xFFFFFFFFU, 65535}).c_str(), "255.255.255.255:65535");
}

// ---- which venue a program listens to ----

TEST(ParseHistory, TakesThe32DigitsPlanckdPrintsAndNothingElse) {
    wire::VenueId venue{.history_high = 0, .history_low = 0, .generation = 7};
    ASSERT_TRUE(parse_history("0123456789abcdefFEDCBA9876543210", venue));
    EXPECT_EQ(venue.history_high, 0x0123'4567'89AB'CDEFU);
    EXPECT_EQ(venue.history_low, 0xFEDC'BA98'7654'3210U);
    EXPECT_EQ(venue.generation, 7U) << "the generation is not part of a history";

    const wire::VenueId before = venue;
    EXPECT_FALSE(parse_history("", venue));
    EXPECT_FALSE(parse_history("0123456789abcdefFEDCBA987654321", venue)) << "31 digits";
    EXPECT_FALSE(parse_history("0123456789abcdefFEDCBA98765432100", venue)) << "33 digits";
    EXPECT_FALSE(parse_history("0123456789abcdefFEDCBA987654321g", venue));
    EXPECT_FALSE(parse_history("0123456789abcdef-EDCBA9876543210", venue)) << "a sign is no digit";
    EXPECT_FALSE(parse_history("+123456789abcdefFEDCBA9876543210", venue));
    EXPECT_FALSE(parse_history("0x23456789abcdefFEDCBA9876543210", venue));
    EXPECT_FALSE(parse_history("00000000000000000000000000000000", venue))
        << "all zero is a venue with no history";
    EXPECT_EQ(venue, before) << "written only on success";

    ASSERT_TRUE(parse_history("00000000000000000000000000000001", venue));
    EXPECT_EQ(venue.history_high, 0U);
    EXPECT_EQ(venue.history_low, 1U);
}

TEST(FormatVenue, IsWhatPlanckdPrintsAndReadsBackAsItWasWritten) {
    const wire::VenueId venue{.history_high = 0x0123'4567'89AB'CDEF,
                              .history_low = 0x0000'0000'0000'00A1,
                              .generation = 12};
    EXPECT_STREQ(format_venue(venue, 99).c_str(),
                 "history=0123456789abcdef00000000000000a1 generation=12 epoch=99");
    EXPECT_STREQ(format_venue(wire::VenueId{}, 99).c_str(), "no identity");
    // The longest possible result must fit.
    const wire::VenueId longest{.history_high = ~std::uint64_t{0},
                                .history_low = ~std::uint64_t{0},
                                .generation = ~std::uint64_t{0}};
    EXPECT_STREQ(format_venue(longest, ~std::uint64_t{0}).c_str(),
                 "history=ffffffffffffffffffffffffffffffff generation=18446744073709551615 "
                 "epoch=18446744073709551615");

    // Kept in a variable: the text lives inside what format_venue returns.
    wire::VenueId back;
    const VenueText text = format_venue(venue, 99);
    ASSERT_TRUE(parse_history(std::string_view{text.c_str()}.substr(8, 32), back));
    EXPECT_TRUE(back.same_history(venue));
}

TEST(WhyRefused, HasWordsForEveryNoAndNoneForAYes) {
    using wire::Verdict;
    for (const Verdict yes : {Verdict::Same, Verdict::First, Verdict::Newer}) {
        EXPECT_TRUE(why_refused(yes).empty());
    }
    std::vector<std::string_view> said;
    for (const Verdict no :
         {Verdict::WrongHistory, Verdict::Stale, Verdict::Twin, Verdict::Unmanaged}) {
        const std::string_view why = why_refused(no);
        EXPECT_FALSE(why.empty());
        for (const std::string_view other : said) {
            EXPECT_NE(why, other) << "two refusals read the same";
        }
        said.push_back(why);
    }
    EXPECT_NE(why_refused(Verdict::Unmanaged).find("--allow-unmanaged"), std::string_view::npos)
        << "the one refusal an option cures should name the option";
}

TEST(VenueOptions, BecomeWhatAFollowingStartsFrom) {
    {
        const CommandLine line({});
        Args args = line.args();
        wire::Following follows{.epoch = 5, .started = true, .allow_unmanaged = true};
        ASSERT_TRUE(venue_options(args, follows));
        EXPECT_EQ(follows, wire::Following{}) << "with no options: any history, none unmanaged";
        EXPECT_TRUE(args.finish());
    }
    {
        const CommandLine line({"--history", "0123456789abcdef00000000000000a1"});
        Args args = line.args();
        wire::Following follows;
        ASSERT_TRUE(venue_options(args, follows));
        EXPECT_EQ(follows.venue.history_high, 0x0123'4567'89AB'CDEFU);
        EXPECT_EQ(follows.venue.history_low, 0xA1U);
        EXPECT_EQ(follows.venue.generation, 0U) << "a history that has not been seen yet";
        EXPECT_FALSE(follows.started);
        EXPECT_FALSE(follows.allow_unmanaged);
        EXPECT_TRUE(args.finish());
    }
    {
        const CommandLine line(
            {"--generation=4", "--history=0123456789abcdef00000000000000a1"});
        Args args = line.args();
        wire::Following follows;
        ASSERT_TRUE(venue_options(args, follows));
        EXPECT_EQ(follows.venue.generation, 4U);
        EXPECT_EQ(follows.epoch, 0U) << "the epoch is each program's own option";
        EXPECT_TRUE(args.finish());
    }
    {
        const CommandLine line({"--allow-unmanaged"});
        Args args = line.args();
        wire::Following follows;
        ASSERT_TRUE(venue_options(args, follows));
        EXPECT_TRUE(follows.allow_unmanaged);
        EXPECT_FALSE(follows.venue.managed());
        EXPECT_TRUE(args.finish());
    }
}

TEST(VenueOptions, RefuseWhatCannotBeMeant) {
    const char* const history = "0123456789abcdef00000000000000a1";
    const std::vector<std::vector<const char*>> bad = {
        {"--generation", "4"},
        {"--history", "0123"},
        {"--history", "00000000000000000000000000000000"},
        {"--history", history, "--generation", "0"},
        {"--history", history, "--generation", "many"},
        {"--history", history, "--allow-unmanaged"},
        {"--history"},
    };
    for (const std::vector<const char*>& words : bad) {
        const CommandLine line(words);
        Args args = line.args();
        const wire::Following before{.epoch = 77};
        wire::Following follows = before;
        EXPECT_FALSE(venue_options(args, follows)) << words.front() << " " << words.size();
        EXPECT_EQ(follows, before) << "written only on success";
    }
}

TEST(Stuck, NothingWaitingIsNotStuck) {
    bool warned = false;
    EXPECT_EQ(stuck(0, 5'000, 1'000, warned), Stuck::No);
    EXPECT_FALSE(warned);
}

TEST(Stuck, WarnsOnceAtHalfTheLimitAndStopsAtTheLimit) {
    bool warned = false;
    EXPECT_EQ(stuck(100, 100 + 499, 1'000, warned), Stuck::No);
    EXPECT_EQ(stuck(100, 100 + 500, 1'000, warned), Stuck::Warn);
    EXPECT_TRUE(warned);
    EXPECT_EQ(stuck(100, 100 + 600, 1'000, warned), Stuck::No) << "it was warned of already";
    EXPECT_EQ(stuck(100, 100 + 999, 1'000, warned), Stuck::No);
    EXPECT_EQ(stuck(100, 100 + 1'000, 1'000, warned), Stuck::Stop);
    EXPECT_EQ(stuck(100, 100 + 9'000, 1'000, warned), Stuck::Stop) << "and goes on saying so";
}

TEST(Stuck, AWaitThatEndsIsForgottenAndTheNextIsWarnedOfAfresh) {
    bool warned = false;
    EXPECT_EQ(stuck(100, 700, 1'000, warned), Stuck::Warn);
    EXPECT_EQ(stuck(0, 800, 1'000, warned), Stuck::No);
    EXPECT_FALSE(warned);
    EXPECT_EQ(stuck(900, 1'500, 1'000, warned), Stuck::Warn);
}

TEST(Stuck, WithNoLimitNothingIsEverStuck) {
    bool warned = false;
    EXPECT_EQ(stuck(100, 1'000'000'000'000, 0, warned), Stuck::No);
    EXPECT_FALSE(warned);
}

TEST(Stuck, AClockThatSaysTheWaitHasNotBegunIsNotBelieved) {
    bool warned = false;
    EXPECT_EQ(stuck(5'000, 4'000, 1'000, warned), Stuck::No);
}

}  // namespace
}  // namespace planck::apps
