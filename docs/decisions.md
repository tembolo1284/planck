# Decisions

Choices that shape planck and could reasonably have gone another way. The
open ones are being settled one at a time, in the order under "Agreed plan".
Until one is settled the code does what "Today" says.

Things that are simply broken or missing live in `weaknesses.md`.

## Agreed plan

Decided on 2026-11-26. Each step ends with its tests, its seeded bugs and
these documents brought up to date.

| Step | What | Covers | State |
|-----:|------|--------|-------|
| 1 | Sessions that outlive connections, and a list of who may log in | D-02, W-02, W-05 | done: S-23 to S-26, F-19, F-20, F-21 |
| 2 | Cancel on disconnect, and at restart | D-01, D-14, W-01 | done: S-27 to S-30, F-23 |
| 3a | Heartbeats, and dropping a connection that has gone silent | W-03 | done: S-31, S-32, F-25, F-26 |
| 3b | Report sequence numbers, report recovery, idempotent orders | W-04 | done: S-33, S-34, S-35, F-27, F-28 |
| 4a | Measure what a commit boundary would cost: time to durable, and the disk on its own | W-80 | done: F-34. Sandbox figures in `benchmarks.md`. Real hardware still to do. |
| 4b | A commit boundary: nothing is told to anyone before it is durable. What the venue does when its journal fails. | D-12, D-13, W-70, W-71 | done: S-36, S-37, F-35. A switch, off by default: see D-12. |
| 4c | Held reports that survive a restart | W-98 | done: S-41 |
| 5a | What a snapshot is, on the wire and in memory: the recovery messages in both codecs, and a copy of the books made from the feed | D-05 | done: S-38. Protocol version 4. |
| 5b | The recovery service: snapshots and missed messages over TCP, with limits | W-10, W-110 | done: S-39. `planckd --recovery`. |
| 5c | Subscribers that know when they are stale and recover by themselves, and limits on the UDP retransmit port | W-10, W-11 | done: S-40. Step 5 is finished. |
| 6 | A consumer that has died must not leave the venue hanging, or take the other shards with it | W-21, W-104 | done: S-42. The venue says what is stuck and stops. Carrying on without the consumer is D-21. |
| any time | Measure on real hardware | W-50 | |

That plan is finished. Replication, which it left for later, has a plan
of its own below.

"Covers" names each item as it was called when the plan was made. The ones
that are done no longer appear under "Open" here or in `weaknesses.md`: the
S and F entries under "State" say what was decided and what changed. Where
a step left part of an item open, that part has an entry of its own: W-05
and W-03 still exist in a narrower form.

## Replication plan

Decided on 2026-11-29. A second machine holds the journal, so that a
venue does not depend on one process, one disk or one host. Two choices
were made at the start. **Promotion is manual:** an operator, or a script,
tells the standby to take over. Electing a primary by consensus is a
bigger build and was left out. **Waiting for the standby is the
operator's choice:** asynchronous unless a flag says that answers wait
until the standby has the command.

| Step | What | Covers | State |
|-----:|------|--------|-------|
| R1 | A warm standby: the primary ships its journal as it writes it, `planck-standby` keeps a byte for byte copy, and a venue started on that copy is the primary as of its last record | D-12 alternative B, W-121 | done: S-43 |
| R2 | The operator's choice: nobody is told what a command did until the standby has it | W-124, D-12 | done: S-44, F-44. What it costs between two machines is not measured: W-135. |
| R3 | A hot standby: it applies commands as they arrive, so taking over takes moments and no replay | W-125 | parked. Built once against `562e246` and never merged. To be rebased after wire v5 and Gate 4H. |
| R4 | Fencing: the venue's history and generation on the wire, so that an old primary that comes back is refused by whoever it speaks to. (First written as a term number in the journal.) | W-126 | decided: S-45, [wire_v5.md](wire_v5.md). Built as steps V1 to V4 there. |

## Open

### D-03 Slow order entry clients
- **Today:** a client with more than 64 KiB of unread reports is disconnected.
- **Alternative:** a larger or per-client buffer. Stalling the gateway for one client is not an option.
- **Leaning:** keep, and make the size part of the client's configuration.

### D-04 Feed gap recovery
- **Today:** go-back-N. Simple and always correct, wasteful under loss.
- **Alternative:** buffer out-of-order datagrams and request only the holes.
- **Leaning:** keep until snapshots exist (D-05), then decide with loss measurements.
- **Touches:** W-12.

