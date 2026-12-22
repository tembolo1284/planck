#!/usr/bin/env bash

set -euo pipefail

bin="${1:?usage: instrument_smoke.sh <bin directory>}"
work="$(mktemp -d)"
pid=""

cleanup() {
    if [[ -n "$pid" ]]; then
        kill -KILL "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi

    rm -rf "$work"
}

trap cleanup EXIT

fail() {
    echo "FAIL: $*"

    for log in "$work"/*.log; do
        echo "---- $log"
        cat "$log"
    done

    exit 1
}

dir="$work/journal"

mkdir "$dir"

cat > "$work/catalog" <<'CATALOG'
PLANCK-INSTRUMENTS 1
1 1 BTC-USD BTC USD 0.01 0.00000001 4400000 262144
2 1 ETH-USD ETH USD 0.01 0.000001 200000 65536
CATALOG

args=(
    --listen 127.0.0.1:0
    --retransmit 127.0.0.1:0
    --feed 127.0.0.1:31021
    --shards 2
    --symbols 2
    --orders 1024
    --huge off
    --durable
    --journal "$dir"
)

refuse() {
    local label="$1" expected="$2" rc=0
    shift 2

    timeout -k 2 10 \
        "$bin/planckd" "${args[@]}" "$@" \
        > "$work/$label.log" 2>&1 || rc=$?

    [[ "$rc" == "$expected" ]] ||
        fail "$label: expected $expected, got $rc"

    ! grep -q '^ready$' "$work/$label.log" ||
        fail "$label reached ready"
}

start() {
    local label="$1"
    shift

    "$bin/planckd" "${args[@]}" "$@" \
        > "$work/$label.log" 2>&1 &

    pid=$!

    for _ in $(seq 1 100); do
        if grep -q '^ready$' "$work/$label.log"; then
            return
        fi

        kill -0 "$pid" 2>/dev/null ||
            fail "$label: daemon exited"

        sleep 0.1
    done

    fail "$label: startup timed out"
}

stop() {
    kill -TERM "$pid"
    wait "$pid" || fail "daemon did not stop cleanly"
    pid=""
}

# Reject invalid configuration without creating identity metadata.

refuse legacy 2 \
    --instruments "$work/catalog"

refuse bands 2 \
    --identity create \
    --instruments "$work/catalog" \
    --band-low 1

refuse missing 1 \
    --identity create \
    --instruments "$work/no-file"

[[ ! -e "$dir/venue.identity" ]] ||
    fail "invalid config created identity"

# Start a managed venue with instrument specifications.

start first \
    --identity create \
    --instruments "$work/catalog"

grep -q \
    '^instrument symbol=1 product=BTC-USD ' \
    "$work/first.log" ||
    fail "missing BTC"

grep -q \
    '^instrument symbol=2 product=ETH-USD ' \
    "$work/first.log" ||
    fail "missing ETH"

fingerprint="$(sed -n \
    's/^instrument-catalog version=1 fingerprint=\([^ ]*\).*/\1/p' \
    "$work/first.log")"

[[ "${#fingerprint}" == 16 ]] ||
    fail "missing fingerprint"

endpoint="$(sed -n \
    's/^order entry on //p' \
    "$work/first.log")"

# Three orders:
# Valid BTC price.
# Valid ETH price.
# BTC-scale price submitted for ETH, which must be rejected.

printf 'sell 1 4 4500000\nsell 2 3 250000\nsell 2 1 4500000\n' |
    timeout 10 "$bin/planck-client" \
        --connect "$endpoint" \
        --client-id 1 \
        > "$work/client.log" 2>&1 ||
    fail "client failed"

grep -q \
    '^accepted client_order_id=1 ' \
    "$work/client.log" ||
    fail "BTC rejected"

grep -q \
    '^accepted client_order_id=2 ' \
    "$work/client.log" ||
    fail "ETH rejected"

grep -q \
    '^rejected client_order_id=3 reason=PriceOutOfBand$' \
    "$work/client.log" ||
    fail "wrong price band"

stop

for shard in 00 01; do
    cp "$dir/shard-$shard.journal" \
        "$work/shard-$shard.before"
done

# Change only the BTC tick size.
# The matching configuration and bands remain unchanged.

sed 's/BTC USD 0.01 /BTC USD 0.02 /' \
    "$work/catalog" \
    > "$work/changed"

refuse changed 1 \
    --identity resume \
    --instruments "$work/changed"

refuse omitted 1 \
    --identity resume

grep -q \
    'journal configuration mismatch' \
    "$work/changed.log" ||
    fail "wrong refusal"

for shard in 00 01; do
    cmp "$dir/shard-$shard.journal" \
        "$work/shard-$shard.before" ||
        fail "journal changed"
done

# Equivalent formatting must not change the fingerprint.

cat > "$work/equivalent" <<'CATALOG'
# same catalog
PLANCK-INSTRUMENTS 1
2 1 ETH-USD ETH USD 0.010 0.00000100 200000 65536
1 1 BTC-USD BTC USD 0.0100 0.00000001 4400000 262144
CATALOG

start second \
    --identity resume \
    --instruments "$work/equivalent"

grep -q \
    "^instrument-catalog version=1 fingerprint=$fingerprint " \
    "$work/second.log" ||
    fail "canonical fingerprint changed"

grep -Eq \
    '^shard 1 replayed [1-9][0-9]* commands$' \
    "$work/second.log" ||
    fail "no replay"

stop

echo "PASS: instrument bands, durable catalog fingerprint and replay"
