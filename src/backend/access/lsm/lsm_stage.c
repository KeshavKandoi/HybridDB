/*-------------------------------------------------------------------------
 *
 * lsm_stage.c
 *    Bounded shared MemTable generation ownership.
 *
 * A shard's writer lock serializes writes to its relations. A separate
 * publication lock pins the published generation while a reader copies
 * records. Writer and reader arenas cannot overlap.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/heapam.h"
#include "access/lsm_block.h"
#include "access/nbtree.h"
#include "access/lsm_directory.h"
#include "access/table.h"
#include "access/relation.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_database.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lmgr.h"
#include "storage/procsignal.h"
#include "storage/procnumber.h"
#include "tcop/tcopprot.h"
#include "access/lsm_run.h"
#include "access/lsm_stage.h"
#include "common/hashfn.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "storage/dsm_registry.h"
#include "storage/condition_variable.h"
#include "storage/lwlock.h"
#include "storage/spin.h"
#include "utils/guc.h"
#include "utils/injection_point.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "portability/instr_time.h"
#include "utils/wait_event.h"

#define LSM_STAGE_SHARDS 16
#define LSM_STAGE_KB 256
#define LSM_WRITER_LANES 16
#define LSM_WRITER_BATCH_BYTES (LSM_RUN_BLOCK_BYTES / 2 - 1)
#define LSM_WRITER_RECORD_OVERHEAD (sizeof(uint64) + sizeof(uint32))

bool		lsm_compact_inserts = false;
bool		lsm_pending_runs = false;
bool		lsm_async_runs = false;
bool		lsm_stage_batching = true;
int			lsm_writer_lanes = LSM_WRITER_OFF;
bool		lsm_adaptive_writes = false;
int			lsm_stage_flush_delay = 100;
bool		lsm_pending_worker = false;
bool		lsm_background_compaction = false;
bool		lsm_shared_tail_cache = false;

typedef enum LsmStageState
{
	LSM_STAGE_EMPTY,
	LSM_STAGE_ACTIVE,
	LSM_STAGE_FROZEN,
	LSM_STAGE_PUBLISHED
} LsmStageState;

typedef struct LsmStageGeneration
{
	RelFileLocator locator;
	Oid			relid;
	LsmStageState state;
	uint32		bytes;
	char		arena[LSM_STAGE_KB * 1024] pg_attribute_aligned(MAXIMUM_ALIGNOF);
} LsmStageGeneration;

typedef struct LsmCompactionMutation
{
	RelFileLocator locator;
	uint64		key;
} LsmCompactionMutation;

typedef struct LsmWritePolicy
{
	RelFileLocator locator;
	uint64		last_write;
	uint64		maintenance_us;
	uint64		maintenance_at;
	int			score;
	bool		asynchronous;
} LsmWritePolicy;

typedef struct LsmWriterPolicy
{
	RelFileLocator locator;
	int			score;
	bool		coordinated;
} LsmWriterPolicy;

static LsmWriterPolicy writer_policy;

typedef struct LsmIndexPolicy
{
	RelFileLocator locator;
	uint32		target;
	uint32		ceiling;
	uint64		entry_us;
} LsmIndexPolicy;

typedef enum LsmWriterState
{
	LSM_WRITER_FREE,
	LSM_WRITER_PREPARING,
	LSM_WRITER_READY,
	LSM_WRITER_PUBLISHING,
	LSM_WRITER_DONE,
	LSM_WRITER_FAILED
} LsmWriterState;

typedef struct LsmWriterLane
{
	LsmWriterState state;
	bool		abandoned;
	bool		waiting;
	RelFileLocator locator;
	TransactionId xid;
	uint32		len;
	uint64		key;
	XLogRecPtr	lsn;
} LsmWriterLane;

struct LsmStage
{
	LWLockPadded mutex;
	LWLockPadded publication;
	slock_t		writers_lock;
	ConditionVariable writers_cv;
	int			publisher;
	LsmWriterLane writers[LSM_WRITER_LANES];
	char		writer_bytes[LSM_WRITER_LANES][LSM_WRITER_BATCH_BYTES];
	int			published;
	LsmWritePolicy policy;
	LsmIndexPolicy index_policy;
	uint64		mutation_epoch;
	LsmCompactionMutation mutations[LSM_COMPACTION_MAX_MUTATIONS];
	LsmStageGeneration generations[2];
};

static void
lsm_stage_init(void *ptr)
{
	LsmStage   *pool = ptr;
	int			tranche = LWLockNewTrancheId();

	for (int i = 0; i < LSM_STAGE_SHARDS; i++)
	{
		LWLockInitialize(&pool[i].mutex.lock, tranche);
		LWLockInitialize(&pool[i].publication.lock, tranche);
		SpinLockInit(&pool[i].writers_lock);
		ConditionVariableInit(&pool[i].writers_cv);
		pool[i].publisher = -1;
	}
}

static LsmStage *
lsm_stage_pool(void)
{
	bool		found;

	return GetNamedDSMSegment("HybridDB staging generations",
							  sizeof(LsmStage) * LSM_STAGE_SHARDS,
							  lsm_stage_init, &found);
}

static LsmStage *
lsm_stage_for_locator(RelFileLocator locator, uint32 *seed)
{
	uint32		hash = hash_combine(hash_uint32(locator.dbOid),
									hash_uint32(locator.spcOid));
	LsmStage   *pool;
	LsmStage   *stage;

	hash = hash_combine(hash, hash_uint32(locator.relNumber));
	pool = lsm_stage_pool();
	stage = &pool[hash % LSM_STAGE_SHARDS];
	LWLockRegisterTranche(stage->mutex.lock.tranche, "HybridDB MemTable");
	*seed = hash;
	return stage;
}

static LsmStageGeneration *
lsm_stage_active(LsmStage *stage)
{
	return &stage->generations[1 - stage->published];
}

#define LSM_PENDING_QUEUE_CAPACITY 128
#define LSM_PENDING_WORKER_BATCH 64

typedef struct LsmPendingJob
{
	RelFileLocator locator;
	Oid			relid;
	BlockNumber manifest;
	bool		materialize;
	bool		measure_maintenance;
	uint64		ready_at;
	uint64		request_serial;
} LsmPendingJob;

typedef struct LsmPendingQueue
{
	LWLockPadded mutex;
	Oid			worker_db;
	Oid			last_db;
	Oid			discovered_db;
	bool		discovery_finished;
	BackgroundWorkerHandle worker;
	int			count;
	LsmPendingJob jobs[LSM_PENDING_QUEUE_CAPACITY];
} LsmPendingQueue;

static void
lsm_pending_init(void *ptr)
{
	LsmPendingQueue *queue = ptr;

	LWLockInitialize(&queue->mutex.lock, LWLockNewTrancheId());
}

static LsmPendingQueue *
lsm_pending_queue(void)
{
	bool		found;
	LsmPendingQueue *queue;

	queue = GetNamedDSMSegment("HybridDB run dispatch deadlines", sizeof(*queue),
							   lsm_pending_init, &found);
	LWLockRegisterTranche(queue->mutex.lock.tranche, "HybridDB pending batches");
	return queue;
}

static uint64
lsm_stage_time_us(void)
{
	instr_time	now;

	INSTR_TIME_SET_CURRENT(now);
	return INSTR_TIME_GET_MICROSEC(now);
}

static bool
lsm_pending_has_capacity(void)
{
	LsmPendingQueue *queue = lsm_pending_queue();
	bool		available;

	LWLockAcquire(&queue->mutex.lock, LW_SHARED);
	available = queue->count < LSM_PENDING_QUEUE_CAPACITY;
	LWLockRelease(&queue->mutex.lock);
	return available;
}

/* Queue entries are hints. Durable manifests remain readable if a hint is lost. */
static bool
lsm_pending_enqueue(Relation rel, BlockNumber manifest, bool materialize, int delay_ms)
{
	LsmPendingQueue *queue = lsm_pending_queue();
	bool		queued = false;

	LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
	for (int i = 0; i < queue->count; i++)
	{
		if (queue->jobs[i].manifest == manifest &&
			queue->jobs[i].relid == RelationGetRelid(rel) &&
			RelFileLocatorEquals(queue->jobs[i].locator, rel->rd_locator))
		{
			if (!BlockNumberIsValid(manifest) && materialize)
			{
				queue->jobs[i].request_serial++;
				queue->jobs[i].measure_maintenance |= lsm_adaptive_writes;
				if (queue->count >= LSM_PENDING_QUEUE_CAPACITY / 2)
					delay_ms = 0;
			}
			if (delay_ms == 0)
				queue->jobs[i].ready_at = 0;
			LWLockRelease(&queue->mutex.lock);
			return true;
		}
	}

	if (queue->count < LSM_PENDING_QUEUE_CAPACITY)
	{
		LsmPendingJob *job = &queue->jobs[queue->count++];

		job->locator = rel->rd_locator;
		job->relid = RelationGetRelid(rel);
		job->manifest = manifest;
		job->materialize = materialize;
		job->measure_maintenance = lsm_adaptive_writes && materialize;
		job->request_serial = 0;
		job->ready_at = delay_ms > 0 &&
			(!materialize || queue->count < LSM_PENDING_QUEUE_CAPACITY / 2) ?
			lsm_stage_time_us() + (uint64) delay_ms * 1000 : 0;
		queued = true;
	}
	LWLockRelease(&queue->mutex.lock);
	return queued;
}

