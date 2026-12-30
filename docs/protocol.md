# Protocol

Everything planck puts on a wire or a disk, byte by byte. Enough to write an
order entry client, a feed handler or a journal reader without reading the
source. The source of truth is `include/planck/wire/` and
`include/planck/journal/format.hpp`, where `static_assert`s pin every size
and offset given here.

## Common rules

- Protocol version 5. A client that logs in with any other is refused.
  Version 5 put the venue's identity on the wire: [wire_v5.md](wire_v5.md)
  says why, and what whoever reads it must do with it. The venue fills the
  identity in: every `VenueId` it sends is the history and generation in
  its `venue.identity`, and the epoch beside it is the one `planckd` prints
  when it starts. An unmanaged venue sends an all-zero `VenueId`, and an
  epoch that still names its start. The venue checks what a client says it
  expects when it logs in: "Which venue" below. A feed subscriber checks
  what the venue says: "Which venue a subscriber believes" below.
  `planck-mdtap` does. A client checks the venue that answers its login,
  and `planck-client` does: "Which venue" below.
- Every integer is little-endian. There is no padding inside a message.
- Reserved bytes must be zero when sent. The venue rejects a client message
  whose reserved bytes are not zero.
- Prices are signed 32-bit ticks. Quantities are unsigned 32-bit.
- Timestamps are nanoseconds since the Unix epoch, unsigned 64-bit.
- Every message starts with the same 4-byte header:

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 0 | 2 | `length` | Size of the whole message in bytes, header included |
| 2 | 1 | `type` | Message type, from the tables below |
| 3 | 1 | `reserved` | Zero |

The largest message is 64 bytes, and the largest report is 48. Offsets in
the tables below count from the start of the message, so every body starts
at offset 4.

### The venue's identity

A `VenueId` is 24 bytes and appears inside several messages below.

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 0 | 8 | `history_high` | High half of the 128-bit history id in `venue.identity` |
| 8 | 8 | `history_low` | Low half |
| 16 | 8 | `generation` | Which start of that history this is. Goes up by one at every start. |

All zero is an unmanaged venue, one started without `--identity`, or "no
venue in particular" where a client or subscriber fills it in. A generation
with no history is malformed. Another history is another venue. The same
history with a lower generation is a venue that has been replaced.

An epoch travels beside every `VenueId`: the 8-byte number `LoginAccepted`
has always carried, random and new at every start. History, generation and
epoch together name one start of one venue and no other. The same history
and generation under another epoch is a twin, a second venue started from
a copy of the first one's files.

## Order entry (TCP)

One TCP connection per client. Messages follow each other with nothing
between them. A length or type that is not in this document closes the
connection.

### Sessions and connections

A **session** is a client's standing with the venue. Its id is the client id
the client logs in with, from 1 to 65,535. It owns the client's orders and
it is the same on every connection and across a restart of the venue. A
**connection** is one TCP link. At most one connection speaks for a session
at a time.

1. Client connects and sends `LoginRequest` with its client id and token,
   and the number of the first report it has not seen, if it has been
   connected before.
2. Venue answers `LoginAccepted`, whose session id is the client id. Or it
   answers `LoginRejected` and closes the connection: another try needs
   another connection.
3. Venue sends the reports the client missed, if it asked and they are
   still held.
4. Client sends `NewOrder` and `CancelOrder`. Venue sends reports.
5. Client sends `Logout` or just closes.

An order or cancel before step 2 is answered with `OrderRejected` or
`CancelRejected`, reason NotLoggedIn.

### Which venue

A client may say which venue it means to reach, in `LoginRequest.known`,
and which start of it that it last spoke to, in `LoginRequest.epoch`. The
venue checks both against itself, after the token, and turns away a client
that knows of a venue this one is not.

| The client sends | The venue answers |
|------------------|-------------------|
| `known` all zero | Nothing is checked. |
| Another history than the venue's | `LoginRejected`, reason 5, wrong venue |
| The venue's history, a generation above the venue's | `LoginRejected`, reason 6, stale venue. If the client is right, this venue has been replaced. |
| The venue's history and generation, an `epoch` that is not 0 and not the venue's | `LoginRejected`, reason 7, twin venue. Two venues were started from one copy of the files, and the client follows the other. |
| Anything else: this start, this generation with `epoch` 0, an earlier generation, the history with generation 0 | `LoginAccepted` |

- **An unmanaged venue has no history.** It refuses a login that names
  one, reason 5.
- **The venue does not stop on a client's word.** On reasons 6 and 7 it
  refuses the client and warns its operator, and goes on.
