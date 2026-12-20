# HybridDB benchmark

Staged-write publication experiment. The measured candidate was reverted after the standard comparison.

6/6 completed trials, 0 incomplete or invalid attempts.

Completed trials passed timing, transaction accounting and fixture checks. Paired change is the median of matched-round changes. A consistent direction across at least three pairs and a 5% median change controls chart color. Peak memory is the container high-water mark. CPU cores include server and client activity. Inclusive TPS includes measured windows and end maintenance, excluding setup and warmup.

## Matched throughput

| Rows | Workload | Reference | Variant | Pairs | Reference TPS | Variant TPS | Median TPS ratio | Paired change | Min / max |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1000000 | read | postgresql | hybriddb | 3 | 55,727.5 | 36,608.7 | -34.3% | -34.8% | -48.1% / -31.3% |
| 1000000 | miss | postgresql | hybriddb | 3 | 57,954.0 | 58,846.0 | +1.5% | -1.8% | -4.8% / +1.5% |
| 1000000 | secondary | postgresql | hybriddb | 3 | 51,572.3 | 32,571.1 | -36.8% | -35.3% | -38.6% / -34.0% |
| 1000000 | name | postgresql | hybriddb | 3 | 231.8 | 63.1 | -72.8% | -72.8% | -77.5% / -72.1% |
| 1000000 | name-miss | postgresql | hybriddb | 3 | 60,897.4 | 60,161.7 | -1.2% | -1.2% | -9.4% / +5.4% |
| 1000000 | age | postgresql | hybriddb | 3 | 42,964.4 | 26,718.5 | -37.8% | -39.2% | -40.6% / -35.6% |
| 1000000 | range | postgresql | hybriddb | 3 | 36,323.9 | 22,646.5 | -37.7% | -37.7% | -38.6% / -35.7% |
| 1000000 | insert | postgresql | hybriddb | 3 | 11,343.4 | 11,136.4 | -1.8% | -0.7% | -2.8% / -0.6% |
| 1000000 | insert-bulk | postgresql | hybriddb | 3 | 4,031.8 | 1,325.6 | -67.1% | -66.5% | -68.3% / -65.6% |
| 1000000 | update | postgresql | hybriddb | 3 | 9,576.5 | 7,260.7 | -24.2% | -24.2% | -32.3% / -17.3% |
| 1000000 | delete-reinsert | postgresql | hybriddb | 3 | 10,877.5 | 7,104.2 | -34.7% | -33.8% | -39.7% / -31.0% |
| 1000000 | mixed50 | postgresql | hybriddb | 3 | 17,894.5 | 10,380.6 | -42.0% | -42.8% | -50.5% / -37.3% |

## Read and write measurements

