/*-------------------------------------------------------------------------
 *
 * lsmam.c
 *    Insert-only LSM table access method.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/lsm_block.h"
#include "access/lsm_directory.h"
#include "access/relation.h"
#include "access/lsm_run.h"
#include "access/lsm_stage.h"
#include "access/multixact.h"
#include "access/skey.h"
#include "access/tableam.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xlogutils.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class_d.h"
#include "catalog/index.h"
#include "catalog/storage.h"
#include "commands/progress.h"
#include "commands/tablecmds.h"
#include "commands/vacuum.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "utils/acl.h"
#include "utils/backend_progress.h"
#include "utils/injection_point.h"
#include "utils/lsyscache.h"
#include "utils/fmgrprotos.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "storage/procarray.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#define LSM_TUPLE_VERSION 1
#define LSM_MAX_TUPLE_BYTES (LSM_RUN_BLOCK_BYTES - 32 - sizeof(LsmTupleRecord))
#define LSM_TID_OFFSETS MaxOffsetNumber

typedef struct LsmTupleRecord
{
	uint32		version;
	TransactionId xmin;
	CommandId	cid;
	uint32		length;
} LsmTupleRecord;

typedef struct LsmScan
{
	TableScanDescData base;
	BlockNumber limit;
	BlockNumber next;
	LsmRun		run;
	uint32		block;
	uint32		record;
	LsmBlockView view;
	char		bytes[LSM_RUN_BLOCK_BYTES];
} LsmScan;

static void
lsm_unsupported(const char *operation)
{
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("%s is not supported for LSM tables", operation)));
}

static void
lsm_check_isolation(void)
{
	if (RecoveryInProgress())
		lsm_unsupported("Hot standby access");
	if (IsolationIsSerializable())
		lsm_unsupported("Serializable isolation");
}

static void
lsm_set_tid(ItemPointer tid, uint64 key)
{
	uint64		ordinal = key - 1;

	if (key == 0 || ordinal / LSM_TID_OFFSETS > MaxBlockNumber)
		elog(ERROR, "LSM tuple identifier is out of range");
	ItemPointerSet(tid, ordinal / LSM_TID_OFFSETS, ordinal % LSM_TID_OFFSETS + 1);
}

static const TupleTableSlotOps *
lsm_slot_callbacks(Relation rel)
{
	return &TTSOpsHeapTuple;
}

static void
lsm_reset_scan(LsmScan *scan)
{
	scan->limit = RelationGetNumberOfBlocks(scan->base.rs_rd);
	scan->next = 0;
	scan->run.nblocks = 0;
	scan->block = 0;
	scan->record = 0;
	scan->view.count = 0;
}

static TableScanDesc
lsm_scan_begin(Relation rel, Snapshot snapshot, int nkeys,
			   ScanKey key, ParallelTableScanDesc pscan, uint32 flags)
{
	LsmScan    *scan;

	lsm_check_isolation();
	if (pscan || nkeys ||
		((flags & SO_TYPE_ANALYZE) == 0 &&
		 (!snapshot || (!IsMVCCSnapshot(snapshot) && snapshot != SnapshotSelf) ||
		  (flags & (SO_TYPE_SEQSCAN | SO_TYPE_TIDSCAN)) == 0)))
		lsm_unsupported("This scan type");

	scan = palloc0(sizeof(*scan));
	RelationIncrementReferenceCount(rel);
	scan->base.rs_rd = rel;
	scan->base.rs_snapshot = snapshot;
	scan->base.rs_flags = flags;
	lsm_reset_scan(scan);
	return &scan->base;
}

static void
lsm_scan_end(TableScanDesc scan)
{
	RelationDecrementReferenceCount(scan->rs_rd);
	if (scan->rs_flags & SO_TEMP_SNAPSHOT)
		UnregisterSnapshot(scan->rs_snapshot);
	pfree(scan);
}

static void
lsm_scan_rescan(TableScanDesc scan, ScanKey key, bool set_params,
				bool allow_strat, bool allow_sync, bool allow_pagemode)
{
	lsm_reset_scan((LsmScan *) scan);
}

static bool
lsm_visible(TransactionId xmin, CommandId cid, Snapshot snapshot)
{
	bool		dirty = snapshot->snapshot_type == SNAPSHOT_DIRTY;
	bool		nonvacuumable = snapshot->snapshot_type == SNAPSHOT_NON_VACUUMABLE;

	if (dirty)
	{
		snapshot->xmin = InvalidTransactionId;
		snapshot->xmax = InvalidTransactionId;
		snapshot->speculativeToken = 0;
	}
	else if (!IsMVCCSnapshot(snapshot) && !nonvacuumable &&
			 snapshot->snapshot_type != SNAPSHOT_SELF)
		lsm_unsupported("This snapshot type");

	if (TransactionIdEquals(xmin, FrozenTransactionId))
		return true;
	if (TransactionIdIsCurrentTransactionId(xmin))
		return !IsMVCCSnapshot(snapshot) || cid < snapshot->curcid;
	if (IsMVCCSnapshot(snapshot))
		return !XidInMVCCSnapshot(xmin, snapshot) && TransactionIdDidCommit(xmin);
	if (TransactionIdIsInProgress(xmin))
	{
		if (dirty)
			snapshot->xmin = xmin;
		return dirty || nonvacuumable;
	}
	return TransactionIdDidCommit(xmin);
}

static void
lsm_read_record(const void *data, uint32 len, LsmTupleRecord *record)
{
	if (len < sizeof(*record))
		elog(ERROR, "truncated LSM tuple record");
	memcpy(record, data, sizeof(*record));
	if (record->version != LSM_TUPLE_VERSION ||
		record->length < SizeofHeapTupleHeader ||
		record->length != len - sizeof(*record) ||
		(!TransactionIdIsNormal(record->xmin) &&
		 !TransactionIdEquals(record->xmin, FrozenTransactionId)))
		elog(ERROR, "invalid LSM tuple record");
}

static void
lsm_store_record(Relation rel, uint64 key, const void *data,
				 const LsmTupleRecord *record, TupleTableSlot *slot)
{
	HeapTuple	tuple = palloc(HEAPTUPLESIZE + record->length);

	tuple->t_data = (HeapTupleHeader) ((char *) tuple + HEAPTUPLESIZE);
	tuple->t_len = record->length;
	tuple->t_tableOid = RelationGetRelid(rel);
	lsm_set_tid(&tuple->t_self, key);
	memcpy(tuple->t_data, (const char *) data + sizeof(*record), record->length);
	if (TransactionIdEquals(record->xmin, FrozenTransactionId))
		HeapTupleHeaderSetXminFrozen(tuple->t_data);
	ExecStoreHeapTuple(tuple, slot, true);
}

static bool
lsm_scan_getnextslot(TableScanDesc descriptor, ScanDirection direction,
					 TupleTableSlot *slot)
{
	LsmScan    *scan = (LsmScan *) descriptor;
	Relation	rel = descriptor->rs_rd;

	if (!ScanDirectionIsForward(direction))
		lsm_unsupported("Backward scans");

	ExecClearTuple(slot);
	for (;;)
	{
		LsmTupleRecord record;
		const void *data;
		uint64		key;
		uint32		len;

		CHECK_FOR_INTERRUPTS();
		if (scan->record == scan->view.count)
		{
			if (scan->block == scan->run.nblocks)
			{
				if (!LsmRunNextLive(rel, scan->limit, &scan->next, &scan->run))
					return false;
				scan->block = 0;
			}
			LsmRunReadBlock(rel, &scan->run, scan->block++, scan->bytes);
			if (!LsmBlockOpen(&scan->view, scan->bytes, sizeof(scan->bytes)))
				elog(ERROR, "invalid LSM table data block");
			scan->record = 0;
			if (scan->view.count == 0)
				continue;
		}
		data = LsmBlockRecord(&scan->view, scan->record++, &key, &len);
		lsm_read_record(data, len, &record);
		if (!lsm_visible(record.xmin, record.cid, descriptor->rs_snapshot))
			continue;

		lsm_store_record(rel, key, data, &record, slot);
		return true;
	}
}

static void
lsm_multi_insert(Relation rel, TupleTableSlot **slots, int nslots,
				 CommandId cid, int options, struct BulkInsertStateData *bistate)
{
	TransactionId xid;
	int			i = 0;

	lsm_check_isolation();
	if ((options & TABLE_INSERT_FROZEN) != 0)
		lsm_unsupported("Frozen insertion");
	if (wal_level != WAL_LEVEL_REPLICA)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("LSM insertion requires wal_level = replica")));

	xid = GetCurrentTransactionId();
	while (i < nslots)
	{
		LsmStage   *stage = LsmStageAcquire(rel);
		LsmRun		tail;
		uint64		key = LsmRunLastKey(rel, &tail);

		for (int start = i; i < nslots; i++)
		{
			TupleTableSlot *slot = slots[i];
			LsmTupleRecord record;
			LsmMemTableInsertResult result;
			HeapTuple	source;
			HeapTuple	tuple;
			bool		free_source;
			char		bytes[LSM_RUN_BLOCK_BYTES];

			source = ExecFetchSlotHeapTuple(slot, false, &free_source);
			if (HeapTupleHasExternal(source))
				lsm_unsupported("External TOAST values");
			tuple = heap_copytuple(source);
			if (free_source)
				heap_freetuple(source);
			if (tuple->t_len > LSM_MAX_TUPLE_BYTES)
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("tuple is too large for LSM storage"),
						 errdetail("The maximum serialized tuple size is %zu bytes.",
								   (Size) LSM_MAX_TUPLE_BYTES)));

			lsm_set_tid(&tuple->t_self, key + 1);
			tuple->t_data->t_ctid = tuple->t_self;
			tuple->t_data->t_infomask &= ~HEAP_XACT_MASK;
			tuple->t_data->t_infomask |= HEAP_XMAX_INVALID;
			tuple->t_data->t_infomask2 &= ~HEAP2_XACT_MASK;
			HeapTupleHeaderSetXmin(tuple->t_data, xid);
			HeapTupleHeaderSetXmax(tuple->t_data, InvalidTransactionId);
			HeapTupleHeaderSetCmin(tuple->t_data, cid);
			record.version = LSM_TUPLE_VERSION;
			record.xmin = xid;
			record.cid = cid;
			record.length = tuple->t_len;
			memcpy(bytes, &record, sizeof(record));
			memcpy(bytes + sizeof(record), tuple->t_data, record.length);
			result = LsmStageInsert(stage, key + 1, bytes, sizeof(record) + record.length);
			if (result == LSM_MEMTABLE_INSERTED)
			{
				key++;
				slot->tts_tid = tuple->t_self;
				slot->tts_tableOid = RelationGetRelid(rel);
			}
			heap_freetuple(tuple);
			if (result == LSM_MEMTABLE_FULL && i > start)
				break;
			if (result != LSM_MEMTABLE_INSERTED)
				elog(ERROR, "could not stage an LSM tuple");
		}
		LsmStagePublish(stage, rel, &tail);
		/*
		 * Publication copied the run into permanent buffers and inserted
		 * their WAL images. The staging arena is no longer referenced.
		 * Buffer writes enforce WAL-before-data and transaction commit
		 * supplies the configured durability for both rows and indexes.
		 */
		LsmStageRelease(stage);
		CHECK_FOR_INTERRUPTS();
	}
	pgstat_count_heap_insert(rel, nslots);
}

