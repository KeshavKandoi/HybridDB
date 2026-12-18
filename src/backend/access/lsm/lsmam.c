/*-------------------------------------------------------------------------
 *
 * lsmam.c
 *    Native LSM table access method.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "postmaster/autovacuum.h"
#include "access/htup_details.h"
#include "access/lsm_block.h"
#include "access/lsm_directory.h"
#include "access/relation.h"
#include "access/lsm_run.h"
#include "access/lsm_stage.h"
#include "access/multixact.h"
#include "access/skey.h"
#include "access/tableam.h"
#include "access/tidstore.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xlogutils.h"
#include "catalog/catalog.h"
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
#include "nodes/tidbitmap.h"
#include "pgstat.h"
#include "replication/origin.h"
#include "utils/acl.h"
#include "utils/backend_progress.h"
#include "utils/datum.h"
#include "utils/injection_point.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/fmgrprotos.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "storage/procarray.h"
#include "portability/instr_time.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#define LSM_TUPLE_VERSION 1
#define LSM_MUTATED_TUPLE_VERSION 2
#define LSM_SUCCESSOR_TUPLE_VERSION 3
#define LSM_CANCELED_TUPLE_VERSION 4
#define LSM_MAX_TUPLE_BYTES (LSM_RUN_BLOCK_BYTES - 32 - sizeof(LsmTupleRecord))
#define LSM_TID_OFFSETS MaxOffsetNumber

typedef struct LsmTupleRecord
{
	uint32		version;
	TransactionId xmin;
	CommandId	cid;
	uint32		length;
} LsmTupleRecord;

typedef struct LsmLookup LsmLookup;

typedef struct LsmBitmapTuple
{
	HeapTuple	tuple;
	int			offset;
} LsmBitmapTuple;

typedef struct LsmScan
{
	TableScanDescData base;
	BlockNumber limit;
	BlockNumber next;
	LsmRun		run;
	uint32		block;
	uint32		record;
	bool		current_live;
	LsmLookup  *bitmap_lookup;
	LsmBitmapTuple *bitmap_batch;
	int			bitmap_offset;
	int			bitmap_batch_next;
	int			bitmap_batch_count;
	int			bitmap_batch_end;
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

static void lsm_bitmap_begin(LsmScan *scan);
static void lsm_bitmap_reset(LsmScan *scan);
static void lsm_bitmap_end(LsmScan *scan);

static void
lsm_reset_scan(LsmScan *scan)
{
	scan->limit = RelationGetNumberOfBlocks(scan->base.rs_rd);
	scan->next = 0;
	scan->run.nblocks = 0;
	scan->block = 0;
	scan->record = 0;
	scan->view.count = 0;
	if (scan->bitmap_lookup)
		lsm_bitmap_reset(scan);
}

static TableScanDesc
lsm_scan_begin(Relation rel, Snapshot snapshot, int nkeys,
			   ScanKey key, ParallelTableScanDesc pscan, uint32 flags)
{
	LsmScan    *scan;

	lsm_check_isolation();
	if (pscan || nkeys ||
		((flags & SO_TYPE_ANALYZE) == 0 &&
		 (!snapshot || (!IsMVCCSnapshot(snapshot) && snapshot != SnapshotSelf &&
			 snapshot->snapshot_type != SNAPSHOT_NON_VACUUMABLE) ||
		  (flags & (SO_TYPE_SEQSCAN | SO_TYPE_TIDSCAN | SO_TYPE_BITMAPSCAN)) == 0)) ||
		((flags & SO_TYPE_BITMAPSCAN) != 0 && !IsMVCCSnapshot(snapshot)))
		lsm_unsupported("This scan type");

	scan = palloc0(sizeof(*scan));
	RelationIncrementReferenceCount(rel);
	scan->base.rs_rd = rel;
	scan->base.rs_snapshot = snapshot;
	scan->base.rs_flags = flags;
	if (flags & SO_TYPE_BITMAPSCAN)
		lsm_bitmap_begin(scan);
	lsm_reset_scan(scan);
	return &scan->base;
}

static void
lsm_scan_end(TableScanDesc scan)
{
	RelationDecrementReferenceCount(scan->rs_rd);
	if (scan->rs_flags & SO_TEMP_SNAPSHOT)
		UnregisterSnapshot(scan->rs_snapshot);
	lsm_bitmap_end((LsmScan *) scan);
	pfree(scan);
}

static void
lsm_scan_rescan(TableScanDesc scan, ScanKey key, bool set_params,
				bool allow_strat, bool allow_sync, bool allow_pagemode)
{
	lsm_reset_scan((LsmScan *) scan);
}

static bool
lsm_insertion_visible(TransactionId xmin, CommandId cid, Snapshot snapshot)
{
	bool		dirty = snapshot->snapshot_type == SNAPSHOT_DIRTY;
	bool		nonvacuumable = snapshot->snapshot_type == SNAPSHOT_NON_VACUUMABLE;

	if (dirty)
	{
		snapshot->xmin = InvalidTransactionId;
		snapshot->xmax = InvalidTransactionId;
		snapshot->speculativeToken = 0;
	}
	else if (snapshot->snapshot_type == SNAPSHOT_ANY)
		return true;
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
	if ((record->version != LSM_TUPLE_VERSION &&
		 record->version != LSM_MUTATED_TUPLE_VERSION &&
		 record->version != LSM_SUCCESSOR_TUPLE_VERSION &&
		 record->version != LSM_CANCELED_TUPLE_VERSION) ||
		record->length < SizeofHeapTupleHeader ||
		(uint64) sizeof(*record) + record->length +
		(record->version == LSM_SUCCESSOR_TUPLE_VERSION ? sizeof(uint64) : 0) != len ||
		(!TransactionIdIsNormal(record->xmin) &&
		 !TransactionIdEquals(record->xmin, FrozenTransactionId)))
		elog(ERROR, "invalid LSM tuple record");
}

/*
 * The serialized tuple header supplies xmax, cmax and the successor TID.
 * The outer record retains cmin independently, including for self-updates.
 * Copy the header because sorted records have no alignment guarantee.
 */
static void
lsm_record_header(const void *data, HeapTupleHeaderData *header)
{
	memcpy(header, (const char *) data + sizeof(LsmTupleRecord),
		   SizeofHeapTupleHeader);
}

/* All versions of one row use the original logical ID as their lock tag. */
static uint64
lsm_record_root(const void *data, const LsmTupleRecord *record, uint64 key)
{
	uint64 root;

	if (record->version != LSM_SUCCESSOR_TUPLE_VERSION)
		return key;
	memcpy(&root, (const char *) data + sizeof(*record) + record->length,
		   sizeof(root));
	if (root == 0 || root >= key)
		elog(ERROR, "invalid LSM row lock identity");
	return root;
}

static TransactionId
lsm_record_xmax(HeapTupleHeader header)
{
	return (header->t_infomask & HEAP_XMAX_INVALID) ?
		InvalidTransactionId : HeapTupleHeaderGetRawXmax(header);
}

static bool
lsm_version_visible(const void *data, const LsmTupleRecord *record, Snapshot snapshot)
{
	HeapTupleHeaderData header;
	TransactionId xmax;

	if (!lsm_insertion_visible(record->xmin, record->cid, snapshot) ||
		record->version == LSM_CANCELED_TUPLE_VERSION)
		return false;
	if (snapshot->snapshot_type == SNAPSHOT_ANY)
		return true;

	lsm_record_header(data, &header);
	if (HeapTupleHeaderIsSpeculative(&header))
	{
		if (snapshot->snapshot_type != SNAPSHOT_DIRTY)
			return false;
		if (!TransactionIdIsValid(snapshot->xmin))
			return TransactionIdIsCurrentTransactionId(record->xmin);
		snapshot->speculativeToken = HeapTupleHeaderGetSpeculativeToken(&header);
		return true;
	}
	xmax = lsm_record_xmax(&header);
	if (!TransactionIdIsValid(xmax))
		return true;
	if (TransactionIdIsCurrentTransactionId(xmax))
		return IsMVCCSnapshot(snapshot) ?
			HeapTupleHeaderGetRawCommandId(&header) >= snapshot->curcid :
			snapshot->snapshot_type == SNAPSHOT_NON_VACUUMABLE;
	if (IsMVCCSnapshot(snapshot))
		return XidInMVCCSnapshot(xmax, snapshot) || !TransactionIdDidCommit(xmax);
	if (TransactionIdIsInProgress(xmax))
	{
		if (snapshot->snapshot_type == SNAPSHOT_DIRTY)
			snapshot->xmax = xmax;
		return true;
	}
	if (!TransactionIdDidCommit(xmax))
		return true;
	return snapshot->snapshot_type == SNAPSHOT_NON_VACUUMABLE &&
		!GlobalVisTestIsRemovableXid(snapshot->vistest, xmax);
}

