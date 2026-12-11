# HybridDB Phase 9 progress

- Inspected the Phase 8 source, repository and existing matched benchmark reports. The starting commit was `7f1ab71446`. The ARM64 host has 16 GiB RAM, Docker has 8 CPUs and 7.75 GiB RAM, and the repository volume reported 55 GiB free. Commands were `git status --short`, `/usr/sbin/sysctl -n hw.memsize`, `df -h .`, and `docker info --format '{{.NCPU}} {{.MemTotal}}'`.
- Built compact mutation WAL, reuse of run locations, and bounded index-cleanup membership. The assertion-enabled Phase 9 image is `hybriddb-modified:phase9-assert`. The optimized comparison image is `hybriddb-modified:phase9`.
- The assertion build passed all seven HybridDB suites and `make -s -j4 check-world` with 229 core SQL and 131 core isolation cases. Forced compaction crashes still left unreachable replacement files, which the test verified had no live catalog references.
- Completed 18 matched benchmark cases with zero failed transactions. The final matrix is in `results/phase9.md`. Isolated profiles confirmed the first retirement records an 8,241-byte full-page image and the next records 78 bytes.
- Ran upstream recovery TAP with `prove /src/src/test/recovery/t/013_crash_restart.pl /src/src/test/recovery/t/021_row_visibility.pl` on Phase 9. Both tests passed, with 28 assertions. The lock-capacity profile passed the million-row rollback after increasing shared lock capacity.
- Validation and measurement logs under `/private/tmp/hybriddb-p9-*` and `/private/tmp/hybriddb-phase9-bench.log`. Raw per-case benchmark logs are under `hybriddb/results/`.

## Reproduce

```sh
HYBRIDDB_ASSERTIONS=1 hybriddb/scripts/build modified
docker run --rm --network none --platform linux/arm64 --cpus 4 --memory 4g \
  --shm-size 512m -v "$PWD:/repo:ro" hybriddb-modified:assert bash -ec '
  make -s -C src/test/modules/injection_points install
  for test in test-lsm-crud test-storage test-run-recovery test-lsm-sql test-lsm-btree test-lsm-tail test-lsm-generation; do
      /repo/hybriddb/scripts/"$test"
  done
  make -s -j4 check-world
'
HYBRIDDB_BENCH_SCRATCH=1 HYBRIDDB_LSM_CRUD=1 HYBRIDDB_COMPACT_INSERTS=1 \
  HYBRIDDB_COMPACT_BEFORE_WORKLOAD=1 HYBRIDDB_MEASURE_MAINTENANCE=1 \
  HYBRIDDB_MODIFIED_IMAGE=hybriddb-modified:phase9 HYBRIDDB_WARMUP=3 \
  hybriddb/scripts/benchmark modified 1000000 60 4 mixed50
```

Run the full comparison with `hybriddb/scripts/benchmark-phase9` after
making the Phase 8 and Phase 9 image tags available. The matrix logs
identify the output directory for each case.

For the isolated profile, invoke `/repo/hybriddb/scripts/profile-lsm-mutations`
inside a disposable container for each LSM image with the same resource
limits. Set `MEASURE_LARGE=1` on Phase 9 to probe shared lock capacity.
The profile uses one million rows, checkpoints, compares the first and
second delete on one block, and runs standalone VACUUM.

The next kernel dependency is a durable rewrite ownership registry
that survives checkpoint and replay and reserves replacement locators
until unlink is durable. Physical extent reuse, row-lock representation
changes, and cumulative per-LSM statistics remain unfinished.