- **`epoch` must be the epoch of the start that `known` names.** A client
  that only ever learns a generation from `LoginAccepted` has the two
  together already. One that raises `known.generation` from somewhere
  else, the feed for instance, must send the epoch that came with it and
  ask for its reports from 1, or send 0. The new generation beside the
  epoch of the one before is exactly what a twin looks like, and is
  refused as one.
- **The client judges the answer too.** `LoginAccepted` names the venue
  and the start that answered. A client reads `venue` and `epoch` before
  anything else in it, by the consumers' rules of [wire_v5.md](wire_v5.md)
  (`wire::Following`): another history, an earlier generation than it has
  seen, its generation under another epoch, and an all-zero identity it
  was not told to allow are each a venue not to trade with. The venue's
  own check comes first, but only a venue that checks makes it, and the
  venue a client must not trade with may be one that does not. A client
  that refuses sends a `Logout` and no order. `planck-client` does this
  (S-48).

### Heartbeats and silence

A TCP connection can die without either end being told. So each side
speaks up when it has had nothing else to say, and each gives up on a line
it has heard nothing on for too long.

- **Neither side answers a `Heartbeat`.** It is not a ping. Two ends that
  both answered would never stop.
- **The venue** sends a `Heartbeat` to a logged-in client it has sent
  nothing else for its heartbeat interval, one second by default.
- **The venue ends a connection** it has heard nothing on for its idle
  timeout, five seconds by default. Anything the client sends counts. The
  timeout is in `LoginAccepted`, in milliseconds. Zero means the venue
  never does this.
- **A client** should send something, a `Heartbeat` if nothing else, about
  three times in each timeout. A client that hears nothing at all from the
  venue for two timeouts should take the venue for dead.
- **A connection has one timeout to log in**, whatever else it sends.

Being dropped for silence is a disconnect like any other: the session's
resting orders are cancelled.

**When a connection ends**, every order its session has resting is
cancelled. It does not matter how it ends: a `Logout`, a close, a broken
line the kernel has noticed, or the venue dropping the client for a
protocol error or for not reading its reports. Each cancelled order is
taken off the market data feed. A `Canceled` with reason 2 is produced for
its owner too, and held for it like any report it was not there to read.
Orders the client had sent just before the end are carried out first and
then cancelled like the rest.

So a client that connects again is the same session, with nothing resting.
What filled before the line dropped, and what was cancelled after, it
learns by asking for the reports it missed: see the next section. A client
that logs in again at once may be refused with "already logged in" for a
moment, while the venue finishes closing its last connection: try again.

A venue that restarts cancels every resting order before it accepts a
connection (S-28).

A line that dies without closing is noticed by the silence on it, as
described above, and treated the same way.

The token is sent in the clear. Order entry belongs on a private link
(S-23, W-08).

### What an answer means

A venue started with `--durable` sends a report only once the command
that caused it is safe on disk, and publishes nothing on the feed sooner
either. From such a venue an `OrderAccepted` or an `Executed` is a fact
that survives a power cut. From a venue without it, a report can be up to
`--journal-sync` milliseconds ahead of the disk. A venue started with
`--wait-for-standby` holds both back in the same way until a second
machine has the command, so that what it says survives the loss of the
venue itself. Nothing on the wire says
which kind a venue is: ask whoever runs it. Either way the wire format is
the same, and so is everything a client does.

### Report numbers and recovery

The venue numbers the **reports** it sends a session: `OrderAccepted`,
`OrderRejected`, `Executed`, `Canceled` and `CancelRejected`, from the
moment the session has logged in. The first is 1 and each is one more than
the last, across however many connections the session uses. Nothing else
is numbered: not `LoginAccepted`, not `Heartbeat`, not a reject sent to a
connection that has not logged in.

**The numbers are not on the wire.** TCP loses nothing and reorders nothing
within a connection, so `LoginAccepted` says what number the next report
has (`next_report`) and the client counts from there, adding one for each
report it reads. `wire::is_report()` says which types to count. A client
that keeps that one number knows exactly what it has seen.

**To recover**, a client that connects again puts the number it expects
next in `LoginRequest.next_report`, with the `epoch` its last
`LoginAccepted` gave it. The venue then sends every report from that
number on, in order, before anything new. `LoginAccepted.live_from` is the
number the first new report will have, so the client knows when it has
caught up: the reports from `next_report` up to `live_from` are the old
ones. New reports produced meanwhile wait their turn behind them.

