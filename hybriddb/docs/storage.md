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

An active table requires a caller-supplied shared/exclusive lock. The
future shared-memory owner must publish frozen arenas under synchronization
and keep them pinned until all readers release them. This module supplies
the freeze state and forward iteration. Arena allocation, queueing,
publication, flushing and reclamation require integration with that owner.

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
sparse inter-block index. Tuple serialization and MVCC remain integration
work.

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
skip them. PostgreSQL writes WAL before flushing dirty pages. Append
assigns an XID so a transaction that only writes Generic WAL participates
in synchronous commit. The physical records themselves have no XID
field. Transaction visibility and tuple-version identity need separate
integration.

The caller supplies an existing permanent relation file and holds a
relation lock that prevents truncation and replacement during reads or
writes. The recovery test uses a dedicated fixture relation to exercise
PostgreSQL file creation, truncation and deletion. Its test-only C
functions inspect physical records inside a disposable cluster.

## Integration requirements

- Register a Table Access Method once it can create and drop relation
  storage through PostgreSQL and safely write and read row records. The
  implementation needs explicit errors for unsupported callbacks.
- Connect run publication to a shared MemTable owner and tie the
  relation file lifecycle to the Table Access Method. Compaction needs
  a manifest generation that replaces several runs atomically and lets
  readers pin the previous generation.
- Tie each row version to PostgreSQL XIDs and command IDs. Vacuum must
  reclaim aborted and obsolete versions and freeze surviving XIDs before
  advancing the relation's horizon. A transaction-status check alone
  becomes invalid once the relevant status history can be discarded.
- Allocate tuple-version IDs independently of run positions. The eventual
  mapping must resolve PostgreSQL `ItemPointer` values through flush and
  compaction and survive restart. B-tree uniqueness probes use
  `SnapshotDirty` and must be able to report a conflicting transaction to
  the B-tree code even when the row is uncommitted.
- Add recovery and concurrency validation before enabling background
  compaction or synchronous indexes. Buffered secondary indexing requires
  an index scan path that merges durable pending entries in key order
  with the B-tree path. Standard B-tree scans have no pending-entry source.
- Collect equality lookup and miss statistics at the index lookup
  boundary for later Bloom filter experiments. Ordered range queries
  require a separate path from membership filtering.
