# LSM storage design

The kernel storage code lives under `src/backend/access/lsm`, built
through the PostgreSQL GNU Make and Meson source lists.

```mermaid
flowchart LR
    M[Bounded MemTable] --> F[Sorted iteration after freeze]
    F --> B[Immutable data block builder]
    B --> S[WAL-backed sorted runs]
    I[Native B-tree] -. proposed .-> T[Stable tuple-version lookup]
    T -. proposed .-> S
```

## MemTable

The MemTable uses an arena-backed skip list ordered by an unsigned 64-bit
storage key. Repeated application values are ordinary record payloads. A
duplicate storage key is rejected. Records are copied into the arena.
Links are 32-bit offsets from the arena base, allowing the same arena to
be mapped at different addresses. The caller supplies the total capacity
and storage alignment. Insertion reports a full arena before changing any
links or copying record data. Promotions use PostgreSQL's seeded PRNG at
probability 1/4.

The current write path uses synchronous staging. PostgreSQL's named dynamic
shared memory registry owns sixteen reusable arenas, each with an exclusive
LWLock. The database, tablespace and physical relation number select the
shard. A write pins the arena through its lock, resets it for the operation,
and freezes it before building sorted data blocks. Each arena has a 256 KiB
cap and uses the smaller of that cap and the session's `work_mem`. Full arenas
flush synchronously, and writers that map to a busy shard wait for its lock.
An error or cancellation releases locks through PostgreSQL cleanup. A new
owner resets the arena before use. Truncation and file replacement change
the physical relation identity and carry no staged records into the new file.

Readers scan published runs. They never retain an arena reference, so the
synchronous path needs neither a separate reader pin count nor a flush
queue. Per-relation active and frozen generations serving concurrent
readers would require both.

## Immutable data blocks

Format version 1 uses a 20-byte big-endian header:

| Field | Bytes |
| --- | ---: |
| Magic `LSMB` | 4 |
| Version | 4 |
| Encoded block size | 4 |
| Record count | 4 |
| CRC-32C | 4 |

The directory follows the header, with one 8-byte key and one 4-byte
record offset per entry. Payloads are packed from the end of the block
toward the directory. A payload's length comes from its offset and that
of the preceding entry, using the block size for the first entry. The
builder checks capacity and increasing keys. Sealing zeros unused space
and checksums the header, directory, gap and payloads, omitting the CRC
field. A reader validates the layout and CRC before exposing a view.
A validated block supports binary-search lower bounds and constant-time
access by ordinal.

The codec accepts blocks no larger than PostgreSQL's `BLCKSZ`. It treats
record bytes as opaque. The run layer supplies relation identity and the
sparse inter-block index.

## WAL-managed runs

The main fork reserved for LSM storage holds consecutive sorted runs.
Each run has a manifest page and one to three data pages. The manifest's
physical block number identifies the run within its relation file. Each
page carries the format version, relation OID, manifest block number,
ordinal and CRC-32C. The manifest stores the first and last key in each
data block. Point lookup binary-searches these fences and then the selected
block's directory.

Writers reserve consecutive buffers under the relation extension lock.
One Generic WAL record registers all page images, with the manifest
registered last for redo. The primary releases the manifest's buffer lock
after releasing the data buffers. Recovery can leave zero-filled pages
from an interrupted extension. Those pages have no manifest and scans
skip them. PostgreSQL writes WAL before flushing dirty pages. Appends
participate in the writer's synchronous commit. A multi-insert can emit
multiple run records. PostgreSQL's commit record determines SQL visibility
for the whole transaction, even if it aborts after some runs publish.

## SQL tuples and visibility

The built-in `lsm` access method stores a versioned record containing the
inserting XID, command ID and serialized PostgreSQL tuple. The PostgreSQL
tuple layout supplies datum representation and executor slot materialization.
Row bytes are written to sorted run pages in the LSM relation's main fork.
The insert callback publishes the data into WAL-managed buffers before
returning. Generic WAL copies the data and manifest into permanent
buffers and sets their page LSNs. The arena can then be reused because
the buffers and WAL record own the bytes. LSM writes require
`wal_level=replica`. PostgreSQL's buffer manager flushes WAL before
writing data pages, and synchronous commit flushes through the commit
record, including the preceding LSM and index WAL. Asynchronous commit
retains PostgreSQL's usual crash-loss window. Vacuum's separate flush
before advancing transaction horizons is unchanged.

Forward sequential scans read validated block images and apply PostgreSQL MVCC
snapshot checks. The current transaction sees its earlier commands. Other
transactions see a record only if its XID committed and the snapshot allows
it. Aborted records can remain physically present and are invisible to SQL.

The monotonic storage key is a logical tuple-version ID. It is encoded as a
PostgreSQL `ItemPointer` for `ctid`. Writers serialize key allocation and
continue from the final published key. A new physical relation starts a
new identity lifetime. Compaction must retain the allocation high-water
mark even when it discards the newest record.

The caller supplies an existing permanent relation file and holds a
relation lock that prevents truncation and replacement during reads or
writes. The recovery test uses a dedicated fixture relation to exercise
PostgreSQL file creation, truncation and deletion. Its test-only C
functions inspect physical records inside a disposable cluster.

