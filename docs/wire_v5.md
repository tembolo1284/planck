# Wire v5: the venue says who it is

Decided on 2026-12-29 as S-45. This is the decision, and the plan at the
end says how much of it is built. [protocol.md](protocol.md) describes what
the code does today.

Revised the same day, after faraday forked a venue on purpose: two venues
resumed from one copied journal, on the same history and the same
generation, and both accepted client order 1 (faraday `021060e`). Three
things changed, and each is marked "revised" below:

- The epoch travels with the identity everywhere, so that two starts made
  from one copy can be told apart.
- A consumer refuses such a twin.
- The order of generations is good for one directory only. Where there is
  an ownership record, it decides.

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
It is not in `VenueId`, because a consumer cannot order two epochs.

Revised: a consumer can still tell two epochs apart, and that is what it
needs to catch a twin. The epoch is random and new at every start, so
history, generation and epoch together name one start and no other. The
epoch therefore travels beside the `VenueId` on every surface. The login
messages carry it already. The feed header and the two recovery headers
gain it.

## What changes

`wire::kProtocolVersion` becomes 5. Version 4 is refused, as 3 was.

| Message | v4 bytes | v5 bytes | Change |
|---------|---------:|---------:|--------|
| Feed `PacketHeader` | 16 | 48 | The 4 reserved bytes become a 2-byte protocol version and 2 reserved. A `VenueId` and the epoch follow. (Revised: 40 without the epoch.) |
| `LoginRequest` | 40 | 64 | Adds a `VenueId`: the history the client expects and the highest generation it has seen. Zero if it has none. |
| `LoginAccepted` | 40 | 64 | Adds the venue's `VenueId`. |
| `LoginRejected` | same | same | Three more reasons: `WrongVenue`, `StaleVenue` and `TwinVenue`. |
| `SnapshotBegin` | 24 | 56 | Adds the `VenueId` and the epoch of the venue that made the snapshot. (Revised: 48 without the epoch.) |
| `ReplayBegin` | 24 | 56 | Adds the `VenueId` and the epoch of the venue that kept the messages. (Revised: 48 without the epoch.) |
| Replication `Hello` | 16 | 48 | Link version 2. Each end sends one, with its `VenueId` and its epoch. Three more verdicts: `WrongHistory`, `Stale` and `Twin`. (Revised: 40 without the epoch, and two verdicts. S-49.) |

Messages not listed keep their layout. The journal stays at format 3.

The feed header had no version in it. A version 4 subscriber reading
version 5 datagrams would have misread them without knowing. From now on a
subscriber can refuse what it does not speak.

## What a venue does

1. **A start commits the next generation before any port opens.** This is
   true of `--identity create` and `resume` today for the identity file.
   Version 5 makes the order part of the contract: no listener, no feed
   datagram and no replication link before the new generation is durable.
   `identity_first_smoke.py` holds a start to it, and a start that cannot
   commit its generation opens nothing and takes no number (S-52).
2. **A promotion is a start.** Taking over is `planckd --identity resume`
   on the standby's directory, so the promoted venue has a higher
   generation than the primary it replaces, at that moment. Revised: it
   does not stay higher if the old primary is started again. See "What
   this does not do".
3. **A standby keeps the primary's identity.** `planck-standby` writes the
   history and the generation it was sent into its own `venue.identity`,
   durably, before it acknowledges a record. Managed identity is then
   allowed together with `--replicate`. Revised: it writes the epoch as
   well, so the file is the primary's own, and a standby can tell a twin
   as any other consumer does (S-49).
4. **On the replication link the lower generation loses.** A primary that
   meets a standby with a higher generation of its own history is stale. It
   says so and stops, as a venue whose journal fails does (S-37). A standby
   on another history is turned away and keeps its files. Revised: a
   standby whose copy follows this venue's own generation under another
   epoch is turned away with `Twin`, and the venue warns its operator and
   stays up, as it does for a client, because nothing on the link says
   which of the two is the rightful one (S-52).
5. **At login the venue checks what the client has seen.** Another history
   is refused with `WrongVenue`. A higher generation than its own is
   refused with `StaleVenue`, with a warning to the operator. The venue
   does not stop on a client's word alone. Revised: its own history and
   generation under another epoch is refused with `TwinVenue`. The three
   are three codes, so whoever is refused can tell which it was. A client
   that names no venue is checked for none of them. One that names a venue
   and sends an epoch of zero names no start, so it cannot be shown a twin:
   the other two still apply. The token is checked first. The venue warns
   its operator of a twin as it does of a later generation.

