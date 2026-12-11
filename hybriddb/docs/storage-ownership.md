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

The reservation is independent of the pending-delete list and survives
local checkpoints, crashes and WAL recycling. The existing pending
delete list is private backend memory. It can remove storage on
ordinary abort, but an immediate shutdown can discard it before it
runs. Older orphan files without a reservation remain unidentified.

## Reconciliation contract

The registry currently persists the reservation only. It retains all
reservations indefinitely, including those from successful compactions
and ordinary rollbacks. There is no startup unlink, record retirement,
or automatic cleanup. Administrators can inspect the reservation names
with `SELECT * FROM pg_ls_dir('pg_lsm')` as a superuser.

The next dependency is a recovery-time reconciler that durably records
the publication outcome before transaction status can age out. It must
validate the reservation checksum, distinguish subtransaction rollback
from top-level commit, interlock with database and tablespace lifecycle,
and retain a reservation until unlink is durable and replay can no
longer recreate the file. Recovery from a physical base backup also
needs a WAL representation or equivalent backup-safe synchronization
for reservations created after the backup began. The local fsync
protocol does not establish that contract. Binary-upgrade assignment
and asynchronous publication are outside this validated path.
