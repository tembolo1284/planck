#include <cstdio>
#include <string_view>

#include "planck/journal/checkpoint_store.hpp"
#include "support.hpp"

namespace {

constexpr char kUsage[] =
    "Usage:\n"
    "  planck-checkpoint --capture --journal DIR --shards N\n"
    "  planck-checkpoint --verify --journal DIR\n"
    "Only for stopped, managed venues. "
    "No journal is repaired or truncated.\n";

void print_report(
    const planck::journal::CheckpointReport& report
) noexcept {
    const auto& baseline = report.checkpoint;

    std::printf(
        "history=%016llx%016llx "
        "checkpoint_generation=%llu "
        "current_generation=%llu\n",
        static_cast<unsigned long long>(
            baseline.identity.history.high
        ),
        static_cast<unsigned long long>(
            baseline.identity.history.low
        ),
        static_cast<unsigned long long>(
            baseline.identity.generation
        ),
        static_cast<unsigned long long>(
            report.current.generation
        )
    );

    for (std::size_t i = 0;
         i < baseline.shards;
         ++i) {
        const auto& prefix = baseline.prefix[i];
        const auto& latest = report.latest[i];

        std::printf(
            "shard=%zu "
            "checkpoint_sequence=%llu "
            "current_sequence=%llu "
            "appended=%llu "
            "prefix_digest=%016llx "
            "configuration=%016llx\n",
            i,
            static_cast<unsigned long long>(
                prefix.sequence
            ),
            static_cast<unsigned long long>(
                latest.sequence
            ),
            static_cast<unsigned long long>(
                latest.sequence - prefix.sequence
            ),
            static_cast<unsigned long long>(
                prefix.digest
            ),
            static_cast<unsigned long long>(
                prefix.fingerprint
            )
        );
    }
}

}  // namespace

int main(int argc, char** argv) {
    planck::apps::Args args(argc, argv);

    if (args.flag("--help")) {
        std::fputs(kUsage, stdout);
        return 0;
    }

    const bool capture = args.flag("--capture");
    const bool verify = args.flag("--verify");

    std::string_view directory;
    std::uint32_t shards = 0;

    if (!args.text("--journal", directory) ||
        (capture &&
         !args.number(
             "--shards",
             shards,
             std::uint32_t{1},
             static_cast<std::uint32_t>(
                 planck::core::kMaxShards
             )
         )) ||
        !args.finish() ||
        capture == verify ||
        directory.empty() ||
        (capture && shards == 0)) {
        std::fputs(kUsage, stderr);
        return 2;
    }

    planck::journal::CheckpointReport report;

    const auto status =
        capture
            ? planck::journal::capture_checkpoint(
                directory.data(),
                shards,
                report
            )
            : planck::journal::verify_checkpoint(
                directory.data(),
                report
            );

    if (!planck::core::ok(status)) {
        const auto reason =
            planck::core::to_string(status);

        std::fprintf(
            stderr,
            "planck-checkpoint: refused: %.*s\n",
            static_cast<int>(reason.size()),
            reason.data()
        );

        return 1;
    }

    print_report(report);

    std::puts(
        capture
            ? "checkpoint captured"
            : "checkpoint verified"
    );

    return 0;
}
