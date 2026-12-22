#ifndef PLANCK_JOURNAL_CHECKPOINT_STORE_HPP
#define PLANCK_JOURNAL_CHECKPOINT_STORE_HPP

#include "planck/journal/checkpoint.hpp"

namespace planck::journal {

struct CheckpointReport {
    Checkpoint checkpoint{};

    RunIdentity current{};

    std::array<ShardPrefix, core::kMaxShards> latest{};
};

// Both operations take the existing exclusive venue lock.
// Only stopped, managed venues are supported.
//
// Outputs are changed only on success.
//
// Capture refuses an existing checkpoint, even if damaged.
// Verification permits valid appended records, never a lost prefix.
//
// Neither operation repairs or truncates any journal.
[[nodiscard]] core::Status capture_checkpoint(
    const char* directory,
    std::uint32_t shards,
    CheckpointReport& out
) noexcept;

[[nodiscard]] core::Status verify_checkpoint(
    const char* directory,
    CheckpointReport& out
) noexcept;

}  // namespace planck::journal

#endif  // PLANCK_JOURNAL_CHECKPOINT_STORE_HPP