static HeapTuple
lsm_copy_record(Relation rel, uint64 key, const void *data,
				const LsmTupleRecord *record, MemoryContext context)
{
	HeapTuple	tuple = MemoryContextAlloc(context, HEAPTUPLESIZE + record->length);

	tuple->t_data = (HeapTupleHeader) ((char *) tuple + HEAPTUPLESIZE);
	tuple->t_len = record->length;
	tuple->t_tableOid = RelationGetRelid(rel);
	lsm_set_tid(&tuple->t_self, key);
	memcpy(tuple->t_data, (const char *) data + sizeof(*record), record->length);
	if (TransactionIdEquals(record->xmin, FrozenTransactionId))
		HeapTupleHeaderSetXminFrozen(tuple->t_data);
	return tuple;
}

static void
lsm_store_record(Relation rel, uint64 key, const void *data,
				 const LsmTupleRecord *record, TupleTableSlot *slot)
{
	ExecStoreHeapTuple(lsm_copy_record(rel, key, data, record, CurrentMemoryContext),
					   slot, true);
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
			uint32		size;

			if (scan->block == scan->run.nblocks)
			{
				if (!LsmRunNextLive(rel, scan->limit, &scan->next, &scan->run, NULL))
					return false;
				scan->block = 0;
			}
			size = LsmRunReadBlock(rel, &scan->run, scan->block++, scan->bytes);
			if (!LsmBlockOpen(&scan->view, scan->bytes, size))
				elog(ERROR, "invalid LSM table data block");
			scan->record = 0;
			if (scan->view.count == 0)
				continue;
		}
		data = LsmBlockRecord(&scan->view, scan->record++, &key, &len);
		lsm_read_record(data, len, &record);
		if (!lsm_version_visible(data, &record, descriptor->rs_snapshot))
			continue;

		if (descriptor->rs_snapshot->snapshot_type == SNAPSHOT_NON_VACUUMABLE)
			scan->current_live = lsm_version_visible(data, &record, SnapshotSelf);
		lsm_store_record(rel, key, data, &record, slot);
		return true;
	}
}

static uint32
lsm_prepare_version(Relation rel, HeapTuple tuple, TransactionId xid,
					CommandId cid, uint64 root, uint32 spec_token, char *bytes)
{
	Size		root_size = root == 0 ? 0 : sizeof(root);
	LsmTupleRecord record;

	if (HeapTupleHasExternal(tuple))
		lsm_unsupported("External TOAST values");
	if (tuple->t_len > LSM_MAX_TUPLE_BYTES - root_size)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("tuple is too large for LSM storage"),
				 errdetail("The maximum serialized tuple size is %zu bytes.",
						   (Size) LSM_MAX_TUPLE_BYTES - root_size)));

	tuple->t_tableOid = RelationGetRelid(rel);
	if (spec_token != 0)
		HeapTupleHeaderSetSpeculativeToken(tuple->t_data, spec_token);
	tuple->t_data->t_infomask &= ~HEAP_XACT_MASK;
	tuple->t_data->t_infomask |= HEAP_XMAX_INVALID;
	tuple->t_data->t_infomask2 &= ~HEAP2_XACT_MASK;
	HeapTupleHeaderSetXmin(tuple->t_data, xid);
	HeapTupleHeaderSetXmax(tuple->t_data, InvalidTransactionId);
	HeapTupleHeaderSetCmin(tuple->t_data, cid);
	record.version = root == 0 ? LSM_TUPLE_VERSION : LSM_SUCCESSOR_TUPLE_VERSION;
	record.xmin = xid;
	record.cid = cid;
	record.length = tuple->t_len;
	memcpy(bytes, &record, sizeof(record));
	memcpy(bytes + sizeof(record), tuple->t_data, record.length);
	if (root_size)
		memcpy(bytes + sizeof(record) + record.length, &root, root_size);
	return sizeof(record) + record.length + root_size;
}

static void
lsm_bind_writer_tid(void *data, uint64 key)
{
	ItemPointerData tid;

	lsm_set_tid(&tid, key);
	memcpy((char *) data + sizeof(LsmTupleRecord) + offsetof(HeapTupleHeaderData, t_ctid),
		   &tid, sizeof(tid));
}

static bool
lsm_insert_writer_lane(Relation rel, TupleTableSlot *slot, TransactionId xid,
					   CommandId cid)
{
	bool		free_tuple;
	HeapTuple	tuple = ExecFetchSlotHeapTuple(slot, true, &free_tuple);
	char		bytes[LSM_RUN_BLOCK_BYTES];
	uint32		len = lsm_prepare_version(rel, tuple, xid, cid, 0, 0, bytes);
	uint64		key;
	bool		inserted = LsmStageInsertLane(rel, bytes, len, &key, lsm_bind_writer_tid);

	if (inserted)
	{
		lsm_set_tid(&tuple->t_self, key);
		tuple->t_data->t_ctid = tuple->t_self;
		slot->tts_tid = tuple->t_self;
		slot->tts_tableOid = RelationGetRelid(rel);
	}
	if (free_tuple)
		heap_freetuple(tuple);
	return inserted;
}

static inline bool
lsm_choose_writer_lane(Relation rel, TransactionId xid, CommandId cid,
					   bool *sample)
{
	static TransactionId last_xid;
	static CommandId last_cid;
	static RelFileLocator last_locator;
	static uint32 rows;

	if (lsm_writer_lanes == LSM_WRITER_ON)
		return true;
	if (!lsm_adaptive_writes)
		return false;
	if (last_xid != xid || last_cid != cid ||
		!RelFileLocatorEquals(last_locator, rel->rd_locator))
	{
		last_xid = xid;
		last_cid = cid;
		last_locator = rel->rd_locator;
		rows = 1;
		return false;
	}
	return LsmStageChooseWriterLane(rel, ++rows, sample);
}

static void
lsm_insert_versions(Relation rel, TupleTableSlot **slots, int nslots,
					CommandId cid, int options, uint64 root, uint32 spec_token)
{
	TransactionId xid;
	int			i = 0;
	bool		sample_writer = false;

	lsm_check_isolation();
	if ((options & TABLE_INSERT_FROZEN) != 0)
		lsm_unsupported("Frozen insertion");
	if (wal_level != WAL_LEVEL_REPLICA)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("LSM insertion requires wal_level = replica")));

	xid = GetCurrentTransactionId();
	if (lsm_writer_lanes != LSM_WRITER_OFF && lsm_async_runs && lsm_stage_batching &&
		nslots == 1 && root == 0 && spec_token == 0 &&
		replorigin_session_origin == InvalidRepOriginId &&
		lsm_choose_writer_lane(rel, xid, cid, &sample_writer) &&
		lsm_insert_writer_lane(rel, slots[0], xid, cid))
	{
		if (lsm_pending_worker)
			LsmStageLaunchPendingWorker();
		CHECK_FOR_INTERRUPTS();
		pgstat_count_heap_insert(rel, 1);
		return;
	}
	while (i < nslots)
	{
		LsmStage   *stage;
		LsmRun		tail;
		uint64		key;
		instr_time	started;
		instr_time	finished;
		uint64		wait_us = 0;

		stage = LsmStageAcquire(rel, true, sample_writer ? &wait_us : NULL);
		key = LsmRunLastKey(rel, &tail);

		for (int start = i; i < nslots; i++)
		{
			TupleTableSlot *slot = slots[i];
			uint32		len;
			LsmMemTableInsertResult result;
			HeapTuple	tuple;
			bool		free_tuple;
			char		bytes[LSM_RUN_BLOCK_BYTES];

			tuple = ExecFetchSlotHeapTuple(slot, true, &free_tuple);
			lsm_set_tid(&tuple->t_self, key + 1);
			tuple->t_data->t_ctid = tuple->t_self;
			len = lsm_prepare_version(rel, tuple, xid, cid, root, spec_token, bytes);
			result = LsmStageInsert(stage, key + 1, bytes, len);
			if (result == LSM_MEMTABLE_INSERTED)
			{
				key++;
				slot->tts_tid = tuple->t_self;
				slot->tts_tableOid = RelationGetRelid(rel);
			}
			if (free_tuple)
				heap_freetuple(tuple);
			if (result == LSM_MEMTABLE_FULL && i > start)
				break;
			if (result != LSM_MEMTABLE_INSERTED)
				elog(ERROR, "could not stage an LSM tuple");
		}
		if (sample_writer)
			INSTR_TIME_SET_CURRENT(started);
		LsmStagePublish(stage, rel, &tail);
		if (sample_writer)
		{
			INSTR_TIME_SET_CURRENT(finished);
			INSTR_TIME_SUBTRACT(finished, started);
			LsmStageObserveWriter(stage, rel, wait_us, INSTR_TIME_GET_MICROSEC(finished));
		}
		/*
		 * Publication copied the run into permanent buffers and inserted
		 * their WAL images. The staging arena is no longer referenced.
		 * Buffer writes enforce WAL-before-data and transaction commit
		 * supplies the configured durability for both rows and indexes.
		 */
		LsmStageRelease(stage);
		if ((lsm_async_runs || lsm_pending_runs) && lsm_pending_worker)
			LsmStageLaunchPendingWorker();
		CHECK_FOR_INTERRUPTS();
	}
	if (root == 0)
		pgstat_count_heap_insert(rel, nslots);
}

