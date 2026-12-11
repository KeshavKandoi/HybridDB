# Compact mutation WAL and VACUUM

Historical report source revision `b345f5e1b7`.

Compact mutation uses Generic WAL byte-range deltas for tuple retirement and
existing-block vacuum rewrites, and a bounded survivor TID map for
B-tree index cleanup. See the [design](../docs/mutation-wal.md)
for the format, recovery rules and unresolved storage contracts.

All measurements use fresh optimized ARM64 clusters, four clients,
four CPUs, 4 GiB RAM, 256 MiB shared buffers, and enabled fsync,
synchronous commit and full-page writes. Each case uses the same
CSV and three native B-tree indexes. LSM cases compact before the
workload and use compact tail inserts. Each short workload uses
a three-second window after one second of warm-up. The sustained
workload uses 60 seconds after three seconds of warm-up. Memory
is the container peak including filesystem cache. All listed
workload windows completed with zero failed transactions.

## Sustained 50% primary-key reads and 50% non-indexed updates

One million initial rows. Maintenance-inclusive TPS charges post-workload
VACUUM and both compaction and checkpoint pairs for LSM.

| Variant | Rep | TPS | P50/P95/P99 ms | WAL bytes/txn | CPU s | Peak MiB | VACUUM s | Final compaction s | TPS with maintenance |
| --- | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Heap | 1 | 17,320 | 0.222/0.461/0.580 | 95 | 93.1 | 1,192.4 | 0.281 | — | 17,239 |
| Native CRUD | 1 | 9,439 | 0.353/0.961/1.365 | 5,261 | 109.8 | 1,937.4 | 61.424 | 1.295 | 4,522 |
| Compact mutation | 1 | 12,020 | 0.314/0.723/1.002 | 823 | 128.3 | 1,757.1 | 1.904 | 1.795 | 10,854 |
| Heap | 2 | 17,062 | 0.226/0.470/0.627 | 95 | 93.4 | 1,188.6 | 0.298 | — | 16,978 |
| Native CRUD | 2 | 9,236 | 0.357/0.990/1.395 | 5,252 | 112.1 | 1,935.7 | 61.946 | 1.444 | 4,397 |
| Compact mutation | 2 | 11,886 | 0.317/0.733/1.012 | 819 | 129.2 | 1,755.9 | 1.813 | 1.858 | 10,770 |
| Heap | 3 | 16,488 | 0.231/0.474/0.688 | 95 | 91.7 | 1,187.3 | 0.323 | — | 16,399 |
| Native CRUD | 3 | 8,999 | 0.364/1.012/1.502 | 5,266 | 112.1 | 1,934.9 | 72.577 | 2.096 | 3,922 |
| Compact mutation | 3 | 12,095 | 0.314/0.718/0.967 | 824 | 128.7 | 1,775.9 | 2.407 | 1.683 | 10,751 |

Median Compact mutation WAL per transaction fell **84.4%** and median
VACUUM time fell **96.9%**. The median timed mixed-workload
TPS change was **+30.1%**. The throughput target was +50%.

## Isolated mutation and VACUUM profile

Both LSM builds loaded one million rows into an indexed relation,
compacted, and checkpointed. Two DELETE statements targeted the
same run-data page. Native CRUD emitted an 8,241-byte full-page WAL
record for each. Compact mutation emitted the same first image and a 78-byte
delta for the second DELETE. The targeted execution used the
primary-key B-tree.

Standalone VACUUM then took 18.574 s in Native CRUD and 0.537 s in
Compact mutation. Compact mutation reported 0.358 s for its table scan and rewrite
and 0.057 s for B-tree cleanup. The remaining elapsed time includes
statistics and client overhead.

## Large-transaction lock capacity

With `max_locks_per_transaction=64`, a 10,000-row UPDATE completed
and rolled back in 1.0 s. Attempts at 100,000 and about one million
rows raised PostgreSQL's shared lock-memory error. After restarting
the disposable cluster with `max_locks_per_transaction=10240`,
the 100,000-row and million-row UPDATEs completed and rolled back in
12.3 s and 95.6 s, respectively. Each attempt checked that rollback
left no changed rows visible. This measures the effect of provisioning
more lock memory with the existing lock representation.

## Short workload results

Cells show TPS, P50/P95/P99 in milliseconds, and WAL bytes per
transaction. A bulk insert transaction inserts 32 rows. Workloads
within a case share the same cluster and table. The 10,000-row case
uses rollback and reinsertion instead of a finite committed-delete
sequence.

