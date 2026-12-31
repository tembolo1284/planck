# Architecture

How planck is put together and why. Read this before changing anything
structural. Choices that could still go another way are in
[decisions.md](decisions.md), and what is known to be wrong is in
[weaknesses.md](weaknesses.md). Ids like D-12, S-05 and W-70 point there.

## Principles

1. **One thread owns each piece of state.** A shard's books belong to that
   shard's thread and nobody else reads or writes them. There is no lock and
   no atomic between a command and its book (S-04).
2. **Threads talk only through rings.** Every ring has exactly one writer and
   one reader, and is wait-free.
3. **All memory is taken at startup.** Every table, pool and queue is carved
   from an arena before the first order arrives. Nothing on a hot path
   allocates, and nothing takes a page fault, because the pages were touched
   in advance by the thread that will use them.
4. **Never drop a message.** If a consumer falls behind, the producer waits.
   A venue that loses a fill is wrong. One that is briefly slow is only slow
   (S-05).
5. **One trust boundary.** Bytes from a socket are checked once, in the
   gateway. Past it, every field is trusted and nothing is checked again
   (S-09).
6. **No exceptions, no RTTI, bounded loops, contracts everywhere.** The NASA
   "Power of Ten" rules, adapted (S-02). See
   [contributing.md](contributing.md).

## Threads and rings

```
 clients                                                      subscribers
    |  TCP                                                         ^  UDP
    v                                                              |
+---------+  commands   +---------+  market events   +-----------+
| gateway | ----------> |  shard  | ---------------> | publisher | <-- retransmit
|         | <---------- |         |                  +-----------+     requests
|         |             |         |                        | copy of the feed
|         |             |         |                  +-----------+ <-- snapshot and
|         |             |         |                  | recovery  |     replay requests,
|         |             |         |                  +-----------+     TCP
+---------+   reports   |  books  |  journal entries +-----------+
                        +---------+ ---------------> | recorder  | --> shard-NN.journal
                                                     +-----------+
```

| Thread | Count | Owns | Does |
|--------|-------|------|------|
| shard | 1 to 16 | Order store, books for its symbols, its four rings | Matches. Nothing else. |
| gateway | 1 | Every client connection | Frames bytes, validates, routes commands in, copies reports out |
| publisher | 1 | The feed sockets and retransmit history | Numbers market events, packs them into datagrams, answers retransmit requests |
| recovery | 0 or 1 | A copy of every stream's books, and its recent messages | Applies the feed to the copy, answers snapshot and replay requests over TCP |
| recorder | 0 or 1 | The journal files | Drains journal rings to disk and syncs |
| replication | 0 or 1 | A connection to the standby | Reads the journal files and sends what the standby lacks |

| Ring | Element | Size | Producer | Consumer |
|------|---------|-----:|----------|----------|
| commands | `Command`, 32 bytes | 65,536 | gateway | shard |
| reports | `Report`, 64 bytes | 65,536 | shard | gateway |
| market | `MarketEvent`, 48 bytes | 65,536 | shard | publisher |
| journal | `JournalEntry`, 48 bytes | off by default | shard | recorder |
| tee | `FeedRecord`, 64 bytes | 65,536, with `--recovery` | publisher | recovery |

Sizes are the defaults in `ShardConfig`. Each shard has its own set.

A symbol belongs to exactly one shard. `planckd` puts symbol S on shard
S mod N (D-10). Orders in different shards never interact, which is what
lets shards run in parallel with nothing shared.

## The life of an order

1. **Gateway reads** bytes from a client's socket and takes one cycle
   counter reading for the batch (`ingress_tsc`).
2. **Framing.** `wire::next_frame` finds one complete message. A length or
   type that is not in the protocol drops the connection.
3. **Trust boundary.** `wire::well_formed` checks every field: enums in
   range, reserved bytes zero. A malformed order is rejected to the client.
4. **Routing.** The symbol picks the shard. An unknown symbol is rejected
   here. For a cancel, the shard is read from the top four bits of the order
   id, so there is no lookup.
5. **Command ring.** The gateway builds a 32-byte `Command` and pushes it.
   If the ring is full the order is rejected as Busy at once (W-07).
6. **Shard pops** the command, reads its clock once, and gives the command
   that timestamp. Every message the command causes carries the same time.