| Rows | Round | Variant | Workload | TPS | P50 ms | P95 ms | P99 ms | WAL B/tx | CPU cores | Peak MiB |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1000000 | 1 | hybriddb | read | 27,991.191 | 0.111 | 0.230 | 0.532 | 0.000 | 3.18 | 1704.0 |
| 1000000 | 1 | hybriddb | miss | 54,818.734 | 0.065 | 0.115 | 0.182 | 0.000 | 3.15 | 1714.7 |
| 1000000 | 1 | hybriddb | secondary | 32,261.409 | 0.120 | 0.182 | 0.290 | 0.000 | 3.52 | 1714.7 |
| 1000000 | 1 | hybriddb | name | 64.238 | 60.877 | 86.421 | 102.211 | 0.000 | 3.99 | 1714.7 |
| 1000000 | 1 | hybriddb | name-miss | 62,458.119 | 0.060 | 0.095 | 0.121 | 0.000 | 3.26 | 1719.7 |
| 1000000 | 1 | hybriddb | age | 26,718.527 | 0.147 | 0.202 | 0.297 | 0.000 | 3.65 | 1719.7 |
| 1000000 | 1 | hybriddb | range | 22,646.461 | 0.173 | 0.240 | 0.319 | 0.000 | 3.69 | 1719.7 |
| 1000000 | 1 | hybriddb | insert | 11,136.410 | 0.322 | 0.536 | 0.730 | 833.438 | 1.48 | 1764.8 |
| 1000000 | 1 | hybriddb | insert-bulk | 1,270.996 | 2.910 | 4.194 | 6.298 | 24,984.786 | 2.45 | 2008.1 |
| 1000000 | 1 | hybriddb | update | 7,365.429 | 0.498 | 0.841 | 1.220 | 3,109.901 | 1.92 | 2084.5 |
| 1000000 | 1 | hybriddb | delete-reinsert | 6,714.885 | 0.508 | 0.820 | 1.324 | 954.505 | 2.07 | 2144.8 |
| 1000000 | 1 | hybriddb | mixed50 | 10,380.635 | 0.358 | 0.753 | 1.062 | 477.522 | 2.50 | 2182.4 |
| 1000000 | 1 | postgresql | read | 53,952.746 | 0.068 | 0.109 | 0.153 | 0.000 | 3.22 | 1429.9 |
| 1000000 | 1 | postgresql | miss | 57,554.870 | 0.064 | 0.106 | 0.145 | 0.000 | 3.23 | 1430.3 |
| 1000000 | 1 | postgresql | secondary | 49,856.461 | 0.074 | 0.116 | 0.170 | 0.000 | 3.27 | 1430.3 |
| 1000000 | 1 | postgresql | name | 230.002 | 15.230 | 37.392 | 44.361 | 0.000 | 4.00 | 1432.3 |
| 1000000 | 1 | postgresql | name-miss | 59,265.650 | 0.062 | 0.103 | 0.146 | 0.339 | 3.22 | 1432.3 |
| 1000000 | 1 | postgresql | age | 41,470.557 | 0.093 | 0.131 | 0.184 | 0.000 | 3.42 | 1432.3 |
| 1000000 | 1 | postgresql | range | 36,323.900 | 0.106 | 0.141 | 0.184 | 0.000 | 3.48 | 1432.3 |
| 1000000 | 1 | postgresql | insert | 11,451.444 | 0.313 | 0.483 | 0.757 | 540.826 | 1.14 | 1471.0 |
| 1000000 | 1 | postgresql | insert-bulk | 3,696.061 | 0.826 | 1.681 | 2.605 | 16,047.016 | 1.85 | 2699.6 |
| 1000000 | 1 | postgresql | update | 8,907.611 | 0.381 | 0.743 | 1.124 | 6,156.477 | 1.27 | 2728.7 |
| 1000000 | 1 | postgresql | delete-reinsert | 11,127.078 | 0.321 | 0.519 | 0.830 | 613.859 | 1.31 | 2752.7 |
| 1000000 | 1 | postgresql | mixed50 | 18,143.828 | 0.205 | 0.458 | 0.606 | 259.442 | 1.65 | 2770.3 |
| 1000000 | 2 | hybriddb | read | 36,608.661 | 0.106 | 0.150 | 0.214 | 0.000 | 3.48 | 2520.0 |
| 1000000 | 2 | hybriddb | miss | 58,846.024 | 0.063 | 0.101 | 0.133 | 0.000 | 3.25 | 2520.0 |
| 1000000 | 2 | hybriddb | secondary | 34,052.253 | 0.116 | 0.169 | 0.254 | 0.000 | 3.56 | 2520.0 |
| 1000000 | 2 | hybriddb | name | 53.231 | 65.408 | 114.414 | 298.720 | 0.000 | 3.94 | 2520.0 |
| 1000000 | 2 | hybriddb | name-miss | 56,135.901 | 0.062 | 0.116 | 0.190 | 0.000 | 3.12 | 2520.0 |
| 1000000 | 2 | hybriddb | age | 27,575.622 | 0.144 | 0.199 | 0.269 | 0.000 | 3.68 | 2520.0 |
| 1000000 | 2 | hybriddb | range | 22,360.630 | 0.168 | 0.268 | 0.422 | 0.000 | 3.69 | 2520.0 |
| 1000000 | 2 | hybriddb | insert | 10,707.349 | 0.336 | 0.558 | 0.792 | 833.137 | 1.51 | 2520.0 |
| 1000000 | 2 | hybriddb | insert-bulk | 1,349.461 | 2.853 | 3.825 | 4.596 | 24,983.703 | 2.50 | 2520.0 |
| 1000000 | 2 | hybriddb | update | 6,901.316 | 0.492 | 1.012 | 2.232 | 3,111.204 | 1.88 | 2520.0 |
| 1000000 | 2 | hybriddb | delete-reinsert | 7,104.198 | 0.501 | 0.764 | 1.065 | 960.625 | 2.08 | 2520.0 |
| 1000000 | 2 | hybriddb | mixed50 | 8,865.815 | 0.377 | 0.910 | 1.760 | 468.647 | 2.46 | 2520.0 |
| 1000000 | 2 | postgresql | read | 56,169.944 | 0.067 | 0.106 | 0.144 | 0.000 | 3.26 | 2770.3 |
| 1000000 | 2 | postgresql | miss | 57,954.001 | 0.064 | 0.104 | 0.143 | 0.000 | 3.21 | 2770.3 |
| 1000000 | 2 | postgresql | secondary | 51,572.332 | 0.072 | 0.115 | 0.169 | 0.000 | 3.32 | 2770.3 |
| 1000000 | 2 | postgresql | name | 237.055 | 14.660 | 36.358 | 43.769 | 0.000 | 4.00 | 2770.3 |
| 1000000 | 2 | postgresql | name-miss | 61,930.416 | 0.061 | 0.099 | 0.133 | 0.000 | 3.25 | 2770.3 |
| 1000000 | 2 | postgresql | age | 46,417.596 | 0.088 | 0.130 | 0.199 | 0.000 | 3.46 | 2770.3 |
| 1000000 | 2 | postgresql | range | 36,427.714 | 0.105 | 0.144 | 0.223 | 0.000 | 3.46 | 2770.3 |
| 1000000 | 2 | postgresql | insert | 10,767.077 | 0.303 | 0.532 | 1.020 | 540.761 | 1.13 | 2770.3 |
| 1000000 | 2 | postgresql | insert-bulk | 4,031.794 | 0.897 | 1.577 | 2.348 | 16,051.832 | 1.86 | 2770.3 |
| 1000000 | 2 | postgresql | update | 10,200.963 | 0.337 | 0.621 | 0.959 | 3,243.900 | 1.30 | 2770.3 |
| 1000000 | 2 | postgresql | delete-reinsert | 10,291.893 | 0.336 | 0.585 | 0.898 | 1,575.341 | 1.33 | 2770.3 |
| 1000000 | 2 | postgresql | mixed50 | 17,894.535 | 0.202 | 0.468 | 0.657 | 254.440 | 1.62 | 2770.3 |
| 1000000 | 3 | hybriddb | read | 38,298.095 | 0.105 | 0.145 | 0.195 | 0.000 | 3.49 | 2598.2 |
| 1000000 | 3 | hybriddb | miss | 59,002.087 | 0.063 | 0.104 | 0.144 | 0.000 | 3.25 | 2598.2 |
| 1000000 | 3 | hybriddb | secondary | 32,571.118 | 0.119 | 0.179 | 0.284 | 0.000 | 3.54 | 2598.2 |
| 1000000 | 3 | hybriddb | name | 63.145 | 62.380 | 88.083 | 97.379 | 0.000 | 4.00 | 2598.2 |
| 1000000 | 3 | hybriddb | name-miss | 60,161.703 | 0.062 | 0.102 | 0.137 | 0.000 | 3.22 | 2598.2 |
| 1000000 | 3 | hybriddb | age | 26,118.638 | 0.149 | 0.216 | 0.320 | 0.000 | 3.64 | 2598.2 |
| 1000000 | 3 | hybriddb | range | 23,104.226 | 0.169 | 0.235 | 0.297 | 0.000 | 3.69 | 2598.2 |
| 1000000 | 3 | hybriddb | insert | 11,265.199 | 0.322 | 0.517 | 0.689 | 833.296 | 1.56 | 2598.2 |
| 1000000 | 3 | hybriddb | insert-bulk | 1,325.558 | 2.906 | 4.099 | 5.880 | 24,999.621 | 2.72 | 2598.2 |
| 1000000 | 3 | hybriddb | update | 7,260.748 | 0.505 | 0.849 | 1.228 | 3,148.102 | 2.02 | 2598.2 |
| 1000000 | 3 | hybriddb | delete-reinsert | 7,198.902 | 0.497 | 0.760 | 1.093 | 950.825 | 2.12 | 2598.2 |
| 1000000 | 3 | hybriddb | mixed50 | 10,762.510 | 0.351 | 0.743 | 1.023 | 474.205 | 2.64 | 2598.2 |
| 1000000 | 3 | postgresql | read | 55,727.505 | 0.067 | 0.108 | 0.146 | 0.000 | 3.26 | 2770.3 |
| 1000000 | 3 | postgresql | miss | 60,090.432 | 0.063 | 0.099 | 0.125 | 0.000 | 3.24 | 2770.3 |
| 1000000 | 3 | postgresql | secondary | 53,061.250 | 0.071 | 0.112 | 0.159 | 0.000 | 3.32 | 2770.3 |
| 1000000 | 3 | postgresql | name | 231.838 | 14.865 | 37.468 | 44.012 | 0.000 | 4.00 | 2770.3 |
| 1000000 | 3 | postgresql | name-miss | 60,897.417 | 0.061 | 0.102 | 0.138 | 0.000 | 3.24 | 2770.3 |
| 1000000 | 3 | postgresql | age | 42,964.383 | 0.091 | 0.129 | 0.183 | 0.000 | 3.43 | 2770.3 |
| 1000000 | 3 | postgresql | range | 35,946.012 | 0.106 | 0.149 | 0.233 | 0.000 | 3.48 | 2770.3 |
| 1000000 | 3 | postgresql | insert | 11,343.429 | 0.318 | 0.489 | 0.743 | 540.867 | 1.15 | 2770.3 |
| 1000000 | 3 | postgresql | insert-bulk | 4,182.988 | 0.872 | 1.472 | 2.248 | 16,051.900 | 1.88 | 2770.3 |
| 1000000 | 3 | postgresql | update | 9,576.473 | 0.356 | 0.664 | 0.931 | 5,229.255 | 1.27 | 2770.3 |
| 1000000 | 3 | postgresql | delete-reinsert | 10,877.543 | 0.323 | 0.519 | 0.829 | 617.365 | 1.29 | 2770.3 |
| 1000000 | 3 | postgresql | mixed50 | 17,154.354 | 0.210 | 0.517 | 0.749 | 1,130.227 | 1.57 | 2770.3 |

