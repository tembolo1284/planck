#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string_view>

#include <unistd.h>

#include "planck/instrument/catalog.hpp"

namespace {

using planck::core::Price;
using planck::core::Qty;
using planck::core::Status;
using planck::core::SymbolId;
using namespace planck::instrument;

void check(
    bool pass,
    const char* expression,
    int line
) {
    if (!pass) {
        std::fprintf(
            stderr,
            "instrument_test:%d: %s failed\n",
            line,
            expression
        );

        std::exit(1);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

constexpr std::string_view kCatalog = R"(PLANCK-INSTRUMENTS 1
1 1 BTC-USD BTC USD 0.01 0.00000001 4400000 262144
2 1 ETH-USD ETH USD 0.01 0.000001 200000 65536
)";

void decimals() {
    std::uint64_t atoms = 99;

    CHECK(
        parse_atoms("0.00000001", atoms) == Status::Ok &&
        atoms == 1
    );

    CHECK(
        parse_atoms("12.3400", atoms) == Status::Ok &&
        atoms == 1234000000ULL
    );

    CHECK(
        parse_atoms("184467440737.09551615", atoms) == Status::Ok &&
        atoms == std::numeric_limits<std::uint64_t>::max()
    );

    for (const auto text : {
        "",
        "-1",
        "+1",
        ".5",
        "1.",
        "1e-8",
        "1.000000001",
        "1..2",
        " 1"
    }) {
        atoms = 99;

        CHECK(
            parse_atoms(text, atoms) == Status::InvalidArgument &&
            atoms == 99
        );
    }

    CHECK(
        parse_atoms("184467440737.09551616", atoms) ==
            Status::OutOfRange &&
        atoms == 99
    );
}

void conversions(const Spec& spec) {
    std::uint64_t atoms = 0;

    CHECK(
        parse_atoms("45000.12", atoms) == Status::Ok
    );

    Price price{};

    CHECK(
        price_to_ticks(spec, atoms, price) == Status::Ok &&
        price.raw() == 4500012
    );

    CHECK(
        price_from_ticks(spec, price, atoms) == Status::Ok &&
        atoms == 4500012000000ULL
    );

    CHECK(
        price_to_ticks(spec, atoms + 1, price) ==
            Status::InvalidArgument &&
        price.raw() == 4500012
    );

    CHECK(
        price_to_ticks(spec, 1000000, price) ==
            Status::OutOfRange
    );

    CHECK(
        price_from_ticks(spec, Price{-1}, atoms) ==
            Status::InvalidArgument
    );

    Qty qty{};

    CHECK(parse_atoms("0.0001", atoms) == Status::Ok);

    CHECK(
        qty_to_lots(spec, atoms, qty) == Status::Ok &&
        qty.raw() == 10000
    );

    CHECK(
        qty_from_lots(spec, qty, atoms) == Status::Ok &&
        atoms == 10000
    );

    CHECK(
        qty_to_lots(spec, 0, qty) == Status::InvalidArgument &&
        qty.raw() == 10000
    );

    CHECK(
        qty_to_lots(
            spec,
            std::numeric_limits<std::uint64_t>::max(),
            qty
        ) == Status::OutOfRange
    );

    Spec overflow = spec;

    overflow.lot_atoms =
        std::numeric_limits<std::uint64_t>::max();

    CHECK(validate(overflow) == Status::OutOfRange);

    CHECK(
        qty_from_lots(overflow, Qty{2}, atoms) ==
            Status::OutOfRange
    );
}

void catalogs() {
    const auto catalog = std::make_unique<Catalog>();

    CHECK(catalog->load_text(kCatalog) == Status::Ok);
    CHECK(catalog->size() == 2);

    const auto hash = catalog->fingerprint();

    CHECK(hash != 0);
    CHECK(catalog->find(SymbolId{0}) == nullptr);
    CHECK(catalog->find(SymbolId{3}) == nullptr);

    const auto* btc = catalog->find(SymbolId{1});

    CHECK(
        btc != nullptr &&
        std::string_view{btc->product.data()} == "BTC-USD"
    );

    conversions(*btc);

    CHECK(catalog->load_text(R"(# same instruments, other order
PLANCK-INSTRUMENTS 1
2 1 ETH-USD ETH USD 0.010 0.00000100 200000 65536
1 1 BTC-USD BTC USD 0.0100 0.00000001 4400000 262144
)") == Status::Ok);

    CHECK(catalog->fingerprint() == hash);

    CHECK(
        catalog->load_text("PLANCK-INSTRUMENTS 2\n") ==
        Status::Unsupported
    );

    CHECK(
        catalog->load_text(
            "PLANCK-INSTRUMENTS 1\n"
            "2 1 X BTC USD 1 1 1 64\n"
        ) == Status::InvalidArgument
    );

    CHECK(
        catalog->load_text(
            "PLANCK-INSTRUMENTS 1\n"
            "1 0 X BTC USD 1 1 1 64\n"
        ) == Status::InvalidArgument
    );

    CHECK(
        catalog->load_text(
            "PLANCK-INSTRUMENTS 1\n"
            "1 1 X BTC USD 1 1 1 65\n"
        ) == Status::InvalidArgument
    );

    CHECK(
        catalog->load_text(
            "PLANCK-INSTRUMENTS 1\n"
            "1 1 X BTC USD 1 1 2147483647 64\n"
        ) == Status::OutOfRange
    );

    CHECK(
        catalog->load_text(
            "PLANCK-INSTRUMENTS 1\n"
            "1 1 X BTC BTC 1 1 1 64\n"
        ) == Status::InvalidArgument
    );

    CHECK(
        catalog->load_text(
            "PLANCK-INSTRUMENTS 1\n"
            "1 1 X BTC USD 1 1 1 64\n"
            "1 1 Y ETH USD 1 1 1 64\n"
        ) == Status::Duplicate
    );

    CHECK(
        catalog->load_text(
            "PLANCK-INSTRUMENTS 1\n"
            "1 1 X BTC USD 1 1 1 64\n"
            "2 1 X ETH USD 1 1 1 64\n"
        ) == Status::Duplicate
    );

    CHECK(
        catalog->size() == 2 &&
        catalog->fingerprint() == hash
    );

    CHECK(catalog->load_text(R"(PLANCK-INSTRUMENTS 1
1 2 BTC-USD BTC USD 0.01 0.00000001 4400000 262144
2 1 ETH-USD ETH USD 0.01 0.000001 200000 65536
)") == Status::Ok);

    CHECK(catalog->fingerprint() != hash);

    CHECK(bind_fingerprint(123, 0) == 123);
    CHECK(bind_fingerprint(123, hash) != 123);

    CHECK(
        bind_fingerprint(123, hash) !=
        bind_fingerprint(123, catalog->fingerprint())
    );
}

// F-46. Built with Clang, load_file() gave up before it read the file.
// Only the programs called it, so only two end-to-end tests noticed.
void files() {
    char path[] = "/tmp/planck-instrument-XXXXXX";
    const int fd = ::mkstemp(path);

    CHECK(fd >= 0);

    const auto wrote = ::write(fd, kCatalog.data(), kCatalog.size());

    CHECK(wrote == static_cast<ssize_t>(kCatalog.size()));
    CHECK(::close(fd) == 0);

    const auto from_file = std::make_unique<Catalog>();
    const Status status = from_file->load_file(path);

    static_cast<void>(::unlink(path));

    CHECK(status == Status::Ok);
    CHECK(from_file->size() == 2);

    const auto from_text = std::make_unique<Catalog>();

    CHECK(from_text->load_text(kCatalog) == Status::Ok);
    CHECK(from_file->fingerprint() == from_text->fingerprint());

    // The file is gone now, and a catalog that cannot be read is not Ok.
    CHECK(from_file->load_file(path) != Status::Ok);
}

}  // namespace

int main() {
    decimals();
    catalogs();
    files();

    std::puts(
        "PASS: decimal arithmetic, conversions and instrument catalog"
    );
}
