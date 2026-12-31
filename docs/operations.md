# Operations

Running `planckd` and the tools around it. This is honest about how little
operational machinery exists yet: no config file for symbols, no log file,
no monitoring endpoint (W-60, W-64).

## planckd

```
planckd [options]
```

| Flag | Default | Meaning |
|------|---------|---------|
| `--listen ADDRESS:PORT` | `0.0.0.0:9000` | Order entry, TCP |
| `--feed ADDRESS:PORT` | `239.255.42.1:30001` | Market data, UDP. Shard N sends to PORT + N. A multicast group or a plain address. |
| `--retransmit ADDRESS:PORT` | `0.0.0.0:30000` | Where feed retransmit requests arrive |
| `--recovery ADDRESS:PORT` | none | Where subscribers that have lost their place ask for a snapshot or a replay, over TCP. Without it there is no recovery service. About 100 bytes of memory for each order of `--orders`, per shard. |
| `--book-export FILE` | none | After a clean shutdown, write every order still resting to FILE as CSV: instrument, order id, side, price in ticks, quantity left. FILE must not exist. Not written if the venue stopped because its journal failed. |
| `--shards N` | 1 | Matching threads, 1 to 16 |
| `--symbols N` | 8 | Symbols traded, ids 1 to N. Symbol S trades on shard S mod the shard count. |
| `--band-low TICKS` | 0 | Lowest price accepted, every symbol |
| `--band-ticks N` | 65536 | Prices per symbol. A power of two, 64 to 262144. |
| `--orders N` | 1048576 | Resting orders per shard |
| `--clients FILE` | off | Who may log in. Without it anyone may, as any client id. See "Clients" below. |
| `--heartbeat MS` | 1000 | Send a heartbeat to a client that has been sent nothing for this long. 0 never does. |
| `--idle-timeout MS` | 5000 | End a connection nothing has been heard on for this long, and cancel its orders. Longer than `--heartbeat`. 0 never does, and is the only value allowed with `--heartbeat 0`. |
| `--retain-reports N` | 1024 | Hold each client's latest N reports in memory, so that one that lost its connection can ask for those it missed. A power of two. 0 holds none. |
| `--retain-sessions N` | 256 | How many clients can have reports held: the first N to be sent one. 48 bytes for each held report, so 12 MB with the defaults. |
| `--journal DIRECTORY` | off | Record every command, and rebuild from it at startup |
| `--journal-sync MS` | 10, or 0 with `--durable` | Longest a command may wait to reach the disk. 0 syncs after every write. |
| `--durable` | off | Tell nobody what a command did until it is on disk: no report to a client, nothing on the feed. Needs `--journal`, and makes `--journal-sync` default to 0. Every answer then waits for one sync. |
| `--on-journal-failure stop\|continue` | stop | What a venue does when it can no longer write its journal. `stop` shuts it down. `continue` carries on unrecorded. Not allowed with `--durable`. |
| `--replicate ADDRESS:PORT` | none | Let a standby (`planck-standby`) connect here and be sent the journal as it is written. Needs `--journal`. A venue with `--identity` tells the standby which venue it is, and the standby keeps that. See "A standby". |
| `--wait-for-standby received\|disk` | off | Tell nobody what a command did until the standby has it: `received`, in its file, or `disk`, forced to its disk as well. Needs `--replicate`. With no standby keeping up, nobody is told anything. See "Answers that wait for the standby". |
| `--standby-patience MS` | 0 | With `--wait-for-standby`: after commands have waited this long for the standby, go on without it until it has caught up. 0 never does, and `--stall-limit` then stops the venue. Must be shorter than `--stall-limit`. |
| `--stall-limit MS` | 10000 | Stop the venue if a shard has handed nothing over, or the journal's disk has not answered a sync, or with `--wait-for-standby` commands have waited for the standby, for this long. It warns at half of it. 0 waits for ever. See "When something is stuck". |
| `--cpus LIST` | none | Pin threads, for example `2-5` or `2,4,6,8` |
| `--idle spin\|yield\|sleep` | spin with `--cpus`, else sleep | What an idle thread does |
| `--huge off\|try\|require` | try | 2 MiB pages |
| `--lock-memory` | off | Keep every page in RAM |
| `--stats SECONDS` | 0 | Print counters this often |

Stop it with Ctrl-C or SIGTERM. Each shard finishes the command it was on
before it leaves, waiting up to `--stall-limit` (10 seconds if that is 0)
for the gateway, the publisher and the recorder to take what that command
produced. If one of them never does, the venue says so on stderr and exits
with status 1:

```text
planckd: shard 0 stopped with command 81234 unfinished: its journal records never reached the journal recorder
```

That command may have been reported to its client and is not in the
journal, or the other way round. Treat it as you would a venue that stopped
because something was stuck.

### What it prints

At startup, one line per fact, then `ready`:

```
planckd 2 shards, 8 symbols (ids 1 to 8), prices 0 to 65535
feed stream 0 -> 127.0.0.1:30001
feed stream 1 -> 127.0.0.1:30002
order entry on 0.0.0.0:9000
clients: 12 listed in /etc/planck/clients
clients: one heard nothing from for 5000 ms is disconnected
clients: the last 1024 reports of each are held for it to ask for again, for the first 256 clients (epoch 1795800218734426517)
retransmit requests on 0.0.0.0:30000
feed recovery on 0.0.0.0:30100
replication: a standby may follow on 0.0.0.0:30200
standby: not waited for. A command is answered before the standby has it (--wait-for-standby)
journal in /var/planck, synced within 10 ms
durable: no. A command is answered before it is on disk (--durable)
if the journal fails the venue stops
a shard or a disk stuck for 10000 ms stops the venue
shard 0 replayed 18234 commands
shard 1 replayed 17790 commands
ready
```