static void
lsm_tuple_insert(Relation rel, TupleTableSlot *slot, CommandId cid,
				 int options, struct BulkInsertStateData *bistate)
{
	lsm_multi_insert(rel, &slot, 1, cid, options, bistate);
}

static void
lsm_relation_set_new_filelocator(Relation rel, const RelFileLocator *locator,
								 char persistence, TransactionId *freeze_xid,
								 MultiXactId *minmulti)
{
	SMgrRelation storage;

	if (persistence != RELPERSISTENCE_PERMANENT)
		lsm_unsupported("Temporary and unlogged relations");
	*freeze_xid = RecentXmin;
	*minmulti = GetOldestMultiXactId();
	storage = RelationCreateStorage(*locator, persistence, true);
	smgrclose(storage);
}

static void
lsm_relation_nontransactional_truncate(Relation rel)
{
	RelationTruncate(rel, 0);
	LsmDirectoryForget(rel);
}

static bool
lsm_relation_needs_toast_table(Relation rel)
{
	return false;
}

static void
lsm_relation_estimate_size(Relation rel, int32 *widths, BlockNumber *pages,
						   double *tuples, double *allvisfrac)
{
	table_block_relation_estimate_size(rel, widths, pages, tuples, allvisfrac,
									   sizeof(LsmTupleRecord) + SizeofHeapTupleHeader,
									   LSM_RUN_BLOCK_BYTES / 2);
}