static void
lsm_multi_insert(Relation rel, TupleTableSlot **slots, int nslots,
				 CommandId cid, int options, struct BulkInsertStateData *bistate)
{
	lsm_insert_versions(rel, slots, nslots, cid, options, 0, 0);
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
	LsmStageInvalidate(*locator);
	storage = RelationCreateStorage(*locator, persistence, true);
	smgrclose(storage);
}

static void
lsm_relation_nontransactional_truncate(Relation rel)
{
	LsmStageInvalidate(rel->rd_locator);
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
struct LsmLookup
{
	LsmDirectoryLookup *directory;
	LsmRun		run;
	uint32		block;
	LsmBlockView view;
	char		bytes[LSM_RUN_BLOCK_BYTES];
};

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
	scan->lookup.directory = LsmDirectoryCreateLookup();
	return &scan->base;
}

static void
lsm_index_fetch_reset(IndexFetchTableData *scan)
{
	LsmLookup *lookup = &((LsmIndexFetch *) scan)->lookup;

	lookup->run.nblocks = 0;
	LsmDirectoryResetLookup(lookup->directory);
}

static void
lsm_index_fetch_end(IndexFetchTableData *scan)
{
	pfree(((LsmIndexFetch *) scan)->lookup.directory);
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
		if (!LsmRunFind(rel, *key, run, &stats, lookup->directory))
		{
			/* A failed search can leave a probed manifest in the output. */
			run->nblocks = 0;
			elog(DEBUG2, "LSM lookup: %u probe pages, %u manifests, 0 data blocks, 0 records, %u append directory hits",
				 stats.probe_pages, stats.manifests, stats.append_hits);
			return NULL;
		}
		lookup->block = run->nblocks;
	}

	block = LsmRunFindBlock(run, *key);
	if (block == run->nblocks)
	{
		elog(DEBUG2, "LSM lookup: %u probe pages, %u manifests, 0 data blocks, 0 records, %u append directory hits",
			 stats.probe_pages, stats.manifests, stats.append_hits);
		return NULL;
	}

	if (lookup->block != block)
	{
		uint32		size = LsmRunReadBlock(rel, run, block, lookup->bytes);

		if (!LsmBlockOpen(&lookup->view, lookup->bytes, size))
			elog(ERROR, "invalid LSM table data block");
		lookup->block = block;
		data_reads = 1;
	}
	data = LsmBlockRecord(&lookup->view, LsmBlockLowerBound(&lookup->view, *key),
						  &found, &len);
	elog(DEBUG2, "LSM lookup: %u probe pages, %u manifests, %u data blocks, %d records, %u append directory hits",
		 stats.probe_pages, stats.manifests, data_reads, data != NULL && found == *key,
		 stats.append_hits);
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
	uint32		len;

	lsm_check_isolation();
	ExecClearTuple(slot);
	if (snapshot->snapshot_type == SNAPSHOT_DIRTY)
	{
		snapshot->xmin = InvalidTransactionId;
		snapshot->xmax = InvalidTransactionId;
		snapshot->speculativeToken = 0;
	}
	/* Dirty and self checks must see changes made after a cached read. */
	if ((!IsMVCCSnapshot(snapshot) ||
		 TransactionIdIsValid(GetTopTransactionIdIfAny())) && lookup->run.nblocks != 0)
		lookup->block = lookup->run.nblocks;
	if (lsm_shared_tail_cache && lsm_decode_tid(tid, &key) &&
		LsmStageRead(rel, key, lookup->bytes, sizeof(lookup->bytes), &len))
	{
		/* The cache copy replaced the scan's private run-block image. */
		lookup->block = lookup->run.nblocks;
		data = lookup->bytes;
		lsm_read_record(data, len, &record);
		elog(DEBUG2, "LSM shared tail cache hit");
	}
	else
		data = lsm_find_record(rel, tid, lookup, &key, &record);
	if (!data)
		return false;
#ifdef USE_INJECTION_POINTS
	if (snapshot->snapshot_type == SNAPSHOT_DIRTY)
	{
		HeapTupleHeaderData header;

		lsm_record_header(data, &header);
		if (HeapTupleHeaderIsSpeculative(&header))
			INJECTION_POINT("lsm-after-speculative-read");
	}
#endif
	if (!lsm_version_visible(data, &record, snapshot))
	{
		HeapTupleHeaderData header;

		if (snapshot->snapshot_type != SNAPSHOT_DIRTY)
			return false;
		lsm_record_header(data, &header);
		if (!HeapTupleHeaderIsSpeculative(&header) ||
			!TransactionIdDidCommit(record.xmin))
			return false;

		/*
		 * The copied version may predate completion even though its XID
		 * has now committed. Re-read the terminal state for uniqueness.
		 */
		lookup->block = lookup->run.nblocks;
		data = lsm_find_record(rel, tid, lookup, &key, &record);
		if (!data || !lsm_version_visible(data, &record, snapshot))
			return false;
	}
	lsm_store_record(rel, key, data, &record, slot);
	return true;
}

static void
lsm_bitmap_begin(LsmScan *scan)
{
	scan->bitmap_lookup = palloc(sizeof(*scan->bitmap_lookup));
	scan->bitmap_lookup->directory = LsmDirectoryCreateLookup();
	scan->bitmap_batch = palloc(MaxHeapTuplesPerPage * sizeof(*scan->bitmap_batch));
}

static void
lsm_bitmap_discard_batch(LsmScan *scan)
{
	while (scan->bitmap_batch_next < scan->bitmap_batch_count)
		heap_freetuple(scan->bitmap_batch[scan->bitmap_batch_next++].tuple);
	scan->bitmap_batch_next = 0;
	scan->bitmap_batch_count = 0;
	scan->bitmap_batch_end = scan->bitmap_offset;
}

static void
lsm_bitmap_reset(LsmScan *scan)
{
	scan->bitmap_lookup->run.nblocks = 0;
	LsmDirectoryResetLookup(scan->bitmap_lookup->directory);
	scan->bitmap_offset = 0;
	lsm_bitmap_discard_batch(scan);
}

static void
lsm_bitmap_end(LsmScan *scan)
{
	if (scan->bitmap_lookup)
	{
		lsm_bitmap_discard_batch(scan);
		pfree(scan->bitmap_batch);
		pfree(scan->bitmap_lookup->directory);
		pfree(scan->bitmap_lookup);
	}
}

static bool
lsm_scan_bitmap_next_block(TableScanDesc descriptor, TBMIterateResult *tbmres)
{
	LsmScan    *scan = (LsmScan *) descriptor;

	scan->bitmap_offset = 0;
	lsm_bitmap_discard_batch(scan);
	return tbmres->ntuples != 0;
}

static bool
lsm_bitmap_next_lossy(LsmScan *scan, uint64 first, uint64 last,
					  TupleTableSlot *slot)
{
	Relation	rel = scan->base.rs_rd;

	if (scan->next == 0 && scan->run.nblocks == 0)
	{
		LsmRunLookupStats stats = {0};
		LsmRun		run;

		if (LsmRunFind(rel, first, &run, &stats, scan->bitmap_lookup->directory))
		{
			BlockNumber end = LsmRunDataBlock(&run, run.nblocks - 1) + 1;

			if (end <= scan->limit)
			{
				scan->run = run;
				scan->next = end;
			}
		}
	}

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
			uint32		size;

			if (scan->block == scan->run.nblocks)
			{
				if (!LsmRunNextLive(rel, scan->limit, &scan->next, &scan->run, NULL))
					return false;
				scan->block = 0;
			}
			if (scan->run.fences[scan->block].first > last)
				return false;
			if (scan->run.fences[scan->block].last < first)
			{
				scan->block++;
				continue;
			}
			size = LsmRunReadBlock(rel, &scan->run, scan->block++, scan->bytes);
			if (!LsmBlockOpen(&scan->view, scan->bytes, size))
				elog(ERROR, "invalid LSM table data block");
			scan->record = LsmBlockLowerBound(&scan->view, first);
			continue;
		}

		data = LsmBlockRecord(&scan->view, scan->record, &key, &len);
		if (key > last)
			return false;
		if (key < first)
		{
			scan->record = LsmBlockLowerBound(&scan->view, first);
			continue;
		}
		scan->record++;
		lsm_read_record(data, len, &record);
		if (lsm_version_visible(data, &record, scan->base.rs_snapshot))
		{
			lsm_store_record(rel, key, data, &record, slot);
			return true;
		}
	}
}

