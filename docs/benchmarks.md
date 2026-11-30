# Benchmarks

Two programs measure planck. `planck-bench` times the pieces of the engine
inside one process. `planck-loadgen` drives a running `planckd` over TCP and
times it from outside, the way a client would see it.

Both keep every sample in a histogram and print percentiles, because for a
matching engine the figure that matters is the slow case. An average hides
it.

## Getting numbers worth trusting

1. Build Release. The benchmarks say so on their first line if you did not.

       ./build.sh --release

2. Ask the machine what it thinks of itself: `scripts/check_host.sh`. Every
   warning it prints is a source of tail latency.
3. Pin the threads, and give them cores nothing else uses. Best is cores
   taken out of the scheduler at boot with `isolcpus=` and `nohz_full=`.
4. Not under WSL2 or in a shared virtual machine, where another tenant can
   take the core at any moment. See W-30 in `weaknesses.md`.
5. Look at p99 and beyond, and run more than once. A `max` that moves by a
   factor of ten between runs is the machine, not the engine.

## planck-bench

    build/gcc-release/bench/planck-bench --cpu 2 --cpu2 3

| Option | Meaning |
|--------|---------|
| `--list` | Name the benchmarks and stop. |
| `--filter TEXT` | Run only benchmarks whose name contains TEXT. |
| `--samples N` | Operations timed per benchmark. Default 1,000,000. |
| `--cpu N` | Pin the measuring thread. |
| `--cpu2 N` | Pin the second thread of the two-thread benchmarks, and let it spin. Give this whenever you give `--cpu`, or those benchmarks crawl (W-87). |
| `--csv` | Comma separated output, for scripts. |
| `--quick` | A few thousand samples. Checks that everything runs. |

Every figure is nanoseconds for one operation.

| Row | What is timed |
|-----|---------------|
| `timer.empty_interval` | A start and a stop with nothing between. The smallest of these is taken off every other row, so no row includes the cost of timing it. |
| `book.add` | One order coming to rest in a book that holds 16,384 orders. |
| `book.cancel` | One cancel, of an order picked at random from that book. |
| `book.match_1_fill` | An incoming order that fills one resting order in full. |
| `book.match_10_fills` | An incoming order that fills ten. |
| `ring.push_pop` | One 32-byte command pushed and popped on one thread. |
| `ring.core_to_core` | One message stamped on one thread and read on another, with the ring empty each time. |
| `wire.decode_new_order` | What the gateway does to each request: find the frame, copy it out, check every field, build the command. |
| `shard.rest`, `shard.cancel`, `shard.trade` | A whole command through a shard, on the measuring thread: off the command ring, clock read, match, replies encoded and put on the outgoing rings. `trade` is one order filling one other. |
| `shard.*.journal` | The same with journaling on. The difference is all that journaling costs the matching thread. |
| `shard.*.disconnect` | The same with cancel on disconnect on, as a venue runs. The difference is what keeping each session's list of resting orders costs. |
| `shard_thread.*` | A shard on its own thread, as in the venue. From the moment a command is stamped to the moment its first report is read back, with one command in flight at a time. Two ring hops and the match. |
| `journal.commit_1`, `journal.commit_64`, `journal.commit_4096` | What it costs to make records safe: append that many, write them and wait for the disk to confirm. One sample is one commit. Nearly all of it is the disk, so this measures the disk under `--journal-dir`, not planck. It takes a thousandth of the samples the other rows take, because a sync is slow. |

The journal rows write a file named `planck-bench-PID.journal` in
`--journal-dir` and remove it afterwards. Without the option that is
`$TMPDIR` or `/tmp`, which is often memory and not a disk at all: a sync
there costs nothing and the rows mean nothing. Name a directory on the
disk you care about. Through `scripts/bench.sh`, pass it after `--`.

## planck-loadgen

Start a venue, then point the generator at it.

    build/gcc-release/apps/planckd --cpus 2-4 &
    build/gcc-release/bench/planck-loadgen --cpu 6 --sessions 4 --orders 1000000

It logs in `--sessions` connections and sends new orders. Most rest. A share
set by `--cross` (10 percent by default) cross and trade. Each session
cancels its oldest resting order once it holds more than `--depth`, so the
book stays the same size for the whole run, and at the end everything left
resting is cancelled. (The venue would cancel it anyway when the sessions
disconnect.) `--band-low`, `--band-ticks` and `--symbols` must
match what `planckd` was started with.

There are two ways to pace the load, and they answer different questions.