/* Caller holds the queue lock. Cycle through database OIDs. */
static void
lsm_pending_dispatch(LsmPendingQueue *queue)
{
	BackgroundWorker worker = {0};
	BackgroundWorkerHandle *handle;
	Oid			dbid = InvalidOid;
	Oid			first_db = InvalidOid;
	pid_t		pid;

	if (OidIsValid(queue->worker_db) &&
		GetBackgroundWorkerPid(&queue->worker, &pid) != BGWH_STOPPED)
		return;

	queue->worker_db = InvalidOid;
	for (int i = 0; i < queue->count; i++)
	{
		Oid			candidate = queue->jobs[i].locator.dbOid;

		if (!OidIsValid(first_db) || candidate < first_db)
			first_db = candidate;
		if (candidate > queue->last_db &&
			(!OidIsValid(dbid) || candidate < dbid))
			dbid = candidate;
	}
	if (!OidIsValid(dbid))
		dbid = first_db;
	if (!OidIsValid(dbid))
		return;

	worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
	worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
	worker.bgw_restart_time = BGW_NEVER_RESTART;
	worker.bgw_main_arg = ObjectIdGetDatum(dbid);
	strlcpy(worker.bgw_library_name, "postgres", BGW_MAXLEN);
	strlcpy(worker.bgw_function_name, "LsmPendingWorkerMain", BGW_MAXLEN);
	strlcpy(worker.bgw_name, "HybridDB pending batch worker", BGW_MAXLEN);
	strlcpy(worker.bgw_type, worker.bgw_name, BGW_MAXLEN);
	if (RegisterDynamicBackgroundWorker(&worker, &handle))
	{
		queue->worker = *handle;
		queue->worker_db = dbid;
		queue->last_db = dbid;
		pfree(handle);
	}
}

void
LsmStageLaunchPendingWorker(void)
{
	LsmPendingQueue *queue = lsm_pending_queue();

	LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
	lsm_pending_dispatch(queue);
	LWLockRelease(&queue->mutex.lock);
}

void
LsmStageScheduleCompaction(Relation rel, bool urgent)
{
	int			delay_ms = 0;

	if (lsm_adaptive_writes && !urgent)
	{
		uint32		seed;
		LsmStage   *stage = lsm_stage_for_locator(rel->rd_locator, &seed);
		uint64		now = lsm_stage_time_us();
		uint64		window = (uint64) lsm_stage_flush_delay * 1000;

		LWLockAcquire(&stage->mutex.lock, LW_SHARED);
		if (RelFileLocatorEquals(stage->policy.locator, rel->rd_locator) &&
			stage->policy.asynchronous && now - stage->policy.last_write < window)
			delay_ms = lsm_stage_flush_delay;
		LWLockRelease(&stage->mutex.lock);
	}
	if (lsm_pending_enqueue(rel, InvalidBlockNumber, false, delay_ms))
		LsmStageLaunchPendingWorker();
}

