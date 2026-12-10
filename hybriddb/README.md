# HybridDB

HybridDB is an experimental PostgreSQL 17 kernel project. The current
implementation includes a reproducible PostgreSQL baseline and C primitives
for an LSM MemTable, immutable sorted data blocks, and WAL-managed
relation runs. The built-in `lsm` table access method supports permanent
insert-only tables with MVCC snapshots. PostgreSQL's upstream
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
    id bigint NOT NULL,
    name text NOT NULL,
    email text NOT NULL
) USING lsm;

INSERT INTO hybrid_users VALUES (1, 'Alice', 'alice@example.test');
SELECT ctid, * FROM hybrid_users;
```

For a disposable ARM64 cluster with assertions and crash injection enabled:

```sh
HYBRIDDB_ASSERTIONS=1 hybriddb/scripts/build modified
docker run --pull=never --rm --network none --platform linux/arm64 \
  --mount "type=bind,src=$PWD,dst=/repo,readonly" hybriddb-modified:assert \
  bash -ec 'make -s -C src/test/modules/injection_points install
            /repo/hybriddb/scripts/test-lsm-sql'
```

The SQL test includes COPY and heap differential checks at 10,000 rows,
concurrent transactions, and immediate shutdown recovery. The current LSM
path has no vacuum or XID freezing, so use a disposable research cluster.
