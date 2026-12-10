/*-------------------------------------------------------------------------
 *
 * lsmam.c
 *    Insert-only LSM table access method.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/lsm_block.h"
#include "access/lsm_run.h"
#include "access/lsm_stage.h"
#include "access/multixact.h"
#include "access/skey.h"
#include "access/tableam.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/storage.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/fmgrprotos.h"
#include "storage/bufmgr.h"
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
	if (pscan || nkeys || !snapshot || !IsMVCCSnapshot(snapshot) ||
		(flags & SO_TYPE_SEQSCAN) == 0)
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
	if (TransactionIdIsCurrentTransactionId(xmin))
		return cid < snapshot->curcid;
	return !XidInMVCCSnapshot(xmin, snapshot) && TransactionIdDidCommit(xmin);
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
		HeapTuple	tuple;
		const void *data;
		uint64		key;
		uint32		len;

		CHECK_FOR_INTERRUPTS();
		if (scan->record == scan->view.count)
		{
			if (scan->block == scan->run.nblocks)
			{
				if (!LsmRunNext(rel, scan->limit, &scan->next, &scan->run))
					return false;
				scan->block = 0;
			}
			LsmRunReadBlock(rel, &scan->run, scan->block++, scan->bytes);
			if (!LsmBlockOpen(&scan->view, scan->bytes, sizeof(scan->bytes)) ||
				scan->view.count == 0)
				elog(ERROR, "invalid LSM table data block");
			scan->record = 0;
		}
		data = LsmBlockRecord(&scan->view, scan->record++, &key, &len);
		if (len < sizeof(record))
			elog(ERROR, "truncated LSM tuple record");
		memcpy(&record, data, sizeof(record));
		if (record.version != LSM_TUPLE_VERSION ||
			record.length < SizeofHeapTupleHeader ||
			record.length != len - sizeof(record) ||
			!TransactionIdIsNormal(record.xmin))
			elog(ERROR, "invalid LSM tuple record");
		if (!lsm_visible(record.xmin, record.cid, descriptor->rs_snapshot))
			continue;

		tuple = palloc(HEAPTUPLESIZE + record.length);
		tuple->t_data = (HeapTupleHeader) ((char *) tuple + HEAPTUPLESIZE);
		tuple->t_len = record.length;
		tuple->t_tableOid = RelationGetRelid(rel);
		lsm_set_tid(&tuple->t_self, key);
		memcpy(tuple->t_data, (const char *) data + sizeof(record), record.length);
		ExecStoreHeapTuple(tuple, slot, true);
		slot->tts_tableOid = tuple->t_tableOid;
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
		uint64		key = LsmRunLastKey(rel);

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
		LsmStagePublish(stage, rel);
		/* Run WAL must be durable before the shared arena can be reused. */
		XLogFlush(XactLastRecEnd);
		LsmStageRelease(stage);
		CHECK_FOR_INTERRUPTS();
	}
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

static struct IndexFetchTableData *
lsm_index_fetch_begin(Relation rel)
{
	lsm_unsupported("Indexes");
	pg_unreachable();
}

static void
lsm_index_fetch_reset(struct IndexFetchTableData *data)
{
	lsm_unsupported("Indexes");
	pg_unreachable();
}

static void
lsm_index_fetch_end(struct IndexFetchTableData *data)
{
	lsm_unsupported("Indexes");
	pg_unreachable();
}

static bool
lsm_index_fetch_tuple(struct IndexFetchTableData *scan,
			ItemPointer tid,
			Snapshot snapshot,
			TupleTableSlot *slot,
			bool *call_again, bool *all_dead)
{
	lsm_unsupported("Indexes");
	pg_unreachable();
}

static bool
lsm_tuple_fetch_row_version(Relation rel,
			ItemPointer tid,
			Snapshot snapshot,
			TupleTableSlot *slot)
{
	lsm_unsupported("TID scans");
	pg_unreachable();
}

static bool
lsm_tuple_tid_valid(TableScanDesc scan,
			ItemPointer tid)
{
	lsm_unsupported("TID scans");
	pg_unreachable();
}

static void
lsm_tuple_get_latest_tid(TableScanDesc scan,
			ItemPointer tid)
{
	lsm_unsupported("TID scans");
	pg_unreachable();
}

static bool
lsm_tuple_satisfies_snapshot(Relation rel,
			TupleTableSlot *slot,
			Snapshot snapshot)
{
	lsm_unsupported("Snapshot rechecks");
	pg_unreachable();
}

static TransactionId
lsm_index_delete_tuples(Relation rel,
			TM_IndexDeleteOp *delstate)
{
	lsm_unsupported("Indexes");
	pg_unreachable();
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

static void
lsm_relation_vacuum(Relation rel,
			struct VacuumParams *params,
			BufferAccessStrategy bstrategy)
{
	lsm_unsupported("VACUUM");
	pg_unreachable();
}

static bool
lsm_scan_analyze_next_block(TableScanDesc scan,
			ReadStream *stream)
{
	lsm_unsupported("ANALYZE");
	pg_unreachable();
}

static bool
lsm_scan_analyze_next_tuple(TableScanDesc scan,
			TransactionId OldestXmin,
			double *liverows,
			double *deadrows,
			TupleTableSlot *slot)
{
	lsm_unsupported("ANALYZE");
	pg_unreachable();
}

static double
lsm_index_build_range_scan(Relation table_rel,
			Relation index_rel,
			struct IndexInfo *index_info,
			bool allow_sync,
			bool anyvisible,
			bool progress,
			BlockNumber start_blockno,
			BlockNumber numblocks,
			IndexBuildCallback callback,
			void *callback_state,
			TableScanDesc scan)
{
	lsm_unsupported("Indexes");
	pg_unreachable();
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