Scripts should wait for `ready` before connecting. On the way down it prints
`stopping` and then the counters one last time.

### Clients

`--clients FILE` names a text file with one client per line:

```
# desk A
1 1001
2 0x7d2          # tokens may be hexadecimal
17 123456789
```

The first number is the client id, from 1 to 65,535, listed once. The
second is that client's token, any 64-bit number. Anything after a `#` is a
comment. A file with a mistake in it stops the venue from starting, and the
message names the line. At most 4,096 clients.

- A client logs in with its id and token: `planck-client --client-id 17
  --token N`, with N the number from the file. The token is decimal on the
  command line.
- The client id is the session id. It owns the client's orders, and it is
  how the journal names the client, so do not hand a retired client's id to
  someone new if the journal should stay readable as a record.
- The file is read once. Changing it means a restart (W-09).
- Keep it readable by the venue's user only: `chmod 600`. Tokens are stored
  as written.
- Make tokens random. `od -An -N8 -tu8 /dev/urandom` prints one.

**Without `--clients`** the venue prints `clients: anyone may log in` and
means it. Any client id from 1 to 65,535 is accepted and the token is
ignored. Anyone who can reach the port can log in as a client that is not
connected and trade as that client (W-05). That is right for tests,
benchmarks and the demo, and for nothing else.

**The network.** The token is sent in the clear and is the same every time
(W-08). It stops one client posing as another. It does not stop anyone who
can read or alter the traffic. So order entry must run over a link that
strangers are not on: a private network, or a tunnel. For clients on home
or office internet, put the venue and each client on a WireGuard network
and have `planckd --listen` bind the venue's tunnel address, not `0.0.0.0`.
Nothing in planck sets this up, and it has not been tried here (W-86).

### Disconnects and restarts

A venue never leaves a client's orders working behind its back (S-27).

- When a connection that had logged in ends, however it ends, everything
  that client has resting is cancelled, in every shard. The feed shows each
  order leaving.
- When the venue starts, everything is cancelled before the first client
  can connect (S-28). With a journal the books are rebuilt first and then
  emptied, so the feed shows that too.
- A client that reconnects is the same session and starts with nothing
  resting. It can ask for the reports it missed while it was away: see
  "Reports a client missed" below.

There is no flag for this. A connection ends in one of three ways:

- The client closes it or logs out, or the kernel reports it broken.
- The venue drops it: for bytes that are not the protocol, or for not
  reading its reports.
- Nothing is heard on it for `--idle-timeout`. This is how a line that died
  without closing is noticed. Every client is told the timeout when it logs
  in and is expected to send heartbeats well inside it. `planck-client`
  does so by itself. Watch `idle_timeouts` in the counters.

Choosing `--idle-timeout`: it is how long a dead client's orders can go on
trading, so shorter is safer. But a client on a poor line can go silent for
seconds while TCP resends, and dropping it cancels its orders. Five seconds
suits home and office internet. On a private network one or two seconds is
usual. The gateway judges silence only while it is running itself: if it
was held up for 100 ms or more, every connection gets a fresh start.

One limit to know:

- All of a client's orders are cancelled in one go, and the shard does
  nothing else meanwhile. A client with hundreds of thousands of orders
  resting makes everyone on its shards wait when it leaves (W-25).


### Reports a client missed

Every report to a client has a number, and the venue holds the latest
`--retain-reports` of them for each client, in memory. A client that
connects again says which number it expects next and is sent the rest
before anything new. [protocol.md](protocol.md) has the rules a client
must follow. What an operator needs to know:

- **It is sized at startup.** `--retain-sessions` blocks of
  `--retain-reports` reports, 48 bytes each, are set aside when the venue
  starts. The first clients to be sent a report get a block each and keep
  it. Later ones get none: they trade as usual, but a report they miss is
  gone (W-99). With a clients file, set `--retain-sessions` to at least the
  number of clients in it.
- **Across a restart it is rebuilt, with `--journal`.** The epoch in the
  startup banner names this run. After a restart clients see a new one
  and their numbers start again, but the venue holds again the latest
  reports it had made for each of them, as the journal has them (S-41).
  The banner says how many: `clients: N reports from before this start
  are held again`. Without `--journal` nothing is.
- **A client that never comes back costs nothing more.** Its block is
  overwritten in place.
- **`planck-client`** prints `left at --epoch E --next-report N` when it
  leaves. Given those two options the next time, it asks for what it
  missed and prints each such report with `earlier #N:` in front.
  `--next-report 1` alone asks for everything held.

Orders are protected the same way in the other direction. A client's order
ids must go up, and an order whose id does not is ignored, so a client that
is unsure whether an order arrived can simply send it again (S-34). The
venue learns the highest id each client has used from its journal at
startup, so this holds across a restart too, for a venue with `--journal`.

### Threads and CPUs

