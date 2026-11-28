#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <random>
#include <span>
#include <vector>

#include "planck/recovery/book_image.hpp"
#include "planck/wire/codec.hpp"

namespace planck::recovery {
namespace {

using core::Status;

template <wire::Message T>
std::span<const std::byte> bytes_of(const T& message) {
    return {reinterpret_cast<const std::byte*>(&message), sizeof(message)};
}

wire::MdAddOrder add(std::uint64_t id, std::int32_t price, std::uint32_t qty,
                     std::uint16_t symbol = 3, std::uint8_t side = 0) {
    wire::MdAddOrder message{};
    message.symbol_id = symbol;
    message.side = side;
    message.order_id = id;
    message.price = price;
    message.qty = qty;
    message.timestamp = 1000 + id;
    return message;
}

wire::MdExecuted fill(std::uint64_t id, std::uint32_t qty, std::uint16_t symbol = 3) {
    wire::MdExecuted message{};
    message.symbol_id = symbol;
    message.order_id = id;
    message.match_id = 77;
    message.qty = qty;
    message.price = 1000;
    return message;
}

wire::MdDeleted gone(std::uint64_t id, std::uint16_t symbol = 3) {
    wire::MdDeleted message{};
    message.symbol_id = symbol;
    message.order_id = id;
    return message;
}

// A snapshot, read back the way a subscriber reads it.
struct Read {
    wire::SnapshotBegin begin{};
    std::vector<wire::MdAddOrder> orders;
    wire::SnapshotEnd end{};
    bool whole = false;
};

Read read(std::span<const std::byte> bytes) {
    Read out;
    if (bytes.size() < sizeof(out.begin) + sizeof(out.end)) {
        return out;
    }
    if (!ok(wire::decode(bytes, out.begin))) {
        return out;
    }
    bytes = bytes.subspan(sizeof(out.begin));
    for (std::uint32_t i = 0; i < out.begin.orders; ++i) {
        wire::MdAddOrder order;
        if (!ok(wire::decode(bytes, order))) {
            return out;
        }
        out.orders.push_back(order);
        bytes = bytes.subspan(sizeof(order));
    }
    out.whole = ok(wire::decode(bytes, out.end)) && bytes.size() == sizeof(out.end);
    return out;
}

class BookImageTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_EQ(image_.init(8), Status::Ok); }

    template <wire::Message T>
    Status apply(const T& message) {
        return image_.apply(image_.last_sequence() + 1, bytes_of(message));
    }

    Read snapshot(std::uint16_t stream = 2) {
        std::vector<std::byte> out(BookImage::snapshot_bytes(image_.orders()));
        EXPECT_EQ(image_.snapshot(stream, out), out.size());
        return read(out);
    }

    std::vector<std::uint64_t> ids() {
        std::vector<std::uint64_t> out;
        for (const wire::MdAddOrder& order : snapshot().orders) {
            out.push_back(order.order_id);
        }
        return out;
    }

    BookImage image_;
};

TEST(BookImageInit, RefusesSizesItCannotHold) {
    BookImage none;
    EXPECT_EQ(none.init(0), Status::InvalidArgument);
    EXPECT_FALSE(none.initialised());
    BookImage huge;
    EXPECT_EQ(huge.init((std::uint32_t{1} << 30) + 1), Status::InvalidArgument);
}

TEST_F(BookImageTest, AnEmptyStreamHasAnEmptySnapshot) {
    EXPECT_TRUE(image_.consistent());
    EXPECT_EQ(image_.last_sequence(), 0U);
    const Read got = snapshot(5);
    ASSERT_TRUE(got.whole);
    EXPECT_EQ(got.begin.stream_id, 5);
    EXPECT_EQ(got.begin.last_sequence, 0U);
    EXPECT_EQ(got.begin.orders, 0U);
    EXPECT_EQ(got.end.stream_id, 5);
    EXPECT_EQ(got.end.last_sequence, 0U);
    EXPECT_EQ(BookImage::snapshot_bytes(0), 40U);
    EXPECT_EQ(BookImage::snapshot_bytes(3), 40U + 3 * 32U);
}

TEST_F(BookImageTest, ASnapshotListsRestingOrdersOldestFirstWithWhatIsOpen) {
    ASSERT_EQ(apply(add(10, 1001, 5, 3, 1)), Status::Ok);
    ASSERT_EQ(apply(add(11, 1000, 7, 4, 0)), Status::Ok);
    ASSERT_EQ(apply(add(12, 1001, 9, 3, 1)), Status::Ok);
    // A fill takes quantity and leaves an order where it was.
    ASSERT_EQ(apply(fill(10, 2)), Status::Ok);
    EXPECT_EQ(image_.last_sequence(), 4U);

    const Read got = snapshot();
    ASSERT_TRUE(got.whole);
    EXPECT_EQ(got.begin.last_sequence, 4U);
    EXPECT_EQ(got.end.last_sequence, 4U);
    ASSERT_EQ(got.orders.size(), 3U);
    EXPECT_EQ(got.orders[0].order_id, 10U);
    EXPECT_EQ(got.orders[0].qty, 3U) << "what is still open, not what was entered";
    EXPECT_EQ(got.orders[0].price, 1001);
    EXPECT_EQ(got.orders[0].side, 1);
    EXPECT_EQ(got.orders[0].symbol_id, 3);
    EXPECT_EQ(got.orders[0].timestamp, 1010U) << "when it first rested";
    EXPECT_EQ(got.orders[1].order_id, 11U);
    EXPECT_EQ(got.orders[1].symbol_id, 4);
    EXPECT_EQ(got.orders[2].order_id, 12U);
}