/* Explicit errors for operations requiring additional storage contracts. */
static Size
lsm_parallelscan_estimate(Relation rel)
{
	lsm_unsupported("Parallel scans");
	pg_unreachable();
}

static Size
lsm_parallelscan_initialize(Relation rel,
			ParallelTableScanDesc pscan)
{
	lsm_unsupported("Parallel scans");
	pg_unreachable();
}

static void
lsm_parallelscan_reinitialize(Relation rel,
			ParallelTableScanDesc pscan)
{
	lsm_unsupported("Parallel scans");
	pg_unreachable();
}

/*
 * Each index fetch owns one manifest and one validated block image. The
 * scan's relation lock excludes vacuum rewrites and file replacement.
 * Tail appends leave existing keys and bytes unchanged. A key beyond the
 * cached fence forces resolution again. There are no retained buffer pins.
 */
typedef struct LsmLookup
{
	LsmRun		run;
	uint32		block;
	LsmBlockView view;
	char		bytes[LSM_RUN_BLOCK_BYTES];
} LsmLookup;

typedef struct LsmIndexFetch
{
	IndexFetchTableData base;
	LsmLookup	lookup;
} LsmIndexFetch;

static bool lsm_fetch(Relation rel, ItemPointer tid, Snapshot snapshot,
					  TupleTableSlot *slot, LsmLookup *lookup);

static IndexFetchTableData *
lsm_index_fetch_begin(Relation rel)
{
	LsmIndexFetch *scan;

	lsm_check_isolation();
	scan = palloc(sizeof(*scan));
	scan->base.rel = rel;
	scan->lookup.run.nblocks = 0;
	return &scan->base;
}

static void
lsm_index_fetch_reset(IndexFetchTableData *scan)
{
	((LsmIndexFetch *) scan)->lookup.run.nblocks = 0;
}

static void
lsm_index_fetch_end(IndexFetchTableData *scan)
{
	pfree(scan);
}

