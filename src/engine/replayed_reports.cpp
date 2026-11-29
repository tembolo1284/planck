#include "planck/engine/replayed_reports.hpp"

#include <algorithm>
#include <cstring>

#include "planck/core/bits.hpp"
#include "planck/core/contract.hpp"

namespace planck::engine {

using core::Status;

Status ReplayedReports::init(std::uint32_t per_session, std::uint32_t sessions) noexcept {
    if (initialised()) {
        return Status::Duplicate;
    }
    if (!core::is_pow2(per_session) || sessions == 0 || sessions >= kNoBlock) {
        return Status::InvalidArgument;
    }
    const std::size_t count = std::size_t{per_session} * sessions;
    const std::size_t bytes = count * sizeof(Entry) + sessions * sizeof(std::uint64_t) +
                              kSessionIds * sizeof(std::uint16_t) + 4 * core::kCacheLine;
    if (const Status status = arena_.init(bytes, sys::HugePages::Off); !core::ok(status)) {
        return status;
    }
    entries_ = arena_.allocate_array<Entry>(count);
    totals_ = arena_.allocate_array<std::uint64_t>(sessions);
    block_of_ = arena_.allocate_array<std::uint16_t>(kSessionIds);
    if (entries_.empty() || totals_.empty() || block_of_.empty()) {
        release();
        return Status::Capacity;
    }
    std::fill(totals_.begin(), totals_.end(), std::uint64_t{0});
    std::fill(block_of_.begin(), block_of_.end(), kNoBlock);
    per_session_ = per_session;
    sessions_ = sessions;
    blocks_ = 0;
    seen_ = 0;
    dropped_ = 0;
    return Status::Ok;
}

void ReplayedReports::release() noexcept {
    entries_ = {};
    totals_ = {};
    block_of_ = {};
    arena_ = mem::Arena{};
    per_session_ = 0;
    sessions_ = 0;
    blocks_ = 0;
}

void ReplayedReports::take(void* self, const Report& report, std::uint64_t timestamp_ns) noexcept {
    static_cast<ReplayedReports*>(self)->add(report, timestamp_ns);
}

void ReplayedReports::add(const Report& report, std::uint64_t timestamp_ns) noexcept {
    PLANCK_EXPECT(initialised());
    PLANCK_EXPECT(report.length != 0 && report.length <= report.bytes.size());
    ++seen_;
    std::uint16_t block = block_of_[report.session.raw()];
    if (block == kNoBlock) {
        if (blocks_ == sessions_) {
            ++dropped_;
            return;
        }
        block = static_cast<std::uint16_t>(blocks_);
        block_of_[report.session.raw()] = block;
        ++blocks_;
    }
    const std::uint64_t number = totals_[block];
    Entry& entry = entries_[std::size_t{block} * per_session_ + (number & (per_session_ - 1))];
    entry.timestamp_ns = timestamp_ns;
    entry.length = report.length;
    std::memcpy(entry.bytes.data(), report.bytes.data(), report.length);
    totals_[block] = number + 1;
}

std::uint32_t ReplayedReports::kept(core::SessionId session) const noexcept {
    if (!initialised() || block_of_[session.raw()] == kNoBlock) {
        return 0;
    }
    const std::uint64_t total = totals_[block_of_[session.raw()]];
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(total, per_session_));
}

const ReplayedReports::Entry& ReplayedReports::at(core::SessionId session,
                                                  std::uint32_t index) const noexcept {
    PLANCK_EXPECT(index < kept(session));
    const std::uint16_t block = block_of_[session.raw()];
    const std::uint64_t total = totals_[block];
    const std::uint64_t first = (total > per_session_) ? (total - per_session_) : 0;
    return entries_[std::size_t{block} * per_session_ + ((first + index) & (per_session_ - 1))];
}

}  // namespace planck::engine