### 10,000 initial rows

| Workload | Heap | Native CRUD | Compact mutation |
| --- | --- | --- | --- |
| read | 48,821 (0.075/0.138/0.179) · 0 B | 26,084 (0.104/0.309/1.028) · 0 B | 35,184 (0.096/0.210/0.347) · 0 B |
| miss | 52,339 (0.071/0.136/0.181) · 0 B | 47,047 (0.076/0.145/0.199) · 0 B | 29,978 (0.085/0.263/0.797) · 0 B |
| secondary | 45,796 (0.080/0.146/0.192) · 0 B | 35,708 (0.098/0.195/0.282) · 0 B | 39,348 (0.093/0.170/0.227) · 0 B |
| name | 19,576 (0.183/0.353/0.580) · 0 B | 2,222 (1.674/2.571/3.535) · 0 B | 1,497 (1.844/4.390/13.210) · 0 B |
| range | 33,498 (0.104/0.210/0.327) · 0 B | 32,046 (0.115/0.185/0.238) · 0 B | 24,801 (0.131/0.306/0.572) · 0 B |
| insert | 10,223 (0.363/0.521/0.737) · 471 B | 6,700 (0.419/1.196/2.895) · 827 B | 5,794 (0.465/1.566/3.879) · 827 B |
| insert-random-disjoint | 8,259 (0.389/0.825/2.048) · 504 B | 7,200 (0.445/1.169/2.070) · 868 B | 8,707 (0.390/0.724/1.166) · 876 B |
| insert-bulk | 4,767 (0.734/1.170/2.211) · 13,705 B | 840 (4.093/10.339/14.573) · 25,374 B | 568 (5.272/14.549/58.480) · 25,372 B |
| read-insert | 37,675 (0.071/0.352/0.480) · 47 B | 32,924 (0.082/0.394/0.550) · 83 B | 27,933 (0.088/0.441/0.732) · 83 B |
| update | 11,027 (0.354/0.436/0.548) · 177 B | 4,996 (0.689/1.160/2.253) · 9,094 B | 4,930 (0.710/1.490/2.187) · 904 B |
| update-indexed | 10,054 (0.362/0.480/0.670) · 436 B | 3,566 (0.847/1.360/1.846) · 9,110 B | 4,184 (0.814/1.564/2.382) · 915 B |
| mixed90 | 37,276 (0.072/0.358/0.491) · 28 B | 11,397 (0.256/0.892/1.398) · 926 B | 11,562 (0.269/0.881/1.359) · 92 B |
| mixed50 | 9,464 (0.286/1.033/2.883) · 93 B | 4,811 (0.637/1.576/2.252) · 4,773 B | 5,827 (0.574/1.467/2.015) · 454 B |
| mixed10 | 4,422 (0.496/1.795/6.841) · 160 B | 2,836 (1.144/2.139/3.018) · 8,205 B | 3,680 (1.029/1.920/2.464) · 814 B |
| delete-reinsert | 8,316 (0.398/0.794/1.599) · 495 B | 2,258 (1.318/2.400/3.255) · 9,077 B | 2,540 (1.368/2.658/4.047) · 885 B |
| delete-rollback | 17,823 (0.222/0.323/0.396) · 96 B | 5,565 (0.662/1.244/1.667) · 8,312 B | 5,442 (0.684/1.280/1.679) · 115 B |

### 100,000 initial rows