| `LoginRequest` says | The venue sends |
|---------------------|-----------------|
| `next_report` 0 | Nothing from before. `next_report` and `live_from` in the answer are equal. |
| `next_report` N, `epoch` the venue's own | Reports N onwards, or from the oldest still held if N is older. |
| `next_report` N, any other `epoch` | Every report still held, as if N were 1. |
| `next_report` above what exists, `epoch` the venue's own | `LoginRejected`, reason 4. The client has miscounted, or is not who it says. |

**What is held.** The venue holds the last `--retain-reports` reports of
each session, 1024 unless told otherwise, in memory (S-33). A client that
asks for older ones is not refused: `LoginAccepted.next_report` comes back
higher than what it asked for, and the reports in between are gone. That is
the only signal, so compare the two. A client that is connected and falls
further behind than what is held is disconnected as too slow.

**The epoch** names one run of the venue. Report numbers start again at 1
when the venue restarts. A client whose `epoch` is not the venue's is told
so by the `epoch` in the answer, and is sent everything the new run holds
for it.

**After a restart, what is held is the venue's record of you** (S-41). A
venue with a journal rebuilds, from the journal, the last
`--retain-reports` reports it had made for each client before it stopped,
and holds them again under new numbers, from 1. After them come the
`Canceled` for each order the restart took off the book (S-28). So a
client that logs in with its old `epoch` and any `next_report` but 0 is
sent, in order:

1. what it was told before the venue stopped, whether or not it heard it
   then, as far back as the venue holds;
2. the cancels the restart caused;
3. from `live_from` on, what happens now.

**You will have seen some of these before.** The numbers are new, so they
cannot tell you which. Tell by what a report is about: an `OrderAccepted`
by its `client_order_id`, an `Executed` by its `match_id` and `order_id`,
a `Canceled` or `OrderRejected` by its order. Apply what you have not
seen and drop what you have.

Three limits. Reports the gateway made by itself, with no shard involved
(an unknown symbol, a malformed message, `Busy`), are in no journal and
are not rebuilt (W-120). A client that used several shards gets its
reports in the order of the times they carry, which is close to the order
it first got them in and need not be the same (W-119). And a venue
without `--journal` has nothing to rebuild from: there, a restart still
means only the cancels.

### Sending an order again

A client that loses its connection after sending an order cannot know
whether the order arrived. It does not need to. **`client_order_id` must be
above every id the session has sent before**, on any connection, and a
`NewOrder` whose id is not is taken for a repeat and ignored: no answer, no
second order (S-34). So the rule for a client is:

1. Number orders 1, 2, 3 and so on, and never reuse a number.
   `LoginAccepted.last_client_order_id` is the highest the venue has had, so
   a client that has lost its own count carries on from there.
2. After connecting again, recover the reports. They show what became of
   every order that arrived.
3. Send again, with the same ids and in the same order, any order that has
   no report. The ones that did arrive are ignored. The others are new.

An id is used as soon as the venue has read it from a logged-in connection,
whatever became of the order. One that was rejected, even with Busy, is
used: try again with the next id. Zero is never above anything, so ids
start at 1. The venue remembers the highest id across a restart, from its
journal, for every order that reached a matching shard.

A repeat gets no answer because the answer already exists: it is the
report of the original, which the client can ask for. An order sent with
an id below one it skipped earlier is also ignored, and that one has no
report anywhere, so send in order.

### Client to venue

**LoginRequest**, type 0x01, 64 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `protocol_version` | 5 |
| 6 | 2 | reserved | |
| 8 | 4 | `client_id` | Who you are, 1 to 65,535. One connection per client id at a time. |
| 12 | 4 | reserved | |
| 16 | 8 | `token` | The secret the venue holds for this client id. Ignored by a venue started without `--clients`. |
| 24 | 8 | `epoch` | From the `LoginAccepted` of an earlier connection. 0 if there was none. |
| 32 | 8 | `next_report` | The number of the first report you have not seen. 0: send nothing from before. 1: send everything held. |
| 40 | 24 | `known` | A `VenueId`: the history you expect and the highest generation of it you have seen. All zero if you expect no venue in particular. |

**Heartbeat**, type 0x04, 4 bytes. Header only. Either side may send it.
Nobody answers it.

**Logout**, type 0x05, 4 bytes. Header only.

**NewOrder**, type 0x10, 32 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `symbol_id` | |
| 6 | 1 | `side` | 0 buy, 1 sell |
| 7 | 1 | `order_type` | 0 limit, 1 market |
| 8 | 8 | `client_order_id` | Yours, and above every one this session has sent before. Echoed in the answer. An order whose id is not above the last is ignored. |
| 16 | 4 | `price` | Ticks. Ignored for a market order. |
| 20 | 4 | `qty` | Greater than zero |
| 24 | 1 | `tif` | 0 day, 1 immediate or cancel, 2 fill or kill |
| 25 | 7 | reserved | |