### D-06 Self-trade prevention
- **Today:** none. Two orders from the same session match each other like any others.
- **Alternatives:** cancel the resting order, cancel the incoming order, or leave it to clients.
- **Leaning:** undecided. It adds a compare to the matching loop.

### D-07 Order modification
- **Today:** new and cancel only. A client changes an order by cancelling it and sending another, and loses queue position.
- **Alternative:** a reduce-quantity message that keeps position, and perhaps a full replace.
- **Leaning:** add reduce-quantity. Leave replace out.

### D-08 Timestamps
- **Today:** one reading per command from the counter-based clock, shared by every message the command causes. Re-anchored to the wall clock when idle, clamped so it never goes backwards.
- **Alternative:** discipline the rate continuously against the wall clock, or stamp with a hardware clock.
- **Leaning:** keep. Revisit once W-30 is understood.

### D-10 How the venue learns its symbols
- **Today:** `planckd --symbols N` makes symbols 1 to N, all with the same price band, and puts symbol S on shard S mod the shard count.
- **Alternative:** a config file with one line per symbol: id, name, band, shard.
- **Leaning:** the config file, written when `journal/` is done, since the journal will want to record the same table.
- **Touches:** W-60.

### D-11 What an unpinned venue does when idle
- **Today:** without `--cpus`, every thread sleeps 50 microseconds when it has nothing to do. A request crosses three such threads, so a round trip costs a few hundred microseconds. With `--cpus` the threads spin.
- **Alternative:** yield, which is faster but keeps every thread at 100 percent of a core.
- **Leaning:** keep. An unpinned venue is for development, and `--idle yield` or `--idle spin` is one flag away.

### D-12 Whether a venue is durable by default
- **Today:** a switch. `planckd --durable` tells nobody what a command did until it is on disk (S-36). Without it the shard answers at once and the recorder writes behind it, forcing the disk every 10 ms.
- **Alternative:** make `--durable` the default, with a flag to turn it off.
- **Alternative B, built:** replicate each command to a second machine before answering, and keep the disk asynchronous. This is what most fast venues do. `planckd --replicate ADDR --wait-for-standby received` is exactly that, and adding `--durable` waits for both (S-44). It is a switch too, and off by default for the same reason: its cost on a real link is not known (W-135).
- **Leaning:** decide from numbers. If a sync on the production disk costs tens of microseconds, make it the default: nobody should have to ask for a venue that keeps its word. If it costs milliseconds, leave it a switch.
- **Measured so far:** only in the sandbox, on a virtual disk. A sync takes about 0.1 ms whether it covers one record or 64, and a record is safe 0.17 ms after it is taken at the median with the recorder syncing as fast as the disk allows. Measured end to end there, an order goes from 0.21 ms to 0.49 ms at the median with `--durable` and from 0.41 ms to 2.9 ms at p99. See `benchmarks.md`. These figures decide nothing until they are repeated on the real disk (W-80).
- **Touches:** W-70, W-80, W-103, W-104.

### D-15 How much of planck the C library covers
- **Today:** the matching engine only. One shard on the caller's thread: submit, cancel, read reports and market events, query the book.
- **Alternative A:** add the journal, so a C or Python program can record a run and replay it.
- **Alternative B:** a whole venue behind the C interface, threads and sockets included, with start and stop calls.
- **Alternative C:** a client library instead: the wire protocol's encode and decode, so other languages can talk to `planckd`.
- **Leaning:** keep the engine as it is, add C when a client in another language is wanted. B has little point, since `planckd` is already a program anyone can run.
- **Touches:** W-90.

### D-16 How the C library hands back what happened
- **Today:** the caller pulls. After each call it reads reports and market events from two queues until they are empty. No callbacks.
- **Alternative:** the caller registers two functions and the engine calls them during the match.
- **For pulling:** nothing calls back into foreign code from the middle of matching, which every binding generator can handle and which cannot re-enter the engine. **For callbacks:** no queues, so W-91's memory goes away.
- **Leaning:** keep pulling as the default. Offer callbacks as a second mode if the memory matters to someone.
- **Touches:** W-91.

### D-17 A C++ wrapper on top of the C library
- **Today:** none. `capi/` is the lower two thirds of the hourglass pattern: a C++ implementation behind a narrow C interface. C++ programs that want the engine link planck's own libraries directly.
- **Alternative:** add the top of the hourglass: one header, `capi/include/planck.hpp`, that wraps `planck.h` in a move-only `Engine` class with real enum types and ranges over reports and market events. Header only, no exceptions, nothing compiled into the library.
- **For it:** a C++ program built with a different compiler or standard library could use the engine safely, which planck's own headers do not allow. **Against it:** nobody needs that yet, and it is a second interface to keep in step with the first.
- **Leaning:** leave it out until something outside this repository wants to use the engine from C++.
- **Touches:** W-90.

