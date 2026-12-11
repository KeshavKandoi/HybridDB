# Shared published-tail cache

With `lsm.shared_tail_cache = on`, an LSM writer leaves its latest
frozen staging batch readable after it has written all of the batch
to WAL-managed relation buffers. Each of the existing 16 staging
shards keeps at most one batch in its 256 KiB arena. The locator and
relation OID identify the published batch.

Index tuple fetch checks that identity under a conditional shared
LWLock and copies a matching record into backend memory before
releasing the lock. Readers fall back to the persistent run on a
miss or lock contention. Native tuple visibility evaluation still
runs on the copied record. A writer invalidates the shard before
resetting its arena or retiring a tuple. VACUUM, truncation, file
creation and database drop also invalidate relevant entries.

The persistent tail remains authoritative for writes and recovery.
The cache holds no unflushed records, promises no coverage on a miss,
and has no asynchronous worker or write backpressure. Restart
discovers all rows through the persistent storage path.

With compact inserts enabled, COPY and other multi-insert callers
can append the sorted prefix that fits in the last mutable run block.
The remaining entries form ordinary sorted runs. The data page and
updated manifest fence share one Generic WAL record. Compacted
directory-covered runs are never selected for tail append.