## Logical lookup and B-tree access

The relation's allocated key ranges are monotonically ordered. Every run
page points to its manifest, so lookup can bisect physical block numbers,
compare manifest fences, and narrow to one candidate data block. The
block's directory then binary-searches the key. This takes logarithmic
manifest probes on ordinary append histories, plus probes to skip any
zero-filled extension gaps. An index fetch retains one manifest and one
validated block image, with no retained buffer pin. Adjacent TIDs within
the cached fences reuse them in either scan direction. Each index scan
also caches the last validated immutable directory page for additional
run lookups. The cache matches physical locator and generation, uses no
buffer pins, and is reset at rescan. Each fetch still
interprets the tuple using its current snapshot. Index reset invalidates
the cache, and scan end frees it. Non-MVCC probes and probes in a
transaction with an assigned XID refresh the cached data block so they
can see new mutation metadata. The scan's relation lock excludes vacuum
rewrites and replacement. Compact inserts can extend the newest run. Existing keys and payloads
keep their offsets. Requests beyond the cached fence resolve the run
again before loading the extended block. Any future concurrent compaction will need generation
pinning or invalidation before it can rewrite or recycle those pages.
`DEBUG2` reports probe pages, manifest consultations, data-block reads
and matching records.
`EXPLAIN (ANALYZE, BUFFERS)` reports the actual buffer accesses.

Native B-tree entries store the logical IDs as PostgreSQL TIDs. Inserts
publish the LSM run before PostgreSQL synchronously maintains its indexes.
B-tree fetches apply the requested snapshot after resolving the TID.
`SnapshotDirty` reports in-progress inserting and retiring XIDs so
B-tree uniqueness can wait and retry after commit or abort. Ordinary
builds exclude writers, retain recently dead versions needed by existing
snapshots, and use `SnapshotSelf` to identify the entries that participate
in uniqueness checks.
The planner suppresses index-only scans. Bitmap scans stay disabled
through the Table AM's callback capabilities.

## UPDATE, DELETE and logical row locks

Existing insert records keep their original representation. A retiring
transaction writes its XID and command ID into the serialized tuple
header, using the same block and key. The outer record retains the
insertion command ID. DELETE leaves a self-link. UPDATE appends a new
logical tuple version and links the old version to it. A successor
record stores the original row's logical ID after its payload. The lock
identity stays stable after compaction and reclamation of the original
version. All row payloads remain in LSM storage.

Each metadata change refreshes the checksum and uses Generic WAL under
the same staging lock that guards append. PostgreSQL can log a compact
delta or a checkpoint-required full-page image. PostgreSQL's transaction
status determines whether a retirement took effect. Aborting the
transaction makes its successor invisible and leaves the old version
visible. The same rules apply to savepoints and crash recovery.
PostgreSQL maintains every native B-tree entry for the new version
before commit. Old entries continue to resolve their own versions for
older snapshots.

Lock tags contain the database, relation and original logical row ID.
The lock manager supplies the four row-lock strengths, NOWAIT,
SKIP LOCKED, deadlock detection and automatic transaction and
subtransaction cleanup. Non-key updates use the lock strength compatible
with FOR KEY SHARE. Changing a unique key or deleting takes the
exclusive row-lock strength. At Read Committed, the executor can
follow a committed successor and recheck its predicates. A concurrent
update at Repeatable Read produces PostgreSQL's serialization failure.
Locks are heavyweight and visible as `lsmrow` in `pg_locks`. Bulk
updates and deletes can exhaust shared lock memory because each locked
row uses a lock-table entry through transaction end.

## MERGE and speculative insertion

MERGE uses the ordinary LSM insert, update and delete callbacks and
native B-tree maintenance. ON CONFLICT uses PostgreSQL's speculative
insertion lock and an LSM tuple whose serialized header initially
carries the token. Ordinary snapshots skip unresolved speculative
tuples. SnapshotDirty exposes the token to the B-tree uniqueness
check while the inserting transaction is active.

Completion WAL-logs a block edit before the executor wakes waiters.
Success restores the ordinary self-link. Cancellation changes the
record version to a tombstone that no SQL snapshot can see, even
if the inserting transaction later commits. VACUUM and compaction
discard those canceled attempts without reusing logical TIDs.

## Vacuum and ANALYZE

VACUUM conditionally acquires an exclusive relation lock and skips busy
relations. It freezes committed XIDs older than PostgreSQL's oldest
nonremovable XID. It discards sufficiently old aborted inserts and
committed supersessions or deletes, and clears sufficiently old aborted
mutation markers. It rebuilds changed data blocks in place with Generic
WAL. B-tree cleanup uses a bounded survivor map built during the same
scan, with a physical lookup
fallback when the maintenance memory budget is reached. The manifest
retains the original allocation fences, even on an empty block, so removing
aborted rows cannot reuse IDs. Vacuum flushes those rewrites before advancing
the catalog horizons and removes orphaned TIDs through native B-tree vacuum.
A crash can interrupt the page rewrites or index cleanup. Rewrites completed
before the crash stay valid, and later vacuum can remove orphaned entries.
An index lookup treats a missing record as invisible. ANALYZE samples data
pages and reports visible and dead tuple estimates.

