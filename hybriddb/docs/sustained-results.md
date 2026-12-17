# Sustained benchmark audit and detailed results

December 16–17, 2026 (India Standard Time). The [research report](research-report.md) describes the release scope.

## Audit

All 24 comparison cases and 21 ablation cases emitted complete maintenance summaries and the driver exited successfully. All 372 measured windows requested 60 seconds, reported zero failed transactions, and reconciled to their case transaction totals. The harness requested 10 seconds of warmup. Requested durations do not establish uninterrupted execution.

A case is flagged if a window differs from 60 seconds by more than 1 second using transactions divided by pgbench TPS, or if harness workload time differs from the sum of these implied durations by more than 2 seconds. These are post-run analysis rules. The primary comparison removes both engines from each flagged round. The primary ablation removes flagged cases. Raw timings were preserved. No times were imputed.

The harness uses wall-clock timestamps around pgbench. Local macOS power logs show suspensions overlapping the flagged case intervals. Case bounds use adjacent container starts and cannot identify individual workload boundaries. Host sleep is consistent with timing gaps, but the logs cannot rule out other clock effects.

| Case | IST start | Harness workload s | Implied pgbench s | Difference s | Maintenance s | Host sleep overlap s |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| baseline 10,000 R3 | 12-16 20:49:19 | 5030.835 | 720.060 | 4310.775 | 5.083 | 4934 |
| baseline 100,000 R2 | 12-16 23:23:28 | 1273.205 | 747.948 | 525.257 | 2.263 | 590 |
| modified 500,000 R1 | 12-17 00:30:17 | 1100.830 | 720.029 | 380.801 | 17.948 | 383 |
| baseline 1,000,000 R2 | 12-17 02:33:35 | 12120.644 | 720.031 | 11400.613 | 8.486 | 14397 |
| baseline 1,000,000 R3 | 12-17 06:46:58 | 14295.216 | 719.995 | 13575.221 | 14.725 | 13723 |
| buffered-off 1,000,000 R2 | 12-17 11:42:27 | 284.018 | 265.982 | 18.036 | 300.668 | 290 |
| integrated 1,000,000 R3 | 12-17 12:53:43 | 256.564 | 239.993 | 16.571 | 14.436 | 19 |

The overlong pgbench windows were PostgreSQL 100K R2 range (87.97 s) and buffered-off R2 mixed50 (85.99 s). Buffered-off R2 also recorded 300.67 s of maintenance.

## Comparison

Latency values are medians of per-trial percentiles. WAL is bytes per successful transaction. TPS change is HybridDB relative to PostgreSQL.

### 10,000 users · 2 matched rounds

| Workload | PG TPS | HybridDB TPS | TPS change | PG p50 / p95 / p99 ms | HybridDB p50 / p95 / p99 ms | PG WAL B/tx | HybridDB WAL B/tx |
| --- | ---: | ---: | ---: | --- | --- | ---: | ---: |
| read | 56,344.5 | 44,441.1 | -21.1% | 0.065 / 0.107 / 0.154 | 0.084 / 0.132 / 0.201 | 0.00 | 0.00 |
| miss | 54,390.9 | 57,628.2 | +6.0% | 0.064 / 0.115 / 0.192 | 0.064 / 0.103 / 0.143 | 0.08 | 0.08 |
| age | 40,337.1 | 15,306.6 | -62.1% | 0.090 / 0.147 / 0.266 | 0.242 / 0.411 / 0.475 | 0.01 | 0.02 |
| secondary | 55,050.7 | 38,749.2 | -29.6% | 0.069 / 0.105 / 0.139 | 0.102 / 0.138 / 0.198 | 0.00 | 0.00 |
| name | 24,864.8 | 2,772.1 | -88.9% | 0.150 / 0.236 / 0.292 | 1.394 / 1.619 / 2.246 | 0.00 | 0.00 |
| name-miss | 61,838.6 | 58,695.3 | -5.1% | 0.060 / 0.096 / 0.123 | 0.061 / 0.106 / 0.155 | 0.00 | 0.00 |
| range | 44,832.3 | 31,434.4 | -29.9% | 0.083 / 0.118 / 0.170 | 0.120 / 0.172 / 0.275 | 0.00 | 0.00 |
| insert | 12,313.6 | 10,954.2 | -11.0% | 0.299 / 0.416 / 0.636 | 0.317 / 0.513 / 0.919 | 537.56 | 830.24 |
| insert-bulk | 3,624.1 | 1,280.0 | -64.7% | 0.889 / 2.189 / 3.879 | 2.870 / 4.420 / 7.337 | 16,214.75 | 25,134.33 |
| update | 11,286.6 | 2,426.0 | -78.5% | 0.310 / 0.493 / 0.857 | 1.516 / 2.711 / 3.832 | 525.52 | 1,018.82 |
| delete-reinsert | 11,260.6 | 1,416.8 | -87.4% | 0.321 / 0.490 / 0.738 | 2.715 / 4.111 / 5.163 | 577.78 | 916.11 |
| mixed50 | 18,671.7 | 1,518.5 | -91.9% | 0.200 / 0.468 / 0.694 | 2.321 / 4.799 / 6.202 | 271.80 | 458.84 |

