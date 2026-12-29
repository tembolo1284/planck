# Wire v5: the venue says who it is

Decided on 2026-12-29 as S-45. This is the decision, and the plan at the
end says how much of it is built. [protocol.md](protocol.md) describes what
the code does today.

## Why

A managed venue already knows who it is. `venue.identity` holds a 128-bit
history id, a generation that goes up at every start, and an epoch
([venue_identity.md](venue_identity.md)). None of it is on the wire, so
nobody outside the venue's own directory can use it:

- A feed subscriber cannot tell that another venue has started speaking on
  its group.
- An order entry client cannot tell an old primary from the venue that
  replaced it.
- A standby and a primary compare journals, not identities. Two venues on
  one history are caught afterwards, by the journals parting, and not
  before (W-126).
- The identity lock is local to one directory on one host. It is not
  fencing between hosts.

Version 5 puts the identity on every surface where somebody accepts what a
venue says, so that a stale venue is refused where its output is accepted.
This is step R4 of the replication plan, done with the identity the venue
already has. It is also Gate 4G.2 of the integration plan of 20261228.

## The identity on the wire

One struct, used everywhere, 24 bytes, little-endian, no padding:

```cpp
struct VenueId {
    std::uint64_t history_high = 0;
    std::uint64_t history_low = 0;
    std::uint64_t generation = 0;
};
```

History and generation are the ones in `venue.identity`. All zero means an
unmanaged venue, one started without `--identity`.

The epoch stays what it is: the name of one run's report numbers (S-35).
It is not part of the identity, because a consumer cannot order two epochs.

## What changes

`wire::kProtocolVersion` becomes 5. Version 4 is refused, as 3 was.

| Message | v4 bytes | v5 bytes | Change |
|---------|---------:|---------:|--------|
| Feed `PacketHeader` | 16 | 40 | The 4 reserved bytes become a 2-byte protocol version and 2 reserved. A `VenueId` follows. |
| `LoginRequest` | 40 | 64 | Adds a `VenueId`: the history the client expects and the highest generation it has seen. Zero if it has none. |
| `LoginAccepted` | 40 | 64 | Adds the venue's `VenueId`. |
| `LoginRejected` | same | same | Two more reasons: `WrongVenue` and `StaleVenue`. |
| `SnapshotBegin` | 24 | 48 | Adds the `VenueId` of the venue that made the snapshot. |
| `ReplayBegin` | 24 | 48 | Adds the `VenueId` of the venue that kept the messages. |
| Replication `Hello` | 16 | 40 | Link version 2. Each end sends one, with its `VenueId`. Two more verdicts: `WrongHistory` and `Stale`. |

Messages not listed keep their layout. The journal stays at format 3.

The feed header had no version in it. A version 4 subscriber reading
version 5 datagrams would have misread them without knowing. From now on a
subscriber can refuse what it does not speak.

## What a venue does

1. **A start commits the next generation before any port opens.** This is
   true of `--identity create` and `resume` today for the identity file.
   Version 5 makes the order part of the contract: no listener, no feed
   datagram and no replication link before the new generation is durable.
2. **A promotion is a start.** Taking over is `planckd --identity resume`
   on the standby's directory, so the promoted venue has a higher
   generation than the primary it replaces.
3. **A standby keeps the primary's identity.** `planck-standby` writes the
   history and the generation it was sent into its own `venue.identity`,
   durably, before it acknowledges a record. Managed identity is then
   allowed together with `--replicate`.
4. **On the replication link the lower generation loses.** A primary that
   meets a standby with a higher generation of its own history is stale. It
   says so and stops, as a venue whose journal fails does (S-37). A standby
   on another history is turned away and keeps its files.
5. **At login the venue checks what the client has seen.** Another history
   is refused with `WrongVenue`. A higher generation than its own is
   refused with `StaleVenue`, with a warning to the operator. The venue
   does not stop on a client's word alone.

## What a consumer does

These rules are the fencing. A consumer is anything that accepts what a
venue says: a client, a feed subscriber, a standby, and the programs in
`apps/`.

1. A consumer has one expected history. It is configured, or it is the
   history of the first venue the consumer accepts.
2. Another history is refused. A consumer never changes history by itself.
3. The same history with a generation below the highest seen is refused.
   That is the stale writer.
4. The same history with a higher generation is accepted, and becomes the
   new floor. Nothing held from the generation before is assumed to carry
   on. A feed subscriber goes stale and recovers by snapshot (S-40). A
   client reconciles by order id and match id under the new epoch (S-41).
5. A consumer that keeps state across its own restart keeps the floor with
   it.
6. An all-zero identity is accepted only by a consumer that was told to
   allow unmanaged venues. Tests, benchmarks and a closed lab do that.

## What this does not do

- **A primary cut off from everything cannot learn that it is stale.**
  What contains it is consumers refusing the lower generation, and strict
  `--wait-for-standby`, under which it answers nobody (D-22).
- **A consumer that has never seen the higher generation cannot refuse the
  lower one.** A subscriber that starts while only the old primary can
  reach it will follow the old primary.
- **An identity is a claim, not a proof.** Nothing on these links is
  authenticated beyond the login token (S-23, W-128). This guards against
  mistakes and failures, not against someone hostile on the network.
- **Journal records do not say which generation wrote them.** Two journals
  that parted are still told apart by their contents (S-43).

## Alternatives turned down

- **The generation alone, in the 4 reserved bytes of the feed header.** The
  header would stay at 16 bytes. Two histories near generation 1 look the
  same, which is the usual case on a development machine, and the
  generation would be 32 bits on the feed and 64 everywhere else. The full
  identity costs 24 bytes in a datagram of up to 1400.
- **A 64-bit digest of the history in the feed header.** It saves 8 bytes
  and adds a second way to name a venue.
- **The identity in a feed message of its own, sent now and then.** A
  subscriber would accept datagrams between two of them without knowing
  whose they were.
- **A term number in the journal**, which is how R4 was first written. The
  identity file already holds one and already goes up at every start. A
  new journal format would add a migration and nothing else.
- **Choosing a primary by consensus.** Promotion is manual, decided on
  2026-11-29.

## Plan

| Step | Where | What | State |
|-----:|-------|------|-------|
| V1 | planck | `VenueId` in the wire types and both codecs, the feed header, login and recovery messages, version 5 fixtures, `planck-wire` 0.5.0 | C++ done: the layouts and the version 5 fixtures are in, with every identity still zero. `planck-wire` 0.5.0 is next. |
| V2 | planck | The gateway, publisher, recovery service and the programs in `apps/` fill in and check the identity | |
| V3 | planck | Replication link version 2, the standby keeps the identity, `--identity` with `--replicate`, the generation committed before any port opens | |
| V4 | maxwell, pauli, faraday | The consumers move to version 5 and follow the rules above | |

Every consumer breaks at V1 and is whole again at V4. Until then they pin
the last version 4 revision of planck.

The hot standby (R3) was built once against `562e246` and never merged. It
is parked until Gate 4H has passed, and will be rebased onto this. Its
link change then becomes link version 3.
