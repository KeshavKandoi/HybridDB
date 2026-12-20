# HybridDB benchmark

6/6 completed trials, 0 incomplete or invalid attempts.

Completed trials passed timing, transaction accounting and fixture checks. Paired change is the median of matched-round changes. A consistent direction across at least three pairs and a 5% median change controls chart color. Peak memory is the container high-water mark. CPU cores include server and client activity. Inclusive TPS includes measured windows and end maintenance, excluding setup and warmup.

## Matched throughput

| Rows | Workload | Reference | Variant | Pairs | Reference TPS | Variant TPS | Median TPS ratio | Paired change | Min / max |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1000000 | read | postgresql | hybriddb | 3 | 53,713.8 | 37,559.7 | -30.1% | -31.6% | -33.0% / -23.5% |
| 1000000 | miss | postgresql | hybriddb | 3 | 56,845.8 | 59,621.9 | +4.9% | +0.8% | -4.8% / +12.4% |
| 1000000 | secondary | postgresql | hybriddb | 3 | 51,433.2 | 31,997.2 | -37.8% | -37.8% | -43.2% / -31.2% |
| 1000000 | name | postgresql | hybriddb | 3 | 201.3 | 65.0 | -67.7% | -67.7% | -72.6% / -66.1% |
| 1000000 | name-miss | postgresql | hybriddb | 3 | 59,424.5 | 61,707.0 | +3.8% | +0.5% | -2.5% / +13.2% |
| 1000000 | age | postgresql | hybriddb | 3 | 41,303.8 | 27,919.8 | -32.4% | -32.4% | -33.4% / -30.3% |
| 1000000 | range | postgresql | hybriddb | 3 | 37,527.4 | 22,719.6 | -39.5% | -40.5% | -46.0% / -34.3% |
| 1000000 | insert | postgresql | hybriddb | 3 | 11,616.0 | 10,439.5 | -10.1% | -10.1% | -28.8% / +1.9% |
| 1000000 | insert-bulk | postgresql | hybriddb | 3 | 4,145.8 | 1,372.6 | -66.9% | -66.9% | -69.8% / -65.3% |
| 1000000 | update | postgresql | hybriddb | 3 | 8,691.7 | 7,194.9 | -17.2% | -17.2% | -17.8% / +12.0% |
| 1000000 | delete-reinsert | postgresql | hybriddb | 3 | 10,789.4 | 6,869.4 | -36.3% | -36.3% | -39.0% / -33.4% |
| 1000000 | mixed50 | postgresql | hybriddb | 3 | 17,015.8 | 10,485.3 | -38.4% | -39.0% | -43.1% / -36.7% |

## Read and write measurements

