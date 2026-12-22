#include "planck/journal/checkpoint_scan.hpp"

#include <cerrno>
#include <cstdio>
#include <span>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "planck/journal/format.hpp"
#include "planck/sys/error.hpp"

namespace planck::journal {
namespace {

using core::ok;
using core::Status;

class Input {
public:
    explicit Input(std::FILE* file) noexcept
        : file_(file) {}

    ~Input() noexcept {
        static_cast<void>(std::fclose(file_));
    }

    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;

    template <typename T>
    [[nodiscard]] Status read(T& item) noexcept {
        const std::size_t got =
            std::fread(&item, 1, sizeof(item), file_);

        if (std::ferror(file_) != 0) {
            return Status::Io;
        }

        if (got == sizeof(item)) {
            return Status::Ok;
        }

        return got == 0 && std::feof(file_) != 0
            ? Status::Closed
            : Status::Protocol;
    }

private:
    std::FILE* file_;
};

struct Digest {
    std::uint64_t value = 0xcbf29ce484222325ULL;

    template <typename T>
    void add(const T& item) noexcept {
        const std::span<const std::byte> bytes{
            reinterpret_cast<const std::byte*>(&item),
            sizeof(item)
        };

        for (const std::byte byte : bytes) {
            value ^= std::to_integer<std::uint64_t>(byte);
            value *= 0x100000001b3ULL;
        }
    }
};

}  // namespace

Status scan_checkpoint_shard(
    int directory,
    core::ShardId shard,
    const ShardPrefix* expected,
    bool sync,
    ShardPrefix& latest
) noexcept {
    Path path;

    if (const Status status = shard_path(".", shard, path);
        !ok(status)) {
        return status;
    }

    const int fd = ::openat(
        directory,
        path.c_str(),
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK
    );

    if (fd < 0) {
        return sys::status_from_errno(errno);
    }

    struct stat info{};

    if (::fstat(fd, &info) != 0 ||
        !S_ISREG(info.st_mode)) {
        static_cast<void>(::close(fd));
        return Status::Io;
    }

    std::FILE* const file = ::fdopen(fd, "rb");

    if (file == nullptr) {
        static_cast<void>(::close(fd));
        return Status::Io;
    }

    Input input{file};

    FileHeader header;
    Status status = input.read(header);

    if (!ok(status)) {
        return status == Status::Closed
            ? Status::Protocol
            : status;
    }

    status = check_header(header);

    if (!ok(status)) {
        return status;
    }

    if (header.shard != shard.raw()) {
        return Status::Protocol;
    }

    Digest digest;
    digest.add(header);

    ShardPrefix current{
        header.fingerprint,
        header.created_ns,
        0,
        digest.value
    };

    bool matched =
        expected == nullptr || current == *expected;

    Record record;

    for (;;) {
        status = input.read(record);

        if (status == Status::Closed) {
            break;
        }

        if (!ok(status)) {
            return status;
        }

        engine::JournalEntry entry;

        if (!decode(record, entry) ||
            entry.sequence != current.sequence + 1) {
            return Status::Protocol;
        }

        digest.add(record);

        current.sequence = entry.sequence;
        current.digest = digest.value;

        if (expected != nullptr &&
            current.sequence == expected->sequence) {
            matched = current == *expected;
        }
    }

    if (!matched) {
        return Status::Protocol;
    }

    if (sync) {
        int result;

        do {
            result = ::fsync(fd);
        } while (result != 0 && errno == EINTR);

        if (result != 0) {
            return sys::status_from_errno(errno);
        }
    }

    latest = current;

    return Status::Ok;
}

}  // namespace planck::journal
