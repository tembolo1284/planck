// planck-mdtap: listen to one market data stream and print what is on it.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>

#include <time.h>

#include "planck/core/config.hpp"
#include "planck/core/types.hpp"
#include "planck/feed/receiver.hpp"
#include "planck/sys/clock.hpp"
#include "planck/wire/codec.hpp"
#include "support.hpp"

namespace {

using planck::core::ok;
using planck::core::Status;
namespace apps = planck::apps;
namespace core = planck::core;
namespace feed = planck::feed;
namespace net = planck::net;
namespace sys = planck::sys;
namespace wire = planck::wire;

constexpr char kUsage[] =
    "planck-mdtap: print a planck market data stream\n"
    "\n"
    "  --stream N                 which shard's stream             (0)\n"
    "  --listen ADDRESS:PORT      where the stream arrives. A multicast group to join,\n"
    "                             or a local address               (239.255.42.1:30001 + N)\n"
    "  --retransmit ADDRESS:PORT  the venue's retransmit port, used to recover lost\n"
    "                             messages. Without it a gap is simply reported.\n"
    "  --from-start               replay the stream from its first message.\n"
    "                             Needs --retransmit.\n"
    "  --count N                  exit after N messages            (run until Ctrl-C)\n"
    "  --recovery ADDRESS:PORT    the venue's feed recovery service. Listening, it\n"
    "                             begins with a snapshot of the books, and a gap\n"
    "                             too big to be resent is fetched from there and\n"
    "                             never skipped. With one of the next two, ask it\n"
    "                             and exit, without listening:\n"
    "  --snapshot                 print the stream's books as they stand\n"
    "  --replay-from N            print messages N onward, --count of them (1000)\n"
    "  --quiet                    print one summary line a second, not every message\n";

struct Tap {
    std::uint64_t messages = 0;
    std::uint64_t adds = 0;
    std::uint64_t trades = 0;
    std::uint64_t deletes = 0;
    std::uint64_t traded_qty = 0;
    // Orders handed over as part of a snapshot. Not messages of the feed.
    std::uint64_t resting = 0;
    bool in_snapshot = false;
    bool quiet = false;

    // True if the message was part of a snapshot, and dealt with.
    bool snapshot_part(std::uint64_t sequence, const wire::Frame& frame) noexcept {
        const auto u64 = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
        wire::SnapshotBegin begin;
        wire::MdAddOrder m;
        if (ok(wire::decode(frame.bytes, begin))) {
            in_snapshot = true;
            std::printf("snapshot stream=%u last_sequence=%llu orders=%u\n", begin.stream_id,
                        u64(begin.last_sequence), begin.orders);
            return true;
        }
        if (frame.type == wire::MsgType::SnapshotEnd) {
            in_snapshot = false;
            std::printf("snapshot end: the feed follows from %llu\n", u64(sequence + 1));
            return true;
        }
        if (!in_snapshot || !ok(wire::decode(frame.bytes, m))) {
            return false;
        }
        ++resting;
        if (!quiet) {
            std::printf("resting symbol=%u %s qty=%u price=%d order_id=%llu time=%s\n",
                        m.symbol_id,
                        m.side == std::to_underlying(core::Side::Buy) ? "buy" : "sell", m.qty,
                        m.price, u64(m.order_id), apps::format_time(m.timestamp).c_str());
        }
        return true;
    }