### D-18 Letting a client keep its orders working while it is away
- **Today:** no. Every client's resting orders are cancelled when its connection ends (S-27).
- **Alternative:** a client says at login that its orders should stay. That is only safe if a returning client can be told everything that happened to them meanwhile. Within one run of the venue it now can (S-33). Across a restart it cannot (W-98), and a restart cancels everything anyway (S-28).
- **Leaning:** offer it after step 4 of the plan, when held reports survive a restart, and never as the default.
- **Touches:** W-98, W-99.

### D-19 A limit on how many orders one session may have resting
- **Today:** none. One session may fill the whole store, and closing it then cancels all of that in one command, during which the shard serves nobody else.
- **Alternative A:** a limit per session, checked when an order comes to rest. A venue wants this as a risk control anyway.
- **Alternative B:** spread a large close over several passes of the shard, a bounded number of cancels at a time, with other commands in between.
- **Leaning:** A first. It bounds the stall and is useful in its own right. B only if the limit has to be large.
- **Touches:** W-25.

### D-20 Whether to keep the UDP retransmit port
- **Today:** kept, for gaps of up to 512 messages, and rationed by address and in all (S-40). It still sends to a return address that nothing proves.
- **Alternative A:** answer only an address that has echoed a cookie the venue sent there first. That proves the address, at the cost of a round trip before the first retransmit and a little state.
- **Alternative B:** drop it. Every gap goes to the recovery service over TCP. Nothing is left to forge, and a lost datagram costs a connection where it now costs one round trip.
- **Leaning:** B, once it has been measured how often a receiver on a real network has small gaps and what a TCP round trip costs it. Until then the ration.
- **Touches:** W-116, W-13.

### D-21 Whether a shard may carry on when nobody is taking its market data
- **Today:** no. A shard never drops a message. If the publisher stops taking its market data the shard waits, and at `--stall-limit` the venue stops (S-42).
- **Alternative A:** let the shard drop market events once the ring has been full for some time, count them, and when the publisher is back write a snapshot of its books into the stream, which subscribers already know how to take (S-40). Matching goes on. Subscribers are stale for the gap and say so.
- **Alternative B:** a second venue takes over (replication, D-12 alternative B). The stuck one is fenced off and stopped, as now.
- **Leaning:** B, when there is replication. A alone means a venue that trades while nobody can see its book, which is rarely what an operator wants, and it needs the shard to stop matching for as long as the snapshot takes to write. The reports and journal rings can never be treated this way: a client must be told and the record must be kept.
- **Touches:** W-121.

### D-22 What a venue that waits for its standby does when the standby is gone
- **Today:** it answers nobody, warns at half of `--stall-limit` and stops at the limit, unless it was started with `--standby-patience MS`, in which case it goes on alone after that long (S-44).
- **Alternative:** a patience by default, of a second or so, with a flag for the strict behaviour.
- **Leaning:** keep. Someone who asks for answers to wait for the standby has said that losing what clients were told is worse than not answering. Going on alone quietly brings that loss back at exactly the moment it is most likely, when one machine has already failed. The price is that a pair of machines is down whenever either is, which is W-131.
- **Touches:** W-131, W-133, D-12.

### D-23 Whether a venue may open its ports without a grant from an ownership record
- **Today:** yes. A managed venue commits the next generation by itself and starts. Nothing outside it is asked.
- **Why it matters:** the generation orders the starts of one directory only. A copy restored elsewhere, or an old primary started again after a promotion, counts on from the same number and can come out ahead ([wire_v5.md](wire_v5.md), "What this does not do"). faraday showed it with two venues resumed from one copied journal.
- **Alternative:** `planckd` takes a grant at start, the term an ownership record gave this start, and a history created under a record refuses to start without one. faraday keeps such a record today, as files. ferrumlog could keep it later.
- **What a grant would not do:** it is admission, and admission is checked once, at start. It stops the twin (faraday `021060e`) and the wrong lineage. It does not stop an old owner that was admitted properly, still runs, and has a command queued when the ownership moves: faraday's handoff drill (`d273787`, `transfer_first`) got one void order out of exactly that writer. Stopping it is revocation, a second question with its own answer: the running venue has to learn that its grant ended, or everything downstream has to refuse it by the record. The two are decided apart. Saying yes to a grant at start settles nothing about revocation.
- **Decided for now (2026-12-29):** not yet, for admission. Steps V2 and V3 are built without a grant, and `planckd` gets no option for one in either. Wire v5 first puts history, generation and epoch on the wire, which is what a consumer needs to check a start against a record. Whether the venue should also check itself is easier to judge once faraday's Gate 4G.2 has run against that. Revocation today is the consumers' part: rule 8 in [wire_v5.md](wire_v5.md).
- **Reopen when:** faraday's fourth drill, the wrong lineage with the ownership record deciding, has run against V2. If the consumers' checks stop the twin and the wrong lineage there, admission at the venue is a second line of defence and can wait for ferrumlog to keep the record. If they do not, it comes before V4.
- **Touches:** S-45, W-126.