static bool
lsm_bitmap_seek_run(LsmScan *scan, uint64 key)
{
	Relation	rel = scan->base.rs_rd;
	LsmLookup  *lookup = scan->bitmap_lookup;
	LsmRun	   *run = &lookup->run;
	LsmRunLookupStats stats = {0};

	if (run->nblocks > 0)
	{
		uint64		last = run->fences[run->nblocks - 1].last;

		if (key >= run->fences[0].first && key <= last)
			return true;
		if (key > last && key - last <= MaxHeapTuplesPerPage)
		{
			BlockNumber next = LsmRunDataBlock(run, run->nblocks - 1) + 1;

			if (next < scan->limit)
			{
				BlockNumber limit = next + Min(scan->limit - next,
											   2 * (LSM_RUN_MAX_BLOCKS + 1));
				LsmRun		candidate;

				while (LsmRunNextLive(rel, limit, &next, &candidate, NULL))
				{
					if (key < candidate.fences[0].first)
						break;
					if (key <= candidate.fences[candidate.nblocks - 1].last)
					{
						*run = candidate;
						lookup->block = run->nblocks;
						return true;
					}
				}
			}
		}
	}

	if (!LsmRunFind(rel, key, run, &stats, lookup->directory))
	{
		run->nblocks = 0;
		return false;
	}
	lookup->block = run->nblocks;
	return true;
}

static void
lsm_bitmap_fill_batch(LsmScan *scan, TBMIterateResult *tbmres, uint64 base,
					  uint32 block)
{
	Relation	rel = scan->base.rs_rd;
	LsmLookup  *lookup = scan->bitmap_lookup;
	MemoryContext context = GetMemoryChunkContext(scan->bitmap_batch);
	LsmBlockView view;
	Buffer		buffer = InvalidBuffer;
	uint64		last = lookup->run.fences[block].last;
	int			offset = scan->bitmap_offset;

	if (lookup->block == block)
		view = lookup->view;
	else if (last > base + MaxHeapTuplesPerPage)
	{
		uint32		size = LsmRunReadBlock(rel, &lookup->run, block, lookup->bytes);

		if (!LsmBlockOpen(&lookup->view, lookup->bytes, size))
			elog(ERROR, "invalid LSM table data block");
		lookup->block = block;
		view = lookup->view;
	}
	else
	{
		lookup->block = lookup->run.nblocks;
		buffer = LsmRunOpenBlockLocked(rel, &lookup->run, block, lookup->bytes, &view);
	}

	while (offset < tbmres->ntuples)
	{
		uint64		key = base + tbmres->offsets[offset];
		uint64		found;
		uint32		len;
		const void *data;
		LsmTupleRecord record;

		if (key > last)
			break;
		offset++;
		data = LsmBlockRecord(&view, LsmBlockLowerBound(&view, key), &found, &len);
		if (!data || found != key)
			continue;
		lsm_read_record(data, len, &record);
		if (lsm_version_visible(data, &record, scan->base.rs_snapshot))
		{
			LsmBitmapTuple *entry = &scan->bitmap_batch[scan->bitmap_batch_count++];

			entry->tuple = lsm_copy_record(rel, key, data, &record, context);
			entry->offset = offset;
		}
	}
	if (BufferIsValid(buffer))
		UnlockReleaseBuffer(buffer);
	scan->bitmap_batch_end = offset;
}

static bool
lsm_bitmap_next_exact(LsmScan *scan, TBMIterateResult *tbmres, uint64 base,
					  TupleTableSlot *slot)
{
	LsmLookup  *lookup = scan->bitmap_lookup;

	ExecClearTuple(slot);
	for (;;)
	{
		uint64		key;
		uint32		block;

		if (scan->bitmap_batch_next < scan->bitmap_batch_count)
		{
			LsmBitmapTuple *entry = &scan->bitmap_batch[scan->bitmap_batch_next++];

			scan->bitmap_offset = entry->offset;
			ExecStoreHeapTuple(entry->tuple, slot, true);
			return true;
		}

		CHECK_FOR_INTERRUPTS();
		scan->bitmap_offset = Max(scan->bitmap_offset, scan->bitmap_batch_end);
		if (scan->bitmap_offset >= tbmres->ntuples)
			return false;

		lsm_bitmap_discard_batch(scan);
		key = base + tbmres->offsets[scan->bitmap_offset];
		if (lsm_bitmap_seek_run(scan, key) &&
			(block = LsmRunFindBlock(&lookup->run, key)) < lookup->run.nblocks)
			lsm_bitmap_fill_batch(scan, tbmres, base, block);
		else
			scan->bitmap_offset++;
	}
}

static bool
lsm_scan_bitmap_next_tuple(TableScanDesc descriptor, TBMIterateResult *tbmres,
						   TupleTableSlot *slot)
{
	LsmScan    *scan = (LsmScan *) descriptor;
	uint64		base = tbmres->blockno * MaxHeapTuplesPerPage;

	if (tbmres->ntuples < 0)
		return lsm_bitmap_next_lossy(scan, base + 1, base + MaxHeapTuplesPerPage, slot);
	if (!TransactionIdIsValid(GetTopTransactionIdIfAny()))
		return lsm_bitmap_next_exact(scan, tbmres, base, slot);

	lsm_bitmap_discard_batch(scan);
	while (scan->bitmap_offset < tbmres->ntuples)
	{
		ItemPointerData tid;

		CHECK_FOR_INTERRUPTS();
		lsm_set_tid(&tid, base + tbmres->offsets[scan->bitmap_offset++]);
		if (lsm_fetch(descriptor->rs_rd, &tid, descriptor->rs_snapshot, slot,
					  scan->bitmap_lookup))
			return true;
	}
	return false;
}

static bool
lsm_tuple_fetch_row_version(Relation rel, ItemPointer tid, Snapshot snapshot,
							TupleTableSlot *slot)
{
	LsmLookup	lookup = {0};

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
		LsmLookup lookup = {0};

	for (;;)
	{
		LsmTupleRecord record;
		HeapTupleHeaderData header;
		TransactionId xmax;
		uint64 key;
		const void *data;

		CHECK_FOR_INTERRUPTS();
		lookup.block = lookup.run.nblocks;
		data = lsm_find_record(scan->rs_rd, tid, &lookup, &key, &record);
		if (!data)
			return;
		lsm_record_header(data, &header);
		xmax = lsm_record_xmax(&header);
		if (ItemPointerEquals(tid, &header.t_ctid) ||
			!TransactionIdIsValid(xmax) ||
			(!TransactionIdIsCurrentTransactionId(xmax) && !TransactionIdDidCommit(xmax)))
			return;
		*tid = header.t_ctid;
	}
}

static bool
lsm_tuple_satisfies_snapshot(Relation rel, TupleTableSlot *slot,
							 Snapshot snapshot)
{
	LsmLookup	lookup = {0};
	LsmTupleRecord record;
	uint64		key;
	const void *data = lsm_find_record(rel, &slot->tts_tid, &lookup, &key, &record);

	return data && lsm_version_visible(data, &record, snapshot);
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
	lsm_insert_versions(rel, &slot, 1, cid, options, 0, specToken);
	INJECTION_POINT("lsm-after-speculative-insert");
}

static void
lsm_tuple_complete_speculative(Relation rel,
			TupleTableSlot *slot,
			uint32 specToken,
			bool succeeded)
{
	LsmStage   *stage;
	LsmLookup	lookup = {0};
	LsmTupleRecord record;
	HeapTupleHeaderData header;
	uint64		key;
	const void *data;

	INJECTION_POINT("lsm-before-speculative-completion");
	stage = LsmStageAcquire(rel, false, NULL);
	data = lsm_find_record(rel, &slot->tts_tid, &lookup, &key, &record);

	if (!data || record.version != LSM_TUPLE_VERSION ||
		!TransactionIdIsCurrentTransactionId(record.xmin))
		elog(ERROR, "invalid LSM speculative tuple");
	lsm_record_header(data, &header);
	if (!HeapTupleHeaderIsSpeculative(&header) ||
		HeapTupleHeaderGetSpeculativeToken(&header) != specToken)
		elog(ERROR, "invalid LSM speculative insertion token");

	header.t_ctid = slot->tts_tid;
	if (!succeeded)
		record.version = LSM_CANCELED_TUPLE_VERSION;
	memcpy((char *) data, &record, sizeof(record));
	memcpy((char *) data + sizeof(record), &header, SizeofHeapTupleHeader);
	LsmBlockRefreshChecksum(lookup.bytes, lookup.view.size);
	LsmStageRecordMutation(stage, rel->rd_locator, key);
	LsmRunRewriteBlock(rel, &lookup.run, lookup.block, lookup.bytes, key);
	LsmStageRelease(stage);
	INJECTION_POINT("lsm-after-speculative-completion");
}

