# Compaction reservation recovery

The disposable assertion-enabled cluster used checksums, 1 MiB
WAL segments, and synchronous commit. The fixture compared the
live table with a heap reference and verified B-tree lookups
after each immediate shutdown.

| Compaction interrupted at | New reservation | Replacement main file observed |
| --- | --- | --- |
| Before ownership | Absent | Absent |
| After ownership | Present | Absent |
| After file creation | Present | 0 bytes |
| After reserving the root block | Present | 8,192 bytes |
| During replacement run creation | Present | 40,960 bytes |
| Before directory root write | Present | 10,584,064 bytes |
| After directory root write | Present | 10,584,064 bytes |

Every observed reservation had the same file digest after restart.
The reservation that preceded file creation also survived WAL recycling
without creating a relation file. No interrupted replacement became
authoritative. The existing committed rewrite, rollback, cancellation,
checkpoint, TRUNCATE, and DROP checks passed.

The WAL-enabled fixture also removed a reservation before restart and
verified byte-for-byte reconstruction. A separate streaming
`pg_basebackup` test committed a compaction during backup, omitted the
new sidecar from the restore directory, and verified recovery rebuilt
the same digest while preserving all 10,000 rows and primary-key
lookups. This validates reservation reconstruction and leaves outcome
reconciliation and unlink untested.

All seven HybridDB suites and assertion-enabled `check-world` passed,
including 229 core SQL and 131 isolation tests. Upstream recovery TAP
013 and 021 passed all 28 assertions. The ownership fixture passed
again after adding the explicit POSIX stat header.
Cleanup and interruption during unlink were skipped because the
registry has no reconciler. Buffered-write tests and performance
comparisons were skipped because shared generations and flush workers
remain gated on the storage lifecycle. See
[storage ownership](../docs/storage-ownership.md) and
[reproduction commands](../DEVELOPMENT.md).