## Settled

| Id | Decision | Why |
|----|----------|-----|
| S-01 | A standalone repository, separate from hotpath and fixcross. | A fresh start aimed only at speed. |
| S-02 | C++23, no exceptions, no RTTI, warnings as errors. NASA Power of Ten rules throughout. | Predictable code on the hot path. |
| S-03 | A flat C interface only at the edge, in `capi/`. C++ everywhere inside. | The "beautiful native libraries" pattern. |
| S-04 | One thread per shard owns its books outright. Threads talk only through single-producer single-consumer rings. | No locks and no shared mutable state on the matching path. |
| S-05 | A full output ring stalls the shard. It never drops a message. | A venue that loses a fill is wrong. One that is briefly slow is only slow. |
| S-06 | Prices are integer ticks in a fixed band per symbol. An order priced outside the band is rejected. | The band makes the price ladder a flat array. Confirmed. |
| S-07 | Cancel is by venue order id only. The id carries the shard, so no lookup is needed to route it. | One fewer table on the hot path. |
| S-08 | Order entry over TCP with fixed-layout little-endian binary messages. Market data over UDP multicast with per-stream sequence numbers. | TCP for reliability where each message matters to one party. UDP for fan-out. |
| S-09 | Wire structs are checked once, at the gateway. Nothing past that point re-validates them. | One trust boundary. |
| S-10 | Classic `#ifndef` include guards. CMake with Ninja. GoogleTest. | House style. |
| S-11 | `apps/` before `journal/`, `perf/`, `capi/` and `bench/`. | A venue that can be started and poked at makes everything after it easier to check. |
| S-12 | The journal records commands, not their effects, and the shard writes it, not the gateway. | Matching is deterministic, so the inputs are enough to rebuild everything, and only the shard knows the order it handled them in and the time it gave each. |
| S-13 | A torn record at the end of a journal is dropped at restart. Damage anywhere else stops the venue from starting. | The first is the normal mark of a crash. The second means history is missing, and a person should decide. |
| S-14 | `bench/` before `capi/`. | Numbers first, so that nothing is frozen behind an interface before its cost is known. |
| S-15 | The benchmarks use their own small harness on top of `perf::Histogram`, not Google Benchmark. | Google Benchmark reports an average time per operation. What matters here is the slow tail of single operations, which needs every sample kept. It is also one dependency fewer. |
| S-16 | A fixed-rate load is measured against the time each order was due, as well as the time it was sent. | Otherwise a load generator slows down whenever the venue does and never sees the queue a real client would sit in (coordinated omission). |
| S-17 | `libplanck.so` compiles the engine's sources a second time, as position independent code. The static libraries the venue links are not touched. | Position independence is needed for a shared library and is not free. The venue's hot path should not pay for a library it does not use. |
| S-18 | `libplanck.so` exports the functions in `planck.h` and nothing else, and needs only the C library at run time. | Internals stay free to change. A C program does not have to load the C++ runtime. Both are checked by a test. |
| S-19 | A caller's mistake (a null pointer, a side that is neither buy nor sell) comes back as a status and changes nothing. The market's refusal (unknown symbol, price outside the band, book full) comes back as a report. | The first is a bug in the calling program. The second is an ordinary event that a trading program has to handle anyway, the same way it would from the venue. |
| S-20 | One build directory for each pairing of compiler and build kind, `build/<compiler>-<kind>`, defined once in `CMakePresets.json`. `build.sh` is a front end to the presets and holds no settings of its own. | Switching compiler or build kind never forces a rebuild, and the script, an editor and a bare `cmake --preset` all land in the same place. |
| S-21 | Five build kinds: release, debug, checked, asan and tsan. "checked" is optimised with contracts on, and is the one tests are meant to run in. | A debug build is too slow for the randomized tests to do much, and a release build assumes its contracts instead of checking them. |
| S-22 | Tools are Python with no packages beyond the standard library, and scripts are bash. | Nothing to install, and they run on any machine that can build planck. |
| S-23 | Who may log in is a file of client ids and tokens, read at startup (`planckd --clients`). Without the file anyone may log in as any client id, which is for tests and a closed lab only. The token travels in the clear, so the link itself must be private: a private network, or a tunnel such as WireGuard. No TLS in the gateway. (Was D-02.) | A table is small and has no moving parts. Encrypting in the gateway would put a cipher on the order path. A tunnel keeps strangers out below the venue, where it costs the matching path nothing. |
| S-24 | A session is not a connection. A session is a client's standing with the venue: its id is the client id, from 1 to 65,535, the same on every connection and across restarts, and it owns the orders. A connection is one TCP link. At most one connection speaks for a session at a time. | Orders must belong to something that survives a dropped line and a restart, or nobody can ever be given their orders or their reports back. Using the client id itself, and not a number looked up from it, means the journal says who owns what with no table to keep in step. It also removes the limit of 65,535 connections in a run. |
| S-25 | A refused login is told why and then disconnected. A client that is not listed and a client with the wrong token get the same answer. | One try per connection, and a stranger cannot learn which client ids exist. |
| S-26 | Journal format 2. A journal written before S-24 is refused at startup. | Its session numbers named connections, not clients, so it cannot say who owns the orders it would rebuild. |
| S-27 | Cancel on disconnect. When a connection that had logged in ends, for any reason, the gateway tells every shard, and each shard cancels what that session has resting. The cancels go to the owner with reason Disconnected and onto the feed as deletes. It is a command like any other: ordered with the session's own commands, journaled, and never dropped. A session cannot log in again until every shard has been sent it. (Was D-01.) | A client that has lost its line cannot manage its orders, and a venue should not trade for someone who is not there. Making it a journaled command keeps replay exact, and ordering it after the session's last order means nothing that session sent can slip past it. |
| S-28 | A venue that starts cancels every resting order. The gateway opens by telling each shard that all sessions are closed, as one journaled command, before it accepts a connection. (Was D-14.) | A restart is a disconnect of everyone. The journal still rebuilds the books first, so the feed shows each order leaving and subscribers stay in step. |
| S-29 | The list of each session's resting orders is kept by the shard, beside the order store, and only in a shard asked to cancel on disconnect (`ShardConfig::cancel_on_disconnect`). `planckd` always asks. The book knows nothing of it. | The order stays at half a cache line and the book stays free of sessions. A shard that is not a venue, in a benchmark or behind the C interface, pays nothing. |
| S-30 | Journal format 3: two more kinds of record, for one session closing and for all of them. Formats 1 and 2 are refused. | A format 2 reader would stop at the new records, and a format 2 journal was written by shards that kept orders, so it would rebuild books that this venue would never have had. |
| S-31 | Silence ends a connection. The venue drops a connection it has heard nothing on for its idle timeout (five seconds by default), and one that has not logged in by then. It tells each client the timeout at login. It sends a heartbeat to any client it has sent nothing else for its heartbeat interval (one second by default). A venue that drops silent clients may not be silent itself. The gateway judges silence by its own clock and only while it is itself running. (Was W-03.) | Without it a line that dies quietly is never noticed, and cancel on disconnect does nothing in exactly the case it is for. Telling the client the timeout means no client has to guess. Giving everyone a fresh start after the gateway was held up means a pause of the venue's own cannot cancel every order in the book. |
| S-32 | Nobody answers a heartbeat. Order entry protocol version 2. | Two ends that both answered would never stop, and one that answers gives a stranger a way to make the venue send. A heartbeat's arrival is the whole of its meaning. Version 1 clients expected an echo, so they are refused. |
| S-33 | Every report to a session is numbered, from 1, across its connections. The numbers are not on the wire: `LoginAccepted` says what the next one is and the client counts. The gateway holds each session's latest reports in memory (`--retain-reports`, 1024) and a client that says at login which number it expects next is sent the rest first. Order entry protocol version 3. | It is the least that lets a client on a bad line know what happened to its orders. Counting costs no bytes and no change to any report, and TCP makes it exact. Holding a fixed number per session keeps memory bounded and off the heap. A client that asks for more than is held is told by where the numbers resume, not refused, because it still needs what there is. |
| S-34 | An order is carried out at most once. A session's client order ids must go up, the gateway remembers the highest, and a `NewOrder` that is not above it is ignored without an answer. An id is used as soon as the gateway reads it. After a restart the highest ids come from the journals. | A client that cannot tell whether an order arrived can send it again and be right either way. The gateway judges, not a shard, because only it sees one session's orders in the order they were sent. No answer to a repeat, because the answer is the original's report, which the client can ask for. One number per session is all it costs. |
| S-35 | Report numbers belong to one run of the venue, named by an epoch that every `LoginAccepted` carries. A restart starts them again at 1 and holds nothing from before. | The numbers are given out by the gateway as reports arrive from the shards, and that interleaving is in no journal. Each shard's journal can rebuild its own reports but not the order a session saw them in, so numbers rebuilt after a restart would not be the ones clients counted. Saying so with an epoch is honest. Recording the gateway's stream is step 4. |
| S-36 | The commit boundary is `planckd --durable`: nobody is told what a command did until that command is on disk. Reports and market events carry the sequence of the command that caused them, each shard has a mark that the recorder moves after every sync, and the gateway and the publisher take nothing from a shard past its mark. The shard itself never waits. Off by default. (Was D-12, in part.) | Without it a power cut leaves clients and subscribers believing in trades that the venue, rebuilt from its journal, never made. Holding at the consumers and not in the shard keeps matching off the disk's clock and needs no second queue: the rings already hold everything in order. Rejects the gateway makes itself are not held, since no shard did anything. A switch and not the default until the cost is known on a real disk. |
| S-37 | A venue whose journal fails stops: `planckd` prints why, shuts down and exits 1. `--on-journal-failure continue` keeps the old behaviour, and is refused with `--durable`. (Was D-13.) | A venue that cannot record what it does should not be doing it. Stopping, not rejecting orders, because it needs nothing new on the wire and leaves no half-alive venue: a restart rebuilds from what the journal holds and cancels what was resting. With `--durable` that loses nothing anyone was told. `continue` with `--durable` would be a venue that matches and answers nobody. |
| S-38 | A snapshot of a stream's books is made from the stream, not asked of a shard. `recovery::BookImage` applies the feed and can write, at any message, every resting order as an `MdAddOrder`, oldest first, between a `SnapshotBegin` and a `SnapshotEnd` that name the last message it includes. A subscriber applies those and then the feed from the next message. Recovery is over TCP, on a connection of its own, with a `ReplayRequest` for missed messages as well. Order entry protocol version 4. (Was D-05.) | A shard is never interrupted to describe its books, and a snapshot made from the stream cannot disagree with it. One list in arrival order is enough because time priority at a price is arrival order, a fill never moves an order, and an order only ever leaves. No new message is needed for an order in a snapshot, so a subscriber's book code has one path. TCP because a snapshot is large, and because a reply over UDP goes to whatever address the request claimed to come from. |
| S-39 | Feed recovery is served by a thread of its own inside the venue, `recovery::Service`, which the publisher feeds a numbered copy of every stream and never waits for. If the service falls behind it loses the stream and says `NotReady` from then on. Nothing a subscriber sends is trusted, and everything it can cause is bounded: connections in all and per address, requests per second, messages per replay, snapshots made per second, time to take an answer, idle time, and kernel send buffer. A snapshot is made at most every 100 ms and shared by whoever asks meanwhile. | The publisher and the shards must not be able to be slowed by a subscriber, however it behaves, so the only thing that can suffer is recovery itself. Inside the venue because the copy of the feed is then a ring and loses nothing in normal running, where a separate process would have to recover from the feed like any other subscriber. Sharing a snapshot makes its cost independent of how many ask. A lost stream is refused, not guessed at, because a wrong snapshot is the worst thing this could produce. |
| S-40 | A receiver with a recovery service never skips a gap. It has a stale state: it starts in it, re-enters it on any gap over 512 messages or any the retransmit port does not fill, delivers nothing from the live stream while in it, and leaves it only when the service has brought it within reach of the live stream. A snapshot reaches the subscriber through its ordinary handler. The UDP retransmit port is kept, for gaps of up to 512 messages, and rationed: 8,192 messages a second to one address and 65,536 in all. | Wrong books that look right are the failure this whole step exists to prevent, so the receiver must rather deliver nothing than deliver a stream with a hole in it. UDP retransmit is kept because a lost datagram or two is the common case and one round trip mends it, where a TCP connection costs several. It is rationed because nothing proves a UDP return address, and a ration for the whole port is the only limit that somebody inventing addresses cannot get round. One handler for snapshot and feed keeps a subscriber's book code to a single path. |
| S-41 | What a client was told survives a restart by being made again, not by being stored. A replaying shard hands its reports to a keeper, the gateway merges the shards' keepers by time and holds the latest `--retain-reports` for each client, numbered from 1 under the new epoch, ahead of the cancels the restart causes. A client reconciles by order id and match id. | The journal already determines every report, so a second store could only agree with it or be wrong. The original numbers cannot be had without recording how the gateway interleaved the shards, on the hot path, for the sake of a restart. Every report carries an id that says what it is about, so new numbers cost a client a comparison and nothing else. And the first thing a client needs after a crash is the venue's account of its orders, which this is. |
| S-42 | A venue in which something has stopped moving says what and stops. A shard reports since when it has handed nothing over and which ring it is waiting on. The recorder reports a sync the disk has not answered. `planckd` warns at half of `--stall-limit` (10 seconds unless told otherwise), and at the limit names the shard, the ring and its consumer, tells any shard stuck inside a command to give up, and exits with status 1, by force after five more seconds if a thread cannot be stopped. A wait is counted from the last progress, so slow is not stuck. | Before this a dead consumer meant a venue that answered Busy for ever, or with `--durable` answered nothing, and said nothing, until 2^34 spins later it aborted. An operator needs the name of what failed more than anything else. Stopping is the same choice as for a journal that fails (S-37): a venue that cannot tell its clients, publish, or record what it does should not go on doing it, and a restart rebuilds it from the journal. Carrying on without the consumer would mean dropping messages, which is D-21. |
| S-43 | A standby is a copy of the journal, made by shipping the journal files. The primary's `replication::Sender` reads the files its recorder writes, never past what the recorder says is whole, and sends the records to one standby over TCP. `planck-standby` checks every record, writes the same bytes at the same place, syncs, and acknowledges. The standby connects to the primary and says how many records it holds and the checksum of the last. If the primary does not hold that same record, or holds fewer, it refuses, and the standby stops and changes nothing. Promotion is to stop the standby and start `planckd` on its directory. | A venue is a deterministic function of its journal, which the replay tests have proved since step 2, so a copy of the journal is a copy of the venue and nothing else needs replicating. Reading the files costs the shards and the recorder nothing but one number, and makes the file the buffer: a standby that is slow or away is simply behind, with no ring to overflow. Identical files can be checked with `cmp`. Refusing a journal that has parted from the primary's, in either direction, is the one rule that keeps a copy from being silently wrong: after a crash the standby may be the better copy, and only a person can say which to keep. |
| S-44 | Answers may wait for the standby: `planckd --wait-for-standby received\|disk`. Each shard has a second mark, moved by the replication sender as the standby acknowledges, and a commit rule that says who must have a command before anyone is told of it: this venue's disk (`--durable`), the standby, or both. The gateway and the publisher hold back to the lower of the marks the rule needs. `received` is the standby's file and `disk` is its disk. With no standby keeping up nobody is told anything, and at `--stall-limit` the venue stops. `--standby-patience MS` chooses the other way: after that long the venue goes on alone, says so, and waits again once the standby has shown that it keeps up. Off by default. (Was W-124.) | The commit boundary of S-36 already held everything back in order, so this is one more mark and no new queue, and the shard still never waits. Two values because they cost and protect differently: `received` survives the loss of the primary, which is what a standby is for, at the price of a round trip, and `disk` survives both machines losing power together, at the price of the standby's sync as well. Stopping by default when the standby is gone is the meaning of the flag: a venue that quietly went on alone would be asynchronous replication with a slower good day. Going on alone is there because for many venues an hour without a standby is better than an hour without a venue, but it has to be asked for. The patience is measured on everything written at one moment, not on any progress at all, so a standby that answers and never catches up does not hold the venue for ever. A standby is waited for again only after it has caught up within the patience, or the venue would stall once more for every time it rejoined. |
| S-45 | Wire version 5 puts the venue's identity on the wire. One 24-byte `VenueId`, the history and the generation, goes in every feed datagram, in the login request and its answer, at the head of every snapshot and replay, and in the replication hello. A start commits the next generation before any port opens, a promotion is a start, and whoever accepts what a venue says refuses another history or a lower generation. The feed header also gets a protocol version. Journal format 3 stays. Revised the same day, after faraday forked a venue from a copied journal: the epoch travels beside the `VenueId`, so a twin on the same generation can be told apart and is refused, and where there is an ownership record it outranks the order of generations (D-23). The whole of it is in [wire_v5.md](wire_v5.md). Decided, and built in steps V1 to V4 there. (Was step R4, W-126.) | Managed identity gave each venue a history and a generation, but only inside its own directory, where it fences nothing between hosts. A stale venue has to be refused where its output is accepted, by the standby, the client and the subscriber, because a venue cut off from everything cannot find out for itself. |
| S-46 | A venue's state is not kept in this repository. `state/` is ignored, and `state/paper-crypto/`, which was tracked by accident, is gone from the tree. What that run proved stays as `artifacts/state-audit/paper-crypto.txt`, and the files themselves are in history up to `29240d5`. | A tracked identity and journal make every clone a copy of one history on the same generation, which is the twin of D-23 made by `git clone`. Running the commands in `checkpoints.md` from a checkout also changed tracked files, and `venue.identity.lock` is a lock, not a record. |
| S-47 | A feed subscriber follows one venue and one start of it, by `wire::Following`. `feed::Receiver` reads the identity of every datagram and of the head of every snapshot and replay before anything else in them. What another history, an earlier generation, a twin or an unmanaged venue sends is dropped whole and counted, and cannot open a gap. A later generation is the venue started again: the receiver forgets its place, and with a recovery service goes stale and begins with a snapshot. A receiver refuses an unmanaged venue unless `ReceiverConfig::follows.allow_unmanaged` is set, and `planck-mdtap` unless given `--allow-unmanaged`. The tap takes `--history`, `--generation` and `--epoch`, and prints them back as it leaves. | Rules 2 to 5 and 7 of `wire_v5.md` for the one consumer planck has on the feed. The identity is judged before the sequence number because a stale venue's numbers are from another stream: believing them would send a healthy subscriber to the recovery service for messages that do not exist. Refusing unmanaged venues by default makes the safe thing the thing that happens when nobody thinks about it. The cost is one option on every tap of a venue run without `--identity`, which is every example in the quick start. With no recovery service the receiver cannot hand over new books after a restart, so it says its books are wrong and carries on (W-140). |
| S-48 | An order entry client names the venue it expects and judges the venue that answers. `planck-client` puts its history and the highest generation it has seen in `LoginRequest.known`, with `--epoch` beside it, so a venue that is neither refuses it at the door. It then judges `LoginAccepted.venue` and `.epoch` by `wire::Following` before it believes anything else in the answer. A venue it will not have gets a `Logout` and no order, and the client exits with status 1. It refuses a venue with no identity unless given `--allow-unmanaged`, and prints `--history` and `--generation` in its `left at` line. | Rules 1 to 5 and 7 of `wire_v5.md` for the consumer that sends orders. The venue's own check is not enough: it is made by the venue, and the venue a client must not trade with may be running code that does not make it. So both ends check, and the client's check is the one the client can rely on. `--epoch` does both jobs, the run of the report numbers and the start of a generation, because they are the same number, and a client that leaves prints it once. The client learns the venue's generation at login and nowhere else, so one already connected to a venue that is then replaced goes on trading with it (W-142). |
| S-49 | A standby's copy of a journal has the primary's identity file, not one of its own. `journal::IdentityStore` has a mode for a standby, which owns the directory and reads the identity without changing it, and `keep()`, which writes the history, the generation and the epoch of the primary followed, durably, before it returns. The first identity is kept only in an empty directory. After that only a later generation of the same history replaces it. So the replication link carries the epoch beside the `VenueId`: `Hello` is 48 bytes, and there is a `Twin` verdict, where `wire_v5.md` first said 40 bytes and two verdicts. | A promotion is a resume on the standby's directory, so the generation there has to be the primary's, or the promoted venue would not outrank the one it replaces. The epoch costs 8 bytes in one message for each connection. With it the file is the primary's byte for byte, like the journal files beside it, and both ends of the link can tell a twin, which `Following` already does for every other consumer. Without it the standby would have to make up an epoch that no venue ever ran under. The first identity needs an empty directory for the reason `create` does: journal files with no identity belong to no history, and nothing shows that they are this one's. `keep()` refuses and does not judge. The judgement is `Following`'s and is made first. The store is the second line, so that no caller can move a copy to another history or back to an earlier generation by mistake. |