**CancelOrder**, type 0x11, 16 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 4 | reserved | |
| 8 | 8 | `order_id` | The venue's id, from `OrderAccepted` |

### Venue to client

**LoginAccepted**, type 0x02, 64 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `session_id` | The client id you logged in with |
| 6 | 2 | `idle_timeout_ms` | The venue ends a connection it hears nothing on for this long. 0: it never does. |
| 8 | 8 | `epoch` | This run of the venue. Never 0. Keep it with your report count. |
| 16 | 8 | `next_report` | The number of the first report this connection will carry. Count from here. |
| 24 | 8 | `live_from` | The number the first new report will have. Those below it are from before this login. |
| 32 | 8 | `last_client_order_id` | The highest order id the venue has had from this session |
| 40 | 24 | `venue` | A `VenueId`: who answered. Hang up on another history, or on a generation below one you have seen. |

**LoginRejected**, type 0x03, 8 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 1 | `reason` | 0 bad credentials, 1 already logged in, 2 unsupported version, 3 server full (defined, not sent today), 4 bad sequence: `next_report` is above any report that exists, 5 wrong venue: you expect another history, 6 stale venue: you have seen a later generation of this one, 7 twin venue: you follow this history and generation under another epoch. For 5 to 7 see "Which venue". |
| 5 | 3 | reserved | |

Bad credentials covers a client id of zero or above 65,535, a client that
is not listed, and a wrong token. The three are not told apart, on purpose.
A venue with no room for another connection closes it without a message.

**OrderAccepted**, type 0x20, 32 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 4 | reserved | |
| 8 | 8 | `client_order_id` | From your `NewOrder` |
| 16 | 8 | `order_id` | The venue's id. Use it to cancel. |
| 24 | 8 | `timestamp` | |

**OrderRejected**, type 0x21, 16 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 1 | `reason` | Reject code, below |
| 5 | 3 | reserved | |
| 8 | 8 | `client_order_id` | |

**Executed**, type 0x22, 48 bytes. One per fill, to each side.

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 1 | `liquidity` | 0 maker (your order was resting), 1 taker |
| 5 | 3 | reserved | |
| 8 | 8 | `order_id` | |
| 16 | 8 | `match_id` | Same on both sides of the trade, and on the feed |
| 24 | 4 | `price` | Always the resting order's price |
| 28 | 4 | `qty` | This fill |
| 32 | 4 | `leaves` | What is left of the order after it |
| 36 | 4 | reserved | |
| 40 | 8 | `timestamp` | |

**Canceled**, type 0x23, 32 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 1 | `reason` | 0 you asked, 1 unfilled rest of an IOC or market order, 2 the session lost its connection |
| 5 | 3 | reserved | |
| 8 | 8 | `order_id` | |
| 16 | 4 | `qty` | Quantity that was cancelled |
| 20 | 4 | reserved | |
| 24 | 8 | `timestamp` | |

**CancelRejected**, type 0x24, 16 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 1 | `reason` | Reject code, below |
| 5 | 3 | reserved | |
| 8 | 8 | `order_id` | |

### Reject codes

| Code | Name | Sent when |
|-----:|------|-----------|
| 0 | None | Never sent |
| 1 | InvalidQuantity | Quantity was zero |
| 2 | PriceOutOfBand | Limit price outside the symbol's band |
| 3 | NotFillable | A fill-or-kill could not fill in full |
| 4 | BookFull | No room for another resting order |
| 5 | UnknownOrder | Cancel of an order that is not resting, or is not this session's |
| 6 | UnknownSymbol | |
| 7 | Malformed | A field held a value outside its range |
| 8 | NotLoggedIn | |
| 9 | Busy | The venue is shedding load. Try again. |

### What to expect for one order

| You send | You get, in this order |
|----------|------------------------|
| Day limit that does not cross | `OrderAccepted` |
| Day limit that crosses in part | `OrderAccepted`, one `Executed` per fill. The rest stays on the book. |
| IOC or market, partly filled | `OrderAccepted`, `Executed` per fill, `Canceled` with reason 1 for the rest |
| FOK that cannot fill in full | `OrderRejected`, reason 3. Nothing trades. |
| Anything refused | `OrderRejected` only |
| Cancel of your resting order | `Canceled`, reason 0 |
| Cancel of anything else | `CancelRejected`, reason 5 |
| Nothing: your connection ends | `Canceled`, reason 2, for each order you had resting. Ask for them when you are back. |
| A `NewOrder` with an id you have used | Nothing |