bool
LsmStageScheduleIndexDrain(Relation index, uint32 count, uint32 capacity)
{
	int			delay_ms = lsm_stage_flush_delay;

	if (lsm_adaptive_writes)
	{
		uint32		seed;
		LsmStage   *stage = lsm_stage_for_locator(index->rd_locator, &seed);
		LsmIndexPolicy *policy = &stage->index_policy;

		LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
		if (!RelFileLocatorEquals(policy->locator, index->rd_locator))
		{
			policy->locator = index->rd_locator;
			policy->target = capacity / 2;
			policy->ceiling = capacity * 3 / 4;
			policy->entry_us = 0;
		}
		if (count >= policy->target)
			delay_ms = 0;
		LWLockRelease(&stage->mutex.lock);
	}

	if (!lsm_pending_enqueue(index, InvalidBlockNumber, true, delay_ms))
		return false;
	LsmStageLaunchPendingWorker();
	return true;
}

static void
lsm_pending_drain_index(Relation index, bool measure)
{
	uint64		started = measure ? lsm_stage_time_us() : 0;
	uint32		count = LsmBtreeDrainPending(index);

	if (measure && count > 0)
	{
		uint64		elapsed = lsm_stage_time_us() - started;
		uint64		per_entry = Max(elapsed / count, 1);
		uint32		seed;
		LsmStage   *stage = lsm_stage_for_locator(index->rd_locator, &seed);
		LsmIndexPolicy *policy = &stage->index_policy;

		LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
		if (RelFileLocatorEquals(policy->locator, index->rd_locator))
		{
			policy->entry_us = policy->entry_us ?
				(7 * policy->entry_us + per_entry) / 8 : per_entry;
			if (policy->entry_us * policy->target > 4000)
				policy->target = Max(16, policy->target * 3 / 4);
			else if (count >= policy->target &&
					 policy->entry_us * policy->target < 2000)
				policy->target = Min(policy->ceiling, policy->target + 16);
		}
		LWLockRelease(&stage->mutex.lock);
	}
}

/* Read only manifest pages in the ordinary append suffix. */
static void
lsm_pending_discover_relation(Relation rel)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	const LsmDirectory *directory;
	LsmRun		tail;
	BlockNumber next;

	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	LsmRunLastKey(rel, &tail);
	LWLockRelease(&stage->mutex.lock);

	directory = LsmDirectoryGet(rel);
	next = directory ? directory->suffix_start : 0;
	while (tail.nblocks > 0 && next < tail.manifest)
	{
		LsmRun		run;
		bool		pending;

		CHECK_FOR_INTERRUPTS();
		if (!LsmRunNextLive(rel, tail.manifest, &next, &run, &pending))
			break;
		if (LsmRunIsInline(&run))
		{
			LsmRunFreezeStaged(rel, run.manifest);
			LsmRunTryMaterialize(rel, run.manifest);
		}
		else if (pending)
			LsmRunTrySealPending(rel, run.manifest);
	}
	if (LsmRunIsInline(&tail))
	{
		LsmRunFreezeStaged(rel, tail.manifest);
		LsmRunTryMaterialize(rel, tail.manifest);
	}
}

void
LsmPendingDiscoveryMain(Datum arg)
{
	Oid			dbid = DatumGetObjectId(arg);
	LsmPendingQueue *queue;
	Relation	catalog;
	TableScanDesc scan;
	HeapTuple	tuple;
	List	   *relids = NIL;
	MemoryContext result_context = CurrentMemoryContext;

	pqsignal(SIGTERM, die);
	BackgroundWorkerUnblockSignals();
	BackgroundWorkerInitializeConnectionByOid(dbid, InvalidOid, 0);
	queue = lsm_pending_queue();

	StartTransactionCommand();
	catalog = table_open(RelationRelationId, AccessShareLock);
	scan = table_beginscan_catalog(catalog, 0, NULL);
	while (HeapTupleIsValid(tuple = heap_getnext(scan, ForwardScanDirection)))
	{
		Form_pg_class form = (Form_pg_class) GETSTRUCT(tuple);

		if (form->relpersistence == RELPERSISTENCE_PERMANENT &&
			((form->relam == LSM_TABLE_AM_OID && form->relkind == RELKIND_RELATION) ||
			 (form->relam == BTREE_AM_OID && form->relkind == RELKIND_INDEX)))
		{
			MemoryContext old = MemoryContextSwitchTo(result_context);

			relids = lappend_oid(relids, form->oid);
			MemoryContextSwitchTo(old);
		}
	}
	table_endscan(scan);
	table_close(catalog, AccessShareLock);
	CommitTransactionCommand();

	foreach_oid(relid, relids)
	{
		Relation	rel;

		CHECK_FOR_INTERRUPTS();
		StartTransactionCommand();
		rel = try_relation_open(relid, ShareUpdateExclusiveLock);
		if (rel != NULL)
		{
			if (rel->rd_rel->relam == LSM_TABLE_AM_OID &&
				rel->rd_rel->relkind == RELKIND_RELATION &&
				RelationIsPermanent(rel))
				lsm_pending_discover_relation(rel);
			else if (rel->rd_rel->relam == BTREE_AM_OID &&
					 rel->rd_rel->relkind == RELKIND_INDEX &&
					 RelationIsPermanent(rel) &&
					 ConditionalLockRelationOid(rel->rd_index->indrelid, AccessShareLock))
				LsmBtreeDrainPending(rel);
			relation_close(rel, NoLock);
		}
		CommitTransactionCommand();
	}

	LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
	queue->discovered_db = dbid;
	LWLockRelease(&queue->mutex.lock);
	elog(DEBUG1, "finished HybridDB pending run discovery for database %u", dbid);
	proc_exit(0);
}

static List *
lsm_pending_discovery_databases(void)
{
	List	   *databases = NIL;
	MemoryContext result_context = CurrentMemoryContext;
	Relation	catalog;
	TableScanDesc scan;
	HeapTuple	tuple;

	StartTransactionCommand();
	catalog = table_open(DatabaseRelationId, AccessShareLock);
	scan = table_beginscan_catalog(catalog, 0, NULL);
	while (HeapTupleIsValid(tuple = heap_getnext(scan, ForwardScanDirection)))
	{
		Form_pg_database form = (Form_pg_database) GETSTRUCT(tuple);

		if (form->datallowconn && !database_is_invalid_form(form))
		{
			MemoryContext old = MemoryContextSwitchTo(result_context);

			databases = lappend_oid(databases, form->oid);
			MemoryContextSwitchTo(old);
		}
	}
	table_endscan(scan);
	table_close(catalog, AccessShareLock);
	CommitTransactionCommand();
	return databases;
}

