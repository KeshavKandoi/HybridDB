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

The main fork reserved for LSM storage holds consecutive immutable runs.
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
returning and flushes the run WAL before releasing the arena. LSM writes
require `wal_level=replica`. The transaction commit record follows
PostgreSQL's `synchronous_commit` setting. With asynchronous commit,
PostgreSQL's usual crash-loss window still applies to that commit record.

Forward sequential scans read immutable blocks and apply PostgreSQL MVCC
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

## Remaining storage contracts

- Vacuum and freezing need a safe rewrite or equivalent immutable metadata
  so old XIDs can be frozen and aborted rows removed. LSM tables retain
  their initial frozen horizon. This limits long-running experimental
  clusters and keeps PostgreSQL from discarding transaction status needed
  by surviving tuples.
- Stable IDs need efficient lookup across runs and index lifetime rules.
  B-tree uniqueness checks need `SnapshotDirty` and must report conflicting
  transactions. Attaching indexes is disabled until those contracts work.
- UPDATE, DELETE and row locks need version chains or tombstones with
  snapshot-aware reclamation. Compaction needs atomic manifest generations
  and reader pins on retired generations.
- Parallel and backward scans, Serializable isolation, logical decoding,
  external TOAST, temporary and unlogged LSM tables, ANALYZE and VACUUM
  remain unsupported. On the default 8 KiB block size, serialized tuples
  are limited to 8,096 bytes.