| Workload | Heap | Native CRUD | Compact mutation |
| --- | --- | --- | --- |
| read | 21,095 (0.103/0.384/1.327) · 0 B | 43,138 (0.086/0.147/0.184) · 0 B | 43,658 (0.085/0.152/0.196) · 0 B |
| miss | 49,360 (0.074/0.135/0.173) · 0 B | 18,413 (0.084/0.406/2.425) · 0 B | 49,426 (0.075/0.140/0.180) · 0 B |
| secondary | 44,709 (0.082/0.144/0.182) · 0 B | 33,390 (0.101/0.183/0.270) · 0 B | 37,013 (0.099/0.173/0.233) · 0 B |
| name | 2,531 (1.284/2.394/15.708) · 0 B | 220 (16.692/25.341/34.238) · 0 B | 160 (18.217/31.272/207.551) · 0 B |
| range | 27,705 (0.123/0.232/0.614) · 0 B | 18,718 (0.173/0.399/0.757) · 0 B | 26,078 (0.142/0.233/0.320) · 0 B |
| insert | 10,834 (0.356/0.448/0.587) · 471 B | 8,846 (0.404/0.690/1.074) · 834 B | 10,087 (0.372/0.553/0.712) · 834 B |
| insert-random-disjoint | 10,890 (0.349/0.469/0.651) · 505 B | 9,353 (0.390/0.605/0.865) · 878 B | 9,792 (0.376/0.568/0.727) · 878 B |
| insert-bulk | 4,729 (0.744/1.212/2.038) · 13,827 B | 617 (4.730/13.407/36.067) · 25,452 B | 845 (4.149/10.095/13.681) · 25,452 B |
| read-insert | 36,350 (0.072/0.355/0.487) · 47 B | 27,414 (0.092/0.446/0.697) · 84 B | 31,105 (0.087/0.404/0.584) · 84 B |
| update | 11,284 (0.346/0.424/0.536) · 185 B | 4,684 (0.678/1.449/2.959) · 9,158 B | 6,696 (0.550/0.949/1.341) · 958 B |
| update-indexed | 9,790 (0.363/0.474/0.743) · 444 B | 4,776 (0.721/1.210/2.067) · 9,097 B | 3,618 (0.762/2.034/6.659) · 896 B |
| mixed90 | 38,049 (0.071/0.344/0.469) · 18 B | 21,068 (0.114/0.601/0.969) · 1,060 B | 22,011 (0.113/0.544/0.878) · 92 B |
| mixed50 | 17,142 (0.229/0.467/0.754) · 91 B | 7,811 (0.388/1.053/1.436) · 4,589 B | 7,437 (0.457/1.199/1.932) · 450 B |
| mixed10 | 10,300 (0.355/0.714/1.248) · 160 B | 4,373 (0.840/1.413/2.165) · 8,183 B | 4,392 (0.804/1.712/2.688) · 807 B |
| delete-reinsert | 10,713 (0.359/0.459/0.595) · 532 B | 3,679 (0.938/1.576/2.738) · 9,069 B | 2,631 (1.118/2.880/5.786) · 878 B |
| delete-rollback | 17,118 (0.226/0.342/0.445) · 96 B | 8,246 (0.452/0.816/1.102) · 8,312 B | 7,792 (0.457/0.825/1.175) · 117 B |
| delete | 11,202 (0.349/0.426/0.519) · 100 B | 6,256 (0.577/0.998/1.437) · 8,316 B | 9,185 (0.385/0.701/0.928) · 122 B |

### 1,000,000 initial rows

| Workload | Heap | Native CRUD | Compact mutation |
| --- | --- | --- | --- |
| read | 21,483 (0.092/0.256/0.968) · 0 B | 36,462 (0.095/0.192/0.284) · 0 B | 40,829 (0.091/0.157/0.200) · 0 B |
| miss | 42,652 (0.077/0.173/0.301) · 0 B | 48,663 (0.075/0.135/0.172) · 0 B | 47,696 (0.076/0.137/0.174) · 0 B |
| secondary | 34,130 (0.095/0.220/0.425) · 0 B | 33,139 (0.110/0.188/0.262) · 0 B | 34,646 (0.108/0.178/0.224) · 0 B |
| name | 183 (18.971/44.126/53.357) · 0 B | 25 (156.252/181.040/184.630) · 1 B | 24 (161.121/219.440/245.848) · 0 B |
| range | 11,189 (0.182/0.871/2.841) · 0 B | 26,642 (0.143/0.222/0.280) · 0 B | 24,435 (0.151/0.255/0.364) · 0 B |
| insert | 8,729 (0.395/0.667/1.460) · 471 B | 10,135 (0.363/0.563/0.726) · 834 B | 9,461 (0.384/0.612/0.907) · 834 B |
| insert-random-disjoint | 8,658 (0.399/0.676/1.290) · 503 B | 9,672 (0.376/0.596/0.846) · 877 B | 9,294 (0.392/0.630/0.851) · 877 B |
| insert-bulk | 4,148 (0.786/1.586/2.653) · 13,837 B | 827 (4.288/9.899/13.016) · 25,458 B | 858 (4.259/9.432/11.946) · 25,460 B |
| read-insert | 36,473 (0.075/0.354/0.490) · 47 B | 30,866 (0.089/0.387/0.568) · 83 B | 28,101 (0.089/0.381/0.535) · 84 B |
| update | 10,243 (0.365/0.471/0.646) · 2,666 B | 5,231 (0.725/1.154/1.621) · 11,608 B | 6,674 (0.567/0.890/1.356) · 1,909 B |
| update-indexed | 9,871 (0.373/0.575/0.885) · 691 B | 4,888 (0.728/1.188/1.638) · 10,207 B | 5,839 (0.635/0.922/1.482) · 905 B |
| mixed90 | 35,216 (0.075/0.362/0.504) · 78 B | 23,738 (0.101/0.547/0.840) · 976 B | 26,033 (0.098/0.510/0.751) · 128 B |
| mixed50 | 13,599 (0.249/0.544/1.326) · 166 B | 5,943 (0.470/1.067/2.034) · 4,598 B | 9,174 (0.365/0.932/1.517) · 496 B |
| mixed10 | 11,450 (0.357/0.465/0.707) · 179 B | 4,092 (0.944/1.412/2.022) · 10,404 B | 5,319 (0.752/1.102/1.391) · 816 B |
| delete-reinsert | 8,764 (0.399/0.726/1.173) · 516 B | 3,701 (1.038/1.539/1.966) · 10,278 B | 4,361 (0.864/1.382/1.769) · 881 B |
| delete-rollback | 16,094 (0.241/0.384/0.519) · 175 B | 8,297 (0.442/0.771/1.205) · 8,312 B | 8,777 (0.438/0.685/0.812) · 118 B |
| delete | 10,697 (0.358/0.457/0.651) · 219 B | 6,732 (0.541/0.921/1.307) · 8,316 B | 9,759 (0.379/0.581/0.799) · 123 B |