static bool
lsm_index_fetch_tuple(IndexFetchTableData *scan, ItemPointer tid,
					  Snapshot snapshot, TupleTableSlot *slot,
					  bool *call_again, bool *all_dead)
{
	LsmIndexFetch *fetch = (LsmIndexFetch *) scan;

	*call_again = false;
	if (all_dead)
		*all_dead = false;
	return lsm_fetch(scan->rel, tid, snapshot, slot, &fetch->lookup);
}

static bool
lsm_decode_tid(ItemPointer tid, uint64 *key)
{
	OffsetNumber offset;
	BlockNumber block;

	if (!ItemPointerIsValid(tid))
		return false;
	offset = ItemPointerGetOffsetNumber(tid);
	block = ItemPointerGetBlockNumber(tid);
	if (offset > LSM_TID_OFFSETS || block > MaxBlockNumber)
		return false;
	*key = (uint64) block * LSM_TID_OFFSETS + offset;
	return true;
}

static const void *
lsm_find_record(Relation rel, ItemPointer tid, LsmLookup *lookup, uint64 *key,
				LsmTupleRecord *record)
{
	uint64		found;
	LsmRun	   *run = &lookup->run;
	uint32		block;
	uint32		len;
	unsigned int data_reads = 0;
	const void *data;
	LsmRunLookupStats stats = {0};

	if (!lsm_decode_tid(tid, key))
		return NULL;

	if (run->nblocks == 0 || *key < run->fences[0].first ||
		*key > run->fences[run->nblocks - 1].last)
	{
		run->nblocks = 0;
		if (!LsmRunFind(rel, *key, run, &stats))
		{
			/* A failed search can leave a probed manifest in the output. */
			run->nblocks = 0;
			elog(DEBUG2, "LSM lookup: %u probe pages, %u manifests, 0 data blocks, 0 records",
				 stats.probe_pages, stats.manifests);
			return NULL;
		}
		lookup->block = run->nblocks;
	}

	block = LsmRunFindBlock(run, *key);
	if (block == run->nblocks)
	{
		elog(DEBUG2, "LSM lookup: %u probe pages, %u manifests, 0 data blocks, 0 records",
			 stats.probe_pages, stats.manifests);
		return NULL;
	}

	if (lookup->block != block)
	{
		LsmRunReadBlock(rel, run, block, lookup->bytes);
		if (!LsmBlockOpen(&lookup->view, lookup->bytes, LSM_RUN_BLOCK_BYTES))
			elog(ERROR, "invalid LSM table data block");
		lookup->block = block;
		data_reads = 1;
	}
	data = LsmBlockRecord(&lookup->view, LsmBlockLowerBound(&lookup->view, *key),
						  &found, &len);
	elog(DEBUG2, "LSM lookup: %u probe pages, %u manifests, %u data blocks, %d records",
		 stats.probe_pages, stats.manifests, data_reads, data != NULL && found == *key);
	if (!data || found != *key)
		return NULL;
	lsm_read_record(data, len, record);
	return data;
}

static bool
lsm_fetch(Relation rel, ItemPointer tid, Snapshot snapshot,
		  TupleTableSlot *slot, LsmLookup *lookup)
{
	uint64		key;
	LsmTupleRecord record;
	const void *data;

	lsm_check_isolation();
	ExecClearTuple(slot);
	if (snapshot->snapshot_type == SNAPSHOT_DIRTY)
	{
		snapshot->xmin = InvalidTransactionId;
		snapshot->xmax = InvalidTransactionId;
		snapshot->speculativeToken = 0;
	}
	data = lsm_find_record(rel, tid, lookup, &key, &record);
	if (!data || !lsm_visible(record.xmin, record.cid, snapshot))
		return false;
	lsm_store_record(rel, key, data, &record, slot);
	return true;
}

static bool
lsm_tuple_fetch_row_version(Relation rel, ItemPointer tid, Snapshot snapshot,
							TupleTableSlot *slot)
{
	LsmLookup	lookup;

	lookup.run.nblocks = 0;
	return lsm_fetch(rel, tid, snapshot, slot, &lookup);
}

static bool
lsm_tuple_tid_valid(TableScanDesc scan, ItemPointer tid)
{
	uint64		key;

	return lsm_decode_tid(tid, &key);
}

static void
lsm_tuple_get_latest_tid(TableScanDesc scan, ItemPointer tid)
{
	/* Insert-only LSM tuples have no successor versions. */
}

static bool
lsm_tuple_satisfies_snapshot(Relation rel, TupleTableSlot *slot,
							 Snapshot snapshot)
{
	bool		should_free;
	HeapTuple	tuple = ExecFetchSlotHeapTuple(slot, false, &should_free);
	bool		visible = lsm_visible(HeapTupleHeaderGetXmin(tuple->t_data),
									  HeapTupleHeaderGetRawCommandId(tuple->t_data),
									  snapshot);

	if (should_free)
		heap_freetuple(tuple);
	return visible;
}

