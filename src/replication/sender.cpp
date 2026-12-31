#include "planck/replication/sender.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#include "planck/core/contract.hpp"
#include "planck/sys/clock.hpp"
#include "planck/sys/error.hpp"

namespace planck::replication {

namespace {

using core::ok;
using core::Status;

// Exactly out.size() bytes of a file from `offset`. False if they are not
// all there, which for a journal means "not yet".
[[nodiscard]] bool read_at(int fd, std::uint64_t offset, std::span<std::byte> out) noexcept {
    std::size_t have = 0;
    // Bounded: every pass reads at least one byte or ends the loop.
    while (have < out.size()) {
        const ssize_t got = ::pread(fd, out.data() + have, out.size() - have,
                                    static_cast<off_t>(offset + have));
        if (got > 0) {
            have += static_cast<std::size_t>(got);
        } else if (got == 0 || errno != EINTR) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::uint64_t offset_of(std::uint64_t sequence) noexcept {
    return sizeof(journal::FileHeader) + (sequence - 1) * sizeof(journal::Record);
}

}  // namespace

std::string_view to_string(Verdict verdict) noexcept {
    switch (verdict) {
        case Verdict::Go:
            return "Go";
        case Verdict::BadVersion:
            return "BadVersion";
        case Verdict::Diverged:
            return "Diverged";
        case Verdict::Ahead:
            return "Ahead";
        case Verdict::UnknownShard:
            return "UnknownShard";
        case Verdict::WrongHistory:
            return "WrongHistory";
        case Verdict::Stale:
            return "Stale";
        case Verdict::Twin:
            return "Twin";
        case Verdict::Unmanaged:
            return "Unmanaged";
    }
    return "Unknown";
}

Sender::~Sender() noexcept {
    for (Shard& shard : shards_) {
        if (shard.fd >= 0) {
            static_cast<void>(::close(shard.fd));
        }
    }
}

Status Sender::init(const SenderConfig& config) noexcept {
    if (initialised()) {
        return Status::Duplicate;
    }
    if (config.recorder == nullptr || config.shards.empty() ||
        config.shards.size() > core::kMaxShards ||
        config.shards.size() != config.recorder->streams() || config.heartbeat.raw() == 0 ||
        config.timeout.raw() <= config.heartbeat.raw() || !config.venue.well_formed() ||
        (config.venue.managed() && (config.venue.generation == 0 || config.epoch == 0))) {
        return Status::InvalidArgument;
    }
    if (config.wait_for != WaitFor::Nothing) {
        if (config.commit.size() != config.shards.size()) {
            return Status::InvalidArgument;
        }
        for (const engine::Shard* const shard : config.commit) {
            if (shard == nullptr || !shard->commit_needs_standby()) {
                return Status::InvalidArgument;
            }
        }
    }
    for (std::size_t i = 0; i < config.shards.size(); ++i) {
        journal::Path path;
        if (const Status status = journal::shard_path(config.directory, config.shards[i], path);
            !ok(status)) {
            return status;
        }
        Shard& shard = shards_[i];
        shard.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (shard.fd < 0) {
            return sys::status_from_errno(errno);
        }
        std::array<std::byte, sizeof(journal::FileHeader)> bytes{};
        if (!read_at(shard.fd, 0, bytes)) {
            return Status::Protocol;
        }
        std::memcpy(&shard.header, bytes.data(), sizeof(shard.header));
        if (const Status status = journal::check_header(shard.header); !ok(status)) {
            return status;
        }
        if (shard.header.shard != config.shards[i].raw()) {
            return Status::InvalidArgument;
        }
    }
    if (const Status status = net::tcp_listen(config.listen, listener_); !ok(status)) {
        return status;
    }
    recorder_ = config.recorder;
    wait_for_ = config.wait_for;
    patience_ns_ = config.patience.raw();
    if (wait_for_ != WaitFor::Nothing) {
        // What the journals hold now is what the venue was rebuilt from.
        // Nobody is waiting to hear about any of it.
        for (std::size_t i = 0; i < config.shards.size(); ++i) {
            Shard& shard = shards_[i];
            shard.commit = config.commit[i];
            shard.mark = recorder_->written(i);
            shard.goal = shard.mark;
            shard.commit->note_replicated(shard.mark);
        }
    }
    heartbeat_ns_ = config.heartbeat.raw();
    timeout_ns_ = config.timeout.raw();
    clock_ = config.clock;
    venue_ = config.venue;
    epoch_ = config.epoch;
    shard_count_ = config.shards.size();
    return Status::Ok;
}

std::uint64_t Sender::now() const noexcept {
    return (clock_ != nullptr) ? clock_() : sys::monotonic_now().raw();
}

std::size_t Sender::poll() noexcept {
    PLANCK_EXPECT(initialised());
    std::size_t work = accept();
    if (state_ != State::None) {
        work += read();
    }
    if (state_ != State::None) {
        work += pump();
    }
    if (state_ != State::None && (now() - heard_ns_) > timeout_ns_) {
        ++stats_.timeouts;
        drop();
        ++work;
    }
    // With or without a standby: with none, this is what notices.
    return work + commit();
}

std::uint64_t Sender::acknowledged(const Shard& shard) const noexcept {
    return ((wait_for_ == WaitFor::Disk) ? shard.acked_synced : shard.acked_written)
        .load(std::memory_order_relaxed);
}

bool Sender::keeping_up(std::uint64_t time) noexcept {
    if (!probing_) {
        probing_ = true;
    } else {
        for (std::size_t i = 0; i < shard_count_; ++i) {
            if (acknowledged(shards_[i]) < shards_[i].goal) {
                return false;
            }
        }
        // It has all that was written when the question was put. If that
        // took no longer than the venue is prepared to wait, waiting for
        // it again will not hold anybody up.
        if ((time - probe_ns_) <= patience_ns_) {
            probing_ = false;
            return true;
        }
    }
    // Put the question, or put it again: everything written as of now.
    for (std::size_t i = 0; i < shard_count_; ++i) {
        shards_[i].goal = recorder_->written(i);
    }
    probe_ns_ = time;
    return false;
}

std::size_t Sender::commit() noexcept {
    if (wait_for_ == WaitFor::Nothing) {
        return 0;
    }
    const bool attached = state_ == State::Streaming;
    const std::uint64_t time = now();
    bool alone = alone_.load(std::memory_order_relaxed);
    if (alone && !attached) {
        probing_ = false;
    } else if (alone && keeping_up(time)) {
        alone = false;
        alone_.store(false, std::memory_order_release);
        ++stats_.rejoined;
    }
    std::size_t moved = 0;
    bool reached = true;
    for (std::size_t i = 0; i < shard_count_; ++i) {
        Shard& shard = shards_[i];
        std::uint64_t mark = shard.mark;
        if (alone) {
            // Nobody waits for the standby: whatever is written may be told.
            mark = recorder_->written(i);
        } else if (attached) {
            // A standby that came back with less than the last one had
            // does not take the mark back.
            mark = std::max(mark, acknowledged(shard));
        }
        if (mark != shard.mark) {
            shard.mark = mark;
            shard.commit->note_replicated(mark);
            ++moved;
        }
        reached = reached && (shard.mark >= shard.goal);
    }
    if (alone) {
        waiting_since_.store(0, std::memory_order_release);
        return moved;
    }
    if (reached) {
        // Everything that was written when this wait began is with the
        // standby. The next wait is for whatever has been written since.
        bool owed = false;
        for (std::size_t i = 0; i < shard_count_; ++i) {
            shards_[i].goal = recorder_->written(i);
            owed = owed || (shards_[i].goal > shards_[i].mark);
        }
        // Zero means not waiting, so a clock that reads zero is nudged.
        const std::uint64_t since = (time != 0) ? time : 1;
        waiting_since_.store(owed ? since : 0, std::memory_order_release);
        return moved;
    }
    const std::uint64_t since = waiting_since_.load(std::memory_order_relaxed);
    if (patience_ns_ != 0 && (time - since) > patience_ns_) {
        alone_.store(true, std::memory_order_release);
        probing_ = false;
        waiting_since_.store(0, std::memory_order_release);
        ++stats_.went_alone;
        ++moved;
    }
    return moved;
}

std::size_t Sender::accept() noexcept {
    net::Socket socket;
    net::Endpoint peer;
    if (!ok(net::tcp_accept(listener_, socket, peer))) {
        return 0;
    }
    if (state_ != State::None) {
        // One standby at a time. A second is not an error on its part,
        // and closing is the whole answer.
        ++stats_.refused;
        return 1;
    }
    standby_ = std::move(socket);
    state_ = State::Greeting;
    rx_length_ = 0;
    tx_length_ = 0;
    tx_sent_ = 0;
    placed_ = 0;
    turn_ = 0;
    for (std::size_t i = 0; i < shard_count_; ++i) {
        shards_[i].placed = false;
        shards_[i].acked_written.store(0, std::memory_order_release);
        shards_[i].acked_synced.store(0, std::memory_order_release);
    }
    heard_ns_ = now();
    said_ns_ = heard_ns_;
    ++stats_.connections;
    return 1;
}

void Sender::drop() noexcept {
    standby_.close();
    state_ = State::None;
    following_.store(false, std::memory_order_release);
    ++stats_.disconnects;
}

Sender::Shard* Sender::find(std::uint16_t shard) noexcept {
    for (std::size_t i = 0; i < shard_count_; ++i) {
        if (shards_[i].header.shard == shard) {
            return &shards_[i];
        }
    }
    return nullptr;
}

template <typename T>
void Sender::queue(const T& message) noexcept {
    PLANCK_EXPECT(tx_length_ + sizeof(T) <= tx_.size());
    std::memcpy(tx_.data() + tx_length_, &message, sizeof(T));
    tx_length_ += sizeof(T);
}

std::size_t Sender::read() noexcept {
    std::size_t work = 0;
    const net::IoResult result =
        standby_.receive(std::span<std::byte>{rx_}.subspan(rx_length_));
    if (result.status == Status::WouldBlock) {
        return 0;
    }
    if (!ok(result.status)) {
        drop();
        return 1;
    }
    rx_length_ += result.bytes;
    heard_ns_ = now();
    std::size_t offset = 0;
    // Bounded: each pass uses up at least a Head of the buffer.
    while (state_ != State::None) {
        const Frame frame = next_frame({rx_.data() + offset, rx_length_ - offset});
        if (frame.state == Frame::State::Partial) {
            break;
        }
        // Nothing a standby sends is longer than its Hello.
        if (frame.state == Frame::State::Bad || frame.head.length > sizeof(Hello)) {
            ++stats_.protocol_errors;
            drop();
            return work + 1;
        }
        offset += frame.bytes.size();
        handle(frame);
        ++work;
    }
    if (state_ != State::None) {
        std::memmove(rx_.data(), rx_.data() + offset, rx_length_ - offset);
        rx_length_ -= offset;
    }
    return work;
}

void Sender::handle(const Frame& frame) noexcept {
    if (state_ == State::Greeting) {
        // A standby of another version is told so, which takes no more
        // of its Hello than every version has.
        Preamble preamble;
        if (frame.head.type != Type::Hello || !unpack(frame, preamble) ||
            preamble.magic != kMagic) {
            ++stats_.protocol_errors;
            drop();
            return;
        }
        if (preamble.version != kVersion) {
            leave(Verdict::BadVersion, 0);
            return;
        }
        Hello hello;
        // A copy that names a start names all of it.
        if (!unpack(frame, hello) || !hello.venue.well_formed() ||
            (hello.venue.managed() && (hello.venue.generation == 0 || hello.epoch == 0))) {
            ++stats_.protocol_errors;
            drop();
            return;
        }
        if (const Verdict verdict = judge(hello.venue, hello.epoch); verdict != Verdict::Go) {
            leave(verdict, 0);
            return;
        }
        // Who this is, before anything else: the standby decides whether
        // to follow on that alone, and keeps it before it keeps a record.
        Hello mine;
        mine.venue = venue_;
        mine.epoch = epoch_;
        queue(mine);
        Layout layout;
        layout.shards = static_cast<std::uint16_t>(shard_count_);
        layout.head.length = static_cast<std::uint32_t>(
            sizeof(Layout) + shard_count_ * sizeof(journal::FileHeader));
        queue(layout);
        for (std::size_t i = 0; i < shard_count_; ++i) {
            queue(shards_[i].header);
        }
        state_ = State::Placing;
        return;
    }
    if (state_ == State::Placing) {
        Position position;
        if (frame.head.type != Type::Position || !unpack(frame, position)) {
            ++stats_.protocol_errors;
            drop();
            return;
        }
        place(position);
        return;
    }
    if (state_ == State::Streaming) {
        Ack ack;
        Shard* const shard = (frame.head.type == Type::Ack && unpack(frame, ack)) ? find(ack.shard)
                                                                                : nullptr;
        // An ack for more than was sent, or for less than the last one, is
        // not something a standby of this primary says.
        if (shard == nullptr || ack.synced > ack.written || ack.written >= shard->next ||
            ack.written < shard->acked_written.load(std::memory_order_relaxed) ||
            ack.synced < shard->acked_synced.load(std::memory_order_relaxed)) {
            ++stats_.protocol_errors;
            drop();
            return;
        }
        shard->acked_written.store(ack.written, std::memory_order_release);
        shard->acked_synced.store(ack.synced, std::memory_order_release);
        return;
    }
    // Leaving: whatever it says now is not listened to.
}

void Sender::place(const Position& position) noexcept {
    Shard* const shard = find(position.shard);
    if (shard == nullptr || shard->placed) {
        leave(Verdict::UnknownShard, position.shard);
        return;
    }
    const std::size_t index = static_cast<std::size_t>(shard - shards_.data());
    const std::uint64_t written = recorder_->written(index);
    if (position.records > written) {
        leave(Verdict::Ahead, position.shard);
        return;
    }
    if (position.records != 0) {
        journal::Record mine;
        std::array<std::byte, sizeof(mine)> bytes{};
        if (!read_at(shard->fd, offset_of(position.records), bytes)) {
            leave(Verdict::Diverged, position.shard);
            return;
        }
        std::memcpy(&mine, bytes.data(), sizeof(mine));
        if (mine.checksum != position.last_checksum || mine.sequence != position.records) {
            leave(Verdict::Diverged, position.shard);
            return;
        }
    }
    shard->placed = true;
    shard->next = position.records + 1;
    shard->acked_written.store(position.records, std::memory_order_release);
    ++placed_;
    if (placed_ == shard_count_) {
        VerdictMessage go;
        queue(go);
        ++stats_.verdicts[std::to_underlying(Verdict::Go)];
        state_ = State::Streaming;
        following_.store(true, std::memory_order_release);
    }
}

Verdict Sender::judge(const wire::VenueId& copy, std::uint64_t epoch) noexcept {
    if (!copy.managed()) {
        // It has followed no venue with an identity. Whether it follows
        // this one is for it to say, once it is told which this is.
        return Verdict::Go;
    }
    if (!copy.same_history(venue_)) {
        // Another history, or this venue has none to be.
        return Verdict::WrongHistory;
    }
    if (copy.generation > venue_.generation) {
        // A copy is made from a venue, so a later generation of this
        // history has run, and this one was replaced. Unlike a client's
        // word, this is taken: the link is the venue's own.
        if (copy.generation > stats_.outranked_by) {
            stats_.outranked_by = copy.generation;
        }
        return Verdict::Stale;
    }
    if (copy.generation == venue_.generation && epoch != epoch_) {
        // This generation, started twice. Nothing here says which of the
        // two is the rightful one, so the copy is not fed and nothing more.
        return Verdict::Twin;
    }
    return Verdict::Go;
}

void Sender::leave(Verdict verdict, std::uint16_t shard) noexcept {
    VerdictMessage message;
    message.verdict = verdict;
    message.shard = shard;
    queue(message);
    ++stats_.verdicts[std::to_underlying(verdict)];
    state_ = State::Leaving;
}

bool Sender::fill() noexcept {
    PLANCK_EXPECT(tx_length_ == 0);
    for (std::size_t tried = 0; tried < shard_count_; ++tried) {
        const std::size_t index = (turn_ + tried) % shard_count_;
        Shard& shard = shards_[index];
        const std::uint64_t written = recorder_->written(index);
        if (shard.next > written) {
            continue;
        }
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(written - shard.next + 1, kMaxDataRecords));
        const std::size_t bytes = count * sizeof(journal::Record);
        Data data;
        data.shard = shard.header.shard;
        data.count = count;
        data.first_sequence = shard.next;
        data.head.length = static_cast<std::uint32_t>(sizeof(Data) + bytes);
        if (!read_at(shard.fd, offset_of(shard.next), {tx_.data() + sizeof(Data), bytes})) {
            // The recorder said these were written. A file that does not
            // have them is not one to go on copying.
            ++stats_.protocol_errors;
            drop();
            return false;
        }
        std::memcpy(tx_.data(), &data, sizeof(Data));
        tx_length_ = sizeof(Data) + bytes;
        shard.next += count;
        stats_.records += count;
        turn_ = (index + 1) % shard_count_;
        return true;
    }
    return false;
}

std::size_t Sender::pump() noexcept {
    std::size_t work = 0;
    for (std::size_t i = 0; i < kMaxSendsPerPoll && state_ != State::None; ++i) {
        if (tx_sent_ == tx_length_) {
            tx_sent_ = 0;
            tx_length_ = 0;
            if (state_ == State::Leaving) {
                // It has been told why. Nothing more to say to it.
                drop();
                return work + 1;
            }
            if (state_ != State::Streaming) {
                break;
            }
            if (!fill()) {
                if (state_ == State::Streaming && (now() - said_ns_) >= heartbeat_ns_) {
                    queue(Heartbeat{});
                } else {
                    break;
                }
            }
            if (state_ == State::None) {
                break;
            }
        }
        const net::IoResult result = standby_.send(
            std::span<const std::byte>{tx_}.subspan(tx_sent_, tx_length_ - tx_sent_));
        if (result.status == Status::WouldBlock) {
            break;
        }
        if (!ok(result.status)) {
            drop();
            return work + 1;
        }
        tx_sent_ += result.bytes;
        stats_.bytes += result.bytes;
        said_ns_ = now();
        ++work;
    }
    return work;
}

}  // namespace planck::replication