## Initial storage and end-of-trial maintenance

| Rows | Round | Variant | Table MiB | Index MiB | Maintenance s | Compaction s | Inclusive TPS |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1000000 | 1 | hybriddb | 199.8 | 116.1 | 7.691 | 3.333 | 21,065.8 |
| 1000000 | 1 | postgresql | 122.1 | 116.0 | 2.103 | — | 28,973.6 |
| 1000000 | 2 | hybriddb | 199.8 | 116.1 | 7.760 | 3.15 | 21,596.3 |
| 1000000 | 2 | postgresql | 122.1 | 116.0 | 1.604 | — | 30,038.7 |
| 1000000 | 3 | hybriddb | 199.8 | 116.1 | 7.616 | 2.647 | 22,142.6 |
| 1000000 | 3 | postgresql | 122.1 | 116.0 | 1.894 | — | 29,837.3 |

## Environment and attempt provenance

```json
{
  "run": "hybriddb/results/write-fit-screen/standard",
  "config": {
    "profile": "standard",
    "experiment": null,
    "sizes": [
      1000000
    ],
    "seconds": 15,
    "rounds": 3,
    "clients": 4,
    "warmup": 5,
    "seed_base": 1729,
    "variants": [
      "postgresql",
      "hybriddb"
    ],
    "workloads": [
      "read",
      "miss",
      "secondary",
      "name",
      "name-miss",
      "age",
      "range",
      "insert",
      "insert-bulk",
      "update",
      "delete-reinsert",
      "mixed50"
    ],
    "images": {
      "postgresql": "sha256:9e9626dc5d3826626ea9f72406e9fbf77b87dca94b46a3d1caf89b541b88659d",
      "hybriddb": "sha256:1c822859ffd559356ca201ec4c830653689ea9ff9487508bc05fb52e25470e05"
    },
    "dataset_sha256": {
      "1000000": "c607b7c2f902d21d61c71be031b85ceafb071087d60952dd1a60ecf7d5cd3ea8"
    },
    "harness_sha256": "b3900b5d38f669036462db3e3174785996d8bc53e7bad6a56386578c6b877fca",
    "total": 6,
    "host": "macOS-27.2.1-arm64-arm-64bit-Mach-O",
    "docker": "29.7.2",
    "resources": {
      "cpus": 4,
      "memory": "4g",
      "shared_buffers": "256MB",
      "shm": "512m"
    },
    "durability": {
      "fsync": true,
      "synchronous_commit": true,
      "full_page_writes": true,
      "checksums": true
    }
  },
  "incomplete_attempts": []
}
```