## COPY, footprint and maintenance

The three sizes in each cell represent initial, pre-VACUUM and
final sizes in MiB. Dead versions are PostgreSQL estimates
before maintenance. VACUUM split is the compact-mutation table scan and
index cleanup in seconds. CPU is summed across timed workloads.

| Profile | Rows | Variant | Rep | COPY s / WAL MiB | Table MiB | Index MiB | Dead | CPU s | Peak MiB | VACUUM s | VACUUM split | Compaction / checkpoint s |
| --- | ---: | --- | ---: | --- | --- | --- | ---: | ---: | ---: | ---: | --- | --- |
| short | 10,000 | Heap | 1 | 0.050 / 3.5 | 1.2 / 90.9 / 90.9 | 1.0 / 82.1 / 82.1 | 77,990 | 107.5 | 809.8 | 0.341 | — | — |
| short | 10,000 | Native CRUD | 1 | 0.060 / 4.6 | 1.9 / 72.6 / 35.1 | 1.0 / 22.8 / 22.8 | 69,855 | 133.8 | 1,235.9 | 22.739 | — | 0.238 / 0.199 |
| short | 10,000 | Compact mutation | 1 | 0.052 / 4.6 | 1.9 / 66.0 / 29.0 | 1.0 / 19.8 / 19.8 | 78,107 | 134.6 | 459.8 | 0.324 | 0.189 / 0.026 | 0.235 / 0.152 |
| short | 100,000 | Heap | 1 | 0.612 / 35.9 | 12.6 / 102.7 / 102.7 | 10.9 / 98.4 / 98.4 | 130,433 | 110.9 | 913.6 | 0.334 | — | — |
| short | 100,000 | Native CRUD | 1 | 0.607 / 46.3 | 19.3 / 95.0 / 46.8 | 10.9 / 34.1 / 34.1 | 115,723 | 131.8 | 1,414.5 | 29.080 | — | 0.624 / 0.252 |
| short | 100,000 | Compact mutation | 1 | 0.607 / 46.3 | 19.3 / 103.8 / 50.7 | 10.9 / 37.7 / 37.7 | 126,112 | 135.1 | 685.3 | 0.523 | 0.327 / 0.045 | 0.388 / 0.277 |
| short | 1,000,000 | Heap | 1 | 10.069 / 358.6 | 122.1 / 203.6 / 203.6 | 109.6 / 185.4 / 185.4 | 135,197 | 109.5 | 1,772.7 | 1.529 | — | — |
| short | 1,000,000 | Native CRUD | 1 | 6.147 / 466.3 | 193.2 / 277.0 / 226.4 | 109.6 / 133.9 / 133.9 | 115,719 | 132.1 | 1,929.2 | 57.451 | — | 2.154 / 0.291 |
| short | 1,000,000 | Compact mutation | 1 | 6.389 / 466.3 | 193.2 / 283.3 / 224.0 | 109.6 / 133.9 / 133.9 | 147,635 | 135.8 | 1,662.1 | 1.725 | 1.117 / 0.350 | 1.557 / 0.378 |
| sustained | 1,000,000 | Heap | 1 | 5.520 / 358.6 | 122.1 / 125.8 / 125.8 | 109.6 / 110.1 / 110.1 | 37,721 | 93.1 | 1,192.4 | 0.281 | — | — |
| sustained | 1,000,000 | Native CRUD | 1 | 6.296 / 466.3 | 193.2 / 282.3 / 195.8 | 109.6 / 134.4 / 134.4 | 292,630 | 109.8 | 1,937.4 | 61.424 | — | 1.295 / 0.363 |
| sustained | 1,000,000 | Compact mutation | 1 | 6.685 / 466.3 | 193.2 / 309.1 / 196.4 | 109.6 / 135.4 / 135.4 | 379,577 | 128.3 | 1,757.1 | 1.904 | 1.370 / 0.285 | 1.795 / 0.384 |
| sustained | 1,000,000 | Heap | 2 | 5.691 / 358.6 | 122.1 / 125.8 / 125.8 | 109.6 / 110.0 / 110.0 | 37,565 | 93.4 | 1,188.6 | 0.298 | — | — |
| sustained | 1,000,000 | Native CRUD | 2 | 6.489 / 466.3 | 193.2 / 282.4 / 195.8 | 109.6 / 134.4 / 134.4 | 292,587 | 112.1 | 1,935.7 | 61.946 | — | 1.444 / 0.445 |
| sustained | 1,000,000 | Compact mutation | 2 | 6.570 / 466.3 | 193.2 / 308.2 / 196.4 | 109.6 / 135.4 / 135.4 | 376,659 | 129.2 | 1,755.9 | 1.813 | 1.273 / 0.298 | 1.858 / 0.291 |
| sustained | 1,000,000 | Heap | 3 | 5.371 / 358.6 | 122.1 / 125.8 / 125.8 | 109.6 / 110.1 / 110.1 | 37,369 | 91.7 | 1,187.3 | 0.323 | — | — |
| sustained | 1,000,000 | Native CRUD | 3 | 6.183 / 466.3 | 193.2 / 280.6 / 195.7 | 109.6 / 134.3 / 134.3 | 287,322 | 112.1 | 1,934.9 | 72.577 | — | 2.096 / 0.631 |
| sustained | 1,000,000 | Compact mutation | 3 | 7.496 / 466.3 | 193.2 / 309.3 / 196.4 | 109.6 / 135.4 / 135.4 | 380,403 | 128.7 | 1,775.9 | 2.407 | 1.858 / 0.295 | 1.683 / 0.297 |