7. **Matching.** `OrderBook::add` or `cancel`. Fills are reported through a
   callback that the compiler inlines.
8. **Encoding.** The shard writes each reply as a finished wire message into
   a stage: reports for the sessions involved, market events for the feed,
   and, if journaling, the command itself with its sequence and timestamp.
9. **Publishing.** Before taking the next command the shard moves the stage
   into the rings. If a ring is full it stops taking commands until there is
   room.
10. **Gateway picks up** the report, finds the session by id, and copies the
    already-encoded bytes into that session's send buffer. One `send()` per
    session per pass.
11. **Publisher picks up** the market event, gives it the stream's next
    sequence number, appends it to the current datagram and to the history.
12. **Recorder picks up** the journal entry, adds a checksum, and appends it
    to the shard's file.

The gateway measures steps 1 to 10: the report carries `ingress_tsc` back,
and the gateway records the difference in a histogram that `planckd --stats`
prints. That figure leaves out the kernel's network stack on both sides
(W-66).

## Modules

Bottom up. Each module may use only those above it in this list.

### core (`include/planck/core/`)

| File | Holds |
|------|-------|
| `strong.hpp`, `types.hpp` | `Strong<Tag, T>`: `Price`, `Qty`, `OrderId`, `SymbolId`, `SessionId`, `ShardId`, `Nanos`. A price cannot be passed where a quantity is wanted. Also `Side`, `OrderType`, `TimeInForce`. |
| `status.hpp` | `core::Status`, the result of every fallible call. `[[nodiscard]]`, so ignoring one does not compile. |
| `contract.hpp` | `PLANCK_EXPECT`, `PLANCK_ENSURE`, `PLANCK_ASSERT`, `PLANCK_VERIFY`. See [building.md](building.md) for the modes. |
| `config.hpp` | Hard limits: 16 shards, 4096 symbols, 1024 session slots, 64-byte cache line. |
| `bits.hpp`, `hint.hpp` | Power-of-two helpers, prefetch, `cpu_relax`. |

### sys (`include/planck/sys/`)

Everything that touches the operating system directly.

- **`clock.hpp`**: `tsc_now()` reads the cycle counter, about 20 cycles and
  no system call. `TscClock` converts ticks to nanoseconds after a 50 ms
  calibration against `CLOCK_MONOTONIC_RAW`, and anchors to the wall clock.
  `sample_wall()` reads counter and kernel clock as one instant, by
  bracketing the kernel read between two counter reads and keeping the
  tightest of several attempts.
- **`cpu.hpp`**: pin a thread, name it, check that its CPU is isolated, go
  real-time. `configure_hot_thread()` does all of it in one call.
- **`memory.hpp`**: `map_region()` with 2 MiB pages where available,
  `prefault()`, `lock_all_memory()`.

### mem (`include/planck/mem/`)

- **`Arena`**: a bump allocator over one mapped region. The only source of
  memory in planck. No free, no reset.
- **`IndexPool<T>`**: fixed-capacity pool addressed by 32-bit index, with the
  free list stored inside the free slots. Last released is first reused,
  because it is the one most likely still in cache.
- **`CacheAligned<T>`**: gives a value a cache line to itself.

### book (`include/planck/book/`)

The order book for one symbol, and the order store shared by all of a
shard's books.

**Price ladder.** Prices are integer ticks in a fixed band per symbol:
`[band_low, band_low + band_ticks)`, where `band_ticks` is a power of two
from 64 to 262,144 (S-06). The ladder is a flat array with one 16-byte
`Level` per tick. Finding a price is one subtraction and one index. Bids and
asks share the array, since in an uncrossed book every bid is below every
ask.

**Bitmaps.** One bit per tick per side says whether the level is occupied,
with summary levels above so that "next occupied level" is a few word
operations (`LadderBitmap`). Best bid and best ask are cached.

**Orders.** A resting order is 32 bytes, two to a cache line, in a pool
indexed by 32-bit slot. Each level is a doubly linked FIFO of slots. Add
without a match and cancel are O(1). A match is O(orders filled).

**Order ids** pack three things:

```
bits 60..63  shard     which matching thread owns the order
bits 24..59  sequence  counts up from 1, never reused
bits  0..23  slot      index of the order in the store
```

