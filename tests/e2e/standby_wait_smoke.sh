#!/usr/bin/env bash
# End-to-end check of a venue whose answers wait for its standby.
#
#   standby_wait_smoke.sh <directory holding planckd, planck-standby and the rest>
#
# A venue started with --wait-for-standby tells nobody what a command did
# until the standby has that command. This checks, with separate processes:
#
#   - with no standby attached an order is matched and not answered, and
#     it is answered the moment a standby has it
#   - a venue killed outright has told its clients nothing that the venue
#     promoted from the standby does not know
#   - with no patience, a venue whose standby stays away says so and stops
#   - with --standby-patience it goes on alone instead, says so, and waits
#     for the standby again once the standby has caught up
set -u

bin="${1:?usage: standby_wait_smoke.sh <bin directory>}"
work="$(mktemp -d)"
venue_pid=""
standby_pid=""
maker_pid=""
taker_pid=""

cleanup() {
    for pid in "$taker_pid" "$maker_pid" "$standby_pid" "$venue_pid"; do
        [ -n "$pid" ] && kill -CONT "$pid" 2>/dev/null
        [ -n "$pid" ] && kill "$pid" 2>/dev/null
    done
    wait 2>/dev/null
    rm -rf "$work"
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*"
    for log in "$work"/*.log; do
        echo "---- $(basename "$log")"
        cat "$log"
    done
    exit 1
}

# expect <file> <pattern> <what it means>
expect() {
    grep -Eq -- "$2" "$work/$1" || fail "$3 (no '$2' in $1)"
}

# Wait up to 20 seconds for a pattern to show up in a file.
wait_for() {
    for _ in $(seq 1 200); do
        grep -Eq -- "$2" "$work/$1" 2>/dev/null && return 0
        sleep 0.1
    done
    fail "timed out waiting for '$2' in $1"
}

# Five ports of its own, between the ranges the other tests use.
base=$((8000 + ($$ % 800) * 5))
order_port=$base
quiet_feed_port=$((base + 1))
retransmit_port=$((base + 3))
replicate_port=$((base + 4))

# start_venue LOG JOURNAL [more options for planckd]
start_venue() {
    local log="$1"
    local journal="$2"
    shift 2
    "$bin/planckd" --listen "127.0.0.1:$order_port" --feed "127.0.0.1:$quiet_feed_port" \
        --retransmit "127.0.0.1:$retransmit_port" --shards 2 --symbols 4 --orders 4096 \
        --huge off --journal "$journal" --journal-sync 1 --stats 1 "$@" \
        > "$work/$log" 2>&1 &
    venue_pid=$!
    wait_for "$log" '^ready$'
}

# start_standby LOG JOURNAL
start_standby() {
    "$bin/planck-standby" --allow-unmanaged --primary "127.0.0.1:$replicate_port" \
        --journal "$2" --journal-sync 0 --stats 1 > "$work/$1" 2>&1 &
    standby_pid=$!
    wait_for "$1" '^following from shard=1 '
}

stop_venue() {
    kill -TERM "$venue_pid"
    wait "$venue_pid" || fail "the venue did not exit cleanly"
    venue_pid=""
}

# ---- What the options need ----

# refused LOG PATTERN [options for planckd]
refused() {
    local log="$1"
    local pattern="$2"
    shift 2
    timeout 10 "$bin/planckd" --journal "$work/none" "$@" > "$work/$log" 2>&1
    [ $? -eq 2 ] || fail "planckd $* must be refused"
    expect "$log" "$pattern" "the refusal of planckd $* must say why"
}
refused bad1.log 'needs --replicate' --wait-for-standby disk
refused bad2.log 'is received or disk' --replicate "127.0.0.1:$replicate_port" \
    --wait-for-standby maybe
refused bad3.log 'needs --wait-for-standby' --replicate "127.0.0.1:$replicate_port" \
    --standby-patience 100
refused bad4.log 'shorter than --stall-limit' --replicate "127.0.0.1:$replicate_port" \
    --wait-for-standby disk --standby-patience 5000 --stall-limit 5000
refused bad5.log 'answers nobody' --replicate "127.0.0.1:$replicate_port" \
    --wait-for-standby disk --on-journal-failure continue
[ ! -e "$work/none" ] || fail "a venue that was refused left a journal behind"

# ---- No standby, no answer. A standby, an answer. ----

start_venue venue.log "$work/primary" --replicate "127.0.0.1:$replicate_port" \
    --wait-for-standby disk --stall-limit 0
expect venue.log '^standby: nobody is told .* until the standby has it on its disk$' \
    "the venue does not say that its answers wait for the standby"
expect venue.log '^standby: without it the venue answers nobody ' \
    "the venue does not say what happens with no standby"

printf 'sell 1 10 1000\nwait 300000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 1 \
    > "$work/maker.log" 2>&1 &
maker_pid=$!
# The order is taken and recorded. Nobody hears of it.
wait_for venue.log '^stats replication following=0 .* behind=[1-9]'
sleep 1
grep -q '^accepted ' "$work/maker.log" &&
    fail "an order was answered before any standby had it"

start_standby standby.log "$work/standby"
wait_for maker.log '^accepted client_order_id=1 '

printf 'buy 1 4 1000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 2 \
    > "$work/taker.log" 2>&1 || fail "the taker exited with an error"
wait_for maker.log '^executed .* qty=4 price=1000 leaves=6 maker '
wait_for venue.log '^stats replication following=1 .* behind=0 unsynced=0 .* alone=0 went_alone=0 '

# ---- The standby stops listening, and then the venue dies ----

# Frozen, not gone: the link stays up and the standby takes nothing in.
kill -STOP "$standby_pid"
printf 'buy 1 1 1000\nwait 300000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 2 \
    > "$work/taker2.log" 2>&1 &
taker_pid=$!
wait_for venue.log '^stats replication following=1 .* behind=[1-9]'
sleep 1
grep -q '^executed ' "$work/taker2.log" &&
    fail "a trade the standby does not have was reported to the taker"
grep -q 'leaves=5' "$work/maker.log" &&
    fail "a trade the standby does not have was reported to the maker"

kill -KILL "$venue_pid"
wait "$venue_pid" 2>/dev/null
venue_pid=""
kill "$maker_pid" "$taker_pid" 2>/dev/null
wait "$maker_pid" "$taker_pid" 2>/dev/null
maker_pid=""
taker_pid=""
kill -CONT "$standby_pid"
kill -TERM "$standby_pid"
wait "$standby_pid"
[ $? -eq 0 ] || fail "the standby did not exit cleanly"
standby_pid=""

# ---- Promotion: everything a client was told is there ----

start_venue venue2.log "$work/standby"
maker_order="$(sed -n 's/^accepted client_order_id=1 order_id=\([0-9]*\) .*/\1/p' \
    "$work/maker.log")"
[ -n "$maker_order" ] || fail "could not find the maker's order id"
"$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 1 --next-report 1 \
    < /dev/null > "$work/maker2.log" 2>&1 || fail "the maker could not log in to the promoted venue"
expect maker2.log "^earlier #1: accepted client_order_id=1 order_id=$maker_order " \
    "the promoted venue does not know an order its client was told of"
expect maker2.log "^earlier #2: executed order_id=$maker_order qty=4 price=1000 leaves=6 maker " \
    "the promoted venue does not know a fill its client was told of"
stop_venue

# ---- With no patience, a venue whose standby stays away stops ----

"$bin/planckd" --listen "127.0.0.1:$order_port" --feed "127.0.0.1:$quiet_feed_port" \
    --retransmit "127.0.0.1:$retransmit_port" --symbols 4 --orders 4096 --huge off \
    --journal "$work/strict" --replicate "127.0.0.1:$replicate_port" \
    --wait-for-standby received --stall-limit 2000 > "$work/venue3.log" 2>&1 &
venue_pid=$!
wait_for venue3.log '^ready$'
printf 'sell 1 10 1000\nwait 300000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 1 \
    > "$work/maker3.log" 2>&1 &
maker_pid=$!
# It has two seconds to live. Give it twenty to be found dead.
for _ in $(seq 1 200); do
    kill -0 "$venue_pid" 2>/dev/null || break
    sleep 0.1
done
kill -0 "$venue_pid" 2>/dev/null &&
    fail "a venue held up by its standby for ten times its limit is still running"
wait "$venue_pid"
venue_status=$?
venue_pid=""
[ "$venue_status" -eq 1 ] || fail "a venue held up by its standby exited with $venue_status, not 1"
expect venue3.log 'WARNING: commands have waited [0-9]+ ms for the standby, which is not attached' \
    "the venue gave no warning that it was waiting for its standby"
expect venue3.log 'THE STANDBY IS HOLDING THE VENUE UP' \
    "the venue did not say what stopped it"
grep -q '^accepted ' "$work/maker3.log" &&
    fail "a venue with no standby and no patience answered an order"
kill "$maker_pid" 2>/dev/null
wait "$maker_pid" 2>/dev/null
maker_pid=""

# ---- With patience, it goes on alone and says so ----

start_venue venue4.log "$work/patient" --replicate "127.0.0.1:$replicate_port" \
    --wait-for-standby received --standby-patience 300
expect venue4.log '^standby: after 300 ms without it the venue goes on alone$' \
    "the venue does not say how long it waits for its standby"
printf 'sell 1 10 1000\nwait 300000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 1 \
    > "$work/maker4.log" 2>&1 &
maker_pid=$!
wait_for maker4.log '^accepted client_order_id=1 '
wait_for venue4.log 'WARNING: GOING ON WITHOUT THE STANDBY, which is not attached'
wait_for venue4.log '^stats replication following=0 .* alone=1 went_alone=1 rejoined=0$'

# The standby arrives, catches up, and is waited for again.
start_standby standby4.log "$work/standby4"
wait_for venue4.log 'the standby has caught up\. Answers wait for it again'
wait_for venue4.log '^stats replication following=1 .* behind=0 .* alone=0 went_alone=1 rejoined=1$'
printf 'buy 1 4 1000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 2 \
    > "$work/taker4.log" 2>&1 || fail "the taker exited with an error"
wait_for maker4.log '^executed .* qty=4 price=1000 leaves=6 maker '
for _ in $(seq 1 100); do
    cmp -s "$work/patient/shard-00.journal" "$work/standby4/shard-00.journal" && break
    sleep 0.1
done
cmp -s "$work/patient/shard-00.journal" "$work/standby4/shard-00.journal" ||
    fail "the standby's journal is not the venue's"
expect venue4.log '^stats replication .* went_alone=1 rejoined=1$' \
    "it gave up on a standby that was keeping up"

kill "$maker_pid" 2>/dev/null
wait "$maker_pid" 2>/dev/null
maker_pid=""
stop_venue

echo "PASS"
