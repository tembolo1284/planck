# Managed venue identity

Planck has an opt-in startup mode for journaled paper venues. It assigns a
128-bit history ID, a monotonically increasing generation within that
history, and a nonzero random 64-bit order-entry epoch for each startup.

The durable identity record is not part of journal v3 or wire v4.

## Start a new history

Use a dedicated, empty directory on local durable storage. Create it before
launch, and make the parent directory entry durable (for example, on Linux,
with sync -f on the directory).

Never reuse an existing legacy journal.

```bash
mkdir -p state/paper-01

sync -f state/paper-01

build/gcc-release/apps/planckd \
    --listen 127.0.0.1:9000 \
    --feed 127.0.0.1:30001 \
    --retransmit 127.0.0.1:30000 \
    --huge off \
    --journal state/paper-01 \
    --durable \
    --identity create
```

After startup the log contains one line of the form:

```text
identity history=<32 hex digits> generation=1 epoch=<unsigned decimal>
```

These three are what the venue says on the wire (wire version 5). The
history and generation are the `VenueId` in every `LoginAccepted`, every
feed datagram and at the head of every snapshot and replay. The epoch is
the one beside it in each of those. A drill that wants to know which
start it is talking to can compare what it receives with this line.

Use SIGTERM for orderly shutdown.

## Resume an existing history

Restart with exactly the same journal and shard, symbol and price
settings, changing only create to resume.

```bash
build/gcc-release/apps/planckd \
    --listen 127.0.0.1:9000 \
    --feed 127.0.0.1:30001 \
    --retransmit 127.0.0.1:30000 \
    --huge off \
    --journal state/paper-01 \
    --durable \
    --identity resume
```

The history stays constant.

Generation increases and the gateway advertises the newly committed
epoch through its existing v4 login response.

Clients must treat report positions as epoch-scoped.

### Gate 3 retained report contract

The Gate 3 profile has one shard, a complete durable journal, a fixed catalog,
one order per session and enough retention for every report. In this profile
replay reproduces the acceptance and execution in positions 1 and 2 with
the same order ID, match ID, quantities, price and timestamps. The buyer
receives report 3 for the remaining quantity. An explicit cancel replays
unchanged. An open order receives a new disconnected cancellation on resume.

The new login starts a new numbering domain. Equality of positions alone
never proves continuity. This profile excludes gateway-only rejects,
retention gaps and cross-shard reordering. Compare the whole retained prefix
under verified history and refuse differences. See S-28 and S-41.

With the venue stopped, use the [offline checkpoint](checkpoints.md)
and independent state audit. The single startup command closes all sessions.
If an order was open, state, market and report fingerprints change, the
client fingerprint stays fixed and no new trade appears.

Run the native regression with both SIGTERM and SIGKILL on Linux.

    python3 -IB tests/e2e/managed_report_replay.py build/gcc-release/apps

Generation gaps are allowed: a failed startup may already have
committed its new identity.

## Ownership and refusal

Both updated journal-writing executables acquire the same nonblocking
advisory directory lock, even in the default legacy mode.

They hold it through recorder or receiver shutdown.

Legacy mode refuses managed directories and unfinished identity
publications.

Do not:

- Delete or replace the lock file.
- Use directory symlinks.
- Rename an active journal directory.
- Run older executables against a managed directory.
- Run external journal writers against a managed directory.

The lock provides local, cooperative ownership.

It does not provide cross-host fencing.

## Replication compatibility

Managed mode requires --durable. It may be used with --replicate
(wire version 5, step V3, S-51).

Replication link version 2 carries the identity (S-50), and version 1
is no longer spoken: both ends must be the same build. The venue tells
its standby which venue it is and which start, and the standby keeps it:
see "A standby's copy".

The recorder's new directory entries are synced before order entry
starts.

Legacy replication and promotion continue to work between updated
binaries without managed identity, when the standby is given
--allow-unmanaged.

## A standby's copy

Wire version 5 has a standby keep the identity of the primary it follows
(step V3 of [wire_v5.md](wire_v5.md), S-49). The identity store has a mode
for that, `IdentityMode::Standby`, and one call, `keep()`.

A store opened in that mode takes the same lock as a venue. It reads
`venue.identity` if there is one and changes nothing. A directory with no
identity is not an error: the copy follows nothing yet.

`keep()` records which start the copy follows: the history, the generation
and the epoch, exactly as the primary's own file has them. It is on the
disk before the call returns.

- The first identity is kept only in a directory that holds nothing else,
  as `--identity create` requires. Journal files with no identity are an
  unmanaged venue's, and are never made part of a history.
- After that, only a later generation of the same history replaces what is
  kept.
- The start already kept writes nothing.
- Another history, an earlier generation, and the generation kept under
  another epoch are each refused with a status of their own. A refusal
  changes nothing.

So a standby's `venue.identity` is the primary's, byte for byte, as its
journal files are. Taking over is `planckd --identity resume` on that
directory: the next generation of the same history, under a new epoch.
Legacy mode refuses the directory, as it refuses any managed one, so the
copy cannot be started as a venue with no identity.

The replication receiver calls `keep()` with what the primary says it
is, once it has judged the primary to be one to follow and before it
takes anything else from it (S-50). `planck-standby` opens its directory
in the standby's mode and gives its receiver that store (S-51).

A standby may therefore be started on any managed directory that no
process holds, a venue's own included: it is a copy of that history like
any other. Whether it may follow a given primary from there is decided by
the identity and then by the journal's contents.

## Resume validation

Resume requires all expected shard files to exist.

It rejects unexpected canonical shard files, symlinks and short headers.

The normal replay implementation checks configuration and journal
records.

A failed first startup may have created identity metadata but not all
shard files. Resume then refuses the incomplete directory.

Preserve it and investigate rather than deleting files.

## Limitations

This is not journal-content authentication.

An operator restoring or substituting older valid files can still
create an inconsistent history.

Do not manually restore, clone, truncate or adopt managed journals.

The following capabilities are not implemented here:

- Cross-host fencing.
- Authenticated journal lineage.
- Market-data generation fields.
- Coordinated managed failover.

## Integration

### Pauli

Pauli can observe epoch changes through the existing v4 order-entry
login response.

A change of epoch requires reconciliation of outstanding orders and
execution reports.

An epoch change does not establish that an order was rejected,
cancelled or never received.

### Maxwell

Maxwell still requires coordinated restart and recovery.

Do not infer a new market-data generation solely from the
order-entry epoch.

### Faraday

Faraday should block new admission until the relevant clients
have reconciled.

The startup identity log is a diagnostic, not an automatic
discovery or authorization interface.

### riskrt

The managed paper adapter binds the original approval to the venue history
and admission epoch. A later login does not rewrite that approval.

Risk reservations must not be released merely because a venue
has restarted or become unavailable.

## Testing

```bash
ctest --preset gcc-release \
    -R '^venue_identity(_smoke)?$' \
    --output-on-failure
```

The end-to-end test verifies local ownership, abrupt termination,
journal replay, stable history ID, increasing generation,
changing epochs and recovery of prior execution reports.

`standby_identity_smoke` runs `planck-standby` beside a real `planckd`
that has an identity, and `identity_first_smoke` checks that a start
commits its generation before any port answers: see
[testing.md](testing.md).

`venue_identity` runs eleven scenarios without GoogleTest. Three of them
are the standby's: what it keeps and what it refuses, files that no
history owns, and a damaged identity file. The first ends with a
promotion, a resume on the copy, and checks that it is the next
generation of the history kept.