**Closed loop** (the default). Each session keeps `--window` orders
unanswered and sends the next when one is answered. This measures a round
trip with nothing queued. It cannot show overload, because the generator
slows down whenever the venue does.

**Fixed rate** (`--rate N`). N orders a second, on a schedule fixed before
the run starts. Two rows are printed:

| Row | Measured from | To |
|-----|---------------|----|
| `order.sent_to_answer` | the order was written to the socket | its answer was read |
| `order.due_to_answer` | the order was due on the schedule | its answer was read |

When the venue keeps up the two agree. When it falls behind, orders go out
late, and only the second row counts the time they spent waiting to be
sent. That row is what a client sending at that rate would have lived
through. Raise the rate until it climbs away from the first: that is the
venue's limit.

The summary line also reports rejects (and how many were Busy, the venue
shedding load), fills, cancels, and the most orders any session had
unanswered at once.

## Keeping and comparing runs

    scripts/bench.sh --cpus 2,3 --venue --venue-cpus 4-6 --loadgen-cpu 7

runs both programs and saves their output as CSV under `bench-results/`,
with a note of the machine, kernel and compiler. If an earlier run is there
it compares the new one with it. To compare any two by hand:

    tools/bench_compare.py bench-results/OLD bench-results/NEW

A row is flagged when its median grew by more than 10 percent or its p99 by
more than 25. On a shared or unpinned machine rows move that much on their
own, so a flag there is a reason to run again and no more.

## Results

### Development sandbox, 2026-11-26

A shared virtual machine with two CPUs at 2.1 GHz, GCC 13.3, Release,
`planck-bench --cpu 0 --cpu2 1`. **These are not the engine's numbers.**
They show that the benchmarks work and roughly where the time goes. The
tail columns in particular are the hypervisor taking the core away.

| benchmark (ns) | min | p50 | p90 | p99 | p99.9 |
|----------------|----:|----:|----:|----:|------:|
| timer.empty_interval | 20.0 | 26.7 | 29.5 | 43.3 | 115.7 |
| book.add | 11.4 | 16.2 | 21.9 | 34.8 | 75.7 |
| book.cancel | 9.5 | 23.8 | 29.5 | 104.3 | 197.6 |
| book.match_1_fill | 11.4 | 16.2 | 18.1 | 29.5 | 39.5 |
| book.match_10_fills | 50.5 | 140.5 | 171.0 | 209.0 | 304.3 |
| ring.push_pop | 2.9 | 5.7 | 6.7 | 11.4 | 17.1 |
| ring.core_to_core | 32.4 | 212.9 | 281.4 | 89,721 | 1,248,304 |
| wire.decode_new_order | 7.6 | 19.0 | 21.9 | 25.7 | 43.3 |
| shard.rest | 71.4 | 85.2 | 96.7 | 125.2 | 201.4 |
| shard.cancel | 66.7 | 87.1 | 117.6 | 193.8 | 334.8 |
| shard.trade | 88.6 | 121.4 | 129.0 | 155.7 | 216.7 |
| shard.rest.journal | 70.5 | 87.1 | 92.9 | 119.5 | 182.4 |
| shard.cancel.journal | 67.6 | 89.0 | 108.1 | 182.4 | 289.0 |
| shard.trade.journal | 87.6 | 125.2 | 129.0 | 151.9 | 224.3 |
| shard_thread.rest | 419.0 | 685.2 | 837.6 | 1,005 | 15,360 |
| shard_thread.cancel | 399.0 | 639.5 | 791.9 | 974.8 | 14,141 |
| shard_thread.trade | 414.3 | 746.2 | 883.3 | 1,036 | 15,360 |

What can be read from them even so:

- The book does its work in about 16 to 24 ns. A whole command through the
  shard takes about 85 ns. Most of the time on the matching path is spent
  around the book, not in it. See W-24.
- Journaling adds nothing visible to the matching thread. See D-12.
- Nor does cancel on disconnect, as far as this machine can tell: three
  runs of `shard.cancel` gave medians of 121, 129 and 133 ns, and three of
  `shard.cancel.disconnect` gave 85, 91 and 167. The rows are not in the
  table for that reason. See W-88.
- Crossing to another thread and back costs several times what the match
  does. On two shared CPUs that figure is mostly the machine.

`planck-loadgen` against `planckd --idle yield` on the same two CPUs, four
sessions at a fixed 20,000 orders a second: 9.8 microseconds at the median
from send to answer and 27 at p99. From the due time, 10.2 and 64. Five
busy threads on two CPUs, so again a check that the tool works and no more.

### Time to durable, development sandbox, 2026-11-27