void
LsmPendingLauncherRegister(void)
{
	BackgroundWorker worker = {0};

	if (!lsm_pending_worker || IsBinaryUpgrade)
		return;

	worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
	worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
	worker.bgw_restart_time = 5;
	strlcpy(worker.bgw_library_name, "postgres", BGW_MAXLEN);
	strlcpy(worker.bgw_function_name, "LsmPendingLauncherMain", BGW_MAXLEN);
	strlcpy(worker.bgw_name, "HybridDB pending batch launcher", BGW_MAXLEN);
	strlcpy(worker.bgw_type, worker.bgw_name, BGW_MAXLEN);
	RegisterBackgroundWorker(&worker);
}

void
LsmPendingLauncherMain(Datum arg)
{
	uint32		wait_event;
	LsmPendingQueue *queue;
	List	   *databases;
	BackgroundWorkerHandle *handle = NULL;
	Oid			current = InvalidOid;
	bool		discovery_finished;

	pqsignal(SIGTERM, die);
	BackgroundWorkerUnblockSignals();
	BackgroundWorkerInitializeConnection(NULL, NULL, 0);
	queue = lsm_pending_queue();
	LWLockAcquire(&queue->mutex.lock, LW_SHARED);
	discovery_finished = queue->discovery_finished;
	LWLockRelease(&queue->mutex.lock);
	databases = discovery_finished ? NIL : lsm_pending_discovery_databases();
	wait_event = WaitEventExtensionNew("HybridDBPendingDispatch");

	for (;;)
	{
		pid_t		pid;

		CHECK_FOR_INTERRUPTS();
		LsmStageLaunchPendingWorker();
		if (handle && GetBackgroundWorkerPid(handle, &pid) == BGWH_STOPPED)
		{
			Oid			done;

			LWLockAcquire(&queue->mutex.lock, LW_SHARED);
			done = queue->discovered_db;
			LWLockRelease(&queue->mutex.lock);
			databases = list_delete_first(databases);
			if (done != current)
			{
				List	   *available = lsm_pending_discovery_databases();

				if (list_member_oid(available, current))
					databases = lappend_oid(databases, current);
				list_free(available);
			}
			pfree(handle);
			handle = NULL;
		}
		if (!handle && databases != NIL)
		{
			BackgroundWorker worker = {0};

			current = linitial_oid(databases);
			worker.bgw_flags = BGWORKER_SHMEM_ACCESS |
				BGWORKER_BACKEND_DATABASE_CONNECTION;
			worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
			worker.bgw_restart_time = BGW_NEVER_RESTART;
			worker.bgw_main_arg = ObjectIdGetDatum(current);
			strlcpy(worker.bgw_library_name, "postgres", BGW_MAXLEN);
			strlcpy(worker.bgw_function_name, "LsmPendingDiscoveryMain", BGW_MAXLEN);
			strlcpy(worker.bgw_name, "HybridDB pending run discovery", BGW_MAXLEN);
			strlcpy(worker.bgw_type, worker.bgw_name, BGW_MAXLEN);
			LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
			queue->discovered_db = InvalidOid;
			LWLockRelease(&queue->mutex.lock);
			RegisterDynamicBackgroundWorker(&worker, &handle);
		}
		if (!discovery_finished && databases == NIL)
		{
			LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
			queue->discovery_finished = true;
			LWLockRelease(&queue->mutex.lock);
			discovery_finished = true;
		}
		WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
				  1000L, wait_event);
		ResetLatch(MyLatch);
	}
}

