#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "planck/journal/format.hpp"
#include "planck/journal/identity.hpp"
#include "support/temp_dir.hpp"

namespace {

using planck::core::Status;
using namespace planck::journal;
using planck::test::TempDir;

// Do not use assert: these checks must run in release builds as well.
void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(
            stderr,
            "identity_test:%d: %s failed\n",
            line,
            expression
        );

        std::exit(1);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void write_bytes(
    const char* path,
    const void* bytes,
    std::size_t size
) {
    const int fd = ::open(
        path,
        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
        0600
    );

    CHECK(fd >= 0);
    CHECK(::write(fd, bytes, size) == static_cast<ssize_t>(size));
    CHECK(::close(fd) == 0);
}

[[nodiscard]] std::array<std::byte, 64> read_bytes(
    const char* path
) {
    std::array<std::byte, 64> bytes{};

    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);

    CHECK(fd >= 0);

    CHECK(
        ::read(fd, bytes.data(), bytes.size()) ==
        static_cast<ssize_t>(bytes.size())
    );

    CHECK(::close(fd) == 0);

    return bytes;
}

void restart_and_exclusive_ownership() {
    TempDir dir;

    CHECK(dir.ok());

    IdentityStore first;

    CHECK(
        first.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Ok
    );

    const RunIdentity before = first.identity();

    CHECK(before.history.valid());
    CHECK(before.generation == 1);
    CHECK(before.epoch != 0);

    CHECK(
        first.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Duplicate
    );

    IdentityStore second;

    CHECK(
        second.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::WouldBlock
    );

    CHECK(!second.is_open());
    CHECK(second.identity() == RunIdentity{});

    first.close();

    CHECK(first.identity() == RunIdentity{});

    CHECK(
        second.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Duplicate
    );

    CHECK(
        second.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Ok
    );

    CHECK(second.identity().history == before.history);
    CHECK(second.identity().generation == 2);
    CHECK(second.identity().epoch != before.epoch);

    second.close();

    CHECK(
        first.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Ok
    );

    CHECK(first.identity().history == before.history);
    CHECK(first.identity().generation == 3);
}

void missing_or_legacy_history() {
    TempDir dir;

    CHECK(dir.ok());

    IdentityStore store;

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::NotFound
    );

    CHECK(!store.is_open());
    CHECK(store.identity() == RunIdentity{});

    const char marker = 'x';

    write_bytes(
        dir.file("shard-00.journal").c_str(),
        &marker,
        sizeof(marker)
    );

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::InvalidArgument
    );

    CHECK(!store.is_open());
    CHECK(::access(dir.file(kIdentityFile).c_str(), F_OK) != 0);
}

void independent_histories() {
    TempDir one;
    TempDir two;

    CHECK(one.ok());
    CHECK(two.ok());

    IdentityStore first;
    IdentityStore second;

    CHECK(
        first.begin(
            one.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Ok
    );

    CHECK(
        second.begin(
            two.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Ok
    );

    CHECK(first.identity().history != second.identity().history);

    CHECK(
        first.identity().generation ==
        second.identity().generation
    );
}

void reject_corruption() {
    TempDir dir;

    CHECK(dir.ok());

    const auto path = dir.file(kIdentityFile);

    IdentityStore store;

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Ok
    );

    store.close();

    auto bytes = read_bytes(path.c_str());

    bytes[16] ^= std::byte{1};

    write_bytes(
        path.c_str(),
        bytes.data(),
        bytes.size()
    );

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Protocol
    );

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Protocol
    );

    CHECK(read_bytes(path.c_str()) == bytes);
    CHECK(store.identity() == RunIdentity{});

    write_bytes(
        path.c_str(),
        bytes.data(),
        bytes.size() - 1
    );

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Protocol
    );

    CHECK(!store.is_open());
}

void discard_uncommitted_temp() {
    TempDir dir;

    CHECK(dir.ok());

    IdentityStore store;

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Ok
    );

    const RunIdentity before = store.identity();

    store.close();

    const char marker = 't';

    write_bytes(
        dir.file(kIdentityTemp).c_str(),
        &marker,
        sizeof(marker)
    );

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Ok
    );

    CHECK(store.identity().history == before.history);

    CHECK(
        store.identity().generation ==
        before.generation + 1
    );

    CHECK(::access(dir.file(kIdentityTemp).c_str(), F_OK) != 0);
}

void exhausted_generation() {
    TempDir dir;

    CHECK(dir.ok());

    const auto path = dir.file(kIdentityFile);

    IdentityStore store;

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Ok
    );

    store.close();

    auto bytes = read_bytes(path.c_str());

    // Identity v1 stores generation at byte 32 and CRC-32C at byte 60.
    const std::uint64_t generation =
        std::numeric_limits<std::uint64_t>::max();

    std::memcpy(
        bytes.data() + 32,
        &generation,
        sizeof(generation)
    );

    const std::uint32_t checksum =
        crc32c({bytes.data(), 60});

    std::memcpy(
        bytes.data() + 60,
        &checksum,
        sizeof(checksum)
    );

    write_bytes(
        path.c_str(),
        bytes.data(),
        bytes.size()
    );

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::OutOfRange
    );

    CHECK(read_bytes(path.c_str()) == bytes);
    CHECK(!store.is_open());
}

void process_exit_releases_lock() {
    TempDir dir;

    CHECK(dir.ok());

    const pid_t child = ::fork();

    CHECK(child >= 0);

    if (child == 0) {
        IdentityStore store;

        const Status status = store.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        );

        // Bypass destructors, as when the process crashes.
        ::_exit(status == Status::Ok ? 0 : 1);
    }

    int result = 0;

    CHECK(::waitpid(child, &result, 0) == child);

    CHECK(
        WIFEXITED(result) &&
        WEXITSTATUS(result) == 0
    );

    IdentityStore store;

    CHECK(
        store.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Ok
    );

    CHECK(store.identity().generation == 2);
}

void reject_invalid_inputs() {
    IdentityStore store;

    CHECK(
        store.begin(
            nullptr,
            IdentityMode::CreateNew
        ) == Status::InvalidArgument
    );

    CHECK(
        store.begin(
            "",
            IdentityMode::ResumeExisting
        ) == Status::InvalidArgument
    );

    CHECK(!store.is_open());
}

#undef CHECK

}  // namespace

int main() {
    restart_and_exclusive_ownership();
    missing_or_legacy_history();
    independent_histories();
    reject_corruption();
    discard_uncommitted_temp();
    exhausted_generation();
    process_exit_releases_lock();
    reject_invalid_inputs();

    std::puts("PASS: 8 venue identity scenarios");
}
