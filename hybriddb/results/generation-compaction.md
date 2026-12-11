# Run directory and manual compaction

Historical report source revision `a741eb1d81`.

Each optimized ARM64 variant used a fresh scratch cluster on the same
Docker host with four clients, a four-CPU cap, 4 GiB of memory, 256 MiB
shared buffers, and fsync, synchronous commit and full-page writes enabled.
Each case loaded the same CSV and three B-tree indexes. The Compact tail and
compacted variants used compact tail inserts. Only the compacted variant
ran `lsm_compact` and a measured checkpoint before its timed workload.
The benchmark excluded the initial COPY from throughput windows.

Three matched million-row range repetitions ran for 60 seconds after a
three-second warm-up. The three-scale workload matrix used a one-second
warm-up and one three-second execution per case. The short runs show local
observations and can vary with cache, filesystem and host activity.
These runs used the optimized build before the final table-owner
precheck was added to the compaction entry point.

## Sustained 100-row ordered ranges at one million initial rows

| Variant | TPS | P50 (ms) | P95 (ms) | P99 (ms) | CPU seconds | Container peak MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Compact tail | 18,888–21,720 | 0.176–0.182 | 0.259–0.332 | 0.376–0.684 | 212.10–217.21 | 1,453.58–1,479.66 |
| Compacted | 23,352–29,083 | 0.128–0.137 | 0.190–0.274 | 0.343–0.562 | 197.19–208.99 | 1,659.39–1,661.86 |

Charging the one-time manual compaction and its checkpoint to the
60-second measured range workload gives 22,110–27,923 queries/s.
The memory counter is the container high-water mark for the full case,
including COPY, any rewrite, PostgreSQL and charged filesystem cache.

A traced lookup of ID 42 on Compact tail used 13 metadata probe pages, 13 run manifest consultations, and 1 data-block read.

A traced lookup of ID 42 on Compacted used 6 metadata probe pages, 0 run manifest consultations, and 1 data-block read.

## Manual compaction cost

Main-fork sizes exclude unchanged B-tree indexes. The WAL delta includes
the post-compaction checkpoint. Compaction rates divide input main-fork
bytes by elapsed compaction time.

| Initial rows | Main before MiB | Main after MiB | Rewrite seconds | Checkpoint seconds | WAL MiB | Input MiB/s |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | 2.039 | 1.922 | 0.033 | 0.197 | 1.933 | 61.8 |
| 100,000 | 20.547 | 19.312 | 0.131 | 0.215 | 19.422 | 156.8 |
| 1,000,000 | 208.625 | 193.156 | 1.800–2.632 | 0.531–0.738 | 194.247 | 79.3–115.9 |

The separate fragmented 24,500-row correctness fixture returned a main
fork of 10,584,064 bytes from 19,939,328 bytes before compaction. It
verified that after commit and checkpoint the old path was absent or
empty. The compactor returns the old file to PostgreSQL's storage
manager. Internal obsolete-page reuse is unimplemented.

Four forced shutdowns before compaction commit left unreachable
replacement files of 8,192, 40,960, 10,584,064 and 10,584,064 bytes,
respectively. After each restart the live catalog still selected the old
file. The test checked that no catalog entry referenced the orphan files.
Automatic orphan cleanup is unimplemented.

## Short workload matrix

Cells show TPS and P50/P95/P99 in milliseconds. The secondary workload
includes its primary-key subquery. Mixed UPDATE and DELETE workloads
are outside the supported insert-only SQL path.

### 10,000 initial rows

| Workload | Heap | Synchronous runs | Compact tail | Compacted |
| --- | --- | --- | --- | --- |
| Primary-key hit | 46,322 (0.071/0.137/0.324) | 46,195 (0.083/0.125/0.168) | 48,746 (0.080/0.110/0.134) | 40,201 (0.074/0.170/0.425) |
| Primary-key miss | 55,665 (0.067/0.108/0.137) | 56,361 (0.064/0.106/0.150) | 47,629 (0.066/0.159/0.393) | 54,537 (0.065/0.114/0.192) |
| Email hit | 39,472 (0.075/0.160/0.402) | 40,491 (0.100/0.134/0.169) | 40,275 (0.100/0.134/0.169) | 48,971 (0.079/0.110/0.136) |
| Ordered range | 40,496 (0.089/0.146/0.219) | 33,493 (0.119/0.157/0.198) | 33,205 (0.120/0.156/0.190) | 38,766 (0.101/0.131/0.154) |
| Sequential insert | 12,087 (0.312/0.434/0.596) | 7,475 (0.442/0.704/1.278) | 8,921 (0.378/0.741/1.509) | 11,048 (0.330/0.530/0.733) |
| Permuted insert | 10,829 (0.323/0.458/0.831) | 5,152 (0.492/1.775/3.053) | 10,080 (0.339/0.603/1.092) | 12,419 (0.300/0.442/0.497) |