static TransactionId
lsm_index_delete_tuples(Relation rel, TM_IndexDeleteOp *delstate)
{
	/* Reserve deletion for VACUUM, which holds the relation exclusively. */
	delstate->ndeltids = 0;
	return InvalidTransactionId;
}

static void
lsm_tuple_insert_speculative(Relation rel,
			TupleTableSlot *slot,
			CommandId cid,
			int options,
			struct BulkInsertStateData *bistate,
			uint32 specToken)
{
	lsm_unsupported("Speculative insertion");
	pg_unreachable();
}

static void
lsm_tuple_complete_speculative(Relation rel,
			TupleTableSlot *slot,
			uint32 specToken,
			bool succeeded)
{
	lsm_unsupported("Speculative insertion");
	pg_unreachable();
}

static TM_Result
lsm_tuple_delete(Relation rel,
			ItemPointer tid,
			CommandId cid,
			Snapshot snapshot,
			Snapshot crosscheck,
			bool wait,
			TM_FailureData *tmfd,
			bool changingPart)
{
	lsm_unsupported("DELETE");
	pg_unreachable();
}

static TM_Result
lsm_tuple_update(Relation rel,
			ItemPointer otid,
			TupleTableSlot *slot,
			CommandId cid,
			Snapshot snapshot,
			Snapshot crosscheck,
			bool wait,
			TM_FailureData *tmfd,
			LockTupleMode *lockmode,
			TU_UpdateIndexes *update_indexes)
{
	lsm_unsupported("UPDATE");
	pg_unreachable();
}

static TM_Result
lsm_tuple_lock(Relation rel,
			ItemPointer tid,
			Snapshot snapshot,
			TupleTableSlot *slot,
			CommandId cid,
			LockTupleMode mode,
			LockWaitPolicy wait_policy,
			uint8 flags,
			TM_FailureData *tmfd)
{
	lsm_unsupported("Row locking");
	pg_unreachable();
}

static void
lsm_relation_copy_data(Relation rel,
			const RelFileLocator *newrlocator)
{
	lsm_unsupported("Relation rewrites");
	pg_unreachable();
}

static void
lsm_relation_copy_for_cluster(Relation OldTable,
			Relation NewTable,
			Relation OldIndex,
			bool use_sort,
			TransactionId OldestXmin,
			TransactionId *xid_cutoff,
			MultiXactId *multi_cutoff,
			double *num_tuples,
			double *tups_vacuumed,
			double *tups_recently_dead)
{
	lsm_unsupported("Relation rewrites");
	pg_unreachable();
}

static bool
lsm_index_vacuum_dead(ItemPointer tid, void *state)
{
	Relation	rel = state;
	LsmLookup	lookup;
	uint64		key;
	LsmTupleRecord record;

	/* Includes orphans left if a prior vacuum stopped after its rewrites. */
	lookup.run.nblocks = 0;
	return lsm_find_record(rel, tid, &lookup, &key, &record) == NULL;
}

static void
lsm_vacuum_indexes(Relation rel, List *indexes, double live,
				   BufferAccessStrategy strategy, bool verbose)
{
	ListCell   *cell;

	foreach(cell, indexes)
	{
		Relation	index = index_open(lfirst_oid(cell), RowExclusiveLock);
		IndexVacuumInfo info = {0};
		IndexBulkDeleteResult *stats;

		info.index = index;
		info.heaprel = rel;
		info.num_heap_tuples = live;
		info.message_level = verbose ? INFO : DEBUG2;
		info.strategy = strategy;
		stats = index_bulk_delete(&info, NULL, lsm_index_vacuum_dead, rel);
		stats = index_vacuum_cleanup(&info, stats);
		if (stats)
		{
			vac_update_relstats(index, stats->num_pages, stats->num_index_tuples,
								0, false, InvalidTransactionId, InvalidMultiXactId,
								NULL, NULL, false);
			pfree(stats);
		}
		index_close(index, RowExclusiveLock);
	}
}