void
LsmPendingWorkerMain(Datum arg)
{
	Oid			dbid = DatumGetObjectId(arg);
	LsmPendingQueue *queue;
	int			budget;
	uint32		wait_event;
	bool		progress = false;

	pqsignal(SIGTERM, die);
	BackgroundWorkerUnblockSignals();
	queue = lsm_pending_queue();
	BackgroundWorkerInitializeConnectionByOid(dbid, InvalidOid, 0);
	wait_event = WaitEventExtensionNew("HybridDBStageDeadline");

	LWLockAcquire(&queue->mutex.lock, LW_SHARED);
	budget = 0;
	for (int i = 0; i < queue->count; i++)
		if (queue->jobs[i].locator.dbOid == dbid)
			budget++;
	budget = Min(budget, LSM_PENDING_WORKER_BATCH);
	LWLockRelease(&queue->mutex.lock);

	for (int work = 0; work < budget;)
	{
		LsmPendingJob job;
		Relation	rel;
		uint64		now = lsm_stage_time_us();
		int			index = -1;
		bool		publish = true;
		bool		retry = false;

		CHECK_FOR_INTERRUPTS();
		LWLockAcquire(&queue->mutex.lock, LW_SHARED);
		for (int i = 0; i < queue->count; i++)
		{
			if (queue->jobs[i].locator.dbOid != dbid)
				continue;
			if (index < 0 || queue->jobs[i].ready_at < queue->jobs[index].ready_at)
				index = i;
			if (queue->jobs[index].ready_at <= now)
				break;
		}
		if (index >= 0)
		{
			job = queue->jobs[index];
			if (job.materialize && queue->count >= LSM_PENDING_QUEUE_CAPACITY / 2)
				job.ready_at = 0;
		}
		LWLockRelease(&queue->mutex.lock);
		if (index < 0)
			break;
		if (job.ready_at > now)
		{
			long		timeout = (long) ((job.ready_at - now + 999) / 1000);

			WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
					  Max(1L, Min(!BlockNumberIsValid(job.manifest) &&
									 job.materialize ? 10L : 1000L, timeout)), wait_event);
			ResetLatch(MyLatch);
			continue;
		}
		work++;

		StartTransactionCommand();
		if (!ConditionalLockRelationOid(job.relid, ShareUpdateExclusiveLock))
		{
			AbortCurrentTransaction();
			/* Keep the hint, but let later relations make progress. */
			LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
			job = queue->jobs[index];
			memmove(&queue->jobs[index], &queue->jobs[index + 1],
					(queue->count - index - 1) * sizeof(job));
			queue->jobs[queue->count - 1] = job;
			LWLockRelease(&queue->mutex.lock);
			continue;
		}
		rel = try_relation_open(job.relid, NoLock);
		if (rel != NULL)
		{
			if (rel->rd_rel->relkind == RELKIND_INDEX &&
				rel->rd_rel->relam == BTREE_AM_OID &&
				!BlockNumberIsValid(job.manifest) &&
				RelFileLocatorEquals(job.locator, rel->rd_locator))
			{
				if (ConditionalLockRelationOid(rel->rd_index->indrelid, AccessShareLock))
					lsm_pending_drain_index(rel, job.measure_maintenance);
				else
					retry = true;
			}
			else if (rel->rd_rel->relam == LSM_TABLE_AM_OID &&
				RelFileLocatorEquals(job.locator, rel->rd_locator))
			{
				if (!BlockNumberIsValid(job.manifest))
				{
					if (wal_level == WAL_LEVEL_REPLICA && !IsBinaryUpgrade &&
						rel->rd_rel->relkind == RELKIND_RELATION &&
						RelationIsPermanent(rel) &&
						RelationGetNumberOfBlocks(rel) <= LSM_BACKGROUND_COMPACT_MAX_BLOCKS)
					{
						PushActiveSnapshot(GetTransactionSnapshot());
						publish = LsmCompactRelationOnline(rel);
						PopActiveSnapshot();
					}
				}
				else if (job.materialize)
				{
					uint64		started = job.measure_maintenance ? lsm_stage_time_us() : 0;

					LsmRunFreezeStaged(rel, job.manifest);
					if (LsmRunTryMaterialize(rel, job.manifest) && job.measure_maintenance)
					{
						uint32		seed;
						LsmStage   *stage = lsm_stage_for_locator(job.locator, &seed);
						uint64		elapsed = lsm_stage_time_us() - started;

						if (job.ready_at > 0 && started > job.ready_at)
							elapsed += started - job.ready_at;
						LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
						if (RelFileLocatorEquals(stage->policy.locator, job.locator))
						{
							stage->policy.maintenance_us = stage->policy.maintenance_at ?
								(7 * stage->policy.maintenance_us + elapsed) / 8 : elapsed;
							stage->policy.maintenance_at = started;
						}
						LWLockRelease(&stage->mutex.lock);
					}
				}
				else
				{
					uint32		seed;
					LsmStage   *stage = lsm_stage_for_locator(job.locator, &seed);

					LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
					LsmRunTrySealPending(rel, job.manifest);
					LWLockRelease(&stage->mutex.lock);
				}
			}
			relation_close(rel, NoLock);
		}
		if (publish)
			CommitTransactionCommand();
		else
			AbortCurrentTransaction();
		progress |= !retry;

		LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
		/* Only the registered worker removes entries. Writers append. */
		if (retry)
		{
			job = queue->jobs[index];
			memmove(&queue->jobs[index], &queue->jobs[index + 1],
					(queue->count - index - 1) * sizeof(job));
			queue->jobs[queue->count - 1] = job;
		}
		else if (queue->jobs[index].request_serial == job.request_serial)
		{
			memmove(&queue->jobs[index], &queue->jobs[index + 1],
					(queue->count - index - 1) * sizeof(job));
			queue->count--;
		}
		LWLockRelease(&queue->mutex.lock);
	}
	LWLockAcquire(&queue->mutex.lock, LW_EXCLUSIVE);
	queue->worker_db = InvalidOid;
	if (progress)
		lsm_pending_dispatch(queue);
	LWLockRelease(&queue->mutex.lock);
	proc_exit(0);
}

void
LsmStageReadCompactionState(Relation rel, LsmCompactionState *state)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	LsmRun		tail;

	LWLockAcquire(&stage->mutex.lock, LW_SHARED);
	state->highwater = LsmRunLastKey(rel, &tail);
	state->blocks = RelationGetNumberOfBlocks(rel);
	state->tail_start = tail.nblocks ? tail.manifest : state->blocks;
	state->mutation_epoch = stage->mutation_epoch;
	LWLockRelease(&stage->mutex.lock);
}

void
LsmStageRecordMutation(LsmStage *stage, RelFileLocator locator, uint64 key)
{
	LsmCompactionMutation *mutation;

	mutation = &stage->mutations[stage->mutation_epoch % LSM_COMPACTION_MAX_MUTATIONS];
	mutation->locator = locator;
	mutation->key = key;
	stage->mutation_epoch++;
}

int
LsmStageCompactionMutations(Relation rel, uint64 since, uint64 *keys)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	int			count = 0;

	LWLockAcquire(&stage->mutex.lock, LW_SHARED);
	if (stage->mutation_epoch - since > LSM_COMPACTION_MAX_MUTATIONS)
		count = -1;
	else
	{
		for (uint64 epoch = since; epoch != stage->mutation_epoch; epoch++)
		{
			const LsmCompactionMutation *mutation =
				&stage->mutations[epoch % LSM_COMPACTION_MAX_MUTATIONS];
			bool		seen = false;

			if (!RelFileLocatorEquals(rel->rd_locator, mutation->locator))
				continue;
			for (int i = 0; i < count; i++)
				if (keys[i] == mutation->key)
				{
					seen = true;
					break;
				}
			if (!seen)
				keys[count++] = mutation->key;
		}
	}
	LWLockRelease(&stage->mutex.lock);
	return count;
}

static void
lsm_stage_begin(LsmStage *stage, Relation rel, uint32 seed)
{
	LsmStageGeneration *active = lsm_stage_active(stage);

	active->locator = rel->rd_locator;
	active->relid = RelationGetRelid(rel);
	active->state = LSM_STAGE_ACTIVE;
	active->bytes = 0;
	LsmMemTableInit(active->arena, Min(work_mem, LSM_STAGE_KB) * 1024, seed);
}

LsmStage *
LsmStageAcquire(Relation rel, bool append_only, uint64 *wait_us)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(rel->rd_locator, &seed);

	if (wait_us)
	{
		uint64		started = lsm_stage_time_us();
		bool		immediate = LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);

		*wait_us = immediate ? 0 : lsm_stage_time_us() - started;
	}
	else
		LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	if (!append_only)
	{
		LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
		stage->generations[stage->published].state = LSM_STAGE_EMPTY;
		LWLockRelease(&stage->publication.lock);
	}
	lsm_stage_begin(stage, rel, seed);
	return stage;
}

