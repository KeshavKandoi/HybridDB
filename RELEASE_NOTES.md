# HybridDB next release

## Staged write publication experiment

The staged append path checks the first record against the remaining page capacity before allocating a generic WAL page image. This avoids allocating and copying an image when the first record cannot fit. The existing page validation, buffer lock and successful append WAL path apply.

The initial screen used one million starting rows, four clients and two five-second trials per engine or build. Median bulk TPS rose from 741 to 1,094 versus the previous HybridDB build. PostgreSQL measured 3,769 TPS. Median bulk WAL per transaction was approximately 25 KB on both HybridDB builds. The screening result supported further measurement. Bulk WAL amplification was essentially unchanged.

Targeted staging, run recovery and pending B-tree fixtures passed, including staged-row MVCC, stable index TIDs, crash recovery, backup and PITR.

| Screening metric | PostgreSQL | Previous HybridDB | Candidate |
| --- | ---: | ---: | ---: |
| Singleton P50 | 322 µs | 340 µs | 337 µs |
| 32-row insert P50 | 790 µs | 3,343 µs | 3,032 µs |
| Indexed update P50 | 369 µs | 510 µs | 508 µs |
| Singleton TPS | 10,667 | 8,924 | 9,789 |
| Indexed update TPS | 6,925 | 6,384 | 6,205 |
| Bulk WAL bytes per transaction | 16,041 | 24,987 | 24,985 |

## Standard benchmark and retention decision

All six standard trials and 72 windows passed with zero failed transactions. The candidate did not reproduce the bulk gain against V1 in the standard profile. Maintenance-inclusive throughput was 1.6% lower and username P50 was 5.7% higher. These V1 comparisons span separate runs, so they do not isolate the effect of the patch. The candidate was reverted. The four-client screen and standard run do not establish scalability at eight or sixteen clients.

| Operation | PostgreSQL | Previous HybridDB (V1) | Candidate HybridDB | Improvement vs V1 |
| --- | ---: | ---: | ---: | ---: |
| Singleton P50 (µs) | 313.00 | 323.00 | 322.00 | +0.3% |
| Bulk P50 (µs) | 872.00 | 2,813.00 | 2,906.00 | -3.3% |
| Bulk throughput (TPS) | 4,031.79 | 1,372.58 | 1,325.56 | -3.4% |
| Indexed update P50 (µs) | 356.00 | 519.00 | 498.00 | +4.0% |
| Primary key P50 (µs) | 67.00 | 106.00 | 106.00 | -0.0% |
| Email lookup P50 (µs) | 72.00 | 120.00 | 119.00 | +0.8% |
| Username search P50 (ms) | 14.87 | 59.04 | 62.38 | -5.7% |
| Bulk WAL (bytes/tx) | 16,051.83 | 25,001.02 | 24,984.79 | +0.1% |
| Maintenance-inclusive TPS | 29,837.33 | 21,944.69 | 21,596.34 | -1.6% |

The PostgreSQL column is from the new matched run. The V1 column is historical evidence under the same benchmark profile. Positive changes favor the candidate. [Candidate report](hybriddb/results/latest/report.md) · [V1 archive](hybriddb/docs/benchmarks/v1/report.md).