static void
lsm_relation_vacuum(Relation rel, struct VacuumParams *params,
					BufferAccessStrategy bstrategy)
{
	Oid			relid = RelationGetRelid(rel);
	struct VacuumCutoffs cutoffs;
	BlockNumber limit;
	BlockNumber next = 0;
	LsmRun		run;
	int64		live = 0;
	int64		dead = 0;
	bool		rewrote = false;
	List	   *indexes;

	if (wal_level != WAL_LEVEL_REPLICA)
		lsm_unsupported("VACUUM with wal_level other than replica");
	/* Do not wait for an upgrade while holding the normal vacuum lock. */
	if (!ConditionalLockRelationOid(relid, AccessExclusiveLock))
	{
		if (params->options & VACOPT_VERBOSE)
			ereport(INFO, (errmsg("skipping LSM vacuum of \"%s\": relation is busy",
								 RelationGetRelationName(rel))));
		return;
	}

	vacuum_get_cutoffs(rel, params, &cutoffs);
	limit = RelationGetNumberOfBlocks(rel);
	while (LsmRunNextLive(rel, limit, &next, &run))
	{
		for (uint32 block = 0; block < run.nblocks; block++)
		{
			char		bytes[LSM_RUN_BLOCK_BYTES];
			char		rewrite[LSM_RUN_BLOCK_BYTES];
			LsmBlockView view;
			LsmBlockBuilder builder;
			bool		changed = false;

			CHECK_FOR_INTERRUPTS();
			LsmRunReadBlock(rel, &run, block, bytes);
			if (!LsmBlockOpen(&view, bytes, sizeof(bytes)))
				elog(ERROR, "invalid LSM table data block");
			LsmBlockBegin(&builder, rewrite, sizeof(rewrite));
			for (uint32 i = 0; i < view.count; i++)
			{
				LsmTupleRecord record;
				uint64		key;
				uint32		len;
				const void *data = LsmBlockRecord(&view, i, &key, &len);

				lsm_read_record(data, len, &record);
				if (!TransactionIdEquals(record.xmin, FrozenTransactionId) &&
					TransactionIdPrecedes(record.xmin, cutoffs.OldestXmin))
				{
					changed = true;
					if (!TransactionIdDidCommit(record.xmin))
						continue;
					record.xmin = FrozenTransactionId;
					memcpy((char *) data, &record, sizeof(record));
				}

				if (TransactionIdEquals(record.xmin, FrozenTransactionId) ||
					TransactionIdDidCommit(record.xmin))
					live++;
				else
					dead++;

				if (LsmBlockAppend(&builder, key, data, len) != LSM_BLOCK_APPENDED)
					elog(ERROR, "could not rebuild LSM data block");
			}
			if (changed)
			{
				LsmBlockSeal(&builder);
				LsmRunRewriteBlock(rel, &run, block, rewrite);
				rewrote = true;
			}
		}
	}
	/* Catalog horizons can only follow durable rewrites of all survivors. */
	if (rewrote)
		XLogFlush(XactLastRecEnd);
	indexes = RelationGetIndexList(rel);
	if (params->index_cleanup != VACOPTVALUE_DISABLED)
		lsm_vacuum_indexes(rel, indexes, live, bstrategy, params->options & VACOPT_VERBOSE);
	vac_update_relstats(rel, limit, live, 0, indexes != NIL,
						cutoffs.OldestXmin, cutoffs.OldestMxact, NULL, NULL, false);
	list_free(indexes);
	pgstat_report_vacuum(relid, rel->rd_rel->relisshared, live, dead);
	UnlockRelationOid(relid, AccessExclusiveLock);
}

static bool
lsm_scan_analyze_next_block(TableScanDesc descriptor, ReadStream *stream)
{
	LsmScan    *scan = (LsmScan *) descriptor;
	Buffer		buffer = read_stream_next_buffer(stream, NULL);
	const LsmDirectory *directory = LsmDirectoryGet(descriptor->rs_rd);

	if (!BufferIsValid(buffer))
		return false;
	scan->view.count = 0;
	scan->record = 0;
	if (directory)
	{
		BlockNumber block = BufferGetBlockNumber(buffer);

		if (block == 0 ||
			(block >= directory->data_end && block < directory->suffix_start))
		{
			ReleaseBuffer(buffer);
			return true;
		}
	}
	if (LsmRunSampleBuffer(descriptor->rs_rd, buffer, scan->bytes) &&
		!LsmBlockOpen(&scan->view, scan->bytes, sizeof(scan->bytes)))
		elog(ERROR, "invalid LSM table data block");
	return true;
}

static bool
lsm_scan_analyze_next_tuple(TableScanDesc descriptor, TransactionId OldestXmin,
							double *liverows, double *deadrows, TupleTableSlot *slot)
{
	LsmScan    *scan = (LsmScan *) descriptor;

	ExecClearTuple(slot);
	while (scan->record < scan->view.count)
	{
		LsmTupleRecord record;
		uint64		key;
		uint32		len;
		const void *data = LsmBlockRecord(&scan->view, scan->record++, &key, &len);

		lsm_read_record(data, len, &record);
		if (TransactionIdEquals(record.xmin, FrozenTransactionId) ||
			TransactionIdIsCurrentTransactionId(record.xmin) ||
			(!TransactionIdIsInProgress(record.xmin) &&
			 TransactionIdDidCommit(record.xmin)))
		{
			(*liverows)++;
			lsm_store_record(descriptor->rs_rd, key, data, &record, slot);
			return true;
		}
		if (!TransactionIdIsInProgress(record.xmin))
			(*deadrows)++;
	}
	return false;
}