The owner of a resting order that gets hit receives an `Executed` with
liquidity 0, with no warning before it.

## Market data (UDP)

One stream per shard. `planckd --feed HOST:PORT` sends shard N's stream to
PORT + N. The address may be a multicast group or a plain address.

### Datagram

Each datagram is a 48-byte packet header followed by `count` whole messages,
in the common message format. A datagram is at most 1400 bytes.

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 0 | 8 | `sequence` | Sequence number of the first message here. Each one after it is one higher. Starts at 1. |
| 8 | 2 | `count` | Messages in this datagram. Zero means heartbeat. |
| 10 | 2 | `stream_id` | The shard |
| 12 | 2 | `version` | 5. Drop a datagram in a version you do not speak. |
| 14 | 2 | reserved | |
| 16 | 24 | `venue` | A `VenueId`: the venue that sent this |
| 40 | 8 | `epoch` | Which start of that venue: the epoch its `LoginAccepted` carries |

A **heartbeat** has `count` zero, and `sequence` is the number the next real
message will carry. One is sent after a second of silence. If it names a
number higher than you expected, you missed something.

### Messages

**MdAddOrder**, type 0x40, 32 bytes. An order came to rest.

| Offset | Size | Field |
|-------:|-----:|-------|
| 4 | 2 | `symbol_id` |
| 6 | 1 | `side` (0 buy, 1 sell) |
| 7 | 1 | reserved |
| 8 | 8 | `order_id` |
| 16 | 4 | `price` |
| 20 | 4 | `qty` |
| 24 | 8 | `timestamp` |

**MdExecuted**, type 0x41, 40 bytes. A resting order traded.

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `symbol_id` | |
| 6 | 2 | reserved | |
| 8 | 8 | `order_id` | The resting order |
| 16 | 8 | `match_id` | |
| 24 | 4 | `qty` | Take this off the resting order. At zero it is gone. |
| 28 | 4 | `price` | |
| 32 | 8 | `timestamp` | |

Note that quantity comes before price here, the other way round from
`MdAddOrder`.

**MdDeleted**, type 0x42, 24 bytes. A resting order was cancelled.

| Offset | Size | Field |
|-------:|-----:|-------|
| 4 | 2 | `symbol_id` |
| 6 | 2 | reserved |
| 8 | 8 | `order_id` |
| 16 | 8 | `timestamp` |

The feed is order by order and anonymous. An order that trades in full on
arrival never appears as an add. Only the resting side of a trade is named.

### Building a book

Keep a table from `order_id` to symbol, side, price and remaining quantity.
Add on `MdAddOrder`, subtract on `MdExecuted` and remove at zero, remove on
`MdDeleted`. `tests/support/feed_auditor.hpp` does exactly this and is the
reference.

You must start from sequence 1, or from within the venue's retransmit
history. A subscriber further behind than that asks the recovery service
for a snapshot: see "Market data recovery" below.

### Recovering a gap

Send one 48-byte packet header, as a UDP datagram, to the venue's retransmit
port (`planckd --retransmit`, default 30000):

| Field | Set to |
|-------|--------|
| `sequence` | First message you are missing |
| `count` | How many you want. The venue sends at most 512 per request. |
| `stream_id` | The stream |
| `version` | 5. A request in another version is not answered. |
| `venue` | The venue you follow, or all zero |
| `epoch` | The start you follow, or zero |

The venue sends the messages, in ordinary datagrams, to the address the
request came from. It answers nothing if the range is older than its
history (65,536 messages per stream by default) or not yet published. Ask
again for the rest. `feed::Receiver` is a complete implementation.

**The retransmit port is for small gaps, and rationed.** A request names
its own return address and nothing proves it, so the venue limits what it
will send: 8,192 messages a second to any one address and 65,536 a second
in all (S-40). Past either, a request is answered in part or not at all,
with no message to say so. A subscriber that gets nothing back should stop
asking and turn to the recovery service below. `feed::Receiver` gives up
after 100 unanswered requests and does exactly that.

For a gap of more than 512 messages, do not use this port at all. Ask the
recovery service.

## Market data recovery (TCP)

For a subscriber that starts late, or has lost more of a stream than the
retransmit history holds. It connects to the venue's recovery service over
TCP and asks one of two questions. TCP, because an answer can be large and
then goes only to whoever really asked (S-38).

The service is part of the venue: `planckd --recovery ADDRESS:PORT`.
Without that option a venue has none. It needs no login. Market data is
public, and everything a subscriber can make the service do is limited
(see "What the service will and will not do" below).

