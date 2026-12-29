#include "planck/journal/recorder.hpp"

#include <sched.h>

#include "planck/core/contract.hpp"
#include "planck/core/hint.hpp"
#include "planck/sys/clock.hpp"
#include "planck/sys/cpu.hpp"

namespace planck::journal {

using core::ok;
using core::Status;

Status Recorder::init(const RecorderConfig& config) noexcept {
    if (initialised()) {
        return Status::Duplicate;
    }
    if (config.shards.empty() || config.shards.size() > core::kMaxShards ||
        config.fingerprints.size() != config.shards.size()) {
        return Status::InvalidArgument;
    }
    if (config.pin) {
        sys::HotThreadReport report;
        const sys::HotThreadConfig thread{.cpu = config.cpu, .name = "planck-journal"};
        if (const Status status = sys::configure_hot_thread(thread, report); !ok(status)) {
            return status;
        }
    }

    for (std::size_t i = 0; i < config.shards.size(); ++i) {
        engine::Shard* const shard = config.shards[i];
        if (shard == nullptr || !shard->initialised() || !shard->journaling()) {
            return Status::InvalidArgument;
        }
        Path path;
        if (const Status status = shard_path(config.directory, shard->id(), path); !ok(status)) {
            return status;
        }
        Stream& stream = streams_[i];
        if (const Status status = stream.writer.open(path.c_str(), shard->id(),
                                                     config.fingerprints[i]);
            !ok(status)) {
            return status;
        }
        // The file and the shard must agree on where they are. If they do
        // not, the shard was not rebuilt from this file, and appending to it
        // would produce a journal that replays into something else.
        if (stream.writer.next_sequence() != (shard->sequence() + 1)) {
            return Status::Protocol;
        }
        // What the file already holds is what the shard was rebuilt from.
        // Make sure of it, and say so: the shard's consumers may now tell
        // the world about anything up to here. A replay has said so
        // already, command by command (F-45), so after one this changes
        // nothing.
        if (const Status status = stream.writer.sync(); !ok(status)) {
            return status;
        }
        shard->note_durable(shard->sequence());
        stream.shard = shard;
        stream.unsynced = false;
        stream.written.store(stream.writer.next_sequence() - 1, std::memory_order_release);
        stats_.truncated_bytes += stream.writer.truncated_bytes();
    }

    sync_interval_ns_ = config.sync_interval.raw();
    clock_ = config.clock;
    // A sync interval is cut into at most 512 groups of records, so the
    // kMaxWaiting a stream can hold are enough even if a sync comes late.
    resolution_ns_ = sync_interval_ns_ / 512;
    if (resolution_ns_ < kDurableResolutionNs) {
        resolution_ns_ = kDurableResolutionNs;
    }
    last_sync_ns_ = now();
    idle_ = config.idle;
    stream_count_ = config.shards.size();
    return Status::Ok;
}

std::size_t Recorder::poll() noexcept {
    PLANCK_EXPECT(initialised());

    // Read before anything is taken, so that a record's wait is measured
    // from no later than the moment it was taken.
    const std::uint64_t started = now();
    std::size_t taken = 0;
    for (std::size_t i = 0; i < stream_count_; ++i) {
        Stream& stream = streams_[i];
        const std::size_t drained = stream.shard->journal().drain(
            kMaxRecordsPerPoll, [this, &stream](const engine::JournalEntry& entry) noexcept {
                if (failed_) {
                    ++stats_.discarded;
                    return;
                }
                if (const Status status = stream.writer.append(entry); !ok(status)) {
                    fail(status);
                    ++stats_.discarded;
                    return;
                }
                ++stats_.records;
            });
        taken += drained;
        if (drained == 0 || failed_) {
            continue;
        }
        // One write per shard per pass, however many records arrived. Under
        // load the batches grow on their own.
        const std::size_t pending = stream.writer.buffered_bytes();
        if (const Status status = stream.writer.flush(); !ok(status)) {
            fail(status);
            continue;
        }
        stats_.bytes += pending;
        ++stats_.writes;
        stream.unsynced = true;
        stream.written.store(stream.writer.next_sequence() - 1, std::memory_order_release);
        note_taken(stream, started, drained);
    }

    if (!failed_) {
        const std::uint64_t time = now();
        if (sync_interval_ns_ == 0 || (time - last_sync_ns_) >= sync_interval_ns_) {
            sync_all();
            last_sync_ns_ = time;
        }
    }
    return taken;
}

std::uint64_t Recorder::now() const noexcept {
    return (clock_ != nullptr) ? clock_() : sys::monotonic_now().raw();
}

void Recorder::note_taken(Stream& stream, std::uint64_t taken_ns, std::uint64_t records) noexcept {
    if (stream.waiting_count != 0) {
        Waiting& last = stream.waiting[stream.waiting_count - 1];
        // Close enough to the last group to share its time, or no room for
        // a group of its own. Either way it is timed from the earlier
        // moment, which can only make its wait look longer.
        if (taken_ns - last.taken_ns < resolution_ns_ || stream.waiting_count == kMaxWaiting) {
            last.records += records;
            return;
        }
    }
    stream.waiting[stream.waiting_count] = Waiting{taken_ns, records};
    ++stream.waiting_count;
}

void Recorder::run(const std::atomic<bool>& stop) noexcept {
    PLANCK_EXPECT(initialised());
    while (!stop.load(std::memory_order_relaxed)) {
        if (poll() == 0) {
            idle();
        }
    }
    finish();
}

void Recorder::finish() noexcept {
    PLANCK_EXPECT(initialised());
    constexpr int kMaxPasses = 100'000;
    for (int pass = 0; pass < kMaxPasses && poll() != 0; ++pass) {
    }
    if (!failed_) {
        sync_all();
    }
}

void Recorder::sync_all() noexcept {
    for (std::size_t i = 0; i < stream_count_ && !failed_; ++i) {
        Stream& stream = streams_[i];
        if (!stream.unsynced) {
            continue;
        }
        const std::uint64_t before = now();
        syncing_since_.store(before | 1U, std::memory_order_release);
        const Status synced = stream.writer.sync();
        const std::uint64_t safe = now();
        syncing_since_.store(0, std::memory_order_release);
        if (!ok(synced)) {
            fail(synced);
            return;
        }
        stream.unsynced = false;
        ++stats_.syncs;
        sync_times_.record(safe - before);
        // Everything this stream was waiting with is on disk as of now.
        for (std::size_t group = 0; group < stream.waiting_count; ++group) {
            const Waiting& waiting = stream.waiting[group];
            durable_times_.record(safe - waiting.taken_ns, waiting.records);
        }
        stream.waiting_count = 0;
        // The commit boundary. Only now may anyone be told what these
        // commands did.
        stream.shard->note_durable(stream.writer.next_sequence() - 1);
    }
}

void Recorder::fail(Status status) noexcept {
    if (!failed_) {
        failed_ = true;
        error_ = status;
        // Every shard, not only the one whose file it was: the recorder
        // stops as a whole.
        for (std::size_t i = 0; i < stream_count_; ++i) {
            streams_[i].shard->note_journal_failed();
        }
    }
}

void Recorder::idle() const noexcept {
    if (idle_ == engine::IdlePolicy::Spin) {
        core::cpu_relax();
    } else {
        static_cast<void>(::sched_yield());
    }
}

}  // namespace planck::journal
