# HybridDB development

The durable tail and native indexes remain authoritative. The current
indexed read path caches one verified directory page per scan to reduce
repeated probing during duplicate-key and ordered index scans. The
cache contains run metadata and uses no buffer pins. See the
[storage design](docs/storage.md).

The existing generation recovery test reproduces files stranded before
compaction commit while preserving the live relation. Asynchronous
publication remains gated on durable rewrite ownership. The registry
must survive checkpoint and replay, bind full transaction and locator
identity before storage creation, and reserve replacement locators
until unlink is durable. See the [reclamation design](docs/mutation-wal.md#rewrite-ownership-and-free-space).

## Validate a local build

```sh
HYBRIDDB_ASSERTIONS=1 hybriddb/scripts/build modified
docker run --rm --network none --platform linux/arm64 --cpus 4 --memory 4g \
  --shm-size 512m -v "$PWD:/repo:ro" hybriddb-modified:assert bash -ec '
    make -s -C src/test/modules/injection_points install
    for test in test-storage test-lsm-async test-lsm-background-compaction test-lsm-pending-worker test-lsm-pending test-rewrite-backup test-rewrite-outcome test-rewrite-pitr test-lsm-upsert test-lsm-merge test-lsm-bloom test-lsm-shared-tail test-run-recovery test-lsm-sql test-lsm-btree test-lsm-btree-batch test-lsm-pending-btree test-lsm-tail test-lsm-generation test-lsm-crud; do
        /repo/hybriddb/scripts/"$test"
    done
    make -s -j4 check-world
  '
```

## Reproduce historical mutation measurements

```sh
hybriddb/scripts/build baseline
HYBRIDDB_BUILD_REVISION=7f1ab71446 HYBRIDDB_BUILD_IMAGE=hybriddb-modified:native-crud \
  hybriddb/scripts/build modified
HYBRIDDB_BUILD_REVISION=b345f5e1b7 HYBRIDDB_BUILD_IMAGE=hybriddb-modified:compact-mutation \
  hybriddb/scripts/build modified
hybriddb/scripts/benchmark-mutations
```

The matrix log names each raw case directory. Run
`/repo/hybriddb/scripts/profile-lsm-mutations` in each LSM container
for the standalone DELETE WAL and VACUUM profile. Set `MEASURE_LARGE=1`
to include the row-lock capacity probe.

For the earlier read-path comparison, build the report's source revision
with `HYBRIDDB_BUILD_REVISION` and select its tag with
`HYBRIDDB_MODIFIED_IMAGE` in scratch mode. The indexed range and WAL
profile runs against the optimized image.

```sh
docker run --pull=never --rm --network none --platform linux/arm64 \
  -v "$PWD:/repo:ro" hybriddb-modified:local /repo/hybriddb/scripts/profile-lsm
HYBRIDDB_INSERT_ONLY=1 HYBRIDDB_WARMUP=1 hybriddb/scripts/benchmark baseline 10000 5 4
HYBRIDDB_INSERT_ONLY=1 HYBRIDDB_WARMUP=1 hybriddb/scripts/benchmark modified 10000 5 4
```

Use `HYBRIDDB_REPORT_WAL_STATS=1` with `range insert` for the isolated
range and sequential-insert comparison. Set `HYBRIDDB_COMPACT_INSERTS=1`
for the compact-tail variant. The stop script removes the project's
containers and network and preserves its named data volumes.

## Core benchmark matrix

Build the baseline and modified release images with `hybriddb/scripts/build`,
then run `hybriddb/scripts/benchmark-core`. It uses fresh clusters, identical
durability settings and container limits, and alternates engine order.
It runs three rounds at 10,000, 100,000, 500,000 and 1,000,000 rows.
Specify row counts as arguments to select cases. Set
`HYBRIDDB_BENCH_SECONDS`, `HYBRIDDB_BENCH_CLIENTS` and
`HYBRIDDB_BENCH_ROUNDS` to adjust the run. It records timings, latency
percentiles, WAL, container CPU and peak memory, relation sizes, and
throughput including final VACUUM and checkpoint. The LSM maintenance
interval includes manual compaction. The one-round 10,000-row smoke
verified both engine paths and metric generation. The full matrix
remains outstanding.

Three paired 100,000-row COPY trials used identical assertion builds
except for monotonic MemTable insertion. Both builds used compact
inserts, the same indexes and durability settings, and the same
container limits. Median throughput was 150,951 rows/s before and
156,716 rows/s after, about 3.8% higher. One of the three pairs favored
the earlier implementation. Each run generated 48,793,240 WAL bytes.
This measures indexed bulk COPY and does not establish a general SQL
throughput gain.

## Indexed read validation

The assertion build passed all HybridDB suites and PostgreSQL
`check-world` (229 core SQL and 131 isolation tests). The recovery
TAP tests `013_crash_restart.pl` and `021_row_visibility.pl` passed
28 assertions. The native secondary B-tree regression returned
1,290 rows matching heap and consulted five directory pages.
See [the read benchmark](results/indexed-duplicate-reads.md) for three
matched trials and the default and forced-execution plans.

Durable rewrite reconciliation remains open. The shared cache and
transaction-local Bloom path proceed against existing durable storage
and synchronous native indexes.

## Durable compaction reservations

Compaction now persists ownership before replacement creation and the
regular relfilenumber allocator excludes reserved names. The reservation
record and its directory are synced before the initial storage WAL.
See [storage ownership](docs/storage-ownership.md).

The kernel change is in `catalog/storage.c`, `catalog/catalog.c`,
`utils/cache/relcache.c`, `access/lsm/lsmam.c` and the corresponding
storage and relcache headers. The compaction lifecycle test covers the
reservation ordering in addition to its existing publication checks.
Use the assertion-enabled validation command above to reproduce it.
All seven HybridDB suites, `check-world`, and upstream recovery TAP
013 and 021 passed. The durable reservation survived WAL recycling.
See [storage recovery results](results/storage-recovery.md).

The next unfinished task is a reconciler with durable per-rewrite
transaction outcomes. Until it
can authorize unlink and retire ownership safely, reservations and
unreachable files remain in place.

### Early rewrite abort enrollment

Starting from `3546737f2c`, `catalog/storage.c` enrolls a checksummed
reservation in the native abort-delete list before storage creation.
`test-lsm-generation` cancels at the reservation and run publication
injection points, compares the abort sidecar with its reservation, and
checks the original locator and rows. A postmaster crash before native
completion WAL can still leave a reservation without outcome evidence.

The ARM64 assertion build passed the 13 HybridDB scripts available at that revision
and PostgreSQL `check-world` (229 core SQL and 131 isolation tests).
Upstream recovery TAP 013 and 021 passed all 28 assertions after
installing `libipc-run-perl` in the disposable container. The pinned PostgreSQL build passed all 229 core SQL tests. Validation
containers used four CPUs, 4 GiB of memory, and 512 MiB of shared memory.
Use the validation command above to reproduce the build and test runs.
This milestone did not run a new performance matrix.

### Durable rewrite publication

Starting from `f36607cb78`, `xact.c` and `twophase.c` add the full
ownership record of each surviving replacement to commit WAL.
`catalog/storage.c` persists it as `.published` before the checkpoint
interlock is released. `xactdesc.c` parses and reports the publication
count. Existing prepared state supplies both pending-delete lists.

The focused assertion-build tests verified savepoint rollback and
release, a superseded replacement, restart before COMMIT PREPARED,
replay after commit, WAL recycling, physical backup restore, and
recovery targets before and after commit. The clean ARM64 assertion
build passed all 14 HybridDB scripts, PostgreSQL `check-world` (229
core SQL and 131 isolation tests), and 28 assertions across recovery
TAP 013 and 021. An initial incremental build retained old consumers
of the changed WAL parser structure and failed logical decoding
tests. Recompiling those consumers and rebuilding from the complete
working tree resolved the failures. The validation command above
reproduces the build and suite.

### Rewrite ownership inspection and obsolete replacements

Starting from `9f81295b51`, transaction completion and redo persist
obsolescence evidence from native commit-delete lists for a replacement
created and superseded or dropped within the same transaction tree.
`lsm_rewrite_reservations()` provides superuser-only inspection scoped
to the current database. It uses full transaction identities, prepared
state, checksum-validated sidecars, and the retained transaction-status
horizon. The new built-in updates the catalog version and needs a
compatible initialized cluster.

The assertion build passed all 14 HybridDB scripts, including prepared
multi-rewrite commit replay, active ownership, unresolved immediate
shutdown, both TRUNCATE paths, and malformed sidecar retention.
Physical backup and archived-WAL PITR passed. Recovery TAP 013 and 021
passed 28 assertions. The final catalog build passed `check-world`,
including 229 core SQL and 131 isolation tests. The initial catalog
sanity failure was resolved by adding the set-returning function's
row estimate. Run the validation command above to reproduce the
build and suite. Reclamation and retirement remain gated, so no cleanup
performance numbers were collected.

### Durable crash reconciliation

`lsm_rewrite_reconcile(tablespace, relfilenumber)` reconciles one
reservation in the current database. It conditionally locks the source
relation, checks source and replacement catalog identity, excludes
active and prepared ownership, and requires retained transaction status
for both full XIDs. `SMGR/REWRITE_ABANDON` durably records the decision
and reconstructs the evidence during redo. The function updates the
catalog version and requires a compatible initialized cluster.

The clean assertion build passed all 14 HybridDB scripts. The generation
test reconciled crash points from reservation through run construction,
reconstructed a missing abandonment sidecar during replay, verified that
the sidecar survived WAL recycling, and checked the original rows and
indexed reads. The outcome test declined prepared and ambiguous
reservations. Physical backup, PITR across rewrite commit and 28
assertions across recovery TAP 013 and 021 passed. PostgreSQL
`check-world` passed, including 229 core SQL and 131 isolation tests.
Use the validation command above with a freshly initialized cluster. No cleanup
benchmarks were run.

### WAL-backed orphan reclamation

`lsm_rewrite_reclaim(tablespace, relfilenumber)` accepts exact aborted,
obsolete, or abandoned outcomes for `pg_default` in the connected
database. WAL and a durable intent precede unlink. Native storage
invalidation and unlink, exact segment cleanup, directory fsync, and
a durable completion marker preserve crash safety. The reservation
remains as a tombstone. This catalog change requires a compatible
initialized test cluster.

The assertion build passed all 14 HybridDB scripts, PostgreSQL
`check-world` with 229 core SQL and 131 isolation tests, and 28
assertions across recovery TAP 013 and 021. The generation fixture interrupted
cleanup before and after unlink and verified redo, removal of an orphan
main fork and a gapped auxiliary segment, repeated calls, and checkpoint
coordination. Backup and PITR fixtures replayed reclamation and checked
live rows and indexed reads. Use the assertion validation command above
with freshly initialized clusters. No performance benchmarks were run.

### Retirement evidence and self-contained reclamation WAL

New reclamation WAL includes the exact ownership record and the
authorizing outcome code, allowing redo to restore a missing proof
sidecar. Older records retain their existing replay path.
`lsm_rewrite_retire()` logs and persists a matching retirement marker
for a reclaimed owner, while keeping allocator exclusion. The built-in
changes the catalog version and requires a compatible initialized cluster.

The generation fixture checkpoints the abandonment record, removes its
sidecar after interrupting reclamation, and verifies reconstruction from
the new reclamation record. It also removes retirement markers after
immediate shutdown and verifies redo and WAL recycling. Physical backup
and PITR fixtures recover retirement while preserving live rows and
allocator tombstones. The clean assertion build passed all 14
HybridDB scripts, PostgreSQL `check-world` (229 core SQL and 131
isolation tests), and 28 recovery TAP assertions (013 and 021).
Reproduce with the validation command above and freshly initialized
clusters. No locator reuse or cleanup benchmarks were run.

### Owner-qualified rewrite history

Exact checksummed ownership bytes key immutable records in
`pg_lsm_history`. Metadata replay preserves the canonical locator
sidecar when exact retired-owner and current-owner history establish
different owners. Native transaction completion can resolve a retired
owner from its full creator XID and qualifying transaction tree.
Reclamation still requires an exact match to the canonical reservation.
Allocator release and automatic history pruning remain disabled.

The PITR fixture synthesizes a later metadata copy using two real
reservations, then exercises earlier metadata replay on a new timeline.
It separately tests that reclamation redo rejects a conflicting locator
and preserves a gapped segment. The fixture does not allocate a reused
locator through production code.

The clean assertion build passed all 14 HybridDB scripts, PostgreSQL
`check-world` (229 core SQL and 131 isolation tests), and both recovery
TAP tests (28 assertions). Physical backup and PITR across reclamation
and retirement passed. The successive-owner fixture passed after polling
for the actual redo error rather than treating pg_ctl startup completion
as the recovery result. Use the validation command above with its
read-only repository mount so the PITR script can compile the test
fixture. No benchmarks were run.

### Historical physical redo boundaries

Startup tracks the exact historical reservation, native main-fork
creation, and matching native transaction deletion in WAL order.
For a conflicting canonical sidecar, reclamation records historical
completion only after replay observes the matching delete and confirms
all forks and segments are absent. It performs no physical unlink in
that case. A subsequent create or post-delete truncate invalidates the
tracked proof. The PITR fixture exercises both the empty-directory
case and a retained segment that forces redo to fail closed.

The asynchronous MemTable design does not require locator reuse.
Generation and reader pins can bind to the existing relation
incarnation while unused locators remain permanently reserved.
The durability gate for asynchronous writes is separate. A committed
unflushed row needs reconstructible WAL with stable logical TIDs,
replayable generation publication, and checkpoint coordination. No
MemTable behavior changes in this build.

The clean assertion build passed all 14 HybridDB scripts and
`check-world` (229 core SQL and 131 isolation tests), and 28 assertions
across recovery TAP 013 and 021. The PITR fixture verified both
historical reclamation after native deletion and refusal to
unlink a remaining segment. Physical backup recovery passed. Reproduce
with the validation command above and disposable initialized clusters.

A footprint probe loaded 10,000 rows and ran ten cycles of compaction
followed by rollback, reclamation, and retirement. The two ownership
directories retained 80 files totaling 5,760 payload bytes and 327,680
allocated bytes, excluding directories, in the Linux ARM64 Docker
fixture. Each cycle retained one relfilenumber. The retained files and
excluded identifiers grow linearly without pruning or reuse. This is
a storage-footprint measurement only.

### Shared staging generation ownership

`lsm_stage.c` now has independent writer and published-reader arenas
per shard. A writer moves its generation from active to frozen and
publishes only after inserting the run and its WAL into PostgreSQL
buffers. A separate shared publication lock pins the old arena while
a reader copies data. An exclusive publication swap retires the old
arena before it can be reused. Mutations, speculative completion,
truncation, and database invalidation still invalidate cached records
under the writer lock. Two 256 KiB arenas per shard give a fixed 8 MiB
budget for 16 shards, plus lock and ownership metadata.

This is the beginning of shared generation ownership. Write
acknowledgment and run publication remain synchronous. The next task
is durable unflushed storage, using a WAL-managed relation-local
representation with stable logical TIDs and read visibility before
persistent run publication. Background generation claiming, checkpoint
coordination, and replay must be implemented before commit can
acknowledge rows that are available only in a shared generation.
Locator reuse, automatic orphan cleanup, broader tablespaces, and
ownership-history pruning remain deferred.

The assertion fixture `test-lsm-shared-tail` pauses a writer after
freeze, verifies an indexed cache hit on the preceding published
generation, confirms that the staged row is invisible, and cancels
the writer. All 14 HybridDB scripts, physical backup, PITR, PostgreSQL
`check-world` (229 core SQL and 131 isolation tests), and the two
recovery TAP files (28 assertions) passed. Use the assertion
validation command above with the injection module installed.
No performance benchmark was run.

### Durable pending LSM batches

Enable `lsm.pending_runs` per session to append to pending WAL-managed
relation pages. A manifest records pending or sealed state in its
previously zeroed field. Existing manifests retain their original
semantics. The on-disk run directory record size is unchanged. A
fixture compacted with the prior build reopened successfully and
returned both old and newly buffered IDs through its native index. Generic WAL protects data pages and the manifest together.
Tuple bytes, native index references, visibility, and logical TIDs
remain identical across either state. Sealing updates only the
manifest. A sealed batch no longer accepts tail appends.

VACUUM and autovacuum seal up to 64 pending batches per pass using the
existing conditional exclusive relation lock. The cap bounds sealing
writes, not the existing VACUUM scan. Pending batches are already
ordered by logical TID, so no second sort, data copy, or duplicate lookup
is required. Aborted records and prepared transactions retain existing
MVCC semantics. The synchronous write mode remains the default.

This implementation defers sealing after writes land on durable
relation pages. It does not acknowledge shared-memory-only writes or
provide a dedicated flush queue. The next dependency is a bounded
generation queue whose entries reference this durable backing and which
can be claimed and published independently of VACUUM. Online compaction,
buffered B-tree writes, concurrent Bloom coverage, the integrated
controller, and the final benchmark matrix remain pending.

The assertion fixture `test-lsm-pending` passed COPY, indexed reads
and logical TID comparison, savepoint rollback, prepared commit,
checkpoint, WAL recycling, immediate restart, and physical backup
while batches remained pending. It also interrupted sealing after
WAL, verified exactly one replayed seal, checked autovacuum, and
verified that the 64-batch pass leaves further work for a later pass.
The native CRUD, MERGE, and ON CONFLICT scripts also passed with
`PGOPTIONS='-c lsm.pending_runs=on'`. The rewrite PITR fixture also
passed with that setting, covering reads before and after compaction.
The clean compatible build passed all 15 HybridDB scripts, PostgreSQL
`check-world` (229 SQL and 131 isolation tests), and 28 recovery TAP
assertions. Use the assertion validation command above to reproduce
the suite. No performance benchmark was run.

### Durable asynchronous run materialization

`lsm.async_runs=on` opts inserts into compact staging pages. Each
page belongs to the relation's MAIN fork and stores an ordered
interval of logical TIDs with their serialized MVCC records. Foreground
insertion WAL-logs the raw records, without constructing a sorted data
block. The staging page has a standard WAL hole after the last record
and needs no separate manifest page. The normal path remains the
default. Records too large for the inline format use the normal path.

Point lookups, sequential scans and ANALYZE resolve both physical
representations using the same TID bounds. A read copies the record
block while pinned and applies ordinary visibility rules. A mutation
of unmaterialized records publishes its edited block in packed form.
The worker copies immutable input while pinned, packs outside the
shard writer lock, and atomically replaces the same page with a WAL
image. It rechecks the page version before publication, so a concurrent
mutation or prior materializer wins without losing changes. Readers
can use their copied bytes across the switch. The locator and logical
TIDs stay fixed, and no independent extent or staging file requires
reclamation.

With `lsm.pending_worker` enabled, the existing bounded dispatch queue
accepts materialization hints. A saturated queue routes new work to
the synchronous path. A racing enqueue failure materializes inline.
The startup launcher rediscovers staged pages from the live relation,
including the final staging page. VACUUM can materialize a bounded
batch when the launcher is disabled. The raw page format remains
readable across checkpoints with no retained WAL or shared queue state.
Older binaries cannot read relations written with the opt-in format.

With `lsm.stage_batching=on` (the default for asynchronous inserts), a
relation keeps its last staging page active across transactions. A
writer checks the durable page state under the buffer lock and appends
records with Generic WAL deltas. Appending a successor page or reaching
capacity closes the old page. Mutations can also publish its packed
form. A worker freezes an active page with a separate WAL update before
materialization, and a racing append observes the closed state before
allocating the next page.

The first queue hint sets a monotonic coalescing deadline using
`lsm.stage_flush_delay` (100 ms by default). Later appends preserve the
deadline. At half queue capacity, workers bypass the coalescing delay.
A full queue routes new writes to synchronous storage. The server-wide
`lsm.pending_worker=on` configuration starts a launcher that retries work
if a worker slot or lock is unavailable. `lsm.stage_batching=off` retains
the prior one-page-per-publish mode for comparison. Foreground WAL and
buffer writes remain required for durability.

`test-lsm-async` verifies native index TIDs and heap-equivalent results
before and after materialization, including savepoints and rollback.
The recovery fixture covers committed staging WAL, WAL recycling,
physical backup, PITR on each side of publication, worker termination
and restart discovery. It also checks the synchronous fallback for a
tuple too large for the staging page. The clean assertion build passed
12 targeted HybridDB scripts, including ON CONFLICT, MERGE and CRUD
with staged inserts enabled. PostgreSQL `check-world` passed 229 core
SQL and 131 isolation tests. Upstream recovery TAP 013 and 021 passed
28 assertions.

### Cross-transaction staging measurements

`benchmark-lsm-batching` compares compact synchronous inserts,
unbatched asynchronous staging, and active-page batching in the same
assertion build. Each case starts a fresh database with the same
indexes, durability settings and container limits. Three rounds
rotated mode order. Singleton runs committed 500 rows on one client,
concurrent runs committed 2,000 rows across four clients, and COPY
loaded 10,000 rows in one transaction. Maintenance time includes
draining work, VACUUM and checkpoint.

| Workload | Mode | Write rows/s | Inclusive rows/s | Total WAL bytes | Main fork bytes | Maintenance ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Singleton | Synchronous | 3,812 | 3,189 | 361,616 | 147,456 | 25.66 |
| Singleton | Unbatched staging | 2,816 | 2,207 | 4,431,776 | 4,096,000 | 49.06 |
| Singleton | Active batching | 4,842 | 2,335 | 307,400 | 73,728 | 100.89 |
| Concurrent | Synchronous | 9,619 | 8,564 | 1,333,024 | 540,672 | 25.62 |
| Concurrent | Unbatched staging | 7,919 | 4,922 | 27,382,032 | 26,419,200 | 157.04 |
| Concurrent | Active batching | 10,265 | 6,051 | 1,106,000 | 270,336 | 135.67 |
| COPY | Synchronous | 308,594 | 150,544 | 3,269,232 | 1,785,856 | 34.02 |
| COPY | Unbatched staging | 318,546 | 93,773 | 4,122,120 | 1,343,488 | 76.74 |
| COPY | Active batching | 286,687 | 77,811 | 4,105,512 | 1,327,104 | 97.59 |

Active batching reduced WAL and main-fork bytes for singleton and
concurrent inserts. The synchronous path led on maintenance-inclusive
throughput in all three workloads. COPY paid for raw staging and
subsequent materialization, with little additional coalescing
opportunity. These are focused assertion-build measurements. The
integrated PostgreSQL comparison remains outstanding.

The active-tail fixture verifies that 64 concurrent commits share the
same page, preserves indexed TIDs through replay and mutation, and
tests idle publication without another write. Focused worker and
recovery tests passed, including 28 assertions in upstream TAP 013
and 021.

### Dedicated bounded pending-batch dispatch

With `lsm.pending_runs` and the superuser-controlled
`lsm.pending_worker` enabled, writers enqueue closed manifests when a
new tail is appended. Each hint carries the database, relation, locator, and manifest block in a
shared 128-entry queue. The current tail remains appendable. A native
dynamic worker connects to the selected database and processes up to
64 entries per launch. It conditionally locks the relation, revalidates
its physical locator, and takes the existing LSM writer lock while
sealing the referenced manifest. A queue entry is removed after the
worker transaction completes. Concurrent readers use the same WAL-managed
pages and logical TIDs throughout. Duplicate hints are coalesced.
Queue saturation seals the closed pending manifest inline.

The queue holds bounded hints. Durable manifests remain authoritative,
and VACUUM can seal them after restart. Dispatch tracks a native worker
registration by slot and generation, so a failed startup can be retried
after the postmaster marks the registration stopped. Workers rotate
databases by OID and move contended relations to the back of the queue.
The batch budget is limited to the current database's queued population and capped at 64.

Starting the postmaster with `lsm.pending_worker=on` registers a launcher
that retries queued work every second without waiting for a new write.
It uses one background worker slot. Session-level enablement preserves
opportunistic dispatch. Queue overflow still seals inline.

At startup the launcher schedules one discovery worker at a time for
connectable databases. It enumerates live permanent LSM tables from the
catalog and walks only manifest pages in each ordinary append suffix,
skipping the compacted prefix. The current tail is captured under the
writer lock and stays appendable. Older pending manifests already have a
successor and can be sealed using the existing WAL record. The worker
holds a relation lock while working against the current locator. A
failed discovery is retried and a completed pass stays complete for the
life of the postmaster. No work journal or WAL format change is needed
for this recovery path.

For `lsm.pending_runs`, the worker seals manifests. Foreground code
packs data pages, emits WAL, and maintains native indexes. Conventional
run creation uses batched
buffered relation extension and retains the manifest publication lock
until the data pages are ready. The change preserves the WAL format and
the order in which redo restores data pages and then publishes the
manifest. Increasing logical TIDs now insert through per-level skip-list
tails, avoiding a full predecessor search for ordinary batch inserts.
Arbitrary-order inserts retain the general predecessor search.

The worker fixture covers indexed reads, termination without a trigger
write, cross-database dispatch, and progress past a locked relation.
The final open tail stays appendable. The integrated assertion build
passed all 16 HybridDB scripts, including rewrite backup and PITR, and
PostgreSQL `check-world` with 229 core SQL and 131 isolation tests.
That run had upstream TAP disabled. The startup discovery tests also
passed immediate restart, indexed reads, DROP, TRUNCATE and a compacted
replacement. The combined discovery and MemTable build passed six
targeted HybridDB scripts and PostgreSQL `check-world` with 229 core SQL
and 131 isolation tests. Upstream recovery TAP 013 and 021 passed 28
assertions on the startup discovery build.

`benchmark-pending-sealing` is a four-mode smoke probe. Each mode used a
fresh cluster, 10,000 initial rows, a primary key and unique email
index, and 1,000 measured inserts on two clients. Containers used four
CPUs, 4 GiB memory, and the default durability settings. The final
VACUUM and CHECKPOINT are included in elapsed time and WAL bytes.
Each mode completed with 11,000 rows and zero failed transactions. Run
`hybriddb/scripts/benchmark-pending-sealing MODE` inside each disposable
container with the repository mounted read-only. Use the original
PostgreSQL image for `heap` and the same HybridDB assertion image for
`synchronous`, `pending`, and `worker`.

| Mode | Foreground TPS | Total ms | P50 / P95 / P99 (µs) | WAL bytes | Relation bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| PostgreSQL heap | 4,752 | 242 | 345 / 707 / 1,470 | 326,776 | 1,990,656 |
| Synchronous LSM | 4,824 | 282 | 337 / 510 / 1,649 | 17,692,368 | 18,800,640 |
| Pending LSM | 7,058 | 164 | 264 / 358 / 636 | 1,472,952 | 2,596,864 |
| Worker sealing the open tail (initial) | 4,882 | 264 | 354 / 591 / 1,117 | 5,384,408 | 6,479,872 |
| Rollover-only worker (final) | 6,439 | 184 | 295 / 393 / 530 | 1,473,392 | 2,596,864 |

These single short runs do not establish sustained throughput. Rollover
dispatch reduced WAL and total elapsed time relative to sealing the open
tail. Pending mode without a worker had the lowest measured total time.
The final worker rerun used the same fixture and resource limits.
The table predates the periodic launcher and batched relation extension.
A follow-up smoke comparison used the same fixture, container limits,
and durability settings on the integrated assertion build. Session-level
pending mode measured 6,103 TPS, 1,103 µs P99 and 1,472,952 WAL bytes.
Session-level worker mode measured 5,183 TPS, 887 µs P99 and 1,473,392
WAL bytes. Both used 2,596,864 relation bytes. This comparison does not
isolate the cost of relation extension or measure the startup launcher.
Three paired MemTable-only runs inserted 12,288,000 monotonic records
per case with identical arena and record sizes. Median elapsed time was
832 ms before and 135 ms with the append path. This isolates skip-list
insertion and does not measure SQL throughput, WAL or buffer contention.
Adaptive sizing, foreground page construction, and the integrated
one-million-user comparison remain open.

## Single-node implementation checklist

- [x] Native LSM rows, stable logical TIDs, native B-tree CRUD, snapshot
  visibility, row locks, VACUUM, and exclusive transactional compaction.
- [x] Durable rewrite reservation before replacement creation and locator
  exclusion in the regular allocator.
- [x] Reservation WAL encoding, replay and WAL diagnostics. The recovery
  test removes a reservation from a stopped test cluster and verifies
  byte-for-byte reconstruction.
- [x] Durable abort evidence for registered replacement files in native
  abort WAL, including savepoint rollback and ROLLBACK PREPARED. Recovery
  matches the replacement locator and full creator XID, then reconstructs
  the evidence before native file removal. `test-rewrite-outcome` tests
  byte-for-byte reconstruction and persistence after WAL recycling.
- [x] Native abort enrollment before replacement storage creation. The
  generation test cancels immediately after reservation WAL and verifies
  the abort evidence while the source remains readable.
- [x] Locator-specific successful-publication evidence in COMMIT and
  COMMIT PREPARED, including subtransaction filtering, crash replay,
  WAL recycling, physical backup and PITR across rewrite commit.
- [x] Describe active, prepared, published, aborted, obsolete, unresolved
  and ambiguous reservations through a read-only administrative function.
- [x] Durable evidence for same-transaction superseded or dropped replacements.
- [x] Persist abandonment evidence for unresolved crashes with retained
  transaction status and a surviving, unchanged source locator.
- [ ] Resolve aged-out ownership and cases without an unchanged source
  where independent durable evidence can prove abandonment.
- [x] WAL-backed administrative physical reclamation in `pg_default`.
- [x] Durable retirement marker following physical reclamation.
- [ ] Allocator release and successive ownership across reuse.
  Reclaim only after outcome and unlink are durable and replay cannot
  recreate the replacement.
- [x] Optional cross-backend cache of the latest frozen, already-published
  batch per staging shard. Compact tail append handles multi-insert batches.
- [x] Bounds on live pending-manifest hints and work per launch, inline
  sealing on overflow, database rotation, and retry without a triggering
  write when the launcher is enabled.
- [x] Startup discovery and sealing of closed pending manifests after restart.
- [x] WAL-managed immutable staging pages, MVCC reads and mutations,
  background materialization in place and synchronous queue backpressure.
- [x] Durable per-relation active staging tails with cross-transaction
  appends, WAL-backed freezing, queue-pressure backpressure and a
  timed idle flush.
- [ ] Workload-derived page targets and per-relation memory budgets.
- [x] Opt-in background compaction for bounded relations with vacuum debt.
- [ ] Online and leveled compaction, reader-aware reclamation and extent
  reuse.
- [x] WAL-backed pending entries, sorted batch application, and ordered
  merged scans for eligible int4 and int8 secondary B-trees.
- [x] Memory-bounded Bloom sizing and membership primitives, two seeded
  filters tested against a common key set, and an isolated cost estimator
  using measured joint false-positive probability.
- [x] Native integer and deterministic text equality filtering with transaction-local,
  writer-excluding coverage, explicit modes and rejection counters.
- [x] Opt-in bounded shared Bloom registry with writable integer and
  deterministic text coverage, atomic publication and exact fallback.
- [x] Online Bloom rebuilding with separate active and building
  generations, and sampled AUTO mode switching.
- [x] Pending integer key publication before visibility and AUTO sampling
  from merged scans.
- [x] Native MERGE and ON CONFLICT with WAL-backed speculative completion,
  cancellation and PostgreSQL token waits.
- [ ] Broader SQL compatibility, scalable row locking, logical decoding
  and integrated comparative benchmarking.

WAL reconstruction changes `catalog/storage.c`, `catalog/storage_xlog.h`,
and `access/rmgrdesc/smgrdesc.c`. The generation test exercises missing
file replay. The Bloom primitive lives in `lsm_bloom.c` and `lsm_bloom.h`,
with unit tests in `hybriddb/tests/storage.c`. Run the existing assertion
validation command with `test-rewrite-backup` included. The backup fixture
replays a reservation made during a streaming physical backup.

The resource checks found ARM64, 16 GiB host RAM, 8 Docker CPUs, about
7.75 GiB VM RAM, and 51 GiB free storage at the start. The streaming base
backup restored all 10,000 rows and recreated the omitted reservation.
The first Bloom test build failed on a signedness warning under
`-Werror`. Using `size_t` for the array index fixed it. The successful
test measured single-stage and joint false positives with no false
negatives in the inserted sample. See [Bloom results](docs/bloom-filters.md).

WAL retirement, orphan unlink, replay across cleanup, SQL filtering,
and comparative throughput runs were skipped. These mechanisms need
validated lifecycle or coverage contracts before those measurements.

The final assertion build passed all seven existing HybridDB suites,
the added backup fixture and `check-world`, including 229 core SQL
and 131 isolation tests. Recovery TAP 013 and 021 passed 28 assertions
on the same image.

## Independent implementation status

`lsm_stage.c`, `lsm_run.c`, and `lsmam.c` implement the published
tail cache and batched compact append. `dbcommands.c` invalidates DB
cache slots before dropping database storage. The cache shares the
existing staging budget and copies records under the shard lock. It
cannot acknowledge data before synchronous publication. See
[cache invariants](docs/shared-tail-cache.md).

`lsm_bloom_scan.c` builds transaction-local coverage from the physical
B-tree under a writer-excluding relation lock. `nbtree.c` can reject
an eligible integer equality miss. Native function registration changes
the catalog version and requires a compatible newly initialized cluster.
See [SQL usage and limitations](docs/bloom-filters.md). The focused
benchmark is `/repo/hybriddb/scripts/benchmark-bloom-sql` in the
same Docker limits as the test command above.

### Next code changes

- Storage lifecycle. Extend the observed native create/delete boundary
  to production allocation and page reconstruction across backups that
  contain newer physical data. Validate real rewrite and ordinary heap
  locator reuse before changing allocator exclusion. Track or prune
  owner history only at a proven backup and replay horizon.
- Asynchronous LSM. Durable active tails now coalesce small writes across
  transactions. The worker waits for a bounded age and freezes the page
  before conversion. Per-relation memory and flush policies still need
  measured queue residence time and maintenance debt.
- Buffered secondary maintenance uses the existing native B-tree and
  Bloom hooks for eligible integer keys. See the buffered secondary B-tree
  validation section for scan fallback and remaining eligibility limits.
- Compatibility and integration. Preserve existing CRUD and transaction
  coverage. Tuple-lock memory and logical decoding remain unresolved in
  `lsmam.c` and `access/transam`. Broader compatibility and integrated
  benchmarking remain open.

The combined build passed the ten HybridDB scripts, assertion-enabled
`check-world` (229 SQL and 131 isolation tests), and two upstream
recovery TAP files (28 assertions). Initial integration caught a
missing locator header and an unaligned staging arena. Both were
corrected. The cache fixture now uses COPY to put both rows in one
actual batch. The focused Bloom benchmark charged index scanning and
filter construction separately, with results in
[the Bloom documentation](docs/bloom-filters.md).

## Text filtering and conflict handling

Deterministic TEXT equality and equal-memory dual filters are implemented
in `lsm_bloom_scan.c`. The focused benchmark uses
`BLOOM_BENCH_KEY=id|name|email` in the disposable cluster and defaults to
one million rows. See [Bloom coverage](docs/bloom-filters.md).

### Shared writable and adaptive Bloom coverage

Start the server with `lsm.shared_bloom=on` and use
`lsm_bloom_prepare(index, distinct, mode)` in a read-only transaction.
Modes 0, 1, 2 and 3 select OFF, SINGLE, DUAL and AUTO. The builder
briefly takes ShareLock to drain in-flight inserts, registers a building
generation, and releases the writer fence before traversing the B-tree.
Writers publish keys to matching active and building generations before
their index entries are visible. The builder merges its scan with keys
recorded during the scan and publishes under the registry lock. Abort
and invalidation discard the affected generation. Lookups use complete
active coverage or exact lookup. Serializable scans use exact lookup.

The four fixed registry slots each reserve two generations with a
2 MiB total payload cap per generation. Fixed modes can use the whole
budget. AUTO splits the same budget across a SINGLE candidate and a
DUAL candidate, each using half of the total. This reduces shared
registry payload capacity from 32 MiB to 16 MiB and caps each
backend's temporary filter build at 2 MiB. A restart restores exact lookup until explicit
preparation. The preparing session can use `lsm_bloom_stats()` to
observe the selected mode, sample counts and joint false positives.

AUTO chooses one probe per 32 using a different offset in each interval.
The sample runs exact B-tree descent and measures its result and duration
alongside all three Bloom stage timings. It measures physical index
hits and misses, including entries the heap might subsequently reject.
Every 64 samples the cost estimator evaluates both candidates using
their measured false positives, with generation build and write costs
included. A switch needs at least a 10% estimated gain in two
consecutive windows. A hit-rate shift over 20 percentage points resets
the pending switch streak. AUTO retains shadow coverage and sampling
when it selects OFF. Explicit OFF discards coverage and stops its
maintenance.

The assertion fixtures exercise an insert behind the rebuild cursor, a
writer paused after Bloom publication but before native insertion, and
an aborted rebuild that preserves active coverage. They also exercise
key updates, savepoint rollback, index replacement, crash fallback and
AUTO sampling across hit and miss workloads. The final assertion build
passed the Bloom and ON CONFLICT fixtures, 229 core SQL tests, 131
isolation tests and 28 assertions in recovery TAP 013 and 021. Run
`BLOOM_BENCH_SHARED=1 BLOOM_BENCH_ROWS=100000 BLOOM_BENCH_KEY=email`
with `benchmark-bloom-sql` inside the modified image for rotating
OFF/SINGLE/DUAL/AUTO trials.

Three assertion-build trials used 100,000 users and 100,000 email
lookups per mode with 90% misses. SINGLE and DUAL each used 119,814
bytes of filter storage. AUTO maintained both candidates using 239,628
bytes. Median times were:

| Mode | Build ms | Lookup ms |
| --- | ---: | ---: |
| OFF | 0.5 | 618.9 |
| SINGLE | 8.2 | 543.8 |
| DUAL | 10.7 | 542.6 |
| AUTO | 15.3 | 549.3 |

AUTO ended in DUAL twice and SINGLE once. Each run sampled 3,125
physical B-tree probes and recorded 30–37 joint false positives.
SINGLE had the lowest median elapsed time including preparation.
The fixture measures lookup-heavy workloads and does not benchmark
concurrent write overhead.

`executor/execMain.c` allows native MERGE and ON CONFLICT, and
`lsmam.c` handles speculative WAL, token visibility and canceled
versions. The catalog version separates the new record discriminator
from earlier binaries. Run `test-lsm-upsert` with injection points
enabled for the losing-insert and token-wait crash fixtures, and
`test-lsm-merge` for heap equivalence and indexed recovery.

The forced uniqueness race pauses the reader after it copies an
unresolved tuple, lets the writer complete and commit, then resumes
the reader. The fetch path re-reads the WAL-managed terminal state
before returning a uniqueness result. The competitor received the
expected unique violation. The crash fixture also checked that an
index entry for a speculative tuple from an interrupted transaction
cannot expose that tuple after restart.

The [equal-memory benchmark](docs/bloom-filters.md#equal-memory-sql-comparison-at-one-million-rows)
covers 90% misses and 10% hits for IDs, names and emails at one million
rows. Single was faster end-to-end for text keys in this fixture.
The first setup attempted singleton INSERT and was stopped before
measurement. The reported runs used COPY in fresh clusters.

### Background compaction scheduling

`lsm.background_compaction=on` lets VACUUM queue a rewrite for permanent
LSM tables with 32–4,096 blocks and at least 16 runs. The queue considers
empty blocks and the fraction of versions reclaimed. Empty blocks remain
observable after restart, so VACUUM can reschedule a lost hint. Start the
server with `lsm.pending_worker=on` to retry jobs that find a busy table.

The worker copies the source into a WAL-logged, reserved replacement
under ShareUpdateExclusiveLock. Reads and ordinary writes can continue
during the copy. The worker builds the replacement directory before it
conditionally takes AccessExclusiveLock for publication. It can copy
up to 32 source blocks of concurrent appends during that cutover. The
catch-up retains all appended versions so an aborted insert still
advances the durable TID high-water mark.

UPDATE, DELETE, and speculative completion include the logical TID
in the same Generic WAL record that writes the tuple change.
The block reference identifies the source locator. The running worker
uses a bounded in-memory ring of 64 mutation notifications per staging
shard to find changed TIDs. It deduplicates them and rereads the latest
source record under the exclusive cutover lock. It copies the physical
MVCC state into the replacement, including the headers left by
rolled-back changes.

Journal overflow, a busy publication lock, or an appended suffix above
the cutover cap aborts the attempt. A later VACUUM can rediscover
persistent empty-page debt and schedule another copy. Publication uses
the transactional catalog update and storage lifecycle from manual
compaction. Readers drain through the exclusive lock, and physical
locator reuse remains disabled.

The compaction fixture verifies reads during the copy, a crash before
publication, committed updates and deletes, savepoint rollback,
append catch-up, and journal overflow. It checks the logical TID tags
with pg_waldump and verifies stable indexed TIDs after restart.

### Sorted secondary B-tree batches

Eligible LSM COPY batches of at least 16 rows buffer entries for
nonunique indexes and sort each batch using the index's native
comparison, collation, direction and NULL ordering. Primary and unique
entries are inserted synchronously. The sorted entries go through
native B-tree insertion and shared Bloom key publication before COPY
can commit. Native scans see the resulting entries in equality and
ordered range queries.

This path is limited to tables with eligible single-column native
B-trees and no trigger, expression, partial-index or deferred-constraint
dependencies. The normal executor handles other COPY cases. The COPY
buffer bounds the entry count and input bytes. Persistent pending
entries, merged scans, and batch recovery beyond native B-tree WAL
remain open.

The targeted fixture checks batch selection, rollback after primary
insertion, immediate indexed visibility with shared AUTO Bloom
enabled, ordered range and LIMIT queries, duplicate-key enforcement,
and crash restart. All 19 HybridDB scripts passed on the assertion
build, along with 229 core SQL tests, 131 isolation tests, and 28
upstream recovery TAP assertions.

### Release-build million-user correctness

The optimized `final-copy-batch` build loaded the million-user CSV
into the benchmark schema, scanned all rows through the indexed ID
range, and updated every status in 100 transactions of 10,000 rows.
After an immediate shutdown and WAL recovery, the table retained
1,000,000 updated rows. The indexed count, ID sum, and hash aggregate
over the other columns matched the pre-update signature
`1000000|500000500000|4807624670889271551867`.

The standalone fixture is `test-lsm-million`. Run it inside the
release container with the repository mounted at `/repo` and four
CPUs, 4 GiB of memory, and 512 MiB of shared memory. It enables
checksums, fsync, synchronous commit, and full-page writes.

### Release-build PostgreSQL comparison

The `benchmark-core` matrix completed all 24 cases with original
PostgreSQL at `7b538b9f2c` and this HybridDB release build. Each case used
a fresh cluster, the same schema and indexes, four clients, four CPUs,
4 GiB of memory, and the same durability settings. The three rounds
used one second per timed workload and zero warm-up. HybridDB used
compact synchronous inserts and the sorted COPY path. The raw case logs
and all workload measurements are listed in `results/core-matrix.IZq0Tp`.

| Input rows | PostgreSQL maintenance-inclusive TPS | HybridDB maintenance-inclusive TPS |
| ---: | ---: | ---: |
| 10,000 | 33,034 | 24,846 |
| 100,000 | 30,353 | 23,419 |
| 500,000 | 28,361 | 19,275 |
| 1,000,000 | 26,496 | 15,318 |

At one million rows, HybridDB led on missing-key probes at 59,294
TPS versus 57,230. PostgreSQL led on indexed hits, ranges, updates,
and the 50/50 mixed workload. The medians for the mixed workload and
the case-level maintenance measurements were:

| Measure | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| Mixed TPS | 18,186 | 9,418 |
| Mixed P50 / P95 / P99 ms | 0.211 / 0.444 / 0.619 | 0.402 / 0.778 / 1.093 |
| Mixed WAL MB | 2.27 | 12.18 |
| Mixed container CPU seconds | 1.62 | 2.85 |
| Container peak memory through mixed workload GB | 1.26 | 1.43 |
| Post-maintenance table and index storage MB | 289.1 | 330.5 |
| Maintenance seconds | 1.078 | 3.959 |

The sorted COPY ablation compared three paired release-build loads of
100,000 users. The control used the COPY and executor code from
`7e1a55eec9`. Median throughput was 156,100 rows/s in the control and
153,191 rows/s with sorted batches. The sorted build won one of the
three pairs. Sorted batches reduced median WAL from 48,793,240 to
48,764,640 bytes and index size from 11,411,456 to 11,370,496 bytes.
The short runs show the workload trade-offs on these images.

### WAL and equal-memory Bloom follow-up

New conventional manifests mark their unused page tail as a WAL hole.
The current reader accepts both the previous and compact manifest
layouts. Older HybridDB binaries require the previous manifest
layout. The WAL record test isolates the Generic page record from
catalog WAL. An exploratory suffix-probe reuse change was dropped
after paired read and mixed trials failed to show a throughput gain.

Three paired optimized 100,000-user COPY runs reduced WAL from
48,764,640 to 42,907,928 bytes, about 12.0%. Median throughput moved
from 187,791 to 183,131 rows/s. Index size stayed at 11,370,496 bytes.
A separate three-pair, 100,000-row exploratory trial combined the
manifest change with probe reuse. The mixed workload emitted 4.56 MB
of WAL versus 6.41 MB in its control. Median mixed TPS fell from
14,041 to 12,106 and maintenance-inclusive TPS fell from 20,758
to 20,159. The probe change was removed, so those throughput
measurements describe the exploratory build.

Three email trials compared the Bloom modes at 100,000 users and 90%
misses. SINGLE, DUAL and AUTO each allocated 119,812 filter bytes.
Each AUTO candidate used half of that total. OFF allocated no filter
bits. Median lookup time was 451.6 ms OFF, 378.5 ms SINGLE, 376.4 ms
DUAL and 383.5 ms AUTO. AUTO selected SINGLE in each trial and
observed 283–317 joint false positives from about 2,800 sampled
physical misses per run. Concurrent write overhead and pending-key
coverage remain separate validation requirements.

All 19 HybridDB scripts, 229 core SQL tests, 131 isolation tests,
and 28 upstream recovery TAP assertions passed during integration.
The final manifest and Bloom build also ran targeted WAL, async,
Bloom, B-tree batch, physical backup and PITR checks.

### Remaining implementation boundaries

- `catalog/storage.c` retains unresolved rewrite ownership when
  transaction status has aged out or source identity cannot prove
  abandonment. Reclamation still requires durable locator-specific
  evidence. Physical locator reuse remains disabled.
- `LsmStagePublish` uses a one-page per-relation active tail and a
  cluster-wide queue-pressure threshold. To tune adaptive flushing,
  collect per-relation append byte rates, time to freeze, and materialize
  latency. Use those measurements to allocate queue capacity and select
  coalescing targets within the configured age bound.
- `LsmCompactRelationOnline` replays bounded live mutations and
  appends. Persist the copy cursor and the WAL horizon, retain the WAL
  needed by the copy, and rebuild the changed-TID set from retained WAL
  before resuming an interrupted generation. Keep the 4,096-block cap
  until the large-relation path is validated. Publication still drains
  readers via an exclusive lock. Multiple readable generations require
  reader tracking and a reclaim horizon.
- Deferred secondary maintenance is available with `lsm.buffered_btree=on`
  for permanent LSM tables with eligible single-column nonunique int4 or
  int8 B-trees. Index inserts publish keys through the existing Bloom hook
  before appending to the WAL-backed `btp` fork. With
  `lsm.pending_worker=on`, workers apply sorted batches and discover
  outstanding forks after restart. Writers drain a full page or queue
  synchronously. Primary and unique indexes use synchronous insertion.
- Ordinary ordered MVCC index scans merge pending and persisted entries
  by native key and logical TID and feed exact lookup outcomes to AUTO.
  Bitmap, index-only, parallel, mark/restore and unsupported scan-key
  shapes drain before using the native scan. Extending the merge to
  these shapes requires accounting for their cursor or tuple-return
  contracts in `nbtree.c` and the corresponding executor call sites.
  Extending eligibility to other key types requires a bounded durable
  index tuple encoding and the native comparator's collation semantics.
- CDC still lacks logical changes for LSM row mutations. The next
  integration point is logical decoding of native LSM WAL with
  replica identity and transaction outcome handling. Row locks still
  consume heavyweight lock-table capacity.

The final race-fixed assertion build passed all twelve HybridDB test
scripts, PostgreSQL `check-world` with 229 core SQL and 131 isolation
tests, and upstream recovery TAP 013 and 021 with 28 assertions.


## Buffered secondary B-tree validation

`test-lsm-pending-btree` passed on an assertion build with fault
injection. It checked ordered range scans and LIMIT against a heap
reference, MVCC updates and deletes, savepoint rollback, concurrent
inserts, primary-key enforcement, crash recovery before and during
batch retirement, physical backup restore, worker startup discovery,
TRUNCATE, integer boundary keys, and scrollable cursors. The full four-scale comparison is pending resumable
compaction and workload adaptation.

`lsm.adaptive_writes=on` selects synchronous or asynchronous publication
when async staging, batching, and background workers are enabled. It
uses recent write spacing, batch bytes, queue capacity, and sampled
worker delay and materialization time. It applies hysteresis to mode
changes, shortens the deadline under maintenance pressure, and keeps
large or queue-constrained writes synchronous. The async fixture verified
both paths and indexed visibility after restart. Adaptive index batch
targets and compaction scheduling still need their own measurements.

The buffered-index integration run passed 20 HybridDB scripts, 229 core
SQL tests and 131 isolation tests. PostgreSQL recovery TAP 013 and 021
passed all 28 assertions with the final buffered-index queue fallback.
The adaptive write selection was validated separately with the async and
pending B-tree fixtures.

The next compaction change spans `lsmam.c`, `lsm_stage.c` and
`catalog/storage.c`. The current replacement locator is owned by the
copy transaction and abort cleanup can remove it. A resumable copy must
first establish durable ownership across worker transactions, bind the
copy cursor to that locator and its WAL horizon, and prevent recycling
past the oldest required mutation before advancing the cursor. Keep
the existing 4,096-block cap until large interrupted copies pass recovery
and publication tests. The next controller integration is measuring
per-index drain cost and compaction debt in `lsm_stage.c` before using
them to select buffering and compaction policies.

## Release validation with adaptive maintenance

The index worker uses measured elapsed time per drained entry to adjust
its target within one pending page. A 2–4 ms timing band prevents
adjustments for small fluctuations. The queue can make a batch ready
before its deadline, and the existing full-queue and full-page
synchronous drains bound outstanding work. Vacuum uses measured
fragmentation and reclaimed versions to identify urgent compaction.
Moderate debt can wait for one staging window during a recent write
burst. Exact key and logical TID probes descend directly to the native
leaf during batch application, including duplicate-key posting lists.

The buffered-index fixture exercised concurrent inserts, updates,
deletes and savepoint rollback, interrupted application, Bloom coverage
for a new key, and an adaptive drain of duplicate keys. The assertion
build passed all 20 HybridDB engine fixtures, 229 PostgreSQL SQL tests,
and 131 isolation tests. The full PostgreSQL recovery matrix reported
628 assertions across 52 files. Its shared-memory fixture returned a
Docker postmaster cleanup error after its TAP output and passed
separately with `docker run --init`. The pinned upstream baseline also
passed its 229 SQL regression tests and baseline SQL fixture.

The optimized release build loaded and updated all one million user
rows with buffered indexing, adaptive writes and AUTO Bloom enabled.
Indexed retrieval by primary key and an age range matched after
immediate shutdown and restart. The full indexed data signature was
`1000000|500000500000|4807624670889271551867`.

Resumable compaction remains open. `RelationGetRewritePublications` in
`catalog/storage.c` requires the replacement creator and the publishing
transaction to match. Simply committing the reservation before copying
would bypass that publication proof, and changing it in isolation would
leave cleanup unable to distinguish an abandoned replacement from a
resumable job. The next implementation must record the handoff in
transaction outcome WAL, tie it to the source locator and generation,
and protect the durable copy cursor and its mutation WAL horizon before
allowing restart. Existing compaction and the 4,096-block cap remain
in force, with physical locator reuse disabled.

The four-scale smoke comparison completed three optimized rounds at
10,000, 100,000, 500,000 and 1,000,000 rows. At one million rows it
measured median maintenance-inclusive throughput of 27,356 PostgreSQL
TPS and 15,940 HybridDB TPS.
The changed index mix and one-second samples limit comparison with the
historical results. See the [research report](docs/research-report.md#four-scale-integrated-smoke-comparison).

The 10,000-row ablation separately disabled buffered indexing and
adaptive writes and tested all four Bloom modes. The million-row
control disabled both write features while retaining AUTO Bloom and the
same indexes. It measured 15,200 maintenance-inclusive TPS in one run,
compared with 15,940 TPS across the integrated median.


## Sustained release protocol

`benchmark-core` now defaults to 60 measured seconds per workload,
10 seconds of warmup and three rounds. The four-scale, two-engine
matrix includes 288 measured workload windows before warmup, loading,
maintenance and feature ablation. Earlier one-second measurements
remain labeled as smoke results.

The million-row name profile used a sequential scan in HybridDB and
a bitmap heap scan in PostgreSQL. A scan-local insertion visibility
cache was removed after a matched warm comparison showed only a 0.6%
median difference. The 32-row insert profile showed greater WAL and
page costs on HybridDB. Wait sampling found the pending-index page lock
to be the dominant heavyweight wait. Adaptive writers now try that
lock conditionally and use synchronous native insertion when it is
busy. The focused crash fixture held it in the worker and verified
that the direct insert was visible before and after restart.

The capped compactor still uses transaction-scoped ownership.
`RelationGetRewritePublications` obtains its candidates from the
abort-deletion array. Adding an existing durable replacement to that
array would let publisher rollback unlink its data. Removing the
array entry would omit the candidate from commit WAL. The next code
change must carry an explicit publication candidate separate from
the deletion lists, including through prepared transactions, and
give recovery and reclamation durable evidence to distinguish an
active cross-transaction owner, a published owner and a retired
job. The replacement must remain unpublished until the cursor and
mutation horizon survive crash recovery. Locator reuse remains
disabled and the 4,096-block cap remains in force.

One matched 60-second trial per engine at one million rows confirmed
the existing-name and 32-row insert deficits. Existing-name TPS was
189.95 on PostgreSQL and 20.71 on HybridDB. Insert TPS was 2,633.79
and 470.87 respectively. The full three-round sustained matrix and
repeated feature ablations remain pending. See the
[research report](docs/research-report.md#sustained-million-row-comparison).

The contention fallback passed all 20 HybridDB engine fixtures,
229 PostgreSQL SQL tests, 131 isolation tests and 632 assertions in
52 recovery TAP files. The optimized build revalidated all one million
updated rows after immediate shutdown with indexed data signature
`1000000|500000500000|4807624670889271551867`.

The patched 60-second insert trial reached 1,256 TPS, up from 471 TPS
on the earlier build and below the matched PostgreSQL result of
2,634 TPS. The patched run processed more writes and incurred higher
total maintenance work. These are single targeted trials. The full
sustained matrix and repeated ablations remain unfinished.


## Research release checklist

- [x] Resumable compaction explicitly deferred. Keep the transaction-owned
  replacement, capped compactor, and physical locator exclusion.
- [x] Integrated validation on the release kernel. The committed tests
  cover 20 HybridDB fixtures, 229 SQL tests, 131 isolation tests, and
  632 recovery TAP assertions.
- [x] One million users loaded, indexed, updated, and crash-recovered
  with matching signature on the release kernel.
- [x] Sustained four-scale comparison complete. All 24 cases finished.
  The timing audit retained seven matched pairs for primary reporting.
- [x] Repeated ablations complete. All 21 cases finished. Nineteen
  cases passed timing screening.
- [x] Final results and figures verified against the preserved raw logs.
  The [research report](docs/research-report.md#sustained-release-results)
  and [audit](docs/sustained-results.md) record exclusions and
  unfiltered sensitivity figures.
- [x] Scoped research release complete. The capped compactor and
  synchronous B-tree fallback remain in scope. Resumable compaction
  and V2 optimization remain deferred.

No kernel code changed in this pass. The benchmark suite defaults to
three 60-second trials with 10 seconds of warmup, and does not overlap
the comparison and ablations on the same hardware.


### Sustained run status

The first comparison, `results/core-matrix.CZG6tI`, stopped in the first
PostgreSQL trial at 10,000 rows. It recorded all 12 individual workload
windows and then hit a shell parse error before maintenance accounting.
It contains zero completed trials, so the partial measurements are
preserved separately from the replacement run. The current harness
passes `bash -n`.

The sequential driver log at `results/release-benchmarks.JZbGjk`
records the comparison and subsequent ablation logs. The comparison
contains 288 planned timed workload windows and the ablation contains
84. At 60 seconds and 10 seconds of warmup per window, the timed work
alone takes about 7 hours and 14 minutes. Cluster setup, CSV loading,
and maintenance add time. Keep the observed results separate from the
historical smoke medians and the earlier targeted 60-second trials.


The replacement driver reported both suites exited successfully.
All 372 workload windows reported zero failed transactions and case
totals reconciled. Seven cases were flagged for inconsistent elapsed
time or an overlong window. Host power logs show sleep during the
flagged case spans. The audit preserves every timing and explains why
affected pairs were excluded from the primary throughput tables.

## V2 read experiment

The source checkpoint is in `results/read-checkpoint.13GoTt`. It
contains revision `83d86916d0cf1b31027d34592eb50312e911608d`,
a source archive, the working-tree patch, and the untracked release
figures. No commit was made.

Representative million-row plans show the name query scanning one
million records and using just one LSM lookup for its primary-key
subquery. The age range used 71 suffix probes for 20 indexed fetches.
The email workload used 26 probes for two fetches of the same logical
row through separate index scans. The primary-key range used 23 probes
for 100 fetches.

A candidate that reused the buffer of a manifest directly encountered
during suffix bisection was discarded. Its matched short run dropped
secondary throughput from 23,185 to 21,566 TPS and range throughput
from 23,349 to 21,254 TPS.

The retained candidate keeps one positive suffix manifest hint in the
existing relation directory cache. The cached locator and the existing
directory-cache invalidation scope the hint to the published file. A
hit rereads the manifest, validates its identity and fences, and
falls back to suffix bisection if they fail to match. The hint keeps
no tuple data or negative lookup result. In the email trace, suffix
probes fell from 26 to 13, manifest reads from 26 to 14, and both
versions fetched two data blocks and returned one row. The other three
representative query traces had unchanged probe counts.

| Workload | PostgreSQL TPS | HybridDB control TPS | HybridDB hint TPS | Control to hint p95 ms |
| --- | ---: | ---: | ---: | ---: |
| Existing name | 223 | 23.30 | 25.00 | 286.126 → 179.729 |
| Age range | 44,967 | 6,560 | 8,676 | 0.886 → 0.778 |
| Secondary email | 51,867 | 26,690 | 30,003 | 0.210 → 0.189 |
| Primary-key range | 32,352 | 19,747 | 21,078 | 0.316 → 0.264 |

Throughput and p95 for the hint are medians of two candidate runs
bracketing one control. The email gains were +23.9% and +0.9%; its
p99 changed from 0.317 to 0.340 ms at the candidate median. The
PostgreSQL reference ran the same queries in a different order.
All runs used one million rows, four clients, five measured seconds,
two seconds of warmup and host sleep inhibition. Each window had zero
failed transactions. Timing for age, name and range is descriptive.
The traces do not identify a mechanism for gains in those workloads,
and there was no full sustained comparison in this experiment.

The assertion build passed the tail, generation, asynchronous staging,
pending B-tree, and background compaction fixtures. Those cover
indexed lookup after WAL replay, replacement publication, concurrent
DML, physical backup, and PITR. Phase 2 has not started.

### V2 existing-name planner investigation

Both optimized million-row fixtures had valid name indexes and 64
estimated distinct names. The sampled query uses a scalar subquery
as its equality key. Both planners estimated 15,625 result rows.
The sampled value, Alex Shah, returned 52,926 rows. A literal equality
used the most-common-value statistic and estimated 52,267 rows on LSM.
That query still chose a sequential scan.

The LSM default plan cost was 38,083 and its sampled execution took
161 ms. A diagnostic forced B-tree scan cost 48,161 and took 287 ms.
PostgreSQL could choose a bitmap heap scan. The LSM table AM does not
supply bitmap scan callbacks. These results do not support forcing the
existing-name index or changing the generic cost estimate on its own.

Earlier query traces remain informative for the other Phase 1 reads.
The age LIMIT query resolved 20 TIDs, read 14 data blocks and made
71 suffix probes. The 100-row primary-key range read three data blocks
and made 23 suffix probes. The email subquery and outer scan resolve
the same row in separate scans, where the retained manifest hint
reduced suffix probes from 26 to 13. Sparse age lookups and dense
primary-key ranges should be profiled separately before changing
read-ahead or tuple-fetch batching.

A sequential tuple-buffer experiment reused allocation in the heap tuple
slot, while still copying each packed record into aligned storage.
The first incremental image failed at initdb after the slot layout
changed. The clean optimized build initialized successfully and
completed all three trials. The experiment was removed because it
did not improve median existing-name throughput.

| Workload | Build | Median TPS | Median p95 ms | Median p99 ms |
| --- | --- | ---: | ---: | ---: |
| Existing name | PostgreSQL | 204.362 | 40.263 | 48.776 |
| Existing name | HybridDB with manifest hint | 27.622 | 158.708 | 192.624 |
| Existing name | Slot-buffer candidate | 27.587 | 157.392 | 184.447 |
| Missing name | PostgreSQL | 58,728.734 | 0.103 | 0.141 |
| Missing name | HybridDB with manifest hint | 62,256.557 | 0.095 | 0.118 |
| Missing name | Slot-buffer candidate | 59,425.290 | 0.103 | 0.131 |

Each build ran three 30-second windows per workload on the same million
rows, with the same indexes, four clients, five seconds of warmup and
host sleep inhibition. No failed transactions were reported. The
name-miss control uses the index path and is outside the changed
sequential scan path. The two latency percentiles are medians of
per-trial measurements.

The one-off Bloom diagnostic forced SINGLE with a budget sized for 64
expected distinct names. It recorded one rejection for a missing key.
After inserting that same name, the indexed equality returned row
1000001 and the rejection count held at one. The separate AUTO diagnostic
stayed in OFF for its first probe. The benchmark schema has name and
email indexes and no separate username column. These diagnostics
establish eligibility and correct publication for the tested text key.
They do not justify changing the default Bloom mode.

The manifest hint is preserved. The next read experiment should measure
page-local batched retrieval against the sequential plan for
high-cardinality hits, first quantifying tuple filtering and index
rechecks on an identical result set. Avoid forcing an index plan or
changing planner costs before that evidence exists. Phase 2 remains
out of scope for this pass.

The benchmark logs are under `results/`. PostgreSQL rounds are the
million-row directories beginning with 082511Z, 082801Z and 083050Z
in their UTC timestamp. HybridDB controls are 082632Z, 082922Z and
083210Z. Clean slot-buffer rounds are 083618Z, 083747Z and 083915Z.
The full directory names include the date and a unique suffix.

The clean assertion build of the slot-buffer experiment passed LSM SQL,
CRUD, upsert, asynchronous staging, Bloom, and pending B-tree fixtures,
plus 229 PostgreSQL SQL tests and 131 isolation tests. The candidate
passed correctness checks and was discarded on performance evidence.

### V2 direct logical-record location experiment

The control already caches a run and decoded data block per index
scan, a directory page per directory lookup, and one locator-scoped
suffix manifest hint per relation. The prototype added 256 exact
positive locations to that relation cache, about 6 KiB on ARM64.
Each entry held a stable key, manifest block, data-page ordinal and
record ordinal. A hit reread the current data page, checked the
page identity and checksum, and confirmed the exact key before
applying normal MVCC visibility. Stale candidates fell back to the
existing lookup. The map held no tuple bytes and required no WAL or
recovery rebuild. The existing relcache lifetime and locator check
bounded its ownership.

| Profile | Fetches | Suffix probes control → candidate | Manifest reads control → candidate | Data blocks control → candidate | Location hits |
| --- | ---: | ---: | ---: | ---: | ---: |
| Primary key | 512 | 5,997 → 5,997 | 5,997 → 5,997 | 512 → 512 | 0 / 512 |
| Secondary email | 1,024 | 5,997 → 5,997 | 6,509 → 5,997 | 1,024 → 1,024 | 512 / 1,024 |
| Age range | 10,240 | 58,016 → 56,427 | 58,016 → 56,427 | 7,245 → 7,329 | 305 / 10,240 |

Hit denominators include fetches served by preexisting scan caches.
All three result sets had identical SHA-256 output checksums. The
second email fetch skipped one manifest reread already covered by the
suffix hint. The age workload read 84 more blocks despite fewer
probes. The sampled 100-row primary-key range resolved three data
blocks with 23 suffix probes in both builds. The sampled existing-name
query still performed a full sequential scan and one indexed fetch
for its scalar subquery.

| Workload | Control / candidate median TPS | Control / candidate p95 ms | Control / candidate p99 ms |
| --- | ---: | ---: | ---: |
| Primary key | 35,462 / 23,883 | 0.179 / 0.422 | 0.317 / 1.587 |
| Secondary email | 29,340 / 27,407 | 0.234 / 0.241 | 0.443 / 0.474 |
| Age range | 8,653 / 10,003 | 0.804 / 0.690 | 1.065 / 0.861 |
| Existing name | 24.84 / 25.39 | 189.918 / 183.640 | 216.363 / 230.873 |
| Singleton insert | 11,134 / 11,778 | 0.526 / 0.461 | 0.782 / 0.682 |

These are two six-second trials per build with one million rows, four
clients, identical schema, indexes and seed, and sleep inhibition.
All windows reported zero failed transactions. Per-window container
memory peaks were similar. For example, email medians were 1,528.4
and 1,529.0 MiB. Insert WAL was 834 and 832 bytes per transaction.
These short runs do not isolate write or memory effects. Primary TPS
varied sharply between candidate trials (11,124 and 36,642), and
email throughput changed in opposite directions in the two pairs.
The saved manifest reads did not establish a repeatable end-to-end
benefit sufficient to retain the generalized cache.

Same-backend probes agreed after update, rollback, delete, vacuum,
compaction publication and truncate. Seven assertion-enabled LSM
fixtures passed, including concurrent snapshots, speculative updates,
generation replacement, backup, PITR and crash recovery. The
prototype was removed. The locator-scoped suffix hint remains.
For a future page-local experiment, focus on sparse age lookups and
measure data blocks per returned row. The dense primary range already
reuses its decoded block. Preserve index order and MVCC when evaluating
any bounded batch.

## Local project review and terminal demonstration

The [architecture review](docs/architecture-review.md) traces staging,
native and buffered B-tree access, logical TID resolution, Bloom
coverage, adaptation, WAL, and compaction. It links the historical
experiments and the screened four-scale comparison. The previously
reported LWLock/extension label was an unnamed tranche, and did not
identify relation-extension contention. A fresh bulk-insert profile
registered the HybridDB tranches in its observer and saw 302 MemTable
lock samples, three pending-batch lock samples, and two DataFileExtend
samples.

The disposable million-user demo at `scripts/demo-million` verified
primary and secondary plans, a missing key, INSERT, UPDATE and DELETE,
and a mixed read and indexed-update workload. In its five-second
verification run with four clients, it processed 66,301 transactions
with zero failures at 13,265 TPS. p50/p95/p99 latency was
0.304 / 0.566 / 0.891 ms. After immediate shutdown, the full row count
was 1,000,000 and the indexed signature matched the pre-crash signature
`1000000|500000500000|-5362044280461451069703`. That signature varies
with the concurrent updates. This is a demo measurement without a
PostgreSQL comparator.

A clean assertion build of the audited engine passed 20 HybridDB
fixtures, 229 PostgreSQL SQL tests, 131 isolation tests, and 632
recovery TAP assertions across 52 files. Local logs are under
`results/project-audit/`. The established four-scale comparison was
not repeated during the review.

### Staging-lock experiment

The registered wait names identified the MemTable lock as the largest
sampled wait in the four-client 32-row insert workload. A single change
materialized the input slot before acquiring that lock for single-row
table AM calls. This included the row-at-a-time path through the bulk
INSERT SELECT workload. The change kept the same key allocation,
stage publication, tuple visibility, WAL and COPY paths.

| Workload | Control TPS median | Candidate TPS median |
| --- | ---: | ---: |
| 32-row INSERT SELECT | 1,322 | 1,258 |
| Singleton insert | 9,884 | 11,133 |
| Two-workload maintenance-inclusive | 4,429 | 4,787 |

These are unfiltered medians from two nominal eight-second windows
per build. The second candidate bulk window took 8.95 seconds by
completed-transactions/TPS, compared with 8.09–8.16 seconds for the
other bulk windows. It is not a clean matched timing. The remaining
candidate bulk window reached 1,320 TPS, within the 1,310–1,333 TPS
control range. The singleton controls spanned 8,431–11,338 TPS.
The experiment did not establish a repeatable gain and was removed.
The next useful profile should break down MemTable lock hold time
between tail lookup, tuple construction, stage publication and WAL
before proposing changes to key allocation or concurrency.

The experimental build passed targeted SQL, sorted COPY index batching,
upsert, CRUD and asynchronous staging fixtures before removal. The
audited kernel remains the full-regression-tested build with the
validated batching, B-tree fallback and locator-scoped suffix hint.

### MemTable timing and locality investigation

The previously modified directory header is now included in HEAD.
The two untracked sustained benchmark graphs remain present.

A disposable timing build sampled approximately one in 128 insertion
batches. Each sample reports microseconds. Acquisition wait includes
stage lookup before the lock, and hold time runs from acquisition
through publication. Tuple materialization is included in staging,
and run WAL finalization is included in publication. WAL here
measures Generic WAL finalization inside the run path, excluding
transaction commit and its durability flush.

| Clients | Samples | Acquire p50 / p95 | Hold p50 / p95 | Arena init p50 | Tail p50 | Tuple materialization p50 | Stage loop p50 | Publication p50 | Run WAL p50 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1,896 | 0.12 / 0.21 | 7.71 / 13.75 | 0.04 | 1.56 | 0.04 | 0.17 | 5.88 | 2.71 |
| 4 | 2,655 | 0.38 / 138.29 | 11.54 / 23.42 | 0.08 | 2.46 | 0.04 | 0.21 | 8.79 | 4.46 |
| 8 | 2,582 | 65.56 / 461.67 | 12.04 / 24.25 | 0.12 | 2.79 | 0.08 | 0.33 | 9.08 | 4.75 |

The profile used 32-row INSERT SELECT transactions on a one-million-user
load. The engine assigns relation locators to 16 shared shards. Distinct
relations can proceed independently when their hashes land on different
shards. A single relation deliberately shares the lock across tail-based
TID allocation and WAL-backed publication. More shards would not split
that single-relation workload. Shortening validated work inside the lock
is a smaller experiment than decoupling the ordered append and key
allocation contracts. Arena initialization resets metadata and tuple
materialization was a small part of the sampled hold time.

The inline-tail candidate decoded an inline run from the buffer it had
already identified and checksummed in LsmRunLastKey. The existing path
reopened that exact page through LsmRunNext. The candidate kept the page
identity, checksum and fence checks, TID ordering and publication
contract. Each build ran two eight-second windows per concurrency
with four Docker CPUs, the same seed and settings, and sleep inhibition.
Both started with one million rows. Workload writes accumulated within
each build in the order 1, 4, 8, 8, 4, 1 clients.

| Clients | Control TPS median | Candidate TPS median | Control / candidate mean latency median (ms) |
| ---: | ---: | ---: | ---: |
| 1 | 829.5 | 853.0 | 1.242 / 1.176 |
| 4 | 1,248.0 | 1,159.8 | 3.210 / 3.449 |
| 8 | 1,106.0 | 1,217.4 | 7.250 / 6.572 |

All 12 timed windows reported zero failed transactions and were within
0.01 seconds of the requested duration by transactions divided by TPS.
The four-client result regressed and the eight-client result improved.
The mixed result did not justify retaining the kernel change.

#### Page-local trace experiment

A disposable tracing build recorded physical data blocks and whether
each lookup read a new block. An offline pass counted distinct pages
within contiguous groups of index hits. It estimates data-page reads
for idealized batch processing with output restored to index order.
It does not measure end-to-end performance or include the cost of
prefetching, resolving future TIDs, buffering tuples or rechecks.

| Trace | Indexed fetches | Actual data-block reads | Ideal distinct blocks within each query |
| --- | ---: | ---: | ---: |
| 32 age LIMIT queries | 640 | 398 | 398 |
| 32 secondary email statements | 64 | 64 | 32 |
| Forced index plan for one common name, excluding the scalar lookup | 52,926 | 17,566 | 17,566 |

The 100-row primary-key range had already shown reuse with three data
blocks in the earlier representative plan. For age and common name,
the existing index order and decoded-block reuse already captured the
sampled page locality. For email, the ideal combines an inner and
outer scan with an execution dependency. It is not equivalent to
ordinary lookahead within one index scan. These traces do not support
adding executor batching or another location cache.

A bitmap-style path for high-match names remains a possible alternative
to the sequential plan. Native heap bitmap callbacks operate on
physical block and offset groups. LSM would need a logical TID to page
resolution pass, exact-key verification, a lossy recheck contract and
MVCC visibility for current tuple versions. The forced index trace
already visits each touched data block once. Any gain must come from
less key resolution, tuple processing or filtering, alongside a
comparison against the current sequential plan. No bitmap or planner
setting was changed.

The sustained Bloom and adaptive-write ablations remain the evidence
for those policies. This experiment did not change mode selection,
filter budgets or index buffering. Raw timing and trace logs are in
`results/lock-and-locality/`. No sustained rerun or new demo result is
attributed to these discarded changes.

The inline-tail candidate passed six assertion-enabled fixtures covering
compact tail writes, asynchronous materialization, pending-worker
recovery, concurrent CRUD, generation replacement and background
compaction before it was removed. The retained engine code matches HEAD.

### Local release verification

The final publication review traced `LsmStagePublish` through
`LsmRunAppendStaged` and `GenericXLogFinish`. The staged append already
WAL-logs multiple tuples per page operation and amortizes page allocation
across transactions. The 4.46 µs median WAL-finalization measurement
includes delta or image processing and buffer publication, and excludes
commit flushing. The measured 8.79 µs publication interval also covers
work outside that finalizer. Independent relations can use different
stage shards. A single relation still needs serialized key allocation
and tail ordering. No candidate from this review justified changing
these contracts. See the [release architecture decision](docs/research-report.md#completion-status).

On 17 December 2026, a clean optimized ARM64 container build ran
`HYBRIDDB_DEMO_SECONDS=10 caffeinate -is hybriddb/scripts/demo-million`
with four clients and checksums, `fsync`, synchronous commits, and full
page writes enabled. The mixed primary-key read and indexed age update
workload completed 124,711 transactions at 12,468.13 TPS with zero
failures. P50, P95, and P99 were 0.294, 0.603, and 0.974 ms. The primary
and secondary email plans used B-tree indexes. The same indexed count,
ID sum, and full-row hash sum survived immediate shutdown and WAL
recovery (`1000000|500000500000|-5640506844478984894710`). This is a
standalone demonstration. The sustained comparisons and ablations
remain the evidence for cross-engine performance and component costs.

The assertion-enabled run passed 20 HybridDB fixtures, 229 PostgreSQL
SQL regression tests, 131 isolation tests, and 632 assertions across 52
recovery TAP files. HybridDB fixtures included buffered-index concurrency
and recovery, rewrite backup and PITR, and background compaction.
Local logs are in `results/local-release/demo.log` and
`results/local-release/tests.log`. The sustained SVGs were checked as
valid XML and remain linked from the release documentation.

### Append-run directory for indexed reads

The relation access-method cache now holds up to 128 sorted append-run
descriptors alongside the compacted generation directory. Each entry
describes one validated manifest and up to three data-block fences.
Exact record lookup and MVCC still run against the selected data page.
Keys outside the known ranges use the original physical search, with
the neighboring descriptors narrowing its bounds. The lower bound
includes the previous manifest because the last fence can grow in place.

The locator binds both the compacted directory generation and the
descriptors to the same main fork. Whole-file replacement changes the
locator, and in-place truncation explicitly forgets the directory. An
append can extend a fence without moving a covered key. Freezing,
materializing, and sealing preserve the recorded block offsets. Aborted
rows stay subject to the usual MVCC checks. Reads learn entries from
validated manifests. Restart, restore, and eviction use the same
rebuild path, with no on-disk format change, extra WAL, or writer-side
publication update.

The optimized build passed the new append-directory fixture and the
existing asynchronous staging, generation replacement, compact tail,
pending B-tree, and run recovery fixtures.

The local comparison uses three matched seeds on optimized ARM64
builds of the starting kernel and the append-directory candidate. Each
workload starts from a clone of the same million-row fixture within
its trial. Measurements use four clients, a five-second warmup, and
30 measured seconds with checksums, `fsync`, `synchronous_commit`, and
`full_page_writes` enabled. The write runs warm the fixture with reads
before inserting. The driver alternates image order across pairs and
inhibits host sleep. Probe traces and directory lookup timing run
separately from the throughput measurements.

All 30 measured runs passed the elapsed-time and zero-failure checks.
The values below are medians of three trials per build. Latencies are
in milliseconds.

| Workload | Starting TPS | Candidate TPS | Change | P95 before → after | P99 before → after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Primary-key read | 35,503 | 33,614 | −5.3% | 0.152 → 0.175 | 0.264 → 0.287 |
| Secondary email | 28,743 | 32,094 | +11.7% | 0.210 → 0.173 | 0.396 → 0.293 |
| Age range with `LIMIT 20` | 7,918 | 25,916 | +227.3% | 0.847 → 0.212 | 1.344 → 0.338 |
| Singleton insert | 10,646 | 10,025 | −5.8% | 0.574 → 0.596 | 0.952 → 0.970 |
| 32-row insert | 1,200 | 1,154 | −3.8% | 4.327 → 5.446 | 6.788 → 10.930 |

Separate seeded traces ran 6,144 queries per read workload per build.
Suffix probe pages fell from 72,134 to 34,211 for both point workloads,
and from 709,160 to 2,042 for age ranges. Secondary email manifest reads
fell from 78,278 to 34,211. Data-block counts agreed between the builds.
Direct hits accounted for 1.8% of primary-key, 50.9% of secondary-email,
and 99.5% of age directory resolutions, excluding scan-local run reuse.
The populated directory raised used bytes in the backend cache memory
context by 8,064 per fixture relation without growing its allocated
size in these traces. Median WAL bytes per singleton transaction were
833.19 before and 833.06 after. For 32-row inserts they were 24,987.36
and 24,994.10. The median throughput regressions remain visible despite
near-identical write WAL volume. Singleton performance varied by pair,
and the 32-row insert was slower in each pair.

An otherwise identical instrumented build timed the in-memory search
separately. Median hit/miss costs including timer overhead were 209/125 ns
for primary-key reads (26 hits), 125/208 ns for secondary email, and
42/42 ns for age ranges. The rerun of the expanded append-directory
fixture and the native B-tree fixture passed. Raw logs, the matched
driver, and the analysis are under `results/append-directory/`.

### Append-directory regression follow-up

The experiment allocated the append array on first indexed admission,
skipped directory lookups and admission for non-index fetches, reused
the lookup position on insertion, and decoded a manifest from the
already-validated buffer when the suffix probe landed directly on it.
The original directory only learned entries through lookup. Pure inserts
used the generation header and `LsmRunLastKey` under the MemTable lock.
They did not maintain the append array per tuple. The eager array
allocation on first relation access was the direct insert-path change.

Three 30-second trials per build and workload used a million-row
fixture, identical durable settings, four clients, and rotated build
order. All 45 measurements passed their duration and zero-failure
checks. Median TPS were:

| Workload | Original kernel | Current directory | Experiment |
| --- | ---: | ---: | ---: |
| Primary-key read | 38,809 | 36,632 | 37,223 |
| Secondary email | 34,481 | 34,463 | 30,777 |
| Age range | 9,300 | 27,892 | 25,969 |
| Singleton insert | 11,053 | 11,452 | 9,970 |
| 32-row insert | 1,338 | 1,377 | 1,286 |

The experiment increased median primary-key TPS by 1.6% relative to
the current directory, while raising P99 from 0.189 to 0.209 ms. It
reduced secondary-email and age-range throughput by 10.7% and 6.9%,
respectively. The current directory's previous write regressions did
not reproduce. Bulk P99 was 5.654 ms for the original kernel, 5.543 ms
for the current directory, and 6.280 ms for the experiment. Median WAL
per bulk transaction was approximately 25 KB across all three images.

The experiment failed the retention criteria. The working-tree kernel
was restored to the append-directory candidate at `87b2dca768`.
The historical and follow-up measurements are preserved under
`results/append-directory/` and `results/append-directory-followup/`.

The separate instrumented point-read run resolved 8,192 seeded keys per
build. Median TID-resolution time was 39.83 µs for the original kernel,
30.71 µs for the current directory, and 28.92 µs for the experiment.
The directory halved suffix probes. The experiment removed another
12,158 separate manifest reads. These timings rule out a slowdown in
median TID resolution as the explanation for the current directory's
lower end-to-end point-read TPS. The trials did not isolate the rest
of that difference.

In the separate 12-second bulk profile, original/current/experimental
transaction P99 was 6.853/8.083/5.508 ms. Average WAL sync time was
0.266/0.370/0.239 ms per sync. MemTable hold P99 was
51.17/50.75/47.00 µs and acquisition-wait P99 was
258.46/237.13/237.96 µs. The higher bulk tail coincided with slower WAL
sync in that profile. The matched 30-second results did not reproduce
the earlier bulk regression, and these observations cannot attribute
the earlier tail to a single cause. Only the corrected disposable
timer output in `bulk-profile-valid/` is used for these timings.

Focused append-directory, native and pending B-tree, staging,
generation, tail, and run-recovery fixtures passed on the experiment.
The append-directory fixture passed again on the restored candidate.

### Native logical-TID bitmap scans

LSM now supplies the PostgreSQL 17 bitmap table access callbacks.
The B-tree bitmap path repacks a logical key into a transient bitmap
group of `MaxHeapTuplesPerPage` keys. The TIDBitmap page number is 64-bit
so every existing logical TID remains representable. BitmapAnd and
BitmapOr operate on the same keys through the native TIDBitmap. On
exact groups, the LSM callback reconstructs the original TID and uses
`lsm_fetch`. On lossy groups, it streams the relevant fences and blocks
in key order, returning visible versions for executor predicate recheck.
The bitmap's reported `Heap Blocks` count describes logical groups.

The existing B-tree drain makes eligible pending entries searchable
before each bitmap index scan. Relation locks protect the file
generation, and ordinary MVCC snapshots protect visibility across
concurrent mutations. The executor skips physical bitmap prefetch for
LSM. Parallel LSM scans remain excluded. Bitmap costing charges an
extra page-cost component for LSM run resolution per estimated data
page. Stored TIDs, existing indexes, and the append-run directory
require no migration.

`scripts/test-lsm-bitmap` compares complete results including logical
TIDs against sequential scans. It covers exact and lossy groups,
BitmapAnd and BitmapOr, pending B-tree entries, a concurrent CRUD
transaction under a repeatable-read snapshot, compaction publication
locking, and exact and lossy results after compaction.

The 12-second million-row screen used four clients, prepared generic
plans, a shared seed and identical indexes and durability settings.
All three modes returned the same signature for the representative
52,926-row name and recorded zero transaction failures.

| Mode | TPS | P50 / P95 / P99 (ms) |
| --- | ---: | ---: |
| Original LSM sequential scan | 27.28 | 144.77 / 163.41 / 177.09 |
| LSM bitmap scan | 20.85 | 195.86 / 251.02 / 282.70 |
| PostgreSQL bitmap heap scan | 237.45 | 14.37 / 37.47 / 43.67 |

The LSM bitmap was 23.6% slower than the sequential path on this
workload. The screen failed the gate for three matched 30-second
trials. Local screening plans, raw latency logs and fixture output
are in `results/lsm-bitmap/`.

After the LSM bitmap cost adjustment, the million-row prepared name
query selected a sequential scan by default. A selective primary-key
or email disjunction still selected BitmapOr and Bitmap Heap Scan.
The final build passed the bitmap, buffered B-tree, native B-tree,
generation, and append-directory fixtures. It also passed all 229
PostgreSQL SQL regression tests and 131 isolation tests.

### Run-oriented exact bitmap retrieval

Three instrumented executions of the million-row name query returned
52,926 rows each. The original bitmap path resolved 7,000 runs and
decoded 17,566 data blocks per execution. The following are median
exclusive stage times in milliseconds, with the executor row showing
the residual outside bitmap construction and table fetch. The timers
run in a disposable build. `EXPLAIN ANALYZE` excludes client transfer.

| Stage | Original bitmap (ms) |
| --- | ---: |
| B-tree bitmap construction | 1.12 |
| Run and manifest lookup | 188.80 |
| Data-block reads, checksum checks, and decoding | 66.65 |
| Other logical TID lookup work | 4.17 |
| MVCC visibility checks | 1.20 |
| Tuple allocation and copy | 2.70 |
| Remaining fetch logic and timing overhead | 5.64 |
| Residual executor work and measurement overhead | 8.72 |
| Total execution | 278.82 |

The run-oriented path consumes already ordered exact bitmap keys. It
retains the current run and decoded block, and follows up to eight
physical pages for nearby keys before falling back to the
existing directory lookup. It applies the same record and visibility
checks to matches in the decoded block. Exact scans with an assigned
transaction ID retain the existing per-TID fetch path for self-mutation
visibility. Lossy bounds and executor rechecks use the existing path.

The 12-second, four-client million-row screen returned the same
52,926-row signature in all three modes. All ran with zero failed
transactions. Original bitmap, run-oriented bitmap and sequential
throughput were 20.37, 54.20 and 26.61 TPS. The corresponding P99s were
299.76, 107.42 and 206.86 ms. The targeted fixture passed, including an
exact bitmap in a read-only repeatable-read transaction across an
external update and delete, with no transaction ID assigned to the
reader. The screen justified matched 30-second comparisons.

The follow-up used three matched seeds and rotated the three modes
across fresh million-row fixtures. All nine runs passed their duration
checks with zero failed transactions and the same result signature.
The bitmap arms explicitly selected bitmap scans. The existing
conservative planner costing remains in effect for ordinary planning.

| Name query mode | Median TPS | Median P50 / P95 / P99 (ms) |
| --- | ---: | ---: |
| LSM sequential scan | 27.89 | 141.58 / 157.71 / 173.71 |
| Original LSM bitmap | 20.65 | 196.16 / 270.11 / 282.28 |
| Run-oriented LSM bitmap | 55.24 | 71.84 / 98.74 / 104.60 |

The follow-up instrumentation advanced over 7,064 run manifests and
used the existing fallback once, without physical suffix probes in
the representative query. It decoded the same 17,566 data blocks and
returned the same 52,926 records. Median run seeking took 10.95 ms,
block reading and validation took 71.38 ms, and total execution took
95.15 ms. In the matched screen's representative plan, shared-buffer
hits fell from 168,035 to 24,681 while physical reads stayed at 24.

The remaining measured cost is primarily in reading and validating
the data blocks. `LsmRunReadBlock` validates and copies the run page
payload, then `LsmBlockOpen` verifies the nested block checksum and
checks its entry directory. A separate design could use a pinned,
validated block view and a unified integrity check, with invalidation
tied to modifications and file replacement. That work would require
its own recovery and concurrency validation. The current retrieval
change keeps both validations and the existing storage format.

Local raw logs, instrumentation and matched results are in
`results/lsm-bitmap-run/`.

### Shared-buffer views for exact bitmap retrieval

The run-oriented name query opened 17,566 packed data blocks in each
of three instrumented million-row executions. Median block-path times
were 6.17 ms for buffer access, locking and release, 20.35 ms for
outer-page validation, 29.48 ms for payload copying, 17.95 ms for the
inner header and checksum, and 0.99 ms for the entry directory.

The exact bitmap path now validates packed blocks from a pinned and
share-locked buffer and copies only matching visible tuples into a
scan-local batch. It releases the lock and pin before returning any
tuple to the executor. Blocks that span bitmap groups keep the existing
private view, so the next group can reuse it without validation again.
Raw staging pages still pack into scratch space. If the reader acquires
a transaction ID, unread batch contents are discarded and the existing
per-TID path resumes after the last tuple returned. The page and block
checksums, record-directory checks, and storage format are preserved.

The candidate's path-controlled name screen reached 72.39 TPS against
53.04 TPS for the copied-block version. The primary-key and age screens
measured +3.5% and −1.3%, respectively. A separate planner experiment
priced one additional run-page access per two estimated data pages,
based on the earlier profile's 7,064 run manifests per 17,566 data
blocks. This made the million-row prepared name query choose bitmap
retrieval without a forced scan setting. Its short natural-plan screen
reached 68.63 TPS.

The three matched 30-second trials used the earlier bitmap implementation
as the block-copy control and the unforced bitmap plan for the candidate.
All 18 workload runs passed the timing and zero-failure checks. The name
query returned the same data signature on both builds.

| Workload | Control TPS | Candidate TPS | P95 before → after (ms) | P99 before → after (ms) |
| --- | ---: | ---: | ---: | ---: |
| Existing name | 49.47 | 69.63 | 110.43 → 77.42 | 148.34 → 91.33 |
| Primary key | 38,172 | 35,839 | 0.139 → 0.146 | 0.184 → 0.228 |
| Age range | 31,680 | 28,695 | 0.169 → 0.190 | 0.217 → 0.308 |

The candidate profile opened the same 17,566 blocks and borrowed 15,242
directly. Median payload-copy time fell to 4.05 ms. Buffer access and
release, outer-page validation, inner checksum and header checks, and
entry-directory validation took 7.40, 27.56, 18.72 and 1.06 ms. Both
checksums still execute. The isolated primary-key and age checks use
ordinary B-tree index scans and alternate binaries on the same fixture
without a preceding name workload. In that counterbalanced check,
median primary-key TPS was 36,678 before and 39,804 after. Age-range
TPS was 30,650 before and 31,670 after. The lower throughput in the
ordered mixed suite did not reproduce in the isolated check. Its cause
was not established.

The candidate and the planner adjustment are retained. The bitmap
fixture verified a concurrent writer could update the same block while
the reader was paused in an executor expression, plus an executor-side
write that required abandoning the unread batch. It also verified raw
staging before and after materialization, lossy and exact results,
rechecks, and compaction. Both checksum-failure cases were rejected
independently by the locked block reader. Crash recovery and the
pending-index fixture passed. Raw files and summaries are in
`results/lsm-bitmap-block/`.

### Concurrent writer preparation and ordered publication

Independent physical append lanes are incompatible with the current
lookup and allocation rules. `LsmRunLastKey` derives the allocation
high-water mark from the last physical run. `LsmRunFind` bisects the
physical suffix by monotonically increasing key fences, and compaction
uses that order for bounded catch-up. Assigning keys under unrelated
locks or publishing reserved ranges out of physical order would break
those rules. A format that allowed independent publication would need
durable key-range reservation and a recovered directory whose key order
is independent of physical block order. The current work keeps the
existing file and WAL formats.

The optional `lsm.writer_lanes` path reserves bounded slots for plain
one-row inserts when asynchronous staging and stage batching are active.
Writers serialize their records before acquiring the MemTable lock.
One publisher assigns final logical TIDs and groups ready rows for the
same locator into the existing ordered append. The owning executors
continue into native index insertion only after publication succeeds.
Speculative insertions, successor versions, multi-insert batches, and
overflow use the existing path.

Each row retains its owner's XID. A publisher can include only XIDs no
newer than its own, because recovery advances the next XID using the
Generic WAL record header. Each owner inherits the publication LSN
before returning to SQL so synchronous commit still flushes the required
WAL even on a table without indexes. A canceled owner releases or
abandons its lane according to whether publication has started. A
publisher error fails the whole claimed group instead of retrying a
possibly WAL-logged insert. Index references, mutations, materialization
and compaction continue using the existing ordered-generation rules.

The assertion fixture forced a grouped publication on a table without
indexes and exercised cancellation, an error after row WAL, and an
owner commitment after the publisher rolled back. The after-WAL error
first exposed an interrupt-count assertion during manual LWLock
release. The error path now marks the group failed and lets PostgreSQL
release the lock during transaction abort. The corrected fixture and
concurrent CRUD, savepoint, uniqueness, native and buffered index,
Bloom, stable-TID, compaction, and crash checks passed.

The eight-second million-row screen ran each case on the same Docker
limits and durable settings. All 24 measurements passed their timing
checks with zero failed transactions. The values show TPS before →
with lanes enabled.

| Clients | Singleton inserts | 32-row inserts | Mixed read, update and insert |
| ---: | ---: | ---: | ---: |
| 1 | 6,178 → 4,943 | 1,055 → 897 | 4,855 → 4,446 |
| 4 | 11,463 → 8,391 | 1,404 → 1,517 | 11,928 → 6,319 |
| 8 | 17,014 → 13,648 | 1,381 → 1,532 | 18,889 → 11,335 |
| 16 | 23,502 → 21,969 | 1,394 → 1,238 | 20,040 → 17,645 |

At eight clients, bulk WAL per transaction fell from 24,975 to
24,403 bytes. Bulk P99 rose from 8.77 to 13.46 ms. The small WAL
savings and higher tail latency do not establish a general publication
throughput improvement. The ready lanes can prepare independently,
but the current prototype still serializes physical publication and
contributors still join the same lock queue before receiving completion.

A reversed, same-binary eight-client screen confirmed the weakness.
With lanes off and on, singleton TPS was 16,402 / 15,651, bulk TPS was
1,387 / 1,440, and mixed TPS was 18,894 / 14,908. Bulk P99 was
9.27 / 19.00 ms. This failed the longer-trial gate. The first prototype
is saved with its test and source under `results/lsm-writer-lanes/`.

The follow-up coordinator separates the compact lane descriptors from
their payloads and elects an eligible publisher among ready waiters.
Contributors wait on a shard-local condition variable for publication
completion. Only the elected publisher enters the ordered MemTable
lock queue. Election favors the newest ready XID for the same locator,
preserving the WAL high-water rule. An uncontended insert can publish
directly without reserving a lane. Cancellation relinquishes a reserved
leadership slot and wakes the remaining writers. Physical allocation,
run ordering, WAL durability and owner-specific transaction visibility
retain the earlier group contracts.

The coordinator passed both optimized and assertion-enabled targeted
fixtures. The strengthened assertion fixture exercised publication
handoff, cancellation during publication, publisher errors after WAL,
rollback of the publisher with a surviving committed owner, cancellation
before the elected publisher acquires the physical lock, and re-election.
It also checked concurrent CRUD, savepoints, rollback, uniqueness,
ordered buffered-index retrieval, shared Bloom coverage, stable TIDs,
compaction and immediate-restart recovery.

The second eight-second screen reversed the order of the variants.
All 24 million-row trials passed the duration checks and reported zero
failed transactions. TPS values are baseline to coordinator.

| Clients | Singleton inserts | 32-row inserts | Mixed read, update and insert |
| ---: | ---: | ---: | ---: |
| 1 | 6,246 → 6,084 | 1,001 → 1,131 | 4,383 → 5,408 |
| 4 | 8,133 → 11,680 | 1,312 → 1,629 | 9,777 → 12,758 |
| 8 | 16,545 → 16,556 | 1,383 → 1,887 | 19,346 → 19,682 |
| 16 | 23,452 → 19,570 | 1,347 → 2,205 | 21,553 → 20,812 |

The bulk results at eight and sixteen clients warranted longer trials.
The singleton and mixed results motivate keeping the experimental setting
opt-in. The one-client bulk case does not exercise sustained writer
cooperation and the short four-client comparisons require further
measurements before making general throughput claims.

Three matched 30-second bulk trials at each concurrency used a fresh
million-row database for each variant, seeds 432–434, alternating order,
identical four-CPU/4 GiB limits, checksums, synchronous commit, fsync and
full-page writes. All 12 measurements passed elapsed-time validation
and reported zero failed transactions. Host sleep was prevented by
`caffeinate -is`. Median results follow.

| Clients | Metric | Baseline | Coordinator | Change |
| ---: | --- | ---: | ---: | ---: |
| 8 | TPS | 1,317.61 | 1,855.46 | +40.82% |
| 8 | P95 (ms) | 8.174 | 5.716 | -30.07% |
| 8 | P99 (ms) | 11.507 | 8.272 | -28.11% |
| 8 | WAL bytes/transaction | 24,946 | 22,827 | -8.50% |
| 16 | TPS | 1,335.78 | 2,283.95 | +70.98% |
| 16 | P95 (ms) | 16.360 | 13.681 | -16.38% |
| 16 | P99 (ms) | 20.699 | 18.873 | -8.82% |
| 16 | WAL bytes/transaction | 24,944 | 22,179 | -11.09% |

Individual paired TPS improvements were 40.82%, 26.63%, and 45.37%
with eight clients, and 55.21%, 67.77%, and 82.86% with sixteen clients.
These are foreground transaction measurements with background workers
running. They establish a repeatable concurrent bulk benefit, while
maintenance-inclusive throughput and the singleton/mixed short-screen
tradeoffs remain unqualified for default activation.

Retained locally as an experimental opt-in (`SET lsm.writer_lanes = on`),
with the default off. Code changes are in `lsm_stage.c`, `lsmam.c`,
`lsm_stage.h` and `guc_tables.c`; the targeted executable fixture is
`scripts/test-lsm-writer-lanes`. The existing read improvements remain
intact. The fixed-size lane pool adds approximately 1 MiB of shared
memory across the sixteen shards. Existing serialized publication is
still used because logical key reservation and suffix run fences are
physically ordered. Independently published runs would require a durable
reservation highwater and directory coverage independent of physical
append order. That storage-format redesign is deferred.

Raw measurements, scripts, targeted logs, and the preserved coordinator
patch are in `results/lsm-writer-coordinator/`. The full regression suite
and complete benchmark matrix were outside this experiment's scope.

### Adaptive writer coordination

`lsm.writer_lanes` now accepts `off`, `on`, and `auto`. The default is
`off` and the existing Boolean spellings remain accepted. AUTO requires
`lsm.adaptive_writes = on` alongside the existing asynchronous staging
and batching eligibility checks. The first tuple of each relation/command
uses the original path. A backend-local command counter selects sampled
original-path publications on rows 2, 10, 18, and 26 of a 32-row insert.
The controller measures actual MemTable LWLock waiting and publication
elapsed time and inspects the bounded ready queue for the same locator.
A bounded score and separate enable/disable thresholds provide hysteresis.
The per-backend policy resets on locator changes. Existing queued requests
complete under their original publication protocol, so mode changes only
select the path of future requests. Single-row commands avoid the policy
sampling, locks, clocks and lane allocation overhead.

The assertion fixture passed the original group fault-injection cases and
an adaptive-specific test that deliberately blocks the second row of a
multi-row insert before it acquires the publication lock. It observes
AUTO selecting coordinated publication and verifies the resulting rows.
The concurrent CRUD portion also exercises explicit OFF and ON overrides,
rollback, savepoints, uniqueness, ordered secondary-index retrieval,
Bloom coverage, stable TIDs, compaction and immediate-restart recovery.

Two three-mode million-row screens covered singleton, 32-row and mixed
workloads at 1, 4, 8 and 16 clients. All 72 eight-second measurements
reported zero failed transactions and passed elapsed-time checks. The
second screen uses the refined inline first-row guard and direct LWLock
wait measurement. Results varied considerably between fresh-cluster
runs, including negative singleton/mixed comparisons even when AUTO
used the original path. The final screening TPS values follow.

| Clients | Workload | OFF | ON | AUTO |
| ---: | --- | ---: | ---: | ---: |
| 1 | Singleton | 4,249 | 3,717 | 4,342 |
| 1 | 32-row | 971 | 775 | 731 |
| 1 | Mixed | 5,185 | 2,646 | 3,687 |
| 4 | Singleton | 11,428 | 6,612 | 7,679 |
| 4 | 32-row | 1,168 | 1,064 | 1,192 |
| 4 | Mixed | 9,217 | 7,718 | 8,615 |
| 8 | Singleton | 10,878 | 8,460 | 11,667 |
| 8 | 32-row | 1,330 | 986 | 1,215 |
| 8 | Mixed | 16,666 | 10,879 | 13,349 |
| 16 | Singleton | 20,410 | 20,216 | 15,347 |
| 16 | 32-row | 976 | 2,113 | 1,633 |
| 16 | Mixed | 16,951 | 20,171 | 16,108 |

The raw results, latency and WAL summaries, reproducible scripts and
final source patch are preserved in `results/lsm-writer-adaptive/`.

The final same-server comparison alternated OFF and AUTO using fresh
FILE_COPY clones of the same checked million-row database, with seeds
443–445, the same resource limits and durability settings. All 36 trials
completed successfully with zero failed transactions and validated wall
times. The 16-client bulk pairs each measured 30 seconds, the 8-client
bulk and 16-client singleton/mixed checks measured 12 seconds, and the
8-client singleton/mixed checks measured eight seconds. Host sleep was
prevented throughout. Median TPS and median paired percentage change
are reported separately because the trial medians need not come from
the same pair.

| Clients | Workload | OFF median TPS | AUTO median TPS | Median paired TPS change |
| ---: | --- | ---: | ---: | ---: |
| 8 | Singleton | 12,980 | 14,545 | +11.57% |
| 8 | 32-row | 1,200 | 1,432 | +41.94% |
| 8 | Mixed | 15,038 | 12,026 | -18.43% |
| 16 | Singleton | 18,102 | 21,982 | -5.12% |
| 16 | 32-row | 1,189 | 1,707 | +34.86% |
| 16 | Mixed | 15,698 | 14,632 | -1.96% |

| Clients | Bulk metric | OFF median | AUTO median |
| ---: | --- | ---: | ---: |
| 8 | P95 (ms) | 10.072 | 9.081 |
| 8 | P99 (ms) | 15.498 | 15.435 |
| 8 | WAL bytes/transaction | 24,950 | 23,195 |
| 16 | P95 (ms) | 19.034 | 16.404 |
| 16 | P99 (ms) | 39.509 | 37.910 |
| 16 | WAL bytes/transaction | 24,935 | 22,560 |

At sixteen clients all three 30-second paired bulk improvements were
positive (+54.50%, +34.86%, +22.23%). The eight-client bulk pairs were
+46.07%, -19.41%, and +41.94%. Thus AUTO preserves a repeatable bulk
benefit at sixteen clients, while its eight-client results are variable.
The mixed eight-client pairs (-3.26%, -18.43%, -20.03%) do not meet the
no-regression objective. Mixed workload transactions use single-row
inserts and successor updates, which are excluded from coordinated
publication by the eligibility checks. The cause of the observed mixed
regression remains unconfirmed. These foreground measurements do not
establish maintenance-inclusive throughput.

Keep AUTO available as an explicit experimental mode with the default
OFF, preserving the validated explicit ON coordinator for known bulk
workloads. Default activation remains unwarranted by these data. Full
regression and recovery matrices remain outside this targeted experiment.
The final assertion fixture passed, including deterministic selection,
overrides, fault injection and immediate-restart recovery. All existing
read optimizations and physical storage formats were preserved. The
same-server results and raw logs are in
`results/lsm-writer-adaptive/paired-summary.txt` and the corresponding
`paired-*` directories.

## Final integrated release validation

December 19, 2026. The frozen kernel revision is
`be3894482e977b684a144ed0a1153c766a852f0e`. Clean optimized and
assertion-enabled ARM64 builds completed, tagged
`hybriddb-modified:final-integrated` and
`hybriddb-modified:final-integrated-assert`. No kernel source changed.

The source review verified native B-tree and shared adaptive Bloom
integration, asynchronous LSM staging and materialization, the
append-run directory, exact and lossy native bitmap callbacks,
run-oriented bitmap retrieval through `LsmRunOpenBlockLocked`, automatic
bitmap costing, and coordinated writer publication with OFF/ON/AUTO
selection. Writer mode OFF remains the default. AUTO is opt-in because
its mixed workload evidence is inconclusive or negative.

The independent arithmetic audit re-read the raw pgbench logs for all
108 adaptive windows and the twelve sustained coordinator windows.
Every measured window reconciled its duration and zero-failure count.
For explicitly enabled coordination, 16-client bulk TPS improved
70.98% by the ratio of medians and 67.77% by the median paired change.
For AUTO, the corresponding 16-client bulk values are 43.52% and 34.86%.
The 8-client AUTO bulk values are 19.39% and 41.94%, respectively.
Both estimators are reported separately in the research report. The raw
arithmetic audit is `results/final-integrated/benchmark-arithmetic.txt`.

The assertion-enabled build passed all 24 HybridDB fixtures, including
the million-user update/recovery fixture, append-directory, exact/lossy
bitmap, buffered B-tree, adaptive Bloom, writer coordination,
compaction, physical backup and PITR fixtures. The first Bloom fixture
run returned the expected SQL results, but natural bitmap planning
bypassed the native B-tree Bloom counters in the tiny text-table test.
The fixture now explicitly selects the native index scan for its Bloom
counter assertions and preserves diagnostics on failure. The corrected
fixture passed. No kernel fix was necessary. The remaining tests passed
on the same assertion build. PostgreSQL SQL regression passed all 229
tests, isolation all 131 tests and recovery TAP all 632 assertions
across 52 files. The pinned original PostgreSQL image separately
passed all 229 SQL regression tests and the baseline SQL fixture.
The million-row fixture recovered the indexed signature
`1000000|500000500000|4807624670889271551867` after updating all rows.

The optimized-build demo loaded one million rows and used native
primary-key and email B-tree plans. Sample insert, update, delete and
missing-key verification passed. Four concurrent clients completed
143,401 measured read/update transactions in ten seconds at 14,342.75
TPS, with zero failures and P50/P95/P99 of 0.271/0.542/0.780 ms. After
immediate shutdown and recovery the count, ID sum and full-row indexed
signature remained `1000000|500000500000|-6321389702103753921326`.
This demonstration has no matched baseline and does not establish a
cross-engine performance improvement.

The previous isolated bitmap comparison logged a missing postmaster
PID file on shutdown (`results/lsm-bitmap-block/isolated/driver.log`).
The log does not prove whether the server had already stopped normally
or exited unexpectedly, so it cannot establish a shutdown cause.
The final benchmark harness uses disposable checksummed clusters,
explicit server-stop status with failure diagnostics, and validates
warmup and measured pgbench durations, wall time, transaction failures
and exact latency sample counts. A failed case halts the matrix with
its logs intact. A 10K two-second comparison smoke completed both
engines and all twelve workloads per engine with 48 validated windows
including warmup. The three-mode writer smoke completed nine measured
workloads and nine warmups. All five servers stopped successfully and
both drivers reported success. Smoke logs are `results/core-matrix.vDcnjt`
and `results/core-matrix.twKCHU`. These abbreviated runs validate the
harness and are not sustained performance evidence.

Release checklist:

- [x] Freeze and preserve retained kernel features and safe default modes.
- [x] Audit benchmark arithmetic and distinguish paired changes from ratios of medians.
- [x] Clean optimized and assertion-enabled release builds.
- [x] Full correctness, concurrency, physical backup, PITR and recovery validation.
- [x] One-million-user update fixture and optimized interactive demo with recovery signatures.
- [x] Final benchmark timing, transaction and shutdown smoke validation.
- [x] Final comparison commands, expected runtime and output locations in the [guide](README.md#benchmarks).
- [ ] Sustained final four-scale comparison and optional writer-mode trials, intentionally left for the terminal run requested by the maintainer.

Index-only scans, resumable compaction and independent physical
publication remain future work. The compactor's 4,096-block scheduling
cap and disabled physical locator reuse remain in effect. Build, test,
demo and audit logs are under `results/final-integrated/`. No sustained
matrix has been started for this final kernel. The older sustained
comparison and ablation tables remain labeled as historical evidence.

## Unified benchmark runner

The benchmark command now provides quick, standard, full and report
profiles. The retired comparison and component drivers are preserved
under `benchmarks/archive/`. Original research logs, the previous
interrupted matrix and its resume evidence remain intact. Positional
engine and workload arguments still dispatch to the legacy driver for
historical reproductions.

The runner uses existing image IDs, one disposable container per
engine, and a checksummed fixture per configuration and scale.
Each trial starts from a fresh FILE_COPY clone and alternates engine
order by round. Initial row and representative query signatures must
match. Timing failures retry from a fresh clone with the original
thresholds. Other failures stop the run and preserve the attempt log.
Validated cases have atomic completion markers keyed by scale, round
and variant. Image, dataset and harness fingerprints gate resume.

Exact latency percentiles use an integer-microsecond frequency table
instead of sorting every transaction. PostgreSQL SQL workload logging
and transaction reconciliation remain enabled. The four output formats
are under `results/latest/`. Raw attempts, template setup logs and
server logs are kept in the corresponding run directory.

The 100K quick screen completed 24 measured windows in about 3 minutes.
The one-million-row standard comparison completed six trials and 72
measured windows with zero failed transactions and no rejected windows.
The first PostgreSQL case was followed by an intentional SIGTERM. The
same command resumed at the second case and preserved the original
case JSON checksum and sole attempt log. The reported driver times
were 4.3 minutes before interruption and 21.3 minutes after restart,
excluding restart handoff and report generation. Setup logs show three
CSV loads, including the PostgreSQL reload after the interruption.
With no interruption this schedule needs two loads. The prior
per-case initialization needed six. The standard preset schedules
24 minutes of warmup and measurement for one scale, compared with
84 minutes at the earlier 60-second/10-second settings. This is a
60-minute reduction in scheduled windows. No identical-duration
legacy comparison was run to isolate runner-only wall-time savings.

Median maintenance-inclusive TPS was 29,098.37 for PostgreSQL and
21,944.69 for HybridDB. The largest throughput gaps were existing
username search (-67.70% median paired), 32-row registration (-66.89%)
and primary-key range scan (-40.52%). Bulk registration had median
P99 of 2.329/5.289 ms and 16,053/25,001 WAL bytes per transaction
for PostgreSQL/HybridDB. Primary-key and username misses had small
positive median paired differences with both signs across the trials.
These windows measure end-to-end workload costs. They do not attribute
CPU time to individual kernel functions.

The reports are under `results/latest/` and the raw logs are under
`results/standard-comparison/` and `results/quick-comparison/`.
The full profile and component schedules were dry-run checked. The
full comparison and component suites were not run. Existing kernel
sources and image builds were reused.
