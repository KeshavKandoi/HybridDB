# Durable compaction reservations

Manual LSM compaction acquires an exclusive relation lock, chooses a
replacement locator, and writes a checksummed ownership reservation in
`$PGDATA/pg_lsm` before calling the Table AM to create the replacement.
The file name encodes tablespace OID, database OID, and replacement
relfilenumber. Its versioned payload includes the relation OID, source
and replacement locators, both generation numbers, and the full
creating and top-level transaction IDs.

The backend creates the record exclusively, syncs the file and its
directory, then proceeds with ordinary PostgreSQL storage creation and
WAL. A crash can leave a partial record, which still reserves the
locator. The regular permanent and unlogged relfilenumber allocator
checks for the reservation alongside the main fork. Temporary fork
names have a separate namespace. The physical copy and transactional
catalog publication protocols remain unchanged.

The durable reservation survives local checkpoints, crashes and WAL
recycling. After syncing it, the backend enrolls the replacement in
PostgreSQL's native abort-delete list before calling the Table AM. This
lets a WAL-logged abort name the replacement even if cancellation
arrives before file creation. The list is private backend memory until
transaction completion or preparation. An immediate shutdown before
either can leave only the durable reservation. Older orphan files
without a reservation remain unidentified.

## Reconciliation contract

The registry persists reservations and exact abort evidence. Native abort
WAL yields an `.aborted` copy of the checksummed reservation when the
replacement locator and full creating transaction ID match. All
reservations are retained, including those from successful compactions
and ordinary rollbacks. There is no startup unlink, record retirement,
or automatic cleanup. Administrators can inspect the reservation names
with `SELECT * FROM pg_ls_dir('pg_lsm')` as a superuser.

The next dependency is durable per-locator evidence of successful
publication, followed by a recovery-time reconciler. It must
validate the reservation checksum, distinguish subtransaction rollback
from top-level commit, interlock with database and tablespace lifecycle,
and retain a reservation until unlink is durable and replay can no
longer recreate the file. Reservation replay is covered below. Binary-upgrade assignment and
asynchronous publication are outside this path.

## Reservation WAL

After syncing the local sidecar, the backend logs a
`SMGR/REWRITE_RESERVE` record before it creates storage. The payload is
the versioned ownership record, including its CRC. A checkpoint may
pass the WAL record because the sidecar is already durable locally.
During restore, records at or after the backup redo boundary reconstruct
sidecars that the file copy missed. Redo accepts an absent file, an exact
match, or a matching partial prefix. It stops on conflicting ownership
and never unlinks relation storage. This is a new WAL record type that
requires the updated binary for replay.

The reserve record establishes ownership. Abort evidence comes from
native transaction completion WAL. Physical reclamation requires a
separate, validated retirement protocol. Interrupted replay and PITR
across ownership retirement remain to be validated when a reconciler
exists.