Lookup is one array read: go to the slot, compare the id stored there. No
hash table. The shard bits let the gateway route a cancel with no lookup at
all (S-07). An order that never rests gets a reserved slot value.

**Rules.** Price-time priority. Trades happen at the resting order's price.
Time in force is Day (rest), IOC (trade what you can, cancel the rest) or
FOK (all at once or nothing, checked before anything trades). A market order
is a limit order at the far edge of the band that never rests. An order that
may rest takes its slot before matching, because fills cannot be taken back
if no slot turned up afterwards. That has one odd consequence (W-23).

### ring (`include/planck/ring/spsc.hpp`)

`SpscRing<T>`: a bounded queue for exactly one producer thread and one
consumer thread. Wait-free: every call finishes in a bounded number of
steps.

- Producer fields and consumer fields sit on separate cache lines.
- Each side keeps a private copy of the other's index and re-reads the real
  one only when the copy says the queue looks full or empty. Most calls touch
  no memory the other thread writes.
- Indices count up forever and are masked on use, so there is no wrap logic
  and no wasted slot.
- `try_push_all` publishes a batch with one index update. `drain` consumes a
  batch with one.

### wire (`include/planck/wire/`)

The protocol. Every message is a fixed-size struct with no padding, so what
is in the struct is what is on the wire, and encode and decode are one
`memcpy`. Full reference in [protocol.md](protocol.md).

- `next_frame()` finds one message in a byte stream.
- `decode<T>()` copies it out and checks length and type.
- `well_formed()` checks the values inside. This is the trust boundary.

`static_assert`s pin every size and offset, so an accidental layout change
fails the build.

### engine (`include/planck/engine/`)

`Shard`: one matching thread and everything it owns. `messages.hpp` defines
what travels on the rings.

- **`init()`** must be called on the thread that will run the shard, so the
  memory it touches lands on that thread's NUMA node. It pins the thread if
  asked, maps and prefaults memory, builds the books and calibrates the
  clock.
- **`poll()`** handles up to 64 commands. It never blocks, with one
  exception: a single command whose output exceeds the 128-entry stage while
  a consumer's ring is full has to wait for room, because fills already
  reported cannot be undone. An order that sweeps many others does that.
- **`try_finish()`** carries on with a command that could not be finished
  in one go. Only a close can be like that. `poll()` calls it before taking
  each command.
- **`run()`** calls `poll()` until told to stop, spinning or yielding when
  idle, and then calls `wind_down()`.
- **`wind_down()`** is the last thing the shard's thread does. The last
  command may have been handled with a ring full, and what it staged, its
  journal entry included, has to go out before the thread leaves. It
  takes no new command, waits for room for a bounded time, and says
  whether it finished. A program that drives the shard with `poll()`
  calls it itself (F-48).
- **`try_replay()`** carries out one journaled command with its original
  timestamp. It publishes market data as usual, reports to nobody, and does
  not journal again. It marks the command durable and replicated before
  handling it, because the journal already holds it. A publisher that holds
  events back until they are committed therefore lets the replayed stream
  through with no recorder running (F-45).

**Commands.** Four kinds: a new order, a cancel, one session closed, all
sessions closed. The last two come from the gateway, never from a client.

**Cancel on disconnect** (S-27, S-29). A shard asked for it
(`ShardConfig::cancel_on_disconnect`, which `planckd` always sets) keeps a
doubly linked list of resting orders for every session: two indices per
order slot in an array beside the order store, and a head per session id.
The shard links an order when it comes to rest and unlinks it when it is
cancelled or filled in full. The book knows nothing of this. When a session
closes, the shard walks its list, newest first, and cancels each order
through the book as if asked to: a `Canceled` with reason Disconnected for
the owner and an `MdDeleted` for the feed. "All sessions closed" does that
for every session id in turn. A shard not asked for it treats both commands
as no-ops, though it still counts and journals them.

A close can cancel far more orders than the stage holds, and unlike a sweep
it can stop anywhere. So it never waits: it cancels a stage-full, publishes,
and carries on, and if a ring is full `poll()` returns with the close
unfinished and resumes on the next call. No other command is taken until it
is done, and every cancel carries the one timestamp of the command, so the
outcome is the same however often it was interrupted. That matters to
replay, and to anything that drives a shard on a single thread (W-25).