WAL bytes per insert transaction were 471 for Heap, 16,810 for Synchronous runs, 826 for Compact tail, 827 for Compacted.

WAL bytes per insert-random transaction were 504 for Heap, 16,846 for Synchronous runs, 878 for Compact tail, 875 for Compacted.

### 100,000 initial rows

| Workload | Heap | Synchronous runs | Compact tail | Compacted |
| --- | --- | --- | --- | --- |
| Primary-key hit | 55,749 (0.067/0.112/0.153) | 41,727 (0.091/0.126/0.167) | 44,577 (0.090/0.124/0.160) | 53,241 (0.073/0.110/0.144) |
| Primary-key miss | 54,671 (0.065/0.127/0.196) | 57,301 (0.064/0.104/0.149) | 54,526 (0.064/0.111/0.197) | 54,959 (0.065/0.109/0.152) |
| Email hit | 54,485 (0.070/0.112/0.152) | 36,947 (0.114/0.143/0.165) | 23,681 (0.131/0.306/0.801) | 50,298 (0.082/0.112/0.134) |
| Ordered range | 39,438 (0.102/0.138/0.171) | 26,335 (0.152/0.197/0.232) | 23,067 (0.162/0.254/0.378) | 32,254 (0.123/0.164/0.206) |
| Sequential insert | 12,259 (0.312/0.411/0.529) | 6,313 (0.489/1.138/2.393) | 11,012 (0.332/0.518/0.756) | 12,369 (0.305/0.447/0.502) |
| Permuted insert | 12,310 (0.308/0.417/0.568) | 5,795 (0.489/1.299/2.188) | 10,986 (0.336/0.508/0.656) | 9,946 (0.358/0.601/0.996) |

WAL bytes per insert transaction were 471 for Heap, 16,810 for Synchronous runs, 834 for Compact tail, 834 for Compacted.

WAL bytes per insert-random transaction were 501 for Heap, 16,845 for Synchronous runs, 880 for Compact tail, 879 for Compacted.

### 1,000,000 initial rows

| Workload | Heap | Synchronous runs | Compact tail | Compacted |
| --- | --- | --- | --- | --- |
| Primary-key hit | 53,442 (0.068/0.122/0.180) | 33,313 (0.109/0.178/0.276) | 43,396 (0.098/0.128/0.156) | 47,595 (0.079/0.125/0.177) |
| Primary-key miss | 59,544 (0.063/0.100/0.137) | 55,613 (0.066/0.117/0.172) | 52,186 (0.066/0.125/0.199) | 58,243 (0.064/0.099/0.126) |
| Email hit | 52,753 (0.072/0.109/0.143) | 25,798 (0.149/0.221/0.313) | 23,896 (0.154/0.219/0.349) | 44,296 (0.091/0.125/0.158) |
| Ordered range | 36,903 (0.106/0.143/0.189) | 21,346 (0.178/0.275/0.411) | 16,531 (0.199/0.431/0.887) | 30,758 (0.128/0.162/0.195) |
| Sequential insert | 12,075 (0.307/0.422/0.611) | 5,177 (0.446/0.779/1.523) | 7,386 (0.397/1.056/2.749) | 11,650 (0.312/0.497/0.656) |
| Permuted insert | 12,444 (0.301/0.397/0.527) | 5,859 (0.582/1.084/1.995) | 8,362 (0.343/0.759/2.618) | 10,805 (0.335/0.557/0.759) |

WAL bytes per insert transaction were 471 for Heap, 16,810 for Synchronous runs, 835 for Compact tail, 834 for Compacted.

WAL bytes per insert-random transaction were 501 for Heap, 16,846 for Synchronous runs, 877 for Compact tail, 880 for Compacted.

## Mixed reads and inserts

Each variant ran a 90% primary-key read and 10% sequential insert mix
with 100,000 initial rows, four clients, a one-second warm-up, and a
ten-second measured window. The compacted case used the final binary
including the table-owner check.

