#!/usr/bin/env bash
set -euo pipefail

bin="${1:?usage: checkpoint_smoke.sh <bin directory>}"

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

args=(
    --listen 127.0.0.1:0
    --retransmit 127.0.0.1:0
    --feed 127.0.0.1:31031
    --shards 2
    --symbols 2
    --orders 1024
    --huge off
    --durable
    --journal "$dir"
)

start() {
    local mode="$1"

    "$bin/planckd" \
        "${args[@]}" \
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
            fail "$mode daemon exited"

        sleep 0.1
    done

    fail "$mode startup timed out"
}

stop() {
    kill -TERM "$pid"

    wait "$pid" || fail "daemon failed"

    pid=""
}

order() {
    local label="$1"
    local client="$2"

    printf 'sell 1 2 1000\nsell 2 3 1001\n' |
        timeout 10 "$bin/planck-client" \
            --connect "$endpoint" \
            --client-id "$client" \
            > "$work/$label.log" 2>&1 ||
        fail "client failed"

    grep -q \
        '^accepted client_order_id=1 ' \
        "$work/$label.log" ||
        fail "first order"

    grep -q \
        '^accepted client_order_id=2 ' \
        "$work/$label.log" ||
        fail "second order"
}

checkpoint() {
    local want="$1"
    local label="$2"
    local rc=0

    shift 2

    timeout 10 "$bin/planck-checkpoint" \
        --journal "$dir" \
        "$@" \
        > "$work/$label.log" 2>&1 ||
        rc=$?

    [[ "$rc" == "$want" ]] ||
        fail "$label returned $rc instead of $want"
}

# Start a new managed venue.
start create

checkpoint 1 busy --capture --shards 2

grep -q WouldBlock "$work/busy.log" ||
    fail "wrong busy result"

order first 1

stop

# Capture after a clean shutdown.
cp "$dir/venue.identity" \
    "$work/identity.before"

checkpoint 0 captured --capture --shards 2
checkpoint 0 verified --verify
checkpoint 1 duplicate --capture --shards 2

cmp "$dir/venue.identity" \
    "$work/identity.before" ||
    fail "checkpoint advanced generation"

grep -q \
    'checkpoint_generation=1 current_generation=1' \
    "$work/verified.log" ||
    fail "initial generation"

grep -q \
    '^checkpoint verified$' \
    "$work/verified.log" ||
    fail "not verified"

cp "$dir/venue.checkpoint" \
    "$work/checkpoint.before"

# Restart and append more orders.
start resume

checkpoint 1 live_verify --verify

order second 2

stop

checkpoint 0 appended --verify

grep -q \
    'checkpoint_generation=1 current_generation=2' \
    "$work/appended.log" ||
    fail "restart generation"

grep -Eq \
    '^shard=0 .* appended=[1-9][0-9]* ' \
    "$work/appended.log" ||
    fail "no shard 0 suffix"

grep -Eq \
    '^shard=1 .* appended=[1-9][0-9]* ' \
    "$work/appended.log" ||
    fail "no shard 1 suffix"

cmp "$dir/venue.checkpoint" \
    "$work/checkpoint.before" ||
    fail "baseline changed"

# Deliberate corruption of temporary test journals only.
cp "$dir/shard-00.journal" \
    "$work/journal.before"

printf x >> "$dir/shard-00.journal"

checkpoint 1 torn --verify

[[ "$(stat -c %s "$dir/shard-00.journal")" \
    -eq "$(( $(stat -c %s "$work/journal.before") + 1 ))" ]] ||
    fail "verification repaired journal"

cp "$work/journal.before" \
    "$dir/shard-00.journal"

truncate -s 64 "$dir/shard-00.journal"

checkpoint 1 shortened --verify

cp "$work/journal.before" \
    "$dir/shard-00.journal"

checkpoint 0 restored_fixture --verify

echo "PASS: stopped-venue checkpoint, ownership, prefix continuity and restart"
