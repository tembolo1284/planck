#ifndef PLANCK_JOURNAL_CHECKPOINT_HPP
#define PLANCK_JOURNAL_CHECKPOINT_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "planck/core/config.hpp"
#include "planck/journal/identity.hpp"

namespace planck::journal {

inline constexpr char kCheckpointFile[] = "venue.checkpoint";
inline constexpr char kCheckpointTemp[] = "venue.checkpoint.tmp";

inline constexpr std::array<char, 8> kCheckpointMagic{
    'P', 'L', 'N', 'K', 'C', 'P', '0', '1'
};

inline constexpr std::uint32_t kCheckpointVersion = 1;

// A prefix of one journal, including its header.
// FNV-1a is an accidental damage fingerprint,
// not a cryptographic signature.
struct ShardPrefix {
    std::uint64_t fingerprint = 0;
    std::uint64_t created_ns = 0;
    std::uint64_t sequence = 0;
    std::uint64_t digest = 0;

    constexpr bool operator==(const ShardPrefix&) const noexcept = default;
};

// Offline audit evidence only.
// This is NOT a matching-engine snapshot.
//
// Little-endian, fixed size, contiguous shard indices
// starting at zero.
struct Checkpoint {
    std::array<char, 8> magic = kCheckpointMagic;

    std::uint32_t version = kCheckpointVersion;
    std::uint32_t shards = 0;

    RunIdentity identity{};

    std::array<ShardPrefix, core::kMaxShards> prefix{};

    std::uint32_t reserved = 0;
    std::uint32_t checksum = 0;
};

static_assert(sizeof(ShardPrefix) == 32);
static_assert(sizeof(Checkpoint) == 568);
static_assert(offsetof(Checkpoint, checksum) == 564);
static_assert(
    std::has_unique_object_representations_v<Checkpoint>
);

[[nodiscard]] std::uint32_t checkpoint_checksum(
    const Checkpoint& value
) noexcept;

[[nodiscard]] core::Status validate_checkpoint(
    const Checkpoint& value
) noexcept;

[[nodiscard]] core::Status compare_identity(
    const Checkpoint& value,
    RunIdentity current
) noexcept;

}  // namespace planck::journal

#endif  // PLANCK_JOURNAL_CHECKPOINT_HPP
