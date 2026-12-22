#include <cstdio>
#include <cstdlib>

#include <fcntl.h>
#include <unistd.h>

#include "planck/journal/checkpoint_store.hpp"
#include "planck/journal/format.hpp"
#include "support/temp_dir.hpp"

namespace {

using namespace planck;
using namespace planck::journal;

using core::Status;
using test::TempDir;

void check(
    bool condition,
    const char* expression,
    int line
) {
    if (!condition) {
        std::fprintf(
            stderr,
            "checkpoint_test:%d: %s failed\n",
            line,
            expression
        );

        std::exit(1);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

template <typename T>
void write_at(
    const char* path,
    const T& item,
    off_t offset
) {
    const int fd = ::open(
        path,
        O_WRONLY | O_CREAT | O_CLOEXEC,
        0600
    );

    CHECK(fd >= 0);

    CHECK(
        ::pwrite(
            fd,
            &item,
            sizeof(item),
            offset
        ) == static_cast<ssize_t>(sizeof(item))
    );

    CHECK(::close(fd) == 0);
}

Record record(
    std::uint64_t sequence,
    std::uint64_t id
) {
    engine::JournalEntry entry;

    entry.sequence = sequence;
    entry.timestamp_ns = 123;
    entry.command.id = id;

    return encode(entry);
}

void prefix_verification() {
    TempDir dir;

    CHECK(dir.ok());

    const auto path = dir.file("shard-00.journal");
    const auto empty = dir.file("shard-01.journal");
    const auto manifest = dir.file(kCheckpointFile);

    IdentityStore owner;

    CHECK(
        owner.begin(
            dir.path().c_str(),
            IdentityMode::CreateNew
        ) == Status::Ok
    );

    const auto first = owner.identity();

    const auto header = make_header(
        core::ShardId{0},
        42,
        100
    );

    write_at(path.c_str(), header, 0);

    write_at(
        path.c_str(),
        record(1, 10),
        sizeof(FileHeader)
    );

    write_at(
        empty.c_str(),
        make_header(core::ShardId{1}, 43, 101),
        0
    );

    CheckpointReport report;

    CHECK(
        capture_checkpoint(
            dir.path().c_str(),
            2,
            report
        ) == Status::WouldBlock
    );

    CHECK(::access(manifest.c_str(), F_OK) != 0);

    owner.close();

    CHECK(
        capture_checkpoint(
            dir.path().c_str(),
            1,
            report
        ) == Status::Protocol
    );

    CHECK(
        capture_checkpoint(
            dir.path().c_str(),
            3,
            report
        ) == Status::NotFound
    );

    CHECK(
        capture_checkpoint(
            dir.path().c_str(),
            2,
            report
        ) == Status::Ok
    );

    CHECK(report.current == first);
    CHECK(report.checkpoint.prefix[0].sequence == 1);
    CHECK(report.checkpoint.prefix[1].sequence == 0);

    CHECK(
        capture_checkpoint(
            dir.path().c_str(),
            2,
            report
        ) == Status::Duplicate
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Ok
    );

    CHECK(report.current == first);

    CHECK(
        owner.begin(
            dir.path().c_str(),
            IdentityMode::ResumeExisting
        ) == Status::Ok
    );

    CHECK(
        owner.identity().generation ==
        first.generation + 1
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::WouldBlock
    );

    owner.close();

    constexpr off_t next =
        sizeof(FileHeader) + sizeof(Record);

    write_at(
        path.c_str(),
        record(2, 20),
        next
    );

    write_at(
        empty.c_str(),
        record(1, 30),
        sizeof(FileHeader)
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Ok
    );

    CHECK(
        report.current.generation ==
        first.generation + 1
    );

    CHECK(report.latest[0].sequence == 2);
    CHECK(report.latest[1].sequence == 1);

    // A modified record with a newly computed,
    // valid record CRC must still fail.
    write_at(
        path.c_str(),
        record(1, 99),
        sizeof(FileHeader)
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Protocol
    );

    write_at(
        path.c_str(),
        record(1, 10),
        sizeof(FileHeader)
    );

    // A sequence gap or damaged suffix must fail.
    write_at(
        path.c_str(),
        record(3, 30),
        next
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Protocol
    );

    write_at(
        path.c_str(),
        record(2, 20),
        next
    );

    constexpr off_t full = next + sizeof(Record);

    write_at(path.c_str(), 'x', full);

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Protocol
    );

    CHECK(::truncate(path.c_str(), full) == 0);

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Ok
    );

    // This baseline cannot detect loss of records
    // appended after capture.
    CHECK(::truncate(path.c_str(), next) == 0);

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Ok
    );

    CHECK(
        ::truncate(
            path.c_str(),
            sizeof(FileHeader)
        ) == 0
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Protocol
    );

    write_at(
        path.c_str(),
        record(1, 10),
        sizeof(FileHeader)
    );

    CHECK(::unlink(empty.c_str()) == 0);

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::NotFound
    );

    write_at(
        empty.c_str(),
        make_header(core::ShardId{1}, 43, 101),
        0
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Ok
    );

    auto damaged = report.checkpoint;

    damaged.checksum ^= 1U;

    write_at(
        manifest.c_str(),
        damaged,
        0
    );

    CHECK(
        verify_checkpoint(
            dir.path().c_str(),
            report
        ) == Status::Protocol
    );

    CHECK(
        capture_checkpoint(
            dir.path().c_str(),
            2,
            report
        ) == Status::Duplicate
    );
}

void identity_rules() {
    TempDir dir;

    CHECK(dir.ok());

    CheckpointReport report;

    CHECK(
        capture_checkpoint(
            dir.path().c_str(),
            1,
            report
        ) == Status::NotFound
    );

    CHECK(
        ::access(
            dir.file(kIdentityLock).c_str(),
            F_OK
        ) != 0
    );

    Checkpoint value;

    value.shards = 1;
    value.identity = RunIdentity{
        HistoryId{1, 2},
        3,
        4
    };

    value.checksum =
        checkpoint_checksum(value);

    CHECK(validate_checkpoint(value) == Status::Ok);

    CHECK(
        compare_identity(
            value,
            value.identity
        ) == Status::Ok
    );

    CHECK(
        compare_identity(
            value,
            RunIdentity{HistoryId{1, 2}, 4, 5}
        ) == Status::Ok
    );

    CHECK(
        compare_identity(
            value,
            RunIdentity{HistoryId{1, 2}, 2, 5}
        ) == Status::Protocol
    );

    CHECK(
        compare_identity(
            value,
            RunIdentity{HistoryId{1, 2}, 3, 5}
        ) == Status::Protocol
    );

    CHECK(
        compare_identity(
            value,
            RunIdentity{HistoryId{1, 3}, 4, 5}
        ) == Status::Protocol
    );

    value.prefix[1].sequence = 1;

    value.checksum =
        checkpoint_checksum(value);

    CHECK(
        validate_checkpoint(value) ==
        Status::Protocol
    );
}

}  // namespace

int main() {
    identity_rules();
    prefix_verification();

    std::puts(
        "PASS: offline checkpoint identity, "
        "prefix, suffix and damage checks"
    );

    return 0;
}
