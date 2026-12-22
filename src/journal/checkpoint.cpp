#include "planck/journal/checkpoint.hpp"

#include "planck/journal/format.hpp"

namespace planck::journal {

using core::Status;

std::uint32_t checkpoint_checksum(
    const Checkpoint& value
) noexcept {
    return crc32c({
        reinterpret_cast<const std::byte*>(&value),
        offsetof(Checkpoint, checksum)
    });
}

Status validate_checkpoint(
    const Checkpoint& value
) noexcept {
    if (value.magic != kCheckpointMagic ||
        value.checksum != checkpoint_checksum(value)) {
        return Status::Protocol;
    }

    if (value.version != kCheckpointVersion) {
        return Status::Unsupported;
    }

    if (value.shards == 0 ||
        value.shards > core::kMaxShards ||
        value.reserved != 0 ||
        !value.identity.history.valid() ||
        value.identity.generation == 0 ||
        value.identity.epoch == 0) {
        return Status::Protocol;
    }

    for (std::size_t i = value.shards;
         i < value.prefix.size();
         ++i) {
        if (value.prefix[i] != ShardPrefix{}) {
            return Status::Protocol;
        }
    }

    return Status::Ok;
}

Status compare_identity(
    const Checkpoint& value,
    RunIdentity current
) noexcept {
    if (value.identity.history != current.history ||
        value.identity.generation > current.generation ||
        (value.identity.generation == current.generation &&
         value.identity.epoch != current.epoch)) {
        return Status::Protocol;
    }

    return Status::Ok;
}

}  // namespace planck::journal