| You send | The venue answers |
|----------|-------------------|
| `SnapshotRequest` | `SnapshotBegin`, one `MdAddOrder` for every resting order, `SnapshotEnd` |
| `ReplayRequest` | `ReplayBegin`, then `count` market data messages |
| Either | or `RecoveryRejected` |

Several requests may follow one another on a connection, each after the
answer to the one before. A subscriber sends nothing else. Cut the stream
into messages exactly as on an order entry connection.

### A snapshot

A snapshot is the books of one stream as they stood after the feed message
numbered `last_sequence` and before the next.

- **Its orders come oldest first**, over all the stream's symbols. Apply
  them in the order they arrive, as if each were an `MdAddOrder` off the
  feed, and every book has the right order at the front of every price.
- **Then apply the feed from `last_sequence + 1`.** Throw away anything
  older that you had buffered. If the live feed is already past that, ask
  for the messages in between with a `ReplayRequest`, or by the UDP
  retransmit.
- `qty` is what is still open. `timestamp` is when the order first rested.
- A stream that has published nothing has `last_sequence` 0 and no orders.
- `SnapshotEnd` repeats `stream_id` and `last_sequence`. If it does not
  match the `SnapshotBegin`, or the count of orders between them is not
  `orders`, throw the snapshot away.

**Until you have a snapshot and are applying the feed after it with no
gap, your book is stale.** Say so to whatever uses it. A book that is
quietly wrong is the failure this exists to prevent.

### Which venue a subscriber believes

Anyone can send a datagram to a group, and a venue that was replaced may
still be sending. So a subscriber follows one venue and one start of it,
and reads the `venue` and `epoch` of every datagram, and of every
`SnapshotBegin` and `ReplayBegin`, before anything else in it. These are
the consumers' rules of [wire_v5.md](wire_v5.md), which exist as one
function in both codecs (`wire::Following`, `planck_wire::Following`).
For a subscriber they come to this:

| What arrives | What to do |
|--------------|------------|
| The start you follow | Carry on. |
| Another history, an earlier generation of yours, your generation under another epoch, or an all-zero identity you were not told to allow | Drop it whole and say so. Its sequence numbers mean nothing to you: do not count them towards a gap. |
| A later generation of your history, on the feed | The venue has started again. Its stream is numbered from 1 again. Forget your place and any gap, follow the new start, and begin as a late subscriber does: stale, then a snapshot. |
| A later generation, at the head of an answer from the recovery service | The same, and the answer is not the one you wanted: it was asked about the old stream. Hang up, connect again and ask for a snapshot. |

A refused answer from the recovery service leaves you stale. Try again
after a second: only the service being put right changes it.

`feed::Receiver` does all of this. It counts what it drops in
`stats().wrong_venue`, `stale_venue`, `twin_venue` and `unmanaged_venue`,
and restarts in `venue_restarts`. With no recovery service it cannot hand
its handler new books after a restart, so it carries on from the new
stream and reports `stale()` from then on (W-140). An unmanaged venue names
no generation, so its restart cannot be seen (W-139).

### How a subscriber recovers

What `feed::Receiver` does, and what any other subscriber should do. The
rule that matters: **once you know you have missed something you cannot
get back at once, stop applying the live feed, and say you are stale.**

1. **Starting.** Listen to the feed, and apply none of it yet. Only note
   the highest sequence number you have seen. Connect to the recovery
   service and send a `SnapshotRequest`.
2. **A snapshot arrives.** At `SnapshotBegin`, throw your books away.
   Apply each `MdAddOrder`. At a `SnapshotEnd` that matches, your books
   are those of the stream after `last_sequence`. The next message you
   want is `last_sequence + 1`.
3. **Catching up.** If the feed has got further than that, send a
   `ReplayRequest` from the message you want. Apply what comes. Repeat
   until you are within 512 messages of the feed, then hang up, and let
   the retransmit port fill the rest, or keep asking the service if you
   have no retransmit port.
4. **Whole.** You are no longer stale. Apply the live feed in sequence.
5. **A gap.** Up to 512 messages: ask the retransmit port. More than
   that, or no answer after a fair number of tries: you are stale again.
   Go to step 3, with a `ReplayRequest` from the first message you miss.
6. **`TooOld`** to that request means the messages are gone. Send a
   `SnapshotRequest` on the same connection and go to step 2.
7. **`TooMany`**: halve the count and ask again. **`Busy`** or
   **`NotYet`**: keep the connection and ask again in 20 ms or so.
8. **Anything else** (the service cannot be reached, goes quiet for 5
   seconds, sends something that does not parse, or says `NotReady`):
   hang up, stay stale, and try again in a quarter of a second, or a
   second after `NotReady`. Do not go back to the live feed.

