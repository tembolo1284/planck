#!/usr/bin/env bash
# Managed journal identity, actual process ownership, and v4 client epochs.
set -euo pipefail

bin="${1:?usage: venue_identity_smoke.sh <bin directory>}"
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

expect_rc() {
    local want="$1" log="$2" rc=0
    shift 2

    timeout -k 2 10 "$@" > "$work/$log.log" 2>&1 || rc=$?

    [[ "$rc" == "$want" ]] ||
        fail "$log: expected exit $want, got $rc"
}

args=(
    --listen 127.0.0.1:0
    --retransmit 127.0.0.1:0
    --feed 127.0.0.1:31001
    --shards 1
    --symbols 1
    --band-ticks 4096
    --orders 1024
    --huge off
    --durable
)

start() {
    local log="$1" directory="$2"
    shift 2

    "$bin/planckd" "${args[@]}" \
        --journal "$directory" "$@" \
        > "$work/$log.log" 2>&1 &

    pid=$!

    for _ in $(seq 1 100); do
        if grep -q '^ready$' "$work/$log.log"; then
            return
        fi

        kill -0 "$pid" 2>/dev/null ||
            fail "$log: daemon exited"

        sleep 0.1
    done

    fail "$log: startup timed out"
}

stop() {
    kill -TERM "$pid"
    wait "$pid" || fail "daemon did not stop cleanly"
    pid=""
}

field() {
    sed -n "s/^identity .* $1=\([^ ]*\).*$/\1/p" \
        "$work/$2.log"
}

dir="$work/managed"
mkdir "$dir"

# Invalid managed-mode configurations.

expect_rc 2 no_journal \
    "$bin/planckd" \
    --identity create --durable

expect_rc 2 no_durable \
    "$bin/planckd" \
    --journal "$dir" --identity create

[[ ! -e "$dir/venue.identity" ]] ||
    fail "invalid options created an identity"

# An ordinary legacy journal must keep working,
# but it cannot be silently adopted.

legacy="$work/legacy"

start old "$legacy"

expect_rc 1 legacy_busy \
    "$bin/planckd" "${args[@]}" \
    --journal "$legacy"

stop

[[ ! -e "$legacy/venue.identity" ]] ||
    fail "legacy startup invented an identity"

expect_rc 1 legacy_create \
    "$bin/planckd" "${args[@]}" \
    --journal "$legacy" --identity create

expect_rc 1 legacy_resume \
    "$bin/planckd" "${args[@]}" \
    --journal "$legacy" --identity resume

# Create a new managed history.

start first "$dir" --identity create

history="$(sed -n \
    's/^identity history=\([0-9a-f]*\) .*/\1/p' \
    "$work/first.log")"

epoch1="$(field epoch first)"

[[ "${#history}" == 32 && -n "$epoch1" && "$epoch1" != 0 ]] ||
    fail "invalid identity"

[[ "$(field generation first)" == 1 ]] ||
    fail "first generation is not 1"

cp "$dir/venue.identity" "$work/first.identity"

# Concurrent processes must not be able to acquire the journal.

expect_rc 1 busy_resume \
    "$bin/planckd" "${args[@]}" \
    --journal "$dir" --identity resume

expect_rc 1 busy_legacy \
    "$bin/planckd" "${args[@]}" \
    --journal "$dir"

expect_rc 1 busy_standby \
    "$bin/planck-standby" \
    --primary 127.0.0.1:32001 --journal "$dir"

cmp "$work/first.identity" "$dir/venue.identity" ||
    fail "busy process changed identity"

# Submit an actual order and verify the epoch received by the client.

endpoint="$(sed -n 's/^order entry on //p' "$work/first.log")"

printf 'sell 1 2 1000\n' |
    timeout 10 "$bin/planck-client" \
        --connect "$endpoint" \
        --client-id 1 \
        > "$work/client1.log" 2>&1 ||
    fail "first client failed"

grep -q '^accepted client_order_id=1 ' "$work/client1.log" ||
    fail "order not accepted"

grep -q "^left at --epoch $epoch1 " "$work/client1.log" ||
    fail "wrong client epoch"

# Simulate abrupt process failure.

kill -KILL "$pid"
wait "$pid" 2>/dev/null || true
pid=""

# Even when no process holds the lock, legacy applications
# cannot open a managed journal.

expect_rc 1 old_mode \
    "$bin/planckd" "${args[@]}" \
    --journal "$dir"

# A standby may take the directory: it is a copy of this history like
# any other (wire v5, V3). With no primary to follow it changes nothing,
# and runs until it is stopped.

standby_rc=0

timeout -k 2 2 "$bin/planck-standby" \
    --primary 127.0.0.1:32001 \
    --journal "$dir" \
    > "$work/old_standby.log" 2>&1 || standby_rc=$?

[[ "$standby_rc" == 124 ]] ||
    fail "old_standby: expected it to run until stopped, got $standby_rc"

grep -q "^this copy follows history=$history generation=1 epoch=$epoch1\$" \
    "$work/old_standby.log" ||
    fail "a standby did not say which start its copy follows"

expect_rc 1 duplicate \
    "$bin/planckd" "${args[@]}" \
    --journal "$dir" --identity create

cmp "$work/first.identity" "$dir/venue.identity" ||
    fail "refused process changed identity"

# Recover the original history.

start second "$dir" --identity resume

grep -q \
    "^identity history=$history generation=2 " \
    "$work/second.log" ||
    fail "history changed"

epoch2="$(field epoch second)"

[[ -n "$epoch2" && "$epoch2" != 0 && "$epoch2" != "$epoch1" ]] ||
    fail "epoch reused"

grep -Eq \
    '^shard 0 replayed [1-9][0-9]* commands$' \
    "$work/second.log" ||
    fail "no replay"

endpoint="$(sed -n 's/^order entry on //p' "$work/second.log")"

# Reconnect the original client with its old epoch.
# It must receive recovered execution evidence.

timeout 10 "$bin/planck-client" \
    --connect "$endpoint" \
    --client-id 1 \
    --epoch "$epoch1" \
    --next-report 1 \
    < /dev/null \
    > "$work/client2.log" 2>&1 ||
    fail "recovery client failed"

grep -q '^earlier #1: accepted ' "$work/client2.log" ||
    fail "prior report not recovered"

grep -q "^left at --epoch $epoch2 " "$work/client2.log" ||
    fail "wrong restart epoch"

stop

# A missing shard must not become an empty journal
# under the same history identity.

mv "$dir/shard-00.journal" "$work/saved.journal"

expect_rc 1 missing_shard \
    "$bin/planckd" "${args[@]}" \
    --journal "$dir" --identity resume

[[ ! -e "$dir/shard-00.journal" ]] ||
    fail "missing shard was recreated"

echo "PASS: venue identity, ownership, durable replay and client epoch"