TEST_F(BookImageTest, AnOrderFilledOrDeletedIsGone) {
    ASSERT_EQ(apply(add(10, 1000, 5)), Status::Ok);
    ASSERT_EQ(apply(add(11, 1000, 5)), Status::Ok);
    ASSERT_EQ(apply(add(12, 1000, 5)), Status::Ok);
    ASSERT_EQ(apply(fill(11, 5)), Status::Ok);  // in full: no MdDeleted follows
    EXPECT_EQ(ids(), (std::vector<std::uint64_t>{10, 12}));
    ASSERT_EQ(apply(gone(10)), Status::Ok);
    EXPECT_EQ(ids(), (std::vector<std::uint64_t>{12}));
    ASSERT_EQ(apply(gone(12)), Status::Ok);
    EXPECT_EQ(image_.orders(), 0U);
    // The id of an order that has gone can rest again.
    ASSERT_EQ(apply(add(11, 1000, 1)), Status::Ok);
    EXPECT_EQ(ids(), (std::vector<std::uint64_t>{11}));
    EXPECT_EQ(image_.last_sequence(), 7U);
}

TEST_F(BookImageTest, AMessageOutOfTurnBreaksTheImage) {
    ASSERT_EQ(apply(add(10, 1000, 5)), Status::Ok);
    const wire::MdAddOrder next = add(11, 1000, 5);
    EXPECT_EQ(image_.apply(3, bytes_of(next)), Status::Protocol) << "message 2 was never seen";
    EXPECT_FALSE(image_.consistent());
    // It does not mend itself, even with the message it was waiting for.
    EXPECT_EQ(image_.apply(2, bytes_of(next)), Status::Protocol);
    std::vector<std::byte> out(BookImage::snapshot_bytes(8));
    EXPECT_EQ(image_.snapshot(2, out), 0U) << "a snapshot of books nobody can vouch for";

    image_.reset(40);
    EXPECT_TRUE(image_.consistent());
    EXPECT_EQ(image_.orders(), 0U);
    EXPECT_EQ(image_.apply(41, bytes_of(next)), Status::Ok);
    EXPECT_EQ(image_.apply(41, bytes_of(next)), Status::Protocol) << "the same message twice";
}

TEST_F(BookImageTest, AMessageThatDoesNotFitTheBooksBreaksTheImage) {
    const auto broken_by = [this](const auto& message, Status expected = Status::Protocol) {
        image_.reset(0);
        EXPECT_EQ(apply(add(10, 1000, 5)), Status::Ok);
        EXPECT_EQ(apply(message), expected);
        return !image_.consistent();
    };
    EXPECT_TRUE(broken_by(add(10, 1001, 1))) << "an order added twice";
    EXPECT_TRUE(broken_by(add(11, 1000, 0))) << "an order of nothing";
    EXPECT_TRUE(broken_by(add(11, 1000, 1, 3, 2))) << "a side that is neither";
    EXPECT_TRUE(broken_by(fill(99, 1))) << "a fill of an order that is not there";
    EXPECT_TRUE(broken_by(fill(10, 6))) << "a fill for more than is open";
    EXPECT_TRUE(broken_by(fill(10, 0))) << "a fill of nothing";
    EXPECT_TRUE(broken_by(fill(10, 1, 4))) << "a fill in another symbol";
    EXPECT_TRUE(broken_by(gone(99))) << "a delete of an order that is not there";
    EXPECT_TRUE(broken_by(gone(10, 4))) << "a delete in another symbol";
    EXPECT_TRUE(broken_by(wire::Heartbeat{})) << "not market data";
    EXPECT_TRUE(broken_by(wire::SnapshotBegin{})) << "not market data";

    // Half a message.
    image_.reset(0);
    const wire::MdAddOrder order = add(10, 1000, 5);
    EXPECT_EQ(image_.apply(1, bytes_of(order).first(20)), Status::Protocol);
    EXPECT_FALSE(image_.consistent());
    image_.reset(0);
    EXPECT_EQ(image_.apply(1, bytes_of(order).first(2)), Status::Protocol);
}