## Validation

The Compact mutation assertion image passed the storage primitive, physical
run recovery, SQL, B-tree, compact-tail, generation, and CRUD suites.
Configured assertion-enabled check-world passed, including 229 core
SQL and 131 core isolation tests. The CRUD suite verifies a first
post-checkpoint full-page image and a subsequent small retirement
record on the same data page, then restarts and checks visible rows.
Upstream recovery TAP 013 and 021 passed all 28 assertions.
It exercises failure injection before mutation WAL, during successor
creation, after retirement and after B-tree maintenance. Existing
tests cover rollback, long snapshots, locking, VACUUM interruption,
checkpoints, WAL recycling and generation publication.

The repeated compaction crashes left unreachable files of 8,192,
40,960 and 10,584,064 bytes at the tested publication stages. The
live relation survived and the discarded locators had no catalog
references. Crash-orphan unlink, interruption during redo itself,
and physical reuse tests are outside the validated implementation.
Native row locks are still heavyweight.

## Modified files

- `lsmam.c` reuses mutation lookups and collects survivor TIDs.
- `lsm_run.c`, `lsm_block.c`, and `lsm_block.h` implement compact
  block rewrites and checksum refresh. `catversion.h` separates
  Native CRUD and Compact mutation clusters.
- `hybriddb/scripts/test-lsm-crud` covers mutation WAL and replay.
- `hybriddb/scripts/benchmark` and `benchmark-mutations`, plus
  `hybriddb/benchmarks/run.sh`, `name.sql`, and `insert-bulk.sql`,
  exercise matching workloads and capture timings.
  `hybriddb/scripts/profile-lsm-mutations` runs the isolated profile.
- `hybriddb/README.md`, `docs/storage.md`, `docs/mutation-wal.md`,
  `DEVELOPMENT.md`, and `.gitignore` document and retain the benchmark results.
