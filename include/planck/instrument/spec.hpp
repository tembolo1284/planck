#ifndef PLANCK_INSTRUMENT_SPEC_HPP
#define PLANCK_INSTRUMENT_SPEC_HPP

#include <array>
#include <cstdint>
#include <string_view>

#include "planck/core/status.hpp"
#include "planck/core/types.hpp"

namespace planck::instrument {

// One atom is 1e-8 base or quote currency units.
// This version is spot-only.
inline constexpr std::uint64_t kAtomsPerUnit = 100'000'000;

struct Spec {
    core::SymbolId symbol{};
    std::uint32_t version = 0;

    std::array<char, 32> product{};
    std::array<char, 12> base{};
    std::array<char, 12> quote{};

    std::uint64_t tick_atoms = 0;
    std::uint64_t lot_atoms = 0;

    core::Price band_low{};
    std::uint32_t band_ticks = 0;
};

// Strict unsigned decimal, up to eight fractional digits.
// No rounding.
// Every conversion leaves its output untouched on failure.

[[nodiscard]] core::Status parse_atoms(
    std::string_view text,
    std::uint64_t& out
) noexcept;

[[nodiscard]] core::Status validate(
    const Spec& spec
) noexcept;

[[nodiscard]] core::Status price_to_ticks(
    const Spec& spec,
    std::uint64_t atoms,
    core::Price& out
) noexcept;

[[nodiscard]] core::Status price_from_ticks(
    const Spec& spec,
    core::Price ticks,
    std::uint64_t& out
) noexcept;

[[nodiscard]] core::Status qty_to_lots(
    const Spec& spec,
    std::uint64_t atoms,
    core::Qty& out
) noexcept;

[[nodiscard]] core::Status qty_from_lots(
    const Spec& spec,
    core::Qty lots,
    std::uint64_t& out
) noexcept;

}  // namespace planck::instrument

#endif  // PLANCK_INSTRUMENT_SPEC_HPP