/*
 * Unlike heap, LSM uses transaction-scoped heavyweight locks as the
 * authoritative row-lock state. The lock manager handles subtransactions,
 * waits and deadlocks. No locker-only XIDs are stored in tuple headers.
 */
static const LOCKMODE lsm_tuple_lock_modes[] = {
	[LockTupleKeyShare] = AccessShareLock,
	[LockTupleShare] = RowShareLock,
	[LockTupleNoKeyExclusive] = ExclusiveLock,
	[LockTupleExclusive] = AccessExclusiveLock,
};

/*
 * A key-share lock protects every version via the shared lock tag. It can
 * still return the snapshot's version if intervening committed updates
 * kept the key. Check for a committed key change anywhere in the chain.
 */
static bool
lsm_keyshare_preserves_version(Relation rel, ItemPointer tid,
							   const HeapTupleHeaderData *first, uint64 root)
{
	LsmLookup lookup = {0};
	HeapTupleHeaderData header = *first;
	ItemPointerData current = *tid;

	for (;;)
	{
		TransactionId xmax = lsm_record_xmax(&header);
		LsmTupleRecord record;
		const void *data;
		uint64 key;

		CHECK_FOR_INTERRUPTS();
		if (!TransactionIdIsValid(xmax) || TransactionIdIsInProgress(xmax) ||
			!TransactionIdDidCommit(xmax))
			return true;
		if ((header.t_infomask2 & HEAP_KEYS_UPDATED) ||
			ItemPointerEquals(&current, &header.t_ctid))
			return false;

		current = header.t_ctid;
		lookup.block = lookup.run.nblocks;
		data = lsm_find_record(rel, &current, &lookup, &key, &record);
		if (!data || !TransactionIdEquals(record.xmin, xmax) ||
			lsm_record_root(data, &record, key) != root)
			elog(ERROR, "invalid LSM update chain");
		lsm_record_header(data, &header);
	}
}

static TM_Result
lsm_lock_version(Relation rel, ItemPointer tid, Snapshot snapshot, CommandId cid,
				 LockTupleMode mode, LockWaitPolicy policy, uint8 flags,
				 TupleTableSlot *slot, TM_FailureData *tmfd, uint64 *root_out,
				 LsmLookup *lookup)
{
	LsmTupleRecord record;
	TransactionId expected = InvalidTransactionId;
	LOCKMODE lockmode = lsm_tuple_lock_modes[mode];
	ItemPointerData current = *tid;
	ItemPointerData locktid;
	LOCKTAG locktag;
	const void *data;
	uint64 key;
	uint64 root;
	TM_Result result;

	lsm_check_isolation();
	tmfd->traversed = false;
	tmfd->ctid = current;
	tmfd->xmax = InvalidTransactionId;
	tmfd->cmax = InvalidCommandId;
	data = lsm_find_record(rel, tid, lookup, &key, &record);
	if (!data)
		return TM_Deleted;
	root = lsm_record_root(data, &record, key);
	lsm_set_tid(&locktid, root);
	SET_LOCKTAG_TUPLE(locktag, rel->rd_lockInfo.lockRelId.dbId,
					  RelationGetRelid(rel), ItemPointerGetBlockNumber(&locktid),
					  ItemPointerGetOffsetNumber(&locktid));
	locktag.locktag_type = LOCKTAG_LSM_ROW;
	if (LockAcquire(&locktag, lockmode, false, policy != LockWaitBlock) ==
		LOCKACQUIRE_NOT_AVAIL)
	{
		if (policy == LockWaitSkip)
			return TM_WouldBlock;
		ereport(ERROR,
				(errcode(ERRCODE_LOCK_NOT_AVAILABLE),
				 errmsg("could not obtain lock on row in relation \"%s\"",
						RelationGetRelationName(rel))));
	}

	for (;;)
	{
		HeapTupleHeaderData header;
		TransactionId xmax;

		CHECK_FOR_INTERRUPTS();
		lookup->block = lookup->run.nblocks;
		data = lsm_find_record(rel, &current, lookup, &key, &record);
		if (!data || (TransactionIdIsValid(expected) &&
					  !TransactionIdEquals(record.xmin, expected)))
		{
			result = TM_Deleted;
			break;
		}
		if (lsm_record_root(data, &record, key) != root)
			elog(ERROR, "invalid LSM update chain lock identity");

		lsm_record_header(data, &header);
		xmax = lsm_record_xmax(&header);
		if (TransactionIdIsValid(xmax))
		{
			tmfd->ctid = header.t_ctid;
			tmfd->xmax = xmax;
			if (TransactionIdIsCurrentTransactionId(xmax))
			{
				tmfd->cmax = HeapTupleHeaderGetRawCommandId(&header);
				result = TM_SelfModified;
				break;
			}
			if (!TransactionIdIsInProgress(xmax) && TransactionIdDidCommit(xmax))
			{
				if (ItemPointerEquals(&current, &header.t_ctid))
				{
					result = TM_Deleted;
					break;
				}
				if (mode == LockTupleKeyShare &&
					(flags & TUPLE_LOCK_FLAG_LOCK_UPDATE_IN_PROGRESS) &&
					!tmfd->traversed &&
					lsm_keyshare_preserves_version(rel, &current, &header, root))
					goto check_visibility;
				if (!(flags & TUPLE_LOCK_FLAG_FIND_LAST_VERSION))
				{
					result = TM_Updated;
					break;
				}
				current = header.t_ctid;
				expected = xmax;
				tmfd->traversed = true;
				continue;
			}
		}

check_visibility:
		if ((TransactionIdIsCurrentTransactionId(record.xmin) && record.cid >= cid) ||
			(!tmfd->traversed &&
			 !lsm_insertion_visible(record.xmin, record.cid,
										snapshot ? snapshot : SnapshotSelf)))
		{
			result = TM_Invisible;
			break;
		}
		*tid = current;
		if (slot)
			lsm_store_record(rel, key, data, &record, slot);
		if (root_out)
			*root_out = root;
		return TM_Ok;
	}
	LockRelease(&locktag, lockmode, false);
	return result;
}

/*
 * Serialize the read-modify-write with neighboring mutations and tail
 * extension. Waits on row locks must occur before taking the staging lock.
 */
static void
lsm_mark_version(Relation rel, ItemPointer tid, ItemPointer successor,
				 CommandId cid, bool changed_key, LsmLookup *lookup)
{
	TransactionId xid = GetCurrentTransactionId();
	LsmStage *stage = LsmStageAcquire(rel, false, NULL);
	LsmTupleRecord record;
	HeapTupleHeaderData header;
	uint64 key;
	const void *data;

	/* Fences still cover this TID. Re-read the current contents under the staging lock. */
	lookup->block = lookup->run.nblocks;
	data = lsm_find_record(rel, tid, lookup, &key, &record);
	if (!data)
		elog(ERROR, "could not reopen locked LSM tuple block");
	lsm_record_header(data, &header);
	header.t_infomask &= ~(HEAP_XMAX_BITS | HEAP_COMBOCID);
	header.t_infomask2 &= ~HEAP_KEYS_UPDATED;
	if (changed_key)
		header.t_infomask2 |= HEAP_KEYS_UPDATED;
	HeapTupleHeaderSetXmax(&header, xid);
	HeapTupleHeaderSetCmax(&header, cid, false);
	header.t_ctid = *successor;
	if (record.version == LSM_TUPLE_VERSION)
		record.version = LSM_MUTATED_TUPLE_VERSION;
	memcpy((char *) data, &record, sizeof(record));
	memcpy((char *) data + sizeof(record), &header, SizeofHeapTupleHeader);
	LsmBlockRefreshChecksum(lookup->bytes, lookup->view.size);
	LsmStageRecordMutation(stage, rel->rd_locator, key);
	LsmRunRewriteBlock(rel, &lookup->run, lookup->block, lookup->bytes, key);
	LsmStageRelease(stage);
	INJECTION_POINT("lsm-after-version-mark");
}

