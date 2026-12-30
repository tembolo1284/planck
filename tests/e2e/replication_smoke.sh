#!/usr/bin/env bash
# End-to-end check of a venue and its standby as separate processes.
#
#   replication_smoke.sh <directory holding planckd, planck-standby and the rest>
#
# Starts a venue that lets a standby follow it, and a standby that does.
# Trades through the venue, kills it outright, and checks that the standby's
# copy of the journal is the venue's, byte for byte. Then promotes the
# standby the way an operator would: stops it and starts a venue on its
# directory. That venue must publish the same market data, and tell the
# clients what the first venue had told them. Last, a standby must refuse
# to follow a venue whose journal is not the one it holds, and must leave
# its own copy alone.
#
# Along the way it shows what asynchronous replication costs: a trade made
# after the standby stopped listening is not in the promoted venue.
set -u

bin="${1:?usage: replication_smoke.sh <bin directory>}"
work="$(mktemp -d)"
venue_pid=""
standby_pid=""
maker_pid=""

cleanup() {
    for pid in "$maker_pid" "$standby_pid" "$venue_pid"; do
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

# Wait up to 10 seconds for a pattern to show up in a file.
wait_for() {
    for _ in $(seq 1 100); do
        grep -Eq -- "$2" "$work/$1" 2>/dev/null && return 0
        sleep 0.1
    done
    fail "timed out waiting for '$2' in $1"
}

# Five ports of its own, below the ranges the other end-to-end tests use.
base=$((2000 + ($$ % 400) * 5))
order_port=$base
quiet_feed_port=$((base + 1))
feed_port=$((base + 2))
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

# True once both shards' journals are the same in two directories.
same_journals() {
    cmp -s "$1/shard-00.journal" "$2/shard-00.journal" &&
        cmp -s "$1/shard-01.journal" "$2/shard-01.journal"
}

# ---- A venue with nobody following says so ----

"$bin/planckd" --replicate "127.0.0.1:$replicate_port" > "$work/bad1.log" 2>&1
[ $? -eq 2 ] || fail "--replicate with no journal must be refused"
expect bad1.log 'needs --journal' "the refusal must say what is missing"
"$bin/planck-standby" > "$work/bad2.log" 2>&1
[ $? -eq 2 ] || fail "a standby with nothing to follow must be refused"

# ---- A venue and its standby ----

start_venue venue.log "$work/primary" --replicate "127.0.0.1:$replicate_port"
expect venue.log "^replication: a standby may follow on 127.0.0.1:$replicate_port\$" \
    "the venue does not say that it can be followed"

"$bin/planck-standby" --allow-unmanaged --primary "127.0.0.1:$replicate_port" \
    --journal "$work/standby" --journal-sync 1 --stats 1 > "$work/standby.log" 2>&1 &
standby_pid=$!
wait_for standby.log '^following from shard=1 '

# The maker rests an order and stays. The taker trades with part of it,
# rests an order in the other shard's symbol, and leaves.
printf 'sell 1 10 1000\nwait 300000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 1 \
    > "$work/maker.log" 2>&1 &
maker_pid=$!
wait_for maker.log '^accepted client_order_id=1 '
printf 'buy 1 4 1000\nsell 2 5 500\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 2 \
    > "$work/taker.log" 2>&1 || fail "the taker exited with an error"
wait_for maker.log '^executed .* qty=4 price=1000 leaves=6 maker '

# What the feed carried, to compare with what the promoted venue publishes.
timeout 20 "$bin/planck-mdtap" --allow-unmanaged --stream 1 --listen "127.0.0.1:$feed_port" \
    --retransmit "127.0.0.1:$retransmit_port" --from-start --count 2 \
    > "$work/before.log" 2>&1 || fail "could not read the primary's feed"

# The standby has it all, on its own disk, and the venue knows.
for _ in $(seq 1 100); do
    same_journals "$work/primary" "$work/standby" && break
    sleep 0.1
done
same_journals "$work/primary" "$work/standby" ||
    fail "the standby's journal is not the venue's"
wait_for venue.log '^stats replication following=1 .* behind=0 unsynced=0 '
wait_for standby.log '^standby shard=1 written=[1-9][0-9]* synced=[1-9]'

# ---- The standby stops, and the venue trades on without it ----

kill -TERM "$standby_pid"
wait "$standby_pid"
standby_status=$?
standby_pid=""
[ "$standby_status" -eq 0 ] || fail "the standby exited with $standby_status when asked to stop"
expect standby.log '^left at shard=1 written=[1-9]' "the standby did not say where it stopped"
same_journals "$work/primary" "$work/standby" ||
    fail "the standby's journal changed as it stopped"

# One more trade, which the standby never hears of. Replication here is
# asynchronous: this is what a venue that dies now takes with it.
printf 'buy 1 1 1000\n' |
    "$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 2 \
    > "$work/taker2.log" 2>&1 || fail "the second taker exited with an error"
wait_for maker.log '^executed .* qty=1 price=1000 leaves=5 maker '
wait_for venue.log '^stats replication following=0 .* behind=[1-9]'

# ---- The venue dies without warning ----

kill -KILL "$venue_pid"
wait "$venue_pid" 2>/dev/null
venue_pid=""
kill "$maker_pid" 2>/dev/null
wait "$maker_pid" 2>/dev/null
maker_pid=""

# ---- Promotion: start a venue on what the standby holds ----

cp -r "$work/standby" "$work/standby-copy"

start_venue venue2.log "$work/standby"
expect venue2.log '^shard 1 replayed [1-9][0-9]* commands$' \
    "the promoted venue was not rebuilt from the standby's journal"
expect venue2.log '^replication: none\. ' "a venue nobody may follow does not say so"

# It publishes what the first venue published, message for message.
timeout 20 "$bin/planck-mdtap" --allow-unmanaged --stream 1 --listen "127.0.0.1:$feed_port" \
    --retransmit "127.0.0.1:$retransmit_port" --from-start --count 2 \
    > "$work/after.log" 2>&1 || fail "could not read the promoted venue's feed"
for line in 1 2; do
    before="$(grep "^$line " "$work/before.log")"
    after="$(grep "^$line " "$work/after.log")"
    [ -n "$before" ] && [ "$before" = "$after" ] ||
        fail "feed message $line changed at promotion: '$before' became '$after'"
done

# And it tells the maker what the first venue had told it, as far as the
# standby had heard, and then that its order was cancelled when this one
# started. The last fill is not there: the standby had stopped by then.
maker_order="$(sed -n 's/^accepted client_order_id=1 order_id=\([0-9]*\) .*/\1/p' "$work/maker.log")"
[ -n "$maker_order" ] || fail "could not find the maker's order id"
"$bin/planck-client" --allow-unmanaged --connect "127.0.0.1:$order_port" --client-id 1 --next-report 1 \
    < /dev/null > "$work/maker2.log" 2>&1 || fail "the maker could not log in to the promoted venue"
expect maker2.log '^recovering reports 1 to 3$' "the promoted venue holds nothing for the maker"
expect maker2.log "^earlier #1: accepted client_order_id=1 order_id=$maker_order " \
    "the promoted venue does not know the maker's order"
expect maker2.log "^earlier #2: executed order_id=$maker_order qty=4 price=1000 leaves=6 maker " \
    "the promoted venue does not know the maker's fill"
expect maker2.log "^earlier #3: canceled order_id=$maker_order qty=6 reason=disconnected " \
    "the promoted venue did not cancel what the first one left resting"

kill -TERM "$venue_pid"
wait "$venue_pid" || fail "the promoted venue did not exit cleanly"
venue_pid=""

# ---- A standby does not follow a journal that is not the one it holds ----

# The promoted venue has moved on. The copy taken at promotion is an
# earlier point of the same history, so a standby holding it may follow.
start_venue venue3.log "$work/standby" --replicate "127.0.0.1:$replicate_port"
"$bin/planck-standby" --allow-unmanaged --primary "127.0.0.1:$replicate_port" \
    --journal "$work/standby-copy" --journal-sync 1 --stats 1 > "$work/standby2.log" 2>&1 &
standby_pid=$!
wait_for standby2.log '^following from shard=1 '
for _ in $(seq 1 100); do
    same_journals "$work/standby" "$work/standby-copy" && break
    sleep 0.1
done
same_journals "$work/standby" "$work/standby-copy" ||
    fail "a standby that was behind did not catch up"
kill -TERM "$standby_pid"
wait "$standby_pid"
standby_pid=""

# The first venue's own directory is another matter. It holds a trade the
# promoted venue never knew of, and the promoted venue has gone its own
# way since, so the two histories have parted. Following is refused, the
# reason is given, and not a byte of the old copy is touched.
cp -r "$work/primary" "$work/primary-copy"
timeout 20 "$bin/planck-standby" --allow-unmanaged --primary "127.0.0.1:$replicate_port" \
    --journal "$work/primary" > "$work/standby3.log" 2>&1
[ $? -eq 3 ] || fail "a standby with another history did not refuse to follow"
expect standby3.log '^planck-standby: REFUSED: (Diverged|Ahead), shard [01]$' \
    "the standby did not say why it would not follow"
same_journals "$work/primary" "$work/primary-copy" ||
    fail "a journal the standby refused to follow from was changed"
wait_for venue3.log '^stats replication following=0 .* turned_away=1 '

kill -TERM "$venue_pid"
wait "$venue_pid" || fail "the venue did not exit cleanly"
venue_pid=""

echo "PASS"