A venue with N shards runs N + 2 hot threads, or N + 3 with a journal.
`--cpus` hands out CPUs in this order: shards, gateway, publisher, recorder.
So `--shards 2 --cpus 2-6 --journal DIR` puts the shards on 2 and 3, the
gateway on 4, the publisher on 5 and the recorder on 6.

With `--cpus`, every thread spins and holds its core at 100 percent. That is
intended. Without it, threads sleep 50 microseconds when idle and a round
trip costs a few hundred microseconds (D-11). An unpinned venue is for
development.

### Preparing a host for low latency

`scripts/check_host.sh` checks the list below and says what is missing.
None of this has been exercised in development (W-43, W-49).

| Setting | How | Why |
|---------|-----|-----|
| Isolated cores | Kernel command line: `isolcpus=2-6 nohz_full=2-6 rcu_nocbs=2-6` | Nothing else is scheduled on the venue's cores |
| Performance governor | `cpupower frequency-set -g performance` | No frequency changes mid-order |
| Huge pages | `echo 1024 > /proc/sys/vm/nr_hugepages`, then `--huge require` | Fewer TLB misses on the price ladder and order store |
| Locked memory | `ulimit -l unlimited`, then `--lock-memory` | Nothing is ever paged out |
| No SMT sibling | Leave the sibling of each venue core idle, or turn SMT off | A sibling shares the core's cache and execution units |
| Stable counter | `constant_tsc` and `nonstop_tsc` in `/proc/cpuinfo` | The clock depends on it |
| Not a virtual machine | | See W-30 for what WSL2 does to clocks |

### Counters

`--stats N` prints five lines every N seconds.

```
stats engine  commands accepted rejected trades cancels disconnect_cancels
              resting stalls
stats gateway sessions connections logins messages rejected busy reports
              unsent protocol_errors slow_consumers bad_credentials
              session_closes heartbeats idle_timeouts login_timeouts
              rebuilt recovered recoveries recovery_gaps duplicate_orders
              durable_waits
stats feed    messages datagrams heartbeats send_failures retransmit_requests
              retransmitted refused limited
stats replication following connections refused turned_away records bytes
              behind unsynced timeouts protocol_errors alone went_alone
              rejoined
stats recovery open connections refused snapshots made replays replayed
              rejected protocol_errors timeouts overruns bytes messages
              streams_lost tee_dropped
stats latency reports p50_ns p99_ns p999_ns max_ns
stats journal records bytes syncs discarded failed
stats durable records p50_ns p99_ns p999_ns max_ns sync_p50_ns sync_p99_ns
              sync_max_ns
```

What to watch:

| Counter | If it is not zero, or is climbing |
|---------|-----------------------------------|
| `engine stalls` | A consumer of the shard's output is too slow. The shard waited. A wait that does not end is another matter: see "When something is stuck". |
| `gateway busy` | Orders were rejected because a command ring was full. The shard is the bottleneck. |
| `engine disconnect_cancels` | Orders cancelled because their client's connection ended, or the venue started. Not included in `cancels`. |
| `engine commands` | Counts sessions closing as well as orders and cancels. One per shard for each client that leaves, and one per shard at each start. |
| `gateway unsent` | Reports for clients that had no connection at the time. Each order cancelled by a disconnect adds one. They are held for the client to ask for, if it is one of the clients with room. |
| `gateway rebuilt` | Reports from before this start that the venue holds again for their clients, made from the journal. Set once, at startup. Zero on a first start, without `--journal`, or with `--retain-reports 0`. |
| `gateway recovered` | Held reports sent to clients that asked for them at login. `recoveries` counts the logins that were owed any. |
| `gateway recovery_gaps` | Logins that asked for reports the venue no longer held. Each is a client that has lost part of its history. If this climbs, raise `--retain-reports`. |
| `gateway duplicate_orders` | Orders ignored because their client order id was not above the client's last. A few after a network blip is the mechanism working. A steady stream is a client that numbers its orders wrongly, and none of its orders are reaching the book. |
| `gateway durable_waits` | With `--durable`: passes in which reports were ready and could not be sent yet because their commands were not on disk. It climbs steadily under load, which is the option doing its work. Always 0 without it. |
| `gateway idle_timeouts` | Connections ended because nothing was heard on them. Each is a client whose line or program died, or one that does not send heartbeats. A burst of them at once points at the network, or at a timeout set too short. |
| `gateway login_timeouts` | Connections that kept talking but never logged in. |
| `gateway session_closes` | Times a shard was told that a client had gone: the number of shards for each logged-in connection that ended. |
| `gateway bad_credentials` | Logins refused: not listed, or the wrong token. A steady climb is someone guessing. |
| `gateway slow_consumers` | Clients disconnected for not reading their reports (D-03) |
| `gateway protocol_errors` | Clients sent bytes that are not the protocol |
| `feed send_failures` | The kernel refused datagrams. Subscribers will have gaps. |
| `feed refused` | Retransmit requests for data older than the history. Those subscribers are lost (W-10). |
| `feed limited` | Retransmit requests cut short or not answered because an address, or the port as a whole, had been resent all it may have that second (8,192 and 65,536 messages). An occasional one is a subscriber with a large gap, which will go to the recovery service. A steady climb is somebody leaning on the port. |
| `recovery streams_lost` | The recovery service fell too far behind the publisher and has given up on a stream: every request for it is `NotReady` until the venue restarts (W-111). `tee_dropped` is how many messages it missed. The feed itself lost nothing. |
| `recovery refused` | Connections closed on arrival: 64 were open, or 4 from that address. A few is a subscriber reconnecting hard. Many is somebody leaning on the port. |
| `recovery rejected` | Requests answered with a reason and not with data. Mostly `Busy` and `TooOld`: subscribers asking too fast, or for more than the history holds. |
| `recovery timeouts` | Connections dropped for idling 30 seconds, which is normal, or for not reading an answer within 10, which is a subscriber too slow to recover this way. |
| `recovery overruns` | Replays cut short because the feed overwrote what was still owed. The subscriber must ask again, for a snapshot. |
| `recovery snapshots`, `made` | Snapshot requests, and how many times the books were really walked. The difference is requests that shared one. |
| `replication following` | 1 while a standby is attached and being sent records. 0 means there is one copy of the journal. |
| `replication alone` | With `--wait-for-standby` and `--standby-patience`: 1 while the venue has given up waiting for its standby and is telling people things the standby may not hold (W-133). `went_alone` and `rejoined` count the times it gave up and the times it began to wait again. Anything but 0, 0, 0 wants looking at. |
| `replication behind` | Records written here that the standby has not yet said it has. Without `--wait-for-standby`, or while `alone=1`, this is what a primary that died now would lose. With it, these are commands nobody has been told about yet. A few, briefly, is the link at work. A number that grows is a standby that cannot keep up. `unsynced` is the same for what the standby has on its own disk. |
| `replication turned_away` | Standbys told they cannot follow: their journal is not this one. Each needs a person to look at it. See "A standby". |
| `replication refused` | Connections closed because a standby was already attached (W-127). |
| `journal failed` | **The journal has stopped. See below.** |
| `journal discarded` | A torn tail was cut off at startup. Normal after a crash. |
| `durable p50_ns` and the rest | How long records waited to be safe on disk: from the recorder taking a record to the end of the sync that covered it. `records` is how many have been synced. At the default `--journal-sync 10` expect about half the interval at the median and all of it at the top. This is the window a power cut can lose (W-70). |
| `durable sync_p50_ns` and the rest | How long one sync took. This is the disk. If `sync_max_ns` is far above `sync_p99_ns` the disk stalls now and then, and with `--journal-sync 0` every command waiting at that moment stalls with it. |