static double
lsm_index_build_range_scan(Relation table_rel, Relation index_rel,
						   IndexInfo *index_info, bool allow_sync, bool anyvisible,
						   bool progress, BlockNumber start_blockno,
						   BlockNumber numblocks, IndexBuildCallback callback,
						   void *callback_state, TableScanDesc scan)
{
	EState	   *estate;
	ExprContext *econtext;
	ExprState  *predicate;
	TupleTableSlot *slot;
	Datum		values[INDEX_MAX_KEYS];
	bool		isnull[INDEX_MAX_KEYS];
	double		live = 0;

	if (index_info->ii_Concurrent || anyvisible || scan ||
		start_blockno != 0 || BlockNumberIsValid(numblocks))
		lsm_unsupported("This index build mode");

	/*
	 * A normal build holds a lock excluding writers. SnapshotSelf includes
	 * all committed rows, including those newer than a transaction snapshot,
	 * plus this transaction's inserts.
	 */
	estate = CreateExecutorState();
	econtext = GetPerTupleExprContext(estate);
	slot = table_slot_create(table_rel, NULL);
	econtext->ecxt_scantuple = slot;
	predicate = ExecPrepareQual(index_info->ii_Predicate, estate);
	scan = lsm_scan_begin(table_rel, SnapshotSelf, 0, NULL, NULL, SO_TYPE_SEQSCAN);
	if (progress)
		pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_TOTAL, ((LsmScan *) scan)->limit);

	while (lsm_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		CHECK_FOR_INTERRUPTS();
		ResetExprContext(econtext);
		if (progress && ((LsmScan *) scan)->record == 1)
			pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_DONE,
										 ((LsmScan *) scan)->run.manifest +
										 ((LsmScan *) scan)->block - 1);
		live++;
		if (predicate && !ExecQual(predicate, econtext))
			continue;
		FormIndexDatum(index_info, slot, estate, values, isnull);
		callback(index_rel, &slot->tts_tid, values, isnull, true, callback_state);
	}

	if (progress)
		pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_DONE, ((LsmScan *) scan)->limit);
	lsm_scan_end(scan);
	ExecDropSingleTupleTableSlot(slot);
	FreeExecutorState(estate);
	index_info->ii_ExpressionsState = NIL;
	index_info->ii_PredicateState = NULL;
	return live;
}

static void
lsm_index_validate_scan(Relation table_rel,
			Relation index_rel,
			struct IndexInfo *index_info,
			Snapshot snapshot,
			struct ValidateIndexState *state)
{
	lsm_unsupported("Indexes");
	pg_unreachable();
}

static bool
lsm_scan_sample_next_block(TableScanDesc scan,
			struct SampleScanState *scanstate)
{
	lsm_unsupported("TABLESAMPLE");
	pg_unreachable();
}

static bool
lsm_scan_sample_next_tuple(TableScanDesc scan,
			struct SampleScanState *scanstate,
			TupleTableSlot *slot)
{
	lsm_unsupported("TABLESAMPLE");
	pg_unreachable();
}

static const TableAmRoutine lsm_methods = {
	.type = T_TableAmRoutine,
	.slot_callbacks = lsm_slot_callbacks,
	.scan_begin = lsm_scan_begin,
	.scan_end = lsm_scan_end,
	.scan_rescan = lsm_scan_rescan,
	.scan_getnextslot = lsm_scan_getnextslot,
	.parallelscan_estimate = lsm_parallelscan_estimate,
	.parallelscan_initialize = lsm_parallelscan_initialize,
	.parallelscan_reinitialize = lsm_parallelscan_reinitialize,
	.index_fetch_begin = lsm_index_fetch_begin,
	.index_fetch_reset = lsm_index_fetch_reset,
	.index_fetch_end = lsm_index_fetch_end,
	.index_fetch_tuple = lsm_index_fetch_tuple,
	.tuple_fetch_row_version = lsm_tuple_fetch_row_version,
	.tuple_tid_valid = lsm_tuple_tid_valid,
	.tuple_get_latest_tid = lsm_tuple_get_latest_tid,
	.tuple_satisfies_snapshot = lsm_tuple_satisfies_snapshot,
	.index_delete_tuples = lsm_index_delete_tuples,
	.tuple_insert = lsm_tuple_insert,
	.tuple_insert_speculative = lsm_tuple_insert_speculative,
	.tuple_complete_speculative = lsm_tuple_complete_speculative,
	.multi_insert = lsm_multi_insert,
	.tuple_delete = lsm_tuple_delete,
	.tuple_update = lsm_tuple_update,
	.tuple_lock = lsm_tuple_lock,
	.relation_set_new_filelocator = lsm_relation_set_new_filelocator,
	.relation_nontransactional_truncate = lsm_relation_nontransactional_truncate,
	.relation_copy_data = lsm_relation_copy_data,
	.relation_copy_for_cluster = lsm_relation_copy_for_cluster,
	.relation_vacuum = lsm_relation_vacuum,
	.scan_analyze_next_block = lsm_scan_analyze_next_block,
	.scan_analyze_next_tuple = lsm_scan_analyze_next_tuple,
	.index_build_range_scan = lsm_index_build_range_scan,
	.index_validate_scan = lsm_index_validate_scan,
	.relation_size = table_block_relation_size,
	.relation_needs_toast_table = lsm_relation_needs_toast_table,
	.relation_estimate_size = lsm_relation_estimate_size,
	.scan_sample_next_block = lsm_scan_sample_next_block,
	.scan_sample_next_tuple = lsm_scan_sample_next_tuple,
};