| Variant | TPS | P50 (ms) | P95 (ms) | P99 (ms) | WAL bytes/transaction |
| --- | ---: | ---: | ---: | ---: | ---: |
| Heap | 38,619 | 0.065 | 0.336 | 0.504 | 47 |
| Synchronous runs | 26,605 | 0.103 | 0.381 | 0.595 | 1,690 |
| Compact tail | 26,041 | 0.094 | 0.379 | 0.727 | 84 |
| Compacted | 39,658 | 0.070 | 0.319 | 0.440 | 84 |

## Initial load and footprint

COPY elapsed time comes from the short matrix. The main and index sizes
were sampled after setup and before the workloads.

| Initial rows | Variant | COPY seconds | Table MiB | Indexes MiB |
| ---: | --- | ---: | ---: | ---: |
| 10,000 | Heap | 0.048 | 1.25 | 0.98 |
| 10,000 | Synchronous runs | 0.053 | 2.04 | 0.98 |
| 10,000 | Compact tail | 0.104 | 2.04 | 0.98 |
| 10,000 | Compacted | 0.059 | 1.92 | 0.98 |
| 100,000 | Heap | 0.561 | 12.60 | 10.88 |
| 100,000 | Synchronous runs | 0.555 | 20.55 | 10.88 |
| 100,000 | Compact tail | 0.600 | 20.55 | 10.88 |
| 100,000 | Compacted | 0.585 | 19.31 | 10.88 |
| 1,000,000 | Heap | 5.169 | 122.12 | 109.62 |
| 1,000,000 | Synchronous runs | 6.560 | 208.62 | 109.62 |
| 1,000,000 | Compact tail | 6.228 | 208.62 | 109.62 |
| 1,000,000 | Compacted | 6.622 | 193.16 | 109.62 |

All measured workload windows completed without failed transactions.
Physical device read and write amplification were not isolated from
buffer hits and WAL bytes. No separate LSM background flush queue,
compaction debt, or online reader switch was exercised. The [Compact tail
results](insertion-wal.md) and [original heap baseline](baseline.md) remain
available for the earlier measurements.

## Correctness validation

The final assertion build passed the generation test with checksummed
pages and forced shutdowns during replacement allocation, run creation,
before and after the root write, and during a checkpoint and TRUNCATE.
The test also covered cancellation, rollback, a VACUUM waiter, a reader
holding the old file, and an older snapshot first opening the replacement
file after publication. It verified heap equivalence, stable TIDs and
tuple XIDs, primary and secondary B-tree lookups, uniqueness, and recovery
after WAL recycling.

The assertion build before the final ownership precheck passed the
existing storage primitive, physical recovery, native SQL, B-tree, and
compact-tail tests. The compact-tail tests include randomized ordering and
savepoint rollbacks against heap. The configured assertion
`make check-world` passed, including 229 core SQL and 131 core isolation
tests. Upstream TAP tests 013 (crash restart) and 021 (row visibility)
passed all 28 assertions.

One million-row Synchronous runs benchmark run was interrupted when its mounted
workload script changed. The reported sample comes from a fresh rerun.
An early assertion build caught a block-count call on a synthetic
relcache entry. The final code reads that count through the storage
manager. Worker failure, backpressure, online generation switching, and
physical page reuse tests were skipped because those mechanisms are
unimplemented.

## Implementation files

- `src/backend/access/lsm/lsm_directory.c` and
  `src/include/access/lsm_directory.h` implement the versioned, checksummed
  run directory. The LSM `Makefile` and `meson.build` include it.
- `src/backend/access/lsm/lsm_run.c`, `src/backend/access/lsm/lsmam.c`
  and `src/include/access/lsm_run.h` integrate logical lookup, live-run
  iteration and manual compaction.
- `src/backend/utils/cache/relcache.c` and
  `src/include/utils/relcache.h` replace the physical relation file
  while preserving catalog transaction horizons. The SQL entry point
  and catalog version are in `src/include/catalog/pg_proc.dat` and
  `src/include/catalog/catversion.h`.
- `hybriddb/scripts/test-lsm-generation` exercises publication, recovery
  and readers. `hybriddb/scripts/benchmark` and
  `hybriddb/benchmarks/run.sh` run the isolated comparisons.
- `hybriddb/README.md`, `hybriddb/docs/storage.md` and
  `hybriddb/.gitignore` document the feature and retain this report.