void
LsmStageInvalidate(RelFileLocator locator)
{
	uint32		seed;
	LsmStage   *stage = lsm_stage_for_locator(locator, &seed);
	LsmStageGeneration *published;

	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
	published = &stage->generations[stage->published];
	if (RelFileLocatorEquals(published->locator, locator))
		published->state = LSM_STAGE_EMPTY;
	LWLockRelease(&stage->publication.lock);
	LWLockRelease(&stage->mutex.lock);
}

void
LsmStageInvalidateDatabase(Oid dbid)
{
	LsmStage   *pool = lsm_stage_pool();

	for (int i = 0; i < LSM_STAGE_SHARDS; i++)
	{
		LsmStage   *stage = &pool[i];
		LsmStageGeneration *published;

		LWLockRegisterTranche(stage->mutex.lock.tranche, "HybridDB MemTable");
		LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
		LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
		published = &stage->generations[stage->published];
		if (published->locator.dbOid == dbid)
			published->state = LSM_STAGE_EMPTY;
		LWLockRelease(&stage->publication.lock);
		LWLockRelease(&stage->mutex.lock);
	}
}

bool
LsmStageRead(Relation rel, uint64 key, void *buffer, uint32 capacity, uint32 *len)
{
	uint32		seed;
	LsmStage   *stage;
	LsmStageGeneration *published;
	const LsmMemTableEntry *entry = NULL;

	if (!lsm_shared_tail_cache)
		return false;
	stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	if (!LWLockConditionalAcquire(&stage->publication.lock, LW_SHARED))
		return false;
	published = &stage->generations[stage->published];
	if (published->state == LSM_STAGE_PUBLISHED &&
		published->relid == RelationGetRelid(rel) &&
		RelFileLocatorEquals(published->locator, rel->rd_locator))
		entry = LsmMemTableLookup((const LsmMemTable *) published->arena, key);
	if (entry)
	{
		uint64		found;
		const void *data = LsmMemTableEntryData(entry, &found, len);

		if (*len > capacity || found != key)
			elog(ERROR, "invalid LSM cached record");
		memcpy(buffer, data, *len);
	}
	LWLockRelease(&stage->publication.lock);
	return entry != NULL;
}

LsmMemTableInsertResult
LsmStageInsert(LsmStage *stage, uint64 key, const void *data, uint32 len)
{
	LsmStageGeneration *active = lsm_stage_active(stage);
	LsmMemTableInsertResult result;

	Assert(active->state == LSM_STAGE_ACTIVE);
	result = LsmMemTableInsert((LsmMemTable *) active->arena, key, data, len);
	if (result == LSM_MEMTABLE_INSERTED && lsm_adaptive_writes)
		active->bytes += len;
	return result;
}

static void
lsm_schedule_materialization(Relation rel, BlockNumber block, int delay_ms)
{
	if (lsm_pending_worker && !lsm_pending_enqueue(rel, block, true, delay_ms))
	{
		LsmRunFreezeStaged(rel, block);
		LsmRunTryMaterialize(rel, block);
	}
}

static bool
lsm_select_async(LsmStage *stage, Relation rel, uint32 bytes, int *delay_ms)
{
	LsmWritePolicy *policy = &stage->policy;
	uint64		now;
	uint64		window;
	bool		coalesces;
	bool		capacity;

	if (!lsm_async_runs || !lsm_adaptive_writes || !lsm_pending_worker ||
		!lsm_stage_batching)
		return lsm_async_runs;

	now = lsm_stage_time_us();
	window = (uint64) lsm_stage_flush_delay * 1000;
	if (!RelFileLocatorEquals(policy->locator, rel->rd_locator))
	{
		memset(policy, 0, sizeof(*policy));
		policy->locator = rel->rd_locator;
	}
	if (policy->maintenance_at && now - policy->maintenance_at > 4 * window)
	{
		policy->maintenance_us /= 2;
		policy->maintenance_at = now;
	}
	capacity = lsm_pending_has_capacity();
	coalesces = policy->last_write != 0 &&
		now - policy->last_write < window && bytes < LSM_RUN_BLOCK_BYTES / 2;
	policy->last_write = now;

	if (capacity && coalesces && policy->maintenance_us < window)
		policy->score = Min(policy->score + 1, 4);
	else
		policy->score = Max(policy->score - 2, -4);
	if (policy->score >= 3)
		policy->asynchronous = true;
	else if (policy->score <= -2)
		policy->asynchronous = false;

	if (policy->maintenance_us > window / 2)
		*delay_ms /= 2;
	return capacity && policy->asynchronous && bytes < LSM_RUN_BLOCK_BYTES / 2;
}

