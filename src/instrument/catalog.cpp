#include "planck/instrument/catalog.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <memory>
#include <new>
#include <span>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "planck/sys/error.hpp"

namespace planck::instrument {
namespace {

using core::Status;

template <typename T>
bool number(
    std::string_view text,
    T& out
) noexcept {
    const auto result = std::from_chars(
        text.data(),
        text.data() + text.size(),
        out
    );

    return result.ec == std::errc{} &&
           result.ptr == text.data() + text.size();
}

template <std::size_t N>
bool copy_code(
    std::string_view text,
    std::array<char, N>& out
) noexcept {
    if (text.empty() || text.size() >= N) {
        return false;
    }

    std::copy(text.begin(), text.end(), out.begin());

    return true;
}

std::size_t words(
    std::string_view line,
    std::span<std::string_view> out
) noexcept {
    line = line.substr(0, line.find('#'));
    std::size_t count = 0;

    while (true) {
        const auto first = line.find_first_not_of(" \t\r");

        if (first == std::string_view::npos) {
            return count;
        }

        if (count == out.size()) {
            return count + 1;
        }

        line.remove_prefix(first);

        const auto last = line.find_first_of(" \t\r");

        out[count++] = line.substr(0, last);

        if (last == std::string_view::npos) {
            return count;
        }

        line.remove_prefix(last);
    }
}

struct Hash {
    std::uint64_t state = 0xcbf29ce484222325ULL;

    void byte(std::uint8_t value) noexcept {
        state ^= value;
        state *= 0x100000001b3ULL;
    }

    void integer(std::uint64_t value) noexcept {
        for (unsigned i = 0; i < 8; ++i) {
            byte(static_cast<std::uint8_t>(value & 0xffU));
            value >>= 8;
        }
    }

    template <std::size_t N>
    void code(const std::array<char, N>& value) noexcept {
        for (const char c : value) {
            byte(static_cast<std::uint8_t>(c));
        }
    }
};

Status row(
    std::span<const std::string_view, 9> tokens,
    Spec& spec
) noexcept {
    std::uint16_t symbol = 0;
    std::int32_t low = 0;

    if (!number(tokens[0], symbol) ||
        !number(tokens[1], spec.version) ||
        !copy_code(tokens[2], spec.product) ||
        !copy_code(tokens[3], spec.base) ||
        !copy_code(tokens[4], spec.quote) ||
        !number(tokens[7], low) ||
        !number(tokens[8], spec.band_ticks)) {
        return Status::InvalidArgument;
    }

    spec.symbol = core::SymbolId{symbol};
    spec.band_low = core::Price{low};

    if (const auto status = parse_atoms(
            tokens[5], spec.tick_atoms
        ); !core::ok(status)) {
        return status;
    }

    if (const auto status = parse_atoms(
            tokens[6], spec.lot_atoms
        ); !core::ok(status)) {
        return status;
    }

    return validate(spec);
}

}  // namespace

Status Catalog::load_text(
    std::string_view text
) noexcept {
    if (text.size() > kMaxFileBytes) {
        return Status::Capacity;
    }

    for (const char c : text) {
        if ((c < ' ' &&
             c != '\t' &&
             c != '\n' &&
             c != '\r') ||
            c > '~') {
            return Status::InvalidArgument;
        }
    }

    const std::unique_ptr<Catalog> next{
        new (std::nothrow) Catalog{}
    };

    if (!next) {
        return Status::Capacity;
    }

    bool header = false;

    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);

        text.remove_prefix(
            end == std::string_view::npos ?
                text.size() : end + 1
        );

        std::array<std::string_view, 9> tokens{};
        const auto count = words(line, tokens);

        if (count == 0) {
            continue;
        }

        if (!header) {
            if (count != 2 ||
                tokens[0] != "PLANCK-INSTRUMENTS") {
                return Status::Protocol;
            }

            if (tokens[1] != "1") {
                return Status::Unsupported;
            }

            header = true;
            continue;
        }

        if (count != tokens.size()) {
            return Status::InvalidArgument;
        }

        Spec spec{};

        if (const auto status = row(tokens, spec);
            !core::ok(status)) {
            return status;
        }

        auto& slot = next->specs_[spec.symbol.raw() - 1U];

        if (slot.symbol.raw() != 0) {
            return Status::Duplicate;
        }

        slot = spec;
        ++next->size_;
    }

    if (!header || next->size_ == 0) {
        return Status::InvalidArgument;
    }

    Hash hash;

    hash.integer(1);
    hash.integer(next->size_);

    for (std::size_t i = 0; i < next->size_; ++i) {
        const Spec& spec = next->specs_[i];

        if (spec.symbol.raw() != i + 1) {
            return Status::InvalidArgument;
        }

        for (std::size_t j = 0; j < i; ++j) {
            if (spec.product == next->specs_[j].product) {
                return Status::Duplicate;
            }
        }

        hash.integer(spec.symbol.raw());
        hash.integer(spec.version);
        hash.code(spec.product);
        hash.code(spec.base);
        hash.code(spec.quote);
        hash.integer(spec.tick_atoms);
        hash.integer(spec.lot_atoms);

        hash.integer(
            static_cast<std::uint64_t>(spec.band_low.raw())
        );

        hash.integer(spec.band_ticks);
    }

    next->fingerprint_ = hash.state == 0 ? 1 : hash.state;

    *this = *next;

    return Status::Ok;
}

Status Catalog::load_file(
    const char* path
) noexcept {
    if (path == nullptr || path[0] == 0) {
        return Status::InvalidArgument;
    }

    const int fd = ::open(
        path,
        O_RDONLY | O_CLOEXEC | O_NONBLOCK
    );

    if (fd < 0) {
        return sys::status_from_errno(errno);
    }

    struct stat info{};
    Status status = Status::Ok;

    if (::fstat(fd, &info) != 0) {
        status = sys::status_from_errno(errno);
    } else if (
        !S_ISREG(info.st_mode) ||
        info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) > kMaxFileBytes
    ) {
        status = Status::InvalidArgument;
    }

    // Not const, on purpose (F-46). In C++23 mode Clang compiled a const
    // unique_ptr holding a nothrow array new of more than 1,048,576
    // elements as if the allocation had failed. This function then
    // returned Capacity without reading the file. Seen with Clang 18 and
    // 22. GCC does not do it.
    std::unique_ptr<char[]> data{
        new (std::nothrow) char[kMaxFileBytes + 1]
    };

    if (!data) {
        status = Status::Capacity;
    }

    std::size_t size = 0;

    while (core::ok(status) && size <= kMaxFileBytes) {
        const auto got = ::read(
            fd,
            data.get() + size,
            kMaxFileBytes + 1 - size
        );

        if (got < 0) {
            if (errno != EINTR) {
                status = sys::status_from_errno(errno);
            }

            continue;
        }

        if (got == 0) {
            break;
        }

        size += static_cast<std::size_t>(got);
    }

    static_cast<void>(::close(fd));

    if (!core::ok(status)) {
        return status;
    }

    return load_text({data.get(), size});
}

const Spec* Catalog::find(
    core::SymbolId symbol
) const noexcept {
    const auto id = symbol.raw();

    return id != 0 && id <= size_ ?
        &specs_[id - 1U] : nullptr;
}

}  // namespace planck::instrument