| Trial metric | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| Maintenance-inclusive TPS | 32,766.60 | 21,753.26 |
| Maintenance seconds | 2.75 | 15.29 |
| Maintenance WAL MiB | 12.97 | 1,107.25 |
| COPY WAL MiB | 4.17 | 5.26 |
| Workload container CPU seconds | 1,824.23 | 2,373.57 |
| Peak container memory MiB | 3,816.71 | 2,449.86 |
| Pre-maintenance table MiB | 1,220.12 | 573.00 |
| Pre-maintenance index MiB | 1,200.05 | 449.46 |
| Pre-maintenance estimated live rows | 9,084,863.00 | 3,639,025.00 |

Unfiltered maintenance-inclusive TPS medians were 31,056.8 and 21,466.5. Fixed-duration writes produced different row counts, so these storage and total maintenance measurements reflect unequal outputs.

### 100,000 users · 2 matched rounds

| Workload | PG TPS | HybridDB TPS | TPS change | PG p50 / p95 / p99 ms | HybridDB p50 / p95 / p99 ms | PG WAL B/tx | HybridDB WAL B/tx |
| --- | ---: | ---: | ---: | --- | --- | ---: | ---: |
| read | 56,827.9 | 40,909.7 | -28.0% | 0.066 / 0.102 / 0.130 | 0.092 / 0.135 / 0.208 | 0.00 | 0.00 |
| miss | 56,738.5 | 57,175.2 | +0.8% | 0.063 / 0.106 / 0.150 | 0.064 / 0.106 / 0.154 | 0.08 | 0.08 |
| age | 43,417.3 | 10,865.1 | -75.0% | 0.090 / 0.123 / 0.158 | 0.328 / 0.603 / 0.808 | 0.01 | 0.02 |
| secondary | 49,526.1 | 35,257.1 | -28.8% | 0.072 / 0.126 / 0.203 | 0.116 / 0.150 / 0.202 | 0.00 | 0.00 |
| name | 2,787.4 | 285.2 | -89.8% | 1.222 / 2.194 / 12.671 | 13.591 / 16.218 / 18.977 | 0.00 | 0.01 |
| name-miss | 56,996.8 | 61,695.8 | +8.2% | 0.062 / 0.110 / 0.170 | 0.060 / 0.097 / 0.124 | 0.00 | 0.00 |
| range | 36,416.5 | 26,405.5 | -27.5% | 0.104 / 0.145 / 0.224 | 0.149 / 0.197 / 0.250 | 0.00 | 0.00 |
| insert | 12,146.8 | 12,132.8 | -0.1% | 0.302 / 0.424 / 0.643 | 0.305 / 0.435 / 0.575 | 541.84 | 833.43 |
| insert-bulk | 4,086.9 | 1,388.0 | -66.0% | 0.857 / 1.657 / 2.737 | 2.752 / 3.850 / 5.835 | 16,088.01 | 25,006.38 |
| update | 11,493.3 | 5,130.0 | -55.4% | 0.312 / 0.475 / 0.719 | 0.716 / 1.190 / 1.688 | 509.54 | 1,135.55 |
| delete-reinsert | 11,401.4 | 3,525.3 | -69.1% | 0.312 / 0.484 / 0.826 | 1.063 / 1.792 / 2.327 | 619.08 | 913.49 |
| mixed50 | 18,391.1 | 4,132.4 | -77.5% | 0.206 / 0.468 / 0.660 | 0.832 / 2.010 / 2.660 | 313.51 | 732.98 |

| Trial metric | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| Maintenance-inclusive TPS | 29,831.94 | 21,115.22 |
| Maintenance seconds | 4.38 | 15.49 |
| Maintenance WAL MiB | 24.73 | 1,307.67 |
| COPY WAL MiB | 42.32 | 54.30 |
| Workload container CPU seconds | 1,850.91 | 2,323.07 |
| Peak container memory MiB | 3,899.03 | 2,613.25 |
| Pre-maintenance table MiB | 1,324.55 | 698.84 |
| Pre-maintenance index MiB | 1,268.46 | 494.61 |
| Pre-maintenance estimated live rows | 10,036,501.50 | 4,040,127.00 |

