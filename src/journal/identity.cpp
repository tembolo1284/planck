#include "planck/journal/identity.hpp"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <type_traits>

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include "planck/journal/format.hpp"
#include "planck/sys/error.hpp"

namespace planck::journal {
namespace {

using core::ok;
using core::Status;

constexpr std::array<char, 8> kMagic{
    'P', 'L', 'N', 'K', 'I', 'D', '0', '1'
};

constexpr std::uint32_t kVersion = 1;

struct IdentityRecord {
    std::array<char, 8> magic = kMagic;
    std::uint32_t version = kVersion;
    std::uint32_t reserved = 0;
    HistoryId history{};
    std::uint64_t generation = 0;
    std::uint64_t epoch = 0;
    std::array<std::uint8_t, 12> reserved_tail{};
    std::uint32_t checksum = 0;
};

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(IdentityRecord) == 64);
static_assert(offsetof(IdentityRecord, checksum) == 60);
static_assert(std::has_unique_object_representations_v<IdentityRecord>);

class Fd {
public:
    explicit Fd(int fd) noexcept : fd_(fd) {}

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

    [[nodiscard]] int release() noexcept {
        const int result = fd_;
        fd_ = -1;
        return result;
    }

private:
    int fd_;
};

[[nodiscard]] std::uint32_t checksum(
    const IdentityRecord& record
) noexcept {
    const auto* bytes =
        reinterpret_cast<const std::byte*>(&record);

    return crc32c({
        bytes,
        offsetof(IdentityRecord, checksum)
    });
}

[[nodiscard]] Status sync_fd(int fd) noexcept {
    int result;

    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);

    return result == 0
        ? Status::Ok
        : sys::status_from_errno(errno);
}

[[nodiscard]] Status random_bytes(
    void* data,
    std::size_t size
) noexcept {
    auto* bytes = static_cast<std::byte*>(data);
    std::size_t done = 0;

    while (done < size) {
        const ssize_t got =
            ::getrandom(bytes + done, size - done, 0);

        if (got < 0 && errno == EINTR) {
            continue;
        }

        if (got < 0) {
            return sys::status_from_errno(errno);
        }

        if (got == 0) {
            return Status::Io;
        }

        done += static_cast<std::size_t>(got);
    }

    return Status::Ok;
}

[[nodiscard]] Status regular_file(
    int fd,
    struct stat& info
) noexcept {
    if (::fstat(fd, &info) != 0) {
        return sys::status_from_errno(errno);
    }

    return S_ISREG(info.st_mode)
        ? Status::Ok
        : Status::Protocol;
}

[[nodiscard]] Status read_record(
    int directory,
    IdentityRecord& record
) noexcept {
    const Fd file{
        ::openat(
            directory,
            kIdentityFile,
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK
        )
    };

    if (file.get() < 0) {
        return sys::status_from_errno(errno);
    }

    struct stat info{};

    if (const Status status = regular_file(file.get(), info);
        !ok(status)) {
        return status;
    }

    if (info.st_size != static_cast<off_t>(sizeof(record))) {
        return Status::Protocol;
    }

    auto* bytes = reinterpret_cast<std::byte*>(&record);
    std::size_t done = 0;

    while (done < sizeof(record)) {
        const ssize_t got = ::read(
            file.get(),
            bytes + done,
            sizeof(record) - done
        );

        if (got < 0 && errno == EINTR) {
            continue;
        }

        if (got < 0) {
            return sys::status_from_errno(errno);
        }

        if (got == 0) {
            return Status::Protocol;
        }

        done += static_cast<std::size_t>(got);
    }

    if (record.magic != kMagic ||
        record.checksum != checksum(record)) {
        return Status::Protocol;
    }

    if (record.version != kVersion) {
        return Status::Unsupported;
    }

    if (record.reserved != 0 ||
        record.reserved_tail != std::array<std::uint8_t, 12>{} ||
        !record.history.valid() ||
        record.generation == 0 ||
        record.epoch == 0) {
        return Status::Protocol;
    }

    return Status::Ok;
}

