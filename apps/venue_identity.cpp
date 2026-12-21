#include "venue_identity.hpp"

#include <cerrno>
#include <cstdio>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "planck/core/config.hpp"
#include "planck/core/types.hpp"
#include "planck/journal/format.hpp"
#include "planck/sys/error.hpp"

namespace planck::apps {
namespace {

using core::Status;
using journal::IdentityMode;

[[nodiscard]] Status check_shards(
    const char* directory,
    std::uint32_t count
) noexcept {
    if (count == 0 || count > core::kMaxShards) {
        return Status::InvalidArgument;
    }

    // Replay normally treats a missing file as a new shard. That is not
    // safe when resuming an existing managed history.
    for (std::uint32_t i = 0; i < core::kMaxShards; ++i) {
        journal::Path path;

        const Status status = journal::shard_path(
            directory,
            core::ShardId{static_cast<std::uint8_t>(i)},
            path
        );

        if (!core::ok(status)) {
            return status;
        }

        struct stat info{};

        if (::lstat(path.c_str(), &info) != 0) {
            if (errno == ENOENT && i >= count) {
                continue;
            }

            return sys::status_from_errno(errno);
        }

        if (i >= count || !S_ISREG(info.st_mode) ||
            info.st_size < static_cast<off_t>(sizeof(journal::FileHeader))) {
            return Status::InvalidArgument;
        }
    }

    return Status::Ok;
}

}  // namespace

bool parse_identity_mode(
    Args& args,
    IdentityMode& mode
) noexcept {
    std::string_view text = "legacy";

    if (!args.text("--identity", text)) {
        return false;
    }

    if (text == "create") {
        mode = IdentityMode::CreateNew;
    } else if (text == "resume") {
        mode = IdentityMode::ResumeExisting;
    } else if (text == "legacy") {
        mode = IdentityMode::Legacy;
    } else {
        std::fprintf(
            stderr,
            "planckd: --identity is legacy, create or resume\n"
        );

        return false;
    }

    return true;
}

bool valid_identity_options(
    IdentityMode mode,
    bool journaling,
    bool durable,
    bool replication
) noexcept {
    if (mode == IdentityMode::Legacy) {
        return true;
    }

    if (!journaling || !durable || replication) {
        std::fprintf(
            stderr,
            "planckd: managed identity needs --journal and --durable; "
            "replication is not supported yet\n"
        );

        return false;
    }

    return true;
}

bool open_journal(
    const char* program,
    const char* directory,
    IdentityMode mode,
    std::uint32_t shards,
    journal::IdentityStore& store
) noexcept {
    if (mode == IdentityMode::Legacy &&
        ::mkdir(directory, 0755) != 0 && errno != EEXIST) {
        std::fprintf(
            stderr,
            "%s: cannot create the journal directory %s\n",
            program,
            directory
        );

        return false;
    }

    Status status = store.begin(directory, mode);

    if (core::ok(status) && mode == IdentityMode::ResumeExisting) {
        status = check_shards(directory, shards);

        if (!core::ok(status)) {
            store.close();
        }
    }

    if (!core::ok(status)) {
        const std::string_view reason = core::to_string(status);

        std::fprintf(
            stderr,
            "%s: journal ownership or identity refused: %.*s (%s)\n",
            program,
            static_cast<int>(reason.size()),
            reason.data(),
            directory
        );

        return false;
    }

    return true;
}

bool sync_journal_directory(
    const char* directory
) noexcept {
    const int fd = ::open(
        directory,
        O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW
    );

    if (fd < 0) {
        std::fprintf(
            stderr,
            "planckd: cannot open journal directory for sync\n"
        );

        return false;
    }

    int result;

    do {
        result = ::fsync(fd);
    } while (result != 0 && errno == EINTR);

    static_cast<void>(::close(fd));

    if (result != 0) {
        std::fprintf(
            stderr,
            "planckd: cannot sync journal directory\n"
        );

        return false;
    }

    return true;
}

void print_identity(
    journal::RunIdentity identity
) noexcept {
    if (!identity.history.valid()) {
        return;
    }

    std::printf(
        "identity history=%016llx%016llx generation=%llu epoch=%llu\n",
        static_cast<unsigned long long>(identity.history.high),
        static_cast<unsigned long long>(identity.history.low),
        static_cast<unsigned long long>(identity.generation),
        static_cast<unsigned long long>(identity.epoch)
    );
}

}  // namespace planck::apps