The question behind D-12: if the venue told nobody anything until a command
was safe on disk, how much would that add to every answer? Two tools answer
it. Both must be pointed at the disk the journal will live on.

`planck-bench --filter journal.disk --journal-dir DIR` times a commit on
its own. On the sandbox's virtual disk, ext4, a Release build, microseconds:

| Row | p50 | p99 | p99.9 | max |
|-----|----:|----:|------:|----:|
| journal.commit_1 | 96 | 222 | 296 | 433 |
| journal.commit_64 | 164 | 343 | 531 | 844 |
| journal.commit_4096 | 1,123 | 2,621 | 5,867 | 24,842 |

So a sync costs about a tenth of a millisecond here whether it covers one
record or 64. That is what makes committing in groups worth doing.

`planckd --journal DIR --stats 1` prints `stats durable`: how long each
record waited from the recorder taking it to the end of the sync that
covered it. With `planck-loadgen --rate 20000 --orders 40000` against one
shard, about 39,000 commands a second, microseconds:

| `--journal-sync` | durable p50 | durable p99 | durable p99.9 | sync p50 | sync p99 |
|------------------|------------:|------------:|--------------:|---------:|---------:|
| 10 (the default) | 5,636 | 10,224 | 11,272 | 541 | 1,114 |
| 1 | 754 | 1,737 | 4,981 | 311 | 1,180 |
| 0, sync after every write | 172 | 606 | 3,080 | 156 | 401 |

How to read it:

- At the default, a record waits half the interval on average and the
  whole of it at worst. The interval is the cost, not the disk.
- At 0 the recorder syncs as fast as the disk allows, and whatever arrives
  during one sync is covered by the next. A record then waits about one
  sync: 0.17 ms at the median here. That is the floor on this disk, and it
  is what holding answers until they are durable would add.
- For scale, an order took about 0.2 ms from send to answer in the same
  runs. On this machine a durable answer would roughly double that.

These are from a shared virtual machine with a virtual disk. They show the
shape and that the tools work. Disks differ by a factor of a hundred: an
NVMe drive with power-loss protection confirms a sync in tens of
microseconds, a consumer SSD may take milliseconds, and some virtual disks
confirm at once without having written anything. Measure the real one.

### What `--durable` costs, development sandbox, 2026-11-28

The same load as above, `planck-loadgen --rate 20000 --orders 40000`
against one shard, from send to answer, in microseconds:

| Venue | p50 | p90 | p99 | p99.9 |
|-------|----:|----:|----:|------:|
| `--journal DIR` | 207 | 320 | 414 | 1,061 |
| `--journal DIR --durable` | 492 | 702 | 2,871 | 6,242 |

So on this virtual disk a durable answer takes about 0.3 ms longer at the
median, which is two syncs' worth: the one in progress when the command
arrives, and the one that covers it. The tail grows more, because every
stall of the disk is now a stall of every answer waiting on it. The same
warning applies as above: a shared virtual machine, a virtual disk. The
figure that decides D-12 is the one from the real disk.

### What `--wait-for-standby` costs, development sandbox, 2026-11-30

The same load again, with `planck-standby` on the same host over
loopback. Two runs of each. Microseconds, from send to answer:

| Venue | Standby | p50 | p90 |
|-------|---------|----:|----:|
| `--journal DIR` | none | 224, 224 | 349, 356 |
| `--journal DIR --durable` | none | 556, 627 | 1,653, 1,111 |
| `--wait-for-standby received` | `--journal-sync 10` | 513, 499 | 826, 969 |
| `--wait-for-standby disk` | `--journal-sync 0` | 855, 869 | 1,995, 32,825 |
| `--wait-for-standby received --durable` | `--journal-sync 10` | 812, 769 | 2,621, 2,792 |

What this shows and does not show:

- **It works, and `received` is the cheap one,** as expected: about
  0.3 ms at the median here, against 0.35 to 0.4 ms for this venue's own
  disk and 0.65 ms for the standby's disk.
- **The 0.3 ms is not the link.** A round trip on loopback is tens of
  microseconds. Nothing was pinned, so every thread sleeps when idle, and
  the replication thread and the standby each add a sleep to the path.
  The replication thread never spins and has no CPU of its own (W-136).
- **The tails mean nothing.** p99 ranged from 4 ms to 138 ms between two
  runs of the same thing, both ends sharing two CPUs and one virtual
  disk. They are left out.
- The figure that decides anything is from two machines (W-135).

### Real hardware

Not measured yet. See W-50. For durability, run the two commands above on
the machine and disk that will hold the journal, and put the tables here.