// New histories require a dedicated directory. A legacy journal, even
// one with no records, must not silently become a different history.
[[nodiscard]] Status empty_for_creation(
    int directory
) noexcept {
    const int scan_fd = ::openat(
        directory,
        ".",
        O_RDONLY | O_DIRECTORY | O_CLOEXEC
    );

    if (scan_fd < 0) {
        return sys::status_from_errno(errno);
    }

    DIR* const scan = ::fdopendir(scan_fd);

    if (scan == nullptr) {
        const Status status = sys::status_from_errno(errno);
        static_cast<void>(::close(scan_fd));
        return status;
    }

    Status status = Status::Ok;

    for (;;) {
        errno = 0;

        const dirent* entry = ::readdir(scan);

        if (entry == nullptr) {
            if (errno != 0) {
                status = sys::status_from_errno(errno);
            }

            break;
        }

        const char* name = entry->d_name;

        if (std::strcmp(name, ".") != 0 &&
            std::strcmp(name, "..") != 0 &&
            std::strcmp(name, kIdentityLock) != 0 &&
            std::strcmp(name, kIdentityTemp) != 0) {
            status = Status::InvalidArgument;
            break;
        }
    }

    if (::closedir(scan) != 0 && ok(status)) {
        status = sys::status_from_errno(errno);
    }

    return status;
}

// Replace the metadata only after the new file is durable. A separate
// lock inode is held for the entire run, never replaced or unlinked.
[[nodiscard]] Status publish(
    int directory,
    IdentityRecord& record
) noexcept {
    record.checksum = checksum(record);

    if (::unlinkat(directory, kIdentityTemp, 0) != 0 &&
        errno != ENOENT) {
        return sys::status_from_errno(errno);
    }

    Fd file{
        ::openat(
            directory,
            kIdentityTemp,
            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
            0600
        )
    };

    if (file.get() < 0) {
        return sys::status_from_errno(errno);
    }

    const auto* bytes =
        reinterpret_cast<const std::byte*>(&record);

    std::size_t done = 0;

    while (done < sizeof(record)) {
        const ssize_t put = ::write(
            file.get(),
            bytes + done,
            sizeof(record) - done
        );

        if (put < 0 && errno == EINTR) {
            continue;
        }

        if (put < 0) {
            return sys::status_from_errno(errno);
        }

        if (put == 0) {
            return Status::Io;
        }

        done += static_cast<std::size_t>(put);
    }

    if (const Status status = sync_fd(file.get()); !ok(status)) {
        return status;
    }

    if (::close(file.release()) != 0) {
        return sys::status_from_errno(errno);
    }

    if (::renameat(
            directory,
            kIdentityTemp,
            directory,
            kIdentityFile
        ) != 0) {
        return sys::status_from_errno(errno);
    }

    return sync_fd(directory);
}

}  // namespace

