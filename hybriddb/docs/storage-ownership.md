# Durable compaction reservations

Manual LSM compaction acquires an exclusive relation lock, chooses a
replacement locator, and writes a checksummed ownership reservation in
`$PGDATA/pg_lsm` before calling the Table AM to create the replacement.
The file name encodes tablespace OID, database OID, and replacement
relfilenumber. Its versioned payload includes the relation OID, source
and replacement locators, both generation numbers, and the full
creating and top-level transaction IDs.

The backend creates the record exclusively, syncs the file and its
directory, then proceeds with ordinary PostgreSQL storage creation and
WAL. A crash can leave a partial record, which still reserves the
locator. The regular permanent and unlogged relfilenumber allocator
checks for the reservation alongside the main fork. Temporary fork
names have a separate namespace. The physical copy and transactional
catalog publication protocols remain unchanged.

The durable reservation survives local checkpoints, crashes and WAL
recycling. After syncing it, the backend enrolls the replacement in
PostgreSQL's native abort-delete list before calling the Table AM. This
lets a WAL-logged abort name the replacement even if cancellation
arrives before file creation. The list is private backend memory until
transaction completion or preparation. An immediate shutdown before
either can leave only the durable reservation. Older orphan files
without a reservation remain unidentified.

## Reconciliation contract

The registry persists reservations, exact abort evidence and successful
publication evidence. Native abort WAL yields an `.aborted` copy of the
checksummed reservation when the replacement locator and full creating
transaction ID match. Successful commit WAL carries the full reservation
for each surviving replacement and produces a `.published` copy.

Publication candidates come from the abort-delete list, which identifies
replacements created in the committing transaction and its surviving
subtransactions. The commit-delete list must contain the source and must
omit the replacement. This excludes a replacement superseded or dropped
in the same transaction. COMMIT PREPARED uses the two pending-delete lists
already serialized in the prepare state.

A checkpoint waits until commit WAL and publication evidence are durable.
Redo reconstructs missing or partial publication files from commit WAL.
`test-rewrite-outcome`, `test-rewrite-backup` and `test-rewrite-pitr`
cover transaction completion, crash replay, WAL recycling, physical
backup and recovery targets on both sides of the commit.

The commit-delete list also supplies exact obsolescence evidence for
replacements created by the same committing transaction tree. When the
locator, creator and top-level full transaction ID match, commit and
commit redo persist an `.obsolete` copy before native file deletion.
This covers superseded replacements and replacements dropped in the same
transaction. Later drops preserve the historical publication outcome.

Superusers can inspect reservations in the current database with
`SELECT status, count(*) FROM lsm_rewrite_reservations() GROUP BY status`.
Matching sidecars yield `published`, `aborted`, or `obsolete`. A
validated two-phase entry yields `prepared` and an in-progress
transaction yields `active`. A truncated, malformed, or conflicting
record yields `ambiguous`. Completion status derived only from recent
transaction state is reported with an `unresolved_` prefix. Old
transaction IDs outside the retained status horizon remain unresolved.
Recovery observations are reported as `recovery` until promotion.
The results are diagnostic observations and may change during a scan.

All reservations are retained. Crash reconciliation supplies durable
evidence for eligible reservations. Physical reclamation retains an
allocator tombstone until a release protocol can prove locator reuse
safe.

## Crash reconciliation

A superuser on a writable primary can call
`lsm_rewrite_reconcile(tablespace, relfilenumber)` for one reservation
in the current database. The operation conditionally locks the original
relation exclusively. It requires the recorded source locator to remain
current and the replacement to have no reverse catalog mapping. It
checks the reservation and outcome sidecars, excludes prepared and
active owners, and requires both full transaction IDs to remain within
the retained transaction-status range. A committed creator or parent,
uncertain ownership, a changed source, or a missing source causes the
operation to decline.

The proof is written as `SMGR/REWRITE_ABANDON` with the exact ownership
record. The primary holds the checkpoint-start interlock from WAL
insertion through WAL flush and sidecar synchronization. Redo checks
the payload and checksum, advances the minimum recovery point, restores
the reservation if needed, and reconstructs the `.abandoned` sidecar.
The existing sidecar writer accepts exact matches and matching partial
prefixes. An already reconciled locator is skipped on subsequent calls.

The proof retains the allocator exclusion and does not unlink files.
Retirement needs its own record and checkpoint/replay boundary, plus
durable unlink of all forks and segments before allocator exclusion can
be lifted. Reconciliation cannot recover ownership whose transaction
status has already aged out.

## Physical reclamation

On a writable primary a superuser can call
`lsm_rewrite_reclaim(tablespace, relfilenumber)` for an aborted,
obsolete, or abandoned replacement in the current database's
`pg_default` tablespace. The backend conditionally locks the source
relation OID, requires an unambiguous checksummed outcome for the exact
replacement, rejects active or prepared ownership, and rechecks that
the replacement has no reverse catalog mapping. The session protects
the current database from DROP DATABASE. Other tablespaces remain
outside the administrative cleanup path.