static TM_Result
lsm_tuple_delete(Relation rel, ItemPointer tid, CommandId cid, Snapshot snapshot,
				 Snapshot crosscheck, bool wait, TM_FailureData *tmfd,
				 bool changingPart)
{
	TM_Result result;
	LsmLookup lookup = {0};

	if (wal_level != WAL_LEVEL_REPLICA)
		lsm_unsupported("DELETE with wal_level other than replica");
	if (changingPart)
		lsm_unsupported("Moving rows between partitions");
	result = lsm_lock_version(rel, tid, NULL, cid, LockTupleExclusive,
							  wait ? LockWaitBlock : LockWaitSkip, 0, NULL, tmfd, NULL, &lookup);
	if (result != TM_Ok)
		return result == TM_WouldBlock ? TM_BeingModified : result;
	if (crosscheck)
	{
		LsmTupleRecord record;
		uint64 key;
		const void *data = lsm_find_record(rel, tid, &lookup, &key, &record);

		if (!lsm_version_visible(data, &record, crosscheck))
			return TM_Updated;
	}
	lsm_mark_version(rel, tid, tid, cid, true, &lookup);
	pgstat_count_heap_delete(rel);
	return TM_Ok;
}

static LockTupleMode
lsm_update_lockmode(Relation rel, ItemPointer tid, TupleTableSlot *slot,
					LsmLookup *lookup)
{
	Bitmapset *keys = RelationGetIndexAttrBitmap(rel, INDEX_ATTR_BITMAP_KEY);
	LsmTupleRecord record;
	uint64 key;
	const void *data;
	HeapTupleHeader aligned;
	HeapTupleData old;
	int column = -1;
	LockTupleMode mode = LockTupleNoKeyExclusive;

	if (bms_is_empty(keys))
	{
		bms_free(keys);
		return mode;
	}
	data = lsm_find_record(rel, tid, lookup, &key, &record);
	if (!data)
	{
		bms_free(keys);
		return mode;
	}
	aligned = palloc(record.length);
	memcpy(aligned, (const char *) data + sizeof(record), record.length);
	old.t_data = aligned;
	old.t_len = record.length;
	while ((column = bms_next_member(keys, column)) >= 0)
	{
		AttrNumber attnum = column + FirstLowInvalidHeapAttributeNumber;
		Form_pg_attribute attr;
		Datum previous;
		Datum next;
		bool was_null;
		bool is_null;

		if (attnum <= 0)
		{
			mode = LockTupleExclusive;
			break;
		}
		attr = TupleDescAttr(RelationGetDescr(rel), attnum - 1);
		previous = heap_getattr(&old, attnum, RelationGetDescr(rel), &was_null);
		next = slot_getattr(slot, attnum, &is_null);
		if (was_null != is_null ||
			(!was_null && !datumIsEqual(previous, next, attr->attbyval, attr->attlen)))
		{
			mode = LockTupleExclusive;
			break;
		}
	}
	pfree(aligned);
	bms_free(keys);
	return mode;
}

static TM_Result
lsm_tuple_update(Relation rel, ItemPointer otid, TupleTableSlot *slot,
				 CommandId cid, Snapshot snapshot, Snapshot crosscheck, bool wait,
				 TM_FailureData *tmfd, LockTupleMode *lockmode,
				 TU_UpdateIndexes *update_indexes)
{
	TM_Result result;
	uint64 root;
	LsmLookup lookup = {0};

	*lockmode = lsm_update_lockmode(rel, otid, slot, &lookup);
	*update_indexes = TU_All;
	result = lsm_lock_version(rel, otid, NULL, cid, *lockmode,
							  wait ? LockWaitBlock : LockWaitSkip, 0, NULL, tmfd, &root, &lookup);
	if (result != TM_Ok)
		return result == TM_WouldBlock ? TM_BeingModified : result;
	if (crosscheck)
	{
		LsmTupleRecord record;
		uint64 key;
		const void *data = lsm_find_record(rel, otid, &lookup, &key, &record);

		if (!lsm_version_visible(data, &record, crosscheck))
			return TM_Updated;
	}
	lsm_insert_versions(rel, &slot, 1, cid, 0, root, 0);
	INJECTION_POINT("lsm-after-successor-insert");
	lsm_mark_version(rel, otid, &slot->tts_tid, cid, *lockmode == LockTupleExclusive, &lookup);
	pgstat_count_heap_update(rel, false, true);
	return TM_Ok;
}