Status IdentityStore::begin(
    const char* directory,
    IdentityMode mode
) noexcept {
    if (is_open()) {
        return Status::Duplicate;
    }

    if (directory == nullptr || directory[0] == 0 ||
        (mode != IdentityMode::CreateNew &&
         mode != IdentityMode::ResumeExisting &&
         mode != IdentityMode::Legacy &&
         mode != IdentityMode::InspectExisting &&
         mode != IdentityMode::Standby)) {
        return Status::InvalidArgument;
    }

    Fd dir{
        ::open(
            directory,
            O_RDONLY | O_DIRECTORY |
                O_CLOEXEC | O_NOFOLLOW
        )
    };

    if (dir.get() < 0) {
        return sys::status_from_errno(errno);
    }

    const int lock_flags =
        mode == IdentityMode::InspectExisting
            ? O_RDONLY
            : O_RDWR | O_CREAT;

    Fd lock{
        ::openat(
            dir.get(),
            kIdentityLock,
            lock_flags | O_CLOEXEC |
                O_NOFOLLOW | O_NONBLOCK,
            0600
        )
    };

    if (lock.get() < 0) {
        return sys::status_from_errno(errno);
    }

    struct stat lock_info{};

    if (const Status status =
            regular_file(lock.get(), lock_info);
        !ok(status)) {
        return status;
    }

    if (::flock(lock.get(), LOCK_EX | LOCK_NB) != 0) {
        return sys::status_from_errno(errno);
    }

    if (mode == IdentityMode::Legacy) {
        // Managed identity metadata must never be bypassed.
        for (const char* name : {kIdentityFile, kIdentityTemp}) {
            struct stat info{};

            if (::fstatat(
                    dir.get(),
                    name,
                    &info,
                    AT_SYMLINK_NOFOLLOW
                ) == 0) {
                return Status::InvalidArgument;
            }

            if (errno != ENOENT) {
                return sys::status_from_errno(errno);
            }
        }

        lock_fd_ = lock.release();

        return Status::Ok;
    }

    IdentityRecord record{};

    const Status found = read_record(
        dir.get(),
        record
    );

    // A copy that follows nothing yet has no identity. Anything else
    // that is wrong with the file is as wrong here as anywhere.
    if (mode == IdentityMode::Standby) {
        if (!ok(found) && found != Status::NotFound) {
            return found;
        }

        if (ok(found)) {
            identity_ = RunIdentity{
                record.history,
                record.generation,
                record.epoch
            };
        }

        directory_fd_ = dir.release();
        lock_fd_ = lock.release();

        return Status::Ok;
    }

    // Offline inspection acquires exclusive ownership
    // without advancing the venue generation.
    if (mode == IdentityMode::InspectExisting) {
        if (!ok(found)) {
            return found;
        }

        identity_ = RunIdentity{
            record.history,
            record.generation,
            record.epoch
        };

        lock_fd_ = lock.release();

        return Status::Ok;
    }

    if (mode == IdentityMode::CreateNew) {
        if (found != Status::NotFound) {
            return ok(found)
                ? Status::Duplicate
                : found;
        }

        if (const Status status =
                empty_for_creation(dir.get());
            !ok(status)) {
            return status;
        }

        if (const Status status =
                random_bytes(
                    &record.history,
                    sizeof(record.history)
                );
            !ok(status)) {
            return status;
        }

        if (!record.history.valid()) {
            return Status::Io;
        }
    } else if (!ok(found)) {
        return found;
    }

    if (record.generation ==
        std::numeric_limits<std::uint64_t>::max()) {
        return Status::OutOfRange;
    }

    const std::uint64_t previous_epoch = record.epoch;

    if (const Status status =
            random_bytes(
                &record.epoch,
                sizeof(record.epoch)
            );
        !ok(status)) {
        return status;
    }

    if (record.epoch == 0 ||
        record.epoch == previous_epoch) {
        return Status::Io;
    }

    ++record.generation;

    if (const Status status =
            publish(dir.get(), record);
        !ok(status)) {
        return status;
    }

    identity_ = RunIdentity{
        record.history,
        record.generation,
        record.epoch
    };

    lock_fd_ = lock.release();

    return Status::Ok;
}

Status IdentityStore::keep(
    const RunIdentity& primary
) noexcept {
    if (directory_fd_ < 0 ||
        !primary.history.valid() ||
        primary.generation == 0 ||
        primary.epoch == 0) {
        return Status::InvalidArgument;
    }

    if (identity_.history.valid()) {
        if (primary.history != identity_.history) {
            return Status::InvalidArgument;
        }

        if (primary.generation < identity_.generation) {
            return Status::OutOfRange;
        }

        if (primary.generation == identity_.generation) {
            return primary.epoch == identity_.epoch
                ? Status::Ok
                : Status::Duplicate;
        }
    } else if (const Status status =
                   empty_for_creation(directory_fd_);
               !ok(status)) {
        return status;
    }

    IdentityRecord record{};

    record.history = primary.history;
    record.generation = primary.generation;
    record.epoch = primary.epoch;

    if (const Status status =
            publish(directory_fd_, record);
        !ok(status)) {
        return status;
    }

    identity_ = primary;

    return Status::Ok;
}

void IdentityStore::close() noexcept {
    if (directory_fd_ >= 0) {
        static_cast<void>(::close(directory_fd_));
        directory_fd_ = -1;
    }

    if (lock_fd_ >= 0) {
        static_cast<void>(::close(lock_fd_));
        lock_fd_ = -1;
    }

    identity_ = {};
}

}  // namespace planck::journal