The primary flushes `SMGR/REWRITE_RECLAIM` before it syncs a matching
`.reclaiming` intent and unlinks storage. The checkpoint-start interlock
spans WAL insertion through cleanup and completion. PostgreSQL's
immediate storage-manager unlink discards buffers and invalidates
cached storage handles. An exact fork-and-segment scan removes stragglers
beyond gaps, and directory fsync makes the unlinks durable. The final
`.reclaimed` marker is installed by durable rename. Redo validates the
same ownership and outcome evidence and repeats cleanup idempotently.
If an I/O error ends cleanup after durable intent, the administrator can
retry the same locator even after a later checkpoint.

The original reservation stays as a tombstone after reclamation. The
allocator still excludes the locator. A backup can contain a sidecar
from a newer allocation while replaying an older owner's WAL. Safe
release requires distinguishing those incarnations through backup,
redo and checkpoint horizons. Automatic reclamation and allocator
release remain disabled.

## Durable retirement evidence

New reclamation records use `SMGR/REWRITE_RECLAIM_PROVEN`, with the
exact checksummed ownership record and a one-based outcome code for
abort, obsolescence, or abandonment. Redo can restore missing matching
outcome evidence. A conflicting record or publication marker prevents
unlink. Legacy `REWRITE_RECLAIM` records still use their sidecar for
authorization.

`lsm_rewrite_retire(tablespace, relfilenumber)` records completion for
an exact reclaimed owner in `pg_default`. The operation conditionally
locks the relation OID, checks the reclamation markers, and verifies
that the locator has no catalog mapping. It flushes
`SMGR/REWRITE_RETIRE` and synchronizes the matching `.retired` marker
under the checkpoint-start interlock. Redo validates the original
ownership and reclamation evidence before rebuilding the marker.
Retirement is idempotent and continues to reserve the locator.

Destructive reclamation WAL still requires the locator's exact reservation.
If a different reservation is present, reclamation replay halts before its unlink.
Before reuse can be enabled, redo needs an owner-specific history and
a rule for replaying the old owner's physical actions against the
correct incarnation, including when a backup carries newer metadata.

## Owner-qualified metadata replay

`pg_lsm_history` stores immutable metadata under the locator and the
hex encoding of the complete checksummed ownership record. Full creator
identity, source and replacement, and generation fields all participate
in the key. Reads compare the complete record, so replay does not rank
owners by numeric XID, LSN, or generation across timelines.

Metadata replay diverts a conflicting older reservation, publication,
abandonment, or retirement to history only if exact retirement history
exists for the older owner and exact reservation history exists for the
locator's current sidecar. Native completion WAL can find that historical
owner by the completing full XID tree and write its abort or obsolete
evidence to history. Other conflicts fail closed through the existing
ownership checks. The allocator still exclusively uses the canonical
locator reservation under `pg_lsm`.

These rules do not authorize destructive redo across conflicting owners.
Reclamation still requires the canonical reservation to match exactly.
Native create and transaction-delete WAL still operate on physical
locators. A release protocol must account for their ordered physical
effects, including ordinary PostgreSQL allocation and newer files
copied into a physical backup. History remains durable without automatic
pruning until that protocol establishes a replay and backup horizon.

## Physical replay boundaries

Native `SMGR/CREATE` is idempotent and can encounter an existing file
from the physical backup. Page redo uses block references, full-page
images, and page LSN checks in
`XLogReadBufferForRedoExtended()`. Transaction completion redo
flushes WAL before native `DropRelationFiles()` removes storage and
invalidates buffers and storage handles. Those operations remain in
WAL order. A metadata sidecar copied by the backup does not replace
that sequence or decide whether heap, B-tree, or LSM page redo runs.

For a historical owner with a conflicting canonical sidecar, startup
tracks the exact reservation observed in WAL, its main-fork create,
and a native commit or abort delete matching the full creator XID
tree. A subsequent main-fork create or a truncate after deletion
invalidates that proof. Historical reclamation can finish without
unlinking only when all those boundaries were replayed and the
database directory contains no matching fork or segment. It syncs
the directory and records completion in owner history. Missing proof
or any remaining matching file stops reclamation redo. The older
native delete still runs in chronological order. No generic page WAL
format or LSN comparison across timelines is introduced.

This restricted path does not authorize allocator release. Backups
may have captured newer physical pages that an older native delete
can remove. Releases for ordinary heap and LSM must establish how
native allocation, file initialization, page images, and deletion
reconstruct each owner at every supported recovery target before that
ambiguity can be allowed in production.

## Reservation WAL

After syncing the local sidecar, the backend logs a
`SMGR/REWRITE_RESERVE` record before it creates storage. The payload is
the versioned ownership record, including its CRC. A checkpoint may
pass the WAL record because the sidecar is already durable locally.
During restore, records at or after the backup redo boundary reconstruct
sidecars that the file copy missed. Redo accepts an absent file, an exact
match, or a matching partial prefix. It stops on conflicting ownership
and never unlinks relation storage. This is a new WAL record type that
requires the updated binary for replay.

The reserve record establishes ownership. Abort evidence comes from
native abort WAL and publication evidence comes from commit WAL.
Allocator release requires a separate retirement protocol. PITR across
locator reuse still needs validation.