Datum
lsm_tableam_handler(PG_FUNCTION_ARGS)
{
	PG_RETURN_POINTER(&lsm_methods);
}

/*
 * Stream the two live ranges of the old file into dense replacement runs.
 * Only aborted versions are removed; survivor bytes and keys are retained.
 */
static void
lsm_compact_copy(Relation oldrel, Relation newrel)
{
	BlockNumber limit = smgrnblocks(RelationGetSmgr(oldrel), MAIN_FORKNUM);
	BlockNumber next = 0;
	LsmRun		run;
	LsmBlockBuilder builder;
	char		output[LSM_RUN_MAX_BLOCKS][LSM_RUN_BLOCK_BYTES];
	const char *blocks[LSM_RUN_MAX_BLOCKS];
	uint32		buffered = 0;

	for (uint32 i = 0; i < LSM_RUN_MAX_BLOCKS; i++)
		blocks[i] = output[i];
	LsmBlockBegin(&builder, output[0], sizeof(output[0]));
	while (LsmRunNextLive(oldrel, limit, &next, &run))
	{
		for (uint32 block = 0; block < run.nblocks; block++)
		{
			char		bytes[LSM_RUN_BLOCK_BYTES];
			LsmBlockView view;

			CHECK_FOR_INTERRUPTS();
			LsmRunReadBlock(oldrel, &run, block, bytes);
			if (!LsmBlockOpen(&view, bytes, sizeof(bytes)))
				elog(ERROR, "invalid LSM data block during compaction");

			for (uint32 i = 0; i < view.count; i++)
			{
				LsmTupleRecord record;
				uint64		key;
				uint32		len;
				const void *data = LsmBlockRecord(&view, i, &key, &len);
				LsmBlockAppendResult result;

				lsm_read_record(data, len, &record);
				if (TransactionIdIsNormal(record.xmin) &&
					TransactionIdDidAbort(record.xmin))
					continue;

				result = LsmBlockAppend(&builder, key, data, len);
				if (result == LSM_BLOCK_FULL)
				{
					LsmBlockSeal(&builder);
					if (++buffered == LSM_RUN_MAX_BLOCKS)
					{
						LsmRunAppend(newrel, blocks, buffered);
						INJECTION_POINT("lsm-generation-after-run");
						buffered = 0;
					}
					LsmBlockBegin(&builder, output[buffered], sizeof(output[0]));
					result = LsmBlockAppend(&builder, key, data, len);
				}
				if (result != LSM_BLOCK_APPENDED)
					elog(ERROR, "could not pack LSM record during compaction");
			}
		}
	}
	if (builder.count)
	{
		LsmBlockSeal(&builder);
		buffered++;
	}
	if (buffered)
	{
		LsmRunAppend(newrel, blocks, buffered);
		INJECTION_POINT("lsm-generation-after-run");
	}
}

/*
 * The transaction's pg_class update publishes the replacement file. The
 * ordinary relfilenumber lifecycle retains the old file until commit and
 * discards the new file on abort. Existing indexes contain logical TIDs.
 */
Datum
lsm_compact(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	Relation	rel;
	Relation	oldrel;
	RelFileLocator oldlocator;
	const LsmDirectory *directory;
	LsmRun		tail;
	uint64		previous;
	uint64		highwater;

	lsm_check_isolation();
	if (XactReadOnly || IsInParallelMode() || IsBinaryUpgrade ||
		wal_level != WAL_LEVEL_REPLICA)
		lsm_unsupported("Compaction in this execution mode");

	/* An unauthorized caller must not queue an exclusive relation lock. */
	if (!object_ownercheck(RelationRelationId, relid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE, get_rel_name(relid));
	rel = relation_open(relid, AccessExclusiveLock);
	if (rel->rd_rel->relam != LSM_TABLE_AM_OID ||
		rel->rd_rel->relkind != RELKIND_RELATION)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not an LSM table", RelationGetRelationName(rel))));
	if (!object_ownercheck(RelationRelationId, relid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE, RelationGetRelationName(rel));
	CheckTableNotInUse(rel, "lsm_compact");

	oldlocator = rel->rd_locator;
	directory = LsmDirectoryGet(rel);
	previous = directory ? directory->generation : 0;
	highwater = LsmRunLastKey(rel, &tail);
	if (previous >= PG_INT64_MAX)
		elog(ERROR, "LSM generation identifier exhausted");
	RelationRewriteRelfilenumber(rel);

	oldrel = CreateFakeRelcacheEntry(oldlocator);
	oldrel->rd_id = relid;
	PG_TRY();
	{
		LsmDirectoryReserve(rel);
		lsm_compact_copy(oldrel, rel);
		LsmDirectoryPublish(rel, previous, highwater);
	}
	PG_FINALLY();
	{
		LsmDirectoryForget(oldrel);
		FreeFakeRelcacheEntry(oldrel);
	}
	PG_END_TRY();
	relation_close(rel, NoLock);
	PG_RETURN_INT64(previous + 1);
}
