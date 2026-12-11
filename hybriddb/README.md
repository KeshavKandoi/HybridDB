# HybridDB

HybridDB is an experimental PostgreSQL 17 kernel project. The current
implementation includes a reproducible PostgreSQL baseline and C primitives
for an LSM MemTable, immutable sorted data blocks, and WAL-managed
relation runs. The built-in `lsm` table access method supports permanent
tables with native CRUD, MVCC snapshots, synchronous B-tree indexes, VACUUM
and ANALYZE. PostgreSQL's upstream
README, HISTORY, copyright and license are retained at the repository root.

## Build and test the pinned baseline

Run these commands from the repository root on ARM64 with Docker Desktop,
Docker Compose, Git and Python 3. The build downloads a Debian base and
packages when the Docker cache is empty. Database operations run locally.

```sh
hybriddb/scripts/build baseline
hybriddb/scripts/test-baseline
hybriddb/scripts/generate_users.py hybriddb/data
hybriddb/scripts/benchmark baseline 1000000 3 1
hybriddb/scripts/benchmark baseline 1000000 3 4
```

Repeat the benchmark commands to estimate run-to-run variability. Use
`10000` or `100000` for smaller tests. Each benchmark creates and drops its
own database and saves a log under `hybriddb/results/`. Generated CSVs and
raw logs are ignored by Git. See [baseline results](results/baseline.md)
for recorded measurements and their limitations. Pass one or more workload
names after the client count to select a subset. The committed `delete`
workload consumes distinct IDs from a finite dataset. The million-row
suite includes it by default. Smaller suites include `delete-rollback`
for time-based testing.

Use local Unix socket authentication from inside the service. The Compose
configuration binds the baseline and modified services to separate loopback
ports, 55471 and 55472. The initial cluster rejects TCP login requests.

```sh
hybriddb/scripts/compose exec baseline psql -X -d postgres
hybriddb/scripts/stop
```

The stop script removes the project's containers and network. Both named
data volumes are preserved. Use one database service at a time when
comparing performance, so they have the same VM resource budget.

## Build and test the kernel primitives

```sh
hybriddb/scripts/build modified
docker run --pull=never --rm --network none --platform linux/arm64 \
  --mount "type=bind,src=$PWD,dst=/repo,readonly" hybriddb-modified:local \
  /repo/hybriddb/scripts/test-storage
```

The storage primitive tests exercise ordering,
lookups, bounded memory, freezing, relocation, byte preservation, multiblock packing from a frozen MemTable
and corruption detection. See the [storage design](docs/storage.md) for the
format and remaining integration work.

Run the WAL replay and relation lifecycle test in a disposable cluster:

```sh
docker run --pull=never --rm --network none --platform linux/arm64 \
  --mount "type=bind,src=$PWD,dst=/repo,readonly" hybriddb-modified:local \
  /repo/hybriddb/scripts/test-run-recovery
```

## Use the native LSM access method

Initialize a fresh cluster with the modified binary. It has its own catalog
version, so previously initialized PostgreSQL or HybridDB cluster directories
require their original binaries.

```sql
CREATE TABLE hybrid_users (
    id bigint PRIMARY KEY,
    name text NOT NULL,
    email text NOT NULL
) USING lsm;

CREATE INDEX hybrid_users_name_idx ON hybrid_users USING btree (name);
CREATE UNIQUE INDEX hybrid_users_email_idx ON hybrid_users USING btree (email);
INSERT INTO hybrid_users VALUES (1, 'Alice', 'alice@example.test');
SELECT ctid, * FROM hybrid_users WHERE id = 1;
EXPLAIN (ANALYZE, BUFFERS) SELECT * FROM hybrid_users WHERE email = 'alice@example.test';
```

For a disposable ARM64 cluster with assertions and crash injection enabled:

```sh
HYBRIDDB_ASSERTIONS=1 hybriddb/scripts/build modified
docker run --pull=never --rm --network none --platform linux/arm64 \
  --mount "type=bind,src=$PWD,dst=/repo,readonly" hybriddb-modified:assert \
  bash -ec 'make -s -C src/test/modules/injection_points install
            /repo/hybriddb/scripts/test-lsm-sql'
```

Also run `/repo/hybriddb/scripts/test-lsm-btree` in the same assertion-enabled
image to test native B-tree plans, concurrent uniqueness conflicts, vacuum,
and indexed recovery. The SQL test includes COPY and heap differential
checks at 10,000 rows, concurrent transactions, and immediate shutdown
recovery. Use a disposable research cluster. LSM vacuum skips a relation
when an exclusive lock is unavailable.

Use the same insert-only benchmark profile for both services:

```sh
HYBRIDDB_INSERT_ONLY=1 HYBRIDDB_WARMUP=1 hybriddb/scripts/benchmark baseline 10000 5 4
HYBRIDDB_INSERT_ONLY=1 HYBRIDDB_WARMUP=1 hybriddb/scripts/benchmark modified 10000 5 4
```

See the [Phase 4 benchmark report](results/phase4.md) for the measured heap and LSM comparison.


### Phase 5 storage profiling

Run the indexed range and WAL profile in a scratch server inside the
optimized image.

```sh
docker run --pull=never --rm --network none --platform linux/arm64 \
  --mount "type=bind,src=$PWD,dst=/repo,readonly" hybriddb-modified:local \
  /repo/hybriddb/scripts/profile-lsm
```

For matched range and sequential insert measurements, pass `range insert`
as workloads to the benchmark script and set `HYBRIDDB_REPORT_WAL_STATS=1`.
The optional `HYBRIDDB_MODIFIED_IMAGE` selects a locally built comparison
image for the modified service. The [Phase 5 report](results/phase5.md)
records the variants and measured windows.


### Compact tail WAL

Compact inserts are opt-in and keep the same on-disk format:

```sql
SET lsm.compact_inserts = on;
INSERT INTO hybrid_users VALUES (2, 'Bob', 'bob@example.test');
```

In the assertion-enabled image, run
`/repo/hybriddb/scripts/test-lsm-tail` after installing the
`injection_points` module. It checks compact WAL, full-page-image
protection, indexed recovery after WAL recycling, and interrupted
checkpoints and truncation.

Set `HYBRIDDB_COMPACT_INSERTS=1` with the modified benchmark
service to measure the opt-in path. See the
[Phase 6 results](results/phase6.md) for the matched comparison.


### Manual generation compaction

On a fresh cluster initialized with Phase 7:

```sql
SELECT lsm_compact('hybrid_users');
ANALYZE hybrid_users;
```

Compaction requires the table owner and an exclusive relation lock.
It installs a new file with a durable run directory, preserves logical
tuple IDs and existing indexes, and reclaims the old file on commit.
The catalog version is different from Phase 6. Initialize a separate
cluster when comparing binaries.

In the assertion-enabled image, install the `injection_points`
module and run `/repo/hybriddb/scripts/test-lsm-generation`. For
optimized comparisons, set `HYBRIDDB_BENCH_SCRATCH=1` to use a
fresh cluster for each run. Add `HYBRIDDB_COMPACT_BEFORE_WORKLOAD=1`
on the modified service to measure compaction before the benchmark:

```sh
HYBRIDDB_BENCH_SCRATCH=1 HYBRIDDB_COMPACT_INSERTS=1 \
  HYBRIDDB_COMPACT_BEFORE_WORKLOAD=1 HYBRIDDB_WARMUP=3 \
  hybriddb/scripts/benchmark modified 1000000 60 4 range
```

Use the `read-insert` workload for a 90% primary-key read and 10% insert
mix that also works with the Phase 7 LSM reference build.

See the [Phase 7 report](results/phase7.md) for the measured costs.

### Native UPDATE, DELETE and row locking

Phase 8 supports UPDATE and DELETE with RETURNING, version-aware B-tree
lookups and the four PostgreSQL row-lock strengths. Run
`/repo/hybriddb/scripts/test-lsm-crud` inside the assertion-enabled image
with the repository mounted at `/repo` and the `injection_points` module
installed. Initialize a separate cluster for this catalog version.

After building the modified image, run the 50% read and 50% update
workload with pre-workload compaction and post-workload maintenance timing.

```sh
HYBRIDDB_BENCH_SCRATCH=1 HYBRIDDB_LSM_CRUD=1 HYBRIDDB_COMPACT_INSERTS=1 \
  HYBRIDDB_COMPACT_BEFORE_WORKLOAD=1 HYBRIDDB_MEASURE_MAINTENANCE=1 \
  HYBRIDDB_WARMUP=3 hybriddb/scripts/benchmark modified 1000000 60 4 mixed50
```

See the [storage design](docs/storage.md) and
[Phase 8 measurements](results/phase8.md).

### Compact mutation WAL and VACUUM

Phase 9 uses Generic WAL deltas for existing data pages and still takes
checkpoint-required full-page images. VACUUM builds a bounded survivor
map for B-tree cleanup and reports phase timings with VACUUM VERBOSE.
Use separate clusters for Phase 8 and Phase 9 binaries.

See the [Phase 9 design](docs/phase9-design.md),
[progress and commands](PROGRESS.md), and [measurements](results/phase9.md).