`stats latency` is request-off-the-socket to report-ready-to-send, inside
the process. It leaves out the kernel on both sides (W-66). Use
`planck-loadgen` for what a client sees.

Counters reach the printout up to 1024 loop passes late, so the last digits
of two lines printed together may not agree.

## Another venue on this history

A venue cannot see that it has been replaced, or that a second venue was
started from a copy of its files. A client can, and says so when it logs
in (`protocol.md`, "Which venue"). The venue refuses that client, goes on
running, and warns on stderr:

```
planckd: WARNING: a client has seen generation 5 of this history. This venue is generation 4. If the client is right, this venue has been replaced and must be stopped. Logins refused for it: 1
planckd: WARNING: a client follows generation 4 of this history under another epoch. Another venue may be running from a copy of this one's files. Logins refused for it: 1
```

It warns the first time at once, then no more often than every ten
seconds, and once more as it stops. It does not stop by itself: a client's
word is not proof, and one mistaken client must not be able to take a
venue down. Find out which venue is the rightful one, and stop the other.

A feed subscriber can see it as well, and sooner: the other venue's
datagrams arrive on its group. `planck-mdtap` drops them, stays with the
venue it follows, and warns on stderr in the same way, at once the first
time and then no more often than every ten seconds:

```
planck-mdtap: WARNING: an earlier generation of this history is still sending. This tap follows generation 5. The earlier venue has been replaced and must be stopped. Refused: 12
planck-mdtap: WARNING: a second venue is sending as generation 5 of this history under another epoch. Two venues were started from one copy of the files. This tap stays with epoch 11479843588520263956. Refused: 3
planck-mdtap: WARNING: a venue that is not the history followed is on this stream and is not listened to. Refused: 40
planck-mdtap: WARNING: a venue with no identity is on this stream and is not listened to. Give --allow-unmanaged to listen to one. Refused: 7
```

The first two are the same two the venue warns of, seen from outside. A
tap cannot tell which twin is the rightful one either: it stays with the
one it heard first.

`planck-client` is the client that says so at login. Started with the
`left at` line of an earlier run, it names the history and the generation
it last traded with, and a venue of an earlier generation gets the first
warning above. The client itself sends no order to a venue it was turned
away by, or to one it would not have.

## When something is stuck

A shard hands its reports to the gateway, its market data to the
publisher and its journal records to the recorder, and never drops any of
them. If one of those three stops taking, the shard waits. The recorder in
turn waits on the disk. `planckd` watches both waits (S-42).

At half of `--stall-limit` it warns, on stderr:

```
planckd: WARNING: shard 1 has waited 5012 ms to hand over its market data. the market data publisher is not taking it. At 10000 ms the venue stops.
planckd: WARNING: the journal's disk has not answered a sync for 5003 ms. At 10000 ms the venue stops.
```

At the limit it says what is stuck and stops, with exit status 1:

```
planckd: SHARD 1 IS STUCK. For 10004 ms it has not been able to hand over its market data, because the market data publisher is not taking it. The venue is stopping.
planckd: THE JOURNAL'S DISK IS STUCK. A sync has not been answered for 10001 ms. The venue is stopping.
planckd: if the venue has not stopped in 5 seconds it exits as it stands
```

| It says | Look at |
|---------|---------|
| its reports, the order entry gateway | The gateway's thread: is it running, and on a CPU of its own? With `--durable`, the disk first: reports wait for it. |
| its market data, the market data publisher | The publisher's thread. With `--durable`, the disk first. |
| its journal records, the journal recorder | The disk. The recorder is waiting on it, and the next line will say so. |
| the journal's disk | The device under `--journal`: full, failing, or a network mount that has gone away. |

A wait is counted from the last message that went out, so a consumer that
is slow does not trip this, only one that has stopped. Other shards go on
trading until the venue stops, and clients of the stuck one are answered
`Busy`.

Then restart it. With `--journal` the venue comes back as the journal has
it. A command a shard was in the middle of when it was told to give up
was never recorded and never reported, so it did not happen.

With `--wait-for-standby` there is a third wait: commands the standby
does not have yet. It is watched in the same way and the lines name the
standby. See "Answers that wait for the standby".

`--stall-limit 0` turns this off, and the venue waits for as long as it
takes. That is the old behaviour and suits a test that stops the venue in
a debugger. What the right limit is for a real disk is not known (W-122).

## A standby

A second machine that keeps a copy of the journal, so that a venue can be
started somewhere else if this one is lost (S-43).

On the primary, add `--replicate` to a venue that has `--journal`:

```
planckd --journal /var/planck --replicate 10.0.0.1:30200 ...
```

On the standby:

```
planck-standby --primary 10.0.0.1:30200 --journal /var/planck-standby
```

It prints where it starts from, then every `--stats` seconds how far it
has got, one line a shard:

```
standby of 10.0.0.1:30200, journal in /var/planck-standby, synced within 10 ms
following from shard=0 written=0 synced=0
standby shard=0 written=48211 synced=48211
```

It may be started before the primary, or after, or stopped and started
again. It carries on from what it holds. If the primary goes away it says
`lost the primary. Trying again` and tries four times a second.

**Which venue it follows** (S-50, S-51). A venue started with `--identity`
tells the standby which venue it is and which start of it, before
anything else. The standby prints it, in `planckd`'s own words, each time
it begins to follow:

```
primary history=5b1e... generation=4 epoch=1193046
following from shard=0 written=48211 synced=48211
```

and writes it to `venue.identity` in its own directory before it takes a
record. That file is then the primary's, byte for byte, as the journal
files are. A standby started on a copy that has one says so first, as
`this copy follows history=... generation=... epoch=...`.

A copy follows one history. The same venue started again is the next
generation, and the standby follows it and keeps that instead. It will
not follow another history, an earlier generation than it has followed,
or the generation it follows under another epoch: see "A standby that
will not follow".

A venue started without `--identity` is followed only by a standby given
`--allow-unmanaged`, and only into a copy that has no identity. Nothing
tells such a venue from another, so the only check is the journal's own
contents.

**The link must be private.** It is not authenticated or encrypted, and
the journal is every order of every client (W-128).

### Taking over

When the primary is lost:

1. **Make sure the primary is down.** A venue with an identity stops
   itself when a standby that has followed a later generation connects to
   it, and clients and subscribers that have seen the new venue refuse the
   old one. Until one of them reaches it, it trades beside the venue you
   are about to start (W-126). Power it off, or cut it from the network,
   before anything else.
2. Stop the standby: `kill -TERM`. It syncs, prints `left at` with the
   last record of each shard, and exits 0.
3. Start `planckd` on the standby's directory, with the same `--shards`,
   `--symbols`, `--orders` and price band as the primary. The journal
   refuses any others. If the primary had an identity, so has the copy,
   and the venue is started with `--identity resume`: it is then the next
   generation of the same history, which is what clients, subscribers and
   other standbys go by to tell it from the venue it replaces. `planckd`
   refuses to start on such a copy without `--identity resume`.
4. Point clients and subscribers at the new address.

The new venue replays the journal like any restart: the same books, the
feed from its first message, each client's reports held again, and then
everything that rested cancelled, since nobody is connected yet.

**What is lost** is whatever the primary did after the last record the
standby had: `behind` in the primary's last `stats replication` line.
Without `--wait-for-standby` clients were told those things happened, and
on the new venue they did not. With it they were told nothing of them,
unless the venue was alone at the time (`alone=1`).

### Answers that wait for the standby

By default the primary answers a client without waiting for the standby.
To have it wait (S-44):

```
planckd --journal /var/planck --replicate 10.0.0.1:30200 --wait-for-standby received ...
planck-standby --primary 10.0.0.1:30200 --journal /var/planck-standby --journal-sync 0
```

| Value | Nobody is told until | Survives | Costs each answer |
|-------|----------------------|----------|-------------------|
| `received` | the standby has written the command to its file | the loss of the primary | a round trip on the link |
| `disk` | the standby has forced it to its disk | that, and both machines losing power together | a round trip and the standby's sync. Start the standby with `--journal-sync 0`, or every answer waits for its next sync (W-134). |

`--durable` is separate and may be added to either: then the command is
on this venue's disk as well before anyone hears of it.