Unfiltered maintenance-inclusive TPS medians were 29,494.0 and 21,359.5. Fixed-duration writes produced different row counts, so these storage and total maintenance measurements reflect unequal outputs.

### 500,000 users · 2 matched rounds

| Workload | PG TPS | HybridDB TPS | TPS change | PG p50 / p95 / p99 ms | HybridDB p50 / p95 / p99 ms | PG WAL B/tx | HybridDB WAL B/tx |
| --- | ---: | ---: | ---: | --- | --- | ---: | ---: |
| read | 54,657.2 | 39,549.6 | -27.6% | 0.069 / 0.107 / 0.136 | 0.101 / 0.138 / 0.177 | 0.00 | 0.00 |
| miss | 56,734.0 | 57,606.2 | +1.5% | 0.066 / 0.105 / 0.134 | 0.065 / 0.104 / 0.132 | 0.08 | 0.08 |
| age | 41,372.1 | 9,838.7 | -76.2% | 0.095 / 0.134 / 0.164 | 0.369 / 0.688 / 0.761 | 0.01 | 0.00 |
| secondary | 51,439.2 | 31,171.9 | -39.4% | 0.073 / 0.115 / 0.146 | 0.132 / 0.170 / 0.204 | 0.00 | 0.00 |
| name | 475.3 | 56.5 | -88.1% | 7.107 / 22.338 / 30.464 | 70.241 / 76.213 / 82.628 | 0.00 | 0.02 |
| name-miss | 58,299.7 | 58,532.8 | +0.4% | 0.064 / 0.104 / 0.134 | 0.064 / 0.104 / 0.138 | 0.00 | 0.00 |
| range | 35,786.5 | 24,090.9 | -32.7% | 0.109 / 0.148 / 0.184 | 0.164 / 0.225 / 0.286 | 0.00 | 0.00 |
| insert | 12,022.7 | 11,243.9 | -6.5% | 0.314 / 0.418 / 0.581 | 0.325 / 0.489 / 0.682 | 541.89 | 833.73 |
| insert-bulk | 3,485.4 | 1,335.8 | -61.7% | 0.889 / 2.272 / 3.772 | 2.841 / 4.053 / 6.119 | 16,087.21 | 24,989.11 |
| update | 10,523.5 | 5,646.8 | -46.3% | 0.325 / 0.520 / 1.358 | 0.619 / 1.016 / 1.656 | 697.76 | 1,454.78 |
| delete-reinsert | 10,110.0 | 4,275.7 | -57.7% | 0.330 / 0.545 / 1.350 | 0.791 / 1.502 / 2.611 | 774.91 | 1,363.41 |
| mixed50 | 16,077.6 | 6,259.8 | -61.1% | 0.210 / 0.504 / 1.201 | 0.558 / 1.361 / 2.034 | 421.72 | 626.03 |

| Trial metric | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| Maintenance-inclusive TPS | 29,059.77 | 20,304.08 |
| Maintenance seconds | 4.53 | 17.47 |
| Maintenance WAL MiB | 84.88 | 1,450.72 |
| COPY WAL MiB | 210.56 | 267.92 |
| Workload container CPU seconds | 1,834.93 | 2,260.91 |
| Peak container memory MiB | 3,830.15 | 2,820.80 |
| Pre-maintenance table MiB | 1,219.70 | 778.08 |
| Pre-maintenance index MiB | 1,222.02 | 547.39 |
| Pre-maintenance estimated live rows | 9,387,334.00 | 4,289,229.00 |

Unfiltered maintenance-inclusive TPS medians were 29,229.6 and 19,960.2. Fixed-duration writes produced different row counts, so these storage and total maintenance measurements reflect unequal outputs.

### 1,000,000 users · 1 matched round

