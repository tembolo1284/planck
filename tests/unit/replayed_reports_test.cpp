#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>

#include "planck/engine/replayed_reports.hpp"
#include "planck/wire/order_entry.hpp"

namespace planck::engine {
namespace {

using core::SessionId;
using core::Status;

// A report that can be told from every other: an OrderAccepted with this
// client order id.
Report told(std::uint16_t session, std::uint64_t mark) {
    wire::OrderAccepted message{};
    message.client_order_id = mark;
    Report report;
    report.session = SessionId{session};
    report.length = sizeof(message);
    std::memcpy(report.bytes.data(), &message, sizeof(message));
    return report;
}

std::uint64_t mark_of(const ReplayedReports::Entry& entry) {
    wire::OrderAccepted message{};
    EXPECT_EQ(entry.length, sizeof(message));
    std::memcpy(&message, entry.bytes.data(), sizeof(message));
    return message.client_order_id;
}

TEST(ReplayedReportsTest, RejectsBadSizes) {
    ReplayedReports reports;
    EXPECT_FALSE(reports.initialised());
    EXPECT_EQ(reports.init(0, 4), Status::InvalidArgument);
    EXPECT_EQ(reports.init(3, 4), Status::InvalidArgument) << "not a power of two";
    EXPECT_EQ(reports.init(4, 0), Status::InvalidArgument);
    EXPECT_EQ(reports.init(4, 0xFFFF), Status::InvalidArgument);
    EXPECT_EQ(reports.init(4, 2), Status::Ok);
    EXPECT_TRUE(reports.initialised());
    EXPECT_EQ(reports.init(4, 2), Status::Duplicate);
}

TEST(ReplayedReportsTest, WithNothingSetUpNothingIsKept) {
    const ReplayedReports reports;
    EXPECT_EQ(reports.kept(SessionId{1}), 0U);
    EXPECT_EQ(reports.seen(), 0U);
}

TEST(ReplayedReportsTest, KeepsEachSessionsReportsInTheOrderTheyCame) {
    ReplayedReports reports;
    ASSERT_EQ(reports.init(8, 4), Status::Ok);
    reports.add(told(7, 100), 1000);
    reports.add(told(9, 200), 1001);
    reports.add(told(7, 101), 1002);
    reports.add(told(7, 102), 1002);

    ASSERT_EQ(reports.kept(SessionId{7}), 3U);
    ASSERT_EQ(reports.kept(SessionId{9}), 1U);
    EXPECT_EQ(reports.kept(SessionId{8}), 0U);
    EXPECT_EQ(mark_of(reports.at(SessionId{7}, 0)), 100U);
    EXPECT_EQ(mark_of(reports.at(SessionId{7}, 1)), 101U);
    EXPECT_EQ(mark_of(reports.at(SessionId{7}, 2)), 102U);
    EXPECT_EQ(reports.at(SessionId{7}, 0).timestamp_ns, 1000U);
    EXPECT_EQ(reports.at(SessionId{7}, 2).timestamp_ns, 1002U);
    EXPECT_EQ(mark_of(reports.at(SessionId{9}, 0)), 200U);
    EXPECT_EQ(reports.seen(), 4U);
    EXPECT_EQ(reports.dropped(), 0U);
}

TEST(ReplayedReportsTest, OnlyTheLatestOfASessionAreKept) {
    ReplayedReports reports;
    ASSERT_EQ(reports.init(4, 2), Status::Ok);
    for (std::uint64_t i = 1; i <= 11; ++i) {
        reports.add(told(3, i), 5000 + i);
    }
    reports.add(told(4, 77), 6000);
    ASSERT_EQ(reports.kept(SessionId{3}), 4U);
    for (std::uint32_t i = 0; i < 4; ++i) {
        EXPECT_EQ(mark_of(reports.at(SessionId{3}, i)), 8U + i) << "oldest first";
        EXPECT_EQ(reports.at(SessionId{3}, i).timestamp_ns, 5008U + i);
    }
    EXPECT_EQ(mark_of(reports.at(SessionId{4}, 0)), 77U) << "one session's flood is not another's loss";
}

TEST(ReplayedReportsTest, SessionsPastTheRoomThereIsAreCountedAndLeftOut) {
    ReplayedReports reports;
    ASSERT_EQ(reports.init(4, 2), Status::Ok);
    reports.add(told(1, 1), 10);
    reports.add(told(2, 2), 11);
    reports.add(told(3, 3), 12);
    reports.add(told(3, 4), 13);
    reports.add(told(1, 5), 14);
    EXPECT_EQ(reports.kept(SessionId{1}), 2U);
    EXPECT_EQ(reports.kept(SessionId{2}), 1U);
    EXPECT_EQ(reports.kept(SessionId{3}), 0U);
    EXPECT_EQ(reports.seen(), 5U);
    EXPECT_EQ(reports.dropped(), 2U);
}

TEST(ReplayedReportsTest, CanBeFilledThroughTheShardsSinkAndLetGo) {
    ReplayedReports reports;
    ASSERT_EQ(reports.init(4, 2), Status::Ok);
    ReplayedReports::take(&reports, told(0xFFFF, 9), 42);
    ASSERT_EQ(reports.kept(SessionId{0xFFFF}), 1U) << "the highest session id there is";
    EXPECT_EQ(mark_of(reports.at(SessionId{0xFFFF}, 0)), 9U);

    reports.release();
    EXPECT_FALSE(reports.initialised());
    EXPECT_EQ(reports.kept(SessionId{0xFFFF}), 0U);
    EXPECT_EQ(reports.init(8, 8), Status::Ok) << "and can be set up again";
    EXPECT_EQ(reports.kept(SessionId{0xFFFF}), 0U);
}

}  // namespace
}  // namespace planck::engine
