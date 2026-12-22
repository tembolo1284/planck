#include "planck/instrument/spec.hpp"

#include <limits>

#include "planck/book/order_book.hpp"
#include "planck/core/bits.hpp"
#include "planck/core/config.hpp"

namespace planck::instrument {
namespace {

using core::Status;

constexpr auto kMaxAtoms =
    std::numeric_limits<std::uint64_t>::max();

template <std::size_t N>
bool valid_code(
    const std::array<char, N>& text,
    bool product
) noexcept {
    bool ended = false;

    if (text.front() == 0 || text.back() != 0) {
        return false;
    }

    for (const char c : text) {
        if (c == 0) {
            ended = true;
            continue;
        }

        if (ended ||
            !((c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') ||
              (product && (c == '-' || c == '_')))) {
            return false;
        }
    }

    return true;
}

bool contains(
    const Spec& spec,
    core::Price price
) noexcept {
    const auto offset =
        static_cast<std::int64_t>(price.raw()) -
        spec.band_low.raw();

    return price.raw() > 0 &&
           offset >= 0 &&
           static_cast<std::uint64_t>(offset) < spec.band_ticks;
}

}  // namespace

Status parse_atoms(
    std::string_view text,
    std::uint64_t& out
) noexcept {
    if (text.empty()) {
        return Status::InvalidArgument;
    }

    std::uint64_t value = 0;
    bool dot = false;
    unsigned fractions = 0;

    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];

        if (c == '.' && !dot && i != 0 && i + 1 < text.size()) {
            dot = true;
            continue;
        }

        if (c < '0' || c > '9' || (dot && ++fractions > 8)) {
            return Status::InvalidArgument;
        }

        const auto digit = static_cast<std::uint64_t>(c - '0');

        if (value > (kMaxAtoms - digit) / 10) {
            return Status::OutOfRange;
        }

        value = value * 10 + digit;
    }

    for (unsigned i = fractions; i < 8; ++i) {
        if (value > kMaxAtoms / 10) {
            return Status::OutOfRange;
        }

        value *= 10;
    }

    out = value;

    return Status::Ok;
}

Status validate(const Spec& spec) noexcept {
    if (spec.symbol.raw() == 0 ||
        spec.symbol.raw() >= core::kMaxSymbols ||
        spec.version == 0 ||
        !valid_code(spec.product, true) ||
        !valid_code(spec.base, false) ||
        !valid_code(spec.quote, false) ||
        spec.base == spec.quote ||
        spec.tick_atoms == 0 ||
        spec.lot_atoms == 0 ||
        spec.band_low.raw() <= 0 ||
        spec.band_ticks < book::OrderBook::kMinBandTicks ||
        spec.band_ticks > book::OrderBook::kMaxBandTicks ||
        !core::is_pow2(spec.band_ticks)) {
        return Status::InvalidArgument;
    }

    const auto high =
        static_cast<std::uint64_t>(spec.band_low.raw()) +
        spec.band_ticks - 1;

    if (high > static_cast<std::uint64_t>(core::Price::max().raw()) ||
        spec.tick_atoms > kMaxAtoms / high ||
        spec.lot_atoms > kMaxAtoms / core::Qty::max().raw()) {
        return Status::OutOfRange;
    }

    return Status::Ok;
}

Status price_to_ticks(
    const Spec& spec,
    std::uint64_t atoms,
    core::Price& out
) noexcept {
    if (atoms == 0 ||
        spec.tick_atoms == 0 ||
        atoms % spec.tick_atoms != 0) {
        return Status::InvalidArgument;
    }

    const auto ticks = atoms / spec.tick_atoms;

    if (ticks > static_cast<std::uint64_t>(
                    core::Price::max().raw())) {
        return Status::OutOfRange;
    }

    const core::Price price{
        static_cast<std::int32_t>(ticks)
    };

    if (!contains(spec, price)) {
        return Status::OutOfRange;
    }

    out = price;

    return Status::Ok;
}

Status price_from_ticks(
    const Spec& spec,
    core::Price ticks,
    std::uint64_t& out
) noexcept {
    if (spec.tick_atoms == 0 || !contains(spec, ticks)) {
        return Status::InvalidArgument;
    }

    const auto count =
        static_cast<std::uint64_t>(ticks.raw());

    if (spec.tick_atoms > kMaxAtoms / count) {
        return Status::OutOfRange;
    }

    out = count * spec.tick_atoms;

    return Status::Ok;
}

Status qty_to_lots(
    const Spec& spec,
    std::uint64_t atoms,
    core::Qty& out
) noexcept {
    if (atoms == 0 ||
        spec.lot_atoms == 0 ||
        atoms % spec.lot_atoms != 0) {
        return Status::InvalidArgument;
    }

    const auto lots = atoms / spec.lot_atoms;

    if (lots > core::Qty::max().raw()) {
        return Status::OutOfRange;
    }

    out = core::Qty{
        static_cast<std::uint32_t>(lots)
    };

    return Status::Ok;
}

Status qty_from_lots(
    const Spec& spec,
    core::Qty lots,
    std::uint64_t& out
) noexcept {
    if (lots.raw() == 0 || spec.lot_atoms == 0) {
        return Status::InvalidArgument;
    }

    if (spec.lot_atoms > kMaxAtoms / lots.raw()) {
        return Status::OutOfRange;
    }

    out = spec.lot_atoms * lots.raw();

    return Status::Ok;
}

}  // namespace planck::instrument