**Backpressure.** If the report, market or journal ring is full, the shard
stops taking commands. Its command ring then fills, and the gateway starts
answering Busy. Nothing is dropped anywhere.

**A consumer that has died** leaves the shard waiting for good, and that
must not look like a venue that is merely quiet (S-42). So a shard says
when it is waiting and for which ring: `stalled_since()` and
`stalled_on()`, readable from any thread. The time is counted from the
last message that went out, so a consumer that is slow keeps setting it
back and only one that has stopped lets it run. The recorder says the
same of a sync the disk has not answered: `syncing_since()`. `planckd`
looks at both ten times a second. At half of `--stall-limit` it warns, and
at the limit it names the shard, the ring and who should have been taking
from it, and stops with exit status 1.

A shard that is waiting between commands sees the stop flag like any
other. One that is waiting inside a command, because that one command
made more messages than the stage holds, does not, and has to be told:
`abandon()`. It drops what the command had left to say, journals nothing
more and handles nothing more. Nobody was told of that command and no
record says it happened, so a restart finds a venue in which it never
did. If a thread cannot be stopped at all, because it is the one inside
the hung sync, the venue exits five seconds later regardless.

One shard waiting does not hold up another. Their rings are their own,
and the gateway answers Busy only for the symbols of the shard that is
stuck.

A library user who watches nothing still has the old backstop: after 2^34
spins inside a command the process aborts.

**Timestamps.** One clock reading per command, shared by every message that
command causes (D-08). The clock is re-anchored to the wall clock at most
once a second and only when the shard is idle. Timestamps are clamped so
they never go backwards, even if the wall clock does.

### net (`include/planck/net/`)

Thin, non-blocking wrappers. `Socket` owns a descriptor. `tcp_listen`,
`tcp_accept`, `tcp_connect`, `udp_open_sender`, `udp_open_receiver`.
`Poller` wraps epoll, level-triggered. Hot threads call it with a zero
timeout and never sleep in the kernel.

Two details that were learned the hard way:

- A plain UDP port may be bound by one socket only. Only multicast receivers
  share (F-06).
- A connected UDP sender that got "nobody there" reports it on the next
  send and does not perform that send. The publisher retries once (F-05).

### gateway (`include/planck/gateway/`)

One thread that owns every client connection.

- **Sessions and connections** (S-24). A session is a client's standing
  with the venue. Its id is the client id it logs in with, 1 to 65,535, the
  same on every connection and across restarts, and it is what owns orders
  in the shard and in the journal. A connection is one TCP link in one of
  1024 slots. A table maps each session id to the slot of the connection
  speaking for it, if any. That table is how a report finds its way out.
- **Numbered reports** (S-33). Every report to a session goes through one
  function, `deliver()`, whether a shard made it or the gateway did. It
  gives the report the session's next number, copies it into the session's
  ring of held reports if the session has one, and queues it for the
  connection if there is one and it is up to date. The number is not on
  the wire: the client counts. A connection that asked at login for older
  reports is "behind": new reports are only held, and each pass sends it as
  many held ones as its buffer has room for, until it has caught up. So a
  connection is a cursor into its session's reports, and order is kept by
  there being one cursor. The rings are one arena block, set aside at
  startup.
- **At most once** (S-34). The gateway keeps the highest client order id
  of each session and ignores a `NewOrder` that is not above it. It is the
  gateway and not a shard because one session's orders spread over shards
  and only the gateway sees them in the order they were sent. At startup
  the table is filled from the journals: `journal::replay()` shows each
  command to a caller that asks, and `planckd` keeps the highest order id
  per session.
- **Disconnects** (S-27). When a connection that had logged in ends, the
  gateway pushes a "session closed" command to every shard, behind whatever
  that session had already sent. If a shard's ring is full the close is
  owed and goes out on a later pass, and until then that session may not
  log in again, or the late close would cancel its new orders. When the
  gateway itself starts, it pushes "all sessions closed" to every shard
  (S-28).
- **Buffers.** 4096 bytes in and 64 KiB out per session, all preallocated.
- **Slow clients.** A client whose out buffer fills is disconnected. Holding
  its backlog would mean unbounded memory or stalling everyone (D-03).
