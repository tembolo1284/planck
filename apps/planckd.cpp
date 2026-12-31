#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <memory>
#include <string_view>
#include <thread>

#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>

#include "planck/core/bits.hpp"
#include "planck/core/hint.hpp"
#include "planck/engine/shard.hpp"
#include "planck/feed/publisher.hpp"
#include "planck/recovery/service.hpp"
#include "planck/replication/sender.hpp"
#include "planck/gateway/gateway.hpp"
#include "planck/journal/recorder.hpp"
#include "planck/journal/replay.hpp"
#include "planck/perf/histogram.hpp"
#include "planck/sys/clock.hpp"
#include "planck/sys/cpu.hpp"
#include "planck/sys/memory.hpp"
#include "support.hpp"
#include "venue_identity.hpp"
#include "planck/instrument/catalog.hpp"
#include "planck/journal/reader.hpp"

namespace {

using planck::core::ok;
using planck::core::Status;
namespace apps = planck::apps;
namespace core = planck::core;
namespace engine = planck::engine;
namespace feed = planck::feed;
namespace gateway = planck::gateway;
namespace journal = planck::journal;
namespace net = planck::net;
namespace sys = planck::sys;

constexpr char kUsage[] =
    "planckd: a limit order matching venue\n"
    "\n"
    "  --listen ADDRESS:PORT      order entry, TCP            (0.0.0.0:9000)\n"
    "  --feed ADDRESS:PORT        market data, UDP. Shard N   (239.255.42.1:30001)\n"
    "                             sends to PORT + N. A multicast group or a plain address.\n"
    "  --retransmit ADDRESS:PORT  feed retransmit requests    (0.0.0.0:30000)\n"
    "  --replicate ADDRESS:PORT   let a standby (planck-standby) connect here and be\n"
    "                             sent the journal as it is written. Needs --journal.\n"
    "  --wait-for-standby received|disk\n"
    "                             tell nobody what a command did until the standby\n"
    "                             has it: in its file, or forced to its disk as\n"
    "                             well. Needs --replicate. Without a standby that\n"
    "                             keeps up, nobody is told anything.\n"
    "  --standby-patience MS      with --wait-for-standby: after commands have waited\n"
    "                             this long for the standby, go on without it until\n"
    "                             it has caught up. 0: never, and then\n"
    "                             --stall-limit stops the venue instead      (0)\n"
    "  --stall-limit MS           stop the venue if a shard cannot hand over its\n"
    "                             output, or the journal's disk does not answer,\n"
    "                             for this long. 0: wait for ever       (10000)\n"
    "  --recovery ADDRESS:PORT    feed recovery, TCP: the books as a snapshot, and\n"
    "                             messages missed, for a subscriber that has lost\n"
    "                             its place. Without this there is none.\n"
    "  --shards N                 matching threads, 1 to 16   (1)\n"
    "  --symbols N                symbols traded, ids 1 to N  (8)\n"
    "                             Symbol S trades on shard S mod N.\n"
    "  --band-low TICKS           lowest price accepted       (0)\n"
    "  --band-ticks N             prices per symbol, a power of two (65536)\n"
    "  --orders N                 resting orders per shard    (1048576)\n"
    "  --clients FILE             who may log in: one 'CLIENT_ID TOKEN' per line.\n"
    "                             Without this anyone may, as any client id.\n"
    "  --journal DIRECTORY        record every command here, and rebuild the books from\n"
    "                             it at startup. Without this a restart starts empty.\n"
    "  --identity legacy|create|resume  managed modes need --durable\n"
    "  --instruments FILE         spot catalog v1; managed journal only\n"
    "  --heartbeat MS             send a heartbeat to a client that has been sent\n"
    "                             nothing for this long. 0 never does.     (1000)\n"
    "  --idle-timeout MS          end a connection that nothing has been heard on\n"
    "                             for this long, and cancel its orders. 0 never\n"
    "                             does, and needs --heartbeat 0 as well.\n"
    "                             Otherwise longer than --heartbeat.       (5000)\n"
    "  --retain-reports N         hold each client's latest N reports, so that one\n"
    "                             that lost its connection can ask for those it\n"
    "                             missed. A power of two. 0 holds none.     (1024)\n"
    "  --retain-sessions N        how many clients can have reports held: the first\n"
    "                             N to be sent one. 48 bytes for each report. (256)\n"
    "  --journal-sync MS          longest a command may wait to reach the disk. 0 forces\n"
    "                             the disk after every write  (10, or 0 with --durable)\n"
    "  --durable                  tell nobody what a command did until it is on disk:\n"
    "                             no report to a client, nothing on the feed. Needs\n"
    "                             --journal. Every answer then waits for the disk.\n"
    "  --on-journal-failure stop|continue\n"
    "                             stop: a venue that can no longer record what it\n"
    "                             does shuts down. continue: it carries on unrecorded,\n"
    "                             and a restart loses everything since   (stop)\n"
    "  --cpus LIST                pin threads, e.g. 2-5. Shards take the first CPUs,\n"
    "                             then the gateway, the publisher and the journal.\n"
    "  --idle spin|yield|sleep    what an idle thread does    (spin with --cpus, else sleep)\n"
    "  --huge off|try|require     2 MiB pages                 (try)\n"
    "  --lock-memory              keep every page in RAM\n"
    "  --book-export FILE         write resting orders CSV after clean shutdown\n"
    "  --stats SECONDS            print counters this often, 0 for never (0)\n"
    "\n"
    "A client's resting orders are cancelled when its connection ends, however it\n"
    "ends. Every resting order is cancelled when the venue starts.\n"
    "\n"
    "Stop it with Ctrl-C or SIGTERM.\n";

enum class Idle : std::uint8_t { Spin, Yield, Sleep };

struct Options {
    net::Endpoint listen{net::kAnyAddress, apps::kDefaultOrderPort};
    net::Endpoint feed{apps::kDefaultFeedGroup, apps::kDefaultFeedPort};
    net::Endpoint retransmit{net::kAnyAddress, apps::kDefaultRetransmitPort};
    // Port 0 means no recovery service.
    net::Endpoint recovery{net::kAnyAddress, 0};
    // Port 0 means nobody may follow this venue's journal.
    net::Endpoint replicate{net::kAnyAddress, 0};
    std::uint32_t shards = 1;
    std::uint32_t symbols = 8;
    std::int32_t band_low = 0;
    std::uint32_t band_ticks = 1U << 16;
    std::uint32_t orders = 1U << 20;
    std::uint32_t stats_seconds = 0;
    sys::HugePages huge = sys::HugePages::Try;
    Idle idle = Idle::Sleep;
    bool lock_memory = false;
    bool pin = false;
    // Empty means no journal.
    std::string_view journal{};
    journal::IdentityMode identity_mode = journal::IdentityMode::Legacy;
    // The name of this start, on every surface: the gateway gives it at
    // login, the publisher puts it in every datagram and the recovery
    // service at the head of every answer. A managed venue's comes from
    // its identity. An unmanaged one makes one up before any thread starts.
    std::uint64_t identity_epoch = 0;
    // The history and generation in venue.identity, for the same three.
    // All zero for an unmanaged venue.
    planck::wire::VenueId venue{};
    std::string_view instruments{};
    const planck::instrument::Catalog* catalog = nullptr;
    static constexpr std::uint32_t kNotGiven = 0xFFFF'FFFF;
    std::uint32_t journal_sync_ms = kNotGiven;
    bool durable = false;
    bool stop_on_journal_failure = true;
    std::uint32_t heartbeat_ms = 1000;
    std::uint32_t idle_timeout_ms = 5000;
    std::uint32_t stall_limit_ms = 10'000;
    planck::replication::WaitFor wait_for_standby = planck::replication::WaitFor::Nothing;
    std::uint32_t standby_patience_ms = 0;
    std::uint32_t retain_reports = 1024;
    std::uint32_t retain_sessions = 256;
    // Empty means anyone may log in.
    std::string_view clients{};
    std::string_view book_export{};
    // One CPU per thread when pinning: shards, then gateway, publisher and
    // journal recorder.
    std::array<std::size_t, core::kMaxShards + 3> cpus{};

