#include <cstdio>
#include <cstdlib>

#include <fcntl.h>
#include <unistd.h>

#include "planck/audit/replay.hpp"
#include "planck/journal/format.hpp"
#include "planck/journal/writer.hpp"
#include "support/temp_dir.hpp"

namespace {

using namespace planck;

using core::Status;
using test::TempDir;

void check(
    bool condition,
    const char* expr,
    int line
) {
    if (!condition) {
        std::fprintf(
            stderr,
            "state_audit_test:%d: %s failed\n",
            line,
            expr
        );

        std::exit(1);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void append(
    journal::Writer& writer,
    std::uint64_t sequence,
    core::Side side,
    std::int32_t price,
    std::uint32_t qty,
    std::uint16_t session
) {
    engine::JournalEntry entry;

    entry.sequence = sequence;
    entry.timestamp_ns = 100 + sequence;

    entry.command.id = sequence;
    entry.command.symbol = core::SymbolId{1};
    entry.command.session = core::SessionId{session};
    entry.command.side = side;
    entry.command.price = core::Price{price};
    entry.command.qty = core::Qty{qty};

    CHECK(writer.append(entry) == Status::Ok);
}

void image_mismatch() {
    const engine::SymbolConfig symbol{
        core::SymbolId{1},
        core::Price{900},
        256
    };

    engine::ShardConfig config;

    config.symbols =
        std::span{&symbol, std::size_t{1}};

    config.order_capacity = 16;
    config.pin = false;
    config.huge_pages = sys::HugePages::Off;

    config.command_ring_capacity = 128;
    config.report_ring_capacity = 128;
    config.market_ring_capacity = 128;

    engine::Shard shard;

    CHECK(shard.init(config) == Status::Ok);

    engine::Command command;

    command.symbol = core::SymbolId{1};
    command.session = core::SessionId{1};
    command.id = 1;
    command.price = core::Price{1000};
    command.qty = core::Qty{5};

    CHECK(shard.try_replay(command, 100));
    CHECK(shard.try_finish());

    recovery::BookImage image;

    CHECK(image.init(16) == Status::Ok);

    audit::StateResult result;

    // The feed image has not received the order yet.
    CHECK(
        audit::inspect_state(shard, image, result) ==
        Status::Protocol
    );

    engine::MarketEvent event;

    CHECK(shard.market().try_pop(event));

    const auto bytes =
        std::span{event.bytes}.first(event.length);

    CHECK(image.apply(1, bytes) == Status::Ok);

    CHECK(
        audit::inspect_state(shard, image, result) ==
        Status::Ok
    );

    CHECK(result.resting == 1);

    // Deliberately create a divergent market-data image.
    wire::MdAddOrder changed;

    CHECK(wire::decode(bytes, changed) == Status::Ok);

    changed.qty = 6;

    image.reset(0);

    CHECK(image.restore(changed) == Status::Ok);

    CHECK(
        audit::inspect_state(shard, image, result) ==
        Status::Protocol
    );

    CHECK(result.resting == 1);
}

void replay_large_sweep() {
    TempDir dir;

    CHECK(dir.ok());

    const auto path = dir.file("shard-00.journal");

    const engine::SymbolConfig symbol{
        core::SymbolId{1},
        core::Price{900},
        256
    };

    engine::ShardConfig config;

    config.symbols =
        std::span{&symbol, std::size_t{1}};

    config.order_capacity = 512;
    config.cancel_on_disconnect = true;

    const auto fingerprint =
        journal::fingerprint(config);

    audit::ReplayAudit result;

    CHECK(
        audit::replay_twice(
            path.c_str(),
            config,
            fingerprint,
            result
        ) == Status::NotFound
    );

    journal::Writer writer;

    CHECK(
        writer.open(
            path.c_str(),
            config.shard,
            fingerprint
        ) == Status::Ok
    );

    for (std::uint64_t i = 1; i <= 300; ++i) {
        append(
            writer,
            i,
            core::Side::Sell,
            1000,
            2,
            1
        );
    }

    // One command produces 300 market events
    // and 601 execution-related reports.
    append(
        writer,
        301,
        core::Side::Buy,
        1000,
        599,
        2
    );

    append(
        writer,
        302,
        core::Side::Buy,
        990,
        3,
        2
    );

    append(
        writer,
        303,
        core::Side::Buy,
        990,
        4,
        3
    );

    CHECK(writer.sync() == Status::Ok);

    writer.close();

    CHECK(
        audit::replay_twice(
            path.c_str(),
            config,
            fingerprint,
            result
        ) == Status::Ok
    );

    CHECK(result.commands == 303);
    CHECK(result.trades == 300);
    CHECK(result.events == 602);
    CHECK(result.reports == 903);
    CHECK(result.state.resting == 3);

    audit::ReplayAudit again;

    CHECK(
        audit::replay_twice(
            path.c_str(),
            config,
            fingerprint,
            again
        ) == Status::Ok
    );

    CHECK(again == result);

    // Refuse a configuration mismatch.
    CHECK(
        audit::replay_twice(
            path.c_str(),
            config,
            fingerprint ^ 1U,
            again
        ) == Status::InvalidArgument
    );

    CHECK(again == result);

    CHECK(
        writer.open(
            path.c_str(),
            config.shard,
            fingerprint
        ) == Status::Ok
    );

    engine::JournalEntry close;

    close.sequence = 304;
    close.timestamp_ns = 404;

    close.command = engine::make_session_closed(
        core::SessionId{3}
    );

    CHECK(writer.append(close) == Status::Ok);
    CHECK(writer.sync() == Status::Ok);

    writer.close();

    CHECK(
        audit::replay_twice(
            path.c_str(),
            config,
            fingerprint,
            again
        ) == Status::Ok
    );

    CHECK(again.commands == 304);
    CHECK(again.state.resting == 2);

    CHECK(
        again.state.digest != result.state.digest
    );

    CHECK(
        again.report_digest != result.report_digest
    );

    CHECK(
        again.market_digest != result.market_digest
    );

    // Closing a session does not issue a client order id.
    CHECK(
        again.client_digest == result.client_digest
    );

    // Deliberately damage only the temporary test journal.
    const int fd = ::open(
        path.c_str(),
        O_WRONLY | O_APPEND | O_CLOEXEC
    );

    CHECK(fd >= 0);
    CHECK(::write(fd, "x", 1) == 1);
    CHECK(::close(fd) == 0);

    CHECK(
        audit::replay_twice(
            path.c_str(),
            config,
            fingerprint,
            again
        ) == Status::Protocol
    );

    CHECK(again.commands == 304);
}

}  // namespace

int main() {
    image_mismatch();
    replay_large_sweep();

    std::puts(
        "PASS: deterministic replay, large sweep, "
        "FIFO, image and strict journal"
    );

    return 0;
}