## What a consumer does

These rules are the fencing. A consumer is anything that accepts what a
venue says: a client, a feed subscriber, a standby, and the programs in
`apps/`.

1. A consumer has one expected history. It is configured, or it is the
   history of the first venue the consumer accepts.
2. Another history is refused. A consumer never changes history by itself.
3. The same history with a generation below the highest seen is refused.
   That is the stale writer.
4. Revised: the same history and the same generation under another epoch
   is a twin, two starts made from one copy of `venue.identity`. It is
   refused. The consumer stays with the start it follows and says so
   loudly, because nothing on the wire shows which twin is the rightful
   one.
5. The same history with a higher generation is accepted, and becomes the
   new floor. Nothing held from the generation before is assumed to carry
   on. A feed subscriber goes stale and recovers by snapshot (S-40). A
   client reconciles by order id and match id under the new epoch (S-41).
6. A consumer that keeps state across its own restart keeps the floor with
   it, and the epoch that goes with it.
7. An all-zero identity is accepted only by a consumer that was told to
   allow unmanaged venues. Tests, benchmarks and a closed lab do that.
8. Revised: where there is an ownership record, it decides. A consumer
   that can read one admits only the start the record names, by history,
   generation and epoch, and rules 3 to 5 do not override it. faraday
   keeps such a record: a chain of terms, each naming one start.

### The rules as code

Rules 1 to 7 are one function, written once in each codec, so that a
consumer in either language gives the same answer:

| Where | What |
|-------|------|
| `include/planck/wire/following.hpp` | `wire::Following` and `wire::Verdict` |
| `rust/planck-wire/src/following.rs` | `planck_wire::Following` and `Verdict`, from 0.5.1 |
| `tests/fixtures/wire/following_cases.txt` | The cases both are tested against, one to a line |

A consumer keeps one `Following` for each venue it talks to: the history
it expects with the highest generation seen, the epoch of that generation,
and whether it allows an unmanaged venue. It hands `take()` the `VenueId`
and the epoch from every `LoginAccepted`, every feed datagram and the head
of every snapshot and replay, and acts on the verdict:

| Verdict | Rule | Meaning | What to do |
|---------|-----:|---------|------------|
| `Same` | | The start already followed | Carry on |
| `First` | 1 | Nothing was followed yet | Follow it |
| `Newer` | 5 | A later generation | Follow it. Drop what was held: take a snapshot, reconcile orders |
| `WrongHistory` | 2 | Another history, or none where one was expected | Refuse it |
| `Stale` | 3 | A generation below the highest seen | Refuse it |
| `Twin` | 4 | The generation followed, under another epoch | Refuse it, stay, and say so loudly |
| `Unmanaged` | 7 | An all-zero identity that was not allowed | Refuse it |

A refusal changes nothing in the `Following`. Rule 6 is the consumer's
part: keep the `Following` wherever anything else is kept across a
restart. Rule 8 is not in the function, because an ownership record is
not on the wire: a consumer that has one asks it first.

Two things the function does not judge. An epoch of zero names no start,
so it is never a twin. And the epochs of an unmanaged venue are not
compared, because nothing orders them and no fencing is promised there.

Who uses it so far:

| Consumer | Since | What it does with a no | With a later generation |
|----------|-------|------------------------|-------------------------|
| `feed::Receiver` | S-47 | Drops the datagram or the answer, counts it, and does not let it open a gap | Begins the stream again: stale and a snapshot where there is a recovery service |
| `planck-mdtap` | S-47 | Warns on stderr, and prints nothing of what was refused | Prints `RESTARTED:` and takes its books again |
| `planck-client` | S-48 | Logs out, sends no order, and exits with status 1 | Trades with it, and says the venue has restarted |
| `replication::Receiver` | S-50 | Hangs up and stops for good, with which of the reasons it was. Changes nothing it holds | Follows it, and writes it to its `venue.identity` before it takes a record |
| `planck-standby` | S-51 | Says which reason and what it means, and exits with status 3 | Prints `primary history=...` again, and its copy is from then on that generation's |