| Rows | Round | Variant | Workload | TPS | P50 ms | P95 ms | P99 ms | WAL B/tx | CPU cores | Peak MiB |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1000000 | 1 | hybriddb | read | 37,559.732 | 0.104 | 0.158 | 0.251 | 0.000 | 3.51 | 1857.7 |
| 1000000 | 1 | hybriddb | miss | 59,621.891 | 0.063 | 0.096 | 0.121 | 0.000 | 3.26 | 1865.9 |
| 1000000 | 1 | hybriddb | secondary | 29,172.888 | 0.124 | 0.212 | 0.374 | 0.000 | 3.48 | 1865.9 |
| 1000000 | 1 | hybriddb | name | 67.133 | 58.087 | 80.187 | 90.927 | 0.000 | 4.00 | 1865.9 |
| 1000000 | 1 | hybriddb | name-miss | 62,698.143 | 0.060 | 0.095 | 0.121 | 0.000 | 3.25 | 1866.6 |
| 1000000 | 1 | hybriddb | age | 28,078.396 | 0.143 | 0.181 | 0.214 | 0.000 | 3.66 | 1866.6 |
| 1000000 | 1 | hybriddb | range | 20,260.575 | 0.181 | 0.314 | 0.507 | 0.000 | 3.62 | 1866.6 |
| 1000000 | 1 | hybriddb | insert | 9,301.549 | 0.357 | 0.691 | 1.216 | 833.648 | 1.44 | 1895.7 |
| 1000000 | 1 | hybriddb | insert-bulk | 1,386.502 | 2.719 | 3.728 | 5.289 | 25,003.775 | 2.46 | 2286.2 |
| 1000000 | 1 | hybriddb | update | 6,238.871 | 0.540 | 1.002 | 2.005 | 3,466.624 | 1.88 | 2490.4 |
| 1000000 | 1 | hybriddb | delete-reinsert | 6,527.931 | 0.517 | 0.913 | 1.586 | 973.804 | 2.04 | 2528.4 |
| 1000000 | 1 | hybriddb | mixed50 | 9,678.950 | 0.359 | 0.844 | 1.435 | 492.002 | 2.46 | 2556.3 |
| 1000000 | 1 | postgresql | read | 56,069.259 | 0.067 | 0.102 | 0.133 | 0.000 | 3.26 | 1431.0 |
| 1000000 | 1 | postgresql | miss | 53,057.958 | 0.065 | 0.120 | 0.203 | 0.000 | 3.13 | 1431.0 |
| 1000000 | 1 | postgresql | secondary | 51,325.167 | 0.073 | 0.107 | 0.138 | 0.000 | 3.28 | 1431.0 |
| 1000000 | 1 | postgresql | name | 198.178 | 17.377 | 41.194 | 49.394 | 0.000 | 3.99 | 1431.0 |
| 1000000 | 1 | postgresql | name-miss | 55,383.691 | 0.062 | 0.111 | 0.186 | 0.375 | 3.15 | 1431.0 |
| 1000000 | 1 | postgresql | age | 40,259.188 | 0.094 | 0.135 | 0.215 | 0.000 | 3.40 | 1431.0 |
| 1000000 | 1 | postgresql | range | 37,527.416 | 0.105 | 0.135 | 0.177 | 0.000 | 3.50 | 1431.0 |
| 1000000 | 1 | postgresql | insert | 13,057.664 | 0.289 | 0.410 | 0.498 | 540.705 | 1.21 | 1478.1 |
| 1000000 | 1 | postgresql | insert-bulk | 3,995.131 | 0.820 | 1.575 | 2.329 | 16,041.208 | 1.89 | 2747.1 |
| 1000000 | 1 | postgresql | update | 5,569.467 | 0.472 | 1.404 | 4.116 | 9,112.754 | 1.37 | 2766.8 |
| 1000000 | 1 | postgresql | delete-reinsert | 9,802.734 | 0.350 | 0.654 | 1.116 | 645.114 | 1.32 | 2791.8 |
| 1000000 | 1 | postgresql | mixed50 | 17,015.776 | 0.216 | 0.516 | 0.746 | 253.789 | 1.62 | 2801.4 |
| 1000000 | 2 | hybriddb | read | 36,732.768 | 0.106 | 0.152 | 0.220 | 0.000 | 3.48 | 2948.6 |
| 1000000 | 2 | hybriddb | miss | 54,139.340 | 0.065 | 0.116 | 0.185 | 0.000 | 3.15 | 2948.6 |
| 1000000 | 2 | hybriddb | secondary | 31,997.203 | 0.120 | 0.175 | 0.266 | 0.000 | 3.52 | 2948.6 |
| 1000000 | 2 | hybriddb | name | 65.029 | 59.887 | 85.003 | 93.001 | 0.000 | 4.00 | 2948.6 |
| 1000000 | 2 | hybriddb | name-miss | 59,729.483 | 0.062 | 0.104 | 0.143 | 0.000 | 3.22 | 2948.6 |
| 1000000 | 2 | hybriddb | age | 27,919.788 | 0.144 | 0.188 | 0.236 | 0.000 | 3.67 | 2948.6 |
| 1000000 | 2 | hybriddb | range | 22,719.626 | 0.171 | 0.246 | 0.347 | 0.000 | 3.68 | 2948.6 |
| 1000000 | 2 | hybriddb | insert | 10,439.492 | 0.323 | 0.573 | 1.459 | 833.383 | 1.41 | 2948.6 |
| 1000000 | 2 | hybriddb | insert-bulk | 1,291.824 | 2.891 | 4.432 | 6.306 | 25,001.021 | 2.55 | 2948.6 |
| 1000000 | 2 | hybriddb | update | 7,194.869 | 0.519 | 0.851 | 1.172 | 3,181.485 | 1.90 | 2948.6 |
| 1000000 | 2 | hybriddb | delete-reinsert | 6,869.435 | 0.513 | 0.807 | 1.214 | 955.283 | 2.07 | 2948.6 |
| 1000000 | 2 | hybriddb | mixed50 | 10,501.041 | 0.347 | 0.743 | 1.093 | 482.023 | 2.58 | 2948.6 |
| 1000000 | 2 | postgresql | read | 53,713.813 | 0.068 | 0.112 | 0.158 | 0.000 | 3.23 | 1415.0 |
| 1000000 | 2 | postgresql | miss | 56,845.811 | 0.065 | 0.106 | 0.145 | 0.000 | 3.22 | 1415.0 |
| 1000000 | 2 | postgresql | secondary | 51,433.233 | 0.072 | 0.113 | 0.162 | 0.000 | 3.32 | 1415.0 |
| 1000000 | 2 | postgresql | name | 201.347 | 15.816 | 41.942 | 77.336 | 0.000 | 3.98 | 1415.1 |
| 1000000 | 2 | postgresql | name-miss | 59,424.455 | 0.061 | 0.102 | 0.144 | 0.350 | 3.21 | 1418.1 |
| 1000000 | 2 | postgresql | age | 41,303.848 | 0.094 | 0.133 | 0.185 | 0.000 | 3.43 | 1418.1 |
| 1000000 | 2 | postgresql | range | 38,196.910 | 0.104 | 0.133 | 0.165 | 0.000 | 3.52 | 1418.1 |
| 1000000 | 2 | postgresql | insert | 11,616.038 | 0.311 | 0.497 | 0.682 | 541.237 | 1.16 | 1459.8 |
| 1000000 | 2 | postgresql | insert-bulk | 4,279.482 | 0.796 | 1.323 | 2.081 | 16,052.932 | 1.93 | 2268.0 |
| 1000000 | 2 | postgresql | update | 8,691.730 | 0.383 | 0.756 | 1.263 | 5,539.410 | 1.28 | 2334.7 |
| 1000000 | 2 | postgresql | delete-reinsert | 10,789.387 | 0.329 | 0.517 | 0.757 | 612.401 | 1.27 | 2334.7 |
| 1000000 | 2 | postgresql | mixed50 | 16,598.514 | 0.212 | 0.543 | 0.808 | 1,110.034 | 1.62 | 2418.0 |
| 1000000 | 3 | hybriddb | read | 37,745.827 | 0.106 | 0.141 | 0.176 | 0.000 | 3.49 | 2960.3 |
| 1000000 | 3 | hybriddb | miss | 59,624.290 | 0.064 | 0.098 | 0.122 | 0.000 | 3.25 | 2960.3 |
| 1000000 | 3 | hybriddb | secondary | 36,799.404 | 0.113 | 0.146 | 0.179 | 0.000 | 3.61 | 2960.3 |
| 1000000 | 3 | hybriddb | name | 64.871 | 59.037 | 84.731 | 97.775 | 0.000 | 4.00 | 2960.3 |
| 1000000 | 3 | hybriddb | name-miss | 61,707.033 | 0.061 | 0.095 | 0.119 | 0.000 | 3.24 | 2960.3 |
| 1000000 | 3 | hybriddb | age | 27,910.345 | 0.144 | 0.186 | 0.230 | 0.000 | 3.67 | 2960.3 |
| 1000000 | 3 | hybriddb | range | 23,933.717 | 0.163 | 0.223 | 0.259 | 0.000 | 3.70 | 2960.3 |
| 1000000 | 3 | hybriddb | insert | 11,326.979 | 0.320 | 0.508 | 0.682 | 833.601 | 1.52 | 2960.3 |
| 1000000 | 3 | hybriddb | insert-bulk | 1,372.585 | 2.813 | 3.789 | 4.872 | 24,998.261 | 2.52 | 2960.3 |
| 1000000 | 3 | hybriddb | update | 7,749.041 | 0.484 | 0.755 | 1.020 | 2,887.058 | 1.94 | 2960.3 |
| 1000000 | 3 | hybriddb | delete-reinsert | 7,005.015 | 0.501 | 0.804 | 1.325 | 941.310 | 2.07 | 2960.3 |
| 1000000 | 3 | hybriddb | mixed50 | 10,485.300 | 0.362 | 0.772 | 1.054 | 1,521.040 | 2.66 | 2960.3 |
| 1000000 | 3 | postgresql | read | 49,359.160 | 0.069 | 0.121 | 0.199 | 0.000 | 3.14 | 2454.0 |
| 1000000 | 3 | postgresql | miss | 59,147.089 | 0.063 | 0.099 | 0.127 | 0.000 | 3.22 | 2454.0 |
| 1000000 | 3 | postgresql | secondary | 53,452.955 | 0.072 | 0.104 | 0.131 | 0.000 | 3.31 | 2454.0 |
| 1000000 | 3 | postgresql | name | 236.837 | 14.757 | 36.137 | 42.917 | 0.000 | 4.00 | 2454.0 |
| 1000000 | 3 | postgresql | name-miss | 63,274.022 | 0.060 | 0.093 | 0.115 | 0.000 | 3.28 | 2454.0 |
| 1000000 | 3 | postgresql | age | 41,928.868 | 0.091 | 0.126 | 0.199 | 0.000 | 3.40 | 2454.0 |
| 1000000 | 3 | postgresql | range | 36,433.624 | 0.106 | 0.138 | 0.187 | 0.000 | 3.48 | 2454.0 |
| 1000000 | 3 | postgresql | insert | 11,120.966 | 0.310 | 0.509 | 0.972 | 540.818 | 1.13 | 2454.0 |
| 1000000 | 3 | postgresql | insert-bulk | 4,145.788 | 0.874 | 1.516 | 2.433 | 16,531.959 | 1.85 | 2628.2 |
| 1000000 | 3 | postgresql | update | 9,426.499 | 0.352 | 0.666 | 0.995 | 3,784.137 | 1.23 | 2656.7 |
| 1000000 | 3 | postgresql | delete-reinsert | 11,489.100 | 0.315 | 0.450 | 0.607 | 591.342 | 1.26 | 2682.5 |
| 1000000 | 3 | postgresql | mixed50 | 17,203.013 | 0.215 | 0.461 | 0.633 | 268.306 | 1.63 | 2709.6 |

