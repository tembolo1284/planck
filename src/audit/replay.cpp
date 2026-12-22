#include "planck/audit/replay.hpp"

#include <array>
#include <atomic>
#include <memory>
#include <new>
#include <thread>

#include "planck/journal/reader.hpp"
#include "planck/journal/replay.hpp"

namespace planck::audit {
namespace {

using core::Status;
using core::ok;

struct Stream {
    Digest digest;
    std::uint64_t count = 0;
    Status status = Status::Ok;

    void append(
        std::uint32_t commit,
        std::span<const std::byte> bytes
    ) noexcept {
        digest.number(commit);
        digest.number(bytes.size());
        digest.bytes(bytes);

        ++count;
    }
};

void report_sink(
    void* context,
    const engine::Report& report,
    std::uint64_t time
) noexcept {
    auto& stream = *static_cast<Stream*>(context);

    if (report.length > report.bytes.size() ||
        report.length == 0) {
        stream.status = Status::Protocol;
        return;
    }

    const auto bytes =
        std::span{report.bytes}.first(report.length);

    const auto frame = wire::next_frame(bytes);

    if (!ok(frame.status) ||
        frame.bytes.size() != bytes.size() ||
        !wire::is_report(frame.type)) {
        stream.status = Status::Protocol;
        return;
    }

    stream.digest.number(report.session.raw());
    stream.digest.number(time);
    stream.append(report.commit, bytes);
}

struct Market {
    Stream stream;
    recovery::BookImage image;

    std::uint64_t trades = 0;

    void take(const engine::MarketEvent& event) noexcept {
        // Keep draining after an error. The producer may be
        // blocked publishing a large multi-fill command.
        if (!ok(stream.status)) {
            return;
        }

        if (event.length > event.bytes.size() ||
            event.length == 0) {
            stream.status = Status::Protocol;
            return;
        }

        const auto bytes =
            std::span{event.bytes}.first(event.length);

        const auto frame = wire::next_frame(bytes);

        if (!ok(frame.status) ||
            frame.bytes.size() != bytes.size()) {
            stream.status = Status::Protocol;
            return;
        }

        stream.append(event.commit, bytes);

        stream.status = image.apply(
            stream.count,
            bytes
        );

        if (frame.type == wire::MsgType::MdExecuted) {
            ++trades;
        }
    }
};

using ClientIds = std::array<std::uint64_t, 65536>;

}  // namespace

Status replay_once(
    const char* path,
    const engine::ShardConfig& config,
    std::uint64_t fingerprint,
    std::uint32_t market_ring_capacity,
    ReplayAudit& out
) noexcept {
    if (path == nullptr || path[0] == 0) {
        return Status::InvalidArgument;
    }

    const std::unique_ptr<journal::Reader> reader{
        new (std::nothrow) journal::Reader
    };

    const std::unique_ptr<engine::Shard> shard{
        new (std::nothrow) engine::Shard
    };

    const std::unique_ptr<ClientIds> highest{
        new (std::nothrow) ClientIds{}
    };

    if (!reader || !shard || !highest) {
        return Status::Capacity;
    }

    Status status = reader->open(path);

    if (!ok(status)) {
        return status;
    }

    if (reader->header().shard != config.shard.raw() ||
        reader->header().fingerprint != fingerprint) {
        return Status::InvalidArgument;
    }

    auto local = config;

    local.pin = false;
    local.huge_pages = sys::HugePages::Off;
    local.journal_ring_capacity = 0;

    local.command_ring_capacity = 128;
    local.report_ring_capacity = 128;
    local.market_ring_capacity = market_ring_capacity;

    local.idle = engine::IdlePolicy::Yield;

    status = shard->init(local);

    if (!ok(status)) {
        return status;
    }

    Stream reports;
    Market market;

    reports.digest.number(kAuditVersion);
    market.stream.digest.number(kAuditVersion);

    status = market.image.init(config.order_capacity);

    if (!ok(status)) {
        return status;
    }

    shard->replay_reports_to(
        report_sink,
        &reports
    );

    std::atomic<bool> done{false};

    std::thread consumer([&]() noexcept {
        auto drain = [&]() noexcept {
            return shard->market().drain(
                1024,
                [&](const engine::MarketEvent& event) noexcept {
                    market.take(event);
                }
            );
        };

        while (!done.load(std::memory_order_acquire)) {
            if (drain() == 0) {
                std::this_thread::yield();
            }
        }

        while (drain() != 0) {}
    });

    Digest commands;

    commands.number(kAuditVersion);

    engine::JournalEntry entry;

    std::uint64_t previous_time = 0;

    while (ok(status = reader->next(entry))) {
        if (entry.timestamp_ns < previous_time) {
            status = Status::Protocol;
            break;
        }

        previous_time = entry.timestamp_ns;

        const auto record = journal::encode(entry);

        commands.bytes(
            std::as_bytes(
                std::span{&record, std::size_t{1}}
            )
        );

        while (!shard->try_replay(
            entry.command,
            entry.timestamp_ns
        )) {
            std::this_thread::yield();
        }

        journal::note_order_id(
            entry.command,
            *highest
        );
    }

    while (!shard->try_finish()) {
        std::this_thread::yield();
    }

    done.store(
        true,
        std::memory_order_release
    );

    consumer.join();

    shard->replay_reports_to(
        nullptr,
        nullptr
    );

    if (status != Status::Closed) {
        return status;
    }

    if (!ok(reports.status)) {
        return reports.status;
    }

    if (!ok(market.stream.status)) {
        return market.stream.status;
    }

    if (reader->valid_bytes() != reader->file_bytes() ||
        shard->sequence() != reader->last_sequence() ||
        shard->stats().trades != market.trades ||
        shard->gave_up()) {
        return Status::Protocol;
    }

    ReplayAudit result;

    result.commands = shard->sequence();
    result.reports = reports.count;
    result.events = market.stream.count;
    result.trades = market.trades;

    result.command_digest = commands.value;
    result.report_digest = reports.digest.value;
    result.market_digest = market.stream.digest.value;

    Digest clients;

    clients.number(kAuditVersion);

    for (const auto id : *highest) {
        clients.number(id);
    }

    result.client_digest = clients.value;

    status = inspect_state(
        *shard,
        market.image,
        result.state
    );

    if (ok(status)) {
        out = result;
    }

    return status;
}

Status replay_twice(
    const char* path,
    const engine::ShardConfig& config,
    std::uint64_t fingerprint,
    ReplayAudit& out
) noexcept {
    ReplayAudit first;
    ReplayAudit second;

    Status status = replay_once(
        path,
        config,
        fingerprint,
        128,
        first
    );

    if (ok(status)) {
        status = replay_once(
            path,
            config,
            fingerprint,
            1024,
            second
        );
    }

    if (!ok(status)) {
        return status;
    }

    if (first != second) {
        return Status::Protocol;
    }

    out = first;

    return Status::Ok;
}

}  // namespace planck::audit
