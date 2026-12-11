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
    for test in test-storage test-run-recovery test-lsm-sql test-lsm-btree test-lsm-tail test-lsm-generation test-lsm-crud; do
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

The next unfinished task is a reconciler with durable transaction
outcomes and WAL or backup-safe reservation reconstruction. Until it
can authorize unlink and retire ownership safely, reservations and
unreachable files remain in place. Shared MemTables and background
flushing are still gated on that validation.
