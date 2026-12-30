#ifndef PLANCK_APPS_VENUE_IDENTITY_HPP
#define PLANCK_APPS_VENUE_IDENTITY_HPP

#include <cstdint>

#include "planck/journal/identity.hpp"
#include "support.hpp"

namespace planck::apps {

[[nodiscard]] bool parse_identity_mode(
    Args& args,
    journal::IdentityMode& mode
) noexcept;

[[nodiscard]] bool valid_identity_options(
    journal::IdentityMode mode,
    bool journaling,
    bool durable
) noexcept;

// The directory string must be a NUL-terminated argument. A venue's
// managed directory must already exist. A legacy one and a standby's are
// made if they are not there. The caller keeps store alive until all
// journal writers have stopped. For a standby shards can be zero.
[[nodiscard]] bool open_journal(
    const char* program,
    const char* directory,
    journal::IdentityMode mode,
    std::uint32_t shards,
    journal::IdentityStore& store
) noexcept;

// Sync directory entries after the recorder has created its files and
// before the gateway accepts orders.
[[nodiscard]] bool sync_journal_directory(
    const char* directory
) noexcept;

// Emitted only after successful venue startup.
void print_identity(
    journal::RunIdentity identity
) noexcept;

}  // namespace planck::apps

#endif  // PLANCK_APPS_VENUE_IDENTITY_HPP