static TM_Result
lsm_tuple_lock(Relation rel, ItemPointer tid, Snapshot snapshot, TupleTableSlot *slot,
			   CommandId cid, LockTupleMode mode, LockWaitPolicy wait_policy,
			   uint8 flags, TM_FailureData *tmfd)
{
	ItemPointerData requested = *tid;
	LsmLookup lookup = {0};
	TM_Result result;

	ExecClearTuple(slot);
	result = lsm_lock_version(rel, &requested, snapshot, cid, mode, wait_policy,
							  flags, slot, tmfd, NULL, &lookup);
	if (result == TM_Ok)
		*tid = requested;
	return result;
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

/*
 * VACUUM has exclusive access and scans the complete relation in TID
 * order. Index entries absent from the survivor map are dead, including
 * entries left by compaction, interrupted cleanup or INDEX_CLEANUP OFF.
 * Fall back to physical lookup if the map reaches the memory budget.
 */
typedef struct LsmVacuumTids
{
	Relation	rel;
	TidStore   *survivors;
	Size		budget;
	BlockNumber block;
	int			count;
	OffsetNumber offsets[LSM_TID_OFFSETS];
} LsmVacuumTids;

static void
lsm_vacuum_save_tids(LsmVacuumTids *tids)
{
	if (!tids->count)
		return;
	TidStoreSetBlockOffsets(tids->survivors, tids->block, tids->offsets,
							tids->count);
	tids->count = 0;
	if (TidStoreMemoryUsage(tids->survivors) >= tids->budget)
	{
		TidStoreDestroy(tids->survivors);
		tids->survivors = NULL;
	}
}

static void
lsm_vacuum_save_tid(LsmVacuumTids *tids, uint64 key)
{
	ItemPointerData tid;
	BlockNumber block;

	if (!tids->survivors)
		return;
	lsm_set_tid(&tid, key);
	block = ItemPointerGetBlockNumber(&tid);
	if (tids->count && block != tids->block)
		lsm_vacuum_save_tids(tids);
	if (tids->survivors)
	{
		tids->block = block;
		tids->offsets[tids->count++] = ItemPointerGetOffsetNumber(&tid);
	}
}

static bool
lsm_index_vacuum_dead(ItemPointer tid, void *state)
{
	LsmVacuumTids *tids = state;
	LsmLookup	lookup = {0};
	uint64		key;
	LsmTupleRecord record;

	if (tids->survivors)
		return !TidStoreIsMember(tids->survivors, tid);
	lookup.run.nblocks = 0;
	return lsm_find_record(tids->rel, tid, &lookup, &key, &record) == NULL;
}

static void
lsm_vacuum_indexes(LsmVacuumTids *tids, List *indexes, double live,
				   BufferAccessStrategy strategy, bool verbose)
{
	ListCell   *cell;

	foreach(cell, indexes)
	{
		Relation	index = index_open(lfirst_oid(cell), RowExclusiveLock);
		IndexVacuumInfo info = {0};
		IndexBulkDeleteResult *stats;

		info.index = index;
		info.heaprel = tids->rel;
		info.num_heap_tuples = live;
		info.message_level = verbose ? INFO : DEBUG2;
		info.strategy = strategy;
		stats = index_bulk_delete(&info, NULL, lsm_index_vacuum_dead, tids);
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
	LsmVacuumTids tids = {.rel = rel};
	instr_time	started;
	instr_time	index_started;
	instr_time	finished;
	int64		reclaimed = 0;
	uint32		runs = 0;
	uint32		empty_blocks = 0;
	bool		verbose = (params->options & VACOPT_VERBOSE) != 0;

	int			sealed = 0;
	int			materialized = 0;
	bool		pending;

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

	LsmStageInvalidate(rel->rd_locator);
	INSTR_TIME_SET_CURRENT(started);
	vacuum_get_cutoffs(rel, params, &cutoffs);
	indexes = RelationGetIndexList(rel);
	if (indexes != NIL && params->index_cleanup != VACOPTVALUE_DISABLED)
	{
		int memory = AmAutoVacuumWorkerProcess() && autovacuum_work_mem != -1 ?
			autovacuum_work_mem : maintenance_work_mem;

		tids.budget = (Size) memory * 1024;
		tids.survivors = TidStoreCreateLocal(tids.budget, true);
	}
	limit = RelationGetNumberOfBlocks(rel);
	while (LsmRunNextLive(rel, limit, &next, &run, &pending))
	{
		runs++;
		/* Existing autovacuum scheduling also seals a bounded pending prefix. */
		if (materialized + sealed < 64)
		{
			if (LsmRunIsInline(&run))
			{
				LsmRunFreezeStaged(rel, run.manifest);
				if (LsmRunTryMaterialize(rel, run.manifest))
				{
					materialized++;
					rewrote = true;
				}
			}
			else if (pending && LsmRunTrySealPending(rel, run.manifest))
			{
				sealed++;
				rewrote = true;
			}
		}

		for (uint32 block = 0; block < run.nblocks; block++)
		{
			char		bytes[LSM_RUN_BLOCK_BYTES];
			char		rewrite[LSM_RUN_BLOCK_BYTES];
			LsmBlockView view;
			LsmBlockBuilder builder;
			bool		changed = false;
			uint32		size;

			CHECK_FOR_INTERRUPTS();
			size = LsmRunReadBlock(rel, &run, block, bytes);

			if (!LsmBlockOpen(&view, bytes, size))
				elog(ERROR, "invalid LSM table data block");
			LsmBlockBegin(&builder, rewrite, size);
			for (uint32 i = 0; i < view.count; i++)
			{
				LsmTupleRecord record;
				uint64		key;
				uint32		len;
				const void *data = LsmBlockRecord(&view, i, &key, &len);

				HeapTupleHeaderData header;
				TransactionId xmax;

				lsm_read_record(data, len, &record);
				if (record.version == LSM_CANCELED_TUPLE_VERSION)
				{
					changed = true;
					reclaimed++;
					continue;
				}
				lsm_record_header(data, &header);
				xmax = lsm_record_xmax(&header);
				if (TransactionIdIsValid(xmax) &&
					TransactionIdPrecedes(xmax, cutoffs.OldestXmin))
				{
					changed = true;
					if (TransactionIdDidCommit(xmax))
					{
						reclaimed++;
						continue;
					}
					header.t_infomask &= ~HEAP_XMAX_BITS;
					header.t_infomask |= HEAP_XMAX_INVALID;
					header.t_infomask2 &= ~HEAP_KEYS_UPDATED;
					HeapTupleHeaderSetXmax(&header, InvalidTransactionId);
					lsm_set_tid(&header.t_ctid, key);
					memcpy((char *) data + sizeof(record), &header, SizeofHeapTupleHeader);
				}
				if (!TransactionIdEquals(record.xmin, FrozenTransactionId) &&
					TransactionIdPrecedes(record.xmin, cutoffs.OldestXmin))
				{
					changed = true;
					if (!TransactionIdDidCommit(record.xmin))
					{
						reclaimed++;
						continue;
					}
					record.xmin = FrozenTransactionId;
					memcpy((char *) data, &record, sizeof(record));
				}

				if (TransactionIdEquals(record.xmin, FrozenTransactionId) ||
					TransactionIdDidCommit(record.xmin))
					live++;
				else
					dead++;

				lsm_vacuum_save_tid(&tids, key);
				if (LsmBlockAppend(&builder, key, data, len) != LSM_BLOCK_APPENDED)
					elog(ERROR, "could not rebuild LSM data block");
			}
			if (builder.count == 0)
				empty_blocks++;
			if (changed)
			{
				LsmBlockSeal(&builder);
				LsmRunRewriteBlock(rel, &run, block, rewrite, 0);
				INJECTION_POINT("lsm-vacuum-after-rewrite");
				rewrote = true;
			}
		}
	}
	/* Catalog horizons can only follow durable rewrites of all survivors. */
	if (rewrote)
		XLogFlush(XactLastRecEnd);
	lsm_vacuum_save_tids(&tids);
	INSTR_TIME_SET_CURRENT(index_started);
	if (params->index_cleanup != VACOPTVALUE_DISABLED)
		lsm_vacuum_indexes(&tids, indexes, live, bstrategy, verbose);
	if (verbose && sealed > 0)
		ereport(INFO, (errmsg("sealed %d pending LSM batches", sealed)));
	if (verbose && materialized > 0)
		ereport(INFO, (errmsg("materialized %d staged LSM pages", materialized)));
	if (verbose)
	{
		INSTR_TIME_SET_CURRENT(finished);
		INSTR_TIME_SUBTRACT(finished, index_started);
		INSTR_TIME_SUBTRACT(index_started, started);
		ereport(INFO,
				(errmsg("LSM vacuum of \"%s\": %lld versions reclaimed",
						RelationGetRelationName(rel), (long long) reclaimed),
				 errdetail("Table scan and rewrite: %.3f s; index cleanup: %.3f s (%s).",
						   INSTR_TIME_GET_DOUBLE(index_started),
						   INSTR_TIME_GET_DOUBLE(finished),
						   params->index_cleanup == VACOPTVALUE_DISABLED ? "disabled" :
						   tids.survivors ? "survivor map" : "physical lookup")));
	}
	if (tids.survivors)
		TidStoreDestroy(tids.survivors);
	vac_update_relstats(rel, limit, live, 0, indexes != NIL,
						cutoffs.OldestXmin, cutoffs.OldestMxact, NULL, NULL, false);
	list_free(indexes);
	pgstat_report_vacuum(relid, rel->rd_rel->relisshared, live, dead);
	if (lsm_background_compaction && lsm_pending_worker &&
		RelationIsPermanent(rel) && limit >= 32 &&
		limit <= LSM_BACKGROUND_COMPACT_MAX_BLOCKS && runs >= 16 &&
		(empty_blocks >= limit / 4 ||
		 (reclaimed >= 64 && reclaimed >= (live + dead) / 4)))
		LsmStageScheduleCompaction(rel, empty_blocks >= limit / 2 ||
								   (reclaimed >= 64 && reclaimed >= (live + dead) / 2));
	UnlockRelationOid(relid, AccessExclusiveLock);
}

static bool
lsm_scan_analyze_next_block(TableScanDesc descriptor, ReadStream *stream)
{
	LsmScan    *scan = (LsmScan *) descriptor;
	Buffer		buffer = read_stream_next_buffer(stream, NULL);
	const LsmDirectory *directory = LsmDirectoryGet(descriptor->rs_rd);
	uint32		size;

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
	size = LsmRunSampleBuffer(descriptor->rs_rd, buffer, scan->bytes);
	if (size && !LsmBlockOpen(&scan->view, scan->bytes, size))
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
		if (lsm_version_visible(data, &record, SnapshotSelf))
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
	SnapshotData snapshot;

	if (index_info->ii_Concurrent || anyvisible || scan ||
		start_blockno != 0 || BlockNumberIsValid(numblocks))
		lsm_unsupported("This index build mode");

	/*
	 * A normal build excludes concurrent writers. Retain recently dead
	 * index entries for older snapshots, without treating them as live for
	 * uniqueness checking.
	 */
	estate = CreateExecutorState();
	econtext = GetPerTupleExprContext(estate);
	slot = table_slot_create(table_rel, NULL);
	econtext->ecxt_scantuple = slot;
	predicate = ExecPrepareQual(index_info->ii_Predicate, estate);
	InitNonVacuumableSnapshot(snapshot, GlobalVisTestFor(table_rel));
	scan = lsm_scan_begin(table_rel, &snapshot, 0, NULL, NULL, SO_TYPE_SEQSCAN);
	if (progress)
		pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_TOTAL, ((LsmScan *) scan)->limit);

	while (lsm_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		bool tuple_is_alive = ((LsmScan *) scan)->current_live;

		CHECK_FOR_INTERRUPTS();
		ResetExprContext(econtext);
		if (progress && ((LsmScan *) scan)->record == 1)
			pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_DONE,
										 LsmRunDataBlock(&((LsmScan *) scan)->run,
														 ((LsmScan *) scan)->block - 1));
		if (tuple_is_alive)
			live++;
		if (predicate && !ExecQual(predicate, econtext))
			continue;
		FormIndexDatum(index_info, slot, estate, values, isnull);
		callback(index_rel, &slot->tts_tid, values, isnull, tuple_is_alive, callback_state);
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
	.scan_bitmap_next_block = lsm_scan_bitmap_next_block,
	.scan_bitmap_next_tuple = lsm_scan_bitmap_next_tuple,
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
static bool
lsm_compaction_removable(const void *data, const LsmTupleRecord *record,
						  GlobalVisState *visibility)
{
	HeapTupleHeaderData header;
	TransactionId xmax;

	if (record->version == LSM_CANCELED_TUPLE_VERSION ||
		(TransactionIdIsNormal(record->xmin) && TransactionIdDidAbort(record->xmin)))
		return true;

	lsm_record_header(data, &header);
	xmax = lsm_record_xmax(&header);
	return TransactionIdIsValid(xmax) && TransactionIdDidCommit(xmax) &&
		GlobalVisTestIsRemovableXid(visibility, xmax);
}

static void
lsm_compact_copy(Relation oldrel, Relation newrel, BlockNumber next,
				 BlockNumber limit, uint64 after_key, uint64 highwater,
				 bool retain_versions)
{
	GlobalVisState *visibility = GlobalVisTestFor(newrel);
	LsmRun		run;
	LsmBlockBuilder builder;
	char		output[LSM_RUN_MAX_BLOCKS][LSM_RUN_BLOCK_BYTES];
	const char *blocks[LSM_RUN_MAX_BLOCKS];
	uint32		buffered = 0;

	for (uint32 i = 0; i < LSM_RUN_MAX_BLOCKS; i++)
		blocks[i] = output[i];
	LsmBlockBegin(&builder, output[0], sizeof(output[0]));
	while (LsmRunNextLive(oldrel, limit, &next, &run, NULL))
	{
		for (uint32 block = 0; block < run.nblocks; block++)
		{
			char		bytes[LSM_RUN_BLOCK_BYTES];
			LsmBlockView view;
			uint32		size;

			CHECK_FOR_INTERRUPTS();
			size = LsmRunReadBlock(oldrel, &run, block, bytes);

			if (!LsmBlockOpen(&view, bytes, size))
				elog(ERROR, "invalid LSM data block during compaction");

			for (uint32 i = 0; i < view.count; i++)
			{
				LsmTupleRecord record;
				uint64		key;
				uint32		len;
				const void *data = LsmBlockRecord(&view, i, &key, &len);
				LsmBlockAppendResult result;

				if (key > highwater)
					break;
				if (key <= after_key)
					continue;
				if (!retain_versions)
				{
					lsm_read_record(data, len, &record);
					if (lsm_compaction_removable(data, &record, visibility))
						continue;
				}

				result = LsmBlockAppend(&builder, key, data, len);
				if (result == LSM_BLOCK_FULL)
				{
					LsmBlockSeal(&builder);
					if (++buffered == LSM_RUN_MAX_BLOCKS)
					{
						LsmRunAppend(newrel, blocks, buffered, false);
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
		LsmRunAppend(newrel, blocks, buffered, false);
		INJECTION_POINT("lsm-generation-after-run");
	}
}

/*
 * The transaction's pg_class update publishes the replacement file. The
 * ordinary relfilenumber lifecycle retains the old file until commit and
 * discards the new file on abort. Existing indexes contain logical TIDs.
 */
static uint64
lsm_compact_relation(Relation rel)
{
	Oid			relid = RelationGetRelid(rel);
	Relation	oldrel;
	RelFileLocator oldlocator;
	const LsmDirectory *directory;
	LsmRun		tail;
	uint64		previous;
	uint64		highwater;

	oldlocator = rel->rd_locator;
	directory = LsmDirectoryGet(rel);
	previous = directory ? directory->generation : 0;
	highwater = LsmRunLastKey(rel, &tail);
	if (previous >= PG_INT64_MAX)
		elog(ERROR, "LSM generation identifier exhausted");
	RelationRewriteRelfilenumber(rel, previous);
	INJECTION_POINT("lsm-rewrite-after-create");

	oldrel = CreateFakeRelcacheEntry(oldlocator);
	oldrel->rd_id = relid;
	PG_TRY();
	{
		LsmDirectoryReserve(rel);
		lsm_compact_copy(oldrel, rel, 0,
						 smgrnblocks(RelationGetSmgr(oldrel), MAIN_FORKNUM),
						 0, highwater, false);
		LsmDirectoryPublish(rel, previous, highwater);
	}
	PG_FINALLY();
	{
		LsmDirectoryForget(oldrel);
		FreeFakeRelcacheEntry(oldrel);
	}
	PG_END_TRY();
	return previous + 1;
}

static bool
lsm_compact_replay_mutations(Relation source, Relation target,
							 const LsmCompactionState *initial)
{
	uint64		keys[LSM_COMPACTION_MAX_MUTATIONS];
	int			count = LsmStageCompactionMutations(source, initial->mutation_epoch, keys);
	GlobalVisState *visibility = GlobalVisTestFor(source);

	if (count < 0)
		return false;
	for (int i = 0; i < count; i++)
	{
		ItemPointerData tid;
		LsmLookup	source_lookup = {0};
		LsmLookup	target_lookup = {0};
		LsmTupleRecord source_record;
		LsmTupleRecord target_record;
		uint64		key;
		const void *source_data;
		const void *target_data;
		uint32		source_len;
		uint32		target_len;

		if (keys[i] > initial->highwater)
			continue;
		lsm_set_tid(&tid, keys[i]);
		source_data = lsm_find_record(source, &tid, &source_lookup, &key, &source_record);
		if (!source_data)
			return false;
		target_data = lsm_find_record(target, &tid, &target_lookup, &key, &target_record);
		if (!target_data)
		{
			if (!lsm_compaction_removable(source_data, &source_record, visibility))
				return false;
			continue;
		}

		LsmBlockRecord(&source_lookup.view, LsmBlockLowerBound(&source_lookup.view, key),
					   &key, &source_len);
		LsmBlockRecord(&target_lookup.view, LsmBlockLowerBound(&target_lookup.view, key),
					   &key, &target_len);
		if (source_len != target_len)
			return false;
		if (memcmp(target_data, source_data, source_len) == 0)
			continue;

		memcpy((char *) target_data, source_data, source_len);
		LsmBlockRefreshChecksum(target_lookup.bytes, target_lookup.view.size);
		LsmRunRewriteBlock(target, &target_lookup.run, target_lookup.block, target_lookup.bytes, 0);
	}
	return true;
}

#define LSM_COMPACTION_CATCHUP_BLOCKS 32

bool
LsmCompactRelationOnline(Relation rel)
{
	const LsmDirectory *directory = LsmDirectoryGet(rel);
	uint64		previous = directory ? directory->generation : 0;
	RelFileLocator replacement = rel->rd_locator;
	LsmCompactionState initial;
	LsmCompactionState current;
	volatile bool published = false;
	Relation	target;
	SMgrRelation storage;

	if (previous >= PG_INT64_MAX)
		elog(ERROR, "LSM generation identifier exhausted");
	LsmStageReadCompactionState(rel, &initial);
	if (initial.blocks > LSM_BACKGROUND_COMPACT_MAX_BLOCKS)
		return false;

	replacement.relNumber = GetNewRelFileNumber(rel->rd_rel->reltablespace,
											   NULL, RELPERSISTENCE_PERMANENT);
	RelationReserveRewrite(rel, replacement, previous);
	storage = RelationCreateStorage(replacement, RELPERSISTENCE_PERMANENT, true);
	smgrclose(storage);
	INJECTION_POINT("lsm-rewrite-after-create");

	target = CreateFakeRelcacheEntry(replacement);
	target->rd_id = RelationGetRelid(rel);
	target->rd_rel->relkind = RELKIND_RELATION;
	target->rd_rel->relam = LSM_TABLE_AM_OID;
	target->rd_tableam = rel->rd_tableam;
	PG_TRY();
	{
		LsmDirectoryReserve(target);
		lsm_compact_copy(rel, target, 0, initial.blocks, 0, initial.highwater, false);
		LsmDirectoryPublish(target, previous, initial.highwater);

		if (ConditionalLockRelationOid(RelationGetRelid(rel), AccessExclusiveLock))
		{
			LsmStageReadCompactionState(rel, &current);
			if ((initial.highwater == current.highwater ||
				 current.blocks - initial.tail_start <= LSM_COMPACTION_CATCHUP_BLOCKS) &&
				lsm_compact_replay_mutations(rel, target, &initial))
			{
				if (initial.highwater != current.highwater)
					lsm_compact_copy(rel, target, initial.tail_start, current.blocks,
									 initial.highwater, current.highwater, true);
				RelationPublishRewrite(rel, replacement.relNumber);
				published = true;
			}
		}
	}
	PG_FINALLY();
	{
		LsmDirectoryForget(target);
		FreeFakeRelcacheEntry(target);
	}
	PG_END_TRY();

	return published;
}

Datum
lsm_compact(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	Relation	rel;
	uint64		generation;

	lsm_check_isolation();
	if (XactReadOnly || IsInParallelMode() || IsBinaryUpgrade ||
		wal_level != WAL_LEVEL_REPLICA)
		lsm_unsupported("Compaction in this execution mode");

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

	generation = lsm_compact_relation(rel);
	relation_close(rel, NoLock);
	PG_RETURN_INT64(generation);
}