- **Per pass:** up to 8 accepts, 4 reads per ready socket, 256 reports per
  shard, one send per session with something to say.
- **Silence** (S-31). Each connection carries the time it was last heard
  from and last sent to, on the gateway's own clock, read once a pass. A
  few times in each interval the gateway looks over every slot: it ends a
  connection not heard from for the idle timeout, or not logged in by
  then, and it sends a `Heartbeat` to a client sent nothing for the
  heartbeat interval. If two passes are 100 ms or more apart the gateway
  itself was held up, and everyone gets a fresh start: what they sent
  meanwhile has not been read yet. Off unless configured. `planckd` turns
  it on.
- **Login** checks the protocol version, that the client id is in range,
  that it is listed with that token if the venue has a clients file
  (`Credentials`, S-23), and that no other connection holds the session. A
  refused login is told why and disconnected (S-25).

### feed (`include/planck/feed/`)

**Publisher.** One UDP stream per shard, each with its own sequence numbers
from 1. Messages are packed several to a datagram, never split, and a
datagram stays under 1400 bytes so it does not fragment. A quiet stream
sends a heartbeat every second carrying the next sequence number, so a
subscriber can tell silence from loss. The last 65,536 messages of each
stream are kept, and any range can be re-requested over UDP, up to 512
messages per request.

**Receiver.** The subscriber's side. Delivers each message exactly once and
strictly in sequence. On a gap it stops, asks for a resend from the first
missing message, and discards anything newer until the hole is filled
(go-back-N, D-04). After 100 unanswered requests, 2 ms apart, it declares
the gap lost and carries on, and `stats().lost` going up means its books
are no longer complete. From then on `stale()` is true.

Given a recovery service (`ReceiverConfig::recovery_server`) it never does
that (S-40). It begins stale, with a snapshot, and a gap of more than 512
messages, or one the retransmit port will not fill, makes it stale again.
While stale it delivers nothing from the live stream and only notes how
far the stream has got. It connects to the service without blocking, asks
for a replay from the first message it misses, falls back to a snapshot if
that is `TooOld`, and keeps asking until it is within reach of the live
stream. A snapshot is handed to the same handler as the feed: a
`SnapshotBegin`, the resting orders as `MdAddOrder`, a `SnapshotEnd`. A
handler that keeps books clears them at `SnapshotBegin` and needs to know
nothing else. If the service cannot be reached or will not help, the
receiver stays stale and tries again. It does not go back to guessing.

It follows one venue and one start of it (`ReceiverConfig::follows`, a
`wire::Following`, S-47). The identity in a datagram, or at the head of a
snapshot or a replay, is judged before anything else in it. A venue that is
not the one followed is dropped and counted, and its sequence numbers are
never looked at. A later generation of the venue followed begins the stream
again: the place in the old stream and any gap in it are forgotten, and
with a recovery service the receiver goes stale and starts from a snapshot.

**The retransmit port is rationed** (S-40): a budget of messages a second
for each address, kept for the 64 addresses heard from most recently, and
one for the port as a whole. The second is the one that holds against
somebody who writes a different return address on every request.

### perf (`include/planck/perf/histogram.hpp`)

`Histogram`: 1920 fixed buckets, 32 per power of two, error under about 3
percent at any magnitude, 15 KiB. `record()` is a shift, an add and an
increment. One writer, no locking.

### recovery (`include/planck/recovery/`)

How a subscriber that has lost its place gets it back (S-38). So far this
is one class.

- **`BookImage`**: the resting orders of one stream, kept up to date by
  applying the stream's own messages, and able to write them out as a
  snapshot at any message. Nobody asks a shard what its books hold. The
  image is a subscriber like any other, so a snapshot cannot disagree with
  the feed, and a shard is never interrupted to make one.
- It keeps one list of every resting order in the order they started
  resting, over all symbols, and an index from order id to list entry.
  Replaying that list as `MdAddOrder` messages rebuilds every book with
  the right order at the front of every price, because at a price the
  first to arrive is the first to trade, a fill never moves an order, and
  an order only ever leaves (W-109).
- A message out of turn, or one that does not fit the books, breaks the
  image for good: it says so, refuses everything after, and writes no
  snapshot until it is reset. A copy that might be wrong is worth less
  than none.