The exclusive lock means a reader holding the relation open causes VACUUM
to skip it. Autovacuum uses the same try-lock behavior. Removed records no
longer occupy space within their data blocks. Manual compaction can
return file space to the operating system.

## Remaining storage contracts

Concurrent and parallel index builds, index-only scans, bitmap scans,
non-B-tree indexes and updates that move rows between partitions remain unsupported.
Hot-standby
reads are disabled until vacuum can publish standby snapshot-conflict
horizons. Parallel and backward sequential scans, Serializable isolation,
logical decoding, external TOAST, and temporary and unlogged LSM tables
remain unsupported. The maximum serialized tuple is 8,096 bytes on an
8 KiB page, with eight fewer bytes available for successor versions.
LSM writes and vacuum require `wal_level=replica`.


## Compact WAL-logged tail pages

`SET lsm.compact_inserts = on` opts a session into compact single-record
publication. The default uses the synchronous run path. If the
last run has one data block with sufficient space, a writer extends
its sorted directory and fence in place. Full tails, multi-block runs
and multi-record batches use ordinary run publication. Both modes use
the same on-disk format and can access the same relation.

Generic WAL records changes to the permanent manifest and data
buffers in one record, with the data page registered first. The
WAL block references carry the physical relation locator. The
directory stores TIDs and offsets, and the protected record stores
the format version, inserting XID, command ID and serialized tuple.
The record contains checksummed page deltas on ordinary appends.
First-change full-page images and checksums still use PostgreSQL's
normal rules. Index maintenance remains synchronous after publication.

There is no volatile-only copy of an acknowledged row. Buffer writes
obey the page LSN and WAL-before-data, so PostgreSQL can recycle WAL
after the pertinent checkpoint has written the changed pages. Replay
uses page LSNs and the existing Generic WAL redo routine. It does not
allocate logical IDs or reinsert rows a second time. MVCC still uses
the transaction status of the original inserter. Vacuum can reclaim
and freeze packed tuples through the existing rewrite path, and
truncate/drop use PostgreSQL's physical relation lifecycle.

## Transactional compaction and the generation directory

`SELECT lsm_compact('table_name')` runs a manual whole-relation rewrite and
returns the new generation number. It requires ownership, a writable
primary, and an exclusive relation lock held through transaction end.
It streams logically ordered runs into dense replacement blocks, removes
versions with known-aborted insertions and versions retired by globally
removable committed transactions. It retains the bytes and logical TID
of surviving tuples. The preexisting frozen XID and MultiXact catalog
horizons carry forward. B-tree indexes still reference the same TIDs.

The replacement main fork has four regions in order:

1. A generation root at block zero.
2. The compacted data runs.
3. Checksummed directory pages containing logical fences and physical
   manifest/block references.
4. An ordinary append-ordered suffix used for later inserts.

The root stores the format version, relation OID, physical file number,
current and preceding generation IDs, region boundaries, entry count,
and the logical TID high-water mark. The mark survives compaction even
when no tuples survive. A point lookup within the directory's coverage
binary-searches the directory pages and entries. A later key uses the
existing physical bisection on the suffix. The relation cache holds only
the immutable root and its locator. The scan-local cache retains a
validated data block, with the usual per-tuple MVCC checks.

PostgreSQL creates and WAL-logs the replacement file inside the
transaction. The compactor writes all data and directory pages before
writing the root. The transaction's catalog update to the physical
file number becomes authoritative at commit. An abort or a crash
before commit retains the old authoritative file. PostgreSQL retires
the old file at commit and reclaims its space through the storage
manager and checkpoint lifecycle. Compaction temporarily needs room
for both files. A transaction that runs abort cleanup removes its
replacement. A server crash before abort cleanup can leave an
unreferenced replacement file, which the directory never exposes as
live storage. A cleanup protocol needs durable rewrite ownership keyed
by database, tablespace, relation file and creating transaction, with
replay-aware retirement and abort processing. A catalog lookup alone
cannot prove that cleanup is safe. Automatic cleanup and a per-block
free list remain unimplemented.

Physical lifetime and SQL visibility are separate. A transaction that
has opened the table holds a relation lock and can finish reading the
old file before the compactor proceeds. A transaction with an older
snapshot that opens the table after the rewrite uses the replacement
file and still evaluates the original tuple XIDs and command IDs.
Storage replacement also invalidates cached locations. VACUUM and
ANALYZE route around directory pages and ordinary table scans skip them.

## Remaining online storage work

Compaction is caller-triggered and exclusive. There are no LSM background
workers, shared active or frozen MemTable generations, flush queues,
or online extent reuse. The persistent tail remains the durable source
for newly inserted records, and PostgreSQL can checkpoint it directly.

Online work needs versioned directory handles with reader pins independent
of SQL snapshots, plus a way to route inserts and point lookups during a
generation switch. Reclamation will need to wait for readers that retained
the retired directory and for the required checkpoint state. A shared
skip-list mirror should be tested against the durable tail before accepting
its extra memory and publication cost.