void
LsmStagePublish(LsmStage *stage, Relation rel, const LsmRun *tail)
{
	LsmStageGeneration *active = lsm_stage_active(stage);
	LsmMemTable *table = (LsmMemTable *) active->arena;
	const LsmMemTableEntry *entry;
	char		bytes[LSM_RUN_MAX_BLOCKS][LSM_RUN_BLOCK_BYTES];
	const char *blocks[LSM_RUN_MAX_BLOCKS];
	BlockNumber previous = tail->nblocks > 0 ? tail->manifest : InvalidBlockNumber;
	int			delay_ms = lsm_stage_flush_delay;
	bool		asynchronous;

	Assert(active->state == LSM_STAGE_ACTIVE);
	LsmMemTableFreeze(table);
	active->state = LSM_STAGE_FROZEN;
	INJECTION_POINT("lsm-stage-frozen");
	entry = LsmMemTableLowerBound(table, 0);
	asynchronous = lsm_select_async(stage, rel, active->bytes, &delay_ms);
	if (asynchronous && lsm_stage_batching && entry && LsmRunIsInline(tail))
	{
		BlockNumber block;
		bool		open;
		const LsmMemTableEntry *next;

		next = LsmRunAppendStaged(rel, table, entry, tail->manifest, &block, &open);
		if (next != entry)
		{
			lsm_schedule_materialization(rel, block, open ? delay_ms : 0);
			entry = next;
		}
	}
	if (entry && LsmRunIsInline(tail) && LsmRunFreezeStaged(rel, tail->manifest))
		lsm_schedule_materialization(rel, tail->manifest, 0);

	if (asynchronous)
	{
		while (entry && (!lsm_pending_worker || lsm_pending_has_capacity()))
		{
			BlockNumber block;
			bool		open;
			const LsmMemTableEntry *next;

			next = LsmRunAppendStaged(rel, table, entry, InvalidBlockNumber, &block, &open);
			if (next == entry)
				break;
			lsm_schedule_materialization(rel, block, open ? delay_ms : 0);
			entry = next;
		}
	}
	else if (entry && (lsm_pending_runs || lsm_compact_inserts))
		entry = LsmRunAppendTail(rel, tail, table, entry, lsm_pending_runs);
	while (entry)
	{
		uint32		nblocks = 0;

		while (entry && nblocks < LSM_RUN_MAX_BLOCKS)
		{
			LsmBlockBuilder builder;

			LsmBlockBegin(&builder, bytes[nblocks], LSM_RUN_BLOCK_BYTES);
			while (entry)
			{
				uint64		key;
				uint32		len;
				const void *data = LsmMemTableEntryData(entry, &key, &len);

				if (LsmBlockAppend(&builder, key, data, len) != LSM_BLOCK_APPENDED)
				{
					if (builder.count == 0)
						elog(ERROR, "LSM record cannot fit in an empty block");
					break;
				}
				entry = LsmMemTableNext(table, entry);
			}
			LsmBlockSeal(&builder);
			blocks[nblocks] = bytes[nblocks];
			nblocks++;
		}
		if (lsm_pending_runs && lsm_pending_worker)
		{
			BlockNumber manifest = LsmRunAppend(rel, blocks, nblocks, true);

			/* The new manifest closes the previous append window. */
			if (BlockNumberIsValid(previous) && !lsm_pending_enqueue(rel, previous, false, 0))
				LsmRunTrySealPending(rel, previous);
			previous = manifest;
		}
		else
			LsmRunAppend(rel, blocks, nblocks, lsm_pending_runs);
	}

	/* All rows are already in WAL-managed buffers when readers can see them. */
	if (lsm_shared_tail_cache)
	{
		LWLockAcquire(&stage->publication.lock, LW_EXCLUSIVE);
		stage->generations[stage->published].state = LSM_STAGE_EMPTY;
		active->state = LSM_STAGE_PUBLISHED;
		stage->published = 1 - stage->published;
		LWLockRelease(&stage->publication.lock);
	}
}

bool
LsmStageChooseWriterLane(Relation rel, uint32 rows, bool *sample)
{
	LsmWriterPolicy *policy = &writer_policy;

	if (!RelFileLocatorEquals(policy->locator, rel->rd_locator))
	{
		memset(policy, 0, sizeof(*policy));
		policy->locator = rel->rd_locator;
	}
	if (rows % 8 == 2)
	{
		*sample = true;
		return false;
	}
	return policy->coordinated;
}

void
LsmStageObserveWriter(LsmStage *stage, Relation rel, uint64 wait_us,
					  uint64 publish_us)
{
	LsmWriterPolicy *policy = &writer_policy;
	int			queued = 0;

	SpinLockAcquire(&stage->writers_lock);
	for (int i = 0; i < LSM_WRITER_LANES; i++)
		if (stage->writers[i].state == LSM_WRITER_READY &&
			RelFileLocatorEquals(stage->writers[i].locator, rel->rd_locator))
			queued++;
	SpinLockRelease(&stage->writers_lock);

	if (wait_us >= Max(publish_us / 2, 4) || (queued > 0 && publish_us >= 4))
		policy->score = Min(policy->score + 2, 4);
	else
		policy->score = Max(policy->score - 1, -2);
	if (policy->score >= 2 && !policy->coordinated)
	{
		policy->coordinated = true;
		INJECTION_POINT("lsm-writer-auto-selected");
	}
	else if (policy->score <= 0)
		policy->coordinated = false;
}

static bool
lsm_wait_for_writer(LsmStage *stage, int slot)
{
	LsmWriterLane *own = &stage->writers[slot];
	bool		lead = false;

	ConditionVariablePrepareToSleep(&stage->writers_cv);
	PG_TRY();
	{
		for (;;)
		{
			bool		notify = false;
			bool		ready;
			bool		finished;

			SpinLockAcquire(&stage->writers_lock);
			ready = own->state == LSM_WRITER_READY;
			finished = own->state == LSM_WRITER_DONE || own->state == LSM_WRITER_FAILED;
			if (ready)
			{
				own->waiting = true;
				if (stage->publisher < 0)
				{
					int newest = slot;

					for (int i = 0; i < LSM_WRITER_LANES; i++)
					{
						const LsmWriterLane *peer = &stage->writers[i];

						if (peer->state == LSM_WRITER_READY && peer->waiting &&
							RelFileLocatorEquals(peer->locator, own->locator) &&
							TransactionIdFollows(peer->xid, stage->writers[newest].xid))
							newest = i;
					}
					stage->publisher = newest;
					notify = newest != slot;
				}
				lead = stage->publisher == slot;
			}
			SpinLockRelease(&stage->writers_lock);

			if (notify)
				ConditionVariableBroadcast(&stage->writers_cv);
			if (lead || finished)
				break;
			ConditionVariableSleep(&stage->writers_cv, PG_WAIT_EXTENSION);
		}
	}
	PG_FINALLY();
	{
		ConditionVariableCancelSleep();
	}
	PG_END_TRY();
	return lead;
}

static bool
lsm_publish_uncontended(LsmStage *stage, Relation rel, uint32 seed,
						void *data, uint32 len, uint64 *key,
						void (*bind_key) (void *, uint64))
{
	bool		alone = true;
	LsmRun		tail;

	if (!LWLockConditionalAcquire(&stage->mutex.lock, LW_EXCLUSIVE))
		return false;

	SpinLockAcquire(&stage->writers_lock);
	if (stage->publisher >= 0)
		alone = false;
	else
		for (int i = 0; i < LSM_WRITER_LANES; i++)
			if (stage->writers[i].state == LSM_WRITER_READY)
			{
				alone = false;
				break;
			}
	SpinLockRelease(&stage->writers_lock);

	if (!alone)
	{
		LsmStageRelease(stage);
		return false;
	}

	*key = LsmRunLastKey(rel, &tail) + 1;
	lsm_stage_begin(stage, rel, seed);
	bind_key(data, *key);
	if (LsmStageInsert(stage, *key, data, len) != LSM_MEMTABLE_INSERTED)
		elog(ERROR, "could not stage an LSM writer record");
	LsmStagePublish(stage, rel, &tail);
	LsmStageRelease(stage);
	return true;
}