## Initial storage and end-of-trial maintenance

| Rows | Round | Variant | Table MiB | Index MiB | Maintenance s | Compaction s | Inclusive TPS |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1000000 | 1 | hybriddb | 199.8 | 116.1 | 4.798 | 4.038 | 21,944.7 |
| 1000000 | 1 | postgresql | 122.1 | 116.0 | 1.811 | — | 28,298.0 |
| 1000000 | 2 | hybriddb | 199.8 | 116.1 | 7.245 | 2.965 | 21,575.7 |
| 1000000 | 2 | postgresql | 122.1 | 116.0 | 1.902 | — | 29,098.4 |
| 1000000 | 3 | hybriddb | 199.8 | 116.1 | 8.121 | 3.23 | 22,762.7 |
| 1000000 | 3 | postgresql | 122.1 | 116.0 | 1.804 | — | 29,450.1 |

## Environment and attempt provenance

```json
{
  "run": "/Users/keshavkandoi/HybridDB/hybriddb/results/standard-comparison",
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
      "hybriddb": "sha256:d2f68c79a354af50f1ea59582b1c77a67b17a77aedb28c37c803e6caa9c67665"
    },
    "dataset_sha256": {
      "1000000": "c607b7c2f902d21d61c71be031b85ceafb071087d60952dd1a60ecf7d5cd3ea8"
    },
    "harness_sha256": "2858d8f947b53ee02943261baec0059a50ec26bc0c18198a71e86117e024ea82",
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