The venue says which at startup:

```
standby: nobody is told what a command did until the standby has received it
standby: without it the venue answers nobody (--standby-patience)
```

**With no standby the venue answers nobody.** Orders are matched and
recorded, and the reports wait. That holds from the first order of a
venue started before its standby, and whenever the standby is away or
too slow. At half of `--stall-limit` the venue warns, and at the limit it
stops with exit status 1:

```
planckd: WARNING: commands have waited 5008 ms for the standby, which is not attached. Nobody has been told what they did. At 10000 ms the venue stops.
planckd: THE STANDBY IS HOLDING THE VENUE UP. Commands have waited 10002 ms for it, and it is not attached. The venue is stopping.
```

Bring the standby back before the limit and nothing is lost and nobody is
disconnected: the answers go out as it catches up. `is attached and
behind` in those lines means the link is up and the standby is not
keeping up. Look at its disk.

**To go on without a standby instead,** give the venue a patience:

```
planckd ... --wait-for-standby received --standby-patience 1000
```

After commands have waited that long it stops waiting and says so:

```
planckd: WARNING: GOING ON WITHOUT THE STANDBY, which is not attached. From here people are told things the standby may not have, until it has caught up.
```

From then until the standby is back, the venue is as exposed as one with
no `--wait-for-standby` at all, and only this line and `alone=1` say so
(W-133). When a standby has attached and shown that it keeps up, the
venue waits for it again:

```
planckd: the standby has caught up. Answers wait for it again.
```

Which of the two to run is the choice between a venue that may stop and
a venue that may lose what it said (D-22). What either costs between two
real machines has not been measured (W-135).

### A standby that will not follow

`planck-standby` exits with status 3 and says why. It has changed nothing.

| It says | It means | Do |
|---------|----------|----|
| `REFUSED: Ahead` | This copy holds records the primary does not. The primary crashed, lost the end of its journal, and came back without it. This copy is the better one. | If the primary has not traded since: stop it, copy this directory over its journal, start it again. If it has, you have two histories. Decide which stands. |
| `REFUSED: Diverged` | The same record number holds different things here and there. Two venues ran on one history, or this directory is another venue's. | Find out which. To follow that primary regardless, start the standby on an empty directory and keep this one aside. |
| `REFUSED: UnknownShard` | The primary's shards are not the ones this copy was made from. | It is another venue, or the primary was started with other options. |
| `REFUSED: BadVersion` | The two programs are different builds. | Use the same build for both. |
| `REFUSED: WrongHistory` | This copy and the primary are not one history: they have different identities, or one has an identity and the other none, or the files here were written by a venue that had none. | Check `--primary`. To follow that primary, start the standby on an empty directory and keep this one aside. |
| `REFUSED: Stale` | The primary is an earlier generation than this copy has followed. It is a venue that was replaced, most likely the old primary started again after a promotion. | That primary has been told and stops itself (S-52). Check that it has. Point the standby at the venue that replaced it. |
| `REFUSED: Twin` | The primary is the generation this copy follows, under another epoch. Two venues were started from one copy of the files, and nothing on the link says which is the rightful one. | Find both, and stop the one that should not be running. |
| `REFUSED: Unmanaged` | The primary was started without `--identity`, and the standby was not told to allow that. | Give the venue an identity, or the standby `--allow-unmanaged`. |

The link is at version 2 (S-50). A standby of an older build, which
speaks version 1, is told `BadVersion` by a newer primary. A newer
standby gets no answer from an older primary, which hangs up on a
greeting it cannot read, and goes on trying (W-143).

To make a fresh standby, give it an empty directory. It is sent the whole
journal.

## Journal and restart

With `--journal DIR` the venue keeps one file per shard, `shard-NN.journal`.

**At startup** each shard replays its file into an empty book before the
venue accepts connections. Replay also republishes the whole market data
stream from sequence 1 (W-73). Subscribers that were already listening
ignore what they have seen. Then every order that is resting is cancelled,
which the feed shows and the journal records. Restart time grows with the
journal, since there are no snapshots (W-72).

The journal is what keeps the feed whole across a restart, and the record
of what the venue did. It does not carry resting orders over: nothing does.

**What survives what:**

| Event | Lost |
|-------|------|
| Clean stop | Nothing |
| Process killed or crashed | Nothing. The kernel has the data. |
| Power cut or kernel crash, without `--durable` | Up to `--journal-sync` milliseconds of commands that clients were already told about (W-70) |
| Power cut or kernel crash, with `--durable` | Nothing anyone was told. Commands that were matched and not yet on disk are gone, and nobody had heard of them. |

**The venue will refuse to start** when:

| It reports | Cause | What to do |
|--------------|-------|------------|
| `InvalidArgument` while rebuilding a shard | `--shards`, `--symbols`, `--band-*` or `--orders` differ from the run that wrote it (W-74) | Use the old flags, or move the journal away and start empty |
| `Unsupported` while rebuilding a shard | The journal is in an older format. This venue reads format 3 only (S-26, S-30). | Move the journal away and start empty |
| `Protocol` while rebuilding a shard | A bad record with good ones after it (S-13) | Inspect with `planck-replay`. Decide by hand. There is no repair tool. |

