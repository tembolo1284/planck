#include <array>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <new>
#include <string_view>

#include <sys/stat.h>

#include "planck/audit/replay.hpp"
#include "planck/core/bits.hpp"
#include "planck/instrument/catalog.hpp"
#include "planck/journal/format.hpp"
#include "planck/journal/identity.hpp"
#include "support.hpp"

namespace {

using namespace planck;
using core::Status;
using core::ok;

constexpr char kUsage[] =
    "planck-state-audit --journal DIR --shards N --symbols N --orders N\n"
    "    [--instruments FILE | --band-low TICKS --band-ticks N]\n"
    "Use the exact matching configuration from stopped managed planckd.\n"
    "Replays twice without modifying any journal or identity.\n";

struct Options {
    std::string_view directory;
    std::string_view instruments;

    std::uint32_t shards = 0;
    std::uint32_t symbols = 0;
    std::uint32_t orders = 0;

    std::int32_t low = 0;
    std::uint32_t ticks = 1U << 16;
};

bool parse(
    apps::Args& args,
    Options& o
) noexcept {
    return args.text("--journal", o.directory) &&
        args.text("--instruments", o.instruments) &&
        args.number<std::uint32_t>(
            "--shards", o.shards, 1, core::kMaxShards
        ) &&
        args.number<std::uint32_t>(
            "--symbols", o.symbols, 1, core::kMaxSymbols - 1
        ) &&
        args.number<std::uint32_t>(
            "--orders", o.orders, 1, book::OrderStore::kMaxCapacity
        ) &&
        args.number<std::int32_t>(
            "--band-low", o.low, -(1 << 30), 1 << 30
        ) &&
        args.number<std::uint32_t>(
            "--band-ticks",
            o.ticks,
            book::OrderBook::kMinBandTicks,
            book::OrderBook::kMaxBandTicks
        ) &&
        args.finish() &&
        !o.directory.empty() &&
        o.shards != 0 &&
        o.orders != 0 &&
        o.symbols >= o.shards &&
        core::is_pow2(o.ticks) &&
        (o.instruments.data() == nullptr ||
         (!o.instruments.empty() &&
          o.low == 0 &&
          o.ticks == (1U << 16)));
}

Status check_files(const Options& o) noexcept {
    for (std::size_t i = 0; i < core::kMaxShards; ++i) {
        journal::Path path;

        const auto status = journal::shard_path(
            o.directory,
            core::ShardId{static_cast<std::uint8_t>(i)},
            path
        );

        if (!ok(status)) {
            return status;
        }

        struct stat info{};

        if (::lstat(path.c_str(), &info) != 0) {
            if (errno != ENOENT) {
                return Status::Io;
            }

            if (i < o.shards) {
                return Status::NotFound;
            }
        } else if (i >= o.shards ||
                   !S_ISREG(info.st_mode)) {
            return Status::Protocol;
        }
    }

    return Status::Ok;
}

void print(
    std::size_t shard,
    const audit::ReplayAudit& a
) noexcept {
    std::printf(
        "shard=%zu commands=%llu reports=%llu "
        "events=%llu trades=%llu resting=%u\n",
        shard,
        static_cast<unsigned long long>(a.commands),
        static_cast<unsigned long long>(a.reports),
        static_cast<unsigned long long>(a.events),
        static_cast<unsigned long long>(a.trades),
        a.state.resting
    );

    std::printf(
        "shard=%zu command=%016llx state=%016llx "
        "reports=%016llx market=%016llx clients=%016llx\n",
        shard,
        static_cast<unsigned long long>(a.command_digest),
        static_cast<unsigned long long>(a.state.digest),
        static_cast<unsigned long long>(a.report_digest),
        static_cast<unsigned long long>(a.market_digest),
        static_cast<unsigned long long>(a.client_digest)
    );
}

Status run(const Options& o) noexcept {
    journal::IdentityStore lock;

    Status status = lock.begin(
        o.directory.data(),
        journal::IdentityMode::InspectExisting
    );

    if (!ok(status)) {
        return status;
    }

    status = check_files(o);

    if (!ok(status)) {
        return status;
    }

    std::unique_ptr<instrument::Catalog> catalog;

    if (!o.instruments.empty()) {
        catalog.reset(
            new (std::nothrow) instrument::Catalog
        );

        if (!catalog) {
            return Status::Capacity;
        }

        status = catalog->load_file(
            o.instruments.data()
        );

        if (!ok(status)) {
            return status;
        }

        if (catalog->size() != o.symbols) {
            return Status::InvalidArgument;
        }
    }

    const auto id = lock.identity();

    std::printf(
        "audit_version=%u history=%016llx%016llx generation=%llu\n",
        audit::kAuditVersion,
        static_cast<unsigned long long>(id.history.high),
        static_cast<unsigned long long>(id.history.low),
        static_cast<unsigned long long>(id.generation)
    );

    std::array<
        engine::SymbolConfig,
        core::kMaxSymbols
    > symbols{};

    for (std::uint32_t i = 0; i < o.shards; ++i) {
        std::size_t count = 0;

        for (std::uint32_t n = 1; n <= o.symbols; ++n) {
            if (n % o.shards != i) {
                continue;
            }

            const core::SymbolId symbol{
                static_cast<std::uint16_t>(n)
            };

            const auto* spec =
                catalog
                    ? catalog->find(symbol)
                    : nullptr;

            if (catalog && spec == nullptr) {
                return Status::Protocol;
            }

            symbols[count++] = engine::SymbolConfig{
                .symbol = symbol,
                .band_low = spec
                    ? spec->band_low
                    : core::Price{o.low},
                .band_ticks = spec
                    ? spec->band_ticks
                    : o.ticks
            };
        }

        engine::ShardConfig config;

        config.shard = core::ShardId{
            static_cast<std::uint8_t>(i)
        };

        config.symbols =
            std::span{symbols}.first(count);

        config.order_capacity = o.orders;

        config.cancel_on_disconnect = true;

        const auto fingerprint =
            instrument::bind_fingerprint(
                journal::fingerprint(config),
                catalog
                    ? catalog->fingerprint()
                    : 0
            );

        journal::Path path;

        status = journal::shard_path(
            o.directory,
            config.shard,
            path
        );

        if (!ok(status)) {
            return status;
        }

        audit::ReplayAudit result;

        status = audit::replay_twice(
            path.c_str(),
            config,
            fingerprint,
            result
        );

        if (!ok(status)) {
            std::fprintf(
                stderr,
                "audit failed on shard %u\n",
                i
            );

            return status;
        }

        print(i, result);
    }

    std::puts("state audit verified");

    return Status::Ok;
}

}  // namespace

int main(int argc, char** argv) {
    planck::apps::Args args(argc, argv);

    if (args.flag("--help")) {
        std::fputs(kUsage, stdout);
        return 0;
    }

    Options options;

    if (!parse(args, options)) {
        std::fputs(kUsage, stderr);
        return 2;
    }

    const auto status = run(options);

    if (!planck::core::ok(status)) {
        const auto reason =
            planck::core::to_string(status);

        std::fprintf(
            stderr,
            "planck-state-audit: refused: %.*s\n",
            static_cast<int>(reason.size()),
            reason.data()
        );

        return 1;
    }

    return 0;
}