A subscriber with no recovery service to turn to has one honest option
when a gap cannot be filled: carry on from the live feed and treat its
books as wrong from then on. `feed::Receiver` does that, counts the
messages in `stats().lost`, and reports `stale()` for ever after.

### What the service will and will not do

- **One answer at a time.** The service reads nothing from a connection
  while it is answering it. Send the next request whenever you like. It
  is read when the answer before it has gone.
- **A snapshot can be a little old.** A stream's snapshot is made at most
  once every 100 ms, and everyone who asks inside that time gets the same
  one. Its `last_sequence` says how old. It is exactly as usable: the
  messages after it are still held.
- **A replay is at most 16,384 messages.** Ask for more and the answer is
  `TooMany`. The service holds the last 65,536 messages of each stream.
  Older than that is `TooOld`, and the way back is a snapshot.
- **20 requests a second** for one connection, with a burst of 20. Past
  that the answer is `Busy`, at once. Wait and ask again.
- **`Busy` to a snapshot request** can also mean that somebody slow is
  still being sent the last snapshot, which cannot be replaced until they
  finish or are dropped. Ask again.
- **Read your answer.** A connection that has not taken the whole of an
  answer within 10 seconds is closed. So is one that asks nothing for 30
  seconds. Connect when you need to recover, not for the day.
- **4 connections from one address, 64 in all.** One more is closed as
  soon as it is made, with no message.
- **A replay that the feed overtakes is cut short.** If the messages still
  owed to you are overwritten while you read slowly, the connection is
  closed after the last true message. You never get a wrong one. Count
  what arrived against `ReplayBegin.count`.
- **`NotReady` does not pass.** It means the service lost its own place in
  that stream and will not vouch for its books again until the venue
  restarts (W-111). The live feed and the UDP retransmit are unaffected.
- Anything that is not one of the two requests, or a request with a
  reserved field set, closes the connection.

These numbers are the defaults of `recovery::ServiceConfig`. `planckd`
has no options for them yet (W-113).

### Recovery messages

**SnapshotRequest**, type 0x50, 8 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `protocol_version` | 5 |
| 6 | 2 | `stream_id` | The stream, which is the shard |

**ReplayRequest**, type 0x51, 24 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `protocol_version` | 5 |
| 6 | 2 | `stream_id` | The stream |
| 8 | 8 | `first_sequence` | The feed sequence number of the first message you want |
| 16 | 4 | `count` | How many |
| 20 | 4 | reserved | 0 |

**SnapshotBegin**, type 0x52, 56 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `stream_id` | The stream |
| 6 | 2 | reserved | 0 |
| 8 | 8 | `last_sequence` | The snapshot holds the effect of every feed message up to and including this one |
| 16 | 4 | `orders` | How many `MdAddOrder` messages follow, before `SnapshotEnd` |
| 20 | 4 | reserved | 0 |
| 24 | 24 | `venue` | A `VenueId`: the venue whose books these are |
| 48 | 8 | `epoch` | Which start of that venue |

**SnapshotEnd**, type 0x53, 16 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `stream_id` | As in `SnapshotBegin` |
| 6 | 2 | reserved | 0 |
| 8 | 8 | `last_sequence` | As in `SnapshotBegin` |

**ReplayBegin**, type 0x54, 56 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 2 | `stream_id` | The stream |
| 6 | 2 | reserved | 0 |
| 8 | 8 | `first_sequence` | The number of the first message that follows |
| 16 | 4 | `count` | How many follow. Can be fewer than you asked for. |
| 20 | 4 | reserved | 0 |
| 24 | 24 | `venue` | A `VenueId`: the venue that kept these messages |
| 48 | 8 | `epoch` | Which start of that venue |

**RecoveryRejected**, type 0x55, 8 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 4 | 1 | `reason` | See below |
| 5 | 3 | reserved | 0 |

| Reason | Name | Meaning |
|-------:|------|---------|
| 0 | UnsupportedVersion | Not protocol version 5 |
| 1 | UnknownStream | The venue has no such stream |
| 2 | TooOld | The messages are no longer held. Take a snapshot. |
| 3 | TooMany | More than the service gives for one request. Ask for fewer. |
| 4 | Busy | Asked too often, or before the last answer had gone |
| 5 | NotReady | The service has no book it can vouch for just now |
| 6 | NotYet | The messages have not been published yet |

## Journal (disk)

One file per shard, `<dir>/shard-NN.journal`. A 64-byte header, then 48-byte
records until the end of the file. Checksums are CRC-32C (Castagnoli) over
all the bytes of the header or record before the checksum field.

