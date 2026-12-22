#!/usr/bin/env bash
set -euo pipefail

bin="${1:?usage: state_audit_smoke.sh <bin directory>}"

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

dir="$work/venue"

mkdir "$dir"

cat > "$work/catalog" <<'CATALOG'
PLANCK-INSTRUMENTS 1
1 1 BTC-USD BTC USD 0.01 0.00000001 4400000 262144
2 1 ETH-USD ETH USD 0.01 0.000001 200000 65536
CATALOG

common=(
    --journal "$dir"
    --shards 2
    --symbols 2
    --orders 1024
)

daemon=(
    --listen 127.0.0.1:0
    --retransmit 127.0.0.1:0
    --feed 127.0.0.1:31041
    --huge off
    --durable
    --instruments "$work/catalog"
)

start() {
    local mode="$1"

    "$bin/planckd" \
        "${common[@]}" \
        "${daemon[@]}" \
        --identity "$mode" \
        > "$work/$mode.log" 2>&1 &

    pid=$!

    for _ in $(seq 1 100); do
        if grep -q '^ready$' "$work/$mode.log"; then
            endpoint="$(
                sed -n \
                    's/^order entry on //p' \
                    "$work/$mode.log"
            )"

            return
        fi

        kill -0 "$pid" 2>/dev/null ||
            fail "daemon exited"

        sleep 0.1
    done

    fail "startup timed out"
}

stop() {
    kill -TERM "$pid"

    wait "$pid" || fail "daemon failed"

    pid=""
}

audit() {
    local want="$1"
    local label="$2"
    local rc=0

    shift 2

    timeout 15 "$bin/planck-state-audit" \
        "${common[@]}" \
        "$@" \
        > "$work/$label.log" 2>&1 ||
        rc=$?

    [[ "$rc" == "$want" ]] ||
        fail "$label returned $rc instead of $want"
}

orders() {
    local client="$1"

    # Synthetic matching on a local paper venue.
    # No external exchange.
    printf 'sell 1 4 4500000\nbuy 1 2 4500000\nsell 2 3 250000\n' |
        timeout 10 "$bin/planck-client" \
            --connect "$endpoint" \
            --client-id "$client" \
            > "$work/client-$client.log" 2>&1 ||
        fail "client failed"

    grep -q \
        '^accepted client_order_id=3 ' \
        "$work/client-$client.log" ||
        fail "order not accepted"
}

# Create and trade on a managed paper venue.
start create

audit 1 busy --instruments "$work/catalog"

grep -q WouldBlock "$work/busy.log" ||
    fail "live audit not refused"

orders 1

stop

# Preserve the original files for comparison.
for name in venue.identity shard-00.journal shard-01.journal; do
    cp "$dir/$name" "$work/$name.before"
done

# Missing or different instrument metadata must fail.
audit 1 missing_catalog

sed 's/BTC USD 0.01 /BTC USD 0.02 /' \
    "$work/catalog" > "$work/changed"

audit 1 wrong_catalog --instruments "$work/changed"

# Independent runs must produce identical evidence.
audit 0 first --instruments "$work/catalog"
audit 0 repeated --instruments "$work/catalog"

cmp "$work/first.log" "$work/repeated.log" ||
    fail "different replay evidence"

grep -q \
    '^state audit verified$' \
    "$work/first.log" ||
    fail "missing verification"

grep -Eq \
    '^shard=1 .* trades=[1-9][0-9]* ' \
    "$work/first.log" ||
    fail "no trade"

# Audit must not modify the identity or any journal.
for name in venue.identity shard-00.journal shard-01.journal; do
    cmp "$dir/$name" "$work/$name.before" ||
        fail "audit modified $name"
done

# Restart and submit additional orders.
start resume

orders 2

stop

audit 0 newer --instruments "$work/catalog"

grep -q \
    'generation=2$' \
    "$work/newer.log" ||
    fail "generation did not advance"

grep -Eq \
    '^shard=1 .* trades=2 ' \
    "$work/newer.log" ||
    fail "missing later trade"

# Deliberately damage the temporary test journal.
printf x >> "$dir/shard-01.journal"

size="$(stat -c %s "$dir/shard-01.journal")"

audit 1 torn --instruments "$work/catalog"

[[ "$(stat -c %s "$dir/shard-01.journal")" == "$size" ]] ||
    fail "audit repaired journal"

echo "PASS: managed offline state audit, instrument binding, repeatability and restart"
