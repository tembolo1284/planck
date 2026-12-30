# Offline journal checkpoints

## Overview

A checkpoint is a durable baseline of the command
journals at a stopped managed venue.

It is not a serialized order book or a backup.

The checkpoint application is independent of the
matching engine and order-entry gateway.

## Capture a checkpoint

Stop the daemon cleanly and wait for it to exit.

Keep the same journal directory and instrument
catalogue.

```bash
./build/gcc-release/apps/planck-checkpoint \
    --capture \
    --journal state/paper-crypto \
    --shards 2
```

Capture requires the configured shard count.

`state/` is ignored by git. A venue's journals,
identity and checkpoints belong to the machine that
runs it, and a copy of them is a second venue with
the same history and generation (S-46).

The manifest is stored as:

```text
state/paper-crypto/venue.checkpoint
```

## Verify a checkpoint

```bash
./build/gcc-release/apps/planck-checkpoint \
    --verify \
    --journal state/paper-crypto
```

Verification uses the shard count stored in the
manifest.

Both operations take the existing exclusive venue
identity lock.

They refuse a running venue, a legacy or missing
identity, an unexpected canonical shard or an
invalid journal.

Neither operation advances the venue generation
or modifies the journals.

The directory must not be renamed or modified
by external programs while ownership is held.

## Durable publication

Capture performs the following steps:

1. Acquire exclusive offline ownership.
2. Read the committed venue identity.
3. Scan and validate each journal.
4. Synchronize journal contents.
5. Synchronize the journal directory.
6. Write a temporary checkpoint.
7. Synchronize the temporary checkpoint.
8. Publish without overwriting an earlier baseline.
9. Synchronize the directory again.

If publication reports an I/O error, its outcome
may be uncertain. Investigate rather than deleting
the existing baseline.

There is intentionally no automatic refresh.

## Restart and verification

Restart the venue using the ordinary planckd
configuration and --identity resume.

After another clean stop, run verification again.

Valid appended journal records are reported by
shard.

Full journal replay is unchanged.

## Checkpoint format

Version 1 uses a 568-byte little-endian manifest.

The manifest contains:

- Magic and format version.
- Shard count.
- Stable venue history identifier.
- Venue generation and epoch.
- Per-shard configuration fingerprint.
- Per-shard journal creation timestamp.
- Per-shard last captured journal sequence.
- Per-shard FNV-1a prefix fingerprint.
- CRC-32C manifest checksum.

Verification reads every record, including
records appended after the captured prefix.

Missing or modified captured prefixes are refused.

Different history identifiers, future generations
and mismatched same-generation epochs are refused.

Torn journal tails are refused rather than repaired.

## Limitations

A checkpoint does not guarantee retention of
records appended after its captured prefix.

It does not prove matching outcomes are correct.

FNV-1a and CRC-32C are not cryptographic
authentication mechanisms.

The checkpoint cannot detect replacement of both
a journal and its checkpoint.

It cannot protect against external writers that
ignore the ownership lock.

Save independent copies of the checkpoint and
configuration with normal backups.

## Future development

- Independent deterministic engine-state verification.
- Canonical order book state fingerprints.
- Execution report continuity checks.
- Snapshot serialization.
- Snapshot restoration.
- Accelerated deterministic replay.
- Safe journal retention and compaction.
- Cross-host fencing and coordinated failover.

No startup checkpoint enforcement, snapshot restoration,
journal compaction or cross-host fencing is implemented
in this version.

Keep the original journals.
