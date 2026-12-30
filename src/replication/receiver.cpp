#include "planck/replication/receiver.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "planck/core/contract.hpp"
#include "planck/engine/messages.hpp"
#include "planck/sys/clock.hpp"
#include "planck/sys/error.hpp"

namespace planck::replication {

namespace {

using core::ok;
using core::Status;

constexpr std::uint64_t kHeaderBytes = sizeof(journal::FileHeader);
constexpr std::uint64_t kRecordBytes = sizeof(journal::Record);

[[nodiscard]] bool read_at(int fd, std::uint64_t offset, std::span<std::byte> out) noexcept {
    std::size_t have = 0;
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

[[nodiscard]] bool write_at(int fd, std::uint64_t offset, std::span<const std::byte> in) noexcept {
    std::size_t done = 0;
    while (done < in.size()) {
        const ssize_t put = ::pwrite(fd, in.data() + done, in.size() - done,
                                     static_cast<off_t>(offset + done));
        if (put > 0) {
            done += static_cast<std::size_t>(put);
        } else if (put == 0 || errno != EINTR) {
            return false;
        }
    }
    return true;
}

// What the standby says of a primary it will not follow.
[[nodiscard]] Verdict refusal(wire::Verdict verdict) noexcept {
    switch (verdict) {
        case wire::Verdict::WrongHistory:
            return Verdict::WrongHistory;
        case wire::Verdict::Stale:
            return Verdict::Stale;
        case wire::Verdict::Twin:
            return Verdict::Twin;
        case wire::Verdict::Unmanaged:
            return Verdict::Unmanaged;
        case wire::Verdict::Same:
        case wire::Verdict::First:
        case wire::Verdict::Newer:
            break;
    }
    return Verdict::Go;
}

}  // namespace

Receiver::~Receiver() noexcept {
    for (Shard& shard : shards_) {
        if (shard.fd >= 0) {
            static_cast<void>(::close(shard.fd));
        }
    }
}

Status Receiver::init(const ReceiverConfig& config) noexcept {
    if (initialised()) {
        return Status::Duplicate;
    }
    if (config.directory.empty() || config.directory.size() >= directory_.size() ||
        config.primary.port == 0 || config.retry.raw() == 0 || config.heartbeat.raw() == 0 ||
        config.timeout.raw() <= config.heartbeat.raw() ||
        (config.identity != nullptr && !config.identity->is_open())) {
        return Status::InvalidArgument;
    }
    std::memcpy(directory_.data(), config.directory.data(), config.directory.size());
    struct stat info {};
    if (::stat(directory_.data(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        directory_.fill('\0');
        return Status::NotFound;
    }
    primary_ = config.primary;
    identity_ = config.identity;
    follows_ = wire::Following{};
    follows_.allow_unmanaged = config.allow_unmanaged;
    if (identity_ != nullptr && identity_->identity().history.valid()) {
        // What the copy followed before this process began. Nothing has
        // been accepted yet, so it is a floor and not a start: the same
        // start may come back, and so may a later one.
        const journal::RunIdentity kept = identity_->identity();
        follows_.venue = wire::VenueId{.history_high = kept.history.high,
                                       .history_low = kept.history.low,
                                       .generation = kept.generation};
        follows_.epoch = kept.epoch;
    }
    sync_interval_ns_ = config.sync_interval.raw();
    retry_ns_ = config.retry.raw();
    timeout_ns_ = config.timeout.raw();
    heartbeat_ns_ = config.heartbeat.raw();
    clock_ = config.clock;
    directory_length_ = config.directory.size();
    return Status::Ok;
}

std::uint64_t Receiver::now() const noexcept {
    return (clock_ != nullptr) ? clock_() : sys::monotonic_now().raw();
}

std::size_t Receiver::poll() noexcept {
    PLANCK_EXPECT(initialised());
    if (refused_) {
        return 0;
    }
    const std::uint64_t time = now();
    std::size_t work = 0;
    switch (link_) {
        case Link::Down:
            if (time >= retry_at_ns_) {
                connect(time);
                ++work;
            }
            return work;
        case Link::Connecting: {
            const Status status = socket_.connect_status();
            if (ok(status)) {
                Hello hello;
                hello.venue = follows_.venue;
                hello.epoch = follows_.epoch;
                if (say(hello)) {
                    link_ = Link::Greeted;
                    heard_ns_ = time;
                }
                ++work;
            } else if (status != Status::WouldBlock || (time - heard_ns_) > timeout_ns_) {
                failed(time);
                ++work;
            }
            return work;
        }
        case Link::Greeted:
        case Link::Met:
        case Link::Placed:
        case Link::Streaming:
            break;
    }

    work += read(time);
    if (link_ == Link::Down || refused_) {
        return work;
    }
    if (unsynced_ && (sync_interval_ns_ == 0 || (time - last_sync_ns_) >= sync_interval_ns_)) {
        sync();
        last_sync_ns_ = time;
        ++work;
    }
    if (link_ == Link::Streaming) {
        work += acknowledge(time);
    }
    if (link_ != Link::Down && (time - heard_ns_) > timeout_ns_) {
        failed(time);
        ++work;
    }
    return work;
}

void Receiver::finish() noexcept {
    if (unsynced_) {
        sync();
    }
}

void Receiver::connect(std::uint64_t time) noexcept {
    if (!ok(net::tcp_connect_start(primary_, socket_))) {
        failed(time);
        return;
    }
    link_ = Link::Connecting;
    rx_length_ = 0;
    heard_ns_ = time;
    said_ns_ = time;
}

void Receiver::failed(std::uint64_t time) noexcept {
    socket_.close();
    link_ = Link::Down;
    retry_at_ns_ = time + retry_ns_;
    ++stats_.failures;
}

void Receiver::refuse(Verdict verdict, std::uint16_t shard) noexcept {
    socket_.close();
    link_ = Link::Down;
    refused_ = true;
    verdict_ = verdict;
    refused_shard_ = shard;
}

template <typename T>
bool Receiver::say(const T& message) noexcept {
    std::array<std::byte, sizeof(T)> bytes;
    std::memcpy(bytes.data(), &message, sizeof(T));
    const net::IoResult result = socket_.send(bytes);
    // These are a few bytes each, and few of them: a kernel that will not
    // take one whole is a link that is not working.
    if (!ok(result.status) || result.bytes != bytes.size()) {
        failed(now());
        return false;
    }
    said_ns_ = now();
    return true;
}

std::size_t Receiver::read(std::uint64_t time) noexcept {
    std::size_t work = 0;
    const net::IoResult result = socket_.receive(std::span<std::byte>{rx_}.subspan(rx_length_));
    if (result.status == Status::WouldBlock) {
        return 0;
    }
    if (!ok(result.status)) {
        failed(time);
        return 1;
    }
    rx_length_ += result.bytes;
    heard_ns_ = time;
    std::size_t offset = 0;
    // Bounded: each pass uses up at least a Head of the buffer.
    while (link_ != Link::Down && !refused_) {
        const Frame frame = next_frame({rx_.data() + offset, rx_length_ - offset});
        if (frame.state == Frame::State::Partial) {
            break;
        }
        if (frame.state == Frame::State::Bad) {
            failed(time);
            return work + 1;
        }
        offset += frame.bytes.size();
        handle(frame);
        ++work;
    }
    if (link_ != Link::Down && !refused_) {
        std::memmove(rx_.data(), rx_.data() + offset, rx_length_ - offset);
        rx_length_ -= offset;
    }
    return work;
}

void Receiver::handle(const Frame& frame) noexcept {
    if (frame.head.type == Type::Verdict) {
        VerdictMessage message;
        if (!unpack(frame, message) || std::to_underlying(message.verdict) >= kVerdictCount) {
            failed(now());
        } else if (message.verdict != Verdict::Go) {
            refuse(message.verdict, message.shard);
        } else if (link_ == Link::Placed) {
            link_ = Link::Streaming;
            ++stats_.attached;
        } else {
            failed(now());
        }
        return;
    }
    if (link_ == Link::Greeted && frame.head.type == Type::Hello) {
        meet(frame);
        return;
    }
    if (link_ == Link::Met && frame.head.type == Type::Layout) {
        if (adopt(frame) && !refused_) {
            link_ = Link::Placed;
        }
        return;
    }
    if (link_ == Link::Streaming && frame.head.type == Type::Data) {
        take(frame);
        return;
    }
    if (link_ == Link::Streaming && frame.head.type == Type::Heartbeat) {
        return;
    }
    failed(now());
}

void Receiver::meet(const Frame& frame) noexcept {
    Preamble preamble;
    if (!unpack(frame, preamble) || preamble.magic != kMagic) {
        failed(now());
        return;
    }
    if (preamble.version != kVersion) {
        refuse(Verdict::BadVersion, 0);
        return;
    }
    Hello hello;
    // A venue with an identity names a start: a generation and an epoch.
    if (!unpack(frame, hello) || !hello.venue.well_formed() ||
        (hello.venue.managed() && (hello.venue.generation == 0 || hello.epoch == 0))) {
        failed(now());
        return;
    }
    const wire::Verdict verdict = follows_.judge(hello.venue, hello.epoch);
    if (!wire::accepted(verdict)) {
        refuse(refusal(verdict), 0);
        return;
    }
    if (hello.venue.managed()) {
        // On the disk before a record is taken, and so before one is
        // acknowledged. The store has rules of its own, which agree with
        // the judgement above wherever both speak, and one more: files
        // here that no history owns are not given this one.
        const Status kept =
            (identity_ == nullptr)
                ? Status::InvalidArgument
                : identity_->keep(journal::RunIdentity{
                      journal::HistoryId{hello.venue.history_high, hello.venue.history_low},
                      hello.venue.generation, hello.epoch});
        if (kept == Status::InvalidArgument) {
            refuse(Verdict::WrongHistory, 0);
        } else if (kept == Status::OutOfRange) {
            refuse(Verdict::Stale, 0);
        } else if (kept == Status::Duplicate) {
            refuse(Verdict::Twin, 0);
        } else if (!ok(kept)) {
            failed(now());
        }
        if (!ok(kept)) {
            return;
        }
    }
    static_cast<void>(follows_.take(hello.venue, hello.epoch));
    link_ = Link::Met;
}

Status Receiver::open(Shard& shard, const journal::FileHeader& header) noexcept {
    journal::Path path;
    const std::string_view directory{directory_.data(), directory_length_};
    const core::ShardId id{static_cast<std::uint8_t>(header.shard)};
    if (const Status status = journal::shard_path(directory, id, path); !ok(status)) {
        return status;
    }
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        return sys::status_from_errno(errno);
    }
    shard.fd = fd;
    shard.header = header;
    struct stat info {};
    if (::fstat(fd, &info) != 0) {
        return sys::status_from_errno(errno);
    }
    const auto size = static_cast<std::uint64_t>(info.st_size);
    std::array<std::byte, kHeaderBytes> bytes{};
    if (size < kHeaderBytes) {
        // New here, or cut short before its header was whole. Begin it
        // with the primary's own header, so the files match from byte 0.
        std::memcpy(bytes.data(), &header, sizeof(header));
        if (::ftruncate(fd, 0) != 0 || !write_at(fd, 0, bytes) || ::fdatasync(fd) != 0) {
            return sys::status_from_errno(errno);
        }
        return Status::Ok;
    }
    if (!read_at(fd, 0, bytes) || std::memcmp(bytes.data(), &header, sizeof(header)) != 0) {
        return Status::Protocol;  // some other journal
    }

    // Count the records that are whole and in order, and cut off whatever
    // comes after: a record this standby was half way through writing when
    // it last stopped.
    std::uint64_t records = 0;
    std::uint32_t checksum = 0;
    const std::uint64_t held = (size - kHeaderBytes) / kRecordBytes;
    std::array<std::byte, kRecordBytes> raw{};
    for (std::uint64_t i = 0; i < held; ++i) {
        journal::Record record;
        engine::JournalEntry entry;
        if (!read_at(fd, kHeaderBytes + i * kRecordBytes, raw)) {
            break;
        }
        std::memcpy(&record, raw.data(), sizeof(record));
        if (!journal::decode(record, entry) || record.sequence != i + 1) {
            break;
        }
        records = i + 1;
        checksum = record.checksum;
    }
    const std::uint64_t valid = kHeaderBytes + records * kRecordBytes;
    if (size != valid) {
        if (::ftruncate(fd, static_cast<off_t>(valid)) != 0) {
            return sys::status_from_errno(errno);
        }
        stats_.truncated_bytes += size - valid;
    }
    // A standby that was killed may have left these in the kernel's hands
    // and not on the disk. They are about to be called synced: make it so.
    if (::fdatasync(fd) != 0) {
        return sys::status_from_errno(errno);
    }
    ++stats_.syncs;
    shard.written = records;
    shard.synced = records;
    shard.last_checksum = checksum;
    return Status::Ok;
}

bool Receiver::adopt(const Frame& frame) noexcept {
    Layout layout;
    if (!unpack(frame, layout) || layout.shards == 0 || layout.shards > core::kMaxShards ||
        frame.bytes.size() != sizeof(Layout) + layout.shards * kHeaderBytes) {
        failed(now());
        return false;
    }
    for (std::size_t i = 0; i < layout.shards; ++i) {
        // Not a local: see the note on incoming_.
        journal::FileHeader& header = incoming_;
        std::memcpy(&header, frame.bytes.data() + sizeof(Layout) + i * kHeaderBytes,
                    sizeof(header));
        if (!ok(journal::check_header(header))) {
            failed(now());
            return false;
        }
        Shard& shard = shards_[i];
        if (shard_count_ != 0) {
            // Seen before: it must be the same venue as last time.
            if (layout.shards != shard_count_ ||
                std::memcmp(&shard.header, &header, sizeof(header)) != 0) {
                refuse(Verdict::UnknownShard, header.shard);
                return false;
            }
            continue;
        }
        const Status status = open(shard, header);
        if (status == Status::Protocol) {
            refuse(Verdict::Diverged, header.shard);
            return false;
        }
        if (!ok(status)) {
            failed(now());
            return false;
        }
    }
    shard_count_ = layout.shards;
    for (std::size_t i = 0; i < shard_count_; ++i) {
        Shard& shard = shards_[i];
        Position position;
        position.shard = shard.header.shard;
        position.records = shard.written;
        position.last_checksum = shard.last_checksum;
        if (!say(position)) {
            return false;
        }
        // Nothing said yet about what is on disk: the first acknowledgement
        // goes as soon as the primary says go, news or not. A primary whose
        // answers wait for this standby's disk needs to hear it.
        shard.acked_written = kNothingSaid;
        shard.acked_synced = kNothingSaid;
    }
    return true;
}

void Receiver::take(const Frame& frame) noexcept {
    Data data;
    Shard* shard = nullptr;
    if (unpack(frame, data)) {
        for (std::size_t i = 0; i < shard_count_; ++i) {
            shard = (shards_[i].header.shard == data.shard) ? &shards_[i] : shard;
        }
    }
    const std::span<const std::byte> records = frame.bytes.subspan(
        std::min(frame.bytes.size(), sizeof(Data)));
    if (shard == nullptr || data.count == 0 || data.count > kMaxDataRecords ||
        records.size() != data.count * kRecordBytes || data.first_sequence != shard->written + 1) {
        failed(now());
        return;
    }
    // Every record is checked before any of them is written: what goes
    // into this file has to be a journal a venue can be rebuilt from.
    std::uint32_t checksum = 0;
    for (std::uint32_t i = 0; i < data.count; ++i) {
        journal::Record record;
        engine::JournalEntry entry;
        std::memcpy(&record, records.data() + i * kRecordBytes, sizeof(record));
        if (!journal::decode(record, entry) || record.sequence != data.first_sequence + i) {
            failed(now());
            return;
        }
        checksum = record.checksum;
    }
    if (!write_at(shard->fd, kHeaderBytes + shard->written * kRecordBytes, records)) {
        failed(now());
        return;
    }
    shard->written += data.count;
    shard->last_checksum = checksum;
    unsynced_ = true;
    stats_.records += data.count;
    stats_.bytes += records.size();
}

void Receiver::sync() noexcept {
    for (std::size_t i = 0; i < shard_count_; ++i) {
        Shard& shard = shards_[i];
        if (shard.synced == shard.written) {
            continue;
        }
        if (::fdatasync(shard.fd) != 0) {
            return;  // not synced, and not said to be. The next pass tries again.
        }
        shard.synced = shard.written;
        ++stats_.syncs;
    }
    unsynced_ = false;
}

std::size_t Receiver::acknowledge(std::uint64_t time) noexcept {
    std::size_t sent = 0;
    const bool keep_alive = (time - said_ns_) >= heartbeat_ns_;
    for (std::size_t i = 0; i < shard_count_ && link_ == Link::Streaming; ++i) {
        Shard& shard = shards_[i];
        const bool news =
            shard.written != shard.acked_written || shard.synced != shard.acked_synced;
        if (!news && !(keep_alive && i == 0)) {
            continue;
        }
        Ack ack;
        ack.shard = shard.header.shard;
        ack.written = shard.written;
        ack.synced = shard.synced;
        if (!say(ack)) {
            break;
        }
        shard.acked_written = shard.written;
        shard.acked_synced = shard.synced;
        ++sent;
    }
    return sent;
}

}  // namespace planck::replication
