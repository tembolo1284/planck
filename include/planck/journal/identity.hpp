#ifndef PLANCK_JOURNAL_IDENTITY_HPP
#define PLANCK_JOURNAL_IDENTITY_HPP

#include <cstdint>

#include "planck/core/status.hpp"

namespace planck::journal {

// Stable for one journal history. A restart changes neither word.
struct HistoryId {
    std::uint64_t high = 0;
    std::uint64_t low = 0;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return high != 0 || low != 0;
    }

    constexpr bool operator==(const HistoryId&) const noexcept = default;
};

struct RunIdentity {
    HistoryId history{};
    std::uint64_t generation = 0;

    // Opaque 64-bit token for a future v4 gateway integration. Unlike the
    // generation counter, it is not scoped to a particular history.
    std::uint64_t epoch = 0;

    constexpr bool operator==(const RunIdentity&) const noexcept = default;
};

enum class IdentityMode : std::uint8_t {
    CreateNew,       // only an empty, dedicated directory
    ResumeExisting,  // never invent a history when metadata is missing
};

inline constexpr char kIdentityFile[] = "venue.identity";
inline constexpr char kIdentityLock[] = "venue.identity.lock";
inline constexpr char kIdentityTemp[] = "venue.identity.tmp";

// Startup-only metadata, not a command journal and not a wire format.
// The directory must already exist on durable local storage and must not
// be renamed, restored or modified by another program while held.
// begin() commits the next generation before returning Ok and holds an
// exclusive advisory lock until close() or process exit. Failed begin()
// publishes no RunIdentity; a failed sync may still have consumed a
// generation. Never retry an uncertain creation as a different history.
//
// This is local directory ownership, NOT cross-host fencing. Copying or
// restoring an old identity file does not establish an exclusive primary
// or prove that its journal is current. Legacy adoption and standby
// promotion need their own explicit coordinated procedures.
class IdentityStore {
public:
    IdentityStore() noexcept = default;
    ~IdentityStore() noexcept { close(); }

    IdentityStore(const IdentityStore&) = delete;
    IdentityStore& operator=(const IdentityStore&) = delete;

    [[nodiscard]] core::Status begin(
        const char* directory,
        IdentityMode mode
    ) noexcept;

    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept {
        return lock_fd_ >= 0;
    }

    // Zero identity until begin() succeeds, and again after close().
    [[nodiscard]] RunIdentity identity() const noexcept {
        return identity_;
    }

private:
    int lock_fd_ = -1;
    RunIdentity identity_{};
};

}  // namespace planck::journal

#endif  // PLANCK_JOURNAL_IDENTITY_HPP
