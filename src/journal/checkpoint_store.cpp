#include "planck/journal/checkpoint_store.hpp"

#include <cerrno>
#include <cstdio>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "planck/journal/checkpoint_scan.hpp"
#include "planck/journal/format.hpp"
#include "planck/sys/error.hpp"

namespace planck::journal {
namespace {

using core::ok;
using core::Status;

class Fd {
public:
    explicit Fd(int fd) noexcept
        : fd_(fd) {}

    ~Fd() noexcept {
        if (fd_ >= 0) {
            static_cast<void>(::close(fd_));
        }
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    [[nodiscard]] int get() const noexcept {
        return fd_;
    }

private:
    int fd_;
};

[[nodiscard]] Status sync_fd(int fd) noexcept {
    int result;

    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);

    return result == 0
        ? Status::Ok
        : sys::status_from_errno(errno);
}

[[nodiscard]] Status load(
    int directory,
    Checkpoint& value
) noexcept {
    const Fd file{
        ::openat(
            directory,
            kCheckpointFile,
            O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW
        )
    };

    if (file.get() < 0) {
        return sys::status_from_errno(errno);
    }

    struct stat info{};

    if (::fstat(file.get(), &info) != 0) {
        return sys::status_from_errno(errno);
    }

    if (!S_ISREG(info.st_mode) ||
        info.st_size != static_cast<off_t>(sizeof(value))) {
        return Status::Protocol;
    }

    auto* bytes = reinterpret_cast<std::byte*>(&value);

    std::size_t done = 0;

    while (done < sizeof(value)) {
        const ssize_t got = ::read(
            file.get(),
            bytes + done,
            sizeof(value) - done
        );

        if (got < 0 && errno == EINTR) {
            continue;
        }

        if (got <= 0) {
            return Status::Io;
        }

        done += static_cast<std::size_t>(got);
    }

    return validate_checkpoint(value);
}

[[nodiscard]] Status absent(
    int directory,
    const char* name
) noexcept {
    struct stat info{};

    if (::fstatat(
            directory,
            name,
            &info,
            AT_SYMLINK_NOFOLLOW
        ) == 0) {
        return Status::Duplicate;
    }

    return errno == ENOENT
        ? Status::Ok
        : sys::status_from_errno(errno);
}

[[nodiscard]] Status publish(
    int directory,
    const Checkpoint& value
) noexcept {
    if (::unlinkat(directory, kCheckpointTemp, 0) != 0 &&
        errno != ENOENT) {
        return sys::status_from_errno(errno);
    }

    const Fd file{
        ::openat(
            directory,
            kCheckpointTemp,
            O_WRONLY | O_CREAT | O_EXCL |
                O_CLOEXEC | O_NOFOLLOW,
            0600
        )
    };

    if (file.get() < 0) {
        return sys::status_from_errno(errno);
    }

    const auto* bytes =
        reinterpret_cast<const std::byte*>(&value);

    std::size_t done = 0;

    while (done < sizeof(value)) {
        const ssize_t put = ::write(
            file.get(),
            bytes + done,
            sizeof(value) - done
        );

        if (put < 0 && errno == EINTR) {
            continue;
        }

        if (put <= 0) {
            return put == 0
                ? Status::Io
                : sys::status_from_errno(errno);
        }

        done += static_cast<std::size_t>(put);
    }

    if (const Status status = sync_fd(file.get());
        !ok(status)) {
        return status;
    }

    // Unlike rename, linkat cannot replace
    // an existing baseline.
    if (::linkat(
            directory,
            kCheckpointTemp,
            directory,
            kCheckpointFile,
            0
        ) != 0) {
        return sys::status_from_errno(errno);
    }

    if (::unlinkat(directory, kCheckpointTemp, 0) != 0) {
        return sys::status_from_errno(errno);
    }

    return sync_fd(directory);
}

[[nodiscard]] Status scan(
    int directory,
    CheckpointReport& report,
    bool capture
) noexcept {
    const std::uint32_t count =
        report.checkpoint.shards;

    for (std::size_t i = 0;
         i < core::kMaxShards;
         ++i) {
        const core::ShardId shard{
            static_cast<std::uint8_t>(i)
        };

        if (i >= count) {
            Path path;

            const Status status =
                shard_path(".", shard, path);

            if (!ok(status)) {
                return status;
            }

            const Status missing =
                absent(directory, path.c_str());

            if (!ok(missing)) {
                return missing == Status::Duplicate
                    ? Status::Protocol
                    : missing;
            }

            continue;
        }

        const ShardPrefix* expected =
            capture
                ? nullptr
                : &report.checkpoint.prefix[i];

        const Status status = scan_checkpoint_shard(
            directory,
            shard,
            expected,
            capture,
            report.latest[i]
        );

        if (!ok(status)) {
            return status;
        }
    }

    return Status::Ok;
}

}  // namespace

Status capture_checkpoint(
    const char* directory,
    std::uint32_t shards,
    CheckpointReport& out
) noexcept {
    if (shards == 0 || shards > core::kMaxShards) {
        return Status::InvalidArgument;
    }

    IdentityStore lock;

    Status status = lock.begin(
        directory,
        IdentityMode::InspectExisting
    );

    if (!ok(status)) {
        return status;
    }

    const Fd dir{
        ::open(
            directory,
            O_RDONLY | O_DIRECTORY |
                O_CLOEXEC | O_NOFOLLOW
        )
    };

    if (dir.get() < 0) {
        return sys::status_from_errno(errno);
    }

    status = absent(dir.get(), kCheckpointFile);

    if (!ok(status)) {
        return status;
    }

    CheckpointReport report;

    report.current = lock.identity();

    report.checkpoint.identity = report.current;
    report.checkpoint.shards = shards;

    status = scan(dir.get(), report, true);

    if (!ok(status)) {
        return status;
    }

    // Make journal directory entries durable before
    // publishing checkpoint evidence.
    status = sync_fd(dir.get());

    if (!ok(status)) {
        return status;
    }

    report.checkpoint.prefix = report.latest;

    report.checkpoint.checksum =
        checkpoint_checksum(report.checkpoint);

    status = publish(dir.get(), report.checkpoint);

    if (ok(status)) {
        out = report;
    }

    return status;
}

Status verify_checkpoint(
    const char* directory,
    CheckpointReport& out
) noexcept {
    IdentityStore lock;

    Status status = lock.begin(
        directory,
        IdentityMode::InspectExisting
    );

    if (!ok(status)) {
        return status;
    }

    const Fd dir{
        ::open(
            directory,
            O_RDONLY | O_DIRECTORY |
                O_CLOEXEC | O_NOFOLLOW
        )
    };

    if (dir.get() < 0) {
        return sys::status_from_errno(errno);
    }

    CheckpointReport report;

    report.current = lock.identity();

    status = load(dir.get(), report.checkpoint);

    if (ok(status)) {
        status = compare_identity(
            report.checkpoint,
            report.current
        );
    }

    if (ok(status)) {
        status = scan(dir.get(), report, false);
    }

    if (ok(status)) {
        out = report;
    }

    return status;
}

}  // namespace planck::journal