**If the venue has been replaced.** A venue started with `--identity` and
`--replicate` judges every standby that connects by the start its copy
followed (S-52). If that is a later generation of this venue's own
history, a venue has since run on a copy of this one's journal: a standby
was promoted and this is the old primary, come back. `planckd` tells the
standby `Stale`, prints

```
planckd: THIS VENUE HAS BEEN REPLACED. A standby has followed generation 6 of this history and this venue is generation 5. The venue is stopping. ...
```

to stderr, shuts down and exits with status 1, within a tenth of a second
or so. Do not start it again as a venue. Its journal may hold commands
the new venue never saw. To make it a standby of the new venue, give
`planck-standby` an empty directory and keep this one aside: a standby
started on it is refused if the two journals have parted (`Diverged` or
`Ahead`).

A standby that follows this venue's own generation under another epoch is
turned away with `Twin`, and `planckd` prints a `WARNING` and stays up.
Two venues were started from one copy of the files, and it is for you to
find the other and decide which one stops.

Anything that can reach the replication port can make these claims
(W-145). Bind `--replicate` to an address that only the standby's machine
can reach.

**If the journal fails while running** (disk full or failing), `planckd`
prints `THE JOURNAL HAS FAILED` to stderr, shuts down and exits with
status 1 (S-37). It notices within a tenth of a second or so. Clients see
their connections close. Fix the disk and start it again: it rebuilds from
what the journal holds, dropping a half-written record at the end if there
is one, and cancels every resting order as at any start. With `--durable`
nothing a client was told is missing from that. Without it, the answers
given in the last moments before the stop may be (W-70).

`--on-journal-failure continue` brings back the old behaviour: the venue
prints the same line and keeps matching, and a restart loses everything
after the failure. It exists for a venue that would sooner trade
unrecorded than not trade.

**Choosing `--durable`.** Without it a client's answer and the feed can run
ahead of the disk by up to `--journal-sync` milliseconds, and a power cut
in that window leaves clients believing in trades the rebuilt venue never
made. With it, the gateway and the publisher hold everything a command
caused until the recorder says that command is on disk. Matching does not
wait: the order is matched at once, and only the telling is held. The cost
is one sync on every answer, shared among whatever arrived during the
sync before. `stats durable` shows it for your disk, and `stats latency`
includes it. Two things to know:

- A disk that stalls now stalls answers, and if it stalls for long the
  shards fill up behind it and matching stops too (W-104).
- Rejects the gateway makes itself (unknown symbol, malformed, not logged
  in) and everything about logging in are not held. No shard did anything,
  so there is nothing to make durable.

**Starting a new day:** stop the venue, move the journal directory away,
start again. There is no rotation.

**Sessions:** after a restart, clients must log in again. Each is the same
session as before, because a session id is a client id, and each finds
that nothing of its rests any more. The venue has a new epoch and its
report numbers start again at 1. A client that asks is sent what the
venue told it before it went down, rebuilt from the journal and as far
back as `--retain-reports` goes, and then the `Canceled` for each order
the restart took from it. Some of that it will have seen before, under
other numbers: it must tell by order id and match id (W-119). Order ids
are remembered: an order from before the restart that a client sends
again is still ignored.

## The other programs

### planck-client

An interactive order entry client. Reads commands from the terminal or a
pipe.

```
planck-client [--connect ADDRESS:PORT] [--client-id N] [--token N] [--linger MS]
               defaults: 127.0.0.1:9000, 1, 0, 200
              [--epoch N] [--next-report N]
               defaults: 0, 0: ask for nothing from before
              [--history HEX [--generation N]] [--allow-unmanaged]
               default: whichever venue answers, if it has an identity
```

It numbers its orders from one above the highest id the venue has had from
that client id, so a second run does not repeat the ids of the first. When
it leaves it prints `left at --epoch E --next-report N`. Started again with
those, it asks the venue for the reports the client id was sent since,
prints each with `earlier #N:` in front, prints `caught up`, and only then
reads commands. It does not reconnect by itself (W-101).

It sends heartbeats by itself, as often as the venue's timeout calls for,
and gives up if it hears nothing from the venue for twice that timeout.
`ping` sends one at once. The venue does not answer it.

**Which venue it trades with** (S-48). The client tells the venue what it
expects, and judges what the venue answers, before it sends an order.

| Option | Meaning |
|--------|---------|
| `--history HEX` | Only the venue of this history: the 32 hex digits in `planckd`'s identity line. |
| `--generation N` | The highest generation of it seen so far. An earlier one is a venue that was replaced. Needs `--history`. |
| `--epoch N` | Already the run the report numbers were counted in. With `--generation` it is also the epoch of that start: the same generation under another is a twin. |
| `--allow-unmanaged` | Trade with a venue started without `--identity`. Not with `--history`. |

With none of them the client takes whichever venue answers, as long as it
has an identity, and prints `venue history=... generation=... epoch=...`
after `logged in`. A venue started without `--identity` is refused unless
`--allow-unmanaged` is given.

A venue that is not the one expected turns the client away itself, and
the client prints `login rejected reason=` with `WrongVenue`, `StaleVenue`
or `TwinVenue` and a line saying what that means. A venue that lets the
client in and is still not the one expected, because it does not check,
is refused by the client: `planck-client: not trading with this venue`
and the reason, a `Logout`, and nothing else. Either way no order is sent
and the exit status is 1.