static void
lsm_publish_lanes(LsmStage *stage, Relation rel, uint32 seed, LsmWriterLane *own,
				   void (*bind_key) (void *, uint64))
{
	LsmWriterLane *batch[LSM_WRITER_LANES];
	int			count = 0;

	LWLockAcquire(&stage->mutex.lock, LW_EXCLUSIVE);
	SpinLockAcquire(&stage->writers_lock);
	Assert(stage->publisher == own - stage->writers);
	if (own->state == LSM_WRITER_READY)
	{
		uint32		bytes = own->len + LSM_WRITER_RECORD_OVERHEAD;

		own->state = LSM_WRITER_PUBLISHING;
		batch[count++] = own;
		for (int i = 0; i < LSM_WRITER_LANES; i++)
		{
			LsmWriterLane *peer = &stage->writers[i];

			if (peer->state != LSM_WRITER_READY ||
				!RelFileLocatorEquals(peer->locator, rel->rd_locator) ||
				TransactionIdFollows(peer->xid, own->xid) ||
				bytes + peer->len + LSM_WRITER_RECORD_OVERHEAD > LSM_WRITER_BATCH_BYTES)
				continue;
			peer->state = LSM_WRITER_PUBLISHING;
			batch[count++] = peer;
			bytes += peer->len + LSM_WRITER_RECORD_OVERHEAD;
		}
	}
	SpinLockRelease(&stage->writers_lock);

	Assert(count > 0);

	PG_TRY();
	{
		LsmRun		tail;
		uint64		key = LsmRunLastKey(rel, &tail);

		lsm_stage_begin(stage, rel, seed);
		if (count > 1)
			INJECTION_POINT("lsm-writer-group-before-publish");
		for (int i = 0; i < count; i++)
		{
			char *data = stage->writer_bytes[batch[i] - stage->writers];

			batch[i]->key = ++key;
			bind_key(data, key);
			if (LsmStageInsert(stage, key, data, batch[i]->len) !=
				LSM_MEMTABLE_INSERTED)
				elog(ERROR, "could not stage an LSM writer group");
		}
		LsmStagePublish(stage, rel, &tail);

		SpinLockAcquire(&stage->writers_lock);
		for (int i = 0; i < count; i++)
		{
			batch[i]->lsn = XactLastRecEnd;
			batch[i]->state = batch[i]->abandoned ? LSM_WRITER_FREE : LSM_WRITER_DONE;
		}
		stage->publisher = -1;
		SpinLockRelease(&stage->writers_lock);
	}
	PG_CATCH();
	{
		SpinLockAcquire(&stage->writers_lock);
		for (int i = 0; i < count; i++)
			if (batch[i]->state == LSM_WRITER_PUBLISHING)
				batch[i]->state = batch[i]->abandoned ? LSM_WRITER_FREE : LSM_WRITER_FAILED;
		stage->publisher = -1;
		SpinLockRelease(&stage->writers_lock);
		ConditionVariableBroadcast(&stage->writers_cv);
		PG_RE_THROW();
	}
	PG_END_TRY();
	LsmStageRelease(stage);
	ConditionVariableBroadcast(&stage->writers_cv);
}

bool
LsmStageInsertLane(Relation rel, void *data, uint32 len, uint64 *key,
				   void (*bind_key) (void *, uint64))
{
	uint32		seed;
	LsmStage   *stage;
	int			slot = -1;
	LsmWriterLane *lane;

	if (len > LSM_WRITER_BATCH_BYTES - LSM_WRITER_RECORD_OVERHEAD)
		return false;

	stage = lsm_stage_for_locator(rel->rd_locator, &seed);
	if (lsm_publish_uncontended(stage, rel, seed, data, len, key, bind_key))
		return true;
	SpinLockAcquire(&stage->writers_lock);
	for (int i = 0; i < LSM_WRITER_LANES; i++)
	{
		slot = (MyProcNumber + i) % LSM_WRITER_LANES;
		if (stage->writers[slot].state == LSM_WRITER_FREE)
		{
			stage->writers[slot].state = LSM_WRITER_PREPARING;
			break;
		}
		slot = -1;
	}
	SpinLockRelease(&stage->writers_lock);
	if (slot < 0)
		return false;

	lane = &stage->writers[slot];
	PG_TRY();
	{
		lane->locator = rel->rd_locator;
		lane->xid = GetCurrentTransactionId();
		lane->len = len;
		lane->abandoned = false;
		lane->waiting = false;
		memcpy(stage->writer_bytes[slot], data, len);

		SpinLockAcquire(&stage->writers_lock);
		lane->state = LSM_WRITER_READY;
		SpinLockRelease(&stage->writers_lock);

		INJECTION_POINT("lsm-writer-lane-ready");
		if (lsm_wait_for_writer(stage, slot))
		{
			INJECTION_POINT("lsm-writer-leader-elected");
			lsm_publish_lanes(stage, rel, seed, lane, bind_key);
		}
		if (lane->state != LSM_WRITER_DONE)
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("LSM writer group publication failed")));
		*key = lane->key;
		XactLastRecEnd = Max(XactLastRecEnd, lane->lsn);
	}
	PG_FINALLY();
	{
		bool		notify = false;

		SpinLockAcquire(&stage->writers_lock);
		if (lane->state == LSM_WRITER_PUBLISHING)
			lane->abandoned = true;
		else
			lane->state = LSM_WRITER_FREE;
		if (stage->publisher == slot)
		{
			stage->publisher = -1;
			notify = true;
		}
		SpinLockRelease(&stage->writers_lock);
		if (notify)
			ConditionVariableBroadcast(&stage->writers_cv);
	}
	PG_END_TRY();

	return true;
}

void
LsmStageRelease(LsmStage *stage)
{
	LWLockRelease(&stage->mutex.lock);
}