### File header, 64 bytes

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 0 | 8 | `magic` | `PLNKJRNL` |
| 8 | 4 | `version` | 3. Versions 1 and 2 are refused (S-26, S-30). |
| 12 | 2 | `shard` | |
| 14 | 2 | `header_bytes` | 64 |
| 16 | 8 | `fingerprint` | Hash of the shard's configuration. Replay refuses a mismatch. |
| 24 | 8 | `created_ns` | |
| 32 | 28 | reserved | |
| 60 | 4 | `checksum` | |

### Record, 48 bytes

One command, as the shard handled it.

| Offset | Size | Field | Meaning |
|-------:|-----:|-------|---------|
| 0 | 8 | `sequence` | Counts from 1 with no gaps |
| 8 | 8 | `timestamp_ns` | The time the shard gave the command |
| 16 | 8 | `id` | New order: the client's order id. Cancel: the venue's order id. |
| 24 | 4 | `price` | |
| 28 | 4 | `qty` | |
| 32 | 2 | `symbol` | |
| 34 | 2 | `session` | The owner: a client id |
| 36 | 1 | `kind` | 0 new order, 1 cancel, 2 session closed, 3 all sessions closed |
| 37 | 1 | `side` | |
| 38 | 1 | `type` | |
| 39 | 1 | `tif` | |
| 40 | 4 | reserved | |
| 44 | 4 | `checksum` | |

A "session closed" record uses only `session`, and "all sessions closed"
uses none of the fields after the timestamp. The unused ones are zero.
Neither says which orders were cancelled: replaying the journal up to that
point shows what was resting.

### Reading one

- A last record that is short or fails its checksum is a **torn tail**: the
  mark of a crash. Drop it.
- A bad record with good records after it is **damage**. Stop. History is
  missing and a person should decide (S-13).

`planck-replay --file F --dump` prints a journal and exits 0 for intact, 3
for a torn tail, 4 for damage and 1 for unreadable.

## Changing the protocol

Any change to a layout here is a protocol change. The golden-bytes tests in
`tests/unit/wire_test.cpp` will fail, on purpose. So is a change to what a
field means, which no test can notice: that is why the journal went to
version 2 when its session field changed meaning. A new kind of record is
a change too, and took it to version 3. Then:

1. Bump `wire::kProtocolVersion` or `journal::kVersion`.
2. Update the `static_assert`s, the golden bytes and this document together.
3. For the journal, decide what happens to old files. There is no migration
   tool (W-74).
4. If the C library's structs change, bump `PLANCK_ABI_VERSION` too.

The order entry protocol went to version 2 when heartbeats stopped being
answered and `LoginAccepted` gained the idle timeout. The second of those
used bytes that were reserved, so no size changed. The first changed what
a correct client does, and that is a new version however small it looks.

It went to version 3 when reports were numbered. `LoginRequest` and
`LoginAccepted` both grew to 40 bytes, and a client order id stopped being
the client's own business: the venue now reads it.

It went to version 4 when market data recovery was added: six new
messages, on a connection of their own. Nothing that existed before
changed, and a version 3 client would work unaltered if the venue let it
in. It does not, because one number for the whole protocol is simpler to
reason about than one per connection type.

It went to version 5 when the venue's identity went on the wire (S-45,
[wire_v5.md](wire_v5.md)). The feed header grew from 16 bytes to 48 and
gained a version of its own, the two login messages grew to 64, and the
two messages that begin a recovery answer grew to 56. The largest report
is still 48 bytes: `wire::kMaxReportSize` now says so apart from
`wire::kMaxMessageSize`, because the engine and the gateway keep reports in
slots of that size.

Every message is also a file under `tests/fixtures/wire/v5/`, written by
the C++ codec and read by the Rust one in `rust/planck-wire`. A change to
the format means a new directory, new files and both codecs in the same
commit.

Version 5 is the one time that rule was bent, to keep the change small
enough to review: the C++ codec moved first, in `a87229e`, and for two
commits the Rust codec still spoke version 4. `planck-wire` 0.5.0 caught
up in the commit that added the epoch to the feed and recovery headers,
and the version 4 fixtures went with it.

The rules for which venue to believe are shared the same way.
`tests/fixtures/wire/following_cases.txt` is a table of cases that both
codecs are tested against: `wire::Following` in C++ and
`planck_wire::Following` in Rust, from `planck-wire` 0.5.1. It is not
under `v5/` because it is not bytes of any one version. See
[wire_v5.md](wire_v5.md), "The rules as code".
