#ifndef PLANCK_INSTRUMENT_CATALOG_HPP
#define PLANCK_INSTRUMENT_CATALOG_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "planck/core/config.hpp"
#include "planck/instrument/spec.hpp"

namespace planck::instrument {

// Startup-only bounded catalog.
// Allocate large instances on the heap.
class Catalog {
public:
    static constexpr std::size_t kMaxFileBytes = 1U << 20;

    // Whitespace-separated v1 rows, with # comments.
    // A failed load leaves the previous catalog intact.
    [[nodiscard]] core::Status load_text(
        std::string_view text
    ) noexcept;

    [[nodiscard]] core::Status load_file(
        const char* path
    ) noexcept;

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] const Spec* find(
        core::SymbolId symbol
    ) const noexcept;

    [[nodiscard]] std::uint64_t fingerprint() const noexcept {
        return fingerprint_;
    }

private:
    std::array<Spec, core::kMaxSymbols - 1> specs_{};
    std::size_t size_ = 0;
    std::uint64_t fingerprint_ = 0;
};

// Zero denotes the original numeric-only configuration.
// A populated catalog has a nonzero tag, so omission changes
// the old fingerprint for identical engine settings.
[[nodiscard]] constexpr std::uint64_t bind_fingerprint(
    std::uint64_t shard,
    std::uint64_t catalog
) noexcept {
    return shard ^ catalog;
}

}  // namespace planck::instrument

#endif  // PLANCK_INSTRUMENT_CATALOG_HPP