| Workload | PG TPS | HybridDB TPS | TPS change | PG p50 / p95 / p99 ms | HybridDB p50 / p95 / p99 ms | PG WAL B/tx | HybridDB WAL B/tx |
| --- | ---: | ---: | ---: | --- | --- | ---: | ---: |
| read | 48,150.6 | 32,408.8 | -32.7% | 0.070 / 0.132 / 0.245 | 0.109 / 0.190 / 0.327 | 0.00 | 0.00 |
| miss | 57,575.7 | 59,061.3 | +2.6% | 0.064 / 0.104 / 0.153 | 0.063 / 0.102 / 0.136 | 0.08 | 0.08 |
| age | 40,016.3 | 9,022.5 | -77.5% | 0.094 / 0.138 / 0.224 | 0.400 / 0.752 / 0.881 | 0.00 | 0.00 |
| secondary | 50,709.0 | 25,162.6 | -50.4% | 0.073 / 0.112 / 0.163 | 0.147 / 0.232 / 0.386 | 0.00 | 0.00 |
| name | 183.6 | 24.7 | -86.6% | 18.509 / 43.275 / 62.804 | 153.994 / 199.358 / 272.446 | 0.00 | 0.00 |
| name-miss | 59,454.2 | 59,608.5 | +0.3% | 0.062 / 0.103 / 0.141 | 0.062 / 0.103 / 0.143 | 0.00 | 0.00 |
| range | 34,627.2 | 23,198.7 | -33.0% | 0.106 / 0.155 / 0.280 | 0.169 / 0.239 / 0.327 | 0.00 | 0.00 |
| insert | 10,082.6 | 11,198.1 | +11.1% | 0.326 / 0.601 / 1.233 | 0.321 / 0.521 / 0.736 | 541.85 | 833.17 |
| insert-bulk | 3,710.1 | 1,367.0 | -63.2% | 0.902 / 1.764 / 3.189 | 2.824 / 3.814 / 5.197 | 16,074.23 | 24,992.07 |
| update | 9,381.7 | 5,461.4 | -41.8% | 0.352 / 0.685 / 1.329 | 0.630 / 1.115 / 1.901 | 1,046.39 | 1,812.88 |
| delete-reinsert | 8,733.5 | 4,840.7 | -44.6% | 0.354 / 0.706 / 1.462 | 0.745 / 1.219 / 1.795 | 1,154.44 | 1,484.41 |
| mixed50 | 13,043.2 | 6,759.3 | -48.2% | 0.234 / 0.685 / 1.923 | 0.539 / 1.230 / 1.754 | 778.26 | 929.04 |

| Trial metric | PostgreSQL | HybridDB |
| --- | ---: | ---: |
| Maintenance-inclusive TPS | 27,512.88 | 19,359.00 |
| Maintenance seconds | 11.86 | 17.66 |
| Maintenance WAL MiB | 164.90 | 1,636.75 |
| COPY WAL MiB | 420.77 | 535.74 |
| Workload container CPU seconds | 1,837.09 | 2,243.77 |
| Peak container memory MiB | 3,870.02 | 3,083.37 |
| Pre-maintenance table MiB | 1,284.70 | 884.32 |
| Pre-maintenance index MiB | 1,336.70 | 620.76 |
| Pre-maintenance estimated live rows | 9,985,593.00 | 4,789,312.00 |

Unfiltered maintenance-inclusive TPS medians were 1,450.4 and 19,380.3. Fixed-duration writes produced different row counts, so these storage and total maintenance measurements reflect unequal outputs.

## One-million-user ablation

All enabled Bloom modes reported 1,198,132 bytes per prepared index, for each of three indexes. OFF built no filter. This is the reported filter budget and does not establish equal total container memory. Disabling batching also changes the controller branch. Disabling adaptation leaves asynchronous staging enabled and disables the conditional B-tree fallback. No case disables compaction.

| Variant | Valid trials | Miss TPS | Name-miss TPS | 32-row insert TPS | Mixed TPS | Inclusive TPS | Maintenance s | Insert WAL B/tx | Manual compaction s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| integrated | 2 | 56,331.83 | 60,636.73 | 1,290.93 | 9,556.67 | 29,964.31 | 15.90 | 24,990.91 | 6.82 |
| buffered-off | 2 | 58,293.79 | 60,622.23 | 1,332.35 | 10,292.06 | 30,696.96 | 15.08 | 22,971.47 | 6.79 |
| adaptive-off | 3 | 55,312.40 | 60,059.47 | 881.30 | 10,806.56 | 30,476.43 | 10.33 | 25,630.25 | 4.21 |
| batching-off | 3 | 58,209.29 | 60,188.29 | 314.80 | 3,642.61 | 22,513.63 | 85.19 | 282,334.40 | 16.89 |
| bloom-off | 3 | 54,083.65 | 59,496.42 | 1,403.39 | 10,644.39 | 29,665.76 | 14.31 | 24,992.17 | 6.03 |
| bloom-single | 3 | 57,817.75 | 60,438.57 | 1,298.02 | 9,774.71 | 30,812.94 | 14.56 | 25,031.43 | 6.15 |
| bloom-dual | 3 | 58,650.91 | 59,857.15 | 1,338.83 | 10,130.22 | 30,475.20 | 14.75 | 24,988.65 | 5.44 |

