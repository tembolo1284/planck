#!/usr/bin/env python3
"""planck: step 5b code.

Run from the top of the repository:   python3 step5b_code.py

Changes nothing unless every edit fits. Safe to run twice.
"""
import hashlib
import sys

EDITS = [
    ('CMakeLists.txt',
     'add_library(planck_recovery STATIC\n',
     'add_library(planck_recovery STATIC\n'
     '    src/recovery/service.cpp\n'),
    ('CMakeLists.txt',
     'target_link_libraries(planck_recovery PUBLIC planck_wire planck_mem)\n',
     'target_link_libraries(planck_recovery PUBLIC planck_engine planck_net)\n'),
    ('apps/CMakeLists.txt',
     '                                      planck::journal)\n',
     '                                      planck::journal planck::recovery)\n'),
    ('apps/planck_mdtap.cpp',
     '#include <cstdint>\n'
     '#include <cstdio>\n',
     '#include <cstdint>\n'
     '#include <algorithm>\n'
     '#include <array>\n'
     '#include <cstdio>\n'
     '#include <cstring>\n'),
    ('apps/planck_mdtap.cpp',
     '    "  --count N                  exit after N messages            (run until Ctrl-C)\\n"\n',
     '    "  --count N                  exit after N messages            (run until Ctrl-C)\\n"\n'
     '    "  --recovery ADDRESS:PORT    the venue\'s feed recovery service. With one of the\\n"\n'
     '    "                             next two, ask it and exit, without listening:\\n"\n'
     '    "  --snapshot                 print the stream\'s books as they stand\\n"\n'
     '    "  --replay-from N            print messages N onward, --count of them (1000)\\n"\n'),
    ('apps/planck_mdtap.cpp',
     '\n'
     '}  // namespace\n',
     '\n'
     '// ---- asking the recovery service ----\n'
     '\n'
     "constexpr std::uint64_t kAnswerWithinNs = 5'000'000'000;\n"
     '\n'
     '// Exactly out.size() bytes, or false: the service hung up or went quiet.\n'
     '[[nodiscard]] bool read_all(net::Socket& socket, std::span<std::byte> out) noexcept {\n'
     '    const std::uint64_t give_up = sys::monotonic_now().raw() + kAnswerWithinNs;\n'
     "    const timespec nap{.tv_sec = 0, .tv_nsec = 200'000};\n"
     '    std::size_t have = 0;\n'
     '    while (have < out.size()) {\n'
     '        const net::IoResult result = socket.receive(out.subspan(have));\n'
     '        if (ok(result.status)) {\n'
     '            have += result.bytes;\n'
     '        } else if (result.status != Status::WouldBlock || sys::monotonic_now().raw() >'
     ' give_up) {\n'
     '            return false;\n'
     '        } else {\n'
     '            static_cast<void>(::nanosleep(&nap, nullptr));\n'
     '        }\n'
     '    }\n'
     '    return true;\n'
     '}\n'
     '\n'
     'template <typename T>\n'
     '[[nodiscard]] bool write_all(net::Socket& socket, const T& message) noexcept {\n'
     '    std::array<std::byte, sizeof(T)> bytes;\n'
     '    std::memcpy(bytes.data(), &message, sizeof(T));\n'
     '    const net::IoResult result = socket.send(bytes);\n'
     '    return ok(result.status) && result.bytes == bytes.size();\n'
     '}\n'
     '\n'
     '// One whole message off the connection. Its type is in the header.\n'
     'struct Answer {\n'
     '    std::array<std::byte, 64> bytes{};\n'
     '    wire::MsgHeader header{};\n'
     '    bool whole = false;\n'
     '\n'
     '    [[nodiscard]] std::span<const std::byte> span() const noexcept {\n'
     '        return {bytes.data(), header.length};\n'
     '    }\n'
     '};\n'
     '\n'
     '[[nodiscard]] Answer read_answer(net::Socket& socket) noexcept {\n'
     '    Answer answer;\n'
     '    if (!read_all(socket, std::span{answer.bytes}.first(sizeof(wire::MsgHeader)))) {\n'
     '        return answer;\n'
     '    }\n'
     '    std::memcpy(&answer.header, answer.bytes.data(), sizeof(answer.header));\n'
     '    if (answer.header.length < sizeof(wire::MsgHeader) ||\n'
     '        answer.header.length > answer.bytes.size() ||\n'
     '        answer.header.length != wire::message_size(answer.header.type)) {\n'
     '        return answer;\n'
     '    }\n'
     '    answer.whole = read_all(socket, std::span{answer.bytes}.subspan(\n'
     '                                        sizeof(wire::MsgHeader),\n'
     '                                        answer.header.length - sizeof(wire::MsgHeader)));\n'
     '    return answer;\n'
     '}\n'
     '\n'
     '// 0 if the answer began as hoped. Otherwise says why not and returns 1.\n'
     '[[nodiscard]] int began(const Answer& answer, wire::MsgType hoped) noexcept {\n'
     '    if (!answer.whole) {\n'
     '        std::fprintf(stderr, "planck-mdtap: the recovery service did not answer\\n");\n'
     '        return 1;\n'
     '    }\n'
     '    if (answer.header.type == hoped) {\n'
     '        return 0;\n'
     '    }\n'
     '    wire::RecoveryRejected rejected;\n'
     '    if (ok(wire::decode(answer.span(), rejected))) {\n'
     '        const std::string_view reason = wire::to_string(rejected.reason);\n'
     '        std::printf("refused: %.*s\\n", static_cast<int>(reason.size()), reason.data());\n'
     '    } else {\n'
     '        std::fprintf(stderr, "planck-mdtap: the recovery service sent something else\\n");\n'
     '    }\n'
     '    return 1;\n'
     '}\n'
     '\n'
     '[[nodiscard]] int print_snapshot(net::Socket& socket, std::uint16_t stream) noexcept {\n'
     '    const auto u64 = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };\n'
     '    wire::SnapshotRequest request;\n'
     '    request.stream_id = stream;\n'
     '    if (!write_all(socket, request)) {\n'
     '        return 1;\n'
     '    }\n'
     '    const Answer first = read_answer(socket);\n'
     '    if (const int status = began(first, wire::MsgType::SnapshotBegin); status != 0) {\n'
     '        return status;\n'
     '    }\n'
     '    wire::SnapshotBegin begin;\n'
     '    static_cast<void>(wire::decode(first.span(), begin));\n'
     '    std::printf("snapshot stream=%u last_sequence=%llu orders=%u\\n", begin.stream_id,\n'
     '                u64(begin.last_sequence), begin.orders);\n'
     '    for (std::uint32_t i = 0; i < begin.orders; ++i) {\n'
     '        const Answer next = read_answer(socket);\n'
     '        wire::MdAddOrder m;\n'
     '        if (!next.whole || !ok(wire::decode(next.span(), m))) {\n'
     '            std::fprintf(stderr, "planck-mdtap: the snapshot stopped after %u orders\\n'
     '", i);\n'
     '            return 1;\n'
     '        }\n'
     '        std::printf("resting symbol=%u %s qty=%u price=%d order_id=%llu time=%s\\n", m.'
     'symbol_id,\n'
     '                    m.side == std::to_underlying(core::Side::Buy) ? "buy" : "sell", m.qty,\n'
     '                    m.price, u64(m.order_id), apps::format_time(m.timestamp).c_str());\n'
     '    }\n'
     '    const Answer last = read_answer(socket);\n'
     '    wire::SnapshotEnd end;\n'
     '    if (!last.whole || !ok(wire::decode(last.span(), end)) ||\n'
     '        end.last_sequence != begin.last_sequence || end.stream_id != begin.stream_id) {\n'
     '        std::fprintf(stderr, "planck-mdtap: the snapshot did not end as it began\\n");\n'
     '        return 1;\n'
     '    }\n'
     '    std::printf("snapshot end: apply the feed from %llu\\n", u64(begin.last_sequence + 1));\n'
     '    return 0;\n'
     '}\n'
     '\n'
     '[[nodiscard]] int print_replay(net::Socket& socket, std::uint16_t stream, std::uint64_'
     't first,\n'
     '                               std::uint32_t count, Tap& tap) noexcept {\n'
     '    wire::ReplayRequest request;\n'
     '    request.stream_id = stream;\n'
     '    request.first_sequence = first;\n'
     '    request.count = count;\n'
     '    if (!write_all(socket, request)) {\n'
     '        return 1;\n'
     '    }\n'
     '    const Answer head = read_answer(socket);\n'
     '    if (const int status = began(head, wire::MsgType::ReplayBegin); status != 0) {\n'
     '        return status;\n'
     '    }\n'
     '    wire::ReplayBegin begin;\n'
     '    static_cast<void>(wire::decode(head.span(), begin));\n'
     '    std::printf("replay stream=%u first_sequence=%llu count=%u\\n", begin.stream_id,\n'
     '                static_cast<unsigned long long>(begin.first_sequence), begin.count);\n'
     '    for (std::uint32_t i = 0; i < begin.count; ++i) {\n'
     '        const Answer next = read_answer(socket);\n'
     '        if (!next.whole) {\n'
     '            std::fprintf(stderr, "planck-mdtap: the replay stopped after %u messages\\n'
     '", i);\n'
     '            return 1;\n'
     '        }\n'
     '        tap(begin.first_sequence + i, next.span());\n'
     '    }\n'
     '    std::printf("replay end\\n");\n'
     '    return 0;\n'
     '}\n'
     '\n'
     '}  // namespace\n'),
    ('apps/planck_mdtap.cpp',
     '    net::Endpoint retransmit{};\n',
     '    net::Endpoint retransmit{};\n'
     '    net::Endpoint recovery{};\n'
     '    std::uint64_t replay_from = 0;\n'),
    ('apps/planck_mdtap.cpp',
     '    const bool from_start = args.flag("--from-start");\n',
     '    const bool from_start = args.flag("--from-start");\n'
     '    const bool snapshot = args.flag("--snapshot");\n'),
    ('apps/planck_mdtap.cpp',
     '        !args.endpoint("--listen", listen) || !args.endpoint("--retransmit", retransmit) ||\n'
     '        !args.number<std::uint64_t>("--count", count, 1, UINT64_MAX) || !args.finish()) {\n'
     '        return 2;\n'
     '    }\n',
     '        !args.endpoint("--listen", listen) || !args.endpoint("--retransmit", retransmit) ||\n'
     '        !args.endpoint("--recovery", recovery) ||\n'
     '        !args.number<std::uint64_t>("--replay-from", replay_from, 1, UINT64_MAX) ||\n'
     '        !args.number<std::uint64_t>("--count", count, 1, UINT64_MAX) || !args.finish()) {\n'
     '        return 2;\n'
     '    }\n'
     '    if (snapshot || replay_from != 0) {\n'
     '        if (recovery.port == 0) {\n'
     '            std::fprintf(stderr, "--snapshot and --replay-from: need --recovery, which is "\n'
     '                                 "who to ask\\n");\n'
     '            return 2;\n'
     '        }\n'
     '        net::Socket socket;\n'
     '        if (const Status status = net::tcp_connect(recovery, socket); !ok(status)) {\n'
     '            const std::string_view reason = core::to_string(status);\n'
     '            std::fprintf(stderr, "planck-mdtap: cannot reach the recovery service at %'
     's: %.*s\\n",\n'
     '                         apps::format_endpoint(recovery).c_str(),\n'
     '                         static_cast<int>(reason.size()), reason.data());\n'
     '            return 1;\n'
     '        }\n'
     '        int result = snapshot ? print_snapshot(socket, stream) : 0;\n'
     '        if (result == 0 && replay_from != 0) {\n'
     '            const std::uint64_t wanted = (count == 0) ? 1000 : count;\n'
     '            result = print_replay(socket, stream, replay_from,\n'
     '                                  static_cast<std::uint32_t>(std::min<std::uint64_t>(\n'
     '                                      wanted, UINT32_MAX)),\n'
     '                                  tap);\n'
     '        }\n'
     '        return result;\n'
     '    }\n'),
    ('apps/planckd.cpp',
     '#include "planck/feed/publisher.hpp"\n',
     '#include "planck/feed/publisher.hpp"\n'
     '#include "planck/recovery/service.hpp"\n'),
    ('apps/planckd.cpp',
     '    "  --retransmit ADDRESS:PORT  feed retransmit requests    (0.0.0.0:30000)\\n"\n',
     '    "  --retransmit ADDRESS:PORT  feed retransmit requests    (0.0.0.0:30000)\\n"\n'
     '    "  --recovery ADDRESS:PORT    feed recovery, TCP: the books as a snapshot, and\\n"\n'
     '    "                             messages missed, for a subscriber that has lost\\n"\n'
     '    "                             its place. Without this there is none.\\n"\n'),
    ('apps/planckd.cpp',
     '    net::Endpoint retransmit{net::kAnyAddress, apps::kDefaultRetransmitPort};\n',
     '    net::Endpoint retransmit{net::kAnyAddress, apps::kDefaultRetransmitPort};\n'
     '    // Port 0 means no recovery service.\n'
     '    net::Endpoint recovery{net::kAnyAddress, 0};\n'),
    ('apps/planckd.cpp',
     '    [[nodiscard]] bool restricted() const noexcept { return !clients.empty(); }\n',
     '    [[nodiscard]] bool restricted() const noexcept { return !clients.empty(); }\n'
     '    [[nodiscard]] bool recovering() const noexcept { return recovery.port != 0; }\n'),
    ('apps/planckd.cpp',
     '        retransmitted_messages, retransmit_refused;\n',
     '        retransmitted_messages, retransmit_refused, tee_dropped;\n'),
    ('apps/planckd.cpp',
     '        retransmit_refused.set(s.retransmit_refused);\n',
     '        retransmit_refused.set(s.retransmit_refused);\n'
     '        tee_dropped.set(s.tee_dropped);\n'
     '    }\n'
     '};\n'
     '\n'
     'struct RecoveryRuntime {\n'
     '    planck::recovery::Service service;\n'
     '    Lifecycle life;\n'
     '    std::thread thread;\n'
     '    net::Endpoint endpoint{};\n'
     '    Counter messages, streams_lost, connections, open, refused, snapshot_requests,\n'
     '        snapshots_made, replay_requests, replayed_messages, rejected, protocol_errors,'
     ' timeouts,\n'
     '        overruns, bytes_out;\n'
     '\n'
     '    void publish_stats() noexcept {\n'
     '        const planck::recovery::ServiceStats& s = service.stats();\n'
     '        std::uint64_t all_rejected = 0;\n'
     '        for (const std::uint64_t count : s.rejected) {\n'
     '            all_rejected += count;\n'
     '        }\n'
     '        messages.set(s.messages);\n'
     '        streams_lost.set(s.streams_lost);\n'
     '        connections.set(s.connections);\n'
     '        open.set(service.connections());\n'
     '        refused.set(s.connections_refused);\n'
     '        snapshot_requests.set(s.snapshot_requests);\n'
     '        snapshots_made.set(s.snapshots_made);\n'
     '        replay_requests.set(s.replay_requests);\n'
     '        replayed_messages.set(s.replayed_messages);\n'
     '        rejected.set(all_rejected);\n'
     '        protocol_errors.set(s.protocol_errors);\n'
     '        timeouts.set(s.timeouts);\n'
     '        overruns.set(s.replay_overruns);\n'
     '        bytes_out.set(s.bytes_out);\n'),
    ('apps/planckd.cpp',
     '    PublisherRuntime publisher;\n',
     '    PublisherRuntime publisher;\n'
     '    RecoveryRuntime recovery;\n'),
    ('apps/planckd.cpp',
     '    std::array<net::Endpoint, core::kMaxShards> destinations{};\n',
     '    std::array<net::Endpoint, core::kMaxShards> destinations{};\n'
     '    // Where the publisher copies each stream for the recovery service. Set\n'
     '    // by main once that service is up, before the publisher starts.\n'
     '    std::array<feed::Tee*, core::kMaxShards> tees{};\n'),
    ('apps/planckd.cpp',
     '    config.retransmit_listen = options.retransmit;\n',
     '    config.retransmit_listen = options.retransmit;\n'
     '    if (options.recovering()) {\n'
     '        config.tee = std::span<feed::Tee* const>{venue.tees.data(), options.shards};\n'
     '    }\n'),
    ('apps/planckd.cpp',
     '          [&runtime]() noexcept { return runtime.publisher.poll(); });\n',
     '          [&runtime]() noexcept { return runtime.publisher.poll(); });\n'
     '}\n'
     '\n'
     "// The recovery service is nobody's hot path: it is never pinned and never\n"
     '// spins.\n'
     'void recovery_main(Venue& venue, const Options& options) noexcept {\n'
     '    RecoveryRuntime& runtime = venue.recovery;\n'
     '    std::array<planck::recovery::StreamConfig, core::kMaxShards> streams{};\n'
     '    for (std::uint32_t i = 0; i < options.shards; ++i) {\n'
     '        streams[i] = planck::recovery::StreamConfig{\n'
     '            .stream_id = venue.shards[i].shard.id().raw(), .order_capacity = options.o'
     'rders};\n'
     '    }\n'
     '    planck::recovery::ServiceConfig config;\n'
     '    config.streams =\n'
     '        std::span<const planck::recovery::StreamConfig>{streams.data(), options.shards};\n'
     '    config.listen = options.recovery;\n'
     '    Status status = runtime.service.init(config);\n'
     '    if (ok(status)) {\n'
     '        status = runtime.service.local_endpoint(runtime.endpoint);\n'
     '    }\n'
     '    if (!ok(status)) {\n'
     '        fail(runtime.life, status);\n'
     '        return;\n'
     '    }\n'
     '    runtime.life.state.store(State::Running);\n'
     '    drive(runtime, venue.stop_io, (options.idle == Idle::Spin) ? Idle::Yield : options.idle,\n'
     '          [&runtime]() noexcept { return runtime.service.poll(); });\n'),
    ('apps/planckd.cpp',
     '                static_cast<unsigned long long>(p.retransmit_refused.get()));\n',
     '                static_cast<unsigned long long>(p.retransmit_refused.get()));\n'
     '    const RecoveryRuntime& r = venue.recovery;\n'
     '    if (r.life.state.load() == State::Running) {\n'
     '        std::printf("stats recovery open=%llu connections=%llu refused=%llu snapshots=%llu "\n'
     '                    "made=%llu replays=%llu replayed=%llu rejected=%llu protocol_error'
     's=%llu "\n'
     '                    "timeouts=%llu overruns=%llu bytes=%llu messages=%llu streams_lost'
     '=%llu "\n'
     '                    "tee_dropped=%llu\\n",\n'
     '                    static_cast<unsigned long long>(r.open.get()),\n'
     '                    static_cast<unsigned long long>(r.connections.get()),\n'
     '                    static_cast<unsigned long long>(r.refused.get()),\n'
     '                    static_cast<unsigned long long>(r.snapshot_requests.get()),\n'
     '                    static_cast<unsigned long long>(r.snapshots_made.get()),\n'
     '                    static_cast<unsigned long long>(r.replay_requests.get()),\n'
     '                    static_cast<unsigned long long>(r.replayed_messages.get()),\n'
     '                    static_cast<unsigned long long>(r.rejected.get()),\n'
     '                    static_cast<unsigned long long>(r.protocol_errors.get()),\n'
     '                    static_cast<unsigned long long>(r.timeouts.get()),\n'
     '                    static_cast<unsigned long long>(r.overruns.get()),\n'
     '                    static_cast<unsigned long long>(r.bytes_out.get()),\n'
     '                    static_cast<unsigned long long>(r.messages.get()),\n'
     '                    static_cast<unsigned long long>(r.streams_lost.get()),\n'
     '                    static_cast<unsigned long long>(p.tee_dropped.get()));\n'
     '    }\n'),
    ('apps/planckd.cpp',
     '        args.endpoint("--retransmit", options.retransmit) &&\n',
     '        args.endpoint("--retransmit", options.retransmit) &&\n'
     '        args.endpoint("--recovery", options.recovery) &&\n'),
    ('apps/planckd.cpp',
     '    join(venue.publisher.thread);\n',
     '    join(venue.publisher.thread);\n'
     '    join(venue.recovery.thread);\n'),
    ('apps/planckd.cpp',
     '    if (!up) {\n'
     '        return false;\n'
     '    }\n',
     '    if (!up) {\n'
     '        return false;\n'
     '    }\n'
     '\n'
     '    // The recovery service goes up before the publisher, which hands it a\n'
     '    // copy of every message from the first.\n'
     '    if (options.recovering()) {\n'
     '        venue.recovery.thread = std::thread([&venue, &options] { recovery_main(venue, '
     'options); });\n'
     '        if (!started(venue.recovery.life, "the feed recovery service")) {\n'
     '            return false;\n'
     '        }\n'
     '        for (std::uint32_t i = 0; i < options.shards; ++i) {\n'
     '            venue.tees[i] = venue.recovery.service.tee(i);\n'
     '        }\n'
     '    }\n'),
    ('apps/planckd.cpp',
     '                apps::format_endpoint(venue.publisher.endpoint).c_str());\n',
     '                apps::format_endpoint(venue.publisher.endpoint).c_str());\n'
     '    if (options.recovering()) {\n'
     '        std::printf("feed recovery on %s\\n",\n'
     '                    apps::format_endpoint(venue.recovery.endpoint).c_str());\n'
     '    } else {\n'
     '        std::printf("feed recovery: none. A subscriber that falls further behind than the "\n'
     '                    "retransmit history cannot catch up (--recovery)\\n");\n'
     '    }\n'),
    ('include/planck/feed/publisher.hpp',
     '#include "planck/engine/shard.hpp"\n',
     '#include "planck/engine/shard.hpp"\n'
     '#include "planck/feed/tee.hpp"\n'),
    ('include/planck/feed/publisher.hpp',
     '    std::uint32_t history_messages = 1U << 16;\n',
     '    std::uint32_t history_messages = 1U << 16;\n'
     '\n'
     '    // Empty, or one ring per shard in the same order: a copy of everything\n'
     '    // published goes there, numbered, for whoever keeps the books for\n'
     '    // recovery. The publisher never waits for it. See tee_dropped.\n'
     '    std::span<Tee* const> tee{};\n'),
    ('include/planck/feed/publisher.hpp',
     '    std::uint64_t retransmit_refused = 0;\n',
     '    std::uint64_t retransmit_refused = 0;\n'
     '    // Messages published that the tee had no room for. The feed is whole.\n'
     '    // The recovery service sees the gap and gives up on that stream.\n'
     '    std::uint64_t tee_dropped = 0;\n'),
    ('include/planck/feed/publisher.hpp',
     '        engine::MarketEvent* history = nullptr;\n',
     '        engine::MarketEvent* history = nullptr;\n'
     '        Tee* tee = nullptr;\n'),
    ('include/planck/net/socket.hpp',
     '\n'
     'private:\n',
     '\n'
     '    // How much unsent data the kernel will hold for this socket. That is\n'
     '    // how much memory a peer that stops reading can tie up. The kernel\n'
     '    // rounds it and has its own floor and ceiling.\n'
     '    [[nodiscard]] core::Status set_send_buffer(std::size_t bytes) noexcept;\n'
     '\n'
     'private:\n'),
    ('include/planck/wire/types.hpp',
     '[[nodiscard]] std::string_view to_string(RejectCode code) noexcept;\n',
     '[[nodiscard]] std::string_view to_string(RejectCode code) noexcept;\n'
     '[[nodiscard]] std::string_view to_string(RecoveryRejectReason reason) noexcept;\n'),
    ('src/feed/publisher.cpp',
     '    if (config.heartbeat_interval.raw() == 0) {\n',
     '    if (config.heartbeat_interval.raw() == 0) {\n'
     '        return Status::InvalidArgument;\n'
     '    }\n'
     '    if (!config.tee.empty() && config.tee.size() != config.shards.size()) {\n'),
    ('src/feed/publisher.cpp',
     '            !ok(status)) {\n'
     '            return status;\n'
     '        }\n',
     '            !ok(status)) {\n'
     '            return status;\n'
     '        }\n'
     '        if (!config.tee.empty()) {\n'
     '            if (config.tee[i] == nullptr || config.tee[i]->capacity() < 2) {\n'
     '                return Status::InvalidArgument;\n'
     '            }\n'
     '            stream.tee = config.tee[i];\n'
     '        }\n'),
    ('src/feed/publisher.cpp',
     '            append(stream, event);\n',
     '            append(stream, event);\n'
     '            if (stream.tee != nullptr &&\n'
     '                !stream.tee->try_push(FeedRecord{stream.next_sequence, event, 0})) {\n'
     '                ++stats_.tee_dropped;\n'
     '            }\n'),
    ('src/net/socket.cpp',
     '\n'
     'Status Socket::local_endpoint(Endpoint& out) const noexcept {\n',
     '\n'
     'Status Socket::set_send_buffer(std::size_t bytes) noexcept {\n'
     '    if (bytes == 0 || bytes > (std::size_t{1} << 30)) {\n'
     '        return Status::InvalidArgument;\n'
     '    }\n'
     '    return set_option(fd_, SOL_SOCKET, SO_SNDBUF, static_cast<int>(bytes));\n'
     '}\n'
     '\n'
     'Status Socket::local_endpoint(Endpoint& out) const noexcept {\n'),
    ('src/wire/types.cpp',
     '\n'
     '}  // namespace planck::wire\n',
     '\n'
     'std::string_view to_string(RecoveryRejectReason reason) noexcept {\n'
     '    switch (reason) {\n'
     '        case RecoveryRejectReason::UnsupportedVersion:\n'
     '            return "UnsupportedVersion";\n'
     '        case RecoveryRejectReason::UnknownStream:\n'
     '            return "UnknownStream";\n'
     '        case RecoveryRejectReason::TooOld:\n'
     '            return "TooOld";\n'
     '        case RecoveryRejectReason::TooMany:\n'
     '            return "TooMany";\n'
     '        case RecoveryRejectReason::Busy:\n'
     '            return "Busy";\n'
     '        case RecoveryRejectReason::NotReady:\n'
     '            return "NotReady";\n'
     '        case RecoveryRejectReason::NotYet:\n'
     '            return "NotYet";\n'
     '    }\n'
     '    return "Unknown";\n'
     '}\n'
     '\n'
     '}  // namespace planck::wire\n'),
]

