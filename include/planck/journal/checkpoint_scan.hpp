#ifndef PLANCK_JOURNAL_CHECKPOINT_SCAN_HPP
#define PLANCK_JOURNAL_CHECKPOINT_SCAN_HPP

#include "planck/core/types.hpp"
#include "planck/journal/checkpoint.hpp"

namespace planck::journal {

// Caller must hold exclusive offline ownership.
//
// Read the whole file, validating all records,
// including any suffix beyond the expected prefix.
//
// If sync is true, flush the journal before
// returning success.
[[nodiscard]] core::Status scan_checkpoint_shard(
    int directory,
    core::ShardId shard,
    const ShardPrefix* expected,
    bool sync,
    ShardPrefix& latest
) noexcept;

}  // namespace planck::journal

#endif  // PLANCK_JOURNAL_CHECKPOINT_SCAN_HPP
