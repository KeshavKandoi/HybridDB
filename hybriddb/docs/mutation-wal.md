# Compact mutation storage design

## Mutation WAL

Native CRUD forced an 8 KiB image on every block rewrite. Compact mutation keeps
the page header and uses Generic WAL byte-range deltas for an existing
run-data page. A retirement changes the tuple header, the record version
when necessary, and the two checksums. Tuple payloads retain their
existing positions. VACUUM uses the same WAL path for freezing, aborted
marker cleanup, and record removal. Repacking survivors can move bytes
and produce larger deltas.

PostgreSQL still includes full-page images when its checkpoint rules
require them. Generic WAL sets the page LSN and applies deltas only
when redo is needed. PostgreSQL retains WAL-before-data ordering and
the disk page checksum. The tuple's retiring transaction status governs
visibility after replay. Aborted updates leave the old version visible
and their successor invisible.

Mutation callbacks reuse the run already located for lock selection and
acquisition. The retirement step reloads block contents under the
staging lock so a concurrent update to another tuple on that block
or an append to the tail cannot be overwritten. The relation lock
keeps the physical run and its allocated TID fences valid.

## VACUUM index cleanup

Native CRUD performed a physical lookup for every index entry, including
live entries. With three indexes this repeatedly performed manifest
or directory searches and run-data verification. Compact mutation records
surviving logical TIDs in PostgreSQL's radix-tree-backed TidStore
during the physical scan. The logical TIDs arrive in block and offset
order. Each B-tree bulk-delete callback checks membership in the same
map. The map includes physically retained versions regardless of
whether they are visible to the current snapshot. Absence also covers
entries left behind by interrupted vacuum, compaction, or a previous
VACUUM with INDEX_CLEANUP OFF.

The map is subject to maintenance_work_mem or autovacuum_work_mem.
The memory check occurs after adding one logical block. If the threshold
is reached, VACUUM discards the map and uses the original physical
membership test. Block rewrites are flushed before index cleanup or
catalog horizon advancement. VACUUM VERBOSE reports reclaimed versions
and separate table and index cleanup times.

## Rewrite ownership and free space

Manual compaction still uses PostgreSQL's transactional relfilenumber
replacement. Ordinary abort and cancellation use pending-delete cleanup.
A crash can lose that in-memory abort list after the replacement file
has reached disk or WAL. A missing catalog entry by itself cannot
authorize unlink. WAL CREATE lacks durable rewrite ownership and WAL
containing CREATE may have been recycled by the time the next startup
needs to identify an abandoned rewrite.

Safe orphan cleanup needs a durable rewrite registry that survives
checkpoints and replay. It must bind the database and tablespace,
source and replacement locators and generations, and full creating XID.
Cleanup needs a protocol that fences locator reuse, coordinates with
tablespace removal, and durably completes unlink before dropping
ownership. The current implementation retains stranded files.

A [local registry](storage-ownership.md) now reserves ownership before
file creation and keeps the reservation through checkpointing. A future
reconciler must match the reservation to the creating transaction's durable
outcome before any file could be unlinked. Committed publications would
retire only the prior generation. For interrupted or ambiguous states,
the registry must keep the replacement locator reserved until cleanup
has finished or ownership can be verified again. It must also cover
catalog changes that replace or drop the table, including TRUNCATE.

Internal page reuse needs an allocation format independent of the
append-ordered suffix, plus reader lifetime protection for cached block
locations. Logical TIDs remain monotonic. Physical reuse is deferred.

## Row locks and statistics

Logical row locks continue using PostgreSQL heavyweight locks. Capacity
depends on shared lock-table sizing and on concurrent transactions.
Moving lock ownership into tuple metadata would require a compatible
MultiXact, savepoint, version-chain and recovery design.

Use EXPLAIN (ANALYZE, WAL, BUFFERS) for per-statement WAL and full-page
images, pg_stat_wal for server totals, DEBUG2 for LSM lookup probes,
VACUUM VERBOSE for cleanup times, and pg_locks and pg_stat_activity
for live row lock waits. The benchmark records elapsed compaction and
checkpoint time and resource use. Persistent per-LSM counters for WAL,
orphan activity, and cumulative lock wait and pressure are pending.