On the way out it prints `left at --epoch E --next-report N --history H
--generation G`, the last two only for a venue that has an identity.
Given the whole line back, the next client is let in only by that start
or a later generation of the same history.

```
buy  SYMBOL QTY PRICE [day|ioc|fok]
sell SYMBOL QTY PRICE [day|ioc|fok]
buy  SYMBOL QTY market
sell SYMBOL QTY market
cancel ORDER_ID
cancel last
ping
wait MS
help
quit
```

After its input ends it keeps listening until the venue has been quiet for
`--linger` milliseconds, to catch late fills. It sends one request and waits for the answer, so it cannot
generate load (W-63).

### planck-mdtap

Prints the market data feed.

```
planck-mdtap [--listen ADDRESS:PORT] [--stream N] [--retransmit ADDRESS:PORT]
             [--from-start] [--count N] [--quiet]
planck-mdtap --recovery ADDRESS:PORT [--stream N] [--snapshot]
             [--replay-from SEQUENCE] [--count N]
and with either:
             [--history HEX [--generation N [--epoch N]]] [--allow-unmanaged]
```

`--listen` defaults to 239.255.42.1:30001 plus the stream number. With
`--retransmit` it recovers lost messages, and without it a gap is only
reported. `--from-start` asks the venue to resend from sequence 1, as far as
its history reaches, and needs `--retransmit`. `--count N` exits after N
messages. `--quiet` prints one summary line a second in place of every
message. It prints events and does not build books (W-62).

Given `--recovery` as well, it behaves as a subscriber should. It prints
`STALE:` and asks the recovery service for the books, prints them as
`snapshot` and `resting` lines, and prints `WHOLE:` with the sequence
number it is in step from. After that it prints the feed. A gap too big
for `--retransmit`, or with no `--retransmit` at all, sends it back to
`STALE:` and the service, and never to `LOST`.

The second form asks the venue's recovery service and exits, without
listening to the feed. `--snapshot` prints every resting order of the
stream, oldest first, and the sequence number to apply the feed from.
`--replay-from N` prints messages N onward, `--count` of them (1000 if
not given), as the feed carried them. A request the service refuses
prints `refused:` and the reason, and the exit status is 1.

**Which venue it believes** (S-47). With none of the last four options
the tap follows the first venue it hears that has an identity, prints
`following history=... generation=... epoch=...` in the words of
`planckd`'s own identity line, and from then on believes no other.

| Option | Meaning |
|--------|---------|
| `--history HEX` | Only the venue of this history: the 32 hex digits in `planckd`'s identity line. |
| `--generation N` | The highest generation of it seen so far. An earlier one is refused. Needs `--history`. |
| `--epoch N` | The epoch of that generation. The same generation under another is refused as a twin. Needs `--generation`. |
| `--allow-unmanaged` | Listen to a venue started without `--identity`. Not with `--history`. |

A venue started without `--identity` is not listened to unless
`--allow-unmanaged` is given. The tap says so on stderr and prints
nothing else.

When the venue starts again the tap prints `RESTARTED:` with the new
generation and epoch. The stream is numbered from 1 again. With
`--recovery` the tap goes `STALE:`, takes the books again and prints
`WHOLE:`. Without it the tap carries on from the new stream.

On the way out it prints `left at --history ... --generation ... --epoch
...`. Start it again with those and it follows the same start and no
earlier one. The summary line ends with `venue_restarts` and
`other_venues`, the number of datagrams and answers it refused.

The second form judges the venue named at the head of the answer in the
same way, prints `venue history=...` for one it believes, and for one it
does not prints `refused:` with the reason and nothing of the answer.

### planck-standby

Follows a venue and keeps a copy of its journal. See "A standby".

```
planck-standby --primary ADDRESS:PORT --journal DIR [--journal-sync MS]
               [--stats SECONDS] [--allow-unmanaged]
```

`--allow-unmanaged` follows a venue started without `--identity`. Without
it only a venue that has an identity is followed.

| Exit | Meaning |
|-----:|---------|
| 0 | Stopped by a signal, with everything it had on disk |
| 3 | Refused: this copy and the primary are not one history, or the primary is not one to follow |
| 1 | Could not start |

### planck-replay

Checks and prints a journal file, offline.

```
planck-replay --file PATH [--dump]
```

| Exit | Meaning |
|-----:|---------|
| 0 | Intact |
| 3 | Torn tail. Normal after a crash. The venue will cut it off. |
| 4 | Damaged. The venue will refuse it. |
| 1 | Unreadable, or not a journal |

### planck-loadgen and planck-bench

See [benchmarks.md](benchmarks.md).

## Scripts

| Script | Does |
|--------|------|
| `scripts/demo.sh` | Starts a venue, a feed viewer and two clients on loopback, and shows what each saw |
| `scripts/check_host.sh` | Says how far to trust latency numbers from this machine |
| `scripts/bench.sh` | Runs the benchmarks, saves the results under `bench-results/`, compares with the previous run |
| `scripts/check_all.sh` | Builds and tests the build matrix |

## Known operational gaps

Before putting this in front of anyone, read the Gateway, Feed, Journal and
Programs sections of [weaknesses.md](weaknesses.md). In short: a login
token sent in the clear, a retransmit port that is rationed and still answers unproven addresses, asynchronous
durability, no clean shutdown for clients, and no monitoring beyond stdout.