    void operator()(std::uint64_t sequence, std::span<const std::byte> bytes) noexcept {
        const auto u64 = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
        const wire::Frame frame = wire::next_frame(bytes);
        if (snapshot_part(sequence, frame)) {
            return;
        }
        ++messages;
        switch (frame.type) {
            case wire::MsgType::MdAddOrder: {
                wire::MdAddOrder m;
                if (ok(wire::decode(frame.bytes, m))) {
                    ++adds;
                    if (!quiet) {
                        std::printf("%llu add symbol=%u %s qty=%u price=%d order_id=%llu time=%s\n",
                                    u64(sequence), m.symbol_id,
                                    m.side == std::to_underlying(core::Side::Buy) ? "buy" : "sell",
                                    m.qty, m.price, u64(m.order_id),
                                    apps::format_time(m.timestamp).c_str());
                    }
                }
                break;
            }
            case wire::MsgType::MdExecuted: {
                wire::MdExecuted m;
                if (ok(wire::decode(frame.bytes, m))) {
                    ++trades;
                    traded_qty += m.qty;
                    if (!quiet) {
                        std::printf("%llu trade symbol=%u qty=%u price=%d order_id=%llu "
                                    "match_id=%llu time=%s\n",
                                    u64(sequence), m.symbol_id, m.qty, m.price, u64(m.order_id),
                                    u64(m.match_id), apps::format_time(m.timestamp).c_str());
                    }
                }
                break;
            }
            case wire::MsgType::MdDeleted: {
                wire::MdDeleted m;
                if (ok(wire::decode(frame.bytes, m))) {
                    ++deletes;
                    if (!quiet) {
                        std::printf("%llu delete symbol=%u order_id=%llu time=%s\n", u64(sequence),
                                    m.symbol_id, u64(m.order_id),
                                    apps::format_time(m.timestamp).c_str());
                    }
                }
                break;
            }
            default: {
                const std::string_view name = wire::to_string(frame.type);
                std::printf("%llu unexpected message %.*s\n", u64(sequence),
                            static_cast<int>(name.size()), name.data());
                break;
            }
        }
    }
};

void print_summary(const Tap& tap, const feed::ReceiverStats& stats) noexcept {
    const auto u64 = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    std::printf("summary messages=%llu adds=%llu trades=%llu deletes=%llu traded_qty=%llu "
                "datagrams=%llu gaps=%llu requests=%llu lost=%llu stale_periods=%llu "
                "snapshots=%llu replayed=%llu\n",
                u64(tap.messages), u64(tap.adds), u64(tap.trades), u64(tap.deletes),
                u64(tap.traded_qty), u64(stats.datagrams), u64(stats.gaps), u64(stats.requests),
                u64(stats.lost), u64(stats.stale_periods), u64(stats.snapshots),
                u64(stats.replayed));
}

// ---- asking the recovery service ----

constexpr std::uint64_t kAnswerWithinNs = 5'000'000'000;

// Exactly out.size() bytes, or false: the service hung up or went quiet.
[[nodiscard]] bool read_all(net::Socket& socket, std::span<std::byte> out) noexcept {
    const std::uint64_t give_up = sys::monotonic_now().raw() + kAnswerWithinNs;
    const timespec nap{.tv_sec = 0, .tv_nsec = 200'000};
    std::size_t have = 0;
    while (have < out.size()) {
        const net::IoResult result = socket.receive(out.subspan(have));
        if (ok(result.status)) {
            have += result.bytes;
        } else if (result.status != Status::WouldBlock || sys::monotonic_now().raw() > give_up) {
            return false;
        } else {
            static_cast<void>(::nanosleep(&nap, nullptr));
        }
    }
    return true;
}

template <typename T>
[[nodiscard]] bool write_all(net::Socket& socket, const T& message) noexcept {
    std::array<std::byte, sizeof(T)> bytes;
    std::memcpy(bytes.data(), &message, sizeof(T));
    const net::IoResult result = socket.send(bytes);
    return ok(result.status) && result.bytes == bytes.size();
}

// One whole message off the connection. Its type is in the header.
struct Answer {
    std::array<std::byte, 64> bytes{};
    wire::MsgHeader header{};
    bool whole = false;

    [[nodiscard]] std::span<const std::byte> span() const noexcept {
        return {bytes.data(), header.length};
    }
};

[[nodiscard]] Answer read_answer(net::Socket& socket) noexcept {
    Answer answer;
    if (!read_all(socket, std::span{answer.bytes}.first(sizeof(wire::MsgHeader)))) {
        return answer;
    }
    std::memcpy(&answer.header, answer.bytes.data(), sizeof(answer.header));
    if (answer.header.length < sizeof(wire::MsgHeader) ||
        answer.header.length > answer.bytes.size() ||
        answer.header.length != wire::message_size(answer.header.type)) {
        return answer;
    }
    answer.whole = read_all(socket, std::span{answer.bytes}.subspan(
                                        sizeof(wire::MsgHeader),
                                        answer.header.length - sizeof(wire::MsgHeader)));
    return answer;
}

// 0 if the answer began as hoped. Otherwise says why not and returns 1.
[[nodiscard]] int began(const Answer& answer, wire::MsgType hoped) noexcept {
    if (!answer.whole) {
        std::fprintf(stderr, "planck-mdtap: the recovery service did not answer\n");
        return 1;
    }
    if (answer.header.type == hoped) {
        return 0;
    }
    wire::RecoveryRejected rejected;
    if (ok(wire::decode(answer.span(), rejected))) {
        const std::string_view reason = wire::to_string(rejected.reason);
        std::printf("refused: %.*s\n", static_cast<int>(reason.size()), reason.data());
    } else {
        std::fprintf(stderr, "planck-mdtap: the recovery service sent something else\n");
    }
    return 1;
}

[[nodiscard]] int print_snapshot(net::Socket& socket, std::uint16_t stream) noexcept {
    const auto u64 = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    wire::SnapshotRequest request;
    request.stream_id = stream;
    if (!write_all(socket, request)) {
        return 1;
    }
    const Answer first = read_answer(socket);
    if (const int status = began(first, wire::MsgType::SnapshotBegin); status != 0) {
        return status;
    }
    wire::SnapshotBegin begin;
    static_cast<void>(wire::decode(first.span(), begin));
    std::printf("snapshot stream=%u last_sequence=%llu orders=%u\n", begin.stream_id,
                u64(begin.last_sequence), begin.orders);
    for (std::uint32_t i = 0; i < begin.orders; ++i) {
        const Answer next = read_answer(socket);
        wire::MdAddOrder m;
        if (!next.whole || !ok(wire::decode(next.span(), m))) {
            std::fprintf(stderr, "planck-mdtap: the snapshot stopped after %u orders\n", i);
            return 1;
        }
        std::printf("resting symbol=%u %s qty=%u price=%d order_id=%llu time=%s\n", m.symbol_id,
                    m.side == std::to_underlying(core::Side::Buy) ? "buy" : "sell", m.qty,
                    m.price, u64(m.order_id), apps::format_time(m.timestamp).c_str());
    }
    const Answer last = read_answer(socket);
    wire::SnapshotEnd end;
    if (!last.whole || !ok(wire::decode(last.span(), end)) ||
        end.last_sequence != begin.last_sequence || end.stream_id != begin.stream_id) {
        std::fprintf(stderr, "planck-mdtap: the snapshot did not end as it began\n");
        return 1;
    }
    std::printf("snapshot end: apply the feed from %llu\n", u64(begin.last_sequence + 1));
    return 0;
}

[[nodiscard]] int print_replay(net::Socket& socket, std::uint16_t stream, std::uint64_t first,
                               std::uint32_t count, Tap& tap) noexcept {
    wire::ReplayRequest request;
    request.stream_id = stream;
    request.first_sequence = first;
    request.count = count;
    if (!write_all(socket, request)) {
        return 1;
    }
    const Answer head = read_answer(socket);
    if (const int status = began(head, wire::MsgType::ReplayBegin); status != 0) {
        return status;
    }
    wire::ReplayBegin begin;
    static_cast<void>(wire::decode(head.span(), begin));
    std::printf("replay stream=%u first_sequence=%llu count=%u\n", begin.stream_id,
                static_cast<unsigned long long>(begin.first_sequence), begin.count);
    for (std::uint32_t i = 0; i < begin.count; ++i) {
        const Answer next = read_answer(socket);
        if (!next.whole) {
            std::fprintf(stderr, "planck-mdtap: the replay stopped after %u messages\n", i);
            return 1;
        }
        tap(begin.first_sequence + i, next.span());
    }
    std::printf("replay end\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    static_cast<void>(std::setvbuf(stdout, nullptr, _IOLBF, 0));

    apps::Args args(argc, argv);
    if (args.flag("--help")) {
        std::fputs(kUsage, stdout);
        return 0;
    }
    std::uint16_t stream = 0;
    std::uint64_t count = 0;
    net::Endpoint listen{};
    net::Endpoint retransmit{};
    net::Endpoint recovery{};
    std::uint64_t replay_from = 0;
    Tap tap;
    tap.quiet = args.flag("--quiet");
    const bool from_start = args.flag("--from-start");
    const bool snapshot = args.flag("--snapshot");
    if (!args.number<std::uint16_t>("--stream", stream, 0, core::kMaxShards - 1) ||
        !args.endpoint("--listen", listen) || !args.endpoint("--retransmit", retransmit) ||
        !args.endpoint("--recovery", recovery) ||
        !args.number<std::uint64_t>("--replay-from", replay_from, 1, UINT64_MAX) ||
        !args.number<std::uint64_t>("--count", count, 1, UINT64_MAX) || !args.finish()) {
        return 2;
    }
    if (snapshot || replay_from != 0) {
        if (recovery.port == 0) {
            std::fprintf(stderr, "--snapshot and --replay-from: need --recovery, which is "
                                 "who to ask\n");
            return 2;
        }
        net::Socket socket;
        if (const Status status = net::tcp_connect(recovery, socket); !ok(status)) {
            const std::string_view reason = core::to_string(status);
            std::fprintf(stderr, "planck-mdtap: cannot reach the recovery service at %s: %.*s\n",
                         apps::format_endpoint(recovery).c_str(),
                         static_cast<int>(reason.size()), reason.data());
            return 1;
        }
        int result = snapshot ? print_snapshot(socket, stream) : 0;
        if (result == 0 && replay_from != 0) {
            const std::uint64_t wanted = (count == 0) ? 1000 : count;
            result = print_replay(socket, stream, replay_from,
                                  static_cast<std::uint32_t>(std::min<std::uint64_t>(
                                      wanted, UINT32_MAX)),
                                  tap);
        }
        return result;
    }
    if (listen.port == 0) {
        listen = net::Endpoint{apps::kDefaultFeedGroup,
                               static_cast<std::uint16_t>(apps::kDefaultFeedPort + stream)};
    }
    if (from_start && retransmit.port == 0) {
        std::fprintf(stderr, "--from-start: needs --retransmit, which is where the earlier "
                             "messages come from\n");
        return 2;
    }

    feed::ReceiverConfig config;
    config.listen = listen;
    config.stream_id = stream;
    config.retransmit_server = retransmit;
    config.recovery_server = recovery;
    config.from_start = from_start;
    // Wire version 5: the receiver follows one venue and refuses the rest.
    // Until this program has options to say which, it goes on listening to
    // a venue with no identity, as it always has.
    config.follows.allow_unmanaged = true;
    // Static: the receive path keeps a datagram-sized buffer on the stack
    // already, and there is only ever one of these.
    static feed::Receiver receiver;
    if (const Status status = receiver.init(config); !ok(status)) {
        const std::string_view reason = core::to_string(status);
        std::fprintf(stderr, "planck-mdtap: cannot listen: %.*s\n",
                     static_cast<int>(reason.size()), reason.data());
        if (net::is_multicast(listen.address)) {
            std::fprintf(stderr, "planck-mdtap: if this host cannot join a multicast group, run "
                                 "the venue with --feed 127.0.0.1:PORT and listen there\n");
        }
        return 1;
    }

    // Say so once the socket is open: a script can wait for this line and
    // know that nothing sent from here on will be missed.
    std::printf("listening for stream %u on %s\n", stream, apps::format_endpoint(listen).c_str());

    const std::atomic<bool>& stop = apps::stop_on_signal();
    const timespec nap{.tv_sec = 0, .tv_nsec = 200'000};
    constexpr std::uint64_t kNanosPerSecond = 1'000'000'000;
    std::uint64_t next_report = sys::monotonic_now().raw() + kNanosPerSecond;
    std::uint64_t reported = 0;
    std::uint64_t lost_reported = 0;
    bool stale_reported = false;

    while (!stop.load(std::memory_order_relaxed) && (count == 0 || tap.messages < count)) {
        if (receiver.poll(tap) == 0) {
            // Nothing waiting. This is a viewer, not a trading system, so
            // it sleeps instead of spinning.
            static_cast<void>(::nanosleep(&nap, nullptr));
        }
        if (receiver.stale() != stale_reported && recovery.port != 0) {
            stale_reported = receiver.stale();
            if (stale_reported) {
                std::printf("STALE: asking the recovery service. Nothing is shown until it "
                            "has answered\n");
            } else {
                std::printf("WHOLE: in step with the stream from message %llu\n",
                            static_cast<unsigned long long>(receiver.next_sequence()));
            }
        }
        const std::uint64_t lost = receiver.stats().lost;
        if (lost != lost_reported) {
            std::printf("LOST %llu messages: books built from this stream are now wrong\n",
                        static_cast<unsigned long long>(lost - lost_reported));
            lost_reported = lost;
        }
        if (tap.quiet) {
            const std::uint64_t at = sys::monotonic_now().raw();
            if (at >= next_report) {
                std::printf("messages=%llu (+%llu) trades=%llu next_sequence=%llu\n",
                            static_cast<unsigned long long>(tap.messages),
                            static_cast<unsigned long long>(tap.messages - reported),
                            static_cast<unsigned long long>(tap.trades),
                            static_cast<unsigned long long>(receiver.next_sequence()));
                reported = tap.messages;
                next_report = at + kNanosPerSecond;
            }
        }
    }
    print_summary(tap, receiver.stats());
    return 0;
}