TEST_F(BookImageTest, MoreOrdersThanThereIsRoomForBreaksTheImage) {
    for (std::uint64_t id = 1; id <= 8; ++id) {
        ASSERT_EQ(apply(add(id, 1000, 1)), Status::Ok);
    }
    EXPECT_EQ(image_.orders(), image_.capacity());
    EXPECT_EQ(apply(add(9, 1000, 1)), Status::Capacity);
    EXPECT_FALSE(image_.consistent());
}

TEST_F(BookImageTest, ASnapshotNeedsRoomForAllOfItOrWritesNothing) {
    ASSERT_EQ(apply(add(10, 1000, 5)), Status::Ok);
    std::vector<std::byte> small(BookImage::snapshot_bytes(1) - 1, std::byte{0x55});
    EXPECT_EQ(image_.snapshot(2, small), 0U);
    for (const std::byte byte : small) {
        ASSERT_EQ(byte, std::byte{0x55}) << "written to although it could not hold it";
    }
}

TEST_F(BookImageTest, ASubscriberRebuildsFromASnapshotAndCarriesOn) {
    ASSERT_EQ(apply(add(10, 1001, 5, 3, 1)), Status::Ok);
    ASSERT_EQ(apply(add(11, 1000, 7)), Status::Ok);
    ASSERT_EQ(apply(fill(10, 2)), Status::Ok);
    const Read got = snapshot();
    ASSERT_TRUE(got.whole);

    BookImage mine;
    ASSERT_EQ(mine.init(8), Status::Ok);
    mine.reset(got.begin.last_sequence);
    for (const wire::MdAddOrder& order : got.orders) {
        ASSERT_EQ(mine.restore(order), Status::Ok);
    }
    EXPECT_EQ(mine.last_sequence(), 3U);
    EXPECT_EQ(mine.restore(got.orders[0]), Status::Protocol) << "the same order twice";
    EXPECT_FALSE(mine.consistent());

    // Again, and this time on with the feed from the next message.
    mine.reset(got.begin.last_sequence);
    for (const wire::MdAddOrder& order : got.orders) {
        ASSERT_EQ(mine.restore(order), Status::Ok);
    }
    const wire::MdExecuted next = fill(10, 3);
    ASSERT_EQ(apply(next), Status::Ok);
    ASSERT_EQ(mine.apply(4, bytes_of(next)), Status::Ok);
    std::vector<std::byte> theirs(BookImage::snapshot_bytes(image_.orders()));
    std::vector<std::byte> ours(BookImage::snapshot_bytes(mine.orders()));
    ASSERT_EQ(image_.snapshot(2, theirs), theirs.size());
    ASSERT_EQ(mine.snapshot(2, ours), ours.size());
    EXPECT_EQ(theirs, ours);
}

// Orders come and go at random, in an image small enough that ids collide
// in its index all the time. A plain list is the model: the snapshot must
// name the same orders in the same order after every step.
TEST(BookImageChurn, KeepsArrivalOrderThroughAnyComingAndGoing) {
    for (const std::uint32_t capacity : {1U, 2U, 5U, 64U}) {
        BookImage image;
        ASSERT_EQ(image.init(capacity), Status::Ok);
        std::list<std::uint64_t> model;
        std::mt19937_64 rng(capacity);
        std::uint64_t sequence = 0;
        for (int step = 0; step < 4000; ++step) {
            const bool room = model.size() < capacity;
            if (room && (model.empty() || rng() % 3 != 0)) {
                // Ids from a small range, so the same ones come round again.
                std::uint64_t id = (rng() % (4ULL * capacity)) * 0x1'0000'0000ULL + 7;
                while (std::find(model.begin(), model.end(), id) != model.end()) {
                    id += 0x1'0000'0000ULL;
                }
                ASSERT_EQ(image.apply(++sequence, bytes_of(add(id, 1000, 3))), Status::Ok);
                model.push_back(id);
            } else {
                auto victim = model.begin();
                std::advance(victim, static_cast<long>(rng() % model.size()));
                if (rng() % 2 == 0) {
                    ASSERT_EQ(image.apply(++sequence, bytes_of(gone(*victim))), Status::Ok);
                } else {
                    ASSERT_EQ(image.apply(++sequence, bytes_of(fill(*victim, 3))), Status::Ok);
                }
                model.erase(victim);
            }
            std::vector<std::byte> out(BookImage::snapshot_bytes(image.orders()));
            ASSERT_EQ(image.snapshot(1, out), out.size());
            const Read got = read(out);
            ASSERT_TRUE(got.whole);
            ASSERT_EQ(got.orders.size(), model.size()) << "capacity " << capacity << " step " << step;
            auto expected = model.begin();
            for (const wire::MdAddOrder& order : got.orders) {
                ASSERT_EQ(order.order_id, *expected++) << "capacity " << capacity << " step " << step;
            }
        }
        EXPECT_TRUE(image.consistent());
        EXPECT_EQ(image.last_sequence(), sequence);
    }
}

}  // namespace
}  // namespace planck::recovery