    [[nodiscard]] bool journaling() const noexcept { return !journal.empty(); }
    [[nodiscard]] bool restricted() const noexcept { return !clients.empty(); }
    [[nodiscard]] bool recovering() const noexcept { return recovery.port != 0; }
    [[nodiscard]] bool replicating() const noexcept { return replicate.port != 0; }
    [[nodiscard]] bool waiting_for_standby() const noexcept {
        return wait_for_standby != planck::replication::WaitFor::Nothing;
    }
    // Reports and market data are held back until something says they
    // may go: the disk, the standby, or both.
    [[nodiscard]] bool holding() const noexcept { return durable || waiting_for_standby(); }
};

// A counter one thread writes and another reads. The components keep plain
// counters for speed. Their own thread copies them here now and then, so
// the main thread can print them without racing.
struct Counter {
    std::atomic<std::uint64_t> value{0};
    void set(std::uint64_t v) noexcept { value.store(v, std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t get() const noexcept {
        return value.load(std::memory_order_relaxed);
    }
};

enum class State : int { Starting = 0, Running = 1, Failed = -1 };

// What every thread reports back to main.
struct Lifecycle {
    std::atomic<State> state{State::Starting};
    // Valid once state is Failed.
    Status error = Status::Ok;
};

struct ShardRuntime {
    engine::Shard shard;
    Lifecycle life;
    // Rebuilding from the journal, which comes after life reaches Running.
    Lifecycle recovery;
    // Valid once recovery is Running.
    journal::ReplayResult replayed{};
    // By session id, the highest client order id in this shard's journal.
    // Written by the shard's thread before recovery reaches Running.
    std::array<std::uint64_t, gateway::Gateway::kMaxSessionId + 1> order_ids{};
    // What this shard told its clients before the venue last stopped, as
    // its journal has it. Filled by the shard's thread before recovery
    // reaches Running, read and then let go by the gateway's.
    engine::ReplayedReports told;
    std::thread thread;
    // The shard left with its last command unfinished (F-48). Written by
    // the shard's thread as it leaves, read by main once it has joined it.
    bool unfinished = false;
    Counter commands, accepted, rejected, trades, cancels, cancel_rejects, stalls, resting,
        disconnect_cancels;

    void publish_stats() noexcept {
        const engine::ShardStats& s = shard.stats();
        commands.set(s.commands);
        accepted.set(s.accepted);
        rejected.set(s.rejected);
        trades.set(s.trades);
        cancels.set(s.cancels);
        cancel_rejects.set(s.cancel_rejects);
        stalls.set(s.stalls);
        disconnect_cancels.set(s.disconnect_cancels);
        resting.set(shard.store().in_use());
    }
};

struct GatewayRuntime {
    gateway::Gateway gateway;
    Lifecycle life;
    std::thread thread;
    // Valid once state is Running.
    net::Endpoint endpoint{};
    Counter sessions, connections, logins, messages_in, rejected, busy, reports_out,
        reports_unsent, protocol_errors, slow_consumers, bad_credentials, session_closes,
        heartbeats_out, idle_timeouts, login_timeouts, reports_rebuilt, reports_recovered, recoveries,
        recovery_gaps, duplicate_orders, durable_waits;
    // Logins refused because the client knows of another venue on this
    // history: a later generation, or this one under another epoch. The
    // main thread warns the operator when either moves.
    Counter stale_venue, stale_venue_generation, twin_venue;

    // Time from a request coming off the socket to its report being picked
    // up to send, in counter ticks. Only the gateway thread touches it.
    planck::perf::Histogram latency;
    sys::TscClock clock;
    std::uint64_t last_summary_tsc = 0;
    Counter latency_count, latency_p50, latency_p99, latency_p999, latency_max;

    // Working out percentiles walks the whole histogram, so do it a few
    // times a second and no more.
    void publish_latency() noexcept {
        const std::uint64_t now = sys::tsc_now();
        if ((now - last_summary_tsc) < (clock.ticks_per_second() / 4)) {
            return;
        }
        last_summary_tsc = now;
        const planck::perf::Summary summary = latency.summary();
        latency_count.set(summary.count);
        latency_p50.set(clock.to_nanos(summary.p50).raw());
        latency_p99.set(clock.to_nanos(summary.p99).raw());
        latency_p999.set(clock.to_nanos(summary.p999).raw());
        latency_max.set(clock.to_nanos(summary.max).raw());
    }

    void publish_stats() noexcept {
        publish_latency();
        const gateway::GatewayStats& s = gateway.stats();
        sessions.set(gateway.active_sessions());
        connections.set(s.connections);
        logins.set(s.logins);
        messages_in.set(s.messages_in);
        rejected.set(s.rejected);
        busy.set(s.busy);
        reports_out.set(s.reports_out);
        reports_unsent.set(s.reports_unsent);
        reports_recovered.set(s.reports_recovered);
        reports_rebuilt.set(s.reports_rebuilt);
        recoveries.set(s.recoveries);
        recovery_gaps.set(s.recovery_gaps);
        duplicate_orders.set(s.duplicate_orders);
        durable_waits.set(s.durable_waits);
        protocol_errors.set(s.protocol_errors);
        slow_consumers.set(s.slow_consumers);
        bad_credentials.set(s.bad_credentials);
        session_closes.set(s.session_closes);
        heartbeats_out.set(s.heartbeats_out);
        idle_timeouts.set(s.idle_timeouts);
        login_timeouts.set(s.login_timeouts);
        stale_venue_generation.set(s.stale_venue_generation);
        stale_venue.set(s.stale_venue);
        twin_venue.set(s.twin_venue);
    }
};

struct PublisherRuntime {
    feed::Publisher publisher;
    Lifecycle life;
    std::thread thread;
    net::Endpoint endpoint{};
    Counter messages, datagrams, heartbeats, send_failures, retransmit_requests,
        retransmitted_messages, retransmit_refused, retransmit_limited, tee_dropped;

    void publish_stats() noexcept {
        const feed::PublisherStats& s = publisher.stats();
        messages.set(s.messages);
        datagrams.set(s.datagrams);
        heartbeats.set(s.heartbeats);
        send_failures.set(s.send_failures);
        retransmit_requests.set(s.retransmit_requests);
        retransmitted_messages.set(s.retransmitted_messages);
        retransmit_refused.set(s.retransmit_refused);
        retransmit_limited.set(s.retransmit_limited);
        tee_dropped.set(s.tee_dropped);
    }
};

struct RecoveryRuntime {
    planck::recovery::Service service;
    Lifecycle life;
    std::thread thread;
    net::Endpoint endpoint{};
    Counter messages, streams_lost, connections, open, refused, snapshot_requests,
        snapshots_made, replay_requests, replayed_messages, rejected, protocol_errors, timeouts,
        overruns, bytes_out;

    void publish_stats() noexcept {
        const planck::recovery::ServiceStats& s = service.stats();
        std::uint64_t all_rejected = 0;
        for (const std::uint64_t count : s.rejected) {
            all_rejected += count;
        }
        messages.set(s.messages);
        streams_lost.set(s.streams_lost);
        connections.set(s.connections);
        open.set(service.connections());
        refused.set(s.connections_refused);
        snapshot_requests.set(s.snapshot_requests);
        snapshots_made.set(s.snapshots_made);
        replay_requests.set(s.replay_requests);
        replayed_messages.set(s.replayed_messages);
        rejected.set(all_rejected);
        protocol_errors.set(s.protocol_errors);
        timeouts.set(s.timeouts);
        overruns.set(s.replay_overruns);
        bytes_out.set(s.bytes_out);
    }
};

struct ReplicationRuntime {
    planck::replication::Sender sender;
    Lifecycle life;
    std::thread thread;
    net::Endpoint endpoint{};
    Counter following, connections, refused, records, bytes, timeouts, protocol_errors, turned_away;
    Counter went_alone, rejoined;
    // What standbys have said of this venue: the generation of one that
    // replaced it, and how many follow its generation under another epoch.
    Counter outranked_by, twins;

    void publish_stats() noexcept {
        const planck::replication::SenderStats& s = sender.stats();
        std::uint64_t told_no = 0;
        for (std::size_t i = 1; i < s.verdicts.size(); ++i) {
            told_no += s.verdicts[i];
        }
        following.set(sender.following() ? 1 : 0);
        connections.set(s.connections);
        refused.set(s.refused);
        records.set(s.records);
        bytes.set(s.bytes);
        timeouts.set(s.timeouts);
        protocol_errors.set(s.protocol_errors);
        turned_away.set(told_no);
        went_alone.set(s.went_alone);
        rejoined.set(s.rejoined);
        outranked_by.set(s.outranked_by);
        twins.set(s.verdicts[std::to_underlying(planck::replication::Verdict::Twin)]);
    }
};

struct JournalRuntime {
    journal::Recorder recorder;
    Lifecycle life;
    std::thread thread;
    Counter records, bytes, syncs, discarded, failed;
    // How long records waited to be safe on disk, and how long a sync took.
    Counter durable_count, durable_p50, durable_p99, durable_p999, durable_max;
    Counter sync_p50, sync_p99, sync_max;
    std::uint64_t last_summary_ns = 0;

    void publish_stats() noexcept {
        const journal::RecorderStats& s = recorder.stats();
        records.set(s.records);
        bytes.set(s.bytes);
        syncs.set(s.syncs);
        discarded.set(s.discarded);
        failed.set(recorder.failed() ? 1 : 0);
        publish_times(false);
    }

    // Working out percentiles walks two histograms, so a few times a second
    // and no more, unless told that this is the last chance.
    void publish_times(bool now) noexcept {
        const std::uint64_t time = sys::monotonic_now().raw();
        if (!now && (time - last_summary_ns) < 250'000'000) {
            return;
        }
        last_summary_ns = time;
        const planck::perf::Summary durable = recorder.durable_times().summary();
        durable_count.set(durable.count);
        durable_p50.set(durable.p50);
        durable_p99.set(durable.p99);
        durable_p999.set(durable.p999);
        durable_max.set(durable.max);
        const planck::perf::Summary sync = recorder.sync_times().summary();
        sync_p50.set(sync.p50);
        sync_p99.set(sync.p99);
        sync_max.set(sync.max);
    }
};

// Everything the process owns. Built once at startup and never moved: the
// threads hold pointers into it.
struct Venue {
    std::array<ShardRuntime, core::kMaxShards> shards;
    GatewayRuntime gateway;
    PublisherRuntime publisher;
    RecoveryRuntime recovery;
    ReplicationRuntime replication;
    JournalRuntime journal;
    // Written by each shard's thread before its life reaches Running.
    std::array<std::uint64_t, core::kMaxShards> fingerprints{};
    // By session id, the highest client order id in any journal. Put
    // together by the gateway's thread from what each shard found.
    std::array<std::uint64_t, gateway::Gateway::kMaxSessionId + 1> order_ids{};
    // Set by main once the publisher is up and can take replayed market data.
    std::atomic<bool> replay_go{false};

    std::array<engine::Shard*, core::kMaxShards> shard_pointers{};
    std::array<engine::SymbolConfig, core::kMaxSymbols> symbols{};
    std::array<gateway::Route, core::kMaxSymbols> routes{};
    std::array<net::Endpoint, core::kMaxShards> destinations{};
    // Where the publisher copies each stream for the recovery service. Set
    // by main once that service is up, before the publisher starts.
    std::array<feed::Tee*, core::kMaxShards> tees{};
    // Loaded by main before any thread starts, and read-only from then on.
    gateway::Credentials credentials;

    // Matching stops first. The gateway and the publisher keep running until
    // the shards have gone, so nothing a shard produced is left behind.
    std::atomic<bool> stop_shards{false};
    std::atomic<bool> stop_io{false};
    // The recorder goes last, after the shards have nothing more to say.
    std::atomic<bool> stop_journal{false};
};

void idle_once(Idle idle) noexcept {
    switch (idle) {
        case Idle::Spin:
            core::cpu_relax();
            break;
        case Idle::Yield:
            static_cast<void>(::sched_yield());
            break;
        case Idle::Sleep: {
            const timespec nap{.tv_sec = 0, .tv_nsec = 50'000};
            static_cast<void>(::nanosleep(&nap, nullptr));
            break;
        }
    }
}

// The body of every thread once its component is up: poll until told to
// stop, then poll a little longer to empty what is still in flight.
template <typename Runtime, typename Poll>
void drive(Runtime& runtime, const std::atomic<bool>& stop, Idle idle, Poll poll) noexcept {
    constexpr std::uint64_t kStatsEvery = 1024;
    constexpr int kMaxDrainPasses = 100'000;

    std::uint64_t passes = 0;
    while (!stop.load(std::memory_order_relaxed)) {
        if (poll() == 0) {
            idle_once(idle);
        }
        ++passes;
        if ((passes % kStatsEvery) == 0) {
            runtime.publish_stats();
        }
    }
    for (int pass = 0; pass < kMaxDrainPasses && poll() != 0; ++pass) {
    }
    runtime.publish_stats();
}

// How long a stopping shard waits for room to finish its last command when
// --stall-limit is 0, which otherwise sets it. A venue told to stop has to
// stop, even one whose operator said a stuck shard never stops it.
constexpr std::uint32_t kWindDownMs = 10'000;

void fail(Lifecycle& life, Status status) noexcept {
    life.error = status;
    life.state.store(State::Failed);
}

void shard_main(Venue& venue, const Options& options, std::size_t index,
                std::span<const engine::SymbolConfig> symbols) noexcept {
    ShardRuntime& runtime = venue.shards[index];
    engine::ShardConfig config;
    config.shard = core::ShardId{static_cast<std::uint8_t>(index)};
    config.symbols = symbols;
    config.order_capacity = options.orders;
    config.huge_pages = options.huge;
    config.journal_ring_capacity = options.journaling() ? (1U << 16) : 0;
    // A venue never leaves a client's orders working behind its back.
    config.cancel_on_disconnect = true;
    config.pin = options.pin;
    config.cpu = options.cpus[index];
    if (const Status status = runtime.shard.init(config); !ok(status)) {
        fail(runtime.life, status);
        return;
    }
    if (options.waiting_for_standby()) {
        runtime.shard.set_commit_rule(options.durable, true);
    }
    venue.fingerprints[index] = planck::instrument::bind_fingerprint(
        journal::fingerprint(config),
        options.catalog == nullptr ? 0 : options.catalog->fingerprint());
    runtime.life.state.store(State::Running);

    // Rebuild from the journal before taking live orders. Replay publishes
    // market data, so wait until main says the publisher is there for it.
    while (!venue.replay_go.load() && !venue.stop_shards.load()) {
        idle_once(Idle::Sleep);
    }
    if (venue.stop_shards.load()) {
        return;
    }
    if (options.journaling()) {
        journal::Path path;
        Status status = journal::shard_path(options.journal, runtime.shard.id(), path);
        if (ok(status) && options.retain_reports != 0) {
            // The clients these reports were for will be back and asking.
            status = runtime.told.init(options.retain_reports, options.retain_sessions);
            runtime.shard.replay_reports_to(&engine::ReplayedReports::take, &runtime.told);
        }
        if (ok(status)) {
            status = journal::replay(path.c_str(), runtime.shard, venue.fingerprints[index],
                                     runtime.replayed,
                                     [&options]() noexcept { idle_once(options.idle); },
                                     [&runtime](const engine::Command& command) noexcept {
                                         journal::note_order_id(command, runtime.order_ids);
                                     });
        }
        runtime.shard.replay_reports_to(nullptr, nullptr);
        if (!ok(status)) {
            fail(runtime.recovery, status);
            return;
        }
    }
    runtime.recovery.state.store(State::Running);
    drive(runtime, venue.stop_shards, options.idle,
          [&runtime]() noexcept { return runtime.shard.poll(); });
    // drive() stops at the first pass that handles nothing, and a pass
    // handles nothing when a ring is full. The last command may then still
    // have reports, market data or its journal entry staged. The gateway,
    // the publisher and the recorder all outlive the shards, so wait for
    // them to make room (F-48). Commands still queued are left: they were
    // never given a sequence and nobody was told anything about them.
    const std::uint32_t patience_ms =
        (options.stall_limit_ms != 0) ? options.stall_limit_ms : kWindDownMs;
    runtime.unfinished =
        !runtime.shard.wind_down(core::Nanos{std::uint64_t{patience_ms} * 1'000'000});
    runtime.publish_stats();
}

void gateway_main(Venue& venue, const Options& options) noexcept {
    GatewayRuntime& runtime = venue.gateway;
    gateway::GatewayConfig config;
    config.epoch = options.identity_epoch;
    config.venue = options.venue;
    config.listen = options.listen;
    config.credentials = options.restricted() ? &venue.credentials : nullptr;
    config.heartbeat_interval_ms = options.heartbeat_ms;
    config.idle_timeout_ms = options.idle_timeout_ms;
    config.hold_until_durable = options.holding();
    config.retain_reports = options.retain_reports;
    config.retain_sessions = options.retain_sessions;
    // Every shard has finished with its journal by now. An order id is used
    // if any of them has seen it.
    for (std::uint32_t shard = 0; shard < options.shards; ++shard) {
        const auto& found = venue.shards[shard].order_ids;
        for (std::size_t session = 0; session < found.size(); ++session) {
            if (found[session] > venue.order_ids[session]) {
                venue.order_ids[session] = found[session];
            }
        }
    }
    config.last_order_ids = venue.order_ids;
    std::array<const engine::ReplayedReports*, core::kMaxShards> told{};
    if (options.journaling() && options.retain_reports != 0) {
        for (std::uint32_t shard = 0; shard < options.shards; ++shard) {
            told[shard] = &venue.shards[shard].told;
        }
        config.replayed =
            std::span<const engine::ReplayedReports* const>{told.data(), options.shards};
    }
    config.latency = &runtime.latency;
    config.shards = std::span<engine::Shard* const>{venue.shard_pointers.data(), options.shards};
    config.routes = std::span<const gateway::Route>{venue.routes.data(), options.symbols};
    config.pin = options.pin;
    config.cpu = options.cpus[options.shards];
    Status status = runtime.clock.calibrate();
    if (ok(status)) {
        status = runtime.gateway.init(config);
    }
    // The gateway has its own copy of what it wanted from these.
    for (std::uint32_t shard = 0; shard < options.shards; ++shard) {
        venue.shards[shard].told.release();
    }
    if (ok(status)) {
        status = runtime.gateway.local_endpoint(runtime.endpoint);
    }
    if (!ok(status)) {
        fail(runtime.life, status);
        return;
    }
    runtime.life.state.store(State::Running);
    drive(runtime, venue.stop_io, options.idle,
          [&runtime]() noexcept { return runtime.gateway.poll(); });
}

void publisher_main(Venue& venue, const Options& options) noexcept {
    PublisherRuntime& runtime = venue.publisher;
    feed::PublisherConfig config;
    config.shards = std::span<engine::Shard* const>{venue.shard_pointers.data(), options.shards};
    config.destinations =
        std::span<const net::Endpoint>{venue.destinations.data(), options.shards};
    config.retransmit_listen = options.retransmit;
    config.venue = options.venue;
    config.epoch = options.identity_epoch;
    if (options.recovering()) {
        config.tee = std::span<feed::Tee* const>{venue.tees.data(), options.shards};
    }
    config.hold_until_durable = options.holding();
    config.pin = options.pin;
    config.cpu = options.cpus[options.shards + 1];
    Status status = runtime.publisher.init(config);
    if (ok(status)) {
        status = runtime.publisher.retransmit_endpoint(runtime.endpoint);
    }
    if (!ok(status)) {
        fail(runtime.life, status);
        return;
    }
    runtime.life.state.store(State::Running);
    drive(runtime, venue.stop_io, options.idle,
          [&runtime]() noexcept { return runtime.publisher.poll(); });
}

// The recovery service is nobody's hot path: it is never pinned and never
// spins.
void recovery_main(Venue& venue, const Options& options) noexcept {
    RecoveryRuntime& runtime = venue.recovery;
    std::array<planck::recovery::StreamConfig, core::kMaxShards> streams{};
    for (std::uint32_t i = 0; i < options.shards; ++i) {
        streams[i] = planck::recovery::StreamConfig{
            .stream_id = venue.shards[i].shard.id().raw(), .order_capacity = options.orders};
    }
    planck::recovery::ServiceConfig config;
    config.streams =
        std::span<const planck::recovery::StreamConfig>{streams.data(), options.shards};
    config.listen = options.recovery;
    config.venue = options.venue;
    config.epoch = options.identity_epoch;
    Status status = runtime.service.init(config);
    if (ok(status)) {
        status = runtime.service.local_endpoint(runtime.endpoint);
    }
    if (!ok(status)) {
        fail(runtime.life, status);
        return;
    }
    runtime.life.state.store(State::Running);
    drive(runtime, venue.stop_io, (options.idle == Idle::Spin) ? Idle::Yield : options.idle,
          [&runtime]() noexcept { return runtime.service.poll(); });
}

void journal_main(Venue& venue, const Options& options) noexcept {
    JournalRuntime& runtime = venue.journal;
    journal::RecorderConfig config;
    config.shards = std::span<engine::Shard* const>{venue.shard_pointers.data(), options.shards};
    config.fingerprints =
        std::span<const std::uint64_t>{venue.fingerprints.data(), options.shards};
    config.directory = options.journal;
    config.sync_interval = core::Nanos{std::uint64_t{options.journal_sync_ms} * 1'000'000};
    config.pin = options.pin;
    config.cpu = options.cpus[options.shards + 2];
    if (const Status status = runtime.recorder.init(config); !ok(status)) {
        fail(runtime.life, status);
        return;
    }
    runtime.life.state.store(State::Running);
    drive(runtime, venue.stop_journal, options.idle,
          [&runtime]() noexcept { return runtime.recorder.poll(); });
    runtime.recorder.finish();
    runtime.publish_stats();
    runtime.publish_times(true);
}

// Sends the journal to a standby. It reads the files the recorder writes
// and asks nothing of any other thread, so it is never pinned and never
// spins.
void replication_main(Venue& venue, const Options& options) noexcept {
    ReplicationRuntime& runtime = venue.replication;
    std::array<core::ShardId, core::kMaxShards> ids{};
    const std::size_t shard_count = options.shards;
    if (shard_count == 0 || shard_count > ids.size()) {
        fail(runtime.life, Status::InvalidArgument);
        return;
    }
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (i == shard_count) {
            break;
        }
        ids[i] = venue.shards[i].shard.id();
    }
    planck::replication::SenderConfig config;
    config.listen = options.replicate;
    config.directory = options.journal;
    config.shards = std::span<const core::ShardId>{ids.data(), shard_count};
    config.recorder = &venue.journal.recorder;
    // Who this venue is, as on the other three surfaces. A standby keeps
    // it, so that a venue started on its copy is the next generation.
    config.venue = options.venue;
    config.epoch = options.identity_epoch;
    std::array<engine::Shard*, core::kMaxShards> shards{};
    if (options.waiting_for_standby()) {
        for (std::size_t i = 0; i < shards.size(); ++i) {
            if (i == shard_count) {
                break;
            }
            shards[i] = &venue.shards[i].shard;
        }
        config.wait_for = options.wait_for_standby;
        config.commit = std::span<engine::Shard* const>{shards.data(), shard_count};
        config.patience = core::Nanos{std::uint64_t{options.standby_patience_ms} * 1'000'000};
    }
    Status status = runtime.sender.init(config);
    if (ok(status)) {
        status = runtime.sender.local_endpoint(runtime.endpoint);
    }
    if (!ok(status)) {
        fail(runtime.life, status);
        return;
    }
    runtime.life.state.store(State::Running);
    drive(runtime, venue.stop_io, (options.idle == Idle::Spin) ? Idle::Yield : options.idle,
          [&runtime]() noexcept { return runtime.sender.poll(); });
}

// Wait for a thread to finish starting. False if it failed.
[[nodiscard]] bool started(const Lifecycle& life, const char* what) noexcept {
    while (life.state.load() == State::Starting) {
        idle_once(Idle::Sleep);
    }
    if (life.state.load() == State::Failed) {
        const std::string_view reason = core::to_string(life.error);
        std::fprintf(stderr, "planckd: %s failed to start: %.*s\n", what,
                     static_cast<int>(reason.size()), reason.data());
        return false;
    }
    return true;
}

void print_stats(const Venue& venue, std::uint32_t shards) noexcept {
    std::uint64_t commands = 0;
    std::uint64_t accepted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t trades = 0;
    std::uint64_t cancels = 0;
    std::uint64_t disconnect_cancels = 0;
    std::uint64_t resting = 0;
    std::uint64_t stalls = 0;
    for (std::uint32_t i = 0; i < shards; ++i) {
        const ShardRuntime& shard = venue.shards[i];
        commands += shard.commands.get();
        accepted += shard.accepted.get();
        rejected += shard.rejected.get() + shard.cancel_rejects.get();
        trades += shard.trades.get();
        cancels += shard.cancels.get();
        disconnect_cancels += shard.disconnect_cancels.get();
        resting += shard.resting.get();
        stalls += shard.stalls.get();
    }
    const GatewayRuntime& g = venue.gateway;
    const PublisherRuntime& p = venue.publisher;
    std::printf("stats engine commands=%llu accepted=%llu rejected=%llu trades=%llu cancels=%llu "
                "disconnect_cancels=%llu resting=%llu stalls=%llu\n",
                static_cast<unsigned long long>(commands),
                static_cast<unsigned long long>(accepted),
                static_cast<unsigned long long>(rejected), static_cast<unsigned long long>(trades),
                static_cast<unsigned long long>(cancels),
                static_cast<unsigned long long>(disconnect_cancels),
                static_cast<unsigned long long>(resting), static_cast<unsigned long long>(stalls));
    std::printf("stats gateway sessions=%llu connections=%llu logins=%llu messages=%llu "
                "rejected=%llu busy=%llu reports=%llu unsent=%llu protocol_errors=%llu "
                "slow_consumers=%llu bad_credentials=%llu session_closes=%llu heartbeats=%llu "
                "idle_timeouts=%llu login_timeouts=%llu rebuilt=%llu recovered=%llu "
                "recoveries=%llu "
                "recovery_gaps=%llu duplicate_orders=%llu durable_waits=%llu\n",
                static_cast<unsigned long long>(g.sessions.get()),
                static_cast<unsigned long long>(g.connections.get()),
                static_cast<unsigned long long>(g.logins.get()),
                static_cast<unsigned long long>(g.messages_in.get()),
                static_cast<unsigned long long>(g.rejected.get()),
                static_cast<unsigned long long>(g.busy.get()),
                static_cast<unsigned long long>(g.reports_out.get()),
                static_cast<unsigned long long>(g.reports_unsent.get()),
                static_cast<unsigned long long>(g.protocol_errors.get()),
                static_cast<unsigned long long>(g.slow_consumers.get()),
                static_cast<unsigned long long>(g.bad_credentials.get()),
                static_cast<unsigned long long>(g.session_closes.get()),
                static_cast<unsigned long long>(g.heartbeats_out.get()),
                static_cast<unsigned long long>(g.idle_timeouts.get()),
                static_cast<unsigned long long>(g.login_timeouts.get()),
                static_cast<unsigned long long>(g.reports_rebuilt.get()),
                static_cast<unsigned long long>(g.reports_recovered.get()),
                static_cast<unsigned long long>(g.recoveries.get()),
                static_cast<unsigned long long>(g.recovery_gaps.get()),
                static_cast<unsigned long long>(g.duplicate_orders.get()),
                static_cast<unsigned long long>(g.durable_waits.get()));
    std::printf("stats feed messages=%llu datagrams=%llu heartbeats=%llu send_failures=%llu "
                "retransmit_requests=%llu retransmitted=%llu refused=%llu limited=%llu\n",
                static_cast<unsigned long long>(p.messages.get()),
                static_cast<unsigned long long>(p.datagrams.get()),
                static_cast<unsigned long long>(p.heartbeats.get()),
                static_cast<unsigned long long>(p.send_failures.get()),
                static_cast<unsigned long long>(p.retransmit_requests.get()),
                static_cast<unsigned long long>(p.retransmitted_messages.get()),
                static_cast<unsigned long long>(p.retransmit_refused.get()),
                static_cast<unsigned long long>(p.retransmit_limited.get()));
    const RecoveryRuntime& r = venue.recovery;
    if (r.life.state.load() == State::Running) {
        std::printf("stats recovery open=%llu connections=%llu refused=%llu snapshots=%llu "
                    "made=%llu replays=%llu replayed=%llu rejected=%llu protocol_errors=%llu "
                    "timeouts=%llu overruns=%llu bytes=%llu messages=%llu streams_lost=%llu "
                    "tee_dropped=%llu\n",
                    static_cast<unsigned long long>(r.open.get()),
                    static_cast<unsigned long long>(r.connections.get()),
                    static_cast<unsigned long long>(r.refused.get()),
                    static_cast<unsigned long long>(r.snapshot_requests.get()),
                    static_cast<unsigned long long>(r.snapshots_made.get()),
                    static_cast<unsigned long long>(r.replay_requests.get()),
                    static_cast<unsigned long long>(r.replayed_messages.get()),
                    static_cast<unsigned long long>(r.rejected.get()),
                    static_cast<unsigned long long>(r.protocol_errors.get()),
                    static_cast<unsigned long long>(r.timeouts.get()),
                    static_cast<unsigned long long>(r.overruns.get()),
                    static_cast<unsigned long long>(r.bytes_out.get()),
                    static_cast<unsigned long long>(r.messages.get()),
                    static_cast<unsigned long long>(r.streams_lost.get()),
                    static_cast<unsigned long long>(p.tee_dropped.get()));
    }
    const ReplicationRuntime& x = venue.replication;
    if (x.life.state.load() == State::Running) {
        // How far the standby is behind what the primary has written, and
        // how much of that the standby does not yet have on its own disk.
        std::uint64_t behind = 0;
        std::uint64_t unsynced = 0;
        for (std::uint32_t i = 0; i < shards; ++i) {
            const std::uint64_t written = venue.journal.recorder.written(i);
            const std::uint64_t theirs = x.sender.standby_written(i);
            const std::uint64_t safe = x.sender.standby_synced(i);
            behind += (written > theirs) ? (written - theirs) : 0;
            unsynced += (written > safe) ? (written - safe) : 0;
        }
        std::printf("stats replication following=%llu connections=%llu refused=%llu "
                    "turned_away=%llu records=%llu bytes=%llu behind=%llu unsynced=%llu "
                    "timeouts=%llu protocol_errors=%llu alone=%d went_alone=%llu "
                    "rejoined=%llu\n",
                    static_cast<unsigned long long>(x.following.get()),
                    static_cast<unsigned long long>(x.connections.get()),
                    static_cast<unsigned long long>(x.refused.get()),
                    static_cast<unsigned long long>(x.turned_away.get()),
                    static_cast<unsigned long long>(x.records.get()),
                    static_cast<unsigned long long>(x.bytes.get()),
                    static_cast<unsigned long long>(behind),
                    static_cast<unsigned long long>(unsynced),
                    static_cast<unsigned long long>(x.timeouts.get()),
                    static_cast<unsigned long long>(x.protocol_errors.get()),
                    x.sender.alone() ? 1 : 0,
                    static_cast<unsigned long long>(x.went_alone.get()),
                    static_cast<unsigned long long>(x.rejoined.get()));
    }
    if (g.latency_count.get() != 0) {
        std::printf("stats latency reports=%llu p50_ns=%llu p99_ns=%llu p999_ns=%llu max_ns=%llu\n",
                    static_cast<unsigned long long>(g.latency_count.get()),
                    static_cast<unsigned long long>(g.latency_p50.get()),
                    static_cast<unsigned long long>(g.latency_p99.get()),
                    static_cast<unsigned long long>(g.latency_p999.get()),
                    static_cast<unsigned long long>(g.latency_max.get()));
    }
    const JournalRuntime& j = venue.journal;
    if (j.life.state.load() == State::Running) {
        std::printf("stats journal records=%llu bytes=%llu syncs=%llu discarded=%llu failed=%llu\n",
                    static_cast<unsigned long long>(j.records.get()),
                    static_cast<unsigned long long>(j.bytes.get()),
                    static_cast<unsigned long long>(j.syncs.get()),
                    static_cast<unsigned long long>(j.discarded.get()),
                    static_cast<unsigned long long>(j.failed.get()));
    }
    if (j.durable_count.get() != 0) {
        std::printf("stats durable records=%llu p50_ns=%llu p99_ns=%llu p999_ns=%llu max_ns=%llu "
                    "sync_p50_ns=%llu sync_p99_ns=%llu sync_max_ns=%llu\n",
                    static_cast<unsigned long long>(j.durable_count.get()),
                    static_cast<unsigned long long>(j.durable_p50.get()),
                    static_cast<unsigned long long>(j.durable_p99.get()),
                    static_cast<unsigned long long>(j.durable_p999.get()),
                    static_cast<unsigned long long>(j.durable_max.get()),
                    static_cast<unsigned long long>(j.sync_p50.get()),
                    static_cast<unsigned long long>(j.sync_p99.get()),
                    static_cast<unsigned long long>(j.sync_max.get()));
    }
}

[[nodiscard]] bool parse_choices(apps::Args& args, Options& options) noexcept {
    std::string_view huge = "try";
    std::string_view idle;
    std::string_view cpus;
    std::string_view on_failure = "stop";
    std::string_view wait_for;
    if (!args.text("--on-journal-failure", on_failure) ||
        !args.text("--wait-for-standby", wait_for) ||
        !args.number<std::uint32_t>("--standby-patience", options.standby_patience_ms, 0,
                                    3'600'000)) {
        return false;
    }
    if (wait_for == "received") {
        options.wait_for_standby = planck::replication::WaitFor::Received;
    } else if (wait_for == "disk") {
        options.wait_for_standby = planck::replication::WaitFor::Disk;
    } else if (!wait_for.empty()) {
        std::fprintf(stderr, "planckd: --wait-for-standby is received or disk\n");
        return false;
    }
    if (on_failure != "stop" && on_failure != "continue") {
        std::fprintf(stderr, "planckd: --on-journal-failure is stop or continue\n");
        return false;
    }
    options.stop_on_journal_failure = (on_failure == "stop");
    if (!args.text("--huge", huge) || !args.text("--idle", idle) || !args.text("--cpus", cpus) ||
        !apps::parse_identity_mode(args, options.identity_mode) ||
        !args.text("--journal", options.journal) || !args.text("--clients", options.clients) ||
        !args.number<std::uint32_t>("--journal-sync", options.journal_sync_ms, 0, 60'000) ||
        !args.number<std::uint32_t>("--heartbeat", options.heartbeat_ms, 0, 60'000) ||
        !args.number<std::uint32_t>("--idle-timeout", options.idle_timeout_ms, 0, 60'000) ||
        !args.number<std::uint32_t>("--stall-limit", options.stall_limit_ms, 0, 3'600'000) ||
        !args.number<std::uint32_t>("--retain-reports", options.retain_reports, 0, 1U << 20) ||
        !args.number<std::uint32_t>("--retain-sessions", options.retain_sessions, 1, 0xFFFF)) {
        return false;
    }
    if ((options.retain_reports & (options.retain_reports - 1)) != 0 ||
        std::uint64_t{options.retain_reports} * options.retain_sessions >
            gateway::Gateway::kMaxRetainedReports) {
        std::fprintf(stderr, "planckd: --retain-reports must be a power of two, and times "
                             "--retain-sessions at most %llu\n",
                     static_cast<unsigned long long>(gateway::Gateway::kMaxRetainedReports));
        return false;
    }
    if (options.retain_reports == 0) {
        options.retain_sessions = 0;
    }
    if (!apps::valid_identity_options(options.identity_mode, options.journaling(),
                                      options.durable)) {
        return false;
    }
    if (options.replicating() && !options.journaling()) {
        std::fprintf(stderr, "planckd: --replicate needs --journal: the journal is what a "
                             "standby is sent\n");
        return false;
    }
    if (options.durable && !options.journaling()) {
        std::fprintf(stderr, "planckd: --durable needs --journal: there is no disk to wait for\n");
        return false;
    }
    if (options.waiting_for_standby() && !options.replicating()) {
        std::fprintf(stderr, "planckd: --wait-for-standby needs --replicate: there is no "
                             "standby to wait for\n");
        return false;
    }
    if (options.standby_patience_ms != 0 && !options.waiting_for_standby()) {
        std::fprintf(stderr, "planckd: --standby-patience needs --wait-for-standby\n");
        return false;
    }
    if (options.waiting_for_standby() && !options.stop_on_journal_failure) {
        std::fprintf(stderr, "planckd: --wait-for-standby with --on-journal-failure continue "
                             "would leave a venue that answers nobody: choose one\n");
        return false;
    }
    if (options.standby_patience_ms != 0 && options.stall_limit_ms != 0 &&
        options.standby_patience_ms >= options.stall_limit_ms) {
        std::fprintf(stderr, "planckd: --standby-patience must be shorter than --stall-limit, "
                             "or the venue stops before it can go on alone\n");
        return false;
    }
    if (options.durable && !options.stop_on_journal_failure) {
        std::fprintf(stderr, "planckd: --durable with --on-journal-failure continue would leave "
                             "a venue that answers nobody: choose one\n");
        return false;
    }
    // With --durable every answer waits for a sync, so sync as fast as the
    // disk allows unless told otherwise.
    if (options.journal_sync_ms == Options::kNotGiven) {
        options.journal_sync_ms = options.durable ? 0 : 10;
    }
    if (options.idle_timeout_ms != 0 &&
        (options.heartbeat_ms == 0 || options.idle_timeout_ms <= options.heartbeat_ms)) {
        std::fprintf(stderr, "planckd: --idle-timeout must be longer than --heartbeat, and "
                             "--heartbeat may be 0 only if --idle-timeout is too\n");
        return false;
    }

    if (huge == "off") {
        options.huge = sys::HugePages::Off;
    } else if (huge == "try") {
        options.huge = sys::HugePages::Try;
    } else if (huge == "require") {
        options.huge = sys::HugePages::Require;
    } else {
        std::fprintf(stderr, "--huge: expected off, try or require\n");
        return false;
    }

    if (!cpus.empty()) {
        sys::CpuSet set;
        if (!ok(sys::parse_cpu_list(cpus, set))) {
            std::fprintf(stderr, "--cpus: expected a list such as 2-5 or 2,4,6,8\n");
            return false;
        }
        const std::size_t needed = options.shards + (options.journaling() ? 3U : 2U);
        std::size_t found = 0;
        for (std::size_t cpu = 0; cpu < sys::kMaxCpus && found < needed; ++cpu) {
            if (set.test(cpu)) {
                options.cpus[found] = cpu;
                ++found;
            }
        }
        if (found < needed) {
            std::fprintf(stderr, "--cpus: %u shards need %zu CPUs (one each, plus the gateway, "
                                 "the publisher%s), got %zu\n",
                         options.shards, needed, options.journaling() ? " and the journal" : "",
                         found);
            return false;
        }
        options.pin = true;
    }

    // A pinned thread has a core to itself, so it may as well spin. An
    // unpinned one is a guest on a shared machine and should be polite.
    options.idle = options.pin ? Idle::Spin : Idle::Sleep;
    if (idle == "spin") {
        options.idle = Idle::Spin;
    } else if (idle == "yield") {
        options.idle = Idle::Yield;
    } else if (idle == "sleep") {
        options.idle = Idle::Sleep;
    } else if (!idle.empty()) {
        std::fprintf(stderr, "--idle: expected spin, yield or sleep\n");
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_options(apps::Args& args, Options& options) noexcept {
    options.lock_memory = args.flag("--lock-memory");
    options.durable = args.flag("--durable");
    const bool parsed =
        args.endpoint("--listen", options.listen) && args.endpoint("--feed", options.feed) &&
        args.endpoint("--retransmit", options.retransmit) &&
        args.endpoint("--recovery", options.recovery) &&
        args.endpoint("--replicate", options.replicate) &&
        args.number<std::uint32_t>("--shards", options.shards, 1, core::kMaxShards) &&
        args.number<std::uint32_t>("--symbols", options.symbols, 1, core::kMaxSymbols - 1) &&
        args.number<std::int32_t>("--band-low", options.band_low, -(1 << 30), 1 << 30) &&
        args.number<std::uint32_t>("--band-ticks", options.band_ticks,
                                   planck::book::OrderBook::kMinBandTicks,
                                   planck::book::OrderBook::kMaxBandTicks) &&
        args.number<std::uint32_t>("--orders", options.orders, 1,
                                   planck::book::OrderStore::kMaxCapacity) &&
        args.number<std::uint32_t>("--stats", options.stats_seconds, 0, 86'400) &&
        args.text("--book-export", options.book_export) &&
        args.text("--instruments", options.instruments) &&
        parse_choices(args, options) && args.finish();
    if (!parsed) {
        return false;
    }
    if (options.instruments.data() != nullptr &&
        (options.instruments.empty() ||
         options.identity_mode == journal::IdentityMode::Legacy ||
         options.band_low != 0 ||
         options.band_ticks != (1U << 16))) {
        std::fprintf(stderr, "planckd: --instruments needs managed identity and no "
                             "custom global price band\n");
        return false;
    }

    if (!core::is_pow2(options.band_ticks)) {
        std::fprintf(stderr, "--band-ticks: must be a power of two\n");
        return false;
    }
    if (options.shards > options.symbols) {
        std::fprintf(stderr, "--shards: %u shards but only %u symbols to trade\n", options.shards,
                     options.symbols);
        return false;
    }
    if (options.feed.port == 0 || (options.feed.port + options.shards - 1) > 65535U) {
        std::fprintf(stderr, "--feed: ports PORT to PORT + shards - 1 must all be valid\n");
        return false;
    }
    return true;
}

// Decide who trades what. Symbol ids run from 1. Symbol S goes to shard
// S mod shards. Each shard's symbols end up next to each other in
// venue.symbols, and counts says how many each shard has.
void assign_symbols(Venue& venue, const Options& options,
                    std::array<std::size_t, core::kMaxShards>& counts) noexcept {
    std::size_t next = 0;
    for (std::uint32_t shard = 0; shard < options.shards; ++shard) {
        counts[shard] = 0;
        for (std::uint32_t id = 1; id <= options.symbols; ++id) {
            if ((id % options.shards) != shard) {
                continue;
            }
            const core::SymbolId symbol{static_cast<std::uint16_t>(id)};
            const auto* spec =
                options.catalog == nullptr ?
                    nullptr : options.catalog->find(symbol);

            venue.symbols[next] = engine::SymbolConfig{
                .symbol = symbol,
                .band_low = spec == nullptr ?
                    core::Price{options.band_low} : spec->band_low,
                .band_ticks = spec == nullptr ?
                    options.band_ticks : spec->band_ticks};
            venue.routes[next] =
                gateway::Route{.symbol = symbol, .shard_index = static_cast<std::uint8_t>(shard)};
            ++next;
            ++counts[shard];
        }
        venue.shard_pointers[shard] = &venue.shards[shard].shard;
        venue.destinations[shard] = net::Endpoint{
            options.feed.address, static_cast<std::uint16_t>(options.feed.port + shard)};
    }
}

void join(std::thread& thread) noexcept {
    if (thread.joinable()) {
        thread.join();
    }
}

// Stop everything that was started, in the order that loses nothing.
void shut_down(Venue& venue, std::uint32_t shards) noexcept {
    venue.stop_shards.store(true);
    for (std::uint32_t i = 0; i < shards; ++i) {
        join(venue.shards[i].thread);
    }
    venue.stop_io.store(true);
    join(venue.gateway.thread);
    join(venue.publisher.thread);
    join(venue.recovery.thread);
    join(venue.replication.thread);
    venue.stop_journal.store(true);
    join(venue.journal.thread);
}

[[nodiscard]] bool start(Venue& venue, const Options& options,
                         const std::array<std::size_t, core::kMaxShards>& counts) noexcept {
    // Each component is initialised on the thread that will run it, so the
    // memory it touches lands near that thread's CPU.
    std::size_t offset = 0;
    for (std::uint32_t i = 0; i < options.shards; ++i) {
        const std::span<const engine::SymbolConfig> symbols{venue.symbols.data() + offset,
                                                            counts[i]};
        offset += counts[i];
        venue.shards[i].thread =
            std::thread([&venue, &options, i, symbols] { shard_main(venue, options, i, symbols); });
    }
    bool up = true;
    for (std::uint32_t i = 0; i < options.shards; ++i) {
        up = started(venue.shards[i].life, "a matching shard") && up;
    }
    if (!up) {
        return false;
    }

    // Check every managed shard header before any replay reaches the feed.
    if (options.identity_mode == journal::IdentityMode::ResumeExisting) {
        const std::unique_ptr<journal::Reader> reader{new journal::Reader{}};

        for (std::uint32_t i = 0; i < options.shards; ++i) {
            journal::Path path;

            const Status named = journal::shard_path(
                options.journal,
                core::ShardId{static_cast<std::uint8_t>(i)},
                path
            );

            if (!ok(named) ||
                !ok(reader->open(path.c_str())) ||
                reader->header().shard != i ||
                reader->header().fingerprint != venue.fingerprints[i]) {
                std::fprintf(
                    stderr,
                    "planckd: journal configuration mismatch or invalid "
                    "header for shard %u (--instruments or engine settings)\n",
                    i
                );

                return false;
            }

            reader->close();
        }
    }

    // The recovery service goes up before the publisher, which hands it a
    // copy of every message from the first.
    if (options.recovering()) {
        venue.recovery.thread = std::thread([&venue, &options] { recovery_main(venue, options); });
        if (!started(venue.recovery.life, "the feed recovery service")) {
            return false;
        }
        for (std::uint32_t i = 0; i < options.shards; ++i) {
            venue.tees[i] = venue.recovery.service.tee(i);
        }
    }

    // The publisher needs the shards to exist. It goes up before anything
    // is replayed, so that subscribers get the rebuilt stream.
    venue.publisher.thread = std::thread([&venue, &options] { publisher_main(venue, options); });
    if (!started(venue.publisher.life, "the market data publisher")) {
        if (net::is_multicast(options.feed.address)) {
            std::fprintf(stderr, "planckd: if this host cannot send multicast, try "
                                 "--feed 127.0.0.1:%u\n",
                         options.feed.port);
        }
        return false;
    }

    // Each shard now rebuilds itself from its journal, if there is one.
    venue.replay_go.store(true);
    for (std::uint32_t i = 0; i < options.shards; ++i) {
        up = started(venue.shards[i].recovery, "rebuilding a shard from its journal") && up;
    }
    if (!up) {
        std::fprintf(stderr,
                     "planckd: InvalidArgument means the journal was written with other settings "
                     "(--symbols, --band-low, --band-ticks, --orders, --shards).\n"
                     "planckd: Protocol means it is damaged before its end. Look at it with "
                     "planck-replay before deciding what to do.\n");
        return false;
    }

    // The recorder checks that every journal is where its shard now is.
    if (options.journaling()) {
        venue.journal.thread = std::thread([&venue, &options] { journal_main(venue, options); });
        if (!started(venue.journal.life, "the journal recorder")) {
            return false;
        }
    }
    if (options.identity_mode != journal::IdentityMode::Legacy &&
        !apps::sync_journal_directory(options.journal.data())) {
        return false;
    }
    // The journal files exist now, and the recorder says how far each goes.
    if (options.replicating()) {
        venue.replication.thread =
            std::thread([&venue, &options] { replication_main(venue, options); });
        if (!started(venue.replication.life, "replication")) {
            return false;
        }
    }

    // Clients last, once there is a venue for them to talk to. A session id
    // is a client id, so the orders the journal rebuilt belong to the same
    // clients as before the restart.
    venue.gateway.thread = std::thread([&venue, &options] { gateway_main(venue, options); });
    return started(venue.gateway.life, "the order entry gateway");
}

void print_banner(const Venue& venue, const Options& options) noexcept {
    if (options.catalog != nullptr) {
        std::printf(
            "planckd %u shards, %u symbols, per-instrument price bands\n",
            options.shards,
            options.symbols
        );

        std::printf(
            "instrument-catalog version=1 fingerprint=%016llx symbols=%u\n",
            static_cast<unsigned long long>(options.catalog->fingerprint()),
            options.symbols
        );

        for (std::uint32_t id = 1; id <= options.symbols; ++id) {
            const auto* spec = options.catalog->find(
                core::SymbolId{static_cast<std::uint16_t>(id)}
            );

            std::printf(
                "instrument symbol=%u product=%s version=%u base=%s quote=%s "
                "tick_atoms=%llu lot_atoms=%llu band_low=%d band_ticks=%u\n",
                id,
                spec->product.data(),
                spec->version,
                spec->base.data(),
                spec->quote.data(),
                static_cast<unsigned long long>(spec->tick_atoms),
                static_cast<unsigned long long>(spec->lot_atoms),
                spec->band_low.raw(),
                spec->band_ticks
            );
        }
    } else {
        std::printf("planckd %u shard%s, %u symbol%s (ids 1 to %u), prices %d to %lld\n",
                    options.shards, options.shards == 1 ? "" : "s", options.symbols,
                    options.symbols == 1 ? "" : "s", options.symbols, options.band_low,
                    static_cast<long long>(options.band_low) + options.band_ticks - 1);
    }
    for (std::uint32_t i = 0; i < options.shards; ++i) {
        const sys::HotThreadReport& report = venue.shards[i].shard.thread_report();
        if (options.pin) {
            std::printf("shard %u on cpu %zu%s%s\n", i, options.cpus[i],
                        report.isolated ? ", isolated" : ", not isolated",
                        report.tickless ? ", tickless" : "");
        }
        std::printf("feed stream %u -> %s\n", i,
                    apps::format_endpoint(venue.destinations[i]).c_str());
    }
    std::printf("order entry on %s\n", apps::format_endpoint(venue.gateway.endpoint).c_str());
    if (options.stall_limit_ms != 0) {
        std::printf("a shard or a disk stuck for %u ms stops the venue\n", options.stall_limit_ms);
    } else {
        std::printf("a shard or a disk that is stuck is waited for, for ever (--stall-limit 0)\n");
    }
    if (options.restricted()) {
        std::printf("clients: %zu listed in %.*s\n", venue.credentials.size(),
                    static_cast<int>(options.clients.size()), options.clients.data());
    } else {
        std::printf("clients: anyone may log in, as any client id (no --clients file)\n");
    }
    if (options.idle_timeout_ms != 0) {
        std::printf("clients: one heard nothing from for %u ms is disconnected\n",
                    options.idle_timeout_ms);
    } else {
        std::printf("clients: a dead line is never noticed (--idle-timeout 0)\n");
    }
    if (options.retain_reports != 0) {
        std::printf("clients: the last %u reports of each are held for it to ask for again, "
                    "for the first %u clients (epoch %llu)\n",
                    options.retain_reports, options.retain_sessions,
                    static_cast<unsigned long long>(venue.gateway.gateway.epoch()));
        const std::uint64_t rebuilt = venue.gateway.gateway.stats().reports_rebuilt;
        if (rebuilt != 0) {
            std::printf("clients: %llu reports from before this start are held again, as "
                        "the journal has them\n",
                        static_cast<unsigned long long>(rebuilt));
        }
    } else {
        std::printf("clients: no reports are held: one missed is gone (--retain-reports 0)\n");
    }
    std::printf("retransmit requests on %s\n",
                apps::format_endpoint(venue.publisher.endpoint).c_str());
    if (options.recovering()) {
        std::printf("feed recovery on %s\n",
                    apps::format_endpoint(venue.recovery.endpoint).c_str());
    } else {
        std::printf("feed recovery: none. A subscriber that falls further behind than the "
                    "retransmit history cannot catch up (--recovery)\n");
    }
    if (options.replicating()) {
        std::printf("replication: a standby may follow on %s\n",
                    apps::format_endpoint(venue.replication.endpoint).c_str());
        if (!options.waiting_for_standby()) {
            std::printf("standby: not waited for. A command is answered before the standby "
                        "has it (--wait-for-standby)\n");
        } else {
            std::printf("standby: nobody is told what a command did until the standby has %s\n",
                        (options.wait_for_standby == planck::replication::WaitFor::Disk)
                            ? "it on its disk"
                            : "received it");
            if (options.standby_patience_ms != 0) {
                std::printf("standby: after %u ms without it the venue goes on alone\n",
                            options.standby_patience_ms);
            } else {
                std::printf("standby: without it the venue answers nobody "
                            "(--standby-patience)\n");
            }
        }
    } else if (options.journaling()) {
        std::printf("replication: none. This is the only copy of the journal (--replicate)\n");
    }
    if (options.journaling()) {
        std::printf("journal in %.*s, synced within %u ms\n",
                    static_cast<int>(options.journal.size()), options.journal.data(),
                    options.journal_sync_ms);
        std::printf(options.durable
                        ? "durable: nobody is told what a command did until it is on disk\n"
                        : "durable: no. A command is answered before it is on disk (--durable)\n");
        std::printf(options.stop_on_journal_failure
                        ? "if the journal fails the venue stops\n"
                        : "if the journal fails the venue carries on unrecorded\n");
        for (std::uint32_t i = 0; i < options.shards; ++i) {
            const journal::ReplayResult& replayed = venue.shards[i].replayed;
            std::printf("shard %u replayed %llu commands%s\n", i,
                        static_cast<unsigned long long>(replayed.records),
                        replayed.torn_tail ? ", and dropped a torn record at the end" : "");
        }
    }
    std::printf("ready\n");
}

[[nodiscard]] bool load_clients(Venue& venue, const Options& options) noexcept {
    std::uint32_t bad_line = 0;
    // The string came from argv, so it ends in a terminator.
    const Status status = venue.credentials.load(options.clients.data(), bad_line);
    if (ok(status)) {
        return true;
    }
    const std::string_view reason = core::to_string(status);
    if (bad_line != 0) {
        std::fprintf(stderr, "planckd: %s line %u: %.*s. Each line is 'CLIENT_ID TOKEN', "
                             "with the id from 1 to 65535 and listed once.\n",
                     options.clients.data(), bad_line, static_cast<int>(reason.size()),
                     reason.data());
    } else {
        std::fprintf(stderr, "planckd: cannot read the clients file %s: %.*s\n",
                     options.clients.data(), static_cast<int>(reason.size()), reason.data());
    }
    return false;
}

// Diagnostic only: all worker threads have joined. Read the authoritative
// order stores, not a reconstruction of the published market data.
[[nodiscard]] bool export_book(const Venue& venue, const Options& options) noexcept {
    // Exclusive creation prevents accidentally overwriting an existing file.
    std::FILE* file = std::fopen(options.book_export.data(), "wx");
    if (file == nullptr) {
        std::fprintf(stderr, "planckd: cannot create book export %s\n",
                     options.book_export.data());
        return false;
    }
    bool success = std::fputs(
        "instrument_id,order_id,side,price_ticks,remaining_quantity\n", file) >= 0;
    std::uint64_t rows = 0;
    for (std::uint32_t i = 0; success && i < options.shards; ++i) {
        const auto& store = venue.shards[i].shard.store();
        std::uint64_t shard_rows = 0;
        for (planck::mem::Index slot = 0; success && slot < store.capacity(); ++slot) {
            const auto& order = store[slot];
            if (order.id == core::kNoOrderId) {
                continue;
            }
            if (order.qty.raw() == 0 ||
                (order.side != core::Side::Buy && order.side != core::Side::Sell)) {
                success = false;
                break;
            }
            success = std::fprintf(file, "%u,%llu,%s,%d,%u\n",
                static_cast<unsigned>(order.symbol.raw()),
                static_cast<unsigned long long>(order.id.raw()),
                order.side == core::Side::Buy ? "BUY" : "SELL",
                static_cast<int>(order.price.raw()),
                static_cast<unsigned>(order.qty.raw())) >= 0;
            ++shard_rows;
        }
        success = success && shard_rows == store.in_use();
        rows += shard_rows;
    }
    if (std::fclose(file) != 0) {
        success = false;
    }
    if (!success) {
        std::fprintf(stderr, "planckd: book export failed: %s\n", options.book_export.data());
        static_cast<void>(std::remove(options.book_export.data()));
        return false;
    }
    std::printf("book export rows=%llu file=%s\n",
                static_cast<unsigned long long>(rows), options.book_export.data());
    return true;
}

// What a shard hands over, and who is supposed to take it.
struct Handover {
    const char* what;
    const char* taker;
};
[[nodiscard]] Handover handover(engine::Shard::Output output) noexcept {
    switch (output) {
        case engine::Shard::Output::Reports:
            return {"its reports", "the order entry gateway"};
        case engine::Shard::Output::Market:
            return {"its market data", "the market data publisher"};
        case engine::Shard::Output::Journal:
            return {"its journal records", "the journal recorder"};
        case engine::Shard::Output::None:
            break;
    }
    return {"its output", "whoever takes it"};
}

// What the main thread remembers between looks.
struct StallWatch {
    std::array<bool, core::kMaxShards> shard_warned{};
    bool disk_warned = false;
    bool standby_warned = false;
    bool alone = false;
};

// What the operator has been told about other venues on this history.
struct VenueWatch {
    std::uint64_t stale_told = 0;
    std::uint64_t twin_told = 0;
    std::uint64_t standby_twin_told = 0;
    // Passes of the main loop until the next warning may be printed.
    std::uint32_t quiet = 0;
};

// A client can know something this venue cannot: that a later generation
// of its history exists, or that another venue is running on the same
// generation. The gateway refuses such a client and counts it. The venue
// does not stop on a client's word, so the operator is told here: the
// first time at once, then no more often than every ten seconds, and once
// more as the venue stops (`last`), so that nothing counted goes unsaid.
void warn_of_other_venues(const Venue& venue, const Options& options, VenueWatch& watch,
                          bool last) noexcept {
    constexpr std::uint32_t kQuietPasses = 100;
    if (watch.quiet != 0 && !last) {
        --watch.quiet;
        return;
    }
    const GatewayRuntime& gateway = venue.gateway;
    const std::uint64_t stale = gateway.stale_venue.get();
    const std::uint64_t twin = gateway.twin_venue.get();
    if (stale > watch.stale_told) {
        std::fprintf(stderr,
                     "planckd: WARNING: a client has seen generation %llu of this history. This "
                     "venue is generation %llu. If the client is right, this venue has been "
                     "replaced and must be stopped. Logins refused for it: %llu\n",
                     static_cast<unsigned long long>(gateway.stale_venue_generation.get()),
                     static_cast<unsigned long long>(options.venue.generation),
                     static_cast<unsigned long long>(stale));
        watch.stale_told = stale;
        watch.quiet = kQuietPasses;
    }
    if (twin > watch.twin_told) {
        std::fprintf(stderr,
                     "planckd: WARNING: a client follows generation %llu of this history under "
                     "another epoch. Another venue may be running from a copy of this one's "
                     "files. Logins refused for it: %llu\n",
                     static_cast<unsigned long long>(options.venue.generation),
                     static_cast<unsigned long long>(twin));
        watch.twin_told = twin;
        watch.quiet = kQuietPasses;
    }
    // A standby is turned away for the same thing. It is not a client's
    // word, but it settles no more: which of two twins is the rightful
    // one is not on the link either.
    const std::uint64_t standby_twin = venue.replication.twins.get();
    if (standby_twin > watch.standby_twin_told) {
        std::fprintf(stderr,
                     "planckd: WARNING: a standby follows generation %llu of this history under "
                     "another epoch. Another venue is or was running from a copy of this one's "
                     "files. Standbys turned away for it: %llu\n",
                     static_cast<unsigned long long>(options.venue.generation),
                     static_cast<unsigned long long>(standby_twin));
        watch.standby_twin_told = standby_twin;
        watch.quiet = kQuietPasses;
    }
}

// Look for a shard that cannot hand over its output, and for a sync the
// disk has not answered. Warns at half the limit. True at the limit: the
// venue must stop (S-42).
[[nodiscard]] bool stuck_too_long(const Venue& venue, const Options& options,
                                  StallWatch& watch) noexcept {
    const std::uint64_t limit = std::uint64_t{options.stall_limit_ms} * 1'000'000;
    const std::uint64_t now = sys::monotonic_now().raw();
    const auto ms = [now](std::uint64_t since) {
        return static_cast<unsigned long long>((now - since) / 1'000'000);
    };
    bool stop = false;
    for (std::uint32_t i = 0; i < options.shards; ++i) {
        const engine::Shard& shard = venue.shards[i].shard;
        const std::uint64_t since = shard.stalled_since();
        const apps::Stuck verdict = apps::stuck(since, now, limit, watch.shard_warned[i]);
        if (verdict == apps::Stuck::No) {
            continue;
        }
        const Handover stuck = handover(shard.stalled_on());
        if (verdict == apps::Stuck::Warn) {
            std::fprintf(stderr, "planckd: WARNING: shard %u has waited %llu ms to hand over %s. "
                                 "%s is not taking it. At %u ms the venue stops.\n",
                         i, ms(since), stuck.what, stuck.taker, options.stall_limit_ms);
        } else {
            std::fprintf(stderr, "planckd: SHARD %u IS STUCK. For %llu ms it has not been able to "
                                 "hand over %s, because %s is not taking it. The venue is "
                                 "stopping.\n",
                         i, ms(since), stuck.what, stuck.taker);
            stop = true;
        }
    }
    if (options.journaling()) {
        const std::uint64_t since = venue.journal.recorder.syncing_since();
        const apps::Stuck verdict = apps::stuck(since, now, limit, watch.disk_warned);
        if (verdict == apps::Stuck::Warn) {
            std::fprintf(stderr, "planckd: WARNING: the journal's disk has not answered a sync "
                                 "for %llu ms. At %u ms the venue stops.\n",
                         ms(since), options.stall_limit_ms);
        } else if (verdict == apps::Stuck::Stop) {
            std::fprintf(stderr, "planckd: THE JOURNAL'S DISK IS STUCK. A sync has not been "
                                 "answered for %llu ms. The venue is stopping.\n",
                         ms(since));
            stop = true;
        }
    }
    if (options.waiting_for_standby()) {
        const planck::replication::Sender& sender = venue.replication.sender;
        const char* const state = sender.following() ? "is attached and behind" : "is not attached";
        const std::uint64_t since = sender.waiting_since();
        const apps::Stuck verdict = apps::stuck(since, now, limit, watch.standby_warned);
        if (verdict == apps::Stuck::Warn) {
            std::fprintf(stderr, "planckd: WARNING: commands have waited %llu ms for the standby, "
                                 "which %s. Nobody has been told what they did. At %u ms the "
                                 "venue stops.\n",
                         ms(since), state, options.stall_limit_ms);
        } else if (verdict == apps::Stuck::Stop) {
            std::fprintf(stderr, "planckd: THE STANDBY IS HOLDING THE VENUE UP. Commands have "
                                 "waited %llu ms for it, and it %s. The venue is stopping.\n",
                         ms(since), state);
            stop = true;
        }
        // Going on alone, and waiting again, are both worth a line.
        const bool alone = sender.alone();
        if (alone && !watch.alone) {
            std::fprintf(stderr, "planckd: WARNING: GOING ON WITHOUT THE STANDBY, which %s. "
                                 "From here people are told things the standby may not have, "
                                 "until it has caught up.\n",
                         state);
        } else if (!alone && watch.alone) {
            std::fprintf(stderr, "planckd: the standby has caught up. Answers wait for it "
                                 "again.\n");
        }
        watch.alone = alone;
    }
    return stop;
}

// A venue that stops because something is stuck may not be able to stop
// its threads: one of them may be the thing that is stuck. Give it this
// long and then leave regardless.
constexpr unsigned kStuckExitSeconds = 5;
void leave_regardless(int) noexcept {
    ::_exit(1);
}

int run(Options options) noexcept {
    const std::atomic<bool>& stop = apps::stop_on_signal();
    if (options.lock_memory) {
        if (const Status status = sys::lock_all_memory(); !ok(status)) {
            const std::string_view reason = core::to_string(status);
            std::fprintf(stderr, "planckd: --lock-memory failed: %.*s (raise ulimit -l)\n",
                         static_cast<int>(reason.size()), reason.data());
            return 1;
        }
    }

    std::unique_ptr<planck::instrument::Catalog> catalog;

    if (!options.instruments.empty()) {
        catalog.reset(new planck::instrument::Catalog{});

        const Status status = catalog->load_file(
            options.instruments.data()
        );

        if (!ok(status) || catalog->size() != options.symbols) {
            const auto reason = core::to_string(status);

            std::fprintf(
                stderr,
                "planckd: invalid instrument catalog (%.*s); "
                "need exactly --symbols entries\n",
                static_cast<int>(reason.size()),
                reason.data()
            );

            return 1;
        }

        options.catalog = catalog.get();
    }

    // Held until all venue threads and their journal writers are gone.
    journal::IdentityStore identity;
    if (options.journaling()) {
        if (!apps::open_journal("planckd", options.journal.data(), options.identity_mode,
                                options.shards, identity)) {
            return 1;
        }
        const journal::RunIdentity run = identity.identity();
        options.identity_epoch = run.epoch;
        if (run.history.valid()) {
            options.venue = planck::wire::VenueId{.history_high = run.history.high,
                                                  .history_low = run.history.low,
                                                  .generation = run.generation};
        }
    }
    // An unmanaged venue has no identity to take an epoch from. It still
    // names its start, with one number for all three surfaces. Never zero,
    // which a client sends to mean "no earlier connection".
    if (options.identity_epoch == 0) {
        options.identity_epoch = sys::wall_now().raw() | 1U;
    }

    // Too big for the stack, and it must never move.
    const std::unique_ptr<Venue> venue{new Venue{}};
    std::array<std::size_t, core::kMaxShards> counts{};
    assign_symbols(*venue, options, counts);
    if (options.restricted() && !load_clients(*venue, options)) {
        return 1;
    }

    if (!start(*venue, options, counts)) {
        shut_down(*venue, options.shards);
        return 1;
    }
    apps::print_identity(identity.identity());
    print_banner(*venue, options);

    const timespec tick{.tv_sec = 0, .tv_nsec = 100'000'000};
    const std::uint32_t ticks_per_report = options.stats_seconds * 10;
    std::uint32_t ticks = 0;
    bool journal_failure_reported = false;
    bool stopped_by_failure = false;
    StallWatch watch;
    VenueWatch others;
    while (!stop.load(std::memory_order_relaxed)) {
        static_cast<void>(::nanosleep(&tick, nullptr));
        warn_of_other_venues(*venue, options, others, false);
        if (stuck_too_long(*venue, options, watch)) {
            // A shard waiting inside a command for room that will not come
            // has to be told, or it never looks at the stop flag.
            for (std::uint32_t i = 0; i < options.shards; ++i) {
                venue->shards[i].shard.abandon();
            }
            std::fprintf(stderr, "planckd: if the venue has not stopped in %u seconds it exits "
                                 "as it stands\n",
                         kStuckExitSeconds);
            static_cast<void>(std::signal(SIGALRM, leave_regardless));
            static_cast<void>(::alarm(kStuckExitSeconds));
            stopped_by_failure = true;
            break;
        }
        if (!journal_failure_reported && venue->journal.failed.get() != 0) {
            if (options.stop_on_journal_failure) {
                // A venue that cannot record what it does should not be
                // doing it (D-13). A restart rebuilds it from what the
                // journal does hold.
                std::fprintf(stderr, "planckd: THE JOURNAL HAS FAILED. The venue is stopping. "
                                     "Nothing after the last record on disk will survive.\n");
                stopped_by_failure = true;
                break;
            }
            std::fprintf(stderr, "planckd: THE JOURNAL HAS FAILED. Matching continues, but nothing "
                                 "from here on is being recorded and a restart will lose it.\n");
            journal_failure_reported = true;
        }
        if (const std::uint64_t later = venue->replication.outranked_by.get(); later != 0) {
            // Rule 4 of docs/wire_v5.md. A copy is made from a venue, so a
            // standby that followed a later generation of this history is
            // proof that this venue was replaced. It has been told, and
            // this venue stops as one whose journal failed does (S-37).
            std::fprintf(stderr,
                         "planckd: THIS VENUE HAS BEEN REPLACED. A standby has followed "
                         "generation %llu of this history and this venue is generation %llu. "
                         "The venue is stopping. Do not start it again as a venue: what it "
                         "holds beyond the venue that replaced it is not part of the history.\n",
                         static_cast<unsigned long long>(later),
                         static_cast<unsigned long long>(options.venue.generation));
            stopped_by_failure = true;
            break;
        }
        ++ticks;
        if (ticks_per_report != 0 && ticks >= ticks_per_report) {
            print_stats(*venue, options.shards);
            ticks = 0;
        }
    }

    std::printf("stopping\n");
    shut_down(*venue, options.shards);
    warn_of_other_venues(*venue, options, others, true);
    // Every thread has gone, so each shard's last word is safe to read.
    for (std::uint32_t i = 0; i < options.shards; ++i) {
        const ShardRuntime& shard = venue->shards[i];
        if (!shard.unfinished) {
            continue;
        }
        const Handover stuck = handover(shard.shard.stalled_on());
        std::fprintf(stderr, "planckd: shard %u stopped with command %llu unfinished: %s never "
                             "reached %s\n",
                     i, static_cast<unsigned long long>(shard.shard.sequence()), stuck.what,
                     stuck.taker);
        stopped_by_failure = true;
    }
    print_stats(*venue, options.shards);
    if (!stopped_by_failure && !options.book_export.empty() &&
        !export_book(*venue, options)) {
        return 1;
    }
    return stopped_by_failure ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    // Line buffered even when piped to a file, so a log is never half a
    // line behind.
    static_cast<void>(std::setvbuf(stdout, nullptr, _IOLBF, 0));

    apps::Args args(argc, argv);
    if (args.flag("--help")) {
        std::fputs(kUsage, stdout);
        return 0;
    }
    Options options;
    if (!parse_options(args, options)) {
        return 2;
    }
    return run(options);
}