# What each file must be once its edits are in: the first 16 hex digits of its SHA-256.
FINAL = {
    'CMakeLists.txt': '7f6d18ea4e376f7b',
    'apps/CMakeLists.txt': '676e545f7b267cc3',
    'apps/planck_mdtap.cpp': 'bb1bbfb78f7fc73e',
    'apps/planckd.cpp': 'a6494fb233656937',
    'include/planck/feed/publisher.hpp': '9e66b3d4aab18633',
    'include/planck/net/socket.hpp': '7db93c3e4b0dddbc',
    'include/planck/wire/types.hpp': 'e3b01a5fbad5ddeb',
    'src/feed/publisher.cpp': '14fc37b9a6b3f976',
    'src/net/socket.cpp': '3f72b2eacf4d5df9',
    'src/wire/types.cpp': 'd48e63bbdf275ba5',
}


def digest(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()[:16]


def main():
    results = {}
    done = 0
    odd = []
    for path, want in FINAL.items():
        try:
            with open(path, encoding="utf-8") as handle:
                text = handle.read()
        except OSError as error:
            sys.exit("cannot read %s: %s. Run this from the top of the repository." % (path, error))
        if digest(text) == want:
            done += 1
            continue  # this file already has its edits
        for where, old, new in EDITS:
            if where != path:
                continue
            if text.count(old) != 1:
                sys.exit("%s is not as expected near:\n%s\nNothing was changed. "
                         "Ask for this file in full." % (path, old[:300]))
            text = text.replace(old, new)
        if digest(text) != want:
            odd.append(path)
        results[path] = text
    for path, text in results.items():
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(text)
    print("%d files changed, %d already had their edits" % (len(results), done))
    for path in odd:
        print("note: %s took its edits but is not byte for byte the reference copy. "
              "It differed somewhere else before." % path)


if __name__ == "__main__":
    main()