- A subscriber uses the same class the other way round: `reset()`,
  `restore()` each order of a snapshot, then `apply()` the feed.

- **`Service`**: one thread, started by `planckd --recovery`. For every
  stream it owns a `BookImage`, the last 65,536 messages, and one
  snapshot buffer. The publisher hands it a numbered copy of everything
  it publishes, through one ring per stream (`feed/tee.hpp`), and never
  waits: when the ring is full the copy is dropped and counted. The
  service sees the hole in the numbers and from then on refuses to vouch
  for that stream (W-111).
- It answers two requests over TCP (S-39). A snapshot is written into the
  stream's buffer and sent from there, so several subscribers who ask
  together are sent the same bytes and the books are walked once. A
  replay is copied out of the history 16 KiB at a time, and each time the
  service checks that what it is about to send has not been overwritten.
- Everything a subscriber can cause is bounded, because this is the one
  port of a venue that answers strangers with more than it was sent:
  connections in all and per address, requests per second, messages per
  replay, how often a snapshot is made, how long an answer may take, how
  long a connection may idle, and how much unsent data the kernel may
  hold for a connection that has stopped reading.
- It is not on anyone's hot path. It is never pinned and never spins.

### What a client was told, across a restart (S-41)

A shard that replays its journal makes every report it made the first
time and puts none of them on its ring, because the connections they were
for are gone. With `Shard::replay_reports_to()` it hands each one, and the
time of the command that caused it, to whoever asked. `planckd` asks with
an `engine::ReplayedReports` per shard, which keeps the latest
`--retain-reports` of each session.

When the gateway starts it takes all of them (`GatewayConfig::replayed`).
For each session it merges what the shards kept, by time, the lower shard
first where two times are equal, and holds the latest `--retain-reports`
of the result exactly as it holds reports that nobody was connected to
hear: numbered from 1, for the client to ask for at login. The shards'
copies are then let go. Nothing new is written to disk and there is no
second record to disagree with the journal.

What this does not do is bring back the numbers a client had. Those came
from the order in which the gateway happened to read the shards' rings,
which nothing recorded. So the run has a new epoch, as before, and a
client reconciles by order id and match id.

### journal (`include/planck/journal/`)

The journal records **commands, not effects** (S-12). Matching is
deterministic, so replaying the same commands with the same timestamps into
an empty shard rebuilds the same books and publishes the same market data,
byte for byte. The shard writes the journal, not the gateway, because only
the shard knows the order it handled commands in and the time it gave each.

- **`format.hpp`**: one file per shard, a 64-byte header then 48-byte
  records, each with a CRC-32C. Layout in [protocol.md](protocol.md).
- **`Writer`**: appends. On opening an existing file it reads it all, cuts
  off a torn last record, and refuses a file with damage in the middle or
  from a different configuration.
- **`Reader`**: reads and checks, and can tell a torn tail from damage with
  good records after it.
- **`Recorder`**: the thread. Drains journal rings into the files and syncs
  at least every `sync_interval` (10 ms).
- **`replay()`**: rebuilds a fresh shard from its file.
- **`fingerprint()`**: a hash of everything that affects matching (shard id,
  order capacity, symbols and bands). A journal only replays into the
  configuration that wrote it (W-74).

**Durability is asynchronous by default** (D-12). The shard answers first
and the recorder writes after. A process crash loses nothing, since the
kernel has the data. A power cut can lose up to one sync interval of
commands that clients were already told about (W-70).

**The commit boundary** (S-36) is the alternative, `planckd --durable`.
The shard does not change: it matches at once and never waits for a disk.
What changes is when anyone hears of it:

- Every `Report` and `MarketEvent` carries `commit`, the low 32 bits of
  the journal sequence of the command that caused it.
- Each shard has a mark, `Shard::durable()`: the sequence of the last
  command known to be on disk. The recorder moves it, after each sync and
  never before.
- The gateway and the publisher take from a shard's rings with
  `drain_while`, which stops at the first message whose command is past
  the mark. That message and everything behind it wait in the ring, in
  order, until a later pass.

So the rings between the shard and its consumers are also the queue of
things not yet safe to say, and nothing is copied or reordered to hold it.
The price of that is backpressure: a disk that stalls fills those rings,
and then the shard stops (W-104).