A standby is told to allow an unmanaged venue with `--allow-unmanaged`,
like the others. It has no `--history`: the history it expects is the one
its copy already holds, and a copy that holds none takes the first venue
it accepts, by rule 1.

## What this does not do

- **Revised: the generation orders the starts of one directory, not of a
  lineage.** A journal restored onto a replacement host and the original
  it was copied from both count on from the same number. Start the
  original twice and it outranks the replacement. The same happens after a
  promotion, if the old primary is started again while it is cut off, for
  instance by a supervisor. Only something outside the venues can say
  which start owns a history. That is an ownership record, and a consumer
  without one has the order of generations and nothing better. Whether
  `planckd` itself should refuse to open its ports without a grant from
  such a record is put off until faraday has drilled against V2: D-23.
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
- **Revised: the epoch inside `VenueId`.** It would make the identity one
  32-byte struct, and the login messages would carry the epoch twice or
  have to be laid out again. Beside it costs the same bytes on the feed
  and leaves the login messages as they are.
- **Revised: an identity that names a journal position**, by a digest of
  the journal up to the point where two copies parted. Both copies extend
  the same bytes, so it can be checked (faraday `d273787`). faraday's
  ownership record already holds that digest for each term, which is where
  it is used.

## Plan

| Step | Where | What | State |
|-----:|-------|------|-------|
| V1 | planck | `VenueId` in the wire types and both codecs, the feed header, login and recovery messages, version 5 fixtures, `planck-wire` 0.5.0 | done. Both codecs speak version 5 with the epoch beside the identity, against the same fixtures. |
| V2 | planck | The gateway, publisher, recovery service and the programs in `apps/` fill in and check the identity and the epoch, twins included. `planckd` goes on printing, in its startup identity line, the epoch it will put on the wire. faraday runs its drills against this step alone: it needs `planckd`, `planck-state-audit` and `planck-replay`, and does not wait for V4 | V2a done: the venue fills. The gateway names the venue in every `LoginAccepted`, the publisher in every datagram with the epoch beside it, and the recovery service at the head of every snapshot and replay. `planckd` takes all of it from one place, so the epoch in its startup line is the epoch on all three, and an unmanaged venue names one start on all three as well. `wire_identity_smoke.py` reads it off raw sockets. V2b under way: the venue refuses at login as rule 5 says, with `WrongVenue`, `StaleVenue` and `TwinVenue`, and warns its operator of the last two. The same script logs in against a real `planckd` to see each. The consumers' rules are one function in both codecs, `Following`, tested against one file of cases (`planck-wire` 0.5.1). The feed receiver and `planck-mdtap` keep them (S-47), and `feed_following_smoke.py` runs the tap beside a real `planckd` through a restart. `planck-client` tells the venue what it expects and judges the answer (S-48), and `client_following_smoke.py` runs it against a real `planckd` and against a venue that lets anybody in. V2 is done. |
| V3 | planck | Replication link version 2, the standby keeps the identity, `--identity` with `--replicate`, the generation committed before any port opens | V3a done: the identity store has a standby's mode and `keep()`, which writes the primary's history, generation and epoch durably and refuses another history, an earlier generation and a twin (S-49). V3b done: the link is version 2. Each end sends a 48-byte `Hello`, and the receiver judges the primary by `Following` and keeps its identity before it takes a record (S-50). V3c done: `planckd` allows `--identity` with `--replicate` and tells its standby which start it is, and `planck-standby` keeps that (S-51). `standby_identity_smoke.py` runs both through a restart, a promotion and the old venue's return. V3d done, and V3 with it: the venue judges the standby by the start its copy names. Another history and a twin are turned away, and a venue that meets a copy of a later generation of its own history tells the standby `Stale`, says `THIS VENUE HAS BEEN REPLACED` and stops (S-52). `identity_first_smoke.py` holds a start to committing its generation before any port answers. |
| V4 | maxwell, pauli, faraday | The consumers move to version 5 and follow the rules above | |

Every consumer breaks at V1 and is whole again at V4. Until then they pin
the last version 4 revision of planck.

The hot standby (R3) was built once against `562e246` and never merged. It
is parked until Gate 4H has passed, and will be rebased onto this. Its
link change then becomes link version 3.
