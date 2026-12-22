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

    // Opaque token identifying a particular venue run.
    std::uint64_t epoch = 0;

    constexpr bool operator==(const RunIdentity&) const noexcept = default;
};

enum class IdentityMode : std::uint8_t {
    CreateNew,
    ResumeExisting,
    Legacy,
    InspectExisting,
};

inline constexpr char kIdentityFile[] = "venue.identity";
inline constexpr char kIdentityLock[] = "venue.identity.lock";
inline constexpr char kIdentityTemp[] = "venue.identity.tmp";

// Startup-only metadata, not a command journal or wire format.
//
// CreateNew and ResumeExisting commit the next generation before
// returning success. Legacy takes the same exclusive ownership lock
// without publishing identity metadata.
//
// InspectExisting reads the committed identity under the exclusive
// lock without changing its generation or epoch.
//
// The directory must not be renamed, restored or modified externally
// while ownership is held.
//
// This is local directory ownership, not cross-host fencing.
class IdentityStore {
public:
    IdentityStore() noexcept = default;

    ~IdentityStore() noexcept {
        close();
    }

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

    [[nodiscard]] RunIdentity identity() const noexcept {
        return identity_;
    }

private:
    int lock_fd_ = -1;
    RunIdentity identity_{};
};

}  // namespace planck::journal

#endif  // PLANCK_JOURNAL_IDENTITY_HPP