**If the journal fails** the recorder tells every shard
(`Shard::journal_failed()`), the mark stops moving, and `planckd` shuts the
venue down (S-37). The library only reports the failure. What to do about
it is the program's decision.

### replication (`include/planck/replication/`)

A second machine that holds the journal (S-43). A venue is a function of
its journal, so a copy of the journal is a copy of the venue.

```
primary                                           standby
shard --ring--> recorder --> shard-NN.journal
                                  |  read, up to what the recorder
                                  v  says it has written
                              Sender ----TCP----> Receiver --> shard-NN.journal
                                     <---acks---
```

- **`Sender`** runs in the primary, on a thread of its own, with
  `planckd --replicate`. Unless answers wait for the standby (below) it
  takes nothing from the shards, and one number a shard from the
  recorder: `Recorder::written()`, how many records of the
  file are whole. It reads the file up to there and sends the records as
  they are. The file is the buffer. A standby that is slow, or away for an
  hour, is behind, and nothing fills up.
- **`Receiver`** is the standby, the program `planck-standby`. It checks
  each record's checksum and number before it writes it, at the same
  offset as in the primary's file, syncs within `--journal-sync`, and
  acknowledges how much is written and how much is on its disk.
- **The files are the same, byte for byte,** headers included: the primary
  sends its file headers first and the standby begins its files with them.
  `cmp` is a complete check.
- **A standby never follows a journal that is not its own.** When it
  connects it says how many records it holds for each shard and the
  checksum of the last. The primary looks up that record in its own file.
  If the standby holds more, the answer is `Ahead`: the primary lost the
  end of its journal in a crash and the standby is now the better copy.
  If the record differs, `Diverged`. Either way the standby stops, says
  so, and changes nothing. Which copy to keep is for a person to decide.
- **A standby follows one venue** (S-50). Each end begins by saying who
  it is: the standby which history its copy is of and which start it last
  followed, the primary which venue it is and which start. The standby
  judges the primary by `wire::Following`, as a client and a subscriber
  do, and writes what it accepts into its own `venue.identity`
  (`journal::IdentityStore::keep()`, S-49) before it takes the layout, so
  before any record. Another history, an earlier generation and a twin
  are refused for good. `planckd --identity` with `--replicate` is the
  primary's end of it and `planck-standby` the other (S-51).
- **The venue judges the standby too** (S-52). A copy of another history
  or of a twin is turned away. A copy that followed a later generation of
  the venue's own history is proof that the venue was replaced: `Sender`
  records the generation, and `planckd` stops as it does for a failed
  journal.