| Variant | Inclusive change | Miss change | Name-miss change | Insert change | Mixed change | All-case inclusive median |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| integrated | +0.0% | +0.0% | +0.0% | +0.0% | +0.0% | 29,032.2 |
| buffered-off | +2.4% | +3.5% | -0.0% | +3.2% | +7.7% | 30,479.4 |
| adaptive-off | +1.7% | -1.8% | -1.0% | -31.7% | +13.1% | 30,476.4 |
| batching-off | -24.9% | +3.3% | -0.7% | -75.6% | -61.9% | 22,513.6 |
| bloom-off | -1.0% | -4.0% | -1.9% | +8.7% | +11.4% | 29,665.8 |
| bloom-single | +2.8% | +2.6% | -0.3% | +0.5% | +2.3% | 30,812.9 |
| bloom-dual | +1.7% | +4.1% | -1.3% | +3.7% | +6.0% | 30,475.2 |

Ablation deltas use the integrated configuration as the reference. With two or three trials per configuration, small differences do not establish a stable ranking.

Raw inputs are results/core-matrix.9fSfNg, results/core-matrix.ZkaR4V, and results/release-benchmarks.JZbGjk.

## Equal-row storage after load and initial vacuum

| Users | PG table MiB | PG indexes MiB | HybridDB table MiB | HybridDB indexes MiB |
| ---: | ---: | ---: | ---: | ---: |
| 10,000 | 1.25 | 1.07 | 1.98 | 1.12 |
| 100,000 | 12.60 | 11.70 | 20.09 | 11.67 |
| 500,000 | 61.11 | 58.15 | 99.96 | 58.18 |
| 1,000,000 | 122.12 | 116.03 | 199.80 | 116.07 |

## Ablation resource and latency detail

| Variant | CPU s | Peak memory MiB | Maintenance WAL MiB | Pre-maintenance table / indexes MiB |
| --- | ---: | ---: | ---: | --- |
| integrated | 688.71 | 2,737.86 | 1,261.51 | 666.89 / 501.83 |
| buffered-off | 646.20 | 2,749.65 | 1,289.55 | 677.24 / 497.37 |
| adaptive-off | 676.56 | 2,477.52 | 1,051.58 | 517.13 / 375.87 |
| batching-off | 558.24 | 3,841.23 | 7,024.58 | 12,073.45 / 204.30 |
| bloom-off | 694.45 | 2,795.82 | 1,336.70 | 706.13 / 530.02 |
| bloom-single | 667.97 | 2,753.84 | 1,263.09 | 666.41 / 503.34 |
| bloom-dual | 692.42 | 2,761.90 | 1,296.44 | 681.95 / 511.91 |

| Variant | PK miss p50 / p95 / p99 ms | Name miss p50 / p95 / p99 ms | 32-row insert p50 / p95 / p99 ms | Mixed p50 / p95 / p99 ms |
| --- | --- | --- | --- | --- |
| integrated | 0.064 / 0.107 / 0.159 | 0.061 / 0.100 / 0.136 | 2.894 / 4.419 / 6.612 | 0.405 / 0.873 / 1.366 |
| buffered-off | 0.064 / 0.102 / 0.135 | 0.061 / 0.098 / 0.128 | 2.923 / 4.047 / 5.314 | 0.385 / 0.789 / 1.168 |
| adaptive-off | 0.066 / 0.116 / 0.169 | 0.061 / 0.104 / 0.146 | 4.194 / 6.362 / 9.862 | 0.375 / 0.763 / 1.053 |
| batching-off | 0.064 / 0.101 / 0.131 | 0.062 / 0.099 / 0.129 | 8.595 / 15.231 / 112.856 | 0.646 / 2.834 / 9.126 |
| bloom-off | 0.066 / 0.116 / 0.177 | 0.063 / 0.102 / 0.137 | 2.733 / 3.790 / 5.485 | 0.374 / 0.767 / 1.031 |
| bloom-single | 0.064 / 0.103 / 0.144 | 0.062 / 0.099 / 0.131 | 2.887 / 4.464 / 5.553 | 0.385 / 0.828 / 1.748 |
| bloom-dual | 0.064 / 0.100 / 0.125 | 0.062 / 0.101 / 0.134 | 2.848 / 3.988 / 5.632 | 0.389 / 0.823 / 1.374 |
