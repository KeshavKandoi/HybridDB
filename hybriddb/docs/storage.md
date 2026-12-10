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
the cached fences reuse them in either scan direction. Each fetch still
interprets the tuple using its current snapshot. Index reset invalidates
the cache, and scan end frees it. The scan's relation lock excludes
vacuum rewrites and replacement. Compact inserts can extend the newest run. Existing keys and payloads
keep their offsets. Requests beyond the cached fence resolve the run
again before loading the extended block. Any future concurrent compaction will need generation
pinning or invalidation before it can rewrite or recycle those pages.
`DEBUG2` reports probe pages, manifest consultations, data-block reads
and matching records.
`EXPLAIN (ANALYZE, BUFFERS)` reports the actual buffer accesses.

Native B-tree entries store the logical IDs as PostgreSQL TIDs. Inserts
publish the LSM run before PostgreSQL synchronously maintains its indexes.
B-tree fetches apply the requested snapshot after resolving the TID.
`SnapshotDirty` reports an in-progress inserting XID so B-tree uniqueness
checks can wait and retry after commit or abort. Ordinary builds exclude
writers and use `SnapshotSelf` to include committed rows outside the
building transaction's MVCC snapshot and that transaction's own inserts.
The planner suppresses index-only scans. Bitmap scans stay disabled
through the Table AM's callback capabilities.

## Vacuum and ANALYZE

VACUUM conditionally acquires an exclusive relation lock and skips busy
relations. It freezes committed XIDs older than PostgreSQL's oldest
nonremovable XID and discards aborted tuples older than that cutoff. It
rebuilds individual data blocks in place with Generic WAL. The manifest
retains the original allocation fences, even on an empty block, so removing
aborted rows cannot reuse IDs. Vacuum flushes those rewrites before advancing
the catalog horizons and removes orphaned TIDs through native B-tree vacuum.
A crash can interrupt the page rewrites or index cleanup. Rewrites completed
before the crash stay valid, and later vacuum can remove orphaned entries.
An index lookup treats a missing record as invisible. ANALYZE samples data
pages and reports visible and dead tuple estimates.

The exclusive lock means a reader holding the relation open causes VACUUM
to skip it. Autovacuum uses the same try-lock behavior. Removed records no
longer occupy space within their data blocks. File size does not shrink
because compaction and block reuse are pending.

## Remaining storage contracts

Concurrent and parallel index builds, index-only scans, bitmap scans,
non-B-tree indexes, speculative insertion and ON CONFLICT remain disabled.
UPDATE, DELETE and row locking need version chains or tombstones with
snapshot-aware reclamation. Compaction needs publication of manifest
generations and must preserve the logical ID high-water mark. Hot-standby
reads are disabled until vacuum can publish standby snapshot-conflict
horizons. Parallel and backward sequential scans, Serializable isolation,
logical decoding, external TOAST, and temporary and unlogged LSM tables
remain unsupported. The maximum serialized tuple is 8,096 bytes on an
8 KiB page. LSM insertion and vacuum require `wal_level=replica`.


## Compact WAL-logged tail pages

`SET lsm.compact_inserts = on` opts a session into compact single-record
publication. The default uses the Phase 5 synchronous run path. If the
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

## Buffered-write and compaction prerequisites

The staging arena remains transient. Compact tail pages accumulate
records across transactions in PostgreSQL's buffer manager. They
are already sorted by logical TID and are directly readable using
native B-tree indexes. There is no relation-specific active shared
skip list, frozen generation, flush queue or LSM background worker.

A future generation directory needs a WAL-managed root and a logical
allocation high-water mark independent of physical run addresses.
A flusher could write replacement extents that readers cannot yet
reach, then publish the new root after all constituent WAL records
have been inserted. Readers need to pin the directory version they
resolve through. The old root remains authoritative if a crash
interrupts the build before publication. After publication, readers
with the old root still need its pages, and reclamation must wait
for those readers and the required checkpoint state.

The persistent tail can serve as the recovery source for any future
active MemTable mirroring its contents. Switching readers from that
tail to a flushed generation requires an atomic routing change that
preserves the original XID, command ID and logical TID. Vacuum must
account for every reachable generation before advancing transaction
horizons. This protocol requires a new directory and explicit reader
lifetime tracking. Neither is part of compact tail mode.
