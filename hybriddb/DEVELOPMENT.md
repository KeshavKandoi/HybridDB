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
    for test in test-storage test-rewrite-backup test-run-recovery test-lsm-sql test-lsm-btree test-lsm-tail test-lsm-generation test-lsm-crud; do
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

## Indexed read validation

The assertion build passed all HybridDB suites and PostgreSQL
`check-world` (229 core SQL and 131 isolation tests). The recovery
TAP tests `013_crash_restart.pl` and `021_row_visibility.pl` passed
28 assertions. The native secondary B-tree regression returned
1,290 rows matching heap and consulted five directory pages.
See [the read benchmark](results/indexed-duplicate-reads.md) for three
matched trials and the default and forced-execution plans.

The next storage task is durable rewrite ownership and conservative
recovery of abandoned replacements. Shared MemTables, background
workers, flush publication, pinning and backpressure are gated on
that validation. Bulk-ingestion optimization remains open.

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
unreachable files remain in place. Shared MemTables and background
flushing are still gated on that validation.

## Single-node implementation checklist

- [x] Native LSM rows, stable logical TIDs, native B-tree CRUD, snapshot
  visibility, row locks, VACUUM, and exclusive transactional compaction.
- [x] Durable rewrite reservation before replacement creation and locator
  exclusion in the regular allocator.
- [x] Reservation WAL encoding, replay and WAL diagnostics. The recovery
  test removes a reservation from a stopped test cluster and verifies
  byte-for-byte reconstruction.
- [ ] Durable per-rewrite transaction outcome, including savepoints and
  prepared transactions. Reclaim only after outcome and unlink are
  durable and replay cannot recreate the replacement.
- [ ] Shared active and frozen MemTables, generation pins, durable
  asynchronous buffering, native background flushing and backpressure.
  These depend on validated storage ownership and reclamation.
- [ ] Online and leveled compaction, reader-aware reclamation and extent
  reuse.
- [ ] Durable pending secondary B-tree entries, sorted batch application
  and merged persisted/pending scans.
- [x] Memory-bounded Bloom sizing and membership primitives, two seeded
  filters tested against a common key set, and an isolated cost estimator
  using measured joint false-positive probability.
- [ ] Filter coverage, rebuild, invalidation and native lookup gating.
  Adaptive mode switching and integrated performance validation follow
  once filters can safely reject misses.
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
