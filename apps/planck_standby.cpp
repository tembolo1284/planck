// planck-standby: follow a venue and keep a copy of its journal.

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string_view>

#include <sys/stat.h>

#include "planck/core/status.hpp"
#include "planck/core/types.hpp"
#include "planck/net/socket.hpp"
#include "planck/replication/receiver.hpp"
#include "planck/sys/clock.hpp"
#include "support.hpp"
#include "venue_identity.hpp"

namespace {

using planck::core::ok;
using planck::core::Status;
namespace apps = planck::apps;
namespace core = planck::core;
namespace net = planck::net;
namespace replication = planck::replication;
namespace sys = planck::sys;

constexpr char kUsage[] =
    "planck-standby: follow a planck venue and keep a copy of its journal\n"
    "\n"
    "  --primary ADDRESS:PORT   the venue's --replicate address\n"
    "  --journal DIR            where to keep the copy. Made if it is not there.\n"
    "  --journal-sync MS        have what arrives on disk within this long. 0 syncs\n"
    "                           every batch as it arrives                    (10)\n"
    "  --stats SECONDS          say how far it has got this often. 0: never   (5)\n"
    "  --allow-unmanaged        follow a venue started without --identity\n"
    "\n"
    "The files it writes are the primary's, byte for byte, as far as they go, and so\n"
    "is venue.identity if the primary has one. To take over from a primary that is\n"
    "gone: stop this, and start planckd with the same options as the primary and\n"
    "--journal DIR. With an identity that is --identity resume, which makes the venue\n"
    "the next generation of the same history.\n"
    "\n"
    "A copy follows one history. It will not follow another, nor an earlier\n"
    "generation than it has followed, nor that generation under another epoch.\n"
    "\n"
    "Exit status: 0 when stopped by a signal, 3 if this copy and the primary are not\n"
    "the same history or the primary is not one to follow, in which case nothing here\n"
    "is changed.\n";

void explain(replication::Verdict why, std::uint16_t shard) noexcept {
    const std::string_view name = replication::to_string(why);
    std::fprintf(stderr, "planck-standby: REFUSED: %.*s, shard %u\n",
                 static_cast<int>(name.size()), name.data(), shard);
    switch (why) {
        case replication::Verdict::Ahead:
            std::fprintf(stderr,
                         "planck-standby: this copy holds records the primary does not. The "
                         "primary lost the end of its journal, and this is now the better "
                         "copy. Nothing here was changed. To keep it, promote this standby. "
                         "To follow that primary all the same, start again with an empty "
                         "--journal directory.\n");
            break;
        case replication::Verdict::Diverged:
            std::fprintf(stderr,
                         "planck-standby: this copy and the primary's journal are different "
                         "histories. Nothing here was changed. Decide which to keep. To "
                         "follow that primary, start again with an empty --journal "
                         "directory.\n");
            break;
        case replication::Verdict::UnknownShard:
            std::fprintf(stderr, "planck-standby: the primary's shards are not the ones this "
                                 "copy was made from. It is another venue.\n");
            break;
        case replication::Verdict::BadVersion:
            std::fprintf(stderr, "planck-standby: the primary speaks another version of the "
                                 "replication protocol. Use the same build for both.\n");
            break;
        case replication::Verdict::WrongHistory:
            std::fprintf(stderr,
                         "planck-standby: this copy and the primary are not one history. "
                         "Either they have different identities, or one has an identity and "
                         "the other none, or the files here were written without one. "
                         "Nothing here was changed. To follow that primary, start again "
                         "with an empty --journal directory.\n");
            break;
        case replication::Verdict::Stale:
            std::fprintf(stderr,
                         "planck-standby: the primary is an earlier generation than this "
                         "copy has followed. It is a venue that was replaced, and it should "
                         "not be trading. Nothing here was changed.\n");
            break;
        case replication::Verdict::Twin:
            std::fprintf(stderr,
                         "planck-standby: the primary is the generation this copy follows, "
                         "under another epoch. Two venues were started from one copy of the "
                         "files, and nothing on the link says which is the rightful one. "
                         "Nothing here was changed.\n");
            break;
        case replication::Verdict::Unmanaged:
            std::fprintf(stderr,
                         "planck-standby: the primary was started without --identity. "
                         "Nothing would tell this copy from another venue's. To follow it "
                         "all the same, give --allow-unmanaged.\n");
            break;
        case replication::Verdict::Go:
            break;
    }
}

void report(const replication::Receiver& receiver, const char* what) noexcept {
    for (std::size_t i = 0; i < receiver.shards(); ++i) {
        std::printf("%s shard=%u written=%llu synced=%llu\n", what, receiver.shard_id(i),
                    static_cast<unsigned long long>(receiver.written(i)),
                    static_cast<unsigned long long>(receiver.synced(i)));
    }
}

// Which venue the copy follows, in planckd's own words.
void say_which(const replication::Receiver& receiver, const char* what) noexcept {
    const planck::wire::Following& follows = receiver.follows();
    if (follows.venue.managed()) {
        std::printf("%s %s\n", what,
                    apps::format_venue(follows.venue, follows.epoch).c_str());
    }
}

int run(net::Endpoint primary, std::string_view directory, std::uint32_t sync_ms,
        std::uint32_t stats_seconds, bool allow_unmanaged) noexcept {
    // Held until the receiver has stopped writing. It is also where the
    // primary's identity is kept.
    planck::journal::IdentityStore ownership;
    if (!apps::open_journal("planck-standby", directory.data(),
                            planck::journal::IdentityMode::Standby, 0, ownership)) {
        return 1;
    }
    replication::ReceiverConfig config;
    config.primary = primary;
    config.directory = directory;
    config.identity = &ownership;
    config.allow_unmanaged = allow_unmanaged;
    config.sync_interval = core::Nanos{std::uint64_t{sync_ms} * 1'000'000};
    // Too big for the stack.
    const std::unique_ptr<replication::Receiver> receiver{new replication::Receiver};
    if (const Status status = receiver->init(config); !ok(status)) {
        const std::string_view reason = core::to_string(status);
        std::fprintf(stderr, "planck-standby: cannot start: %.*s\n",
                     static_cast<int>(reason.size()), reason.data());
        return 1;
    }
    std::printf("standby of %s, journal in %.*s, synced within %u ms\n",
                apps::format_endpoint(primary).c_str(), static_cast<int>(directory.size()),
                directory.data(), sync_ms);
    say_which(*receiver, "this copy follows");

    const std::atomic<bool>& stop = apps::stop_on_signal();
    const timespec nap{.tv_sec = 0, .tv_nsec = 100'000};
    constexpr std::uint64_t kSecond = 1'000'000'000;
    std::uint64_t next_report = sys::monotonic_now().raw() + stats_seconds * kSecond;
    bool following = false;
    while (!stop.load(std::memory_order_relaxed) && !receiver->refused()) {
        if (receiver->poll() == 0) {
            static_cast<void>(::nanosleep(&nap, nullptr));
        }
        if (receiver->following() != following) {
            following = receiver->following();
            if (following) {
                say_which(*receiver, "primary");
                report(*receiver, "following from");
            } else {
                std::printf("lost the primary. Trying again\n");
            }
        }
        if (stats_seconds != 0 && sys::monotonic_now().raw() >= next_report) {
            report(*receiver, "standby");
            next_report += stats_seconds * kSecond;
        }
    }
    if (receiver->refused()) {
        explain(receiver->why(), receiver->refused_shard());
        return 3;
    }
    receiver->finish();
    report(*receiver, "left at");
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
    net::Endpoint primary{};
    std::string_view directory{};
    std::uint32_t sync_ms = 10;
    std::uint32_t stats_seconds = 5;
    const bool allow_unmanaged = args.flag("--allow-unmanaged");
    if (!args.endpoint("--primary", primary) || !args.text("--journal", directory) ||
        !args.number<std::uint32_t>("--journal-sync", sync_ms, 0, 60'000) ||
        !args.number<std::uint32_t>("--stats", stats_seconds, 0, 86'400) || !args.finish()) {
        return 2;
    }
    if (primary.port == 0 || directory.empty()) {
        std::fprintf(stderr, "planck-standby: needs --primary and --journal\n");
        return 2;
    }
    return run(primary, directory, sync_ms, stats_seconds, allow_unmanaged);
}