- **Promotion is a restart.** Stop `planck-standby`, start `planckd` with
  the primary's options on the standby's directory. It replays, as any
  restart does: the same books, the same feed from message 1, and each
  client's reports held again (S-41). With an identity it is `--identity
  resume`, and the venue is the next generation of the history copied.
- The link has its own small protocol, in `replication/link.hpp`, now at
  version 2. It is not the order entry protocol, shares no version number
  with it, and no client ever speaks it.

**Answers that wait for the standby (S-44).** With
`planckd --wait-for-standby` the commit boundary has a second mark.

```
shard.durable()      moved by the recorder, after each sync
shard.replicated()   moved by the Sender, as the standby acknowledges
shard.committed()    whichever of those the commit rule needs, the lower
```

- The gateway and the publisher hold reports and market data until
  `committed()` has reached the command that caused them. They did this
  already for `--durable`. Only what they compare with has changed.
- **The commit rule** is set on each shard before any thread runs: the
  disk (`--durable`), the standby (`--wait-for-standby`), or both. The
  default is the disk alone, which is what `durable()` always meant.
- `received` moves the mark to what the standby has written to its file.
  `disk` moves it to what the standby has synced. The standby says both in
  every acknowledgement, and says them once as soon as it is told to go,
  news or not.
- The shard still never waits. A standby that is away holds answers
  back, not matching, until a ring fills.
- **Patience.** The `Sender` notes everything written at one moment and
  times how long the standby takes to have all of it. Past
  `--standby-patience` the venue goes on alone: the mark follows what is
  written, and people are told things the standby may not hold. Alone,
  with a standby attached, the same question is put the other way round:
  once the standby has had everything written at one moment within the
  patience, it is waited for again. With no patience the wait has no
  end, and `planckd` stops the venue at `--stall-limit`, as it does for
  anything else that is stuck (S-42).
- What a venue was rebuilt from is not waited for. Nobody is waiting to
  hear about it.

What this does not yet do is in the replication plan in `decisions.md`:
taking over means a replay (R3), and nothing stops an old primary from
coming back (R4).

### apps, bench, capi

Outside the library. See [operations.md](operations.md),
[benchmarks.md](benchmarks.md) and [c_api.md](c_api.md).

## Startup and shutdown in planckd

Order matters, and `apps/planckd.cpp` is the reference.

**Start:**

1. Each shard thread starts and calls `Shard::init()` on itself.
2. The publisher starts. It must be running before replay, because replay
   publishes market data and something has to drain it.
3. Each shard replays its journal, if there is one, on its own thread.
   Replayed commands count as committed, so a venue that holds its output
   (`--durable`, `--wait-for-standby`) publishes the rebuilt stream without
   waiting for step 4 (F-45).
4. The recorder starts. It checks that each journal's next sequence number
   is the one its shard will produce.
5. The gateway starts. Its first act is to tell every shard that all
   sessions are closed, which cancels every order the journals rebuilt
   (S-28). Those cancels are journaled and go out on the feed.
6. `ready` is printed.

**Stop** (SIGINT or SIGTERM): shards first, then the gateway and publisher,
then the recorder, which writes and syncs whatever is left. Orders in flight
when the shards stop get no answer (W-61).

A shard does not leave with a command half told. It polls until a pass
handles nothing, and then winds down: if the last command still has
reports, market data or its journal entry staged because a ring was full,
it waits for the gateway, the publisher and the recorder, which all outlive
it, to make room. The wait is `--stall-limit`, or 10 seconds when that is 0.
If it runs out, `planckd` says which shard, which command and what never
went, and exits with status 1 (F-48). Commands still queued behind that one
are not taken: they were never given a sequence, and nobody was told
anything about them.

## Limits

| What | Limit | Where |
|------|------:|-------|
| Shards | 16 | `core::kMaxShards` |
| Symbol ids | 0 to 4095 | `core::kMaxSymbols` |
| Session slots | 1024 | `core::kMaxSessions` |
| Client ids, which are session ids | 1 to 65,535 | 16-bit `SessionId` |
| Clients in a clients file | 4,096 | `Credentials::kMaxClients` |
| Clients connected at once | 256 by default | `GatewayConfig::max_sessions` |
| Connections over a run | no limit | |
| Resting orders per shard | 1,048,576 by default, 16,777,215 at most | `ShardConfig::order_capacity`, 24 slot bits |
| Orders per shard, ever | about 68 billion | 36 sequence bits |
| Price band | 64 to 262,144 ticks, a power of two | `OrderBook` |
| Price | signed 32-bit ticks | `core::Price` |
| Quantity | unsigned 32-bit | `core::Qty` |
| Largest wire message | 64 bytes | `wire::kMaxMessageSize` |
| Largest report | 48 bytes | `wire::kMaxReportSize` |
| Largest datagram | 1400 bytes | `wire::kMaxDatagramSize` |
| Feed history per stream | 65,536 messages by default | `PublisherConfig` |

## What would change the shape

A few open decisions would reach across modules if taken. Know about them
before designing on top of the current shape.

- **Keeping orders through a disconnect (D-18)** has what it needed: a
  returning client can now learn what happened to its orders, across a
  restart as well (S-41).
- **Report numbers that survive a restart** would need the order in which
  the gateway interleaved the shards' reports to be recorded somewhere.
  S-41 does without: it rebuilds the reports and gives them new numbers.
- **A limit on resting orders per session (D-19)** is a check where an
  order comes to rest, and a counter beside each session's list.
- **Group commit (D-12)** means holding reports until the sync that covers
  them: a path from recorder back to gateway.
- **Feed snapshots (D-05)** and **journal snapshots (W-72)** are the same
  mechanism, book state as of a sequence number, and should be built once.
- **More than one gateway (W-06)** needs one command ring per gateway per
  shard, because the rings are single producer.
- **Order modification (D-07)** is a third command kind through gateway,
  shard, book, journal and wire.
